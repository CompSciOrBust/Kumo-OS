#include <kumo/messaging.hpp>
#include <messaging/client.hpp>

#include "../session.hpp"

namespace {
using namespace kumo::detail;
using namespace messaging;
constexpr size_t MaxAlias = 64;
static_assert(MessagingMaxPayloadBytes == MaxPayloadBytes);
static_assert(MessagingMaxAttributesBytes == MaxAttributesBytes);
static_assert(MessagingMaxMessageIdBytes == MaxMessageIdBytes);

template <class Handle>
bool Active(Handle *handle) {
    return handle && serviceIsActive(&handle->session);
}

template <class Handle>
void Close(Handle *handle) {
    if (handle)
        CloseSession(handle->session);
}

template <class Handle>
Result Open(std::string_view alias, Handle *out, Result (*connect)(Service &),
            Result (*open)(Service &, std::string_view, Service &)) {
    if (!out || Active(out) || alias.empty() || alias.size() > MaxAlias ||
        alias.find('\0') != std::string_view::npos)
        return BadInput;
    LocalSession root;
    const Result rc = connect(root.session);
    return R_FAILED(rc) ? rc : open(root.session, alias, out->session);
}

Result StoreStatus(Result rc, Status value, MessagingStatus *out) {
    if (R_FAILED(rc))
        return rc;
    if (value > Status::StaleReceipt)
        return BadReply;
    *out = static_cast<MessagingStatus>(value);
    return 0;
}

Result Settle(MessagingSubscription *subscription, u64 receipt, MessagingStatus *out,
              Result (*call)(Service &, u64, Status &)) {
    if (!Active(subscription) || !out)
        return BadInput;
    Status status{};
    const Result rc = call(subscription->session, receipt, status);
    return StoreStatus(rc, status, out);
}
Result ConfigDispatch(ConfigCommand command, std::string_view input) {
    LocalSession root;
    const Result rc = smGetService(&root.session, ConfigService);
    if (R_FAILED(rc))
        return rc;
    return serviceDispatch(&root.session, static_cast<u32>(command),
                           .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
                           .buffers = {{input.data(), input.size()}});
}

Result RemoveConfigAlias(ConfigCommand command, const char *alias) {
    const auto input = BoundedText(alias, MaxAlias);
    return input.empty() ? BadInput : ConfigDispatch(command, input);
}
} // namespace

Result messagingConfigAdd(const char *json, size_t size, bool persistent) {
    static_assert(MessagingMaxConfigBytes == MaxConfigBytes);
    if (!json || !size || size > MaxConfigBytes)
        return BadInput;
    return ConfigDispatch(persistent ? ConfigCommand::AddPersistent : ConfigCommand::Add, {json, size});
}

Result messagingConfigRemovePublisher(const char *alias, bool persistent) {
    return RemoveConfigAlias(persistent ? ConfigCommand::RemovePublisherPersistent : ConfigCommand::RemovePublisher,
                             alias);
}

Result messagingConfigRemoveSubscription(const char *alias, bool persistent) {
    return RemoveConfigAlias(persistent ? ConfigCommand::RemoveSubscriptionPersistent : ConfigCommand::RemoveSubscription,
                             alias);
}

Result messagingConfigRemoveCredential(const char *alias, bool persistent) {
    static_assert(MESSAGING_RESULT_CREDENTIAL_IN_USE == MAKERESULT(ResultModule, static_cast<u32>(Error::InUse)));
    return RemoveConfigAlias(persistent ? ConfigCommand::RemoveCredentialPersistent : ConfigCommand::RemoveCredential,
                             alias);
}

Result messagingOpenPublisher(const char *alias, MessagingPublisher *out) {
    return Open(BoundedText(alias, MaxAlias), out, client::ConnectOutput, client::OpenPublisher);
}

Result messagingOpenSubscription(const char *alias, MessagingSubscription *out) {
    return Open(BoundedText(alias, MaxAlias), out, client::ConnectInput, client::OpenSubscription);
}

void messagingClosePublisher(MessagingPublisher *publisher) { Close(publisher); }
void messagingCloseSubscription(MessagingSubscription *subscription) { Close(subscription); }
void messagingClosePublishOperation(MessagingPublishOperation *operation) { Close(operation); }

