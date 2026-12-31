client.cpp
100%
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
#include <string>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <signal.h>
#include <vector>
#include <sys/socket.h>
#include "helper.h"
using namespace std;

// ---- Constants ----
const char *PROGRAM_NAME = "ttdb";
const char *PROMPT = "ttdb> ";
const int IO_BUFFER_SIZE = 64 * 1024;     // fixed buffer for streaming files to and from the socket
const char *TDBG_FILE = "ttdb_last.tdbg"; // where the downloaded .tdbg is saved
const int MAX_JUMP = 1000000000;          // biggest n accepted by jmp
string LB_HOST = "127.0.0.1";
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
    int64_t returnLine;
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

bool recvAll(int sock, char *buf, size_t n)
{
    size_t got = 0;

    // Loop until all n bytes are read or EOF/error occurs
    while (got < n)
    {
        ssize_t rc = recv(sock, buf + got, n - got, 0);
        if (rc <= 0)
        {
            return false;
        }
        got = got + (size_t)rc;
    }

    return true;
}

bool sendAll(int sock, const char *buf, size_t n)
{
    size_t sent = 0;

    // Loop until all n bytes are sent (MSG_NOSIGNAL avoids SIGPIPE on Linux/WSL)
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

int connectToHost(const char *host, int port)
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

    if (inet_pton(AF_INET, host, &addr.sin_addr) <= 0)
    {
        close(sock);
        return -1;
    }

    if (connect(sock, (sockaddr *)&addr, sizeof(addr)) < 0)
    {
        close(sock);
        return -1;
    }

    return sock;
}

bool uploadSource(int sock, const char *sourcePath)
{
    FILE *fp = fopen(sourcePath, "rb");
    if (fp == NULL)
    {
        return false;
    }

    char buf[IO_BUFFER_SIZE];
    uint32_t sum = 0;

    // Stream file in chunks while computing checksum and sending bytes
    while (true)
    {
        size_t n = fread(buf, 1, sizeof(buf), fp);
        if (n == 0)
        {
            break;
        }

        sum = addChecksum(sum, buf, n);
        if (!sendAll(sock, buf, n))
        {
            fclose(fp);
            return false;
        }
    }

    fclose(fp);

    // Append little-endian 4-byte checksum trailer
    uint8_t trailer[4];
    trailer[0] = (uint8_t)(sum & 0xFFU);
    trailer[1] = (uint8_t)((sum >> 8) & 0xFFU);
    trailer[2] = (uint8_t)((sum >> 16) & 0xFFU);
    trailer[3] = (uint8_t)((sum >> 24) & 0xFFU);

    if (!sendAll(sock, (const char *)trailer, 4))
    {
        return false;
    }

    // Half-close write side so the load balancer/server sees EOF on upload
    shutdown(sock, SHUT_WR);
    return true;
}

bool receiveResponse(int sock, const char *outTdbgPath, string &outError)
{
    outError.clear();

    uint8_t status = 0;
    if (!recvAll(sock, (char *)&status, 1))
    {
        outError = "connection closed before reply";
        return false;
    }

    FILE *outFp = NULL;
    if (status == 0)
    {
        outFp = fopen(outTdbgPath, "wb");
        if (outFp == NULL)
        {
            outError = "cannot create output .tdbg file";
            return false;
        }
    }

    // Feed status byte first so the checksum covers [status][payload]
    TrailerChecker checker;
    checker.reset();
    char statusByte = (char)status;
    string ignored;
    checker.feed(&statusByte, 1, ignored);

    char buf[IO_BUFFER_SIZE];
    while (true)
    {
        ssize_t n = recv(sock, buf, sizeof(buf), 0);
        if (n < 0)
        {
            if (outFp != NULL)
            {
                fclose(outFp);
                remove(outTdbgPath);
            }
            outError = "network error while reading reply";
            return false;
        }
        if (n == 0)
        {
            break;
        }

        string bodyChunk;
        checker.feed(buf, (size_t)n, bodyChunk);

        if (!bodyChunk.empty())
        {
            if (status == 0)
            {
                fwrite(bodyChunk.data(), 1, bodyChunk.size(), outFp);
            }
            else
            {
                outError = outError + bodyChunk;
            }
        }
    }

    if (outFp != NULL)
    {
        fclose(outFp);
    }

    // Verify the trailing 4-byte checksum against all bytes before it
    if (!checker.verify())
    {
        if (status == 0)
        {
            remove(outTdbgPath);
        }
        outError = "checksum mismatch, response corrupted";
        return false;
    }

    if (status != 0)
    {
        if (outError.empty())
        {
            outError = "server returned an error";
        }
        return false;
    }

    return true;
}

// =============================================================================================
// PART B: READING THE .tdbg FILE
// File layout (written by Phase 1):
//   header | snapshot 0 | snapshot 1 | ... | index (one 8 byte offset per snapshot)
// The index lets us jump straight to any step without reading the steps before it.
// =============================================================================================

