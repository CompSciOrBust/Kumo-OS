#ifndef KUMO_TCC_ARM_ACLE_H
#define KUMO_TCC_ARM_ACLE_H

#include <stdint.h>

/* libnx's CRC helpers use these ACLE operations. TinyCC has no CRC builtins. */
static inline uint32_t kumoTccCrc(uint32_t crc, uint64_t value,
                                  unsigned bits, uint32_t polynomial)
{
    for (unsigned i = 0; i < bits; ++i) {
        uint32_t low = (crc ^ (uint32_t)value) & 1;
        crc = (crc >> 1) ^ ((0u - low) & polynomial);
        value >>= 1;
    }
    return crc;
}

#define KUMO_TCC_CRC(name, type, bits, polynomial) \
    static inline uint32_t name(uint32_t crc, type value) \
    { \
        return kumoTccCrc(crc, value, bits, polynomial); \
    }

KUMO_TCC_CRC(__crc32b, uint8_t, 8, 0xedb88320u)
KUMO_TCC_CRC(__crc32h, uint16_t, 16, 0xedb88320u)
KUMO_TCC_CRC(__crc32w, uint32_t, 32, 0xedb88320u)
KUMO_TCC_CRC(__crc32d, uint64_t, 64, 0xedb88320u)
KUMO_TCC_CRC(__crc32cb, uint8_t, 8, 0x82f63b78u)
KUMO_TCC_CRC(__crc32ch, uint16_t, 16, 0x82f63b78u)
KUMO_TCC_CRC(__crc32cw, uint32_t, 32, 0x82f63b78u)
KUMO_TCC_CRC(__crc32cd, uint64_t, 64, 0x82f63b78u)

#undef KUMO_TCC_CRC

#endif
