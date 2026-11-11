// ======================= TIME-TRAVEL DEBUGGER - CLIENT TEMPLATE =======================

// The client never talks to the server directly. It only talks to the load balancer.
// The load balancer wakes the server up if it is down, so the client does not care.
// The first "start" may just take a bit longer.
//
// The network is used ONLY by "start". After the .tdbg file is downloaded,
// next / prv / jmp read that file on the local disk. They never contact the load balancer.
//
// How the pieces fit together:
//   main loop -> readCommand -> runCommand
//   start -> cmdStart()  -> requestDebugFile() (Part A) -> openTdbg() (Part B) -> shows step 1
//   next, prv, jmp -> moveBy() (Part D) -> readSnapshotAt() (Part B) -> printSnapshot() (Part E)

#include <iostream>
#include <sstream>
#include <string>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <signal.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#include <windows.h>
// Define POSIX ssize_t for Windows/MSVC
typedef SSIZE_T ssize_t;
// Map shutdown flags if needed
#ifndef SHUT_WR
#define SHUT_WR SD_SEND
#endif
#else
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#endif

#include "helper.h"
using namespace std;

// ---- Constants ----
const char *PROGRAM_NAME = "ttdb";
const char *PROMPT = "ttdb> ";
const int IO_BUFFER_SIZE = 64 * 1024;     // fixed buffer for streaming files to and from the socket
const char *TDBG_FILE = "ttdb_last.tdbg"; // where the downloaded .tdbg is saved
const int MAX_JUMP = 1000000000;          // biggest n accepted by jmp
string LB_HOST = "127.0.0.0";
int LB_PORT = 5000;

// These two must be the same as in Phase 1

const int MAX_VARS_PER_FRAME = 16;
const int MAX_STACK_DEPTH = 64;


// ---- Structs (same as Phase 1, so the file can be read back exactly as it was written) ----
struct Variable
{
    string name;
    int32_t value;
};
struct Frame
{
    string func_name;
    int32_t argc;
    Variable argv[MAX_VARS_PER_FRAME];
    int32_t returnLine;
    Variable locals[MAX_VARS_PER_FRAME];
    int32_t localCount;
};
struct Snapshot
{
    Frame callStack[MAX_STACK_DEPTH];
    int32_t stackDepth;
};
struct TTDBHeader 
{
    char magic[4]; // "TTDB"
    int32_t version;
    int32_t stepCount;
    int64_t indexOffset;
};

// ---- Structs only the client needs ----
struct TdbgReader
{
    ssize_t file_index;
    TTDBHeader header;
    vector<int64_t> index;
};
struct DebugSession
{
    int active_flag;     // false until a "start" has worked
    TdbgReader reader;   // the .tdbg file stays open for the whole session
    int64_t currentStep; 
};

// =============================================================================================
// PART A: TALKING TO THE LOAD BALANCER
// =============================================================================================

bool recvAll(int sock, char* buf, size_t n)
{
    size_t totalReceived = 0;
    while (totalReceived < n) {
        ssize_t bytesRead = recv(sock, buf + totalReceived, n - totalReceived, 0);
        if (bytesRead <= 0) {
            return false; // Connection closed or error
        }
        totalReceived += bytesRead;
    }
    return true;
}

bool sendAll(int sock, const char* buf, size_t n)
{
    size_t totalSent = 0;
    while (totalSent < n) {
        int flags = 0;

        #ifdef MSG_NOSIGNAL
                flags |= MSG_NOSIGNAL;
        #endif

        ssize_t bytesSent = send(sock, buf + totalSent, n - totalSent, flags);
        if (bytesSent <= 0) {
            return false; // Connection failed or socket closed
        }
        totalSent += bytesSent;
    }
    return true;
}
int connectToHost(const char* host, int port)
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

bool uploadSource(int sock, const char* sourcePath)
{
    FILE* f = fopen(sourcePath, "rb");
    if (!f) return false;

    uint32_t checksum = 0;
    char buffer[IO_BUFFER_SIZE];

    while (size_t bytesRead = fread(buffer, 1, sizeof(buffer), f)) {
        // Update running checksum for the chunk
        for (size_t i = 0; i < bytesRead; ++i) {
            checksum = (checksum * 33) + static_cast<unsigned char>(buffer[i]);
        }
        if (!sendAll(sock, buffer, bytesRead)) {
            fclose(f);
            return false;
        }
    }
    fclose(f);

    // Append 4-byte checksum trailer at the end of the upload stream
    if (!sendAll(sock, reinterpret_cast<const char*>(&checksum), sizeof(checksum))) {
        return false;
    }

    // Signal upload completion to the server/load balancer
    shutdown(sock, SHUT_WR);
    return true;
}

