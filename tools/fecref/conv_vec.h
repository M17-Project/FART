/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Shared definitions of the golden vectors of the convolutional coding
 * of the burst profiles (tests/phy/data/conv_golden.txt): the frames,
 * the PHY header, the noisy soft bits. The generator
 * (tools/fecref/liquid-vectors.c, linked with liquid-dsp 1.6.0) and the
 * test (tests/phy/test_phy_conv.c, FART code only) include this file, so
 * both make the same input from the same numbers. Integer arithmetic
 * only: the vectors are the same on every CPU.
 */
#ifndef FART_CONV_VEC_H
#define FART_CONV_VEC_H

#include <stddef.h>
#include <stdint.h>

/* The profiles with a convolutional code and its rate (fec in
 * src/phy/fe/profiles.c): 1 = K = 7 rate 1/2, 3 = K = 7 rate 3/4
 * (punctured), 0 = none (profile 12 has a rate of the LDPC code alone).
 * Profile 1 has the FART burst framing (cgmsk.c), 2 to 13 the linear
 * framing (lphy.c). */
static const unsigned char cv_fec[] = {
    /* 0 */ 0,
    /* 1 */ 3,
    /* 2 */ 3, 1, 3, 3, 3,
    /* 7 */ 1, 3, 1, 3, 3, 0, 3,
};
#define CV_FIRST_PROFILE 1u
#define CV_LAST_PROFILE  13u
#define CV_LAST_BURST_PROFILE 1u

static const unsigned cv_lengths[] = { 0, 1, 13, 255, 256, 1500, 1600 };
#define CV_NLENGTHS (sizeof(cv_lengths) / sizeof(cv_lengths[0]))

/* Noise levels (see cv_soft()) and seeds of the decoder vectors. */
static const unsigned cv_levels[] = { 8, 13, 16 };
#define CV_NLEVELS (sizeof(cv_levels) / sizeof(cv_levels[0]))
#define CV_NSEEDS 2u

static inline uint32_t cv_rand(uint32_t *s)
{
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

/* Frame of len bytes of the test case (profile, len). */
static inline void cv_frame(unsigned profile, unsigned len, uint8_t *f)
{
    uint32_t s = 0x9e3779b9u ^ (profile << 16) ^ len;
    for (unsigned i = 0; i < len; i++)
        f[i] = (uint8_t)(cv_rand(&s) >> 24);
}

/* CRC-8 of the PHY header, polynomial 0x07, MSB first. */
static inline uint8_t cv_crc8(const uint8_t *d, size_t n, uint8_t crc)
{
    for (size_t i = 0; i < n; i++) {
        crc ^= d[i];
        for (int b = 0; b < 8; b++)
            crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x07)
                               : (uint8_t)(crc << 1);
    }
    return crc;
}

/* PHY header of a burst with the convolutional code (code bit 0), as
 * cgmsk.c (profile 1) and lphy.c (2 to 13) make it. */
static inline void cv_header(unsigned profile, unsigned len, uint8_t *h)
{
    h[0] = (uint8_t)profile;
    h[1] = (uint8_t)((len >> 8) & 0x7fu);
    h[2] = (uint8_t)(len & 0xffu);
    h[3] = cv_crc8(h, 3, profile <= CV_LAST_BURST_PROFILE ? 0x5au : 0xa7u);
}

/* Soft bits (0 to 255, 255 = 1) of nbits coded bits (packed, MSB
 * first): +-64 around 127, plus noise with a standard deviation of about
 * 4.66 * level (sum of four uniform values). */
static inline void cv_soft(const uint8_t *bits, size_t nbits, unsigned level,
                           uint32_t seed, uint8_t *soft)
{
    uint32_t s = seed ? seed : 1u;
    for (size_t i = 0; i < nbits; i++) {
        int b = (bits[i / 8] >> (7 - i % 8)) & 1;
        int n = 0;
        for (int k = 0; k < 4; k++)
            n += (int)(cv_rand(&s) % 129u) - 64;
        int v = 127 + (b ? 64 : -64) + n * (int)level / 16;
        soft[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
    }
}

static inline uint32_t cv_seed(unsigned profile, unsigned len, unsigned level,
                               unsigned k, unsigned part)
{
    return 0x12345u + profile * 7919u + len * 104729u + level * 31u +
           k * 1299709u + part * 15485863u;
}

/* FNV-1a, 64 bits. */
static inline uint64_t cv_fnv(const uint8_t *d, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) {
        h ^= d[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

#endif
