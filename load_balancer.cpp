// ======================= TIME-TRAVEL DEBUGGER - LOAD BALANCER =======================

#include <iostream>
#include <string>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <thread>
#include <mutex>
#include <unistd.h>
#include <signal.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "helper.h"
using namespace std;

// ---- Constants ----
const char *SERVER_PATH = "./server";      // the program we start when the server is down
const int LISTEN_BACKLOG = 16;             // connections the OS holds until accept() takes them
const int MAX_PENDING_CLIENTS = 8;         // clients allowed to wait in our queue. More than this get "server busy".
const int STARTUP_MAX_ATTEMPTS = 50;       // after starting the server, how many times we try to connect
const int STARTUP_POLL_INTERVAL_MS = 100;  // wait between those tries (50 x 100 ms = 5 seconds in total)
int lbPort = 5000;
string serverHost = "127.0.0.1";
int serverPort = 5001;

// ---- Queue: here it holds client sockets (int). ----
// Implement it yourself, do not use std::queue.
template <typename T>
class Queue
{
    struct Node
    {
        T data;
        Node *next;
    };
    Node *front;
    Node *rear;
    int count;

public:
    // Start with an empty FIFO queue
    Queue()
    {
        front = NULL;
        rear = NULL;
        count = 0;
    }

    // Free all remaining nodes so sockets/structs aren't leaked on exit
    ~Queue()
    {
        while (!isEmpty())
        {
            dequeue();
        }
    }

    // Append to rear (O(1))
    void enqueue(const T &val)
    {
        Node *node = new Node;
        node->data = val;
        node->next = NULL;

        if (rear == NULL)
        {
            front = node;
            rear = node;
        }
        else
        {
            rear->next = node;
            rear = node;
        }
        count++;
    }

    // Pop from front (O(1)); caller must check isEmpty() first
    T dequeue()
    {
        Node *temp = front;
        T val = temp->data;
        front = front->next;
        if (front == NULL)
        {
            rear = NULL;
        }
        delete temp;
        count--;
        return val;
    }

