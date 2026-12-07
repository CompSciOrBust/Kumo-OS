#pragma once

#include <secrets/protocol.hpp>
#include <span>
#include <string_view>
#include <switch.h>

namespace secrets::client {

Result Connect(Service &root);
Result GetProtocol(Service &root, Protocol &out);

// Close both the operation and the event on success. The event is manual-clear.
Result BeginGet(Service &root, std::string_view alias, Service &operation, Event &ready);
Result GetResult(Service &operation, std::span<std::byte> buffer, ReadReply &out);

// Blocks the calling thread for up to timeout_ns after submission. Use BeginGet
// directly if a short-buffer result must be retried on the same operation.
Result GetSecret(Service &root, std::string_view alias, std::span<std::byte> buffer,
                 ReadReply &out, u64 timeout_ns = 30'000'000'000);

} // namespace secrets::client
