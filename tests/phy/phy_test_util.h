/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Small helpers for the PHY tests: seeded PRNG, AWGN, CFO, checks. */
#ifndef FART_PHY_TEST_UTIL_H
#define FART_PHY_TEST_UTIL_H

#include <complex.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fart/dsp.h"
#include "fart/phy.h"

static int test_failures __attribute__((unused));

#define CHECK(cond, ...)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            test_failures++;                                               \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);           \
            fprintf(stderr, __VA_ARGS__);                                  \
            fprintf(stderr, "\n");                                         \
        }                                                                  \
    } while (0)

/* splitmix64 */
static inline uint64_t rng_next(uint64_t *s)
{
    uint64_t z = (*s += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

static inline double rng_unit(uint64_t *s) /* (0,1) */
{
    return ((rng_next(s) >> 11) + 0.5) * (1.0 / 9007199254740992.0);
}

/*
 * Seed of one point of a grid of levels x (dB). x is rounded to 1/1000 dB,
 * because a grid made by adding the step in a loop gives 7.4999999 for 7.5:
 * the truncation used before turned that into the seed of 7.4, so on a grid
 * of 0.1 dB about one point in ten had the noise and frames of its
 * neighbour.
 */
static inline uint64_t rng_point_seed(uint64_t seed, double x)
{
    return seed * 1000003ull + (uint64_t)llround((x + 100.0) * 1000.0);
}

static inline uint32_t rng_range(uint64_t *s, uint32_t lo, uint32_t hi)
{
    return lo + (uint32_t)(rng_next(s) % (uint64_t)(hi - lo + 1));
}

/* Complex Gaussian sample with E|n|^2 = var. */
static inline fart_cf32_t rng_cgauss(uint64_t *s, double var)
{
    double u1 = rng_unit(s), u2 = rng_unit(s);
    double r = sqrt(-log(u1) * var);
    return (fart_cf32_t)(r * cos(2 * M_PI * u2) + I * r * sin(2 * M_PI * u2));
}

static inline void add_awgn(uint64_t *s, fart_cf32_t *x, size_t n, double var)
{
    if (var <= 0)
        return;
    for (size_t i = 0; i < n; i++)
        x[i] += rng_cgauss(s, var);
}

/* Multiply by exp(j 2 pi f n / fs); phase is kept in *ph across calls. */
static inline void apply_cfo(fart_cf32_t *x, size_t n, double f_hz,
                             double fs, double *ph)
{
    double w = 2 * M_PI * f_hz / fs;
    for (size_t i = 0; i < n; i++) {
        x[i] *= (fart_cf32_t)cexp(I * *ph);
        *ph += w;
        if (*ph > M_PI)
            *ph -= 2 * M_PI;
        if (*ph < -M_PI)
            *ph += 2 * M_PI;
    }
}

/*
 * Delay x by `delay` samples (a fraction is allowed) and stretch its time
 * axis by 1 + ppm 1e-6 (a transmitter with a slow sample clock for
 * ppm > 0). Windowed-sinc interpolation, 24 taps. out[i] = x((i - delay)
 * / (1 + ppm 1e-6)); samples outside x are zero.
 */
static inline void frac_resample(const fart_cf32_t *x, size_t n, double delay,
                                 double ppm, fart_cf32_t *out, size_t nout)
{
    const int H = 12;
    double sc = 1.0 / (1.0 + ppm * 1e-6);
    for (size_t i = 0; i < nout; i++) {
        double t = ((double)i - delay) * sc;
        long c = (long)floor(t);
        double fr = t - (double)c;
        fart_cf32_t acc = 0;
        for (int m = -H + 1; m <= H; m++) {
            long j = c + m;
            if (j < 0 || j >= (long)n)
                continue;
            double u = (double)m - fr; /* distance in samples */
            double sinc = fabs(u) < 1e-9 ? 1.0 : sin(M_PI * u) / (M_PI * u);
            double w = 0.5 + 0.5 * cos(M_PI * u / H);
            acc += x[j] * (float)(sinc * w);
        }
        out[i] = acc;
    }
}

static inline void rng_bytes(uint64_t *s, uint8_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++)
        b[i] = (uint8_t)rng_next(s);
}

/* Occupied bandwidth from a Welch PSD                                 */

struct bw_result {
    double bw99_hz;   /* 99 % power bandwidth            */
    double bw26_hz;   /* -26 dB (relative to peak) width */
};

/* Welch PSD (Hann, 4096 bins, 75 % overlap) of 8 random bursts of the
 * longest MPDU. If dump is not NULL, write the PSD as CSV (every 4th bin,
 * dB relative to the peak). */
static inline struct bw_result measure_bw(fart_phy_t *p, uint32_t fs,
                                          uint64_t seed, FILE *dump)
{
    struct fart_phy_info info;
    p->ops->get_info(p, &info);
    const unsigned nfft = 4096;
    fart_psd_t *q = fart_psd_create(nfft, FART_PSD_HANN, nfft / 4);
    size_t len = info.max_frame_len;
    size_t a = p->ops->airtime(p, len);
    fart_cf32_t *buf = malloc(a * sizeof(*buf));
    uint8_t *fr = malloc(len);
    for (int b = 0; b < 8; b++) {
        rng_bytes(&seed, fr, len);
        p->ops->modulate(p, fr, len, buf, a);
        fart_psd_write(q, buf, (unsigned)a);
    }
    float *psd = malloc(nfft * sizeof(float));
    fart_psd_get(q, psd); /* fft-shifted: bin 0 is -fs/2 */
    double tot = 0, pk = 0;
    for (unsigned i = 0; i < nfft; i++) {
        tot += psd[i];
        if (psd[i] > pk)
            pk = psd[i];
    }
    /* 99 %: 0.5 % of power below the lower edge and above the upper one */
    double acc = 0;
    unsigned lo = 0, hi = nfft - 1;
    for (unsigned i = 0; i < nfft; i++) {
        acc += psd[i];
        if (acc >= 0.005 * tot) {
            lo = i;
            break;
        }
    }
    acc = 0;
    for (unsigned i = nfft; i-- > 0;) {
        acc += psd[i];
        if (acc >= 0.005 * tot) {
            hi = i;
            break;
        }
    }
    double df = (double)fs / nfft;
    if (dump) {
        fprintf(dump, "f_hz,f_rel_rs,psd_db\n");
        double k = (double)fs / info.symbol_rate;
        for (unsigned i = 0; i < nfft; i += 4) {
            double f = ((double)i - nfft / 2.0) * df;
            fprintf(dump, "%.1f,%.4f,%.2f\n", f, f * k / fs,
                    10 * log10(psd[i] / pk));
        }
    }
    struct bw_result r;
    r.bw99_hz = (double)(hi - lo + 1) * df;
    unsigned l26 = 0, h26 = 0;
    double th = pk * pow(10.0, -26.0 / 10.0);
    for (unsigned i = 0; i < nfft; i++)
        if (psd[i] >= th) {
            l26 = i;
            break;
        }
    for (unsigned i = nfft; i-- > 0;)
        if (psd[i] >= th) {
            h26 = i;
            break;
        }
    r.bw26_hz = (double)(h26 - l26 + 1) * df;
    free(psd);
    free(fr);
    free(buf);
    fart_psd_destroy(q);
    return r;
}


/* ------------------------------------------------------------------ */
/* Stream harness: send frames with gaps through a simple channel and
 * match the decoded frames with the sent ones.                        */

struct sent_frame {
    uint8_t *data;
    size_t len;
    fart_sample_t start;
    bool seen;
};

struct stream_cfg {
    unsigned profile;
    unsigned frames;
    size_t len_min, len_max;
    unsigned gap_min, gap_max;  /* idle samples between bursts */
    size_t chunk;               /* receive() block size        */
    double noise_var;           /* complex noise variance      */
    double cfo_hz;
    uint64_t seed;
};

struct stream_result {
    unsigned sent, ok, crc_fail, false_ok, dup;
    long start_err_max;   /* |meta.start - true start|, samples */
    long end_err_max;     /* |meta.end - (start + airtime)|      */
    double cfo_err_max;   /* |meta.cfo_hz - cfo|                 */
    double snr_min, snr_max;
};

struct stream_ctx {
    struct sent_frame *f;
    unsigned n;
    size_t airtime_ref;
    fart_phy_t *p;
    double cfo;
    struct stream_result *r;
};

static inline void stream_cb(void *user, const uint8_t *frame, size_t len,
                             const struct fart_phy_rx_meta *m)
{
    struct stream_ctx *c = user;
    if (!m->crc_ok) {
        c->r->crc_fail++;
        return;
    }
    for (unsigned i = 0; i < c->n; i++) {
        struct sent_frame *s = &c->f[i];
        if (s->len != len || memcmp(s->data, frame, len) != 0)
            continue;
        long e = (long)m->start - (long)s->start;
        if (e < -1000 || e > 1000)
            continue; /* same content, other burst */
        if (s->seen)
            c->r->dup++;
        s->seen = true;
        c->r->ok++;
        if (labs(e) > c->r->start_err_max)
            c->r->start_err_max = labs(e);
        long ee = (long)m->end - (long)(m->start + c->p->ops->airtime(c->p, len));
        if (labs(ee) > c->r->end_err_max)
            c->r->end_err_max = labs(ee);
        double ce = fabs(m->cfo_hz - c->cfo);
        if (ce > c->r->cfo_err_max)
            c->r->cfo_err_max = ce;
        if (m->snr_db < c->r->snr_min)
            c->r->snr_min = m->snr_db;
        if (m->snr_db > c->r->snr_max)
            c->r->snr_max = m->snr_db;
        return;
    }
    c->r->false_ok++;
}

/* Build the whole stream in memory, then feed it in chunks. */
static inline struct stream_result run_stream(const struct stream_cfg *sc)
{
    struct stream_result r;
    memset(&r, 0, sizeof(r));
    r.snr_min = 1e9;
    r.snr_max = -1e9;
    uint64_t s = sc->seed;
    struct stream_ctx c = { 0 };
    c.r = &r;
    c.cfo = sc->cfo_hz;
    const struct fart_phy_profile *pr =
        fart_phy_profile_get(sc->profile);
    struct fart_phy_config cfg = { .sample_rate = pr->sample_rate,
                                   .profile = sc->profile,
                                   .rx_cb = stream_cb,
                                   .rx_user = &c };
    fart_phy_t *p = fart_phy_create(&cfg);
    if (!p) {
        fprintf(stderr, "create failed\n");
        r.sent = 0;
        return r;
    }
    c.p = p;
    c.f = calloc(sc->frames, sizeof(*c.f));
    c.n = sc->frames;
    size_t total = 0;
    for (unsigned i = 0; i < sc->frames; i++) {
        c.f[i].len = rng_range(&s, (uint32_t)sc->len_min, (uint32_t)sc->len_max);
        total += rng_range(&s, sc->gap_min, sc->gap_max);
        c.f[i].start = total;
        total += p->ops->airtime(p, c.f[i].len);
    }
    total += 2000;
    fart_cf32_t *buf = calloc(total, sizeof(*buf));
    for (unsigned i = 0; i < sc->frames; i++) {
        c.f[i].data = malloc(c.f[i].len);
        rng_bytes(&s, c.f[i].data, c.f[i].len);
        size_t a = p->ops->airtime(p, c.f[i].len);
        long n = p->ops->modulate(p, c.f[i].data, c.f[i].len,
                                  buf + c.f[i].start, a);
        if (n != (long)a)
            fprintf(stderr, "modulate %ld != %zu\n", n, a);
    }
    double ph = 0;
    apply_cfo(buf, total, sc->cfo_hz, pr->sample_rate, &ph);
    add_awgn(&s, buf, total, sc->noise_var);
    size_t ch = sc->chunk ? sc->chunk : 4096;
    for (size_t off = 0; off < total; off += ch) {
        size_t m = total - off < ch ? total - off : ch;
        p->ops->receive(p, buf + off, m, off);
    }
    r.sent = sc->frames;
    for (unsigned i = 0; i < sc->frames; i++)
        free(c.f[i].data);
    free(c.f);
    free(buf);
    p->ops->destroy(p);
    return r;
}

#endif
