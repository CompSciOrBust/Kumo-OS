#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace bucket {
struct CredentialConfig {
    std::string name, path, type;
};

struct BucketConfig {
    std::string name, provider_bucket, credential;
};

struct Config {
    std::vector<CredentialConfig> credentials;
    std::vector<BucketConfig> buckets;
};

// Parses a complete bounded configuration. On failure, out is unchanged and
// error contains a generic diagnostic without copying credential contents.
bool ParseConfig(const char *json, std::size_t size, Config &out, const char *&error);
} // namespace bucket
