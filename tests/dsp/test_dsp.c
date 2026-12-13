/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fart/dsp.h: the Kaiser design against taps of liquid-dsp 1.6.0
 * (liquid_firdes_kaiser, the design of the first releases), the delay
 * and the DC gain of the interpolator and the decimator, the FFT against a
 * direct DFT, and the PSD of a tone.
 */
#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "fart/dsp.h"

static int failures;
#define CHECK(c, ...)                                                       \
    do {                                                                    \
        if (!(c)) {                                                         \
            failures++;                                                     \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);            \
            fprintf(stderr, __VA_ARGS__);                                   \
            fprintf(stderr, "\n");                                          \
        }                                                                   \
    } while (0)

static int near(float a, float b)
{
    return fabsf(a - b) <= 1e-7f + 1e-5f * fabsf(b);
}

static void test_design(void)
{
    /* liquid_firdes_kaiser(161, 0.0625, 70, 0) and (49, 0.125, 80, 0.25) */
    static const struct { unsigned i; float h; } a[] = {
        { 0, -1.316830811e-10f }, { 1, -1.196366793e-04f },
        { 79, 9.740201235e-01f }, { 80, 1.000000000e+00f },
    }, b[] = { { 24, 9.935868382e-01f }, { 10, -2.314793132e-02f } };
    float h[161], g[49];
    CHECK(fart_firdes_kaiser(161, 0.0625f, 70.0f, 0.0f, h) == 0, "design");
    for (unsigned k = 0; k < sizeof(a) / sizeof(a[0]); k++)
        CHECK(near(h[a[k].i], a[k].h), "tap %u: %.9e", a[k].i, h[a[k].i]);
    for (unsigned i = 0; i < 80; i++)
        CHECK(h[i] == h[160 - i], "symmetry %u", i);
    CHECK(fart_firdes_kaiser(49, 0.125f, 80.0f, 0.25f, g) == 0, "design mu");
    for (unsigned k = 0; k < sizeof(b) / sizeof(b[0]); k++)
        CHECK(near(g[b[k].i], b[k].h), "mu tap %u: %.9e", b[k].i, g[b[k].i]);
    CHECK(fart_firdes_kaiser(0, 0.1f, 60.0f, 0.0f, h) == -1 &&
          fart_firdes_kaiser(9, 0.6f, 60.0f, 0.0f, h) == -1, "bad input");
}

/* Impulse response: the interpolator gives the taps h[0 .. 2 M m - 1],
 * the decimator h[k M] for the output k. */
static void test_resamplers(void)
{
    const unsigned M = 4, m = 6, n = 2 * M * m + 1;
    float h[2 * 4 * 6 + 1];
    fart_firdes_kaiser(n, 0.5f / M, 70.0f, 0.0f, h);

    fart_fir_interp_t *ip = fart_fir_interp_create(M, m, 70.0f);
    fart_cf32_t y[4];
    double dc = 0;
    for (unsigned t = 0; t < 2 * m; t++) {
        fart_fir_interp_execute(ip, t == 0 ? 1.0f : 0.0f, y);
        for (unsigned i = 0; i < M; i++)
            CHECK(fabsf(crealf(y[i]) - h[t * M + i]) < 1e-6f &&
                  cimagf(y[i]) == 0.0f, "interp tap %u", t * M + i);
    }
    fart_fir_interp_reset(ip);
    fart_fir_interp_set_scale(ip, 2.0f);
    for (unsigned t = 0; t < 4 * m; t++) {
        fart_fir_interp_execute(ip, I, y);
        if (t >= 2 * m)
            for (unsigned i = 0; i < M; i++)
                dc += cimagf(y[i]) / (2.0 * M * 2 * m);
    }
    CHECK(fabs(dc - 1.0) < 0.01, "interp DC gain %.4f", dc);
    fart_fir_interp_destroy(ip);

    fart_fir_decim_t *dp = fart_fir_decim_create(M, m, 70.0f);
    fart_cf32_t x[4] = { 1.0f, 0, 0, 0 }, z[4] = { 0 }, out;
    fart_fir_decim_execute(dp, x, &out);
    CHECK(fabsf(crealf(out) - h[0]) < 1e-6f, "decim tap 0");
    for (unsigned k = 1; k <= 2 * m; k++) {
        fart_fir_decim_execute(dp, z, &out);
        CHECK(fabsf(crealf(out) - h[k * M]) < 1e-6f, "decim tap %u", k * M);
    }
    fart_fir_decim_destroy(dp);
}

/* The FFT of a seeded random vector against the DFT in double. */
static void test_fft(void)
{
    const unsigned n = 256;
    fart_fft_t *f = fart_fft_create(n);
    fart_cf32_t x[256], y[256];
    double complex ref;
    double err = 0.0, mag = 0.0;
    unsigned seed = 12345u;

    CHECK(f != NULL && fart_fft_size(f) == n, "fft create");
    CHECK(fart_fft_create(96) == NULL && fart_fft_create(1) == NULL,
          "fft size not a power of two");
    for (unsigned i = 0; i < n; i++) {
        seed = seed * 1103515245u + 12345u;
        float re = (float)((seed >> 8) & 0xffff) / 32768.0f - 1.0f;
        seed = seed * 1103515245u + 12345u;
        float im = (float)((seed >> 8) & 0xffff) / 32768.0f - 1.0f;
        x[i] = y[i] = re + I * im;
    }
    fart_fft_run(f, y);
    for (unsigned k = 0; k < n; k++) {
        ref = 0.0;
        for (unsigned i = 0; i < n; i++)
            ref += (double complex)x[i] * cexp(-2.0 * M_PI * I * i * k / n);
        err += cabs(ref - (double complex)y[k]);
        mag += cabs(ref);
    }
    CHECK(err / mag < 1e-6, "fft error %g relative", err / mag);
    fart_fft_destroy(f);
}

/* A tone in the bin nfft/2 + 37 of the shifted PSD. */
static void test_psd(void)
{
    const unsigned nfft = 256;
    fart_psd_t *q = fart_psd_create(nfft, FART_PSD_HANN, nfft / 4);
    CHECK(q != NULL, "psd");
    CHECK(fart_psd_create(100, FART_PSD_HANN, 25) == NULL, "nfft 100");
    fart_cf32_t x[4096];
    for (unsigned i = 0; i < 4096; i++)
        x[i] = cexpf(2.0f * (float)M_PI * I * 37.0f * i / nfft);
    fart_psd_write(q, x, 4096);
    float psd[256];
    fart_psd_get(q, psd);
    unsigned pk = 0;
    for (unsigned i = 0; i < nfft; i++)
        if (psd[i] > psd[pk])
            pk = i;
    CHECK(pk == nfft / 2 + 37, "tone in bin %u", pk);
    CHECK(psd[nfft / 2 - 37] < 1e-6f * psd[pk], "image");
    fart_psd_destroy(q);
}

int main(void)
{
    test_design();
    test_resamplers();
    test_fft();
    test_psd();
    if (failures)
        fprintf(stderr, "%d failure(s)\n", failures);
    else
        printf("dsp: ok\n");
    return failures ? 1 : 0;
}
