#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace bucket::gcs {
struct AccessToken {
    std::string value;
    std::uint32_t expires_in = 0;
};

// Parse the OAuth response without accepting a token that can inject headers.
bool ParseAccessToken(const char *data, std::size_t size, AccessToken &out);
} // namespace bucket::gcs
