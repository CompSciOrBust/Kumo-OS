#pragma once

#include <kumo/detail_handle.hpp>
#include <kumo/vm.h>

namespace kumo::vm {

inline Result ConfigAdd(const char *json, size_t size, bool persistent) {
    return vmConfigAdd(json, size, persistent);
}
inline Result ConfigRemoveInstance(const char *alias, bool persistent) {
    return vmConfigRemoveInstance(alias, persistent);
}
inline Result ConfigRemoveCredential(const char *alias, bool persistent) {
    return vmConfigRemoveCredential(alias, persistent);
}

inline Result StartByAlias(const char *alias) { return vmStartByAlias(alias); }
inline Result StopByAlias(const char *alias) { return vmStopByAlias(alias); }
inline Result RebootByAlias(const char *alias) { return vmRebootByAlias(alias); }
inline Result ResetByAlias(const char *alias) { return vmResetByAlias(alias); }
inline Result GetStateByAlias(const char *alias, VmState &out) { return vmGetStateByAlias(alias, &out); }
inline Result GetInfoByAlias(const char *alias, VmInfo &out) { return vmGetInfoByAlias(alias, &out); }
inline Result GetCpuUsageByAlias(const char *alias, const VmUsageWindow *window, VmUsageHistory &out) {
    return vmGetCpuUsageByAlias(alias, window, &out);
}
inline Result GetNetworkUsageByAlias(const char *alias, const VmUsageWindow *window, VmUsageHistory &out) {
    return vmGetNetworkUsageByAlias(alias, window, &out);
}
inline Result GetSerialOutputByAlias(const char *alias, const VmSerialOptions &options,
                                     void *serial, size_t capacity, VmOperationResult &out) {
    return vmGetSerialOutputByAlias(alias, &options, serial, capacity, &out);
}

class Operation : public detail::OwnedHandle<VmOperation, vmCloseOperation> {
public:
    Result Open(const char *alias) { return vmOpenOperation(alias, &handle_); }
    void Close() { vmCloseOperation(&handle_); }
    Result Begin(VmAction action, VmStatus &status) { return vmBegin(&handle_, action, nullptr, &status); }
    Result BeginSerial(const VmSerialOptions &options, VmStatus &status) {
        return vmBegin(&handle_, VmGetSerialOutput, &options, &status);
    }
    Result GetInfoResult(VmInfo &out, VmStatus &status) { return vmGetInfoResult(&handle_, &out, &status); }
    Result GetStateResult(VmStateResult &out) { return vmGetStateResult(&handle_, &out); }
    Result WaitState(u64 timeout_ns, VmStateResult &out) { return vmWaitState(&handle_, timeout_ns, &out); }
    Result GetEvent(Event &out) { return vmGetEvent(&handle_, &out); }
    Result GetResult(VmOperationResult &out, void *serial = nullptr, size_t capacity = 0) {
        return vmGetResult(&handle_, serial, capacity, &out);
    }
    Result Wait(u64 timeout_ns, VmOperationResult &out, void *serial = nullptr, size_t capacity = 0) {
        return vmWait(&handle_, timeout_ns, serial, capacity, &out);
    }
};

} // namespace kumo::vm