Result messagingCreatePublishOperation(MessagingPublisher *publisher, MessagingPublishOperation *out) {
    if (!Active(publisher) || !out || Active(out))
        return BadInput;
    return client::CreatePublishOperation(publisher->session, out->session);
}

namespace {
Result BeginPublish(MessagingPublishOperation *operation, std::span<const std::byte> payload,
                    std::string_view attributes, MessagingStatus *out) {
    if (!Active(operation) || !out || payload.size() > MaxPayloadBytes ||
        attributes.size() > MaxAttributesBytes || attributes.find('\0') != std::string_view::npos)
        return BadInput;
    Status status{};
    const Result rc = client::BeginPublish(operation->session, payload, attributes, status);
    return StoreStatus(rc, status, out);
}
} // namespace

Result messagingBeginPublish(MessagingPublishOperation *operation, const void *payload, size_t size,
                             const char *attributes_json, MessagingStatus *out) {
    if (!payload && size)
        return BadInput;
    return BeginPublish(operation, {static_cast<const std::byte *>(payload), size},
                        BoundedText(attributes_json, MaxAttributesBytes), out);
}

Result messagingGetPublishEvent(MessagingPublishOperation *operation, Event *out) {
    return Active(operation) && out ? client::GetPublishEvent(operation->session, *out) : BadInput;
}

Result messagingGetPublishResult(MessagingPublishOperation *operation, char *id, size_t capacity,
                                MessagingPublishResult *out) {
    if (!Active(operation) || !out || (!id && capacity))
        return BadInput;
    OperationResult reply{};
    const Result rc = client::GetPublishResult(operation->session, {id, capacity}, reply);
    if (R_FAILED(rc))
        return rc;
    if (reply.status > MessagingStaleReceipt ||
        (reply.status == MessagingOk && reply.message_id_bytes > capacity))
        return BadReply;
    *out = {static_cast<MessagingStatus>(reply.status), reply.message_id_bytes};
    return 0;
}

namespace {
Result PublishAndWait(MessagingPublisher *publisher, std::span<const std::byte> payload,
                      std::string_view attributes_json, char *id, size_t capacity, u64 timeout_ns,
                               MessagingPublishResult *out) {
    if (!out || (!id && capacity))
        return BadInput;
    MessagingPublishOperation operation{};
    Result rc = messagingCreatePublishOperation(publisher, &operation);
    if (R_FAILED(rc))
        return rc;
    MessagingStatus status{};
    rc = BeginPublish(&operation, payload, attributes_json, &status);
    if (R_SUCCEEDED(rc) && status != MessagingOk) {
        *out = {status, 0};
    } else if (R_SUCCEEDED(rc)) {
        Event event{};
        rc = messagingGetPublishEvent(&operation, &event);
        if (R_SUCCEEDED(rc)) {
            rc = eventWait(&event, timeout_ns);
            eventClose(&event);
            if (R_SUCCEEDED(rc))
                rc = messagingGetPublishResult(&operation, id, capacity, out);
        }
    }
    messagingClosePublishOperation(&operation);
    return rc;
}
} // namespace

Result messagingPublishAndWait(MessagingPublisher *publisher, const void *payload, size_t size,
                               const char *attributes_json, char *id, size_t capacity, u64 timeout_ns,
                               MessagingPublishResult *out) {
    if (!payload && size)
        return BadInput;
    return PublishAndWait(publisher, {static_cast<const std::byte *>(payload), size},
                          BoundedText(attributes_json, MaxAttributesBytes), id, capacity, timeout_ns, out);
}

Result messagingPublishAndWaitByAlias(const char *alias, const void *payload, size_t size,
                                      const char *attributes_json, char *id, size_t capacity, u64 timeout_ns,
                                      MessagingPublishResult *out) {
    if ((!payload && size) || (!id && capacity) || !out)
        return BadInput;
    return kumo::messagingPublishAndWaitByAlias(BoundedText(alias, MaxAlias),
                                                {static_cast<const std::byte *>(payload), size},
                                                {id, capacity}, timeout_ns, *out,
                                                BoundedText(attributes_json, MaxAttributesBytes));
}

