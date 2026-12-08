#pragma once

#include <kumo/detail_handle.hpp>
#include <kumo/messaging.h>
#include <span>
#include <string_view>

namespace kumo {
class Publisher;

class PublishOperation :
    private detail::OwnedHandle<MessagingPublishOperation, messagingClosePublishOperation> {
public:
    Result Begin(std::span<const std::byte> payload, MessagingStatus &status,
                 std::string_view attributes_json = {});
    Result GetEvent(Event &out) { return messagingGetPublishEvent(&handle_, &out); }
    Result GetResult(std::span<char> id, MessagingPublishResult &out) {
        return messagingGetPublishResult(&handle_, id.data(), id.size(), &out);
    }

private:
    friend class Publisher;
};

class Publisher : private detail::OwnedHandle<MessagingPublisher, messagingClosePublisher> {
public:
    Result Open(std::string_view alias);
    Result CreateOperation(PublishOperation &out) {
        return messagingCreatePublishOperation(&handle_, &out.handle_);
    }
    Result PublishAndWait(std::span<const std::byte> payload, std::span<char> id, u64 timeout_ns,
                          MessagingPublishResult &out, std::string_view attributes_json = {});
};

inline Result messagingPublishAndWait(Publisher &publisher, std::span<const std::byte> payload,
                                      std::span<char> id, u64 timeout_ns, MessagingPublishResult &out,
                                      std::string_view attributes_json = {}) {
    return publisher.PublishAndWait(payload, id, timeout_ns, out, attributes_json);
}

Result messagingPublishAndWaitByAlias(std::string_view alias, std::span<const std::byte> payload,
                                      std::span<char> id, u64 timeout_ns, MessagingPublishResult &out,
                                      std::string_view attributes_json = {});

struct MessageView {
    MessagingStatus status;
    u64 receipt;
    std::span<const std::byte> payload;
    std::string_view attributes;
    std::string_view message_id;
    size_t required_payload;
    size_t required_attributes;
    size_t required_message_id;
};

class Subscription : private detail::OwnedHandle<MessagingSubscription, messagingCloseSubscription> {
public:
    Result Open(std::string_view alias);
    Result GetEvent(Event &out) { return messagingGetReadableEvent(&handle_, &out); }
    Result TryReceive(std::span<std::byte> payload, std::span<char> attributes,
                      std::span<char> id, MessageView &out);
    Result Ack(u64 receipt, MessagingStatus &out) { return messagingAck(&handle_, receipt, &out); }
    Result Nack(u64 receipt, MessagingStatus &out) { return messagingNack(&handle_, receipt, &out); }
    Result GetSettlementEvent(u64 receipt, Event &out) {
        return messagingGetSettlementEvent(&handle_, receipt, &out);
    }
    Result GetSettlement(u64 receipt, MessagingStatus &out) {
        return messagingGetSettlement(&handle_, receipt, &out);
    }
    Result AckAndWait(u64 receipt, u64 timeout_ns, MessagingStatus &out) {
        return messagingAckAndWait(&handle_, receipt, timeout_ns, &out);
    }
};
} // namespace kumo
