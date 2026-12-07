#pragma once

#include "config.hpp"
#include <kumo/cloud/aws_credentials.hpp>

namespace messaging {

class GoogleToken;

struct RequestCredential {
    kumo::cloud::AwsCredentials aws;
    std::shared_ptr<GoogleToken> google;
};

// Resolves all configured credential files while SYSTEM is mounted.
bool LoadCredentials(Config &config, std::string &invalid_alias);
bool GetConfiguredGoogleToken(GoogleToken &source, std::string &token);

} // namespace messaging
