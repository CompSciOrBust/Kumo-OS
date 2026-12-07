#include "config.hpp"
#include "../http/http.hpp"

#include <rapidjson/document.h>

#include <cstdio>
#include <memory>
#include <new>

namespace agw {
namespace {

using Json = rapidjson::Value;
constexpr auto MaxConfigSize = 128 * 1024;

std::string_view String(const Json& value) {
    return {value.GetString(), value.GetStringLength()};
}

bool AsciiAlnum(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool ValidFilename(std::string_view name) {
    if (name.empty() || name == "." || name == "..") return false;
    for (const char ch : name) {
        if (!AsciiAlnum(ch) && ch != '-' && ch != '_' && ch != '.') return false;
    }
    return true;
}

// The schema admits only a root object and its two listener objects.
// Bound nesting before the DOM build, including nesting in unknown fields.
bool ValidNesting(std::string_view json) {
    int depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (const auto c : json) {
        if (in_string) {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') in_string = false;
        } else if (c == '"') {
            in_string = true;
        } else if (c == '{' || c == '[') {
            if (++depth > 2) return false;
        } else if (c == '}' || c == ']') {
            if (--depth < 0) return false;
        }
    }
    return depth == 0 && !in_string;
}

bool Listener(const Json& object, ListenerConfig& listener, Config* tls) {
    if (!object.IsObject()) return false;
    unsigned seen = 0;
    listener.host.assign("*");
    for (const auto& entry : object.GetObject()) {
        const auto key = String(entry.name);
        const auto& value = entry.value;
        unsigned bit;
        if (key == "port") {
            bit = 1;
            if (!value.IsUint() || value.GetUint() == 0 || value.GetUint() > 65535) return false;
            listener.port = static_cast<std::uint16_t>(value.GetUint());
        } else if (key == "bind") {
            bit = 2;
            if (!value.IsString() || (String(value) != "primary" && String(value) != "loopback")) return false;
            listener.primary = String(value) == "primary";
        } else if (key == "host") {
            bit = 4;
            if (!value.IsString()) return false;
            const auto host = String(value);
            if ((host != "*" && !http::valid_host(host)) || !listener.host.assign(host)) return false;
        } else if (tls && (key == "certificate" || key == "private_key")) {
            bit = key == "certificate" ? 8 : 16;
            auto& target = bit == 8 ? tls->certificate : tls->private_key;
            if (!value.IsString() || !ValidFilename(String(value)) || !target.assign(String(value))) return false;
        } else {
            return false;
        }
        if (seen & bit) return false;
        seen |= bit;
    }
    listener.enabled = (seen & 1) && (!tls || (seen & 24) == 24);
    return listener.enabled;
}

}

bool ParseConfig(std::string_view json, Config& output) {
    if (json.empty() || json.size() > MaxConfigSize || json.find('\0') != json.npos || !ValidNesting(json)) return false;
    rapidjson::Document doc;
    doc.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(json.data(), json.size());
    if (doc.HasParseError() || !doc.IsObject()) return false;

    Config config;
    unsigned seen = 0;
    for (const auto& entry : doc.GetObject()) {
        const auto key = String(entry.name);
        unsigned bit;
        if (key == "version") {
            bit = 1;
            if (!entry.value.IsUint() || entry.value.GetUint() != 1) return false;
        } else if (key == "http") {
            bit = 2;
            if (!Listener(entry.value, config.http, nullptr)) return false;
        } else if (key == "https") {
            bit = 4;
            if (!Listener(entry.value, config.https, &config)) return false;
        } else {
            return false;
        }
        if (seen & bit) return false;
        seen |= bit;
    }
    if (!(seen & 1) || !(seen & 6)) return false;
    if (config.http.enabled && config.https.enabled && config.http.port == config.https.port) return false;
    output = config;
    return true;
}

bool LoadConfig(Config& output) {
    constexpr auto path = "system:/api_gateway/config.json";
    const auto bytes = std::unique_ptr<char[]>(new (std::nothrow) char[MaxConfigSize + 1]);
    if (!bytes) return false;
    auto* file = std::fopen(path, "rb");
    if (!file) return false;
    const auto length = std::fread(bytes.get(), 1, MaxConfigSize + 1, file);
    const auto success = std::feof(file) && !std::ferror(file);
    const auto closed = std::fclose(file) == 0;
    return success && closed && ParseConfig({bytes.get(), length}, output);
}

}
