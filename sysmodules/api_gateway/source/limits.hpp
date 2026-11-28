#pragma once
#include <cstddef>

namespace agw::limits {
// The worker slot ranges are also used by mailbox stream and WebSocket quotas.
inline constexpr std::size_t WorkerCount = 2;
inline constexpr std::size_t ConnectionsPerWorker = 63;
inline constexpr std::size_t MaxConnections = WorkerCount * ConnectionsPerWorker;
} // namespace agw::limits
