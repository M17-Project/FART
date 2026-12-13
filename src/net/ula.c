/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The unique local IPv6 prefix (RFC 4193) of a station, made from its
 * callsign. See fart/net.h.
 *
 * RFC 4193 takes the 40-bit global ID from a hash of the time and an
 * EUI-64, so that two sites do not pick the same prefix. A callsign is
 * unique already, and a prefix that is a function of the callsign can
 * be computed by every station that hears the callsign: no frame has to
 * carry it. The hash is SHA-256 (FIPS 180-4), small enough to keep here.
 */
#include <string.h>

#include "fart/net.h"

static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
    0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static uint32_t ror(uint32_t x, unsigned n)
{
    return x >> n | x << (32u - n);
}

static void sha256_block(uint32_t h[8], const uint8_t *p)
{
    uint32_t w[64], a[8];

    for (unsigned i = 0; i < 16; i++)
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 |
               (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (unsigned i = 16; i < 64; i++) {
        uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    memcpy(a, h, sizeof(a));
    for (unsigned i = 0; i < 64; i++) {
        uint32_t s1 = ror(a[4], 6) ^ ror(a[4], 11) ^ ror(a[4], 25);
        uint32_t ch = (a[4] & a[5]) ^ (~a[4] & a[6]);
        uint32_t t1 = a[7] + s1 + ch + K[i] + w[i];
        uint32_t s0 = ror(a[0], 2) ^ ror(a[0], 13) ^ ror(a[0], 22);
        uint32_t mj = (a[0] & a[1]) ^ (a[0] & a[2]) ^ (a[1] & a[2]);
        uint32_t t2 = s0 + mj;

        a[7] = a[6]; a[6] = a[5]; a[5] = a[4]; a[4] = a[3] + t1;
        a[3] = a[2]; a[2] = a[1]; a[1] = a[0]; a[0] = t1 + t2;
    }
    for (unsigned i = 0; i < 8; i++)
        h[i] += a[i];
}

void fart_sha256(const uint8_t *msg, size_t len, uint8_t out[32])
{
    uint32_t h[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                      0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    uint8_t last[128];
    size_t rest = len % 64u, n;
    uint64_t bits = (uint64_t)len * 8u;

    for (size_t off = 0; off + 64 <= len; off += 64)
        sha256_block(h, msg + off);
    memset(last, 0, sizeof(last));
    if (rest)
        memcpy(last, msg + len - rest, rest);
    last[rest] = 0x80;
    n = rest < 56 ? 64 : 128;
    for (unsigned i = 0; i < 8; i++)
        last[n - 1 - i] = (uint8_t)(bits >> (8 * i));
    sha256_block(h, last);
    if (n == 128)
        sha256_block(h, last + 64);
    for (unsigned i = 0; i < 8; i++) {
        out[4 * i] = (uint8_t)(h[i] >> 24);
        out[4 * i + 1] = (uint8_t)(h[i] >> 16);
        out[4 * i + 2] = (uint8_t)(h[i] >> 8);
        out[4 * i + 3] = (uint8_t)h[i];
    }
}

int fart_ula_from_callsign(const char *callsign, uint8_t prefix[16])
{
    static const char tag[] = FART_ULA_TAG;
    uint8_t msg[sizeof(tag) + FART_ULA_CALLSIGN_MAX], md[32];
    size_t n = sizeof(tag) - 1, c = 0;

    memcpy(msg, tag, n);
    for (const char *p = callsign; p && *p; p++) {
        char ch = *p;

        if (ch >= 'a' && ch <= 'z')
            ch = (char)(ch - 'a' + 'A');
        /* Only the callsign alphabet: two spellings of one callsign
         * must never give one prefix. */
        if (!(ch >= 'A' && ch <= 'Z') && !(ch >= '0' && ch <= '9') &&
            ch != '-' && ch != '/' && ch != '.')
            return -1;
        if (c >= FART_ULA_CALLSIGN_MAX)
            return -1;
        msg[n + c++] = (uint8_t)ch;
    }
    if (c == 0)
        return -1;
    fart_sha256(msg, n + c, md);
    memset(prefix, 0, 16);
    prefix[0] = 0xfd; /* fc00::/7 with the L bit: locally assigned */
    memcpy(prefix + 1, md, 5);
    return 0;
}

void fart_ula_subnet(const uint8_t ula[16], uint16_t subnet, uint64_t iid,
                     uint8_t out[16])
{
    memcpy(out, ula, 6);
    out[6] = (uint8_t)(subnet >> 8);
    out[7] = (uint8_t)subnet;
    for (unsigned i = 0; i < 8; i++)
        out[8 + i] = (uint8_t)(iid >> (8 * (7 - i)));
}

int fart_ip6_is_ula(const uint8_t a[16])
{
    return (a[0] & 0xfe) == 0xfc;
}
