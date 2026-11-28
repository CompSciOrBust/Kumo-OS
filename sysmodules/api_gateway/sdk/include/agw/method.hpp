#pragma once
#include <cstdint>

namespace agw {
// Values are part of the gateway's IPC protocol. Unknown is reserved for
// methods that the gateway does not support and is not a valid route method.
enum class Method : std::uint8_t { Unknown = 0, Get = 1, Post = 2, Put = 3, Patch = 4, Delete = 5 };
} // namespace agw
