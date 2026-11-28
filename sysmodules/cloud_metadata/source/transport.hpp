#pragma once

#include <string>
#include <vector>

namespace cloud_metadata {
struct Response {
    long status = 0;
    std::string body;
    std::vector<std::string> headers;
};

bool Request(const char *method, const std::string &path, const std::vector<std::string> &headers,
             std::size_t max, Response &out);

bool HasGoogleFlavor(const Response &response);
} // namespace cloud_metadata
