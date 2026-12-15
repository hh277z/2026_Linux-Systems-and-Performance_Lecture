/* crc32.h: CRC-32 (IEEE, the one zlib uses). */
#ifndef CRC32_H
#define CRC32_H
#include <stddef.h>
#include <stdint.h>

static inline uint32_t crc32_update(uint32_t crc, const void *buf, size_t len)
{
    static uint32_t table[256];
    if (!table[1]) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) {
                c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            }
            table[i] = c;
        }
    }
    const unsigned char *p = buf;
    crc = ~crc;
    while (len--) {
        crc = table[(crc ^ *p++) & 0xff] ^ (crc >> 8);
    }
    return ~crc;
}

static inline uint32_t crc32(const void *buf, size_t len)
{
    return crc32_update(0, buf, len);
}
#endif
