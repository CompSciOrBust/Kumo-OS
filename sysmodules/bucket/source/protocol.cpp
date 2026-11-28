#include <bucket/protocol.hpp>

namespace bucket {
bool ValidUtf8(const char *data, std::size_t size) {
    if (!data && size)
        return false;
    const auto *p = reinterpret_cast<const unsigned char *>(data);
    for (std::size_t i = 0; i < size;) {
        const auto c = p[i++];
        if (c == 0)
            return false;
        if (c < 0x80)
            continue;
        unsigned count;
        std::uint32_t value, minimum;
        if (c >= 0xc2 && c <= 0xdf) {
            count = 1;
            value = c & 0x1f;
            minimum = 0x80;
        } else if (c >= 0xe0 && c <= 0xef) {
            count = 2;
            value = c & 0x0f;
            minimum = 0x800;
        } else if (c >= 0xf0 && c <= 0xf4) {
            count = 3;
            value = c & 0x07;
            minimum = 0x10000;
        } else
            return false;
        if (count > size - i)
            return false;
        while (count--) {
            const auto next = p[i++];
            if ((next & 0xc0) != 0x80)
                return false;
            value = (value << 6) | (next & 0x3f);
        }
        if (value < minimum || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff))
            return false;
    }
    return true;
}

bool ValidLogicalName(const char *data, std::size_t size) {
    if (!data || !size || size > MaxLogicalName)
        return false;
    for (std::size_t i = 0; i < size; ++i) {
        const unsigned char c = static_cast<unsigned char>(data[i]);
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_'))
            return false;
    }
    return true;
}

bool ValidKey(const char *data, std::size_t size, bool allow_empty) {
    return (allow_empty || size != 0) && size <= MaxKey && ValidUtf8(data, size);
}
} // namespace bucket
