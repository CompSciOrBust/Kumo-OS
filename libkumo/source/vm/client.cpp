#include <vm/protocol.hpp>
#include <cstring>

using namespace kumo::vm::wire;

namespace {
constexpr Result Invalid = VM_RESULT_FROM_STATUS(VmInvalidArgument);

Result ConfigDispatch(ConfigCommand command, const char *input, size_t size) {
    Service root{};
    auto result = smGetService(&root, ConfigService);
    if (R_SUCCEEDED(result)) {
        result = serviceDispatch(&root, static_cast<u32>(command),
                                 .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
                                 .buffers = {{input, size}});
        serviceClose(&root);
    }
    return result;
}

Result RemoveConfigAlias(ConfigCommand command, const char *alias) {
    const auto size = alias ? strnlen(alias, VmMaxAliasBytes + 1) : 0;
    return size && size <= VmMaxAliasBytes ? ConfigDispatch(command, alias, size) : Invalid;
}
} // namespace

Result vmConfigAdd(const char *json, size_t size, bool persistent) {
    if (!json || !size || size > VmMaxConfigBytes)
        return Invalid;
    return ConfigDispatch(persistent ? ConfigCommand::AddPersistent : ConfigCommand::Add, json, size);
}

Result vmConfigRemoveInstance(const char *alias, bool persistent) {
    return RemoveConfigAlias(persistent ? ConfigCommand::RemoveInstancePersistent : ConfigCommand::RemoveInstance,
                             alias);
}

Result vmConfigRemoveCredential(const char *alias, bool persistent) {
    return RemoveConfigAlias(persistent ? ConfigCommand::RemoveCredentialPersistent : ConfigCommand::RemoveCredential,
                             alias);
}

Result vmGetProtocol(VmProtocol *out) {
    if (!out)
        return Invalid;
    Service root{};
    Result result = smGetService(&root, ServiceName);
    if (R_SUCCEEDED(result)) {
        result = serviceDispatchOut(&root, GetProtocol, *out);
        serviceClose(&root);
    }
    return result;
}

Result vmOpenOperation(const char *alias, VmOperation *out) {
    if (!alias || !out || serviceIsActive(&out->session))
        return Invalid;
    const auto length = strnlen(alias, VmMaxAliasBytes + 1);
    if (!length || length > VmMaxAliasBytes)
        return Invalid;
    Service root{};
    Result result = smGetService(&root, ServiceName);
    if (R_SUCCEEDED(result)) {
        result = serviceDispatch(&root, OpenOperation,
                                 .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
                                 .buffers = {{alias, length}},
                                 .out_num_objects = 1, .out_objects = &out->session);
        serviceClose(&root);
    }
    return result;
}

void vmCloseOperation(VmOperation *operation) {
    if (operation && serviceIsActive(&operation->session))
        serviceClose(&operation->session);
}

Result vmBegin(VmOperation *operation, VmAction action, const VmSerialOptions *serial, VmStatus *out) {
    if (!operation || !serviceIsActive(&operation->session) || !out ||
        (serial && (action != VmGetSerialOutput || serial->reserved)))
        return Invalid;
    const Request request{static_cast<u32>(action), serial ? serial->port : 0, serial ? serial->offset : 0};
    u32 status = 0;
    const auto result = serviceDispatchInOut(&operation->session, Begin, request, status);
    if (R_SUCCEEDED(result))
        *out = static_cast<VmStatus>(status);
    return result;
}

Result vmGetEvent(VmOperation *operation, Event *out) {
    if (!operation || !serviceIsActive(&operation->session) || !out)
        return Invalid;
    Handle handle = INVALID_HANDLE;
    const auto result = serviceDispatch(&operation->session, GetEvent,
                                        .out_handle_attrs = {SfOutHandleAttr_HipcCopy}, .out_handles = &handle);
    if (R_SUCCEEDED(result))
        eventLoadRemote(out, handle, false);
    return result;
}