Result messagingGetReadableEvent(MessagingSubscription *subscription, Event *out) {
    return Active(subscription) && out ? client::GetReadableEvent(subscription->session, *out) : BadInput;
}

Result messagingTryReceive(MessagingSubscription *subscription, const MessagingReceiveBuffers *buffers,
                           MessagingMessage *out) {
    if (!Active(subscription) || !buffers || !out)
        return BadInput;
    const auto &b = *buffers;
    if ((!b.payload && b.payload_capacity) || (!b.attributes && b.attributes_capacity) ||
        (!b.message_id && b.message_id_capacity))
        return BadInput;
    ReceiveResult reply{};
    const Result rc = client::TryReceive(subscription->session,
        {static_cast<std::byte *>(b.payload), b.payload_capacity},
        {b.attributes, b.attributes_capacity}, {b.message_id, b.message_id_capacity}, reply);
    if (R_FAILED(rc))
        return rc;
    if (reply.status > MessagingStaleReceipt)
        return BadReply;
    const bool received = reply.status == MessagingOk;
    if (received && (reply.payload_bytes > b.payload_capacity || reply.attributes_bytes > b.attributes_capacity ||
                     reply.message_id_bytes > b.message_id_capacity))
        return BadReply;
    *out = {static_cast<MessagingStatus>(reply.status), reply.receipt,
            received ? b.payload : nullptr, reply.payload_bytes,
            received ? b.attributes : nullptr, reply.attributes_bytes,
            received ? b.message_id : nullptr, reply.message_id_bytes};
    return 0;
}

Result messagingAck(MessagingSubscription *subscription, u64 receipt, MessagingStatus *out) {
    return Settle(subscription, receipt, out, client::Ack);
}

Result messagingNack(MessagingSubscription *subscription, u64 receipt, MessagingStatus *out) {
    return Settle(subscription, receipt, out, client::Nack);
}

Result messagingGetSettlement(MessagingSubscription *subscription, u64 receipt, MessagingStatus *out) {
    return Settle(subscription, receipt, out, client::GetSettlement);
}

Result messagingGetSettlementEvent(MessagingSubscription *subscription, u64 receipt, Event *out) {
    return Active(subscription) && out ?
        client::GetSettlementEvent(subscription->session, receipt, *out) : BadInput;
}

namespace {
Result SettleAndWait(MessagingSubscription *subscription, u64 receipt, u64 timeout_ns,
                     MessagingStatus *out, Result (*settle)(Service &, u64, Status &)) {
    const Result submitted = Settle(subscription, receipt, out, settle);
    if (R_FAILED(submitted) || *out != MessagingPending)
        return submitted;
    Event event{};
    const Result open = messagingGetSettlementEvent(subscription, receipt, &event);
    if (R_FAILED(open))
        return open;
    const Result waited = eventWait(&event, timeout_ns);
    eventClose(&event);
    return R_FAILED(waited) ? waited : messagingGetSettlement(subscription, receipt, out);
}

u64 RemainingWait(u64 start, u64 timeout_ns) {
    if (timeout_ns == UINT64_MAX)
        return timeout_ns;
    const u64 elapsed = armTicksToNs(armGetSystemTick() - start);
    return elapsed < timeout_ns ? timeout_ns - elapsed : 0;
}

Result ReceiveOne(MessagingSubscription &subscription, const MessagingReceiveBuffers &buffers,
                  u64 start, u64 timeout_ns, MessagingMessage &out) {
    Event readable{};
    Result rc = messagingGetReadableEvent(&subscription, &readable);
    if (R_FAILED(rc))
        return rc;

    for (;;) {
        rc = messagingTryReceive(&subscription, &buffers, &out);
        if (R_FAILED(rc) || out.status != MessagingWouldBlock)
            break;
        const u64 remaining = RemainingWait(start, timeout_ns);
        if (!remaining) {
            rc = MAKERESULT(Module_Kernel, KernelError_TimedOut);
            break;
        }
        rc = eventWait(&readable, remaining);
        if (R_FAILED(rc))
            break;
    }
    eventClose(&readable);
    return rc;
}
} // namespace

Result messagingAckAndWait(MessagingSubscription *subscription, u64 receipt, u64 timeout_ns,
                           MessagingStatus *out) {
    return SettleAndWait(subscription, receipt, timeout_ns, out, client::Ack);
}

