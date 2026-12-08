#pragma once

#include <cstdint>
#include <cstddef>

namespace bucket::wire {
enum class ConfigCommand : std::uint32_t {
    Add,
    AddPersistent,
    RemoveBucket,
    RemoveBucketPersistent,
    RemoveCredential,
    RemoveCredentialPersistent,
};

inline constexpr char DataService[] = "bkt:use";
inline constexpr char ConfigService[] = "bkt:cfg";
inline constexpr std::size_t MaxConfigBytes = 64 * 1024;

struct Protocol {
    static constexpr std::size_t WireBytes = 16;
    std::uint32_t major, minor, max_block, max_key;
};

struct Reply {
    static constexpr std::size_t WireBytes = 16;
    std::uint32_t error, bytes_written, count, flags;
};

struct ReadOptions {
    static constexpr std::size_t WireBytes = 24;
    std::uint64_t offset, length;
    std::uint32_t reserved, padding;
};

struct ListOptions {
    static constexpr std::size_t WireBytes = 8;
    std::uint32_t limit, reserved;
};

inline constexpr std::uint32_t PresignUpload = 1;
inline constexpr std::uint32_t AllowOverwrite = 2;

struct PresignOptions {
    static constexpr std::size_t WireBytes = 8;
    std::uint32_t expires_in, flags;
};

struct WriteOptions {
    static constexpr std::size_t WireBytes = 16;
    std::uint64_t size;
    std::uint32_t condition, reserved;
};
} // namespace bucket::wire
