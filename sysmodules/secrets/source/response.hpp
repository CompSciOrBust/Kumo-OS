#pragma once

#include "provider.hpp"
#include <kumo/cloud/aws_credentials.hpp>

namespace secrets {

// Parse in place so JSON string values share the caller's erasable body buffer.
bool ParseAwsRoleCredentials(std::string &body, kumo::cloud::AwsCredentials &out);
void ParseProviderResponse(kumo::cloud::Cloud cloud, long code, std::string &body, ValueResult &out);

} // namespace secrets