bool receiveResponse(int sock, const char* outTdbgPath, string& outError)
{
    // 1. Read the 1-byte status code first
    uint8_t status = 0;
    if (!recvAll(sock, reinterpret_cast<char*>(&status), 1)) {
        outError = "Socket closed, no reply";
        return false;
    }

    // Initialize running checksum including the status byte
    uint32_t computedChecksum = 0;
    computedChecksum = (computedChecksum * 33) + static_cast<unsigned char>(status);

    vector<char> bodyBytes;
    char buffer[IO_BUFFER_SIZE];

    // Trailer tracker to hold back the last 4 bytes (the received checksum)
    char tailBuffer[4];
    size_t tailLen = 0;

    while (true) {
        ssize_t bytesRead = recv(sock, buffer, sizeof(buffer), 0);
        if (bytesRead <= 0) break;

        for (ssize_t i = 0; i < bytesRead; ++i) {
            char currentByte = buffer[i];

            // If tailBuffer is full, the oldest byte belongs to the body
            if (tailLen == 4) {
                computedChecksum = (computedChecksum * 33) + static_cast<unsigned char>(tailBuffer[0]);
                bodyBytes.push_back(tailBuffer[0]);

                // Shift tail buffer left
                tailBuffer[0] = tailBuffer[1];
                tailBuffer[1] = tailBuffer[2];
                tailBuffer[2] = tailBuffer[3];
                tailBuffer[3] = currentByte;
            }
            else {
                tailBuffer[tailLen++] = currentByte;
            }
        }
    }

    // If we didn't even get 4 bytes for the checksum trailer, response is corrupted
    if (tailLen < 4) {
        outError = "response corrupted";
        return false;
    }

    // Extract the 4-byte received checksum from the tail buffer
    uint32_t receivedChecksum = 0;
    memcpy(&receivedChecksum, tailBuffer, 4);

    // Verify trailer checksum
    if (computedChecksum != receivedChecksum) {
        outError = "checksum mismatch, response corrupted";
        return false;
    }

    // Handle status responses
    if (status == 0x01) {
        // Status 1: Payload is an error message[cite: 8]
        outError = string(bodyBytes.begin(), bodyBytes.end());
        return false;
    }
    else {
        // Status 0: Payload is the .tdbg file[cite: 8]
        FILE* f = fopen(outTdbgPath, "wb");
        if (!f) {
            outError = "Failed to create local .tdbg file";
            return false;
        }
        if (!bodyBytes.empty()) {
            fwrite(bodyBytes.data(), 1, bodyBytes.size(), f);
        }
        fclose(f);
        return true;
    }
}

// =============================================================================================
// PART B: READING THE .tdbg FILE
// File layout (written by Phase 1):
//   header | snapshot 0 | snapshot 1 | ... | index (one 8 byte offset per snapshot)
// The index lets us jump straight to any step without reading the steps before it.
// =============================================================================================

bool openTdbg(const char* path, TdbgReader& r)
{
    // Open binary file for reading
    FILE* f = fopen(path, "rb");
    if (!f) return false;

    // 1. Read the TTDBHeader
    if (fread(&r.header, sizeof(TTDBHeader), 1, f) != 1) {
        fclose(f);
        return false;
    }

    // Verify magic bytes "TTDB"
    if (r.header.magic[0] != 'T' || r.header.magic[1] != 'T' ||
        r.header.magic[2] != 'D' || r.header.magic[3] != 'B') {
        fclose(f);
        return false;
    }

    // 2. Seek to the index offset trailer specified in the header
    if (fseek(f, r.header.indexOffset, SEEK_SET) != 0) {
        fclose(f);
        return false;
    }

    // 3. Read all snapshot file offsets into the vector index
    // There is one 8-byte int64_t offset per step/snapshot
    r.index.resize(r.header.stepCount);
    if (r.header.stepCount > 0) {
        size_t readCount = fread(r.index.data(), sizeof(int64_t), r.header.stepCount, f);
        if (readCount != static_cast<size_t>(r.header.stepCount)) {
            fclose(f);
            return false;
        }
    }

    // Store the file descriptor safely in file_index (using ssize_t as handle/descriptor)
    // Note: Alternatively, you can store FILE* if you prefer standard C file I/O across reads.
    // Let's store the file pointer fileno or manage it per-read. A clean approach for readSnapshotAt 
    // is to reopen or use a shared FILE* handle. Let's keep file pointer tracking simple:
    r.file_index = reinterpret_cast<ssize_t>(f);

    return true;
}

