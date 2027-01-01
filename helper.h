#pragma once

#include <cstdint>
#include <string>
using namespace std;

// Shared limits and timeouts used across server, load balancer, and client
const int32_t MAX_VARS_PER_FRAME = 16;
const int32_t MAX_STACK_DEPTH = 64;
const int32_t MAX_FUNCS = 128;
const int32_t MAX_TOKENS = MAX_VARS_PER_FRAME + 2;
const int32_t MAX_PATCHES = MAX_FUNCS * 4;
const uint64_t MAX_SOURCE_BYTES = 15ULL * 1024 * 1024;
const int32_t IO_BUFFER_SIZE = 64 * 1024;
const int32_t SOCKET_TIMEOUT_SEC = 5;
const int32_t QUEUE_TIMEOUT_SEC = 30;

// Bookkeeping structs for Pass 0x1 (resolve.bin)
struct FuncEntry
{
    string funcName;
    int64_t byteOffsetInResolveBin; // Byte offset where this FUNC record starts
};

struct PendingPatch
{
    int64_t byteOffsetOfOffsetField; // Byte offset to seek back and overwrite
    string targetFuncName;
};

// Shared execution and .tdbg serialization structs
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

// Simple running checksum over streamed chunks
inline uint32_t addChecksum(uint32_t sum, const char *buf, size_t n)
{
    for (size_t i = 0; i < n; i++)
    {
        sum = sum + (uint8_t)buf[i];
    }
    return sum;
}

// Holds back the last 4 bytes of a stream so the trailer can be verified at EOF
struct TrailerChecker
{
    uint32_t sum;     // Running checksum of all body bytes before the trailer
    uint8_t tail[4];  // Sliding 4-byte window for the final checksum trailer
    int tailCount;    // Number of bytes currently buffered in tail

    void reset()
    {
        sum = 0;
        tailCount = 0;
    }

    void feed(const char *buf, size_t n, string &outPayload)
    {
        for (size_t i = 0; i < n; i++)
        {
            uint8_t b = (uint8_t)buf[i];
            if (tailCount < 4)
            {
                // Fill the 4-byte holdback buffer first
                tail[tailCount] = b;
                tailCount++;
            }
            else
            {
                // Commit the oldest byte to checksum and output, then shift window
                sum = sum + tail[0];
                outPayload.push_back((char)tail[0]);
                tail[0] = tail[1];
                tail[1] = tail[2];
                tail[2] = tail[3];
                tail[3] = b;
            }
        }
    }

    bool verify()
    {
        if (tailCount < 4)
        {
            return false;
        }

        // Decode little-endian 4-byte trailer and compare against body checksum
        uint32_t expected = 0;
        expected = expected | (uint32_t)tail[0];
        expected = expected | ((uint32_t)tail[1] << 8);
        expected = expected | ((uint32_t)tail[2] << 16);
        expected = expected | ((uint32_t)tail[3] << 24);
        return sum == expected;
    }
};