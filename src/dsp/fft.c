/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Radix-2 FFT: see fart/dsp.h. */
#include <complex.h>
#include <math.h>
#include <stdlib.h>

#include "fart/dsp.h"

struct fart_fft {
    unsigned n;
    unsigned *rev;            /* bit-reversed index of each index */
    fart_cf32_t *tw;          /* twiddle factors, n / 2 */
};

fart_fft_t *fart_fft_create(unsigned n)
{
    fart_fft_t *f;
    unsigned bits = 0;

    if (n < 2 || (n & (n - 1)))
        return NULL;
    f = calloc(1, sizeof(*f));
    if (!f)
        return NULL;
    f->n = n;
    f->rev = malloc(n * sizeof(*f->rev));
    f->tw = malloc(n / 2 * sizeof(*f->tw));
    if (!f->rev || !f->tw) {
        fart_fft_destroy(f);
        return NULL;
    }
    while ((1u << bits) < n)
        bits++;
    for (unsigned i = 0; i < n; i++) {
        unsigned r = 0;

        for (unsigned b = 0; b < bits; b++)
            r |= ((i >> b) & 1u) << (bits - 1u - b);
        f->rev[i] = r;
    }
    /* k / n is exact (n is a power of two): the factors are within a
     * few units of the last place of float */
    for (unsigned k = 0; k < n / 2; k++) {
        float a = -2.0f * (float)M_PI * ((float)k / (float)n);
        f->tw[k] = cosf(a) + I * sinf(a);
    }
    return f;
}

void fart_fft_destroy(fart_fft_t *f)
{
    if (!f)
        return;
    free(f->rev);
    free(f->tw);
    free(f);
}

unsigned fart_fft_size(const fart_fft_t *f)
{
    return f->n;
}

/* Decimation in time, in place. */
void fart_fft_run(const fart_fft_t *f, fart_cf32_t *x)
{
    unsigned n = f->n;

    for (unsigned i = 0; i < n; i++) {
        unsigned r = f->rev[i];

        if (r > i) {
            fart_cf32_t t = x[i];
            x[i] = x[r];
            x[r] = t;
        }
    }
    for (unsigned len = 2; len <= n; len <<= 1) {
        unsigned half = len / 2, step = n / len;

        for (unsigned s = 0; s < n; s += len)
            for (unsigned k = 0; k < half; k++) {
                fart_cf32_t a = x[s + k];
                fart_cf32_t b = x[s + k + half] * f->tw[k * step];

                x[s + k] = a + b;
                x[s + k + half] = a - b;
            }
    }
}
