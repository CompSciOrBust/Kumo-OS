#pragma once
#include <switch.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { LlmMaxAliasBytes = 64, LlmMaxModelBytes = 256, LlmMaxRequestBytes = 128 * 1024, LlmMaxEventBytes = 256 * 1024 };

typedef enum {
    LlmOk, LlmPending, LlmDone, LlmInvalidArgument, LlmNotFound, LlmBusy,
    LlmBufferTooSmall, LlmCancelled, LlmUnauthorized, LlmThrottled,
    LlmProviderRejected, LlmUnavailable, LlmOutcomeUnknown, LlmInvalidResponse,
} LlmStatus;

#define LLM_RESULT_FROM_STATUS(status) ((status) == LlmOk ? 0 : MAKERESULT(495, 0x180 + (status)))

typedef struct { Service session; } LlmOperation;
typedef enum { LlmBedrock, LlmVertex } LlmProvider;
typedef struct LlmModelInfo {
#ifdef __cplusplus
    static constexpr size_t WireBytes = 8;
#endif
    u32 provider;
    u32 max_output_tokens;
} LlmModelInfo;
enum {
    LlmUsageInput = 1 << 0, LlmUsageOutput = 1 << 1, LlmUsageCacheRead = 1 << 2,
    LlmUsageCacheWrite = 1 << 3, LlmUsageReasoning = 1 << 4,
};
typedef struct LlmUsage {
#ifdef __cplusplus
    static constexpr size_t WireBytes = 24;
#endif
    u32 fields;
    u32 input_tokens;
    u32 output_tokens;
    u32 cache_read_tokens;
    u32 cache_write_tokens;
    u32 reasoning_tokens;
} LlmUsage;
typedef enum {
    LlmFinishUnknown, LlmFinishStop, LlmFinishLimit, LlmFinishTool, LlmFinishBlocked, LlmFinishOther,
} LlmFinishReason;

typedef struct LlmReadResult {
#ifdef __cplusplus
    static constexpr size_t WireBytes = 16;
#endif
    u32 status;
    u32 bytes;
    u32 http_status;
    u32 finish_reason;
} LlmReadResult;

// Initialize the operation to zero before opening. Each operation is single-use.
Result llmOpenOperation(const char *alias, LlmOperation *out);
void llmCloseOperation(LlmOperation *operation);
// The optional model buffer must hold LlmMaxModelBytes + 1 bytes.
Result llmGetModelInfo(LlmOperation *operation, LlmModelInfo *out, char *model);
Result llmGetUsage(LlmOperation *operation, LlmUsage *out);
// Portable text chat request with messages, optional system, and max_output_tokens.
Result llmBegin(LlmOperation *operation, const void *json, size_t size);
// Provider-native request for tool definitions, tool results, and advanced inputs.
Result llmBeginNative(LlmOperation *operation, const void *json, size_t size);
Result llmGetEvent(LlmOperation *operation, Event *out);
// Reads one JSON event. BufferTooSmall reports the size without consuming the event.
Result llmRead(LlmOperation *operation, void *buffer, size_t capacity, LlmReadResult *out);
// Waits for one event or terminal status. UINT64_MAX waits indefinitely.
Result llmReadAndWait(LlmOperation *operation, void *buffer, size_t capacity, u64 timeout_ns, LlmReadResult *out);
Result llmCancel(LlmOperation *operation);

#ifdef __cplusplus
}
#endif
