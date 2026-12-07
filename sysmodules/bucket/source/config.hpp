#pragma once

#include <kumo/cloud/credential_config.hpp>
#include <cstddef>
#include <string>
#include <vector>

namespace kumo::cloud { class ConfigSettings; }

namespace bucket {
struct BucketConfig {
    std::string name, provider_bucket, region, signing_service_account;
    kumo::cloud::CredentialConfig credential;
    std::size_t backend = 0;
};

struct Config {
    std::vector<BucketConfig> buckets;
};

// Parses a complete bounded configuration. On failure, out is unchanged and
// error contains a generic diagnostic without copying credential contents.
bool ParseConfig(const char *json, std::size_t size, Config &out, const char *&error,
                 std::string *invalid_alias = nullptr,
                 kumo::cloud::ConfigSettings *settings = nullptr);
} // namespace bucket
