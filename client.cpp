// ======================= TIME-TRAVEL DEBUGGER - CLIENT =======================

#include <iostream>
#include <string>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <sstream>
#include <unistd.h>
#include <signal.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "helper.h"
using namespace std;

// ---- Constants ----
const char *PROGRAM_NAME = "ttdb";
const char *PROMPT = "ttdb> ";
const char *TDBG_FILE = "ttdb_last.tdbg";
const int MAX_JUMP = 1000000000;
string LB_HOST = "127.0.0.1";
int LB_PORT = 5000;

// ---- Structs only the client needs ----
struct TdbgReader
{
    FILE *fp;
    TTDBHeader header;
    vector<int64_t> index;
};

struct DebugSession
{
    bool active;
    TdbgReader reader;
    int64_t currentStep;
};

// =============================================================================================
// PART A: TALKING TO THE LOAD BALANCER
// =============================================================================================

bool recvAll(int sock, char *buf, size_t n)
{
    size_t got = 0;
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

    uint8_t trailer[4];
    trailer[0] = (uint8_t)(sum & 0xFFU);
    trailer[1] = (uint8_t)((sum >> 8) & 0xFFU);
    trailer[2] = (uint8_t)((sum >> 16) & 0xFFU);
    trailer[3] = (uint8_t)((sum >> 24) & 0xFFU);

    if (!sendAll(sock, (const char *)trailer, 4))
    {
        return false;
    }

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

    TrailerChecker checker;
    checker.reset();
    char statusByte = (char)status;
    checker.sum = addChecksum(checker.sum, &statusByte, 1);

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

bool requestDebugFile(const string &sourcePath, const char *outTdbgPath, string &outError)
{
    int sock = connectToHost(LB_HOST.c_str(), LB_PORT);
    if (sock < 0)
    {
        outError = "failed to connect to load balancer";
        return false;
    }

    if (!uploadSource(sock, sourcePath.c_str()))
    {
        close(sock);
        outError = "failed to upload source file";
        return false;
    }

    bool ok = receiveResponse(sock, outTdbgPath, outError);
    close(sock);
    return ok;
}

// =============================================================================================
// PART B: READING THE .tdbg FILE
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

    TTDBHeader hdr;
    if (fread(&hdr, sizeof(TTDBHeader), 1, fp) != 1)
    {
        fclose(fp);
        return false;
    }

    if (memcmp(hdr.magic, "TTDB", 4) != 0 || hdr.version != 2 ||
        hdr.stepCount <= 0 || hdr.indexOffset < (int64_t)sizeof(TTDBHeader))
    {
        fclose(fp);
        return false;
    }

    if (fseek(fp, (long)hdr.indexOffset, SEEK_SET) != 0)
    {
        fclose(fp);
        return false;
    }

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

bool readBounded(FILE *fp, void *value, size_t size, int64_t endOffset)
{
    long position = ftell(fp);
    if (position < 0 || (int64_t)position > endOffset ||
        size > (uint64_t)(endOffset - (int64_t)position))
    {
        return false;
    }
    return fread(value, 1, size, fp) == size;
}

bool readString(FILE *fp, string &value, int64_t endOffset)
{
    int32_t length = 0;
    if (!readBounded(fp, &length, sizeof(length), endOffset) ||
        length < 0 || length > 1024 * 1024)
    {
        return false;
    }

    value.resize((size_t)length);
    return length == 0 || readBounded(fp, &value[0], (size_t)length, endOffset);
}

Snapshot *readSnapshotAt(TdbgReader &r, int32_t step)
{
    if (r.fp == NULL || step < 0 || step >= r.header.stepCount)
    {
        return NULL;
    }

    int64_t offset = r.index[(size_t)step];
    if (offset < (int64_t)sizeof(TTDBHeader) || offset >= r.header.indexOffset ||
        fseek(r.fp, (long)offset, SEEK_SET) != 0)
    {
        return NULL;
    }

    Snapshot *snap = new Snapshot{};
    int32_t stackDepth = 0;
    if (!readBounded(r.fp, &stackDepth, sizeof(stackDepth), r.header.indexOffset) ||
        stackDepth < 0 || stackDepth > MAX_STACK_DEPTH)
    {
        delete snap;
        return NULL;
    }
    snap->stackDepth = stackDepth;

    for (int32_t i = 0; i < stackDepth; i++)
    {
        Frame &frame = snap->callStack[i];
        int32_t argc = 0;
        if (!readString(r.fp, frame.func_name, r.header.indexOffset) ||
            !readBounded(r.fp, &argc, sizeof(argc), r.header.indexOffset) ||
            argc < 0 || argc > MAX_VARS_PER_FRAME)
        {
            delete snap;
            return NULL;
        }
        frame.argc = argc;

        for (int32_t a = 0; a < argc; a++)
        {
            if (!readString(r.fp, frame.argv[a].name, r.header.indexOffset) ||
                !readBounded(r.fp, &frame.argv[a].value, sizeof(int32_t), r.header.indexOffset))
            {
                delete snap;
                return NULL;
            }
        }

        int32_t localCount = 0;
        if (!readBounded(r.fp, &frame.returnLine, sizeof(frame.returnLine), r.header.indexOffset) ||
            !readBounded(r.fp, &localCount, sizeof(localCount), r.header.indexOffset) ||
            localCount < 0 || localCount > MAX_VARS_PER_FRAME)
        {
            delete snap;
            return NULL;
        }
        frame.localCount = localCount;

        for (int32_t v = 0; v < localCount; v++)
        {
            if (!readString(r.fp, frame.locals[v].name, r.header.indexOffset) ||
                !readBounded(r.fp, &frame.locals[v].value, sizeof(int32_t), r.header.indexOffset))
            {
                delete snap;
                return NULL;
            }
        }
    }

    return snap;
}

// =============================================================================================
// PART C: THE SESSION IN MEMORY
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

void printSnapshot(int32_t step, int32_t totalSteps, const Snapshot &s);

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
    string err;
    if (!requestDebugFile(sourcePath, TDBG_FILE, err))
    {
        cout << err << "\n";
        return false;
    }

    TdbgReader newReader;
    newReader.fp = NULL;
    newReader.index.clear();
    if (!openTdbg(TDBG_FILE, newReader))
    {
        cout << "server sent a damaged .tdbg file\n";
        return false;
    }

    closeSession(s);
    s.reader = newReader;
    s.currentStep = 0;
    s.active = true;

    return showCurrent(s);
}

