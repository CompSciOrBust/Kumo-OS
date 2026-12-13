#include "http.hpp"
#include <curl/curl.h>
#include <limits>
#ifdef __SWITCH__
#include <switch.h>
#include <cstdio>
#include <cstring>
#endif

namespace bucket {

namespace {
struct Output {
    HttpResponse *response;
    std::size_t limit;
    bool overflow;
};

size_t Body(char *p, size_t size, size_t count, void *user) {
    auto &out = *static_cast<Output *>(user);
    if (size && count > std::numeric_limits<size_t>::max() / size)
        return 0;
    size_t n = size * count;
    if (n > out.limit - out.response->body.size()) {
        out.overflow = true;
        return 0;
    }
    out.response->body.append(p, n);
    return n;
}

size_t Header(char *p, size_t size, size_t count, void *user) {
    auto &out = *static_cast<Output *>(user);
    if (size && count > std::numeric_limits<size_t>::max() / size)
        return 0;
    size_t n = size * count;
    if (n > 8192 || out.response->headers.size() >= 128) {
        out.overflow = true;
        return 0;
    }
    out.response->headers.emplace_back(p, n);
    return n;
}
} // namespace

bool HttpPerform(const HttpRequest &request, HttpResponse &response) {
    response = {};
    if (request.url.compare(0, 8, "https://") || request.max_response > 16 * 1024 * 1024 ||
        request.body.size() > 16 * 1024 * 1024)
        return false;
    CURL *curl = curl_easy_init();
    if (!curl)
        return false;
    curl_slist *headers = nullptr;
    bool ok = true;
    for (const auto &h : request.headers) {
        if (h.find_first_of("\r\n") != std::string::npos) {
            ok = false;
            break;
        }
        auto next = curl_slist_append(headers, h.c_str());
        if (!next) {
            ok = false;
            break;
        }
        headers = next;
    }
    Output output{&response, request.max_response, false};
    if (ok) {
#ifdef BUCKET_TEST_HTTP
        auto path = request.url.find('/', 8);
        if (path == std::string::npos) {
            curl_slist_free_all(headers);
            curl_easy_cleanup(curl);
            return false;
        }
        std::string test_url = "http://10.0.2.2:18765" + request.url.substr(path);
        curl_easy_setopt(curl, CURLOPT_URL, test_url.c_str());
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS, long(CURLPROTO_HTTP));
#else
        curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS, long(CURLPROTO_HTTPS));
#endif
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
        curl_easy_setopt(curl, CURLOPT_PATH_AS_IS, 1L);
        curl_easy_setopt(curl, CURLOPT_NOBODY, request.method == "HEAD" ? 1L : 0L);
        curl_easy_setopt(curl, CURLOPT_PROXY, "");
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
        curl_easy_setopt(curl, CURLOPT_SSL_SESSIONID_CACHE, 0L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, request.timeout_seconds);
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, Body);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &output);
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, Header);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, &output);
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, request.method.c_str());
        if (!request.body.empty() || request.method == "POST" || request.method == "PUT") {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request.body.data());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(request.body.size()));
        }
        auto curl_result = curl_easy_perform(curl);
#ifdef __SWITCH__
        if (curl_result != CURLE_OK) {
            char message[80];
            int n = std::snprintf(message, sizeof(message), "[bucket] HTTPS transport error %d\n",
                                  int(curl_result));
            if (n > 0 && static_cast<size_t>(n) < sizeof(message))
                svcOutputDebugString(message, n);
        }
#endif
        ok = curl_result == CURLE_OK && !output.overflow;
        if (ok)
            ok = curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.status) == CURLE_OK;
    }
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    if (!ok)
        response = {};
    return ok;
}
} // namespace bucket
