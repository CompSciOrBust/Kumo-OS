#pragma once

#include <kumo/cloud/credential_file.hpp>
#include <kumo/cloud/google_auth.hpp>
#include <string_view>

namespace kumo::cloud {

bool LoadAwsSecretCredential(std::string_view alias, std::string_view profile, AwsCredentials &out);
bool LoadGoogleSecretCredential(std::string_view alias, ServiceAccount &out);

} // namespace kumo::cloud
