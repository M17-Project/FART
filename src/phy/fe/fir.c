/* SPDX-License-Identifier: GPL-3.0-or-later */
/* FIR design, decimator and interpolator of the front end: see fart/fe.h. */
#include <complex.h>
#include <math.h>
#include <string.h>

#include "fart/fe.h"
#include "fe_mem.h"

/* Modified Bessel function of the first kind, order 0 (power series). */
static float bessel_i0(float x)
{
    float sum = 1.0f, term = 1.0f, q = x * x / 4.0f;
    for (int k = 1; k < 200; k++) {
        term *= q / ((float)k * (float)k);
        sum += term;
        if (term < sum * 1e-8f)
            break;
    }
    return sum;
}

/* Kaiser beta for a stop band attenuation of as dB (Kaiser's formula). */
static float kaiser_beta(float as)
{
    as = fabsf(as);
    if (as > 50.0f)
        return 0.1102f * (as - 8.7f);
    if (as > 21.0f)
        return 0.5842f * powf(as - 21.0f, 0.4f) + 0.07886f * (as - 21.0f);
    return 0.0f;
}

int fart_firdes_kaiser(unsigned n, float fc, float as, float mu, float *h)
{
    if (n == 0 || !(fc > 0.0f && fc <= 0.5f) || mu < -0.5f || mu > 0.5f)
        return -1;
    float beta = kaiser_beta(as), i0b = bessel_i0(beta);
    for (unsigned i = 0; i < n; i++) {
        /* i - (n - 1) / 2 is a multiple of 1/2: exact in float */
        float c = (float)i - (float)(n - 1) / 2.0f;
        float t = c + mu;
        float x = 2.0f * fc * t;
        float s = fabsf(x) < 1e-6f ? 1.0f
                                   : sinf((float)M_PI * x) / ((float)M_PI * x);
        float r = n > 1 ? 2.0f * c / (float)(n - 1) : 0.0f;
        float w = bessel_i0(beta * sqrtf(fmaxf(0.0f, 1.0f - r * r))) / i0b;
        h[i] = s * w;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Decimator                                                           */

struct fart_fir_decim {
    unsigned M, L;      /* factor, taps */
    float *hr;          /* taps, reversed */
    float scale;
    unsigned pos;       /* history: the last L samples, twice, as re, im */
    float *b;
};

/* The layout of a decimator in its block, also for counting (q NULL). */
static fart_fir_decim_t *decim_layout(struct fe_mem *m, unsigned M, unsigned m_)
{
    unsigned n = 2u * M * m_ + 1u;
    fart_fir_decim_t *q = fe_mem_take(m, sizeof(*q));
    float *hr = fe_mem_take(m, n * sizeof(float));
    float *b = fe_mem_take(m, 4u * n * sizeof(float));
    if (!q)
        return NULL;
    q->M = M;
    q->L = n;
    q->hr = hr;
    q->b = b;
    return q;
}

size_t fart_fir_decim_mem_size(unsigned M, unsigned m)
{
    struct fe_mem mm;
    if (M < 2 || m == 0)
        return 0;
    fe_mem_start(&mm, NULL, 0);
    decim_layout(&mm, M, m);
    return fe_mem_size(&mm);
}

fart_fir_decim_t *fart_fir_decim_init(void *mem, size_t size, unsigned M,
                                      unsigned m, float as)
{
    struct fe_mem mm;
    if (M < 2 || m == 0 || !mem || size < fart_fir_decim_mem_size(M, m))
        return NULL;
    fe_mem_start(&mm, mem, size);
    fart_fir_decim_t *q = decim_layout(&mm, M, m);
    if (!q || !q->hr || !q->b)
        return NULL;
    q->scale = 1.0f;
    /* the taps in reverse order: the design goes into the history,
     * which is zeroed again below */
    float *h = q->b;
    if (fart_firdes_kaiser(q->L, 0.5f / (float)M, as, 0.0f, h) != 0)
        return NULL;
    for (unsigned k = 0; k < q->L; k++)
        q->hr[q->L - 1u - k] = h[k];
    fart_fir_decim_reset(q);
    return q;
}

void fart_fir_decim_reset(fart_fir_decim_t *q)
{
    memset(q->b, 0, 4u * q->L * sizeof(float));
    q->pos = 0;
}

void fart_fir_decim_set_scale(fart_fir_decim_t *q, float scale)
{
    q->scale = scale;
}

static inline void decim_push(fart_fir_decim_t *q, fart_cf32_t x)
{
    float re = crealf(x), im = cimagf(x);
    unsigned p = q->pos;
    q->b[2 * p] = re;
    q->b[2 * p + 1] = im;
    q->b[2 * (p + q->L)] = re;
    q->b[2 * (p + q->L) + 1] = im;
    q->pos = p + 1 == q->L ? 0 : p + 1;
}

/* Sum of hr[k] w[k] over k < n, hr real, w complex pairs. */
static inline fart_cf32_t dot(const float *restrict hr,
                              const float *restrict w, unsigned n)
{
    float re = 0.0f, im = 0.0f;
    for (unsigned k = 0; k < n; k++) {
        re += hr[k] * w[2 * k];
        im += hr[k] * w[2 * k + 1];
    }
    return re + I * im;
}

void fart_fir_decim_execute(fart_fir_decim_t *q, const fart_cf32_t *x,
                            fart_cf32_t *y)
{
    decim_push(q, x[0]);
    /* the last L samples, oldest first */
    *y = q->scale * dot(q->hr, q->b + 2 * q->pos, q->L);
    for (unsigned i = 1; i < q->M; i++)
        decim_push(q, x[i]);
}

void fart_fir_decim_execute_block(fart_fir_decim_t *q, const fart_cf32_t *x,
                                  size_t n, fart_cf32_t *y)
{
    for (size_t i = 0; i < n; i++)
        fart_fir_decim_execute(q, x + i * q->M, y + i);
}

/* ------------------------------------------------------------------ */
/* Interpolator                                                        */

struct fart_fir_interp {
    unsigned M, L;      /* factor, taps per phase */
    float *hr;          /* M phases of L taps, each reversed */
    float scale;
    unsigned pos;       /* history: the last L samples, twice, as re, im */
    float *b;
};

/* The layout of an interpolator in its block, also for counting (q
 * NULL). The design of 2 M m + 1 taps is made in the history, which is
 * large enough for it, and zeroed again after. */
static fart_fir_interp_t *interp_layout(struct fe_mem *m, unsigned M,
                                        unsigned m_)
{
    unsigned L = 2u * m_, n = 2u * M * m_ + 1u;
    fart_fir_interp_t *q = fe_mem_take(m, sizeof(*q));
    float *hr = fe_mem_take(m, (size_t)M * L * sizeof(float));
    unsigned nb = 4u * L > n ? 4u * L : n;
    float *b = fe_mem_take(m, nb * sizeof(float));
    if (!q)
        return NULL;
    q->M = M;
    q->L = L;
    q->hr = hr;
    q->b = b;
    return q;
}

size_t fart_fir_interp_mem_size(unsigned M, unsigned m)
{
    struct fe_mem mm;
    if (M < 2 || m == 0)
        return 0;
    fe_mem_start(&mm, NULL, 0);
    interp_layout(&mm, M, m);
    return fe_mem_size(&mm);
}

fart_fir_interp_t *fart_fir_interp_init(void *mem, size_t size, unsigned M,
                                        unsigned m, float as)
{
    struct fe_mem mm;
    if (M < 2 || m == 0 || !mem || size < fart_fir_interp_mem_size(M, m))
        return NULL;
    fe_mem_start(&mm, mem, size);
    fart_fir_interp_t *q = interp_layout(&mm, M, m);
    if (!q || !q->hr || !q->b)
        return NULL;
    q->scale = 1.0f;
    float *h = q->b;
    if (fart_firdes_kaiser(2u * M * m + 1u, 0.5f / (float)M, as, 0.0f,
                           h) != 0)
        return NULL;
    /* phase i, tap k: h[i + k M]; the last tap h[2 M m] is not used */
    for (unsigned i = 0; i < M; i++)
        for (unsigned k = 0; k < q->L; k++)
            q->hr[i * q->L + (q->L - 1u - k)] = h[i + k * M];
    fart_fir_interp_reset(q);
    return q;
}

void fart_fir_interp_reset(fart_fir_interp_t *q)
{
    memset(q->b, 0, 4u * q->L * sizeof(float));
    q->pos = 0;
}

void fart_fir_interp_set_scale(fart_fir_interp_t *q, float scale)
{
    q->scale = scale;
}

void fart_fir_interp_execute(fart_fir_interp_t *q, fart_cf32_t x,
                             fart_cf32_t *y)
{
    float re = crealf(x), im = cimagf(x);
    unsigned p = q->pos;
    q->b[2 * p] = re;
    q->b[2 * p + 1] = im;
    q->b[2 * (p + q->L)] = re;
    q->b[2 * (p + q->L) + 1] = im;
    q->pos = p + 1 == q->L ? 0 : p + 1;
    /* the last L samples, oldest first */
    const float *w = q->b + 2 * q->pos;
    for (unsigned i = 0; i < q->M; i++)
        y[i] = q->scale * dot(q->hr + i * q->L, w, q->L);
}

void fart_fir_interp_execute_block(fart_fir_interp_t *q, const fart_cf32_t *x,
                                   size_t n, fart_cf32_t *y)
{
    for (size_t i = 0; i < n; i++)
        fart_fir_interp_execute(q, x[i], y + i * q->M);
}
