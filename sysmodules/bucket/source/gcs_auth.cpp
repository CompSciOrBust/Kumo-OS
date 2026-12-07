#include "gcs_auth.hpp"
#include "http.hpp"
#include <array>
#include <cloud_metadata/client.hpp>
#include <limits>

namespace bucket::gcs {
namespace {

bool ExchangeToken(const std::string &form, std::string &out) {
    HttpRequest request;
    request.url = kumo::cloud::GoogleTokenUrl;
    request.method = "POST";
    request.headers.push_back("Content-Type: application/x-www-form-urlencoded");
    request.body = form;
    request.max_response = 16384;
    HttpResponse response;
    if (!HttpPerform(request, response) || response.status != 200)
        return false;
    out = std::move(response.body);
    return true;
}

} // namespace

bool TokenSource::Get(std::int64_t wall, std::uint64_t monotonic, std::string &token) {
    if (configured_)
        return configured_->Get(wall, monotonic, ExchangeToken, token);
    if (!token_.empty() && monotonic < refresh_at_) {
        token = token_;
        return true;
    }
    Service service{};
    if (R_FAILED(cloud_metadata::client::ConnectAuth(service)))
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
} // namespace bucket::gcs
