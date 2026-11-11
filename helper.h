#ifndef HELPER_H
#define HELPER_H

#include <string>
#include <ctime>
#include <vector>

using namespace std;


// Helper.h should contain the structs, functions, constants, etc. that are used more than one time in the project. For example, the structs that are used in both server and client, the constants that are used in all three files. 


// System Constants
const int32_t MAX_VARS_PER_FRAME = 16;
const int32_t MAX_STACK_DEPTH = 64;
const int32_t MAX_FUNCS = 128;
const int32_t MAX_TOKENS = MAX_VARS_PER_FRAME + 2;
const int32_t MAX_PATCHES = MAX_FUNCS * 4;
const int32_t SOCKET_TIMEOUT_SEC = 5;

// Network Protocol Status Codes
const uint8_t STATUS_SUCCESS = 0x00; // Payload is .tdbg file
const uint8_t STATUS_ERROR = 0x01;   // Payload is an error message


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

// Execution & Timeline Structs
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

// Load Balancer Client Tracking Struct
struct ClientInfo
{
    int sock;               // The connected socket
    string address;         // Client's IP as text, e.g., "127.0.0.1"
    int port;               // Client's port
    time_t arrivedAt;       // When accept() returned
};

//  Checksum Utility Function 
// Simple running checksum implementation (e.g., Fletcher-32 or additive hash)
inline uint32_t calculateChecksum(const char* data, size_t length)
{
    uint32_t checksum = 0;
    for (size_t i = 0; i < length; ++i) {
        checksum = (checksum * 33) + static_cast<unsigned char>(data[i]);
    }
    return checksum;
}

#endif