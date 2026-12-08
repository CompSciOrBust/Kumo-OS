#pragma once

#include <cstddef>
#include <cstdint>

namespace messaging {

inline constexpr char InputService[] = "msg:in";
inline constexpr char OutputService[] = "msg:out";
inline constexpr char ConfigService[] = "msg:cfg";
inline constexpr std::size_t MaxConfigBytes = 64 * 1024;
inline constexpr unsigned ResultModule = 493;

enum class Command : std::uint32_t {
    GetProtocol = 0,
    Open = 1, // OpenSubscription on msg:in, OpenPublisher on msg:out.
};

enum class Error : std::uint32_t {
    Ok = 0,
    InvalidArgument = 1,
    NotFound,
    Disabled,
    Unavailable,
    Busy,
    AlreadyExists,
    InUse,
    OutcomeUnknown,
    Internal,
};

enum class ConfigCommand : std::uint32_t {
    Add, AddPersistent,
    RemovePublisher, RemovePublisherPersistent,
    RemoveSubscription, RemoveSubscriptionPersistent,
    RemoveCredential, RemoveCredentialPersistent,
};

inline constexpr std::uint32_t CapabilityPublish = 1u << 0;
inline constexpr std::uint32_t CapabilityPull = 1u << 1;
inline constexpr std::uint32_t CapabilityPush = 1u << 2;
inline constexpr std::size_t MaxPayloadBytes = 32 * 1024;
inline constexpr std::size_t MaxAttributesBytes = 8 * 1024;
inline constexpr std::size_t MaxMessageIdBytes = 256;

enum class PublisherCommand : std::uint32_t { CreateOperation = 0 };
enum class PublishCommand : std::uint32_t { Begin = 0, GetEvent = 1, GetResult = 2 };

enum class SubscriptionCommand : std::uint32_t {
    GetReadableEvent = 0, TryReceive = 1, Ack = 2, Nack = 3, GetSettlement = 4, GetSettlementEvent = 5,
};

enum class Status : std::uint32_t {
    Ok,
    Pending,
    Busy,
    InvalidArgument,
    Unavailable,
    AccessDenied,
    NotFound,
    OutcomeUnknown,
    BufferTooSmall,
    WouldBlock,
    StaleReceipt,
};

struct OperationResult {
    static constexpr std::size_t WireBytes = 8;
    std::uint32_t status;
    std::uint32_t message_id_bytes;
};

struct ReceiveResult {
    static constexpr std::size_t WireBytes = 24;
    std::uint64_t receipt;
    std::uint32_t status;
    std::uint32_t payload_bytes;
    std::uint32_t attributes_bytes;
    std::uint32_t message_id_bytes;
};

struct Protocol {
    static constexpr std::size_t WireBytes = 16;
    std::uint32_t major;
    std::uint32_t minor;
    std::uint32_t capabilities;
    std::uint32_t max_alias_bytes;
};

} // namespace messaging
