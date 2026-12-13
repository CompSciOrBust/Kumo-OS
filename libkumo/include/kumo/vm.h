#ifndef KUMO_VM_H
#define KUMO_VM_H

#include <switch.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { VmMaxAliasBytes = 64, VmMaxSerialBytes = 1024 * 1024, VmMaxConfigBytes = 64 * 1024 };

typedef enum {
    VmStart, VmStop, VmGetSerialOutput, VmReboot, VmReset, VmGetState, VmGetInfo, VmGetCpuUsage, VmGetNetworkUsage
} VmAction;

typedef enum {
    VmOk, VmPending, VmBusy, VmInvalidArgument, VmAccessDenied, VmNotFound,
    VmUnavailable, VmProviderError, VmOutcomeUnknown, VmBufferTooSmall,
    VmAlreadyExists, VmCredentialInUse
} VmStatus;

// Encodes a VM status as a Horizon Result. IPC errors are returned unchanged.
#define VM_RESULT_FROM_STATUS(status) ((status) == VmOk ? 0 : MAKERESULT(495, 0x100 + (status)))

typedef enum {
    VmStateUnknown, VmStateStopped, VmStateRunning, VmStateStarting, VmStateStopping,
    VmStateSuspending, VmStateSuspended, VmStateRepairing, VmStateTerminating, VmStateTerminated,
} VmState;

typedef struct VmStateResult {
#ifdef __cplusplus
    static constexpr size_t WireBytes = 12;
#endif
    u32 status;
    u32 state;
    u32 http_status;
} VmStateResult;

enum { VmSerialHasOffsets = 1, VmSerialHasTimestamp = 2 };

typedef struct {
    // Zero selects the default port. EC2 supports only the default (or port 1) and offset 0.
    u32 port;
    u32 reserved;
    s64 offset;
} VmSerialOptions;

typedef struct VmOperationResult {
#ifdef __cplusplus
    static constexpr size_t WireBytes = 64;
#endif
    u32 status;
    u32 serial_size;
    u32 serial_flags;
    u32 http_status;
    s64 serial_start;
    s64 serial_next;
    // UTC timestamp from EC2, when VmSerialHasTimestamp is set.
    char serial_timestamp[32];
} VmOperationResult;

typedef struct {
    // Provider name. Empty for an EC2 instance without a Name tag.
    char name[1025];
    // EC2 instance type or the final component of the GCE machine type URL.
    char machine_type[128];
    // Primary interface IPv4 addresses. Empty when unassigned.
    char internal_ip[16];
    char public_ip[16];
    // EC2 instance ID or the decimal GCE instance ID.
    char instance_id[32];
    // Architecture such as arm64 or x86_64. Empty when unavailable.
    char architecture[32];
} VmInfo;

enum { VmMaxUsageSamples = 288, VmDefaultUsageBucketSeconds = 300 };
enum { VmUsageHasCpu = 1, VmUsageHasReceived = 2, VmUsageHasSent = 4 };

typedef struct {
    // UTC Unix seconds. Set both to zero for the latest hour of complete buckets.
    u64 start_time;
    u64 end_time;
    // Zero selects 300 seconds. Otherwise use a multiple of 300 up to 3600.
    u32 bucket_seconds;
    u32 reserved;
} VmUsageWindow;

typedef struct {
    double cpu_percent;
    u64 bytes_received;
    u64 bytes_sent;
    // Bits identify which values were reported for this bucket.
    u32 available;
    u32 reserved;
} VmUsageSample;

typedef struct {
    VmUsageWindow window;
    u32 sample_count;
    u32 reserved;
    // Oldest first. Sample i starts at window.start_time + i * window.bucket_seconds.
    VmUsageSample samples[VmMaxUsageSamples];
} VmUsageHistory;

typedef struct { Service session; } VmOperation;
typedef struct VmProtocol {
#ifdef __cplusplus
    static constexpr size_t WireBytes = 20;
#endif
    u32 major, minor, actions, max_alias_bytes, max_serial_bytes;
} VmProtocol;

// Management calls require vm:cfg. JSON is UTF-8 without a terminator.
Result vmConfigAdd(const char *json, size_t size, bool persistent);
Result vmConfigRemoveInstance(const char *alias, bool persistent);
Result vmConfigRemoveCredential(const char *alias, bool persistent);

Result vmGetProtocol(VmProtocol *out);
// Pass a zero-initialized or closed operation. Each handle can submit one request.
Result vmOpenOperation(const char *alias, VmOperation *out);
void vmCloseOperation(VmOperation *operation);
// VmReboot is EC2 only. Success confirms AWS accepted the request.
// VmReset is GCE only. It skips guest shutdown and waits for the reset operation.
Result vmBegin(VmOperation *operation, VmAction action, const VmSerialOptions *serial, VmStatus *out);
// Close the imported event with eventClose. Closing a handle does not cancel submitted work.
Result vmGetEvent(VmOperation *operation, Event *out);
// A short buffer returns the required size. The same response can be read again.
Result vmGetResult(VmOperation *operation, void *serial, size_t capacity, VmOperationResult *out);
// A wait failure can leave work in progress. The caller can wait again on this handle.
Result vmWait(VmOperation *operation, u64 timeout_ns, void *serial, size_t capacity, VmOperationResult *out);

// Read the result of a VmGetState operation, or wait on its event and then read it.
Result vmGetStateResult(VmOperation *operation, VmStateResult *out);
Result vmWaitState(VmOperation *operation, u64 timeout_ns, VmStateResult *out);

// Read the result of a VmGetInfo operation. Info is valid when out_status is VmOk.
Result vmGetInfoResult(VmOperation *operation, VmInfo *out, VmStatus *out_status);

// Open, submit, wait and close the operation. Mutations are never resubmitted.
// A wait failure can leave a submitted operation in progress.
Result vmStartByAlias(const char *alias);
Result vmStopByAlias(const char *alias);
Result vmRebootByAlias(const char *alias);
Result vmResetByAlias(const char *alias);
Result vmGetStateByAlias(const char *alias, VmState *out);
Result vmGetInfoByAlias(const char *alias, VmInfo *out);
// Explicit windows must align to bucket boundaries and cover at most VmMaxUsageSamples buckets.
// A null window selects the default. Only the requested metric fields are populated.
Result vmGetCpuUsageByAlias(const char *alias, const VmUsageWindow *window, VmUsageHistory *out);
Result vmGetNetworkUsageByAlias(const char *alias, const VmUsageWindow *window, VmUsageHistory *out);
// On VmBufferTooSmall, out contains the required size. A new call fetches fresh output.
// Outputs are valid on success or VmBufferTooSmall.
Result vmGetSerialOutputByAlias(const char *alias, const VmSerialOptions *options,
                                void *serial, size_t capacity, VmOperationResult *out);

#ifdef __cplusplus
}
#endif
#endif
