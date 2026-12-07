#include "gcs_auth.hpp"
#include "http.hpp"
#include "gcs_request.hpp"
#include <array>
#include <cloud_metadata/client.hpp>
#include <limits>
#include <mbedtls/base64.h>
#include <rapidjson/document.h>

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

Error TokenSource::Sign(std::string_view signer, std::string_view input, const std::string &authorization,
                        std::string &signature) {
    if (configured_)
        return configured_->Sign(input, signature) ? Error::Ok : Error::Unauthenticated;

    std::array<unsigned char, 512> buffer{};
    std::size_t size = 0;
    if (mbedtls_base64_encode(buffer.data(), buffer.size(), &size,
                              reinterpret_cast<const unsigned char *>(input.data()), input.size()))
        return Error::Internal;

    HttpRequest request;
    request.url = "https://iamcredentials.googleapis.com/v1/projects/-/serviceAccounts/" +
                  EncodeComponent(signer) + ":signBlob";
    request.method = "POST";
    request.headers = {authorization, "Content-Type: application/json"};
    request.body = "{\"payload\":\"" + std::string(reinterpret_cast<const char *>(buffer.data()), size) +
                   "\"}";
    request.max_response = 8192;
    HttpResponse response;
    if (!HttpPerform(request, response))
        return Error::Unavailable;
    switch (response.status) {
    case 200:
        break;
    case 401:
        return Error::Unauthenticated;
    case 403:
        return Error::AccessDenied;
    case 404:
        return Error::NotFound;
    case 429:
        return Error::ResourceExhausted;
    default:
        return response.status >= 500 ? Error::Unavailable : Error::Internal;
    }

    rapidjson::Document doc;
    doc.Parse<rapidjson::kParseIterativeFlag>(response.body.data(), response.body.size());
    if (!doc.IsObject())
        return Error::Internal;
    const auto blob = doc.FindMember("signedBlob");
    if (blob == doc.MemberEnd() || !blob->value.IsString() ||
        mbedtls_base64_decode(buffer.data(), buffer.size(), &size,
                              reinterpret_cast<const unsigned char *>(blob->value.GetString()),
                              blob->value.GetStringLength()) || !size)
        return Error::Internal;
    signature.assign(reinterpret_cast<const char *>(buffer.data()), size);
    return Error::Ok;
}
} // namespace bucket::gcs
