/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Synthetic observed bursts. See synth.h. */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "synth.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

double syn_gauss(uint64_t *s)
{
    double u1, u2;

    *s = *s * 6364136223846793005ull + 1442695040888963407ull;
    u1 = ((double)(*s >> 11) + 0.5) / 9007199254740992.0;
    *s = *s * 6364136223846793005ull + 1442695040888963407ull;
    u2 = ((double)(*s >> 11) + 0.5) / 9007199254740992.0;
    return sqrt(-2.0 * log(u1)) * cos(2.0 * M_PI * u2);
}

static double sinc(double x)
{
    return fabs(x) < 1e-12 ? 1.0 : sin(M_PI * x) / (M_PI * x);
}

/* Bessel I0 for the Kaiser window. */
static double i0(double x)
{
    double s = 1, t = 1;

    for (int k = 1; k < 30; k++) {
        t *= (x / (2.0 * k)) * (x / (2.0 * k));
        s += t;
    }
    return s;
}

static double kaiser(int k, int n, double beta)
{
    double r = 2.0 * k / (n - 1) - 1.0;

    return i0(beta * sqrt(1.0 - r * r)) / i0(beta);
}

void syn_signal(uint64_t *seed, double complex *x, size_t n, double bw,
                double rms)
{
    enum { H = 63 };
    double h[H], e = 0;
    size_t m = n + H;
    double complex *w = malloc(m * sizeof(*w));

    if (!w)
        return;
    for (int k = 0; k < H; k++)
        h[k] = bw * sinc(bw * (k - H / 2)) * kaiser(k, H, 8.0);
    for (size_t i = 0; i < m; i++)
        w[i] = syn_gauss(seed) + I * syn_gauss(seed);
    for (size_t i = 0; i < n; i++) {
        double complex a = 0;

        for (int k = 0; k < H; k++)
            a += h[k] * w[i + (size_t)k];
        x[i] = a;
        e += creal(a) * creal(a) + cimag(a) * cimag(a);
    }
    e = sqrt(e / (double)n);
    for (size_t i = 0; i < n; i++)
        x[i] *= rms / e;
    free(w);
}

otx_c32 syn_rot(double lo_hz, double fs)
{
    otx_c32 r = { (otx_real)cos(2.0 * M_PI * lo_hz / fs),
                  (otx_real)sin(2.0 * M_PI * lo_hz / fs) };
    return r;
}

void syn_munu(const struct syn *p, double complex *mu, double complex *nu)
{
    const double g = pow(10.0, p->tx_gain_imb_db / 20.0);
    const double ph = p->tx_phase_imb_deg * M_PI / 180.0;

    *mu = (1.0 + g * cexp(-I * ph)) / 2.0;
    *nu = (1.0 - g * cexp(I * ph)) / 2.0;
}

void syn_defaults(struct syn *p)
{
    memset(p, 0, sizeof(*p));
    p->fs = 250000.0;
    p->lo_hz = 31250.0;
    p->n = 4096;
    p->delay = 600.3;
    p->lead = 200;
    p->tail = 50;
    p->extra = 300;
    p->gain_db = -41.0;
    p->phase = 0.9;
    p->tx_gain_imb_db = 0.3;
    p->tx_phase_imb_deg = 2.0;
    p->craw = 0.9 * cexp(I * 1.0);
    p->pair = -0.9 * cexp(I * 1.0) + 0.006 * cexp(I * 2.5);
    p->rx_dc = 0.0004 - 0.0003 * I;
    p->rx_image_db = -38.0;
    p->snr_db = 40.0;
    p->rms = 0.25;
    p->bw = 0.4;      /* profile 13: 100 kHz of 250 kS/s */
    p->seed = 1;
}

void syn_config(const struct syn *p, struct otx_config *c)
{
    memset(c, 0, sizeof(*c));
    c->rot = syn_rot(p->lo_hz, p->fs);
    c->lag_min = 448;
    c->lag_max = 1024;
    c->corr_len = 256;
    c->skip = 0;
    c->n_max = 1u << 20;
}

