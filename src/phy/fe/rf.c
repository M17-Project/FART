/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Digital corrections of the RF front end: low IF shift, predistorter,
 * RX I/Q correction, TX DC. See fart/rf.h.
 */
#include <complex.h>
#include <math.h>
#include <string.h>

#include "fart/rf.h"

/* exp(j a) */
static fart_cf32_t rf_cis(float a)
{
    return cosf(a) + I * sinf(a);
}

void fart_rf_iq_coeff(float gain_db, float phase_deg, bool rx,
                      fart_cf32_t *mu, fart_cf32_t *nu)
{
    float g = powf(10.0f, gain_db / 20.0f);
    fart_cf32_t e = g * rf_cis(phase_deg * (float)M_PI / 180.0f);
    /* the power of a circular signal does not change:
     * |mu|^2 + |nu|^2 = 1 */
    float sc = 1.0f / sqrtf((1.0f + g * g) / 2.0f);
    *mu = sc * (rx ? (1.0f + conjf(e)) / 2.0f : (1.0f + e) / 2.0f);
    *nu = sc * (1.0f - e) / 2.0f;
}

/* ------------------------------------------------------------------ */
/* Lookup table predistorter                                           */

void fart_rf_dpd_init(struct fart_rf_dpd *d, unsigned nbins, float max_in,
                      float lim_in)
{
    if (nbins < 2)
        nbins = 2;
    if (nbins > FART_RF_DPD_MAX_BINS)
        nbins = FART_RF_DPD_MAX_BINS;
    d->nbins = nbins;
    d->max_in = max_in;
    d->lim_in = lim_in;
    for (unsigned i = 0; i <= nbins; i++)
        d->g[i] = 1.0f;
}

static fart_cf32_t dpd_gain(const struct fart_rf_dpd *d, float a)
{
    float u = a / d->max_in * (float)d->nbins;
    if (u >= (float)d->nbins)
        return d->g[d->nbins];
    unsigned i = (unsigned)u;
    float f = u - (float)i;
    return d->g[i] * (1.0f - f) + d->g[i + 1] * f;
}

void fart_rf_dpd_apply(const struct fart_rf_dpd *d, fart_cf32_t *x, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        float a = cabsf(x[i]);
        fart_cf32_t y = x[i] * dpd_gain(d, a);
        float b = cabsf(y);
        if (b > d->lim_in)
            y *= d->lim_in / b;
        x[i] = y;
    }
}

/* ------------------------------------------------------------------ */
/* Frequency shift                                                     */

/*
 * One run of the phasor recurrence: x[j] *= r, r *= w. Not inlined, so
 * that fart_rf_shift() and the burst in pieces (fart_rf_shift_pull) run the same
 * instructions for each sample: a compiler that contracts a * b + c into
 * a fused multiply-add (GCC on aarch64, or on x86-64 with FMA) may do it
 * differently in two inlined copies, and the pieces would then not give
 * the same bits as the whole burst.
 */
__attribute__((noinline))
static void rf_rotate(fart_cf32_t *x, size_t m, fart_cf32_t *r,
                      fart_cf32_t w)
{
    fart_cf32_t rr = *r;
    for (size_t j = 0; j < m; j++) {
        x[j] *= rr;
        rr *= w;
    }
    *r = rr;
}

/* exp(j 2 pi c), c in cycles */
static fart_cf32_t rf_phasor(float c)
{
    float a = 2.0f * (float)M_PI * c;
    return cosf(a) + I * sinf(a);
}

/* The phase that m samples at f cycles per sample add, as a fraction of
 * a cycle: the phase stays in 0 .. 1 and keeps its digits. */
__attribute__((noinline))
static float rf_advance(float f, size_t m)
{
    float a = f * (float)m;
    return a - floorf(a);
}

void fart_rf_shift(fart_cf32_t *x, size_t n, float f, float *phase)
{
    if (f == 0 || n == 0)
        return;
    if (f == 0.25f || f == -0.25f) {
        /* quarter of the sample rate: powers of j, no rounding */
        static const fart_cf32_t jp[4] = { 1, I, -1, -I };
        unsigned q = (unsigned)lroundf(*phase * 4.0f) & 3u;
        unsigned step = f > 0 ? 1u : 3u;
        for (size_t i = 0; i < n; i++) {
            x[i] *= jp[q];
            q = (q + step) & 3u;
        }
        *phase = (float)q / 4.0f;
        return;
    }
    /* phasor recurrence, set again from the exact phase every 256 */
    float ph = *phase;
    fart_cf32_t w = rf_phasor(f);
    for (size_t i = 0; i < n;) {
        size_t m = n - i < 256 ? n - i : 256;
        fart_cf32_t r = rf_phasor(ph);
        rf_rotate(x + i, m, &r, w);
        ph += rf_advance(f, m);
        ph -= floorf(ph);
        i += m;
    }
    *phase = ph;
}