Result vmGetResult(VmOperation *operation, void *serial, size_t capacity, VmOperationResult *out) {
    if (!operation || !serviceIsActive(&operation->session) || !out || (capacity && !serial))
        return Invalid;
    return serviceDispatchOut(&operation->session, GetResult, *out,
                              .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_Out},
                              .buffers = {{serial, capacity}});
}

Result vmGetStateResult(VmOperation *operation, VmStateResult *out) {
    if (!operation || !serviceIsActive(&operation->session) || !out)
        return Invalid;
    return serviceDispatchOut(&operation->session, GetStateResult, *out);
}

namespace {
template <typename T, typename ReadResult>
Result WaitForResult(VmOperation *operation, u64 timeout_ns, T *out, ReadResult read) {
    auto result = read(out);
    if (R_FAILED(result) || out->status != VmPending)
        return result;
    Event event{};
    result = vmGetEvent(operation, &event);
    if (R_FAILED(result))
        return result;
    result = eventWait(&event, timeout_ns);
    eventClose(&event);
    return R_FAILED(result) ? result : read(out);
}
}

Result vmWait(VmOperation *operation, u64 timeout_ns, void *serial, size_t capacity, VmOperationResult *out) {
    return WaitForResult(operation, timeout_ns, out, [&](VmOperationResult *result) {
        return vmGetResult(operation, serial, capacity, result);
    });
}

Result vmWaitState(VmOperation *operation, u64 timeout_ns, VmStateResult *out) {
    return WaitForResult(operation, timeout_ns, out, [&](VmStateResult *result) {
        return vmGetStateResult(operation, result);
    });
}

namespace {

constexpr u64 Second = 1'000'000'000;
constexpr u64 ActionTimeout = 115 * Second;
constexpr u64 StopTimeout = 205 * Second;

template <typename Wait>
Result RunByAlias(const char *alias, VmAction action, const VmSerialOptions *options, Wait wait) {
    VmOperation operation{};
    auto result = vmOpenOperation(alias, &operation);
    if (R_FAILED(result))
        return result;

    VmStatus submission = VmPending;
    result = vmBegin(&operation, action, options, &submission);
    if (R_SUCCEEDED(result))
        result = submission == VmOk ? wait(&operation) : VM_RESULT_FROM_STATUS(submission);
    vmCloseOperation(&operation);
    return result;
}

Result LifecycleByAlias(const char *alias, VmAction action, u64 timeout) {
    return RunByAlias(alias, action, nullptr, [timeout](VmOperation *operation) -> Result {
        VmOperationResult out{};
        const auto result = vmWait(operation, timeout, nullptr, 0, &out);
        return R_FAILED(result) ? result : VM_RESULT_FROM_STATUS(out.status);
    });
}

} // namespace

Result vmStartByAlias(const char *alias) { return LifecycleByAlias(alias, VmStart, ActionTimeout); }
Result vmStopByAlias(const char *alias) { return LifecycleByAlias(alias, VmStop, StopTimeout); }
Result vmRebootByAlias(const char *alias) { return LifecycleByAlias(alias, VmReboot, ActionTimeout); }
Result vmResetByAlias(const char *alias) { return LifecycleByAlias(alias, VmReset, ActionTimeout); }

Result vmGetStateByAlias(const char *alias, VmState *out) {
    if (!out)
        return Invalid;
    return RunByAlias(alias, VmGetState, nullptr, [out](VmOperation *operation) -> Result {
        VmStateResult state{};
        const auto result = vmWaitState(operation, ActionTimeout, &state);
        if (R_FAILED(result) || state.status != VmOk)
            return R_FAILED(result) ? result : VM_RESULT_FROM_STATUS(state.status);
        *out = static_cast<VmState>(state.state);
        return 0;
    });
}

Result vmGetSerialOutputByAlias(const char *alias, const VmSerialOptions *options,
                               void *serial, size_t capacity, VmOperationResult *out) {
    if (!out || (capacity && !serial))
        return Invalid;
    return RunByAlias(alias, VmGetSerialOutput, options, [&](VmOperation *operation) -> Result {
        const auto result = vmWait(operation, ActionTimeout, serial, capacity, out);
        return R_FAILED(result) ? result : VM_RESULT_FROM_STATUS(out->status);
    });
}
