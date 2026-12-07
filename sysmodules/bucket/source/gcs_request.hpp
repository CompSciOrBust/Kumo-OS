#pragma once

#include <bucket/protocol.hpp>
#include <cstdint>
#include <string>
#include <string_view>

namespace bucket::gcs {
// Encode each UTF-8 byte as an RFC 3986 URI component. In particular '/' in
// an object name is data, not a path separator.
std::string EncodeComponent(std::string_view value);
std::string EncodeObjectPath(std::string_view key);
std::string ObjectPath(std::string_view bucket, std::string_view key);
std::string ListPath(std::string_view bucket, std::string_view prefix, std::string_view page_token,
                     std::uint32_t limit);
std::string UploadPath(std::string_view bucket, std::string_view key, WriteCondition condition,
                       std::string_view revision);
// GCS generation IDs are kept as decimal strings to avoid numeric truncation.
bool ValidGeneration(std::string_view value);
} // namespace bucket::gcs
