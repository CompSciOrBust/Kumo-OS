#pragma once

#include <messaging/protocol.hpp>
#include <switch.h>

#include <span>
#include <string_view>

namespace messaging::client {

Result ConnectInput(Service &root);
Result ConnectOutput(Service &root);
Result GetProtocol(Service &root, Protocol &out);
Result OpenSubscription(Service &root, std::string_view alias, Service &subscription);
Result OpenPublisher(Service &root, std::string_view alias, Service &publisher);

// Open the operation before submitting any data. Close the operation with serviceClose.
Result CreatePublishOperation(Service &publisher, Service &operation);
Result BeginPublish(Service &operation, std::span<const std::byte> payload,
                    std::string_view attributes_json, Status &status);
Result GetPublishEvent(Service &operation, Event &event);
Result GetPublishResult(Service &operation, std::span<char> message_id, OperationResult &out);

// The SDK imports a level-triggered event. Drain TryReceive until WouldBlock
// after waking. Only the service clears the event.
Result GetReadableEvent(Service &subscription, Event &event);
Result TryReceive(Service &subscription, std::span<std::byte> payload, std::span<char> attributes_json,
                  std::span<char> message_id, ReceiveResult &out);
Result Ack(Service &subscription, std::uint64_t receipt, Status &status);
Result Nack(Service &subscription, std::uint64_t receipt, Status &status);
Result GetSettlementEvent(Service &subscription, std::uint64_t receipt, Event &event);
Result GetSettlement(Service &subscription, std::uint64_t receipt, Status &status);

} // namespace messaging::client
