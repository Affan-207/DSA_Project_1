// ======================= TIME-TRAVEL DEBUGGER - LOAD BALANCER TEMPLATE =======================

// What load balancer does:
//   1. Many clients can connect at the same time. Each one sends one string (the source code). 
//   2. Clients wait in a queue (first come, first served).
//   3. For each client, in order: make sure the server is running (start it with system() if not),
//      pass the string to the server, pass the server's reply back to the client.
//
// It does not read or understand the messages. It only moves bytes.
// The only messages it writes itself are errors ("server busy", "server failed to start").
//
// Two threads:
//   acceptor thread (acceptLoop) -> takes new clients and puts them in the queue. It never waits for the server.
//   main thread (dispatcherLoop) -> takes ONE client out of the queue and serves it completely, then the next.
//
// How the server is started:
//   system("./server 5001 &");
//   The "&" is required. Without it, system() waits until the server exits and the load balancer freezes.
//
//
// What the server program must do (the load balancer depends on this):
//   - it takes its port as the first argument, for example: ./server 5001
//   - it reads the string until the connection's write side is closed (recv returns 0)
//   - it sends its reply as [status: 1 byte][payload], then closes the connection 


#include <iostream>
#include <string>
#include <vector>
#include <thread>
#include <mutex>
#include <cstring>
#include <csignal>//

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#include <windows.h>
typedef SSIZE_T ssize_t;
#ifndef SHUT_WR
#define SHUT_WR SD_SEND
#endif
#else
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#endif

using namespace std;


// ---- Constants ----
const char *SERVER_PATH = "./server";      // the program we start when the server is down
const int IO_BUFFER_SIZE = 64 * 1024;      // fixed buffer for moving bytes
const int LISTEN_BACKLOG = 16;             // connections the OS holds until accept() takes them
const int MAX_PENDING_CLIENTS = 8;         // clients allowed to wait in our queue. More than this get "server busy".
const int STARTUP_MAX_ATTEMPTS = 50;       // after starting the server, how many times we try to connect
const int STARTUP_POLL_INTERVAL_MS = 100;  // wait between those tries (50 x 100 ms = 5 seconds in total)
int lbPort = 5000;
string serverHost = "127.0.0.0";
int serverPort = 5001;


// ---- Queue: here it holds client sockets (or ClientInfo). ----
template <typename T>
class Queue
{
    struct Node
    {
        T data;
        Node* next;
    };
    Node* front, * rear;
    int count;

public:
    Queue()
    {
        front = nullptr;
        rear = nullptr;
        count = 0;
    }

    ~Queue()
    {
        while (!isEmpty()) {
            Node* temp = front;
            front = front->next;
            delete temp;
        }
        rear = nullptr;
        count = 0;
    }

    void enqueue(const T& val)
    {
        Node* newNode = new Node{ val, nullptr };
        if (rear == nullptr) {
            front = rear = newNode;
        }
        else {
            rear->next = newNode;
            rear = newNode;
        }
        count++;
    }

    T dequeue()
    {
        if (isEmpty()) {
            return T();
        }
        Node* temp = front;
        T val = temp->data;
        front = front->next;
        if (front == nullptr) {
            rear = nullptr;
        }
        delete temp;
        count--;
        return val;
    }

    bool isEmpty()
    {
        return front == nullptr;
    }

    int size()
    {
        return count;
    }
};


struct ClientInfo
{
    int sock;           // the connected socket
    string address;     // the client's IP as text, e.g. "127.0.0.1"
    int port;           // the client's port
    time_t arrivedAt;   // when accept() returned
};

// The queue is used by two threads, so every use of it must be inside queueMutex.
Queue<ClientInfo> pendingClients;
mutex queueMutex;
sig_atomic_t flag = 1;


// ---- Basic socket helpers ----
bool sendAll(int sock, const char* buf, size_t n)
{
    // send() may send fewer bytes than asked for, so keep calling it until all n bytes are sent.
    size_t totalSent = 0;
    while (totalSent < n) {
        int flags = 0;
        #ifdef MSG_NOSIGNAL
                flags |= MSG_NOSIGNAL;
        #endif
        ssize_t bytesSent = send(sock, buf + totalSent, n - totalSent, flags);
        if (bytesSent <= 0) {
            return false;
        }
        totalSent += bytesSent;
    }
    return true;
}

