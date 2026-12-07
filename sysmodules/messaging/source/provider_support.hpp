#pragma once
#include "provider.hpp"
#include <curl/curl.h>
#include <rapidjson/document.h>

// Internal bounded transport and message-codec helpers shared by cloud adapters.
namespace messaging::detail {
inline constexpr std::size_t MaxResponseBytes = 64 * 1024;

struct HttpReply {
    Status transport = Status::Unavailable;
    long status = 0;
    CURLcode curl_code = CURLE_OK;
    std::string body, cache_control, age;
};

HttpReply Perform(const std::string &url, const std::string *request, curl_slist *headers,
                  long timeout_seconds);
bool DecodeBase64(std::string_view input, std::string &output);
std::string Base64(std::string_view input);
bool HasUniqueFields(const rapidjson::Value &object);
std::string_view Field(const rapidjson::Value &object, const char *name);
bool ReadMessage(const rapidjson::Value &value, Delivery &delivery);
} // namespace messaging::detail
