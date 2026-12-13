/* SPDX-License-Identifier: GPL-3.0-or-later */
/* CRC-32 of the payload: see crc.h. */
#include "crc.h"

/* CRC of the 16 values of 4 bits (reflected polynomial 0xEDB88320). */
static const uint32_t crc_nib[16] = {
    0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
    0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
    0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
    0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
};

uint32_t fart_crc32(const uint8_t *d, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= d[i];
        c = crc_nib[c & 0xfu] ^ (c >> 4);
        c = crc_nib[c & 0xfu] ^ (c >> 4);
    }
    return ~c;
}
