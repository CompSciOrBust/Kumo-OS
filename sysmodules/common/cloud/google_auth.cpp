#include <kumo/cloud/credential_file.hpp>
#include <kumo/cloud/google_auth.hpp>
#include <kumo/cloud/google_signer.hpp>
#include <kumo/cloud/google_token.hpp>
#include <limits>

namespace kumo::cloud {

bool ValidateGoogleServiceAccount(std::string_view text, ServiceAccount &out) {
    ServiceAccount account;
    std::string validation;
    if (!ParseServiceAccount(text.data(), text.size(), account) ||
        !SignJwt(account.private_key, "validation", validation)) {
        EraseSecret(account.private_key);
        return false;
    }
    out = std::move(account);
    return true;
}

bool LoadGoogleServiceAccount(const std::string &path, ServiceAccount &out) {
    std::string text;
    const bool loaded = ReadFile(path.c_str(), 32768, text) && ValidateGoogleServiceAccount(text, out);
    EraseSecret(text);
    return loaded;
}

bool GoogleServiceAccountToken::Get(std::int64_t wall, std::uint64_t monotonic, GoogleTokenExchange exchange,
                                    std::string &token) {
    if (!token_.empty() && monotonic < refresh_at_) {
        token = token_;
        return true;
    }

    std::string input, signature;
    if (!BuildJwtInput(account_, wall, scope_, input) || !SignJwt(account_.private_key, input, signature))
        return false;
    // The compact JWT uses only base64url characters and periods.
    const std::string form =
        "grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Ajwt-bearer&assertion=" + input + "." +
        signature;
    std::string response;
    if (!exchange(form, response))
        return false;

    AccessToken parsed;
    if (!ParseAccessToken(response.data(), response.size(), parsed))
        return false;
    const auto duration = parsed.expires_in - 30;
    if (monotonic > std::numeric_limits<std::uint64_t>::max() - duration)
        return false;
    token_ = std::move(parsed.value);
    refresh_at_ = monotonic + duration;
    token = token_;
    return true;
}

} // namespace kumo::cloud