Result messagingReceiveAndWaitByAlias(const char *alias, const MessagingReceiveBuffers *buffers,
                                      MessagingReceiveCallback callback, void *user_data, u64 timeout_ns,
                                      MessagingReceiveResult *out) {
    if (!buffers || !callback || !out)
        return BadInput;

    *out = {};
    out->message.status = MessagingPending;
    out->settlement_status = MessagingPending;

    MessagingSubscription subscription{};
    Result rc = messagingOpenSubscription(alias, &subscription);
    if (R_FAILED(rc))
        return rc;

    const u64 start = armGetSystemTick();
    rc = ReceiveOne(subscription, *buffers, start, timeout_ns, out->message);
    if (R_SUCCEEDED(rc) && out->message.status == MessagingOk) {
        const auto action = callback(&out->message, user_data);
        if (action == MessagingReceiveAck || action == MessagingReceiveNack) {
            rc = SettleAndWait(&subscription, out->message.receipt, RemainingWait(start, timeout_ns),
                               &out->settlement_status,
                               action == MessagingReceiveAck ? client::Ack : client::Nack);
        } else {
            rc = BadInput;
        }
    }
    messagingCloseSubscription(&subscription);
    return rc;
}

Result kumo::Publisher::Open(std::string_view alias) {
    return ::Open(alias, &handle_, client::ConnectOutput, client::OpenPublisher);
}

Result kumo::Subscription::Open(std::string_view alias) {
    return ::Open(alias, &handle_, client::ConnectInput, client::OpenSubscription);
}

Result kumo::PublishOperation::Begin(std::span<const std::byte> payload, MessagingStatus &status,
                                     std::string_view attributes_json) {
    return BeginPublish(&handle_, payload, attributes_json, &status);
}

Result kumo::Publisher::PublishAndWait(std::span<const std::byte> payload, std::span<char> id, u64 timeout_ns,
                                       MessagingPublishResult &out, std::string_view attributes_json) {
    return ::PublishAndWait(&handle_, payload, attributes_json, id.data(), id.size(), timeout_ns, &out);
}

Result kumo::messagingPublishAndWaitByAlias(std::string_view alias, std::span<const std::byte> payload,
                                           std::span<char> id, u64 timeout_ns, MessagingPublishResult &out,
                                           std::string_view attributes_json) {
    Publisher publisher;
    const Result rc = publisher.Open(alias);
    if (R_FAILED(rc))
        return rc;
    return publisher.PublishAndWait(payload, id, timeout_ns, out, attributes_json);
}

Result kumo::Subscription::TryReceive(std::span<std::byte> payload, std::span<char> attributes,
                                       std::span<char> id, MessageView &out) {
    const MessagingReceiveBuffers buffers{payload.data(), payload.size(), attributes.data(),
                                          attributes.size(), id.data(), id.size()};
    MessagingMessage reply{};
    const Result rc = messagingTryReceive(&handle_, &buffers, &reply);
    if (R_FAILED(rc))
        return rc;
    out = {};
    out.status = reply.status;
    out.receipt = reply.receipt;
    if (reply.status == MessagingOk) {
        out.payload = payload.first(reply.payload_size);
        if (reply.attributes_size)
            out.attributes = {reply.attributes, reply.attributes_size};
        if (reply.message_id_size)
            out.message_id = {reply.message_id, reply.message_id_size};
    } else if (reply.status == MessagingBufferTooSmall) {
        out.required_payload = reply.payload_size;
        out.required_attributes = reply.attributes_size;
        out.required_message_id = reply.message_id_size;
    }
    return 0;
}

Result messagingGetProtocol(bool input, MessagingProtocol *out) {
    if (!out)
        return BadInput;
    LocalSession root;
    const Result open = input ? client::ConnectInput(root.session) : client::ConnectOutput(root.session);
    if (R_FAILED(open))
        return open;
    Protocol reply{};
    const Result rc = client::GetProtocol(root.session, reply);
    if (R_SUCCEEDED(rc))
        *out = {reply.major, reply.minor, reply.capabilities, reply.max_alias_bytes};
    return rc;
}
