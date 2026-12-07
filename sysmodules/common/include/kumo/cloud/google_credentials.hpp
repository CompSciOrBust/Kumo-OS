#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace kumo::cloud {
struct ServiceAccount {
    std::string email, private_key_id, private_key;
};

// Accepts Google service account JSON, but never consumes token_uri or other
// externally supplied endpoints. Diagnostics never contain credential data.
bool ParseServiceAccount(const char *data, std::size_t size, ServiceAccount &out);
std::string Base64Url(std::string_view bytes);
inline constexpr std::string_view StorageScope = "https://www.googleapis.com/auth/devstorage.read_write";
inline constexpr std::string_view PubSubScope = "https://www.googleapis.com/auth/pubsub";

// Produces the JWT signing input; the caller signs it with RS256.
bool BuildJwtInput(const ServiceAccount &account, std::int64_t now, std::string_view scope, std::string &out);
} // namespace kumo::cloud