void closeTdbg(TdbgReader& r)
{
    if (r.file_index != 0) {
        FILE* f = reinterpret_cast<FILE*>(r.file_index);
        if (f) {
            fclose(f);
        }
        r.file_index = 0;
    }
    r.index.clear();
}

Snapshot* readSnapshotAt(TdbgReader& r, int32_t step)
{
    // Validate step bounds (steps are typically 0-indexed or 1-indexed depending on your setup)
    if (step < 0 || step >= r.header.stepCount) {
        return nullptr;
    }

    FILE* f = reinterpret_cast<FILE*>(r.file_index);
    if (!f) return nullptr;

    // Get the exact file offset for this step from the dense index trailer
    int64_t offset = r.index[step];

    // Seek to the snapshot position
    if (fseek(f, offset, SEEK_SET) != 0) {
        return nullptr;
    }

    // Allocate a new Snapshot on the heap
    Snapshot* snap = new Snapshot();

    // Deserialize the Snapshot struct from disk
    if (fread(snap, sizeof(Snapshot), 1, f) != 1) {
        delete snap;
        return nullptr;
    }

    return snap;
}

// =============================================================================================
// PART C: THE SESSION IN MEMORY
// There is one DebugSession variable, created in main() and passed to every command by reference.
// =============================================================================================

void initSession(DebugSession& s)
{
    s.active_flag = 0;
    s.currentStep = 0;
    // TdbgReader initialization defaults can be left empty
}

void closeSession(DebugSession& s)
{
    // If a session is active, close the reader and free file/index resources
    if (s.active_flag) {
        closeTdbg(s.reader);
        s.active_flag = 0;
    }
    s.currentStep = 0;
}

// =============================================================================================
// PART D: THE COMMANDS
// =============================================================================================

void printSnapshot(int32_t step, int32_t totalSteps, const Snapshot &s); // defined in Part E

bool showCurrent(DebugSession& s)
{
    // Read the snapshot at the current step
    Snapshot* snap = readSnapshotAt(s.reader, s.currentStep);
    if (!snap) {
        cout << "damaged .tdbg file" << endl;
        return false;
    }

    // Print total steps from reader header
    printSnapshot(s.currentStep + 1, s.reader.header.stepCount, *snap);
    delete snap;
    return true;
}

bool moveBy(DebugSession& s, int32_t delta)
{
    if (!s.active_flag) {
        cout << "No active session. Use 'start <source>' first." << endl;
        return false;
    }

    int64_t targetStep = s.currentStep + delta;

    // Bounds check against total steps
    if (targetStep < 0) {
        cout << "Already at the first step." << endl;
        return false;
    }
    if (targetStep >= s.reader.header.stepCount) {
        cout << "Already at the final step (total steps: " << s.reader.header.stepCount << ")." << endl;
        return false;
    }

    s.currentStep = targetStep;
    return showCurrent(s);
}

bool cmdStart(DebugSession& s, const string& sourcePath)
{
    // 1. Connect to Load Balancer and request debug file
    int sock = connectToHost(LB_HOST.c_str(), LB_PORT);
    if (sock < 0) {
        cout << "Failed to connect to load balancer at " << LB_HOST << ":" << LB_PORT << endl;
        return false;
    }

    if (!uploadSource(sock, sourcePath.c_str())) {
        cout << "Failed to upload source file." << endl;
        #ifdef _WIN32
                closesocket(sock);
        #else
                close(sock);
        #endif
        return false;
    }

    string errorMsg;
    bool success = receiveResponse(sock, TDBG_FILE, errorMsg);

        #ifdef _WIN32
            closesocket(sock);
        #else
            close(sock);
        #endif

    if (!success) {
        cout << "Error: " << errorMsg << endl;
        return false; // Keep old session as it was
    }

    // 2. Open the newly downloaded .tdbg file into a NEW local TdbgReader
    TdbgReader newReader;
    if (!openTdbg(TDBG_FILE, newReader)) {
        cout << "server sent a damaged .tdbg file" << endl;
        return false; // Keep old session safe
    }

    // 3. Close the old reader if active, swap in the new reader
    if (s.active_flag) {
        closeTdbg(s.reader);
    }

    s.reader = newReader;
    s.currentStep = 0;
    s.active_flag = 1;

    // 4. Show step 1
    return showCurrent(s);
}

bool cmdNext(DebugSession& s)
{
    return moveBy(s, 1);
}

