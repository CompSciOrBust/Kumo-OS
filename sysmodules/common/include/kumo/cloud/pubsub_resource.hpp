#pragma once

#include <kumo/cloud/credential_config.hpp>

namespace kumo::cloud {

inline bool ValidPubSubResource(std::string_view resource, std::string_view type) {
    if (!resource.starts_with("projects/"))
        return false;
    resource.remove_prefix(sizeof("projects/") - 1);
    const auto slash = resource.find('/');
    if (slash == resource.npos || slash == 0 || slash > 63)
        return false;
    const auto project = resource.substr(0, slash);
    if (!std::ranges::all_of(project, [](char ch) { return AsciiLowerOrDigit(ch) || ch == '-'; }))
        return false;

    resource.remove_prefix(slash + 1);
    if (!resource.starts_with(type))
        return false;
    resource.remove_prefix(type.size());
    if (resource.size() < 3 || resource.size() > 255 || resource.starts_with("goog"))
        return false;
    const auto is_letter = [](char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
    };
    return is_letter(resource.front()) && std::ranges::all_of(resource, [&](char ch) {
        return is_letter(ch) || AsciiLowerOrDigit(ch) || std::string_view{"-_.~+%"}.contains(ch);
    });
}

inline std::string PubSubResourceUrl(std::string_view resource, std::string_view action) {
    std::string url = "https://pubsub.googleapis.com/v1/";
    for (char ch : resource) {
        // Escape a literal percent so the HTTP parser cannot decode it as a path separator.
        if (ch == '%')
            url += "%25";
        else
            url += ch;
    }
    url += action;
    return url;
}

} // namespace kumo::cloud
