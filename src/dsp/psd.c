/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Welch PSD: see fart/dsp.h. */
#include <complex.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "fart/dsp.h"

/* compensated sum per bin (as fsum.h of the PHY): the periodograms of a
 * long measurement add up */
struct psd_sum {
    float s, c;
};

struct fart_psd {
    unsigned nfft, delay, timer, pos;
    unsigned long count;      /* periodograms in acc */
    float *w;                 /* window, unit energy */
    fart_cf32_t *ring;        /* last nfft samples */
    fart_cf32_t *x;           /* FFT buffer */
    fart_fft_t *fft;
    struct psd_sum *acc;      /* sum of the periodograms */
};

fart_psd_t *fart_psd_create(unsigned nfft, int window, unsigned delay)
{
    if (nfft < 2 || (nfft & (nfft - 1)) || delay == 0 ||
        (window != FART_PSD_HANN && window != FART_PSD_BLACKMANHARRIS))
        return NULL;
    fart_psd_t *q = calloc(1, sizeof(*q));
    if (!q)
        return NULL;
    q->nfft = nfft;
    q->delay = delay;
    q->timer = delay;
    q->w = malloc(nfft * sizeof(*q->w));
    q->ring = calloc(nfft, sizeof(*q->ring));
    q->x = malloc(nfft * sizeof(*q->x));
    q->fft = fart_fft_create(nfft);
    q->acc = calloc(nfft, sizeof(*q->acc));
    if (!q->w || !q->ring || !q->x || !q->fft || !q->acc) {
        fart_psd_destroy(q);
        return NULL;
    }
    float e = 0;
    for (unsigned i = 0; i < nfft; i++) {
        float t = 2.0f * (float)M_PI * (float)i / (float)(nfft - 1);
        float v = window == FART_PSD_HANN
                      ? 0.5f - 0.5f * cosf(t)
                      : 0.35875f - 0.48829f * cosf(t) +
                            0.14128f * cosf(2 * t) - 0.01168f * cosf(3 * t);
        q->w[i] = v;
        e += v * v;
    }
    for (unsigned i = 0; i < nfft; i++)
        q->w[i] = q->w[i] / sqrtf(e);
    return q;
}

void fart_psd_destroy(fart_psd_t *q)
{
    if (!q)
        return;
    free(q->w);
    free(q->ring);
    free(q->x);
    fart_fft_destroy(q->fft);
    free(q->acc);
    free(q);
}

static void periodogram(fart_psd_t *q)
{
    for (unsigned i = 0; i < q->nfft; i++)
        q->x[i] = q->w[i] * q->ring[(q->pos + i) % q->nfft];
    fart_fft_run(q->fft, q->x);
    for (unsigned i = 0; i < q->nfft; i++) {
        fart_cf32_t v = q->x[i];
        float p = crealf(v) * crealf(v) + cimagf(v) * cimagf(v);
        struct psd_sum *a = &q->acc[i];
        float t = a->s + p;
        if (fabsf(a->s) >= fabsf(p))
            a->c += (a->s - t) + p;
        else
            a->c += (p - t) + a->s;
        a->s = t;
    }
    q->count++;
}

void fart_psd_write(fart_psd_t *q, const fart_cf32_t *x, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        q->ring[q->pos] = x[i];
        q->pos = (q->pos + 1u) % q->nfft;
        if (--q->timer == 0) {
            q->timer = q->delay;
            periodogram(q);
        }
    }
}

void fart_psd_get(const fart_psd_t *q, float *psd)
{
    float scale = 1.0f / (float)(q->count ? q->count : 1);
    for (unsigned i = 0; i < q->nfft; i++) {
        const struct psd_sum *a = &q->acc[(i + q->nfft / 2) % q->nfft];
        float v = a->s + a->c;
        psd[i] = (v > 1e-12f ? v : 1e-12f) * scale;
    }
}
