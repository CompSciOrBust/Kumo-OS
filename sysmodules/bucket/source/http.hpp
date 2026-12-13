#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace bucket {
struct HttpRequest {
    std::string url, method = "GET", body;
    std::vector<std::string> headers;
    std::size_t max_response = 1024 * 1024;
    long timeout_seconds = 60;
};

struct HttpResponse {
    long status = 0;
    std::string body;
    std::vector<std::string> headers;
};

// HTTPS only, no redirects. Returns false on transport, limit or TLS failure.
// Response fields are reset on each call. Call curl_global_init at startup.
bool HttpPerform(const HttpRequest &request, HttpResponse &response);
} // namespace bucket
