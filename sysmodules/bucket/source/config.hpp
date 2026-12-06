#pragma once

#include "s3_credentials.hpp"
#include <cstddef>
#include <string>
#include <vector>

namespace bucket {
struct CredentialConfig {
    std::string name, path, type;
    s3::Credentials aws;
};

struct BucketConfig {
    std::string name, provider_bucket, credential, provider, region;
};

struct Config {
    std::vector<CredentialConfig> credentials;
    std::vector<BucketConfig> buckets;
};

// Parses a complete bounded configuration. On failure, out is unchanged and
// error contains a generic diagnostic without copying credential contents.
bool ParseConfig(const char *json, std::size_t size, Config &out, const char *&error);
} // namespace bucket
