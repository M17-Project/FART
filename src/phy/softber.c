/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Bit error rate estimate from soft bits: see softber.h. */
#include <math.h>

#include "softber.h"
#include "fe/fsum.h"

/* 1 / (1 + e^x) for x >= 0 */
static inline float perr(float x)
{
    return x > 40.0f ? 0.0f : 1.0f / (1.0f + expf(x));
}

/* Number of soft bits of each value: the sums below are then exact
 * counts times at most 256 values, so they keep their digits in float. */
static void histogram(const uint8_t *soft, size_t n, uint32_t h[256])
{
    for (unsigned i = 0; i < 256; i++)
        h[i] = 0;
    for (size_t i = 0; i < n; i++)
        h[soft[i]]++;
}

float fart_softber_soft(const uint8_t *soft, size_t n, float scale)
{
    if (n == 0)
        return 0.0f;
    uint32_t h[256];
    histogram(soft, n, h);
    struct fart_fsum sum = { 0.0f, 0.0f };
    for (unsigned i = 0; i < 128; i++) {
        uint32_t c = h[128 + i] + h[127 - i];
        if (c)
            fart_fsum_add(&sum, (float)c * perr(scale * ((float)i + 0.5f)));
    }
    return fart_fsum_get(&sum) / (float)n;
}

float fart_softber_llr(const int16_t *v, size_t n, float scale)
{
    struct fart_fsum sum = { 0.0f, 0.0f };
    for (size_t i = 0; i < n; i++)
        fart_fsum_add(&sum, perr(scale * fabsf((float)v[i])));
    return n ? fart_fsum_get(&sum) / (float)n : 0.0f;
}

/* (E|y|)^2 / E[y^2] of a level a (in units of the noise deviation)
 * with Gaussian noise. */
static float fold_ratio(float a)
{
    float m1 = sqrtf(2.0f / (float)M_PI) * expf(-0.5f * a * a) +
               a * erff(a / (float)M_SQRT2);
    return m1 * m1 / (1.0f + a * a);
}

float fart_softber_scale_blind(const uint8_t *soft, size_t n)
{
    if (n == 0)
        return 0.0f;
    uint32_t h[256];
    histogram(soft, n, h);
    struct fart_fsum s1 = { 0.0f, 0.0f }, s2 = { 0.0f, 0.0f };
    for (unsigned i = 0; i < 256; i++) {
        if (!h[i])
            continue;
        float x = fabsf((float)i - 127.5f);
        fart_fsum_add(&s1, (float)h[i] * x);
        fart_fsum_add(&s2, (float)h[i] * x * x);
    }
    float m1 = fart_fsum_get(&s1) / (float)n;
    float m2 = fart_fsum_get(&s2) / (float)n;
    if (m2 <= 0)
        return 0.0f;
    float r = m1 * m1 / m2;
    if (r <= fold_ratio(0.0f))
        return 0.0f;
    /* fold_ratio() rises from 2 / pi to 1: bisection (24 steps reach
     * the precision of a float) */
    float lo = 0.0f, hi = 12.0f;
    if (r >= fold_ratio(hi))
        lo = hi;
    for (int i = 0; i < 24 && lo < hi; i++) {
        float mid = 0.5f * (lo + hi);
        if (fold_ratio(mid) < r)
            lo = mid;
        else
            hi = mid;
    }
    float a = lo, sigma = sqrtf(m2 / (1.0f + a * a));
    return 2.0f * a / sigma;
}

float fart_softber_count(const uint8_t *soft, const uint8_t *ref, size_t n)
{
    size_t err = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned b = (ref[i >> 3] >> (7u - (i & 7u))) & 1u;
        err += (soft[i] > 127 ? 1u : 0u) != b;
    }
    return n ? (float)err / (float)n : 0.0f;
}