bool openTdbg(const char *path, TdbgReader &r)
{
    r.fp = NULL;
    r.index.clear();

    FILE *fp = fopen(path, "rb");
    if (fp == NULL)
    {
        return false;
    }

    // 1. Read and validate TTDBHeader
    TTDBHeader hdr;
    if (fread(&hdr, sizeof(TTDBHeader), 1, fp) != 1)
    {
        fclose(fp);
        return false;
    }

    if (memcmp(hdr.magic, "TTDB", 4) != 0 || hdr.stepCount <= 0 || hdr.indexOffset < 0)
    {
        fclose(fp);
        return false;
    }

    // 2. Jump to the index table at the end of the file
    if (fseek(fp, (long)hdr.indexOffset, SEEK_SET) != 0)
    {
        fclose(fp);
        return false;
    }

    // 3. Read all step byte offsets into r.index
    r.index.resize((size_t)hdr.stepCount);
    size_t readCount = fread(r.index.data(), sizeof(int64_t), (size_t)hdr.stepCount, fp);
    if (readCount != (size_t)hdr.stepCount)
    {
        r.index.clear();
        fclose(fp);
        return false;
    }

    r.fp = fp;
    r.header = hdr;
    return true;
}

void closeTdbg(TdbgReader &r)
{
    r.index.clear();
    if (r.fp != NULL)
    {
        fclose(r.fp);
        r.fp = NULL;
    }
}

Snapshot *readSnapshotAt(TdbgReader &r, int32_t step)
{
    if (r.fp == NULL || step < 0 || step >= r.header.stepCount)
    {
        return NULL;
    }

    int64_t offset = r.index[(size_t)step];
    if (offset < 0 || fseek(r.fp, (long)offset, SEEK_SET) != 0)
    {
        return NULL;
    }

    Snapshot *snap = new Snapshot;
    if (fread(snap, sizeof(Snapshot), 1, r.fp) != 1)
    {
        delete snap;
        return NULL;
    }

    return snap;
}


// =============================================================================================
// PART C: THE SESSION IN MEMORY
// There is one DebugSession variable, created in main() and passed to every command by reference.
// =============================================================================================

void initSession(DebugSession &s)
{
    s.active = false;
    s.reader.fp = NULL;
    s.reader.index.clear();
    s.currentStep = 0;
}

void closeSession(DebugSession &s)
{
    if (s.active)
    {
        closeTdbg(s.reader);
        s.active = false;
    }
    s.currentStep = 0;
}

// =============================================================================================
// PART D: THE COMMANDS
// =============================================================================================

void printSnapshot(int32_t step, int32_t totalSteps, const Snapshot &s); // defined in Part E

bool showCurrent(DebugSession &s)
{
    Snapshot *snap = readSnapshotAt(s.reader, (int32_t)s.currentStep);
    if (snap == NULL)
    {
        cout << "damaged .tdbg file\n";
        return false;
    }

    printSnapshot((int32_t)s.currentStep, s.reader.header.stepCount, *snap);
    delete snap;
    return true;
}

bool moveBy(DebugSession &s, int32_t delta)
{
    if (!s.active)
    {
        cout << "no active session; run start <file> first\n";
        return false;
    }

    // Clamp inside [0, stepCount - 1] so next/prv/jmp never read out of bounds
    int64_t nextStep = s.currentStep + (int64_t)delta;
    if (nextStep < 0)
    {
        nextStep = 0;
    }
    if (nextStep >= s.reader.header.stepCount)
    {
        nextStep = s.reader.header.stepCount - 1;
    }

    s.currentStep = nextStep;
    return showCurrent(s);
}

bool cmdStart(DebugSession &s, const string &sourcePath)
{
    // 1. Download fresh .tdbg via load balancer
    string err;
    if (!requestDebugFile(sourcePath, TDBG_FILE, err))
    {
        cout << err << "\n";
        return false;
    }

    // 2. Validate in a separate reader before touching the active session
    TdbgReader newReader;
    newReader.fp = NULL;
    newReader.index.clear();
    if (!openTdbg(TDBG_FILE, newReader))
    {
        cout << "server sent a damaged .tdbg file\n";
        return false;
    }

    // 3. Swap into s only after the new file is open and verified
    closeSession(s);
    s.reader = newReader;
    s.currentStep = 0;
    s.active = true;

    return showCurrent(s);
}

bool cmdNext(DebugSession &s)
{
    return moveBy(s, 1);
}

bool cmdPrv(DebugSession &s)
{
    return moveBy(s, -1);
}

bool cmdJmpNext(DebugSession &s, int32_t n)
{
    return moveBy(s, n);
}

bool cmdJmpPrv(DebugSession &s, int32_t n)
{
    return moveBy(s, -n);
}

// =============================================================================================
// PART E: PRINTING
// =============================================================================================

void printSnapshot(int32_t step, int32_t totalSteps, const Snapshot &s)
{
}
void printHelp()
{
    // Print the commands
}

// =============================================================================================
// PART F: THE INFINITE LOOP
// =============================================================================================

bool runCommand(DebugSession &s, const string &line, bool &quitRequested)
{
    // 1. Split the line into words.
    // 2. If the first word is "ttdb", drop it.
    // 3. Match the first word:
    //      start      -> needs a path after it, then cmdStart
    //      next       -> no more words, then cmdNext
    //      prv        -> no more words, then cmdPrv
    //      jmp        -> second word "next" or "prv", third word a positive number ,
    //                    then cmdJmpNext or cmdJmpPrv
    //      help       -> printHelp
    //      quit, exit -> set quitRequested = true
    // 4. For anything else, or a wrong number of words, print "unknown command" and the help text, and return false.
}
int main(int argc, char *argv[])
{
    // you get string LB_HOST and int LB_PORT = 0 in arguments of this main function. 

    // DebugSession session; initSession(session);
    // Print a short welcome and the help text.
    //
    // Infinite loop:
    //   if quitRequested, break
    //
    // After the loop: closeSession(session) and return 0.
    // Never exit the loop because of an error. Only quit or the end of the input leaves it.

}
Displaying client.cpp.Next