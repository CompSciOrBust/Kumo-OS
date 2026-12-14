#include "provider.hpp"
#include <kumo/cloud/aws_query_signing.hpp>
#include <kumo/cloud_metadata.h>
#include <curl/curl.h>
#include <array>
#include <mutex>

namespace kumo::llm {
namespace {

using Curl = std::unique_ptr<CURL, decltype(&curl_easy_cleanup)>;
using Headers = std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)>;
constexpr char ContentType[] = "application/json";

bool Header(Headers &headers, const std::string &value) {
    auto *entry = curl_slist_append(headers.get(), value.c_str());
    if (!entry)
        return false;
    headers.release();
    headers.reset(entry);
    return true;
}

template <class T> bool Option(CURL *curl, CURLoption option, T value) {
    return curl_easy_setopt(curl, option, value) == CURLE_OK;
}

bool Setup(CURL *curl, const std::string &url, const std::string &body, const Headers &headers, long timeout) {
    return curl && Option(curl, CURLOPT_URL, url.c_str()) &&
           Option(curl, CURLOPT_PROTOCOLS, long(CURLPROTO_HTTPS)) && Option(curl, CURLOPT_PROXY, "") &&
           Option(curl, CURLOPT_SSL_VERIFYPEER, 1L) && Option(curl, CURLOPT_SSL_VERIFYHOST, 2L) &&
           Option(curl, CURLOPT_SSL_SESSIONID_CACHE, 0L) && Option(curl, CURLOPT_NOSIGNAL, 1L) &&
           Option(curl, CURLOPT_CONNECTTIMEOUT, 5L) && Option(curl, CURLOPT_TIMEOUT, timeout) &&
           Option(curl, CURLOPT_HTTPHEADER, headers.get()) && Option(curl, CURLOPT_POSTFIELDS, body.data()) &&
           Option(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
}

bool ExchangeToken(const std::string &form, std::string &out) {
    Curl curl(curl_easy_init(), curl_easy_cleanup);
    Headers headers(nullptr, curl_slist_free_all);
    const auto write = +[](char *data, size_t size, size_t count, void *context) -> size_t {
        auto &text = *static_cast<std::string *>(context);
        if (size && count > (16 * 1024 - text.size()) / size)
            return 0;
        text.append(data, size * count);
        return size * count;
    };
    long status = 0;
    out.clear();
    return Header(headers, "Content-Type: application/x-www-form-urlencoded") &&
           Setup(curl.get(), cloud::GoogleTokenUrl, form, headers, 8) &&
           Option(curl.get(), CURLOPT_WRITEFUNCTION, write) && Option(curl.get(), CURLOPT_WRITEDATA, &out) &&
           curl_easy_perform(curl.get()) == CURLE_OK &&
           curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status) == CURLE_OK && status == 200;
}

bool NetworkTime(u64 &wall) {
    return R_SUCCEEDED(timeGetCurrentTime(TimeType_NetworkSystemClock, &wall)) &&
           wall >= 1577836800 && wall <= INT64_MAX;
}

bool GetGoogleToken(Target &target, std::string &token) {
    if (target.google) {
        u64 wall = 0;
        const auto seconds = armTicksToNs(armGetSystemTick()) / 1'000'000'000;
        std::scoped_lock lock(target.google_mutex);
        return NetworkTime(wall) && target.google->Get(wall, seconds, ExchangeToken, token);
    }
    std::array<char, 8192> bytes{};
    CloudMetadataOutput out{};
    const bool ok = R_SUCCEEDED(cloudMetadataGetGcpAccessToken(bytes.data(), bytes.size(), &out)) &&
                    out.remaining_lifetime_seconds && out.bytes_written && out.bytes_written <= bytes.size() &&
                    std::all_of(bytes.begin(), bytes.begin() + out.bytes_written,
                                [](char ch) { return ch >= '!' && ch <= '~'; });
    if (ok)
        token.assign(bytes.data(), out.bytes_written);
    for (volatile char &ch : bytes)
        ch = 0;
    return ok;
}

bool GetAwsCredentials(const Target &target, cloud::AwsCredentials &credentials) {
    if (!target.aws.access_key_id.empty()) {
        credentials = target.aws;
        return true;
    }
    std::array<char, 16384> bytes{};
    CloudMetadataOutput out{};
    const bool ok = R_SUCCEEDED(cloudMetadataGetAwsCredentials(bytes.data(), bytes.size(), &out)) &&
                    out.remaining_lifetime_seconds && out.bytes_written && out.bytes_written <= bytes.size();
    rapidjson::Document doc;
    if (ok)
        doc.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(bytes.data(), out.bytes_written);
    for (volatile char &ch : bytes)
        ch = 0;
    if (!ok || doc.HasParseError() ||
        !cloud::HasFields(doc, {"AccessKeyId", "SecretAccessKey", "Token"},
                          {"Code", "LastUpdated", "Type", "Expiration"}))
        return false;
    credentials = {std::string(cloud::AsString(doc["AccessKeyId"])),
                   std::string(cloud::AsString(doc["SecretAccessKey"])),
                   std::string(cloud::AsString(doc["Token"]))};
    return !credentials.session_token.empty() && cloud::ValidAwsCredentials(credentials);
}

std::string Encode(std::string_view segment, bool keep_slashes = false) {
    std::string encoded;
    constexpr char hex[] = "0123456789ABCDEF";
    for (unsigned char ch : segment) {
        if (cloud::AsciiLowerOrDigit(ch) || (ch >= 'A' && ch <= 'Z') ||
            ch == '-' || ch == '_' || ch == '.' || ch == '~' || (keep_slashes && ch == '/')) {
            encoded += ch;
        } else {
            encoded += '%';
            encoded += hex[ch >> 4];
            encoded += hex[ch & 15];
        }
    }
    return encoded;
}

bool ConfigureAws(const Target &target, const std::string &body, std::string &url, Headers &headers) {
    cloud::AwsCredentials credentials;
    if (!GetAwsCredentials(target, credentials))
        return false;
    const auto host = "bedrock-runtime." + target.region +
                      (target.region.starts_with("cn-") ? ".amazonaws.com.cn" : ".amazonaws.com");
    const auto path = "/model/" + Encode(target.model) + "/converse-stream";
    char date[32];
    std::string authorization;
    const bool signed_ok = cloud::SignRegionalAwsPost(credentials, host, target.region, "bedrock", ContentType,
        {}, body, date, authorization, Encode(path, true));
    url = "https://" + host + path;
    return signed_ok && Header(headers, "Accept: application/vnd.amazon.eventstream") &&
           Header(headers, "X-Amz-Date: " + std::string(date)) &&
           Header(headers, "Authorization: " + authorization) &&
           (credentials.session_token.empty() || Header(headers, "X-Amz-Security-Token: " + credentials.session_token));
}

bool ConfigureVertex(Target &target, std::string &url, Headers &headers) {
    std::string token;
    if (!GetGoogleToken(target, token))
        return false;
    const auto host = target.region == "global" ? "aiplatform.googleapis.com" :
                      target.region + "-aiplatform.googleapis.com";
    url = "https://" + host + "/v1/projects/" + target.project + "/locations/" + target.region +
          "/publishers/google/models/" + target.model + ":streamGenerateContent?alt=sse";
    const bool ok = Header(headers, "Authorization: Bearer " + token) && Header(headers, "Accept: text/event-stream");
    for (volatile char &ch : token)
        ch = 0;
    return ok;
}

struct Transfer {
    CURL *curl;
    Stream stream;
    const std::atomic_bool &cancelled;
    bool invalid_stream = false;
};

size_t Write(char *data, size_t size, size_t count, void *context) {
    auto &state = *static_cast<Transfer *>(context);
    const auto bytes = size * count;
    if (state.cancelled)
        return 0;
    long status = 0;
    if (curl_easy_getinfo(state.curl, CURLINFO_RESPONSE_CODE, &status) != CURLE_OK)
        return 0;
    if (status != 200)
        return bytes;
    if (!state.stream.Feed({data, bytes})) {
        state.invalid_stream = true;
        return 0;
    }
    return bytes;
}

int Progress(void *context, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    return static_cast<Transfer *>(context)->cancelled ? 1 : 0;
}

LlmStatus HttpStatus(long status) {
    if (status == 401 || status == 403)
        return LlmUnauthorized;
    if (status == 429)
        return LlmThrottled;
    if (status >= 500)
        return LlmOutcomeUnknown;
    return LlmProviderRejected;
}

}

