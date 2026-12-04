#include <messaging/client.hpp>

namespace messaging::client {
namespace {

constexpr auto MapIn = SfBufferAttr_HipcMapAlias | SfBufferAttr_In;
constexpr auto MapOut = SfBufferAttr_HipcMapAlias | SfBufferAttr_Out;

Result Open(Service &root, std::string_view alias, Service &out) {
    return serviceDispatch(&root, static_cast<u32>(Command::Open),
                           .buffer_attrs = {MapIn}, .buffers = {{alias.data(), alias.size()}},
                           .out_num_objects = 1, .out_objects = &out);
}

Result ReadEvent(Service &service, u32 command, Event &out) {
    Handle handle = INVALID_HANDLE;
    const auto result = serviceDispatch(&service, command, .out_handle_attrs = {SfOutHandleAttr_HipcCopy},
                                        .out_handles = &handle);
    if (R_SUCCEEDED(result))
        eventLoadRemote(&out, handle, false);
    return result;
}

Result Settle(Service &subscription, SubscriptionCommand command, u64 receipt, Status &status) {
    u32 wire_status = 0;
    const auto result = serviceDispatchInOut(&subscription, static_cast<u32>(command), receipt, wire_status);
    if (R_SUCCEEDED(result))
        status = static_cast<Status>(wire_status);
    return result;
}

} // namespace

Result ConnectInput(Service &root) { return smGetService(&root, InputService); }
Result ConnectOutput(Service &root) { return smGetService(&root, OutputService); }

Result GetProtocol(Service &root, Protocol &out) {
    return serviceDispatchOut(&root, static_cast<u32>(Command::GetProtocol), out);
}

Result OpenSubscription(Service &root, std::string_view alias, Service &subscription) {
    return Open(root, alias, subscription);
}

Result OpenPublisher(Service &root, std::string_view alias, Service &publisher) {
    return Open(root, alias, publisher);
}

Result CreatePublishOperation(Service &publisher, Service &operation) {
    return serviceDispatch(&publisher, static_cast<u32>(PublisherCommand::CreateOperation),
                           .out_num_objects = 1, .out_objects = &operation);
}

Result BeginPublish(Service &operation, std::span<const std::byte> payload,
                    std::string_view attributes_json, Status &status) {
    u32 wire_status = 0;
    const auto result = serviceDispatchOut(&operation, static_cast<u32>(PublishCommand::Begin), wire_status,
                                           .buffer_attrs = {MapIn, MapIn},
                                           .buffers = {{payload.data(), payload.size()},
                                                       {attributes_json.data(), attributes_json.size()}});
    if (R_SUCCEEDED(result))
        status = static_cast<Status>(wire_status);
    return result;
}

Result GetPublishEvent(Service &operation, Event &event) {
    return ReadEvent(operation, static_cast<u32>(PublishCommand::GetEvent), event);
}

Result GetPublishResult(Service &operation, std::span<char> message_id, OperationResult &out) {
    return serviceDispatchOut(&operation, static_cast<u32>(PublishCommand::GetResult), out,
                              .buffer_attrs = {MapOut}, .buffers = {{message_id.data(), message_id.size()}});
}

Result GetReadableEvent(Service &subscription, Event &event) {
    return ReadEvent(subscription, static_cast<u32>(SubscriptionCommand::GetReadableEvent), event);
}

Result TryReceive(Service &subscription, std::span<std::byte> payload, std::span<char> attributes_json,
                  std::span<char> message_id, ReceiveResult &out) {
    return serviceDispatchOut(&subscription, static_cast<u32>(SubscriptionCommand::TryReceive), out,
                              .buffer_attrs = {MapOut, MapOut, MapOut},
                              .buffers = {{payload.data(), payload.size()}, {attributes_json.data(), attributes_json.size()},
                                          {message_id.data(), message_id.size()}});
}

Result Ack(Service &subscription, std::uint64_t receipt, Status &status) {
    return Settle(subscription, SubscriptionCommand::Ack, receipt, status);
}

Result Nack(Service &subscription, std::uint64_t receipt, Status &status) {
    return Settle(subscription, SubscriptionCommand::Nack, receipt, status);
}

Result GetSettlementEvent(Service &subscription, std::uint64_t receipt, Event &out) {
    Handle handle = INVALID_HANDLE;
    const auto result = serviceDispatchIn(&subscription, static_cast<u32>(SubscriptionCommand::GetSettlementEvent),
                                          receipt, .out_handle_attrs = {SfOutHandleAttr_HipcCopy},
                                          .out_handles = &handle);
    if (R_SUCCEEDED(result))
        eventLoadRemote(&out, handle, false);
    return result;
}

Result GetSettlement(Service &subscription, std::uint64_t receipt, Status &status) {
    return Settle(subscription, SubscriptionCommand::GetSettlement, receipt, status);
}

} // namespace messaging::client
