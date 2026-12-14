#pragma once

#include <cstdint>
#include <cstddef>
#include <string_view>

namespace cloud_metadata {
inline constexpr unsigned ResultModule = 492;
inline constexpr char AuthServiceName[] = "cld:auth";
inline constexpr char SettingsServiceName[] = "cld:set";
inline constexpr std::size_t MaxSettingKeyBytes = 128;
inline constexpr std::size_t MaxSettingValueBytes = 1024;
inline constexpr std::uint32_t CapabilityDeploymentSettings = 1u << 3;
inline constexpr std::uint32_t CapabilityInstanceFields = 1u << 0;
inline constexpr std::uint32_t CapabilityGcpAccessToken = 1u << 1;
inline constexpr std::uint32_t CapabilityAwsCredentials = 1u << 2;

// Accept environment-style names so callers can only address a single metadata
// key and cannot reach predefined GCE attributes such as startup-script.
inline bool ValidSettingKey(std::string_view key) {
    const auto letter = [](char ch) { return ch >= 'A' && ch <= 'Z'; };
    if (key.empty() || key.size() > MaxSettingKeyBytes || !letter(key.front()))
        return false;
    for (char ch : key)
        if (!letter(ch) && !(ch >= '0' && ch <= '9') && ch != '_')
            return false;
    return true;
}

enum class Provider : std::uint32_t { Other, Gcp, Aws };

enum class Detection : std::uint32_t { Pending, Detected, Inconclusive };

enum class Field : std::uint32_t { InstanceId, InstanceName, Zone, Region, PrivateIpv4, InstanceType, Count };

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
