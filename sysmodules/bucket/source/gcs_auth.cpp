#include "gcs_auth.hpp"
#include "gcs_request.hpp"
#include "gcs_signer.hpp"
#include "gcs_token.hpp"
#include "http.hpp"
#include <limits>
#include <cloud_metadata/client.hpp>
#include <array>

namespace bucket::gcs {
bool TokenSource::Get(std::int64_t wall, std::uint64_t monotonic, std::string &token) {
    if (!token_.empty() && monotonic < refresh_at_) {
        token = token_;
        return true;
    }
    if (metadata_) {
        Service service{};
        if (R_FAILED(cloud_metadata::client::Connect(service)))
            return false;
        std::array<char, 8192> buffer{};
        cloud_metadata::Output result{};
        Result rc = cloud_metadata::client::GetGcpAccessToken(service, buffer.data(), buffer.size(), result);
        serviceClose(&service);
        if (R_FAILED(rc) || result.status || !result.bytes_written || result.bytes_written > buffer.size() ||
            !result.extra || monotonic > std::numeric_limits<std::uint64_t>::max() - result.extra)
            return false;
        token_.assign(buffer.data(), result.bytes_written);
        refresh_at_ = monotonic + result.extra;
        token = token_;
        return true;
    }
    std::string input, signature;
    if (!BuildJwtInput(credentials_, wall, input) || !SignJwt(credentials_.private_key, input, signature))
        return false;
    HttpRequest request;
    request.url = "https://oauth2.googleapis.com/token";
    request.method = "POST";
    request.headers.push_back("Content-Type: application/x-www-form-urlencoded");
    request.body = "grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Ajwt-bearer&assertion=" +
                   EncodeComponent(input + "." + signature);
    request.max_response = 16384;
    HttpResponse response;
    if (!HttpPerform(request, response) || response.status != 200)
        return false;
    AccessToken parsed;
    if (!ParseAccessToken(response.body.data(), response.body.size(), parsed))
        return false;
    const auto duration = parsed.expires_in - 30;
    if (monotonic > std::numeric_limits<std::uint64_t>::max() - duration)
        return false;
    token_ = std::move(parsed.value);
    refresh_at_ = monotonic + duration;
    token = token_;
    return true;
}
} // namespace bucket::gcs
