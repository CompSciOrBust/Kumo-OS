#pragma once
#include <cstddef>
#include <cstdint>
#include <limits>

namespace agw {
// Maximum routes in one atomic controller registration. The gateway-wide
// capacity is separate: increasing this cannot exceed MaxRoutesTotal.
inline constexpr std::size_t MaxRoutesPerController = 64;
inline constexpr std::size_t MaxRoutesTotal = 128;

// Maximum live request/connection slots attributed to one controller,
// including queued, claimed, responding, streaming and WebSocket slots.
// The shared gateway capacity is independent and is not reserved per controller.
inline constexpr std::size_t MaxRequestsPerController = 64;
inline constexpr std::size_t MaxClaimsPerController = 32;

// Registration IPC uses a 16-bit row count. Higher values also increase the
// SDK's registration buffer and the gateway dispatcher's stack usage.
static_assert(MaxRoutesPerController > 0 && MaxRoutesPerController <= MaxRoutesTotal);
static_assert(MaxRoutesPerController <= std::numeric_limits<std::uint16_t>::max());
} // namespace agw