bool cmdPrv(DebugSession& s)
{
    return moveBy(s, -1);
}

bool cmdJmpNext(DebugSession& s, int32_t n)
{
    return moveBy(s, n);
}

bool cmdJmpPrv(DebugSession& s, int32_t n)
{
    return moveBy(s, -n);
}
// =============================================================================================
// PART E: PRINTING
// =============================================================================================

void printSnapshot(int32_t step, int32_t totalSteps, const Snapshot& s)
{
    cout << "\n========================================" << endl;
    cout << " STEP " << step << " of " << totalSteps << " " << endl;
    cout << "========================================" << endl;
    cout << "Stack Depth: " << s.stackDepth << endl;

    for (int32_t i = 0; i < s.stackDepth; ++i) {
        const Frame& f = s.callStack[i];
        cout << "  [" << i << "] Function: " << f.func_name << " (Return Line: " << f.returnLine << ")" << endl;

        // Print arguments
        for (int32_t argIdx = 0; argIdx < f.argc; ++argIdx) {
            cout << "      Arg: " << f.argv[argIdx].name << " = " << f.argv[argIdx].value << endl;
        }

        // Print local variables
        for (int32_t locIdx = 0; locIdx < f.localCount; ++locIdx) {
            cout << "      Local: " << f.locals[locIdx].name << " = " << f.locals[locIdx].value << endl;
        }
    }
    cout << "----------------------------------------" << endl;
}

void printHelp()
{
    cout << "Available Commands:" << endl;
    cout << "  start <source_file>  - Upload source code and start debugging session" << endl;
    cout << "  next                 - Move forward 1 step" << endl;
    cout << "  prv                  - Move backward 1 step" << endl;
    cout << "  jmp next <n>         - Jump forward n steps" << endl;
    cout << "  jmp prv <n>          - Jump backward n steps" << endl;
    cout << "  help                 - Show this help text" << endl;
    cout << "  quit (or exit)       - Exit the debugger" << endl;
}
// =============================================================================================
// PART F: THE INFINITE LOOP
// =============================================================================================



bool runCommand(DebugSession& s, const string& line, bool& quitRequested)
{
    stringstream ss(line);
    string token;
    vector<string> words;

    while (ss >> token) {
        words.push_back(token);
    }

    if (words.empty()) return true;

    // Optional: Drop leading "ttdb" prefix if typed by user
    size_t startIdx = 0;
    if (words[0] == PROGRAM_NAME) {
        startIdx = 1;
    }

    if (startIdx >= words.size()) return true;

    string cmd = words[startIdx];

    if (cmd == "help") {
        printHelp();
        return true;
    }
    else if (cmd == "quit" || cmd == "exit") {
        quitRequested = true;
        return true;
    }
    else if (cmd == "start") {
        if (startIdx + 1 < words.size()) {
            return cmdStart(s, words[startIdx + 1]);
        }
        else {
            cout << "Usage: start <source_file_path>" << endl;
            return false;
        }
    }
    else if (cmd == "next") {
        return cmdNext(s);
    }
    else if (cmd == "prv") {
        return cmdPrv(s);
    }
    else if (cmd == "jmp") {
        if (startIdx + 2 < words.size()) {
            string direction = words[startIdx + 1];
            int32_t n = stoi(words[startIdx + 2]);
            if (direction == "next") {
                return cmdJmpNext(s, n);
            }
            else if (direction == "prv") {
                return cmdJmpPrv(s, n);
            }
        }
        cout << "Usage: jmp next <n> OR jmp prv <n>" << endl;
        return false;
    }

    cout << "Unknown command. Type 'help' for options." << endl;
    printHelp();
    return false;
}

int main(int argc, char* argv[])
{
    // Handle command-line arguments for host/port if provided
    if (argc >= 2) {
        LB_HOST = argv[1];
    }
    if (argc >= 3) {
        LB_PORT = stoi(argv[2]);
    }

    DebugSession session;
    initSession(session);

    cout << "========================================" << endl;
    cout << "    TIME-TRAVEL DEBUGGER CLIENT (TTDB)  " << endl;
    cout << "========================================" << endl;
    printHelp();

    string inputLine;
    bool quitRequested = false;

    while (!quitRequested) {
        cout << PROMPT;
        if (!getline(cin, inputLine)) {
            break; // End of input stream (EOF)
        }

        runCommand(session, inputLine, quitRequested);
    }

    closeSession(session);
    cout << "Exiting TTDB. Goodbye!" << endl;
    return 0;
}