#include <secrets/client.hpp>

namespace secrets::client {

Result Connect(Service &root) { return smGetService(&root, ServiceName); }

Result GetProtocol(Service &root, Protocol &out) {
    return serviceDispatchOut(&root, static_cast<u32>(RootCommand::GetProtocol), out);
}

Result BeginGet(Service &root, std::string_view alias, Service &operation, Event &ready) {
    Handle handle = INVALID_HANDLE;
    const auto result = serviceDispatch(&root, static_cast<u32>(RootCommand::BeginGet),
        .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
        .buffers = {{alias.data(), alias.size()}},
        .in_send_pid = true,
        .out_num_objects = 1,
        .out_objects = &operation,
        .out_handle_attrs = {SfOutHandleAttr_HipcCopy},
        .out_handles = &handle);
    if (R_SUCCEEDED(result))
        eventLoadRemote(&ready, handle, false);
    return result;
}

Result GetResult(Service &operation, std::span<std::byte> buffer, ReadReply &out) {
    return serviceDispatchOut(&operation, static_cast<u32>(OperationCommand::GetResult), out,
        .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_Out},
        .buffers = {{buffer.data(), buffer.size()}});
}

Result GetSecret(Service &root, std::string_view alias, std::span<std::byte> buffer,
                 ReadReply &out, u64 timeout_ns) {
    Service operation{};
    Event ready{};
    auto result = BeginGet(root, alias, operation, ready);
    if (R_FAILED(result))
        return result;
    result = eventWait(&ready, timeout_ns);
    if (R_SUCCEEDED(result))
        result = GetResult(operation, buffer, out);
    serviceClose(&operation);
    eventClose(&ready);
    return result;
}

} // namespace secrets::client
