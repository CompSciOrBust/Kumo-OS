#pragma once

#include <kumo/cloud/aws_credentials.hpp>
#include <cstdio>
#include <memory>

namespace kumo::cloud {

inline bool ReadFile(const char *path, std::size_t max, std::string &out) {
    std::unique_ptr<std::FILE, decltype(&std::fclose)> file(std::fopen(path, "rb"), &std::fclose);
    if (!file)
        return false;
    out.resize(max + 1);
    const auto size = std::fread(out.data(), 1, out.size(), file.get());
    if (std::ferror(file.get()) || size > max)
        return false;
    out.resize(size);
    return true;
}

inline void EraseSecret(std::string &text) {
    for (volatile char &ch : text)
        ch = 0;
}

inline std::string_view TrimIni(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r");
    if (first == text.npos)
        return {};
    return text.substr(first, text.find_last_not_of(" \t\r") - first + 1);
}

inline bool ParseAwsCredentials(std::string_view text, std::string_view profile, AwsCredentials &out) {
    if (text.find('\0') != text.npos)
        return false;

    AwsCredentials parsed;
    bool selected = false, found = false;
    while (!text.empty()) {
        const auto end = text.find('\n');
        const auto line = TrimIni(text.substr(0, end));
        text.remove_prefix(end == text.npos ? text.size() : end + 1);
        if (line.empty() || line.front() == '#' || line.front() == ';')
            continue;
        if (line.front() == '[') {
            if (line.back() != ']')
                return false;
            selected = TrimIni(line.substr(1, line.size() - 2)) == profile;
            if (selected && found)
                return false;
            found |= selected;
            continue;
        }
        if (!selected)
            continue;

        const auto separator = line.find('=');
        if (separator == line.npos)
            return false;
        const auto key = TrimIni(line.substr(0, separator));
        auto *field = key == "aws_access_key_id"       ? &parsed.access_key_id
                      : key == "aws_secret_access_key" ? &parsed.secret_access_key
                      : key == "aws_session_token"     ? &parsed.session_token
                                                       : nullptr;
        if (field) {
            const auto value = TrimIni(line.substr(separator + 1));
            if (!field->empty() || value.empty())
                return false;
            *field = value;
        }
    }

    if (!found || !ValidAwsCredentials(parsed))
        return false;
    out = std::move(parsed);
    return true;
}

inline bool LoadAwsCredentials(const std::string &path, std::string_view profile, AwsCredentials &out) {
    std::string text;
    const bool loaded = ReadFile(path.c_str(), 65536, text) && ParseAwsCredentials(text, profile, out);
    EraseSecret(text);
    return loaded;
}

} // namespace kumo::cloud
