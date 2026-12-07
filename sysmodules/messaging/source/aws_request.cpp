#include "aws_request.hpp"
#include "platform.hpp"
#include "../../bucket/source/s3_credentials.hpp"
#include <cloud_metadata/aws_signing.hpp>
#include <cloud_metadata/client.hpp>
#include <array>
#include <ctime>
#include <memory>

namespace messaging {
using namespace detail;

namespace {
AwsConfig aws_config;

bool AwsCredentials(bucket::s3::Credentials &credentials) {
    if (aws_config.type == "aws_access_key") {
        credentials = {aws_config.access_key_id, aws_config.secret_access_key, aws_config.session_token};
        return bucket::s3::ValidCredentials(credentials);
    }
    Service service{};
    if (!HasService("cld:meta") || R_FAILED(cloud_metadata::client::Connect(service)))
        return false;
    std::array<char, 16384> buffer{};
    cloud_metadata::Output output{};
    const auto result =
        cloud_metadata::client::GetAwsCredentials(service, buffer.data(), buffer.size(), output);
    serviceClose(&service);
    rapidjson::Document doc;
    const bool received = R_SUCCEEDED(result) && !output.status && output.extra && output.bytes_written &&
                          output.bytes_written <= buffer.size();
    if (received)
        doc.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(
            buffer.data(), output.bytes_written);
    for (volatile char &c : buffer)
        c = 0;
    if (!received || doc.HasParseError() || !doc.IsObject() || !HasUniqueFields(doc))
        return false;
    credentials = {std::string(Field(doc, "AccessKeyId")), std::string(Field(doc, "SecretAccessKey")),
                   std::string(Field(doc, "Token"))};
    return !credentials.session_token.empty() && bucket::s3::ValidCredentials(credentials);
}

} // namespace

HttpReply RequestAws(std::string_view host, std::string_view region, std::string_view service,
                     std::string_view content_type, std::string_view target, const std::string &body,
                     long timeout) {
    bucket::s3::Credentials credentials;
    if (!AwsCredentials(credentials))
        return {};
    u64 wall = 0;
    if (R_FAILED(timeGetCurrentTime(TimeType_NetworkSystemClock, &wall)) || wall < 1577836800 ||
        wall > INT64_MAX)
        return {};
    time_t now = wall;
    tm utc{};
    char stamp[32];
    if (!gmtime_r(&now, &utc) || !std::strftime(stamp, sizeof(stamp), "%Y%m%dT%H%M%SZ", &utc))
        return {};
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
    // Both AWS protocols post to the regional root; the resource is in the body.
    const auto canonical = "POST\n/\n\n" + canonical_headers + "\n" + signed_headers + "\n" + hash;
    std::string authorization;
    const bool signed_ok =
        cloud_metadata::client::SignAwsV4(credentials.access_key_id, credentials.secret_access_key, stamp,
                                          region, service, canonical, signed_headers, authorization);
    for (volatile char &c : credentials.secret_access_key)
        c = 0;
    if (!signed_ok)
        return {};
    curl_slist *list = nullptr;
    const auto append = [&](const std::string &header) {
        auto *next = curl_slist_append(list, header.c_str());
        if (!next)
            return false;
        list = next;
        return true;
    };
    if (!append("Content-Type: " + std::string(content_type)) || !append("Host: " + std::string(host)) ||
        !append("X-Amz-Date: " + std::string(stamp)) || !append("Authorization: " + authorization) ||
        (!target.empty() && !append("X-Amz-Target: " + std::string(target)))) {
        curl_slist_free_all(list);
        return {};
    }
    if (!credentials.session_token.empty()) {
        auto *next = curl_slist_append(list, ("X-Amz-Security-Token: " + credentials.session_token).c_str());
        if (!next) {
            curl_slist_free_all(list);
            return {};
        }
        list = next;
    }
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(list, &curl_slist_free_all);
    return Perform("https://" + std::string(host) + "/", &body, headers.get(), timeout);
}

void ConfigureAws(const AwsConfig &config) {
    aws_config = config;
}
} // namespace messaging
