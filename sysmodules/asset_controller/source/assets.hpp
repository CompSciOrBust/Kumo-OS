#pragma once
#include <string>
#include <string_view>
#include <rapidjson/document.h>

namespace assets {
// Restrict both configuration and URL paths to ordinary relative components.
inline bool SafeRelative(std::string_view path) {
    if (path.empty() || path.front() == '/' || path.back() == '/')
        return false;
    while (!path.empty()) {
        auto slash = path.find('/');
        auto part = path.substr(0, slash);
        if (part.empty() || part == "." || part == "..")
            return false;
        for (char c : part)
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '.' || c == '-' || c == '_' || c == '~'))
                return false;
        if (slash == path.npos)
            break;
        path.remove_prefix(slash + 1);
    }
    return true;
}

inline const char *MediaType(std::string_view path) {
    auto dot = path.rfind('.');
    auto ext = dot == path.npos ? std::string_view{} : path.substr(dot);
    if (ext == ".html" || ext == ".htm")
        return "text/html; charset=utf-8";
    if (ext == ".css")
        return "text/css; charset=utf-8";
    if (ext == ".js")
        return "text/javascript; charset=utf-8";
    if (ext == ".json")
        return "application/json";
    if (ext == ".png")
        return "image/png";
    if (ext == ".jpg" || ext == ".jpeg")
        return "image/jpeg";
    if (ext == ".svg")
        return "image/svg+xml";
    if (ext == ".ico")
        return "image/x-icon";
    if (ext == ".webp")
        return "image/webp";
    if (ext == ".woff2")
        return "font/woff2";
    return "application/octet-stream";
}

struct Config {
    std::string base_path, index_file, volume, not_found_file;
};
inline bool ParseConfig(std::string_view input, Config &out) {
    rapidjson::Document doc;
    doc.Parse(input.data(), input.size());
    if (doc.HasParseError() || !doc.IsObject() || !doc.HasMember("base_path") ||
        !doc["base_path"].IsString() || !doc.HasMember("index_file") ||
        !doc["index_file"].IsString())
        return false;
    std::string_view base(doc["base_path"].GetString(), doc["base_path"].GetStringLength());
    std::string_view index(doc["index_file"].GetString(), doc["index_file"].GetStringLength());
    auto separator = base.find(":/");
    if (separator == base.npos || !SafeRelative(index))
        return false;
    auto volume = base.substr(0, separator);
    auto directory = base.substr(separator + 2);
    if ((volume != "system" && volume != "user" && volume != "safe" && volume != "prodinfof" &&
         volume != "sdmc") ||
        (!directory.empty() && !SafeRelative(directory)))
        return false;
    std::string not_found;
    if (doc.HasMember("not_found_file")) {
        if (!doc["not_found_file"].IsString())
            return false;
        std::string_view value(doc["not_found_file"].GetString(),
                               doc["not_found_file"].GetStringLength());
        if (!SafeRelative(value))
            return false;
        not_found = value;
    }
    out = {std::string(base), std::string(index), std::string(volume), std::move(not_found)};
    return true;
}
inline bool Resolve(const Config &config, std::string_view path, std::string &out) {
    if (path.empty() || path.front() != '/')
        return false;
    auto relative = path == "/" ? std::string_view(config.index_file) : path.substr(1);
    if (config.base_path.empty() || !SafeRelative(relative))
        return false;
    out = config.base_path + (config.base_path.back() == '/' ? "" : "/") + std::string(relative);
    return true;
}
} // namespace assets