bool cmdNext(DebugSession &s) { return moveBy(s, 1); }
bool cmdPrv(DebugSession &s) { return moveBy(s, -1); }
bool cmdJmpNext(DebugSession &s, int32_t n) { return moveBy(s, n); }
bool cmdJmpPrv(DebugSession &s, int32_t n) { return moveBy(s, -n); }

// =============================================================================================
// PART E: PRINTING
// =============================================================================================

void printSnapshot(int32_t step, int32_t totalSteps, const Snapshot &s)
{
    cout << "Step " << (step + 1) << " / " << totalSteps
         << " (depth=" << s.stackDepth << ")\n";

    for (int32_t i = 0; i < s.stackDepth; i++)
    {
        const Frame &f = s.callStack[i];
        cout << "  [" << i << "] " << f.func_name
             << " (ret=" << f.returnLine << ")";

        if (f.argc > 0)
        {
            cout << " args:";
            for (int32_t a = 0; a < f.argc; a++)
            {
                cout << " " << f.argv[a].name << "=" << f.argv[a].value;
            }
        }

        if (f.localCount > 0)
        {
            cout << " locals:";
            for (int32_t j = 0; j < f.localCount; j++)
            {
                cout << " " << f.locals[j].name << "=" << f.locals[j].value;
            }
        }
        cout << "\n";
    }
}

void printHelp()
{
    cout << "Commands:\n"
         << "  start <source.bin>   Upload source and start debugging\n"
         << "  next                 Step forward by 1\n"
         << "  prv                  Step backward by 1\n"
         << "  jmp next <n>         Jump forward by n steps\n"
         << "  jmp prv <n>          Jump backward by n steps\n"
         << "  help                 Show this help\n"
         << "  quit                 Exit\n";
}

// =============================================================================================
// PART F: THE INFINITE LOOP
// =============================================================================================

bool runCommand(DebugSession &s, const string &line, bool &quitRequested)
{
    istringstream iss(line);
    vector<string> words;
    string word;

    while (iss >> word)
    {
        words.push_back(word);
    }

    if (words.empty())
    {
        return false;
    }

    if (words[0] == "ttdb")
    {
        words.erase(words.begin());
        if (words.empty())
        {
            return false;
        }
    }

    const string &cmd = words[0];

    if (cmd == "start")
    {
        if (words.size() != 2)
        {
            cout << "unknown command\n";
            printHelp();
            return false;
        }
        return cmdStart(s, words[1]);
    }

    if (cmd == "next")
    {
        if (words.size() != 1)
        {
            cout << "unknown command\n";
            printHelp();
            return false;
        }
        return cmdNext(s);
    }

    if (cmd == "prv")
    {
        if (words.size() != 1)
        {
            cout << "unknown command\n";
            printHelp();
            return false;
        }
        return cmdPrv(s);
    }

    if (cmd == "jmp")
    {
        if (words.size() != 3)
        {
            cout << "unknown command\n";
            printHelp();
            return false;
        }

        for (size_t i = 0; i < words[2].size(); i++)
        {
            if (words[2][i] < '0' || words[2][i] > '9')
            {
                cout << "unknown command\n";
                printHelp();
                return false;
            }
        }

        int32_t n = atoi(words[2].c_str());
        if (n <= 0 || n > MAX_JUMP)
        {
            cout << "unknown command\n";
            printHelp();
            return false;
        }

        if (words[1] == "next")
        {
            return cmdJmpNext(s, n);
        }
        if (words[1] == "prv")
        {
            return cmdJmpPrv(s, n);
        }

        cout << "unknown command\n";
        printHelp();
        return false;
    }

    if (cmd == "help")
    {
        if (words.size() != 1)
        {
            cout << "unknown command\n";
            printHelp();
            return false;
        }
        printHelp();
        return true;
    }

    if (cmd == "quit" || cmd == "exit")
    {
        if (words.size() != 1)
        {
            cout << "unknown command\n";
            printHelp();
            return false;
        }
        quitRequested = true;
        return true;
    }

    cout << "unknown command\n";
    printHelp();
    return false;
}

int main(int argc, char *argv[])
{
    if (argc >= 2)
    {
        LB_HOST = argv[1];
    }
    if (argc >= 3)
    {
        LB_PORT = atoi(argv[2]);
    }

    DebugSession session;
    initSession(session);

    cout << PROGRAM_NAME << " ready (host=" << LB_HOST << ", port=" << LB_PORT << ")\n";
    printHelp();

    bool quitRequested = false;
    string line;

    while (!quitRequested)
    {
        cout << PROMPT;
        if (!getline(cin, line))
        {
            break;
        }
        runCommand(session, line, quitRequested);
    }

    closeSession(session);
    return 0;
}