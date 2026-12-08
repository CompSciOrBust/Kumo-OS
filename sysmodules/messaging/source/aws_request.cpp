#include "aws_request.hpp"
#include "platform.hpp"
#include "credentials.hpp"
#include <kumo/cloud/aws_query_signing.hpp>
#include <cloud_metadata/client.hpp>
#include <array>
#include <memory>

namespace messaging {
using namespace detail;

namespace {
bool GetAwsCredentials(const RequestCredential *identity, kumo::cloud::AwsCredentials &credentials) {
    if (identity) {
        credentials = identity->aws;
        return kumo::cloud::ValidAwsCredentials(credentials);
    }
    Service service{};
    if (!HasService(cloud_metadata::AuthServiceName) || R_FAILED(cloud_metadata::client::ConnectAuth(service)))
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
    return !credentials.session_token.empty() && kumo::cloud::ValidAwsCredentials(credentials);
}

} // namespace

HttpReply RequestAws(const RequestCredential *identity, std::string_view host, std::string_view region,
                     std::string_view service, std::string_view content_type, std::string_view target,
                     const std::string &body, long timeout) {
    kumo::cloud::AwsCredentials credentials;
    if (!GetAwsCredentials(identity, credentials))
        return {};
    char stamp[32];
    std::string authorization;
    if (!kumo::cloud::SignRegionalAwsPost(credentials, host, region, service, content_type, target, body,
                                         stamp, authorization))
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

} // namespace messaging