    bool isEmpty()
    {
        return count == 0;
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
bool sendAll(int sock, const char *buf, size_t n)
{
    size_t sent = 0;
    while (sent < n)
    {
        ssize_t rc = send(sock, buf + sent, n - sent, MSG_NOSIGNAL);
        if (rc <= 0)
        {
            return false;
        }
        sent = sent + (size_t)rc;
    }
    return true;
}

bool sendError(int sock, const string &message)
{
    uint8_t status = 1;
    uint32_t sum = 0;
    sum = addChecksum(sum, (const char *)&status, 1);
    sum = addChecksum(sum, message.data(), message.size());

    uint8_t trailer[4];
    trailer[0] = (uint8_t)(sum & 0xFFU);
    trailer[1] = (uint8_t)((sum >> 8) & 0xFFU);
    trailer[2] = (uint8_t)((sum >> 16) & 0xFFU);
    trailer[3] = (uint8_t)((sum >> 24) & 0xFFU);

    if (!sendAll(sock, (const char *)&status, 1))
    {
        return false;
    }
    if (!sendAll(sock, message.data(), message.size()))
    {
        return false;
    }
    return sendAll(sock, (const char *)trailer, 4);
}

int createListenSocket(int port)
{
    int sock = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (sock < 0)
    {
        perror("socket");
        exit(1);
    }

    int opt = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((uint16_t)port);

    if (bind(sock, (sockaddr *)&addr, sizeof(addr)) < 0)
    {
        perror("bind");
        exit(1);
    }
    if (listen(sock, LISTEN_BACKLOG) < 0)
    {
        perror("listen");
        exit(1);
    }

    return sock;
}

int connectToServer(const char *host, int port)
{
    int sock = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (sock < 0)
    {
        return -1;
    }

    sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, host, &addr.sin_addr);

    if (connect(sock, (sockaddr *)&addr, sizeof(addr)) < 0)
    {
        close(sock);
        return -1;
    }

    return sock;
}

// =============================================================================================
// PART 1: WAKING UP THE SERVER IF IT IS DOWN
// =============================================================================================

bool startServer(int port)
{
    pid_t pid = fork();
    if (pid < 0)
    {
        perror("fork");
        return false;
    }
    if (pid == 0)
    {
        execl(SERVER_PATH, "server", to_string(port).c_str(), (char *)NULL);
        perror("server");
        _exit(1);
    }
    return true;
}

int connectToServerWithWakeup()
{
    int sock = connectToServer(serverHost.c_str(), serverPort);
    if (sock >= 0)
    {
        return sock;
    }

    if (!startServer(serverPort))
    {
        return -1;
    }

    for (int i = 0; i < STARTUP_MAX_ATTEMPTS; i++)
    {
        usleep(STARTUP_POLL_INTERVAL_MS * 1000);
        sock = connectToServer(serverHost.c_str(), serverPort);
        if (sock >= 0)
        {
            return sock;
        }
    }

    return -1;
}

// =============================================================================================
// PART 2: PASSING THE STRING AND THE REPLY (one client, called by the main thread only)
// =============================================================================================

void relayOneClient(ClientInfo &c)
{
    int serverSock = connectToServerWithWakeup();
    if (serverSock < 0)
    {
        sendError(c.sock, "backend server failed to start");
        close(c.sock);
        return;
    }

    char buf[IO_BUFFER_SIZE];

    // 1. Client -> server: stream until client closes its write side or errors
    while (true)
    {
        ssize_t n = recv(c.sock, buf, sizeof(buf), 0);
        if (n <= 0)
        {
            break;
        }
        if (!sendAll(serverSock, buf, (size_t)n))
        {
            break;
        }
    }

    // 2. Tell server the upload is complete
    shutdown(serverSock, SHUT_WR);

    // 3. Server -> client: stream reply until server closes or errors
    while (true)
    {
        ssize_t n = recv(serverSock, buf, sizeof(buf), 0);
        if (n <= 0)
        {
            break;
        }
        if (!sendAll(c.sock, buf, (size_t)n))
        {
            break;
        }
    }

    // 4. Single owner closes both sockets
    close(serverSock);
    close(c.sock);
}

// =============================================================================================
// PART 3: THE TWO THREADS
// =============================================================================================

void acceptLoop(int listenSock)
{
    while (flag)
    {
        sockaddr_in clientAddr;
        socklen_t addrLen = sizeof(clientAddr);
        int clientSock = accept4(listenSock, (sockaddr *)&clientAddr, &addrLen, SOCK_CLOEXEC);
        if (clientSock < 0)
        {
            if (flag)
            {
                perror("accept");
            }
            continue;
        }

        ClientInfo info;
        info.sock = clientSock;
        info.address = inet_ntoa(clientAddr.sin_addr);
        info.port = ntohs(clientAddr.sin_port);
        info.arrivedAt = time(NULL);

        queueMutex.lock();
        if (pendingClients.size() >= MAX_PENDING_CLIENTS)
        {
            queueMutex.unlock();
            sendError(clientSock, "server busy, try again later");
            close(clientSock);
            continue;
        }
        pendingClients.enqueue(info);
        queueMutex.unlock();
    }
}

void dispatcherLoop()
{
    while (flag)
    {
        bool gotClient = false;
        ClientInfo current;

        queueMutex.lock();
        if (!pendingClients.isEmpty())
        {
            current = pendingClients.dequeue();
            gotClient = true;
        }
        queueMutex.unlock();

        if (gotClient)
        {
            relayOneClient(current);
        }
        else
        {
            usleep(50000); // 50 ms idle wait so CPU isn't pegged
        }
    }
}

void handler(int sg)
{
    (void)sg;
    flag = 0;
}

int main(int argc, char *argv[])
{
    if (argc >= 2)
    {
        serverHost = argv[1];
    }
    if (argc >= 3)
    {
        serverPort = atoi(argv[2]);
    }
    if (argc >= 4)
    {
        lbPort = atoi(argv[3]);
    }

    signal(SIGINT, handler);

    int listenSock = createListenSocket(lbPort);

    thread acceptor(acceptLoop, listenSock);
    acceptor.detach();

    dispatcherLoop();

    close(listenSock);
    return 0;
}