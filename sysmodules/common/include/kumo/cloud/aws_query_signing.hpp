#pragma once

#include <cloud_metadata/aws_signing.hpp>
#include <kumo/cloud/aws_credentials.hpp>
#include <switch.h>

#include <ctime>

namespace kumo::cloud {

// Signs a form or JSON POST to a regional AWS endpoint, using an already canonicalized path.
inline bool SignRegionalAwsPost(AwsCredentials &credentials, std::string_view host, std::string_view region,
                                std::string_view service, std::string_view content_type,
                                std::string_view target, const std::string &body, char (&stamp)[32],
                                std::string &authorization, std::string_view canonical_path = "/") {
    u64 wall = 0;
    if (R_FAILED(timeGetCurrentTime(TimeType_NetworkSystemClock, &wall)) || wall < 1577836800 ||
        wall > INT64_MAX)
        return false;
    time_t now = wall;
    tm utc{};
    if (!gmtime_r(&now, &utc) || !std::strftime(stamp, sizeof(stamp), "%Y%m%dT%H%M%SZ", &utc))
        return false;
    unsigned char digest[32];
    sha256CalculateHash(digest, body.data(), body.size());
    std::string hash;
    constexpr char hex[] = "0123456789abcdef";
    for (auto c : digest) {
        hash += hex[c >> 4];
        hash += hex[c & 15];
    }
    std::string canonical_headers = "content-type:" + std::string(content_type) +
                                    "\nhost:" + std::string(host) + "\nx-amz-date:" + stamp + "\n";
    std::string signed_headers = "content-type;host;x-amz-date";
    if (!credentials.session_token.empty()) {
        canonical_headers += "x-amz-security-token:" + credentials.session_token + "\n";
        signed_headers += ";x-amz-security-token";
    }
    if (!target.empty()) {
        canonical_headers += "x-amz-target:" + std::string(target) + "\n";
        signed_headers += ";x-amz-target";
    }
    const auto canonical = "POST\n" + std::string(canonical_path) + "\n\n" + canonical_headers + "\n" + signed_headers + "\n" + hash;
    const bool signed_ok =
        cloud_metadata::client::SignAwsV4(credentials.access_key_id, credentials.secret_access_key, stamp,
                                          region, service, canonical, signed_headers, authorization);
    for (volatile char &c : credentials.secret_access_key)
        c = 0;
    return signed_ok;
}

} // namespace kumo::cloud
