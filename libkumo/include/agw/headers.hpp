#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace agw::sdk {

struct Header {
    std::string_view name;
    std::string_view value;
};

// Header names use ASCII case-insensitive comparison. Values are never joined:
// callers must decide how to interpret repeated fields.
inline bool HeaderNameEquals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        auto lower = [](unsigned char c) {
            return c >= 'A' && c <= 'Z' ? static_cast<unsigned char>(c + ('a' - 'A')) : c;
        };
        if (lower(a[i]) != lower(b[i])) return false;
    }
    return true;
}

// Returns false for both absent and repeated fields, preserving the distinction
// between a single empty value and an absent value.
inline bool SingleHeader(std::span<const Header> headers, std::string_view name,
                         std::string_view &value) {
    bool found = false;
    for (const auto &header : headers) {
        if (!HeaderNameEquals(header.name, name)) continue;
        if (found) return false;
        found = true;
        value = header.value;
    }
    return found;
}

inline constexpr std::size_t MaxHeaders = 32, MaxHeaderBytes = 8192;
inline bool HeaderToken(std::string_view name) {
    if (name.empty()) return false;
    for (unsigned char c : name) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || std::string_view("!#$%&'*+-.^_`|~").find(c) != name.npos) continue;
        return false;
    }
    return true;
}
inline bool HeaderValue(std::string_view value) {
    for (unsigned char c : value)
        if ((c < 32 && c != '\t') || c == 127) return false;
    return value.empty() || ((value.front() != ' ' && value.front() != '\t') &&
                             (value.back() != ' ' && value.back() != '\t'));
}
inline bool EncodeHeaders(std::span<const Header> headers, std::span<std::byte> out,
                          std::size_t &written, bool lowercase = false) {
    written = 0;
    if (headers.size() > MaxHeaders) return false;
    for (const auto &h : headers) {
        if (!HeaderToken(h.name) || !HeaderValue(h.value) || h.name.size() > 65535 ||
            h.value.size() > 65535 || 4 + h.name.size() + h.value.size() > out.size() - written ||
            4 + h.name.size() + h.value.size() > MaxHeaderBytes - written) return false;
        auto put = [&](unsigned v) { out[written++] = std::byte(v); out[written++] = std::byte(v >> 8); };
        put(h.name.size()); put(h.value.size());
        for (unsigned char c : h.name) out[written++] = std::byte(lowercase && c >= 'A' && c <= 'Z' ? c + 32 : c);
        for (unsigned char c : h.value) out[written++] = std::byte(c);
    }
    return true;
}
inline bool DecodeHeaders(std::span<const std::byte> bytes, std::size_t count,
                          std::span<Header> out) {
    if (count > MaxHeaders || count > out.size() || bytes.size() > MaxHeaderBytes) return false;
    std::size_t pos = 0;
    for (std::size_t i = 0; i < count; ++i) {
        if (bytes.size() - pos < 4) return false;
        auto get = [&](std::size_t p) { return std::to_integer<unsigned>(bytes[p]) | (std::to_integer<unsigned>(bytes[p+1]) << 8); };
        auto n = get(pos), v = get(pos + 2); pos += 4;
        if (n + v > bytes.size() - pos) return false;
        auto ptr = reinterpret_cast<const char *>(bytes.data() + pos);
        out[i] = {{ptr, n}, {ptr + n, v}}; pos += n + v;
        if (!HeaderToken(out[i].name) || !HeaderValue(out[i].value)) return false;
    }
    return pos == bytes.size();
}
} // namespace agw::sdk
