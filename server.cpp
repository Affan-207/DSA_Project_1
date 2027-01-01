// ======================= TIME-TRAVEL DEBUGGER - SERVER TEMPLATE =======================

// Pipeline this file implements, top to bottom:
//   0. Receive  -- stream the client's .trace bytes straight to source.bin on disk
//   1. Pass 0X0   -- validity check (FUNC/FUNC_END matching)
//   2. Pass 0X1   -- resolve(): copy EVERY source line into resolve.bin as [offset][size][string], then patch CALL targets.
//   3. Pass 0X2   -- execute resolve.bin: tokenize ONE line at a time, update the call stack, take a snapshot -> Timeline
//   4. Pass 0X3   -- serialize Timeline -> session.tdbg(header + snapshot records + dense index)


#include <iostream>
#include <string>
#include <cstdint>
#include <fstream>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
using namespace std;

// ---- Constants ----
const int32_t MAX_VARS_PER_FRAME = 16;
const int32_t MAX_STACK_DEPTH = 64;
const int32_t MAX_FUNCS = 128;
const int32_t MAX_TOKENS = MAX_VARS_PER_FRAME + 2; // kW + func_name + upto 16 params/args
const int32_t MAX_PATCHES = MAX_FUNCS * 4;
const uint64_t MAX_SOURCE_BYTES = 15ULL * 1024 * 1024; // sanity cap on the declared file length
const int32_t IO_BUFFER_SIZE = 64 * 1024;                  // fixed buffer for streaming to/from disk
const int32_t SOCKET_TIMEOUT_SEC = 5;                      // TODO: apply as SO_RCVTIMEO so a deadclient can't hang the server forever

// ---- Custom data structures

// Stack: back the live Call Stack during execution
template <typename T>
class Stack
{
    struct Node
    {
        T data;
        Node *next;
    };
    Node *top;
    int32_t count;

public:
    Stack()
    {
        // Start with an empty stack
        top = NULL;
        count = 0;
    }

    void push(const T &val)
    {
        // Do not exceed MAX_STACK_DEPTH
        if (count >= MAX_STACK_DEPTH)
        {
            return;
        }

        Node *node = new Node;
        node->data = val;
        node->next = top;
        top = node;
        count++;
    }

    T pop()
    {
        // Remove and return the top element
        Node *temp = top;
        T val = temp->data;
        top = top->next;
        delete temp;
        count--;
        return val;
    }

    T &peek()
    {
        // Return reference to the top element
        return top->data;
    }

    bool isEmpty()
    {
        return top == NULL;
    }

    int32_t depth()
    {
        return count;
    }

    int32_t snapshot_into(T out[], int32_t maxLen)
    {
        // Copy top-to-bottom into out[] up to maxLen
        Node *curr = top;
        int32_t written = 0;

        while (curr != NULL && written < maxLen)
        {
            out[written] = curr->data;
            curr = curr->next;
            written++;
        }

        return written;
    }
};


// Timeline : doubly linked list of Snapshots
struct Snapshot; // fwd declaration;
struct TimelineNode
{
    Snapshot *data;
    TimelineNode *next;
    TimelineNode *prev;
};

class Timeline
{
    TimelineNode *head, *tail;
    int32_t stepCount;

public:
    Timeline()
    {
        head = NULL;
        tail = NULL;
        stepCount = 0;
    }

    void record(Snapshot *s)
    {
        TimelineNode *node = new TimelineNode;
        node->data = s;
        node->next = NULL;
        node->prev = NULL;

        if (head == NULL)
        {
            head = node;
            tail = node;
        }
        else
        {
            tail->next = node;
            node->prev = tail;
            tail = node;
        }

        stepCount++;
    }

    TimelineNode *begin()
    {
        return head;
    }

    int32_t getStepCount()
    {
        return stepCount;
    }
};

