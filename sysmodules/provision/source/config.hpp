#pragma once

#include <kumo/cloud/aws_credentials.hpp>
#include <kumo/cloud/google_auth.hpp>

#include <kumo/mutex.hpp>
#include <kumo/provision.h>

#include <map>
#include <memory>

namespace kumo::provision {

struct VmTemplate {
    ProvisionVmRef target{};
    char source[192]{};
    char version[24]{};
};

struct Config {
    cloud::AwsCredentials aws;
    std::unique_ptr<cloud::GoogleServiceAccountToken> google;
    mutable Mutex google_mutex;
    std::map<std::string, VmTemplate, std::less<>> vm_templates;
};

bool LoadConfig(Config &config);

}
