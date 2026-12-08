#pragma once

#include <kumo/cloud/aws_credentials.hpp>
#include <kumo/cloud/credential_config.hpp>
#include <kumo/cloud/google_auth.hpp>

#include <kumo/mutex.hpp>
#include <memory>
#include <vector>

namespace kumo::vm {

struct Identity {
    cloud::AwsCredentials aws;
    std::unique_ptr<cloud::GoogleServiceAccountToken> google;
    kumo::Mutex google_mutex;
};

struct Target {
    std::string alias, region, project, zone, instance;
    cloud::Cloud provider;
    unsigned actions = 0;
    std::shared_ptr<Identity> identity;
};

bool LoadConfig(std::vector<Target> &targets);

} // namespace kumo::vm
