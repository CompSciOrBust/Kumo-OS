#pragma once

#include <cstddef>
#include <cstdint>

namespace secrets {

inline constexpr char ServiceName[] = "sec:get";
inline constexpr unsigned ResultModule = 494;
inline constexpr std::size_t MaxAliasBytes = 64;
inline constexpr std::size_t MaxValueBytes = 64 * 1024;

enum class RootCommand : std::uint32_t { GetProtocol, BeginGet };
enum class OperationCommand : std::uint32_t { GetResult };

enum class Status : std::uint32_t {
    Ok, InvalidArgument, NotFound, Busy, Pending, BufferTooSmall, AccessDenied,
    VersionUnavailable, Unavailable, InvalidResponse, TooLarge, Expired, Consumed
};

struct Protocol {
    static constexpr std::size_t WireBytes = 16;
    std::uint32_t major, minor, max_alias_bytes, max_value_bytes;
};

struct ReadReply {
    static constexpr std::size_t WireBytes = 8;
    Status status;
    std::uint32_t size;
};

} // namespace secrets
