#pragma once

#include <cstdint>
#include <cstddef>

namespace cloud_metadata {
inline constexpr unsigned ResultModule = 492;
inline constexpr std::uint32_t CapabilityInstanceFields = 1u << 0;
inline constexpr std::uint32_t CapabilityGcpAccessToken = 1u << 1;
inline constexpr std::uint32_t CapabilityAwsCredentials = 1u << 2;

enum class Provider : std::uint32_t { Other, Gcp, Aws };

enum class Detection : std::uint32_t { Pending, Detected, Inconclusive };

enum class Field : std::uint32_t { InstanceId, InstanceName, Zone, Region, PrivateIpv4 };

enum class Error : std::uint32_t {
    InvalidArgument = 1,
    Unsupported,
    NotFound,
    Unauthenticated,
    Unavailable,
    Timeout,
    ResourceExhausted,
    InvalidResponse
};

struct Protocol {
    static constexpr std::size_t WireBytes = 16;
    std::uint32_t major, minor, capabilities, reserved;
};

struct ProviderReply {
    static constexpr std::size_t WireBytes = 16;
    std::uint32_t provider, detection, reserved[2];
};

struct FieldRequest {
    static constexpr std::size_t WireBytes = 8;
    std::uint32_t field, reserved;
};

struct TokenRequest {
    static constexpr std::size_t WireBytes = 8;
    std::uint32_t flags, reserved;
};

struct Output {
    static constexpr std::size_t WireBytes = 16;
    std::uint32_t status, bytes_written, required_bytes, extra;
};
} // namespace cloud_metadata
