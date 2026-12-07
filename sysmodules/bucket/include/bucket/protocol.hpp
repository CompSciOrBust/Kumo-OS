#pragma once

#include <cstddef>
#include <cstdint>

// Bucket protocol V1 limits. Byte strings are UTF-8 without a terminator.
namespace bucket {
inline constexpr std::uint32_t ProtocolMajor = 1;
inline constexpr std::uint32_t ProtocolMinor = 0;
inline constexpr std::size_t MaxLogicalName = 64;
inline constexpr std::uint32_t MaxPresignSeconds = 7 * 24 * 60 * 60;
inline constexpr std::size_t MaxSignedUrl = 32 * 1024;
inline constexpr std::size_t MaxSignedHeader = 64;
inline constexpr std::size_t MaxKey = 1024;
inline constexpr std::size_t MaxContentType = 255;
inline constexpr std::size_t MaxRevision = 512;
inline constexpr std::size_t MaxContinuation = 512;
inline constexpr std::size_t MaxBlock = 32 * 1024;
inline constexpr std::size_t MaxListBytes = 64 * 1024;
inline constexpr std::size_t MaxListEntries = 128;
inline constexpr std::uint64_t MaxObjectBytes = 1ULL << 40;

enum class Error : std::uint32_t {
    Ok,
    InvalidArgument,
    AccessDenied,
    NotFound,
    AlreadyExists,
    PreconditionFailed,
    Unsupported,
    ResourceExhausted,
    BufferTooSmall,
    Unauthenticated,
    Unavailable,
    Timeout,
    OutcomeUnknown,
    Internal,
};

enum class WriteCondition : std::uint32_t { Replace, CreateOnly, MatchRevision };

enum class DeleteCondition : std::uint32_t { Unconditional, MatchRevision };

// Validates UTF-8, rejects embedded NUL, overlong forms, surrogates and values
// outside Unicode. Object keys are opaque bytes: no filesystem normalization.
bool ValidUtf8(const char *data, std::size_t size);

bool ValidLogicalName(const char *data, std::size_t size);

bool ValidKey(const char *data, std::size_t size, bool allow_empty = false);
} // namespace bucket
