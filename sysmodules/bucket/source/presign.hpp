#pragma once

#include <bucket/protocol.hpp>
#include <ctime>
#include <string>
#include <string_view>

namespace bucket {
inline bool ValidPresignKey(std::string_view key) {
    if (!ValidKey(key.data(), key.size()))
        return false;
    // Browsers normalize period-only path segments before sending the request.
    for (;;) {
        const auto slash = key.find('/');
        const auto segment = key.substr(0, slash);
        if (segment == "." || segment == "..")
            return false;
        if (slash == key.npos)
            return true;
        key.remove_prefix(slash + 1);
    }
}

inline bool FormatSigningTime(std::int64_t wall, std::string &stamp) {
    if (wall < 1577836800)
        return false;
    const std::time_t time = wall;
    std::tm utc{};
    char buffer[17];
    if (!gmtime_r(&time, &utc) || std::strftime(buffer, sizeof(buffer), "%Y%m%dT%H%M%SZ", &utc) != 16)
        return false;
    stamp.assign(buffer, 16);
    return true;
}

inline std::string CanonicalSignedRequest(bool upload, const std::string &path, const std::string &query,
                                         const std::string &headers, std::string_view names) {
    return (upload ? "PUT\n" : "GET\n") + path + "\n" + query + "\n" + headers + "\n" +
           std::string(names) + "\nUNSIGNED-PAYLOAD";
}

inline std::string SignatureHex(std::string_view bytes) {
    constexpr char digits[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(bytes.size() * 2);
    for (const unsigned char b : bytes) {
        hex += digits[b >> 4];
        hex += digits[b & 15];
    }
    return hex;
}
} // namespace bucket
