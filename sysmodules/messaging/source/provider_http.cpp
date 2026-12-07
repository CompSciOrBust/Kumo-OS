#include "provider_support.hpp"
#include <algorithm>
#include <memory>

namespace messaging::detail {
namespace {

std::size_t ReadResponse(char *data, std::size_t size, std::size_t count, void *context) {
    auto &body = *static_cast<std::string *>(context);
    if (size && count > (MaxResponseBytes - body.size()) / size)
        return 0;
    const auto bytes = size * count;
    body.append(data, bytes);
    return bytes;
}

std::size_t ReadCacheHeaders(char *data, std::size_t size, std::size_t count, void *context) {
    auto &response = *static_cast<HttpReply *>(context);
    if (size && count > 8192 / size)
        return 0;
    const std::string_view line(data, size * count);
    const auto colon = line.find(':');
    std::string key(line.substr(0, colon));
    std::ranges::transform(key, key.begin(), [](char ch) {
        return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch;
    });
    if (colon != line.npos && (key == "cache-control" || key == "age")) {
        auto value = line.substr(colon + 1);
        while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
            value.remove_prefix(1);
        auto &field = key == "age" ? response.age : response.cache_control;
        if (field.size() + value.size() >= 1024)
            return 0;
        if (!field.empty())
            field += ',';
        field += value;
    }
    return line.size();
}

} // namespace

HttpReply Perform(const std::string &url, const std::string *request, curl_slist *headers,
                  long timeout_seconds) {
    HttpReply response;
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), &curl_easy_cleanup);
    if (!curl || curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str()) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_PROTOCOLS, long(CURLPROTO_HTTPS)) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_PROXY, "") != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYPEER, 1L) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYHOST, 2L) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_SSL_SESSIONID_CACHE, 0L) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT, 5L) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, timeout_seconds) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, ReadResponse) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &response.body) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_HEADERFUNCTION, ReadCacheHeaders) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_HEADERDATA, &response) != CURLE_OK)
        return {};
    if (request &&
        (curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, request->data()) != CURLE_OK ||
         curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDSIZE, static_cast<long>(request->size())) != CURLE_OK))
        return {};

    const auto result = curl_easy_perform(curl.get());
    response.curl_code = result;
    if (result == CURLE_COULDNT_RESOLVE_HOST || result == CURLE_COULDNT_CONNECT ||
        result == CURLE_PEER_FAILED_VERIFICATION || result == CURLE_SSL_CONNECT_ERROR)
        return response;
    if (result != CURLE_OK ||
        curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &response.status) != CURLE_OK) {
        response.transport = Status::OutcomeUnknown;
        return response;
    }
    response.transport = Status::Ok;
    return response;
}

} // namespace messaging::detail
