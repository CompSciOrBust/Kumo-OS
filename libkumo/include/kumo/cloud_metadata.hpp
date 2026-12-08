#pragma once

#include <kumo/cloud_metadata.h>
#include <cloud_metadata/aws_signing.hpp>
#include <span>
#include <string_view>

namespace kumo {
inline Result cloudMetadataGetField(CloudMetadataField field, std::span<char> buffer, CloudMetadataOutput &out) {
    return ::cloudMetadataGetField(field, buffer.data(), buffer.size(), &out);
}
Result cloudMetadataGetSetting(std::string_view key, std::span<char> buffer, CloudMetadataOutput &out);
inline Result cloudMetadataGetGcpAccessToken(std::span<char> buffer, CloudMetadataOutput &out) {
    return ::cloudMetadataGetGcpAccessToken(buffer.data(), buffer.size(), &out);
}
inline Result cloudMetadataGetAwsCredentials(std::span<char> buffer, CloudMetadataOutput &out) {
    return ::cloudMetadataGetAwsCredentials(buffer.data(), buffer.size(), &out);
}
} // namespace kumo
