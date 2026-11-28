#include "websocket.hpp"

#include <mbedtls/base64.h>
#define MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS
#include <mbedtls/private/sha1.h>
#undef MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS

#include <array>
#include <cstring>

namespace agw::websocket {

bool AcceptKey(std::string_view key, std::array<char, 29>& accept) {
    constexpr std::string_view guid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    constexpr std::size_t key_length = 24;
    if (key.size() != key_length) return false;

    std::array<unsigned char, 16> decoded;
    std::size_t length{};
    if (mbedtls_base64_decode(decoded.data(), decoded.size(), &length,
                             reinterpret_cast<const unsigned char*>(key.data()), key.size()) ||
        length != decoded.size()) return false;
    std::array<unsigned char, key_length + 1> canonical;
    if (mbedtls_base64_encode(canonical.data(), canonical.size(), &length, decoded.data(), decoded.size()) ||
        length != key_length || std::memcmp(key.data(), canonical.data(), key_length)) return false;

    std::array<unsigned char, key_length + guid.size()> source;
    std::memcpy(source.data(), key.data(), key_length);
    std::memcpy(source.data() + key_length, guid.data(), guid.size());
    std::array<unsigned char, 20> digest;
    if (mbedtls_sha1(source.data(), source.size(), digest.data())) return false;
    return mbedtls_base64_encode(reinterpret_cast<unsigned char*>(accept.data()), accept.size(),
                                 &length, digest.data(), digest.size()) == 0 && length == 28;
}

}