// Core structs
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
#pragma pack(push, 1)
struct TTDBHeader
{
    char magic[4]; // "TTDB"
    int32_t version;
    int32_t stepCount;
    int64_t indexOffset;
};
#pragma pack(pop)
void writeHeader(FILE *f, const TTDBHeader &h)
{
    fwrite(h.magic, 1, 4, f);
    fwrite(&h.version, sizeof(int32_t), 1, f);
    fwrite(&h.stepCount, sizeof(int32_t), 1, f);
    fwrite(&h.indexOffset, sizeof(int64_t), 1, f);
}

// resolve.bin - bookkeeping
struct FuncEntry
{
    string funcName;
    int64_t byteOffsetInResolveBin; // where this function's FUNC header record sits
};
struct PendingPatch
{
    int64_t byteOffsetOfOffsetField; // where in resolve.bin to seek back and overwrite
    string targetFuncName;
};

//
//
//
// PASS 0x0: READING source.bin + VALIDITY CHECK
//
//
//

bool readSourceLine(ifstream &in, string &out)
{
    string line;

    // Read lines until a nonblank line is found
    while (getline(in, line))
    {
        // Check if the line has at least one non-space character
        bool hasChar = false;
        for (size_t i = 0; i < line.size(); i++)
        {
            if (line[i] != ' ' && line[i] != '\t' && line[i] != '\r' && line[i] != '\n')
            {
                hasChar = true;
                break;
            }
        }

        if (hasChar)
        {
            out = line;
            return true;
        }
    }

    return false;
}

string firstWord(const string &line)
{
    size_t i = 0;

    // Skip leading spaces
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t'))
    {
        i++;
    }

    size_t start = i;

    // Read until next space
    while (i < line.size() && line[i] != ' ' && line[i] != '\t')
    {
        i++;
    }

    return line.substr(start, i - start);
}

string secondWord(const string &line)
{
    size_t i = 0;

    // Skip leading spaces
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t'))
    {
        i++;
    }

    // Skip first word
    while (i < line.size() && line[i] != ' ' && line[i] != '\t')
    {
        i++;
    }

    // Skip spaces between first and second word
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t'))
    {
        i++;
    }

    size_t start = i;

    // Read second word
    while (i < line.size() && line[i] != ' ' && line[i] != '\t')
    {
        i++;
    }

    return line.substr(start, i - start);
}

bool validateProgram(const char *sourcePath)
{
    ifstream in(sourcePath);
    if (!in.is_open())
    {
        return false;
    }

    string line;
    bool insideFunc = false; // Tracks whether we are inside a func block

    while (readSourceLine(in, line))
    {
        string kw = firstWord(line);

        if (kw == "func")
        {
            // Reject nested func declarations
            if (insideFunc)
            {
                in.close();
                return false;
            }
            insideFunc = true;
        }
        else if (kw == "func_end")
        {
            // Reject func_end without a matching func
            if (!insideFunc)
            {
                in.close();
                return false;
            }
            insideFunc = false;
        }
    }

    in.close();

    // Reject if a func was never closed with func_end
    if (insideFunc)
    {
        return false;
    }

    return true;
}

//
//
//
// PASS 0x1: RESOLVE() -> resolve.bin
//
//
//

// PASS 0x1: RESOLVE() -> resolve.bin
int64_t writeResolveRecord(FILE *f, int64_t offsetField, const string &text)
{
    // Remember where this record starts in resolve.bin
    int64_t recordStart = ftell(f);

    // Size of the raw line text (4 bytes)
    int32_t strSize = (int32_t)text.size();

    // Write [offset(8B)][size(4B)][string]
    fwrite(&offsetField, sizeof(int64_t), 1, f);
    fwrite(&strSize, sizeof(int32_t), 1, f);
    if (strSize > 0)
    {
        fwrite(text.data(), 1, strSize, f);
    }

    return recordStart;
}

int64_t readResolveRecord(FILE *f, string &outText)
{
    int64_t offsetField = 0;
    int32_t strSize = 0;

    // Read offset (8B) and string size (4B)
    if (fread(&offsetField, sizeof(int64_t), 1, f) != 1)
    {
        return -1;
    }
    if (fread(&strSize, sizeof(int32_t), 1, f) != 1)
    {
        return -1;
    }

    // Read raw line text untouched
    outText.resize(strSize);
    if (strSize > 0)
    {
        if (fread(&outText[0], 1, strSize, f) != (size_t)strSize)
        {
            return -1;
        }
    }

    return offsetField;
}

