#pragma once

#include "config.hpp"
#include "http.hpp"

namespace kumo::provision::detail {
bool AwsIdentity(const Config &config, cloud::AwsCredentials &credentials);
std::string AwsAccount(const cloud::AwsCredentials &credentials, const std::string &region,
                       const std::string &suffix);
bool PrepareAwsPost(bucket::HttpRequest &request, const cloud::AwsCredentials &credentials,
                    const std::string &host, const std::string &region, std::string_view service,
                    std::string_view content_type, std::string_view target, std::string body);
bool PrepareGoogleRequest(bucket::HttpRequest &request, const Config &config);
}
