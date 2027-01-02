/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The soft bits of the demapper (fart_fe_demap_c()) against the plain
 * max-log rule, which looks for the nearest level with a 0 and with a 1
 * in every bit. They must be equal for every constellation, also for
 * symbols far outside of it and for values that are no number.
 */
#include "phy_test_util.h"
#include "fart/fe.h"
#include "fe/lburst.h"

#define N 20000u

static void ref_axis(float x, unsigned nb, float sc, float g,
                     const uint8_t *white, uint8_t *out)
{
    int lv = 1 << nb;

    for (unsigned j = 0; j < nb; j++) {
        float d[2] = { 1e30f, 1e30f };
        for (int i = 0; i < lv; i++) {
            float e = x - sc * (float)(2 * i - lv + 1);
            unsigned b = ((unsigned)(i ^ (i >> 1)) >> (nb - 1u - j)) & 1u;
            if (e * e < d[b])
                d[b] = e * e;
        }
        float v = 127.5f + g * (d[0] - d[1]);
        if (white[j])
            v = 255.0f - v;
        out[j] = v < 0 ? 0 : v > 255.0f ? 255 : (uint8_t)v;
    }
}

static float odd_value(uint64_t *s)
{
    static const float v[] = { 0.0f, -0.0f, 1e-30f, 1e18f, -1e25f, INFINITY,
                               -INFINITY, NAN };
    return v[rng_range(s, 0, sizeof(v) / sizeof(v[0]) - 1u)];
}

static void test_bps(unsigned bps, uint64_t *s)
{
    static fart_cf32_t y[N];
    static float gain[N], noise[N];
    static uint8_t white[N * 8u], soft[N * 8u], ref[N * 8u];
    unsigned nb = bps / 2u;

    for (size_t i = 0; i < N; i++) {
        y[i] = rng_cgauss(s, 1.5);
        gain[i] = 0.5f + (float)rng_unit(s);
        noise[i] = (float)pow(10.0, -3.0 * rng_unit(s));
        if (i % 16u == 0) {
            float q = odd_value(s);
            y[i] = CMPLXF(odd_value(s), q);
        }
    }
    for (size_t i = 0; i < N * bps; i++)
        white[i] = (uint8_t)(rng_next(s) >> 63);

    struct fart_fe_demap_job job = { .bps = bps, .n = N, .y = y, .gain = gain,
                                     .noise = noise, .white = white,
                                     .soft = soft };
    fart_fe_demap_c(&job);
    for (size_t i = 0; i < N; i++) {
        float sc = pam_scale(bps) * gain[i], g = LP_LLR_GAIN / noise[i];
        const uint8_t *w = white + i * bps;
        ref_axis(crealf(y[i]), nb, sc, g, w, ref + i * bps);
        ref_axis(cimagf(y[i]), nb, sc, g, w + nb, ref + i * bps + nb);
    }
    size_t bad = 0, mid = 0;
    for (size_t i = 0; i < N * bps; i++) {
        bad += soft[i] != ref[i];
        mid += soft[i] > 0 && soft[i] < 255;
    }
    CHECK(bad == 0, "%u bits per symbol: %zu soft bits differ", bps, bad);
    CHECK(mid > N * bps / 10u, "%u bits per symbol: only %zu are not clipped",
          bps, mid);
    printf("%u bits per symbol: %zu soft bits, %zu not clipped\n", bps,
           (size_t)N * bps, mid);
}

int main(void)
{
    uint64_t s = 1;

    for (unsigned bps = 2; bps <= 8; bps += 2)
        test_bps(bps, &s);
    return test_failures != 0;
}
