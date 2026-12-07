#pragma once

#include <string>
#include <string_view>

namespace kumo::cloud {
// PSA must be initialized before use. Returns a base64url RS256 signature.
bool SignJwt(std::string_view private_key_pem, std::string_view signing_input, std::string &signature);
} // namespace kumo::cloud
