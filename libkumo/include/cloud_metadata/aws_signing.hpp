#pragma once

#include <string>
#include <string_view>

namespace cloud_metadata::client {
// Signs a caller-constructed canonical request. The caller must include the
// session token in both the request and canonical headers where AWS requires it.
bool SignAwsV4(std::string_view access_key, std::string_view secret_key, std::string_view timestamp,
               std::string_view region, std::string_view service, std::string_view canonical_request,
               std::string_view signed_headers, std::string &authorization);
// Returns the lowercase hexadecimal signature for a query-authenticated request.
bool SignAwsV4Query(std::string_view access_key, std::string_view secret_key, std::string_view timestamp,
                    std::string_view region, std::string_view service, std::string_view canonical_request,
                    std::string_view signed_headers, std::string &signature);
} // namespace cloud_metadata::client
