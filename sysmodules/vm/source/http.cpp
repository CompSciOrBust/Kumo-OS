#include "http.hpp"

#include <cloud_metadata/client.hpp>

#include <array>
#include <mutex>

namespace kumo::vm {
namespace {

struct Body {
    std::string text;
    size_t limit;
};

size_t WriteBody(char *data, size_t size, size_t count, void *context) {
    auto &body = *static_cast<Body *>(context);
    if (size && count > (body.limit - body.text.size()) / size)
        return 0;
    const size_t bytes = size * count;
    body.text.append(data, bytes);
    return bytes;
}

bool OpenAuth(Service &service) {
    constexpr u32 AtmosphereHasService = 65100;
    const auto name = smEncodeName(cloud_metadata::AuthServiceName);
    u8 present = 0;
    return R_SUCCEEDED(tipcDispatchInOut(smGetServiceSessionTipc(), AtmosphereHasService, name, present)) &&
           present && R_SUCCEEDED(cloud_metadata::client::ConnectAuth(service));
}

bool ExchangeToken(const std::string &form, std::string &out) {
    auto reply = Fetch(cloud::GoogleTokenUrl, &form,
                       {"Content-Type: application/x-www-form-urlencoded"}, 16 * 1024);
    if (reply.transport != VmOk || reply.status != 200)
        return false;
    out = std::move(reply.body);
    return true;
}

} // namespace

HttpReply Fetch(const std::string &url, const std::string *post,
                std::initializer_list<const char *> headers, size_t limit, long timeout) {
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> list(nullptr, curl_slist_free_all);
    for (const auto *header : headers) {
        if (!header || !*header)
            continue;
        auto *updated = curl_slist_append(list.get(), header);
        if (!updated)
            return {};
        list.release();
        list.reset(updated);
    }

    Body body{{}, limit};
    if (!curl || curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str()) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_PROTOCOLS, long(CURLPROTO_HTTPS)) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_PROXY, "") != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYPEER, 1L) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYHOST, 2L) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_SSL_SESSIONID_CACHE, 0L) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT, 5L) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, timeout) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, list.get()) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, WriteBody) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &body) != CURLE_OK)
        return {};
    if (post &&
        (curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, post->data()) != CURLE_OK ||
         curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDSIZE, static_cast<long>(post->size())) != CURLE_OK))
        return {};

    const auto code = curl_easy_perform(curl.get());
    if (code == CURLE_COULDNT_RESOLVE_HOST || code == CURLE_COULDNT_CONNECT ||
        code == CURLE_PEER_FAILED_VERIFICATION || code == CURLE_SSL_CONNECT_ERROR)
        return {};
    long status = 0;
    if (code != CURLE_OK || curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status) != CURLE_OK)
        return {.transport = post ? VmOutcomeUnknown : VmUnavailable};
    return {VmOk, status, std::move(body.text)};
}

bool NetworkTime(u64 &wall) {
    return R_SUCCEEDED(timeGetCurrentTime(TimeType_NetworkSystemClock, &wall)) &&
           wall >= 1577836800 && wall <= INT64_MAX;
}

bool GetAwsIdentity(const Target &target, cloud::AwsCredentials &out) {
    if (target.identity) {
        out = target.identity->aws;
        return cloud::ValidAwsCredentials(out);
    }
    Service service{};
    if (!OpenAuth(service))
        return false;

    std::array<char, 16384> buffer{};
    cloud_metadata::Output output{};
    const auto result = cloud_metadata::client::GetAwsCredentials(service, buffer.data(), buffer.size(), output);
    serviceClose(&service);
    rapidjson::Document doc;
    const bool received = R_SUCCEEDED(result) && !output.status && output.extra && output.bytes_written &&
                          output.bytes_written <= buffer.size();
    if (received)
        doc.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(
            buffer.data(), output.bytes_written);
    for (volatile char &ch : buffer)
        ch = 0;
    if (!received || doc.HasParseError() ||
        !cloud::HasFields(doc, {"AccessKeyId", "SecretAccessKey", "Token"},
                          {"Code", "LastUpdated", "Type", "Expiration"}))
        return false;

    out = {std::string(cloud::AsString(doc["AccessKeyId"])), std::string(cloud::AsString(doc["SecretAccessKey"])),
           std::string(cloud::AsString(doc["Token"]))};
    return !out.session_token.empty() && cloud::ValidAwsCredentials(out);
}

bool GetGoogleToken(const Target &target, std::string &out) {
    if (target.identity) {
        u64 wall = 0;
        const auto seconds = armTicksToNs(armGetSystemTick()) / 1'000'000'000;
        std::scoped_lock lock(target.identity->google_mutex);
        return NetworkTime(wall) && target.identity->google->Get(wall, seconds, ExchangeToken, out);
    }
    Service service{};
    if (!OpenAuth(service))
        return false;

    std::array<char, 8192> buffer{};
    cloud_metadata::Output output{};
    const auto result = cloud_metadata::client::GetGcpAccessToken(service, buffer.data(), buffer.size(), output);
    serviceClose(&service);
    const bool valid = R_SUCCEEDED(result) && !output.status && output.extra && output.bytes_written &&
                       output.bytes_written <= buffer.size() &&
                       std::all_of(buffer.begin(), buffer.begin() + output.bytes_written,
                                   [](char ch) { return ch >= '!' && ch <= '~'; });
    if (valid)
        out.assign(buffer.data(), output.bytes_written);
    for (volatile char &ch : buffer)
        ch = 0;
    return valid;
}

} // namespace kumo::vm
