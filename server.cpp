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
#include <cstdint>
#include <cstdio>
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
    // Implement these functions:
    Stack()
    { // initialize the stack
    }
    void push(const T &val)
    {

        // pushes the value on the stack if max limit is not reached yet.
    }
    T pop()
    {
        // pop the top value on the stack
    }
    T &peek()
    {
        // returns the top value on the stack
    }
    bool isEmpty()
    {
    }
    int32_t depth()
    {
    }
    int32_t snapshot_into(T out[], int32_t maxLen)
    {
        // copies every frame, top to bottom in the array given as a parameter
        // this is what buildSnapshot() call, returns count written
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
    // Implement these functions
    Timeline()
    {
    }
    void record(Snapshot *s)
    {
        // add record in the timeline
    }
    TimelineNode *begin()
    {
    }
    int32_t getStepCount()
    {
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
void writeHeader(FILE *f, const TTDBHeader &h)
{
    fwrite(h.magic, 1, 4, f);
    fwrite(&h.version, sizeof(int32_t), 1, f);

    // placeholder for other two data members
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
    // first word is always a instruction keyword
    // instruction set = [func, func_end, call, set, add, sub, mul and div]
    // next word is identifier like name of a function, variable name
    // after identifier all are the params/arg, space separated
}
Snapshot *buildSnapshot(Stack<Frame> &callStack)
{
    // build the snapshot based on the callStack given
}
void executeProgram(const char *resolveBinPath, int64_t mainOffset, Timeline &timeline)
{
    // initialize the call stack
    // make the main frame
    // push main frame on the call stack

    // implementation:
    // execute line by line, and according to the keyword perform action
}

// PASS 0x3: SERIALIZE TIMELINE
void writeTdbg(Timeline &timeline, const char *tdbgPath)
{
    // placeholder for header
    // index array of the size of stepcount from the timeline
    // placing each snapshot in the file while maintaining the index(starting point of each nth snapshot)
    // after timeline add the index array i the file
    // update the header
}
// main section
int32_t main()
{

    if (!validateProgram("source.bin"))
    {
        // send an error response instead of a .tdbg file
        return 1;
    }

    int64_t mainOffset = resolveProgram("source.bin", "resolve.bin");

    Timeline timeline;
    executeProgram("resolve.bin", mainOffset, timeline);

    writeTdbg(timeline, "session.tdbg");

    return 0;
}