int64_t resolveProgram(const char *sourcePath, const char *resolveBinPath)
{
    FuncEntry funcArray[MAX_FUNCS];
    int32_t funcCount = 0;
    PendingPatch patches[MAX_PATCHES];
    int32_t patchCount = 0;

    ifstream in(sourcePath);
    if (!in.is_open())
    {
        return -1;
    }

    // Open resolve.bin for reading and writing so we can patch CALL offsets later
    FILE *out = fopen(resolveBinPath, "w+b");
    if (out == NULL)
    {
        in.close();
        return -1;
    }

    string line;
    int64_t currentOffset = 0;

    // Step 1: Write every nonblank source line as a record and record funcs/calls
    while (readSourceLine(in, line))
    {
        int64_t recordPos = writeResolveRecord(out, currentOffset, line);

        string kw = firstWord(line);
        string name = secondWord(line);

        if (kw == "func")
        {
            if (funcCount < MAX_FUNCS)
            {
                funcArray[funcCount].funcName = name;
                funcArray[funcCount].byteOffsetInResolveBin = recordPos;
                funcCount++;
            }
        }
        else if (kw == "call")
        {
            if (patchCount < MAX_PATCHES)
            {
                patches[patchCount].byteOffsetOfOffsetField = recordPos;
                patches[patchCount].targetFuncName = name;
                patchCount++;
            }
        }

        // Advance offset using: offset + 8 + 4 + string_size
        currentOffset = currentOffset + 8 + 4 + (int64_t)line.size();
    }

    in.close();

    // Step 2: Patch every CALL's 8-byte offset field with its target function's offset
    for (int32_t i = 0; i < patchCount; i++)
    {
        int64_t targetOffset = -1;

        for (int32_t j = 0; j < funcCount; j++)
        {
            if (funcArray[j].funcName == patches[i].targetFuncName)
            {
                targetOffset = funcArray[j].byteOffsetInResolveBin;
                break;
            }
        }

        // Undefined function called
        if (targetOffset == -1)
        {
            fclose(out);
            return -1;
        }

        // Seek back to the record's offset field and overwrite it
        fseek(out, patches[i].byteOffsetOfOffsetField, SEEK_SET);
        fwrite(&targetOffset, sizeof(int64_t), 1, out);
    }

    fflush(out);
    fclose(out);

    // Step 3: Find and return main's byte offset
    for (int32_t i = 0; i < funcCount; i++)
    {
        if (funcArray[i].funcName == "main")
        {
            return funcArray[i].byteOffsetInResolveBin;
        }
    }

    // main does not exist
    return -1;
}

//
//
//
// PASS 0x2: EXECUTION (tokenization happens here)
//
//
//

// PASS 0x2: EXECUTION (tokenization happens here)
enum TokenType
{
    KEYWORD,
    IDENTIFIER,
    PARAM
};
struct Token
{
    TokenType type;
    string text;
};

int32_t tokenizeLine(const string &line, Token tokens[], int32_t maxTokens)
{
    int32_t count = 0;
    size_t i = 0;
    size_t n = line.size();

    while (i < n && count < maxTokens)
    {
        // Skip spaces and tabs
        while (i < n && (line[i] == ' ' || line[i] == '\t'))
        {
            i++;
        }
        if (i >= n)
        {
            break;
        }

        // Read one word
        size_t start = i;
        while (i < n && line[i] != ' ' && line[i] != '\t')
        {
            i++;
        }
        string word = line.substr(start, i - start);

        // Assign token type by position: 0 -> KEYWORD, 1 -> IDENTIFIER, 2+ -> PARAM
        if (count == 0)
        {
            tokens[count].type = KEYWORD;
        }
        else if (count == 1)
        {
            tokens[count].type = IDENTIFIER;
        }
        else
        {
            tokens[count].type = PARAM;
        }

        tokens[count].text = word;
        count++;
    }

    return count;
}

