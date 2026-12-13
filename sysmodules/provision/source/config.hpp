#pragma once

#include <kumo/cloud/aws_credentials.hpp>
#include <kumo/cloud/google_auth.hpp>

#include <memory>

namespace kumo::provision {

struct Config {
    cloud::AwsCredentials aws;
    std::unique_ptr<cloud::GoogleServiceAccountToken> google;
};

bool LoadConfig(Config &config);

}
