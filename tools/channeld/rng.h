/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Small deterministic random number generator for the medium:
 * splitmix64 for seeding, xoshiro256** for the stream, Box-Muller for
 * Gaussian pairs. Same seed -> same sequence on every platform.
 */
#ifndef CH_RNG_H
#define CH_RNG_H

#include <math.h>
#include <stdint.h>

struct ch_rng {
    uint64_t s[4];
};

static inline uint64_t ch_splitmix64(uint64_t *x)
{
    uint64_t z = (*x += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

/* FNV-1a, to turn station names into seed material. */
static inline uint64_t ch_hash_str(uint64_t h, const char *s)
{
    if (!h)
        h = 0xcbf29ce484222325ull;
    while (*s) {
        h ^= (unsigned char)*s++;
        h *= 0x100000001b3ull;
    }
    h ^= 0xff; /* separator, so "ab"+"c" != "a"+"bc" */
    h *= 0x100000001b3ull;
    return h;
}

static inline void ch_rng_seed(struct ch_rng *r, uint64_t seed)
{
    uint64_t x = seed;
    for (int i = 0; i < 4; i++)
        r->s[i] = ch_splitmix64(&x);
}

static inline uint64_t ch_rng_rotl(uint64_t x, int k)
{
    return (x << k) | (x >> (64 - k));
}

static inline uint64_t ch_rng_u64(struct ch_rng *r)
{
    uint64_t *s = r->s;
    uint64_t result = ch_rng_rotl(s[1] * 5, 7) * 9;
    uint64_t t = s[1] << 17;
    s[2] ^= s[0];
    s[3] ^= s[1];
    s[1] ^= s[2];
    s[0] ^= s[3];
    s[2] ^= t;
    s[3] = ch_rng_rotl(s[3], 45);
    return result;
}

/* Uniform in [0, 1). */
static inline double ch_rng_uniform(struct ch_rng *r)
{
    return (double)(ch_rng_u64(r) >> 11) * 0x1.0p-53;
}

/*
 * Two independent N(0, sigma^2) values (Box-Muller in single precision:
 * the noise is the main cost of the medium, and float is accurate enough
 * for a noise floor). One 64-bit draw gives both uniform numbers.
 */
static inline void ch_rng_gauss2(struct ch_rng *r, float sigma,
                                 float *a, float *b)
{
    uint64_t v = ch_rng_u64(r);
    /* u1 in (0, 1] with 32 bits: the magnitude reaches 6.66 sigma, the
     * Rayleigh tail beyond it has probability exp(-22.2) = 2.3e-10. */
    float u1 = (float)((double)((v >> 32) + 1) * 0x1.0p-32);
    float u2 = (float)(v & 0xffffff) * 0x1.0p-24f;       /* [0, 1) */
    float m = sigma * sqrtf(-2.0f * logf(u1));
    float s, c;
    sincosf(2.0f * (float)M_PI * u2, &s, &c);
    *a = m * c;
    *b = m * s;
}

#endif /* CH_RNG_H */