Snapshot *buildSnapshot(Stack<Frame> &callStack)
{
    Snapshot *snap = new Snapshot();
    snap->stackDepth = callStack.snapshot_into(snap->callStack, MAX_STACK_DEPTH);
    return snap;
}

// Convert a parameter into an integer: literal number or variable in current frame
int32_t readVal(Frame &f, const string &p)
{
    if (!p.empty() && ((p[0] >= '0' && p[0] <= '9') || p[0] == '-'))
    {
        return stoi(p);
    }

    for (int32_t i = 0; i < f.localCount; i++)
    {
        if (f.locals[i].name == p)
        {
            return f.locals[i].value;
        }
    }
    return 0;
}

void executeProgram(const char *resolveBinPath, int64_t mainOffset, Timeline &timeline)
{
    // 1. Initialize call stack and push main frame
    Stack<Frame> callStack;
    Frame mainFrame;
    mainFrame.func_name = "main";
    mainFrame.argc = 0;
    mainFrame.returnLine = -1;
    mainFrame.localCount = 0;
    callStack.push(mainFrame);

    FILE *f = fopen(resolveBinPath, "rb");
    if (f == NULL)
    {
        return;
    }

    // Start at main's record in resolve.bin
    fseek(f, mainOffset, SEEK_SET);

    string line;
    Token tokens[MAX_TOKENS];

    // 2. Read and execute one line at a time
    while (true)
    {
        int64_t targetOffset = readResolveRecord(f, line);
        if (targetOffset < 0)
        {
            break;
        }

        int32_t n = tokenizeLine(line, tokens, MAX_TOKENS);
        if (n == 0)
        {
            continue;
        }

        string kw = tokens[0].text;
        Frame &top = callStack.peek();

        if (kw == "set" || kw == "add" || kw == "sub" || kw == "mul" || kw == "div")
        {
            // Find variable in top frame, or create it with default 0
            int32_t idx = -1;
            for (int32_t i = 0; i < top.localCount; i++)
            {
                if (top.locals[i].name == tokens[1].text)
                {
                    idx = i;
                }
            }
            if (idx == -1)
            {
                idx = top.localCount;
                top.locals[idx].name = tokens[1].text;
                top.locals[idx].value = 0;
                top.localCount++;
            }

            // Apply operation using literal or variable value
            int32_t rhs = readVal(top, tokens[2].text);
            if (kw == "set") top.locals[idx].value = rhs;
            if (kw == "add") top.locals[idx].value += rhs;
            if (kw == "sub") top.locals[idx].value -= rhs;
            if (kw == "mul") top.locals[idx].value *= rhs;
            if (kw == "div" && rhs != 0) top.locals[idx].value /= rhs;

            // Record snapshot after each executed line
            timeline.record(buildSnapshot(callStack));
        }
        else if (kw == "call")
        {
            // Build callee frame and save return position
            Frame callee;
            callee.func_name = tokens[1].text;
            callee.argc = n - 2;
            callee.returnLine = ftell(f);
            callee.localCount = 0;

            // Pass arguments into callee locals (and keep param names in argv)
            for (int32_t p = 2; p < n; p++)
            {
                int32_t val = readVal(top, tokens[p].text);
                callee.argv[callee.localCount].name = tokens[p].text;
                callee.argv[callee.localCount].value = val;
                callee.locals[callee.localCount].name = tokens[p].text;
                callee.locals[callee.localCount].value = val;
                callee.localCount++;
            }

            // Push frame and jump to the patched function offset from Pass 0x1
            callStack.push(callee);
            fseek(f, targetOffset, SEEK_SET);
            timeline.record(buildSnapshot(callStack));
        }
        else if (kw == "func_end")
        {
            int64_t retPos = top.returnLine;
            Frame finished = callStack.pop();

            // Reflect updated first arg back into caller's matching variable
            if (!callStack.isEmpty() && finished.argc > 0)
            {
                Frame &caller = callStack.peek();
                for (int32_t i = 0; i < caller.localCount; i++)
                {
                    if (caller.locals[i].name == finished.argv[0].name)
                    {
                        caller.locals[i].value = finished.locals[0].value;
                    }
                }
            }

            // Record snapshot after returning, then stop if main finished
            timeline.record(buildSnapshot(callStack));
            if (callStack.isEmpty() || retPos < 0)
            {
                break;
            }
            fseek(f, retPos, SEEK_SET);
        }
    }

    fclose(f);
}