int syn_make(const struct syn *p, struct syn_out *o)
{
    enum { HF = 41 };
    const int D = (int)floor(p->delay);
    const double fr = p->delay - D;
    const double g = pow(10.0, p->tx_gain_imb_db / 20.0);
    const double ph = p->tx_phase_imb_deg * M_PI / 180.0;
    const double complex mu = (1.0 + g * cexp(-I * ph)) / 2.0;
    const double complex nu = (1.0 - g * cexp(I * ph)) / 2.0;
    const double complex G = pow(10.0, p->gain_db / 20.0) * cexp(I * p->phase);
    const double w = -2.0 * M_PI * p->lo_hz / p->fs;
    const double complex br = pow(10.0, p->rx_image_db / 20.0) *
                              cexp(I * 0.7);
    size_t na = p->lead + p->n + p->tail, nrx;
    double complex *x0, *a, *s;
    double h[HF], hs = 0, sig = 0, noise;
    uint64_t seed = p->seed * 0x9e3779b97f4a7c15ull + 1;
    long at;

    memset(o, 0, sizeof(*o));
    nrx = (size_t)(D + (long)p->n + (long)p->tail) + p->extra;
    x0 = malloc(p->n * sizeof(*x0));
    a = calloc(na, sizeof(*a));
    s = calloc(na, sizeof(*s));
    o->tx = malloc(p->n * sizeof(*o->tx));
    o->rx = calloc(nrx, sizeof(*o->rx));
    if (!x0 || !a || !s || !o->tx || !o->rx) {
        free(x0);
        free(a);
        free(s);
        syn_free(o);
        return -1;
    }
    o->ntx = p->n;
    o->nrx = nrx;
    syn_signal(&seed, x0, p->n, p->bw, p->rms);
    /* the analog baseband of the TX: lead (zeros without the pair), burst,
     * tail (the pair stays) */
    for (size_t i = 0; i < p->lead; i++)
        a[i] = p->craw;
    for (size_t i = 0; i < p->n; i++) {
        double complex x = x0[i] + p->pair;

        o->tx[i].re = (otx_real)creal(x);
        o->tx[i].im = (otx_real)cimag(x);
        a[p->lead + i] = mu * x + nu * conj(x) + p->craw;
    }
    for (size_t i = 0; i < p->tail; i++)
        a[p->lead + p->n + i] = p->craw + mu * p->pair + nu * conj(p->pair);
    /* fractional delay, Kaiser windowed sinc */
    for (int k = 0; k < HF; k++) {
        h[k] = sinc(k - HF / 2 - fr) * kaiser(k, HF, 8.0);
        hs += h[k];
    }
    for (size_t i = 0; i < na; i++) {
        double complex v = 0;

        for (int k = 0; k < HF; k++) {
            long j = (long)i - (k - HF / 2);

            if (j >= 0 && (size_t)j < na)
                v += h[k] / hs * a[j];
        }
        s[i] = G * v;
    }
    at = (long)D - (long)p->lead;
    for (size_t i = 0; i < na; i++) {
        long k = at + (long)i;

        if (k >= 0 && (size_t)k < nrx) {
            o->rx[k].re = (otx_real)creal(s[i]);
            o->rx[k].im = (otx_real)cimag(s[i]);
        }
        if (i >= p->lead && i < p->lead + p->n)
            sig += creal(s[i] * conj(s[i]));
    }
    noise = sqrt(sig / (double)p->n) * pow(10.0, -p->snr_db / 20.0) /
            sqrt(2.0);
    for (size_t i = 0; i < nrx; i++) {
        double complex r = (o->rx[i].re + I * o->rx[i].im) *
                           cexp(I * w * (double)i);
        double complex y = r + br * conj(r) + p->rx_dc +
                           noise * (syn_gauss(&seed) + I * syn_gauss(&seed));

        o->rx[i].re = (otx_real)creal(y);
        o->rx[i].im = (otx_real)cimag(y);
    }
    o->mu = mu;
    o->nu = nu;
    o->G = G * mu;
    o->r = (p->craw + mu * p->pair + nu * conj(p->pair)) / mu;
    free(x0);
    free(a);
    free(s);
    return 0;
}

void syn_free(struct syn_out *o)
{
    free(o->tx);
    free(o->rx);
    o->tx = o->rx = NULL;
}
