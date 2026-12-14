#pragma once
#include <kumo/cloud/aws_credentials.hpp>
#include <kumo/cloud/credential_config.hpp>
#include <kumo/cloud/google_auth.hpp>
#include <kumo/mutex.hpp>
#include <memory>

namespace kumo::llm {
struct Target {
    cloud::Cloud provider;
    std::string region, project, project_number, model, cache_ttl, thinking_level;
    unsigned max_output_tokens = 1024;
    unsigned thinking_budget = 0;
    bool allow_thinking_budget = false;
    bool cache_history = false;
    cloud::AwsCredentials aws;
    std::unique_ptr<cloud::GoogleServiceAccountToken> google;
    kumo::Mutex google_mutex;
};
using Targets = std::map<std::string, std::unique_ptr<Target>, std::less<>>;
bool LoadTargets(Targets &targets);
}