//
//
//
// PASS 0x3: SERIALIZE TIMELINE
//
//
//


void writeTdbg(Timeline &timeline, const char *tdbgPath)
{
    FILE *f = fopen(tdbgPath, "wb");
    if (f == NULL)
    {
        return;
    }

    int32_t stepCount = timeline.getStepCount();

    // 1. Placeholder for header (filled at the end once indexOffset is known)
    TTDBHeader header;
    header.magic[0] = 'T';
    header.magic[1] = 'T';
    header.magic[2] = 'D';
    header.magic[3] = 'B';
    header.version = 2;
    header.stepCount = stepCount;
    header.indexOffset = 0;
    writeHeader(f, header);

    // 2. Index array of size stepCount (stores starting offset of each snapshot)
    int64_t *indexTable = new int64_t[stepCount > 0 ? stepCount : 1];

    // 3. Write each snapshot while recording its byte offset
    int32_t idx = 0;
    TimelineNode *curr = timeline.begin();
    while (curr != NULL && idx < stepCount)
    {
        indexTable[idx] = ftell(f);
        Snapshot *snap = curr->data;

        fwrite(&snap->stackDepth, sizeof(int32_t), 1, f);
        for (int32_t i = 0; i < snap->stackDepth; i++)
        {
            Frame &frame = snap->callStack[i];

            // Write function name
            int32_t nameLen = (int32_t)frame.func_name.size();
            fwrite(&nameLen, sizeof(int32_t), 1, f);
            fwrite(frame.func_name.data(), 1, nameLen, f);

            // Write frame metadata and locals
            fwrite(&frame.argc, sizeof(int32_t), 1, f);
            for (int32_t a = 0; a < frame.argc; a++)
            {
                int32_t argLen = (int32_t)frame.argv[a].name.size();
                fwrite(&argLen, sizeof(int32_t), 1, f);
                fwrite(frame.argv[a].name.data(), 1, argLen, f);
                fwrite(&frame.argv[a].value, sizeof(int32_t), 1, f);
            }
            fwrite(&frame.returnLine, sizeof(int64_t), 1, f);
            fwrite(&frame.localCount, sizeof(int32_t), 1, f);

            for (int32_t v = 0; v < frame.localCount; v++)
            {
                Variable &var = frame.locals[v];
                int32_t varLen = (int32_t)var.name.size();
                fwrite(&varLen, sizeof(int32_t), 1, f);
                fwrite(var.name.data(), 1, varLen, f);
                fwrite(&var.value, sizeof(int32_t), 1, f);
            }
        }

        curr = curr->next;
        idx++;
    }

    // 4. Write the dense index trailer right after the snapshot stream
    int64_t indexOffset = ftell(f);
    if (stepCount > 0)
    {
        fwrite(indexTable, sizeof(int64_t), stepCount, f);
    }

    // 5. Seek back to offset 0 and update the header
    header.stepCount = idx;
    header.indexOffset = indexOffset;
    fseek(f, 0, SEEK_SET);
    writeHeader(f, header);

    delete[] indexTable;
    fclose(f);
}



// main section
uint32_t addChecksum(uint32_t sum, const char *buf, size_t n)
{
    for (size_t i = 0; i < n; i++)
    {
        sum += (uint8_t)buf[i];
    }
    return sum;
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
        sent += (size_t)rc;
    }
    return true;
}