bool sendError(int sock, const string& message)
{
    // Reply format: [status: 1 byte][payload until close][checksum: 4 bytes].
    // For an error: send one byte with value 1, then the message text.
    uint8_t status = 0x01;
    if (!sendAll(sock, reinterpret_cast<char*>(&status), 1)) {
        return false;
    }
    if (!message.empty()) {
        if (!sendAll(sock, message.data(), message.size())) {
            return false;
        }
    }
    // Calculate/send a dummy 4-byte checksum trailer for the error packet to match protocol specs
    uint32_t checksum = 0;
    for (size_t i = 0; i < message.size(); ++i) {
        checksum = (checksum * 33) + static_cast<unsigned char>(message[i]);
    }
    sendAll(sock, reinterpret_cast<const char*>(&checksum), sizeof(checksum));

        #ifdef _WIN32
            shutdown(sock, SD_SEND);
        #else
            shutdown(sock, SHUT_WR);
        #endif
    return true;
}

int createListenSocket(int port)
{
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        cerr << "[Error] Failed to create listen socket." << endl;
        exit(1);
    }

    // Set SO_REUSEADDR so we can restart the load balancer right away
    int opt = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<char*>(&opt), sizeof(opt));

    sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = INADDR_ANY;
    address.sin_port = htons(port);

    if (bind(sock, (struct sockaddr*)&address, sizeof(address)) < 0) {
        cerr << "[Error] Bind failed on port " << port << endl;
        #ifdef _WIN32
                closesocket(sock);
        #else
                close(sock);
        #endif
        exit(1);
    }

    if (listen(sock, LISTEN_BACKLOG) < 0) {
        cerr << "[Error] Listen failed on port " << port << endl;
        #ifdef _WIN32
                closesocket(sock);
        #else
                close(sock);
        #endif
        exit(1);
    }

    return sock;
}

int connectToServer(const char* host, int port)
{
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return -1;

    sockaddr_in servAddr;
    memset(&servAddr, 0, sizeof(servAddr));
    servAddr.sin_family = AF_INET;
    servAddr.sin_port = htons(port);

    if (inet_pton(AF_INET, host, &servAddr.sin_addr) <= 0) {
        #ifdef _WIN32
                closesocket(sock);
        #else
                close(sock);
        #endif
        return -1;
    }

    if (connect(sock, (struct sockaddr*)&servAddr, sizeof(servAddr)) < 0) {
        #ifdef _WIN32
                closesocket(sock);
        #else
                close(sock);
        #endif
        return -1;
    }

    return sock;
}
// =============================================================================================
// PART 1: WAKING UP THE SERVER IF IT IS DOWN
// =============================================================================================

bool startServer(int port)
{
    // Build the command text: SERVER_PATH + " " + port as text + "&"
    string cmd = string(SERVER_PATH) + " " + to_string(port) + " &";
    int result = system(cmd.c_str());
    return (result == 0);
}

int connectToServerWithWakeup()
{
    // 1. Try connectToServer(). If it works, return that socket. The server is alive.
    int sock = connectToServer(serverHost.c_str(), serverPort);
    if (sock >= 0) {
        return sock;
    }

    // 2. Otherwise call startServer(). If it fails, return -1.
    if (!startServer(serverPort)) {
        return -1;
    }

    // 3. Try connectToServer() up to STARTUP_MAX_ATTEMPTS times with polling interval
    for (int attempt = 0; attempt < STARTUP_MAX_ATTEMPTS; ++attempt) {
        this_thread::sleep_for(chrono::milliseconds(STARTUP_POLL_INTERVAL_MS));
        sock = connectToServer(serverHost.c_str(), serverPort);
        if (sock >= 0) {
            return sock;
        }
    }

    // 4. Return -1 if the server never came up.
    return -1;
}

// =============================================================================================
// PART 2: PASSING THE STRING AND THE REPLY (one client, called by the main thread only)
// =============================================================================================

