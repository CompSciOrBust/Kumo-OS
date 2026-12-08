#include <cloud_metadata/aws_signing.hpp>
#include <switch.h>
#include <array>

namespace cloud_metadata::client {
namespace {
using Digest = std::array<unsigned char, 32>;

std::string Hex(const Digest &bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(64);
    for (auto b : bytes) {
        result += digits[b >> 4];
        result += digits[b & 15];
    }
    return result;
}

Digest Hmac(const void *key, size_t size, std::string_view message) {
    Digest result{};
    hmacSha256CalculateMac(result.data(), key, size, message.data(), message.size());
    return result;
}

bool ScopePart(std::string_view value) {
    if (value.empty() || value.size() > 128)
        return false;
    for (char c : value)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
            return false;
    return true;
}
} // namespace

bool SignAwsV4Query(std::string_view access_key, std::string_view secret_key, std::string_view timestamp,
               std::string_view region, std::string_view service, std::string_view canonical_request,
               std::string_view signed_headers, std::string &signature) {
    signature.clear();
    if (access_key.empty() || secret_key.empty() || timestamp.size() != 16 || timestamp[8] != 'T' ||
        timestamp[15] != 'Z' || !ScopePart(region) || !ScopePart(service) || canonical_request.empty() ||
        signed_headers.empty())
        return false;
    for (size_t i = 0; i < timestamp.size(); ++i)
        if (i != 8 && i != 15 && (timestamp[i] < '0' || timestamp[i] > '9'))
            return false;
    for (char c : access_key)
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')))
            return false;
    for (char c : signed_headers)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == ';'))
            return false;

    // Build the credential scope and hash the canonical request.
    const std::string date(timestamp.substr(0, 8));
    const std::string scope = date + "/" + std::string(region) + "/" + std::string(service) + "/aws4_request";
    Digest hash{};
    sha256CalculateHash(hash.data(), canonical_request.data(), canonical_request.size());
    const std::string to_sign =
        "AWS4-HMAC-SHA256\n" + std::string(timestamp) + "\n" + scope + "\n" + Hex(hash);

    // Derive the date, region and service signing key.
    const std::string initial = "AWS4" + std::string(secret_key);
    auto kdate = Hmac(initial.data(), initial.size(), date);
    auto kregion = Hmac(kdate.data(), kdate.size(), region);
    auto kservice = Hmac(kregion.data(), kregion.size(), service);
    auto ksigning = Hmac(kservice.data(), kservice.size(), "aws4_request");

    signature = Hex(Hmac(ksigning.data(), ksigning.size(), to_sign));
    return true;
}

bool SignAwsV4(std::string_view access_key, std::string_view secret_key, std::string_view timestamp,
               std::string_view region, std::string_view service, std::string_view canonical_request,
               std::string_view signed_headers, std::string &authorization) {
    authorization.clear();
    std::string signature;
    if (!SignAwsV4Query(access_key, secret_key, timestamp, region, service, canonical_request,
                        signed_headers, signature))
        return false;
    authorization = "AWS4-HMAC-SHA256 Credential=" + std::string(access_key) + "/" +
                    std::string(timestamp.substr(0, 8)) + "/" + std::string(region) + "/" +
                    std::string(service) + "/aws4_request, SignedHeaders=" + std::string(signed_headers) +
                    ", Signature=" + signature;
    return true;
}
} // namespace cloud_metadata::client