bool recvSource(int sock)
{
    char buf[IO_BUFFER_SIZE];
    string upload;

    while (true)
    {
        ssize_t n = recv(sock, buf, sizeof(buf), 0);
        if (n <= 0)
        {
            break;
        }

        upload.append(buf, (size_t)n);
        if (upload.size() > MAX_SOURCE_BYTES + 4)
        {
            remove("source.bin");
            return false;
        }
    }

    if (upload.size() < 4)
    {
        remove("source.bin");
        return false;
    }

    size_t bodySize = upload.size() - 4;
    uint32_t sum = addChecksum(0, upload.data(), bodySize);
    const uint8_t *trailer = (const uint8_t *)upload.data() + bodySize;
    uint32_t expected =
        (uint32_t)trailer[0] |
        ((uint32_t)trailer[1] << 8) |
        ((uint32_t)trailer[2] << 16) |
        ((uint32_t)trailer[3] << 24);
    if (sum != expected)
    {
        remove("source.bin");
        return false;
    }

    FILE *fp = fopen("source.bin", "wb");
    if (fp == NULL)
    {
        return false;
    }
    fwrite(upload.data(), 1, bodySize, fp);
    fclose(fp);
    return true;
}

void sendError(int sock, const string &message)
{
    uint8_t status = 1;
    uint32_t sum = addChecksum(0, (const char *)&status, 1);
    sum = addChecksum(sum, message.data(), message.size());

    uint8_t trailer[4] = {
        (uint8_t)(sum & 0xFF),
        (uint8_t)((sum >> 8) & 0xFF),
        (uint8_t)((sum >> 16) & 0xFF),
        (uint8_t)((sum >> 24) & 0xFF)};

    sendAll(sock, (const char *)&status, 1);
    sendAll(sock, message.data(), message.size());
    sendAll(sock, (const char *)trailer, 4);
}

bool sendFile(int sock, const char *path)
{
    FILE *fp = fopen(path, "rb");
    if (fp == NULL)
    {
        return false;
    }

    uint8_t status = 0;
    uint32_t sum = addChecksum(0, (const char *)&status, 1);
    if (!sendAll(sock, (const char *)&status, 1))
    {
        fclose(fp);
        return false;
    }

    char buf[IO_BUFFER_SIZE];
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

    uint8_t trailer[4] = {
        (uint8_t)(sum & 0xFF),
        (uint8_t)((sum >> 8) & 0xFF),
        (uint8_t)((sum >> 16) & 0xFF),
        (uint8_t)((sum >> 24) & 0xFF)};
    return sendAll(sock, (const char *)trailer, 4);
}

int32_t main(int argc, char *argv[])
{
    int port = 5001;
    if (argc >= 2)
    {
        port = atoi(argv[1]);
    }

    int listenSock = socket(AF_INET, SOCK_STREAM, 0);
    if (listenSock < 0)
    {
        perror("socket");
        return 1;
    }

    int opt = 1;
    setsockopt(listenSock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((uint16_t)port);

    if (bind(listenSock, (sockaddr *)&addr, sizeof(addr)) < 0)
    {
        perror("bind");
        close(listenSock);
        return 1;
    }
    if (listen(listenSock, 16) < 0)
    {
        perror("listen");
        close(listenSock);
        return 1;
    }

    while (true)
    {
        int clientSock = accept(listenSock, NULL, NULL);
        if (clientSock < 0)
        {
            perror("accept");
            continue;
        }

        if (!recvSource(clientSock))
        {
            sendError(clientSock, "bad source upload");
            shutdown(clientSock, SHUT_WR);
            close(clientSock);
            continue;
        }

        if (!validateProgram("source.bin"))
        {
            sendError(clientSock, "invalid source program");
            shutdown(clientSock, SHUT_WR);
            close(clientSock);
            continue;
        }

        int64_t mainOffset = resolveProgram("source.bin", "resolve.bin");
        Timeline timeline;
        executeProgram("resolve.bin", mainOffset, timeline);
        writeTdbg(timeline, "session.tdbg");

        sendFile(clientSock, "session.tdbg");
        shutdown(clientSock, SHUT_WR);
        close(clientSock);
    }

    close(listenSock);
    return 0;
}