void fart_rf_shift_begin(struct fart_rf_shift_stream *s, float f)
{
    s->f = f;
    s->phase = 0;
    s->run = 0;
}

void fart_rf_shift_pull(struct fart_rf_shift_stream *s, fart_cf32_t *x,
                        size_t n)
{
    if (n == 0 || s->f == 0)
        return;
    if (s->f == 0.25f || s->f == -0.25f) {
        fart_rf_shift(x, n, s->f, &s->phase);
        return;
    }
    for (size_t i = 0; i < n;) {
        size_t k = n - i < 256u - s->run ? n - i : 256u - s->run;
        if (s->run == 0) {
            s->r = rf_phasor(s->phase);
            s->w = rf_phasor(s->f);
        }
        rf_rotate(x + i, k, &s->r, s->w);
        i += k;
        s->run += (unsigned)k;
        if (s->run == 256) {
            s->run = 0;
            s->phase += rf_advance(s->f, 256);
            s->phase -= floorf(s->phase);
        }
    }
}

/* ------------------------------------------------------------------ */
/* RX I/Q imbalance                                                    */

#define IQ_BLOCK 64u

void fart_rf_iqcomp_init(struct fart_rf_iqcomp *q, float tau_samples)
{
    memset(q, 0, sizeof(*q));
    if (tau_samples < IQ_BLOCK)
        tau_samples = IQ_BLOCK;
    q->beta = -expm1f(-(float)IQ_BLOCK / tau_samples);
}

void fart_rf_iqcomp_set(struct fart_rf_iqcomp *q, float gain_db,
                        float phase_deg)
{
    fart_cf32_t mu, nu;
    fart_rf_iq_coeff(gain_db, phase_deg, true, &mu, &nu);
    /* y = mu x + nu conj(x): x is in proportion to y - (nu / conj(mu))
     * conj(y) */
    q->w = -nu / conjf(mu);
    q->fixed = true;
}

void fart_rf_iqcomp_learn(struct fart_rf_iqcomp *q, const fart_cf32_t *x,
                          size_t n)
{
    if (q->fixed)
        return;
    for (size_t i = 0; i + IQ_BLOCK <= n; i += IQ_BLOCK) {
        float cr = 0, ci = 0, p = 0;
        for (size_t j = i; j < i + IQ_BLOCK; j++) {
            float a = crealf(x[j]), b = cimagf(x[j]);
            cr += a * a - b * b;
            ci += 2.0f * a * b;
            p += a * a + b * b;
        }
        /* Only the idle channel: a block well above the lowest level of
         * the last blocks holds a signal. The floor goes up by 1 % per
         * block (a receiver gain change), and down at once. */
        p /= IQ_BLOCK;
        if (q->floor <= 0 || p < q->floor)
            q->floor = p;
        else
            q->floor *= 1.01f;
        if (p > 2.0f * q->floor)
            continue;
        p *= IQ_BLOCK;
        /* the first blocks: plain mean, so that the start is not biased */
        uint64_t nb = q->n / IQ_BLOCK + 1;
        float be = 1.0f / (float)nb > q->beta ? 1.0f / (float)nb : q->beta;
        q->c_re += be * (cr / IQ_BLOCK - q->c_re);
        q->c_im += be * (ci / IQ_BLOCK - q->c_im);
        q->p += be * (p / IQ_BLOCK - q->p);
        q->n += IQ_BLOCK;
    }
    float c2 = q->c_re * q->c_re + q->c_im * q->c_im;
    if (q->p > 0 && c2 < q->p * q->p) {
        float den = q->p + sqrtf(q->p * q->p - c2);
        q->w = -(q->c_re + I * q->c_im) / den;
    }
}

void fart_rf_iqcomp_apply(const struct fart_rf_iqcomp *q, fart_cf32_t *x,
                          size_t n)
{
    fart_cf32_t w = q->w;
    if (w == 0)
        return;
    for (size_t i = 0; i < n; i++)
        x[i] += w * conjf(x[i]);
}

float fart_rf_iqcomp_irr_db(const struct fart_rf_iqcomp *q)
{
    float w2 = crealf(q->w) * crealf(q->w) + cimagf(q->w) * cimagf(q->w);
    return w2 < 1e-20f ? 200.0f : -10.0f * log10f(w2);
}

/* ------------------------------------------------------------------ */
/* TX DC offset table                                                  */

fart_cf32_t fart_rf_txdc_get(const struct fart_rf_txdc *t, unsigned level)
{
    return level < t->n ? t->dc[level] : 0;
}

void fart_rf_txdc_apply(fart_cf32_t *x, size_t n, fart_cf32_t dc)
{
    if (dc == 0)
        return;
    for (size_t i = 0; i < n; i++)
        x[i] += dc;
}
