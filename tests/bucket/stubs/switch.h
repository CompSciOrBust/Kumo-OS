#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

using Result = unsigned;
using u64 = std::uint64_t;

struct Service {};

#define R_FAILED(x) ((x) != 0)

inline void serviceClose(Service *) {}

inline constexpr int TimeType_NetworkSystemClock = 0;

inline Result timeGetCurrentTime(int, u64 *out) {
    *out = 1767225600;
    return 0;
}

// Request-construction tests stub both hashing and signing; this is not cryptography.
inline std::string hashed_input;
inline void sha256CalculateHash(void *out, const void *data, size_t size) {
    hashed_input.assign(data ? static_cast<const char *>(data) : "", size);
    for (size_t i = 0; i < 32; ++i)
        static_cast<unsigned char *>(out)[i] = 0;
}