void relayOneClient(ClientInfo& c)
{
    // 1. Connect to server with wakeup check
    int serverSock = connectToServerWithWakeup();
    if (serverSock < 0) {
        sendError(c.sock, "backend server failed to start");
        #ifdef _WIN32
                closesocket(c.sock);
        #else
                close(c.sock);
        #endif
        return;
    }

    char buffer[IO_BUFFER_SIZE];

    // 3. Client -> Server: stream data from client socket to server socket
    while (true) {
        ssize_t bytesRead = recv(c.sock, buffer, sizeof(buffer), 0);
        if (bytesRead <= 0) {
            break;
        }
        if (!sendAll(serverSock, buffer, bytesRead)) {
            break;
        }
    }

    // 4. Signal write completion to the server
    #ifdef _WIN32
        shutdown(serverSock, SD_SEND);
    #else
        shutdown(serverSock, SHUT_WR);
    #endif

    // 5. Server -> Client: stream reply back from server to client socket
    while (true) {
        ssize_t bytesRead = recv(serverSock, buffer, sizeof(buffer), 0);
        if (bytesRead <= 0) {
            break;
        }
        if (!sendAll(c.sock, buffer, bytesRead)) {
            break;
        }
    }

    // 6. Close both sockets cleanly
    #ifdef _WIN32
        closesocket(c.sock);
        closesocket(serverSock);
    #else
        close(c.sock);
        close(serverSock);
    #endif
}


// =============================================================================================
// PART 3: THE TWO THREADS
// =============================================================================================


// =============================================================================================
// PART 3: THE TWO THREADS
// =============================================================================================

void acceptLoop(int listenSock)
{
    while (flag) {
        sockaddr_in clientAddr;
        socklen_t clientAddrLen = sizeof(clientAddr);
        int clientSock = accept(listenSock, (struct sockaddr*)&clientAddr, &clientAddrLen);

        if (clientSock < 0) {
            if (!flag) break; // Interrupted by shutdown signal
            continue;
        }

        char ipStr[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &clientAddr.sin_addr, ipStr, sizeof(ipStr));

        ClientInfo clientInfo;
        clientInfo.sock = clientSock;
        clientInfo.address = string(ipStr);
        clientInfo.port = ntohs(clientAddr.sin_port);
        clientInfo.arrivedAt = time(nullptr);

        // Lock queue mutex to safely check size and enqueue
        lock_guard<mutex> lock(queueMutex);
        if (pendingClients.size() >= MAX_PENDING_CLIENTS) {
            sendError(clientSock, "server busy, try again later");
#ifdef _WIN32
            closesocket(clientSock);
#else
            close(clientSock);
#endif
        }
        else {
            pendingClients.enqueue(clientInfo);
        }
    }
}

void dispatcherLoop()
{
    // Runs in the main thread and processes clients sequentially
    while (flag) {
        ClientInfo client;
        bool hasClient = false;

        {
            lock_guard<mutex> lock(queueMutex);
            if (!pendingClients.isEmpty()) {
                client = pendingClients.dequeue();
                hasClient = true;
            }
        }

        if (hasClient) {
            relayOneClient(client);
        }
        else {
            // Sleep briefly to prevent busy waiting when the queue is empty
            this_thread::sleep_for(chrono::milliseconds(50));
        }
    }
}

void handler(int sg) {
    (void)sg;
    flag = 0;
}

int main(int argc, char* argv[])
{
    // Optional argument overrides for ports
    if (argc >= 2) {
        lbPort = stoi(argv[1]);
    }
    if (argc >= 3) {
        serverPort = stoi(argv[2]);
    }

    #ifdef _WIN32
    // Initialize Winsock for Windows environments
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        cerr << "[Error] WSAStartup failed." << endl;
        return 1;
    }
    #endif

    signal(SIGINT, handler); // Handle Ctrl+C safely

    // 1. Create listen socket
    int listenSock = createListenSocket(lbPort);
    cout << "[Load Balancer] Running on port " << lbPort << ", proxying to server port " << serverPort << "..." << endl;

    // 2. Start acceptor thread and detach it
    thread acceptor(acceptLoop, listenSock);
    acceptor.detach();

    // 3. Run dispatcher loop in the main thread
    dispatcherLoop();

    // Cleanup listen socket on exit
    #ifdef _WIN32
    closesocket(listenSock);
    WSACleanup();
    #else
    close(listenSock);
    #endif

    cout << "[Load Balancer] Shutting down gracefully." << endl;
    return 0;
}