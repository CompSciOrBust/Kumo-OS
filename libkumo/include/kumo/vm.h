#ifndef KUMO_VM_H
#define KUMO_VM_H

#include <switch.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { VmMaxAliasBytes = 64, VmMaxSerialBytes = 1024 * 1024, VmMaxConfigBytes = 64 * 1024 };

typedef enum {
    VmStart, VmStop, VmGetSerialOutput, VmReboot, VmReset, VmGetState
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

// Open, submit, wait and close the operation. Mutations are never resubmitted.
// A wait failure can leave a submitted operation in progress.
Result vmStartByAlias(const char *alias);
Result vmStopByAlias(const char *alias);
Result vmRebootByAlias(const char *alias);
Result vmResetByAlias(const char *alias);
Result vmGetStateByAlias(const char *alias, VmState *out);
// On VmBufferTooSmall, out contains the required size. A new call fetches fresh output.
// Outputs are valid on success or VmBufferTooSmall.
Result vmGetSerialOutputByAlias(const char *alias, const VmSerialOptions *options,
                                void *serial, size_t capacity, VmOperationResult *out);

#ifdef __cplusplus
}
#endif
#endif
