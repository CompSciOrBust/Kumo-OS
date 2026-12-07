#include "gcs_request.hpp"

namespace bucket::gcs {
std::string EncodeComponent(std::string_view value) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string result;
    for (unsigned char c : value) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
            c == '.' || c == '_' || c == '~') {
            result.push_back(static_cast<char>(c));
        } else {
            result.push_back('%');
            result.push_back(hex[c >> 4]);
            result.push_back(hex[c & 15]);
        }
    }
    return result;
}

std::string EncodeObjectPath(std::string_view key) {
    std::string out = "/";
    size_t start = 0;
    for (size_t i = 0; i <= key.size(); ++i)
        if (i == key.size() || key[i] == '/') {
            out += EncodeComponent(key.substr(start, i - start));
            if (i != key.size())
                out += '/';
            start = i + 1;
        }
    return out;
}

bool ValidGeneration(std::string_view value) {
    if (value.empty() || value.size() > 20 || value[0] == '0')
        return false;
    for (char c : value)
        if (c < '0' || c > '9')
            return false;
    return true;
}

std::string ObjectPath(std::string_view bucket, std::string_view key) {
    return "/storage/v1/b/" + EncodeComponent(bucket) + "/o/" + EncodeComponent(key);
}

std::string ListPath(std::string_view bucket, std::string_view prefix, std::string_view page_token,
                     std::uint32_t limit) {
    auto result = "/storage/v1/b/" + EncodeComponent(bucket) + "/o?prefix=" + EncodeComponent(prefix) +
                  "&maxResults=" + std::to_string(limit);
    if (!page_token.empty())
        result += "&pageToken=" + EncodeComponent(page_token);
    return result;
}

std::string UploadPath(std::string_view bucket, std::string_view key, WriteCondition condition,
                       std::string_view revision) {
    if (condition == WriteCondition::MatchRevision && !ValidGeneration(revision))
        return {};
    if (condition != WriteCondition::Replace && condition != WriteCondition::CreateOnly &&
        condition != WriteCondition::MatchRevision)
        return {};
    auto result = "/upload/storage/v1/b/" + EncodeComponent(bucket) +
                  "/o?uploadType=resumable&name=" + EncodeComponent(key);
    if (condition == WriteCondition::CreateOnly)
        result += "&ifGenerationMatch=0";
    if (condition == WriteCondition::MatchRevision)
        result += "&ifGenerationMatch=" + std::string(revision);
    return result;
}
} // namespace bucket::gcs