Outcome Generate(Target &target, const std::string &body, const Emit &emit, const std::atomic_bool &cancelled) {
    if (cancelled)
        return {LlmCancelled};
    Curl curl(curl_easy_init(), curl_easy_cleanup);
    Headers headers(nullptr, curl_slist_free_all);
    const bool aws = target.provider == cloud::Cloud::Aws;
    std::string url;
    if (!Header(headers, "Content-Type: application/json") ||
        !(aws ? ConfigureAws(target, body, url, headers) : ConfigureVertex(target, url, headers)))
        return {cancelled ? LlmCancelled : LlmUnavailable};
    Transfer transfer{curl.get(), Stream(aws, emit), cancelled};
    if (cancelled)
        return {LlmCancelled};
    if (!Setup(curl.get(), url, body, headers, 90) ||
        !Option(curl.get(), CURLOPT_PATH_AS_IS, 1L) ||
        !Option(curl.get(), CURLOPT_WRITEFUNCTION, Write) || !Option(curl.get(), CURLOPT_WRITEDATA, &transfer) ||
        !Option(curl.get(), CURLOPT_NOPROGRESS, 0L) ||
        !Option(curl.get(), CURLOPT_XFERINFOFUNCTION, Progress) || !Option(curl.get(), CURLOPT_XFERINFODATA, &transfer))
        return {LlmUnavailable};
    const auto code = curl_easy_perform(curl.get());
    long http_status = 0;
    curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &http_status);
    const auto status = static_cast<unsigned>(http_status);
    if (cancelled)
        return {LlmCancelled, status};
    if (status && status != 200)
        return {HttpStatus(status), status};
    if (transfer.stream.ProviderError())
        return {LlmProviderRejected, status};
    if (transfer.invalid_stream)
        return {LlmInvalidResponse, status};
    if (code == CURLE_COULDNT_RESOLVE_HOST || code == CURLE_COULDNT_CONNECT ||
        code == CURLE_PEER_FAILED_VERIFICATION || code == CURLE_SSL_CONNECT_ERROR)
        return {LlmUnavailable, status};
    if (code != CURLE_OK)
        return {LlmOutcomeUnknown, status};
    return {transfer.stream.Complete() ? LlmDone : LlmInvalidResponse, status, transfer.stream.Usage(), transfer.stream.FinishReason()};
}
}
