/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Lookup table predistortion of the transmitter (fart/dpd.h): table
 * file, alignment of an observed burst, measured PA as a table.
 */
#include <complex.h>
#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fart/dpd.h"
#include "fe/fsum.h"

/* exp(j a) */
static fart_cf32_t cis(float a)
{
    return cosf(a) + I * sinf(a);
}

static void errf(char *err, size_t errlen, const char *fmt, ...)
{
    va_list ap;

    if (!err || !errlen)
        return;
    va_start(ap, fmt);
    vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

/* The next line without its comment and blanks; NULL at the end. */
static char *next_line(FILE *f, char *buf, size_t len, unsigned *lineno)
{
    while (fgets(buf, (int)len, f)) {
        char *h = strchr(buf, '#');
        char *s = buf, *e;

        (*lineno)++;
        if (h)
            *h = 0;
        while (*s == ' ' || *s == '\t')
            s++;
        e = s + strlen(s);
        while (e > s && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ' ||
                         e[-1] == '\t'))
            *--e = 0;
        if (*s)
            return s;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Table file                                                          */

void fart_dpd_set_init(struct fart_dpd_set *s)
{
    memset(s, 0, sizeof(*s));
}

int fart_dpd_set_read(struct fart_dpd_set *s, FILE *f, char *err,
                      size_t errlen)
{
    char buf[256], tail;
    unsigned ln = 0, ver, ntab = 0;
    char *l;

    fart_dpd_set_init(s);
    l = next_line(f, buf, sizeof(buf), &ln);
    if (!l || sscanf(l, "fart-dpd %u %c", &ver, &tail) != 1 || ver != 1) {
        errf(err, errlen, "line %u: expected \"fart-dpd 1\"", ln);
        return -1;
    }
    while ((l = next_line(f, buf, sizeof(buf), &ln))) {
        unsigned lv, nb;
        float mx, lim;
        struct fart_rf_dpd *d;

        if (sscanf(l, "level %u bins %u max %f lim %f %c", &lv, &nb, &mx,
                   &lim, &tail) != 4) {
            errf(err, errlen, "line %u: expected \"level L bins N max A "
                 "lim B\"", ln);
            return -1;
        }
        if (lv >= FART_DPD_LEVELS || s->have[lv]) {
            errf(err, errlen, "line %u: level %u is out of range (0..%u) or "
                 "given twice", ln, lv, FART_DPD_LEVELS - 1);
            return -1;
        }
        if (nb < 2 || nb > FART_RF_DPD_MAX_BINS || !(mx > 0) ||
            !(mx <= 4) || !(lim > 0) || !(lim <= 4)) {
            errf(err, errlen, "line %u: bins 2..%u, max and lim in 0..4",
                 ln, FART_RF_DPD_MAX_BINS);
            return -1;
        }
        d = &s->lut[lv];
        fart_rf_dpd_init(d, nb, mx, lim);
        for (unsigned k = 0; k <= nb; k++) {
            unsigned kk;
            float gdb, ph;

            l = next_line(f, buf, sizeof(buf), &ln);
            if (!l || sscanf(l, "%u %f %f %c", &kk, &gdb, &ph, &tail) != 3 ||
                kk != k || !(fabsf(gdb) <= 40) || !(fabsf(ph) <= 180)) {
                errf(err, errlen, "line %u: expected \"%u GAIN_DB "
                     "PHASE_DEG\" (|gain| <= 40 dB, |phase| <= 180)", ln, k);
                return -1;
            }
            d->g[k] = powf(10.0f, gdb / 20.0f) *
                      cis(ph * (float)M_PI / 180.0f);
        }
        s->have[lv] = true;
        ntab++;
    }
    if (ferror(f)) {
        errf(err, errlen, "read error");
        return -1;
    }
    return (int)ntab;
}

int fart_dpd_set_load(struct fart_dpd_set *s, const char *path, char *err,
                      size_t errlen)
{
    FILE *f = fopen(path, "r");
    char e2[160];
    int r;

    if (!f) {
        errf(err, errlen, "%s: %s", path, strerror(errno));
        return -1;
    }
    r = fart_dpd_set_read(s, f, e2, sizeof(e2));
    fclose(f);
    if (r < 0)
        errf(err, errlen, "%s: %s", path, e2);
    return r;
}

int fart_dpd_set_write(const struct fart_dpd_set *s, FILE *f,
                       const char *comment)
{
    fprintf(f, "fart-dpd 1\n");
    if (comment && *comment)
        fprintf(f, "# %s\n", comment);
    for (unsigned lv = 0; lv < FART_DPD_LEVELS; lv++) {
        const struct fart_rf_dpd *d = &s->lut[lv];

        if (!s->have[lv])
            continue;
        fprintf(f, "level %u bins %u max %.4f lim %.4f\n", lv, d->nbins,
                (double)d->max_in, (double)d->lim_in);
        for (unsigned k = 0; k <= d->nbins; k++) {
            float a = cabsf(d->g[k]);

            if (a < 1e-2f)
                a = 1e-2f;
            fprintf(f, "%u %.4f %.4f\n", k, (double)(20.0f * log10f(a)),
                    (double)(cargf(d->g[k]) * 180.0f / (float)M_PI));
        }
    }
    return ferror(f) ? -1 : 0;
}

const struct fart_rf_dpd *fart_dpd_set_get(const struct fart_dpd_set *s,
                                           unsigned level)
{
    return s && level < FART_DPD_LEVELS && s->have[level] ? &s->lut[level]
                                                          : NULL;
}

float fart_dpd_peak(const struct fart_rf_dpd *d, float in_max)
{
    float pk = 0;

    for (unsigned i = 0; i <= 512; i++) {
        fart_cf32_t x = in_max * (float)i / 512.0f;
        float a;

        fart_rf_dpd_apply(d, &x, 1);
        a = cabsf(x);
        if (a > pk)
            pk = a;
    }
    return pk;
}

/* ------------------------------------------------------------------ */
/* Alignment                                                           */

#define AL_SEG   16u    /* samples of a partial correlation             */
#define AL_HALF  16     /* half length of the interpolator              */

/* exp(-j 2 pi f m) for a sample index m: the phase in cycles from
 * m = 4096 a + b, with the fraction of f 4096 (exact in float), so a long
 * recording keeps the digits of the phase. */
static fart_cf32_t rot_at(float f, long m)
{
    long a = m >= 0 ? m / 4096 : -((4095 - m) / 4096);
    float s4 = f * 4096.0f, sb = f * (float)(m - 4096 * a);
    float c = (s4 - floorf(s4)) * (float)a;
    c = (c - floorf(c)) + (sb - floorf(sb));
    return conjf(cis(2.0f * (float)M_PI * c));
}

/* Sum of the magnitudes of the partial correlations at the lag L. */
static float seg_corr(const fart_cf32_t *x, size_t n, const fart_cf32_t *y,
                      size_t lag)
{
    struct fart_fsum s = { 0.0f, 0.0f };

    for (size_t i0 = 0; i0 + AL_SEG <= n; i0 += AL_SEG) {
        fart_cf32_t c = 0;

        for (size_t i = i0; i < i0 + AL_SEG; i++)
            c += y[lag + i] * conjf(x[i]);
        fart_fsum_add(&s, cabsf(c));
    }
    return fart_fsum_get(&s);
}

/* Phase step per d samples of z = y conj(x), over the samples of x, with
 * the offset f0 removed: z1 conj(z0) exp(-j 2 pi f0 d), the phase of
 * the offset at each sample drops out. */
static float phase_step(const fart_cf32_t *x, size_t n,
                        const fart_cf32_t *y, size_t d, float f0)
{
    struct fart_fsum sr = { 0.0f, 0.0f }, si = { 0.0f, 0.0f };

    for (size_t i = 0; i + d < n; i++) {
        fart_cf32_t z = y[i + d] * conjf(x[i + d]) * conjf(y[i] * conjf(x[i]));

        fart_fsum_add(&sr, crealf(z));
        fart_fsum_add(&si, cimagf(z));
    }
    fart_cf32_t s = (fart_fsum_get(&sr) + I * fart_fsum_get(&si)) *
                    rot_at(f0, (long)d);
    return cargf(s) / (2.0f * (float)M_PI * (float)d);
}

int fart_dpd_align(const fart_cf32_t *x, size_t n, const fart_cf32_t *y,
                   size_t ny, unsigned max_lag, fart_cf32_t *out,
                   struct fart_dpd_align_info *info)
{
    size_t best = 0;
    float cb = -1, cm, cp, c0, frac = 0, f;
    float px;

    if (n < 4 * AL_SEG || ny < n + max_lag + 1)
        return -1;
    for (size_t L = 0; L <= max_lag; L++) {
        float c = seg_corr(x, n, y, L);

        if (c > cb) {
            cb = c;
            best = L;
        }
    }
    {
        struct fart_fsum ps = { 0.0f, 0.0f };

        for (size_t i = 0; i < n; i++)
            fart_fsum_add(&ps, crealf(x[i]) * crealf(x[i]) +
                               cimagf(x[i]) * cimagf(x[i]));
        px = fart_fsum_get(&ps);
    }
    if (!(cb > 0) || !(px > 0))
        return -1;
    /* fraction of the delay: parabola through the peak */
    c0 = cb;
    cm = best > 0 ? seg_corr(x, n, y, best - 1) : c0;
    cp = best < max_lag && best + 1 + n <= ny ? seg_corr(x, n, y, best + 1)
                                              : c0;
    if (cm - 2 * c0 + cp < 0) {
        frac = 0.5f * (cm - cp) / (cm - 2 * c0 + cp);
        if (frac > 0.5f)
            frac = 0.5f;
        if (frac < -0.5f)
            frac = -0.5f;
    }
    /* carrier offset: coarse over 4 samples, then fine over 64 */
    f = phase_step(x, n, y + best, 4, 0);
    f += phase_step(x, n, y + best, 64, f);
    /* out[i] = y(best + frac + i) with the offset removed; the taps and
     * the rotation of a tap against the centre are the same for every i */
    float h[2 * AL_HALF + 1], ws = 0;
    fart_cf32_t ek[2 * AL_HALF + 1];
    for (int k = -AL_HALF; k <= AL_HALF; k++) {
        float u = (float)k - frac;  /* m - t */
        float pu = (float)M_PI * u;
        float sn = fabsf(u) < 1e-6f ? 1.0f : sinf(pu) / pu;
        float w = 0.42f + 0.5f * cosf(pu / (AL_HALF + 1)) +
                  0.08f * cosf(2.0f * pu / (AL_HALF + 1));

        h[k + AL_HALF] = sn * w;
        ws += sn * w;
        ek[k + AL_HALF] = rot_at(f, k);
    }
    for (size_t i = 0; i < n; i++) {
        fart_cf32_t acc = 0;

        for (int k = -AL_HALF; k <= AL_HALF; k++) {
            long m = (long)best + (long)i + k;

            if (m < 0 || (size_t)m >= ny)
                continue;
            acc += h[k + AL_HALF] * y[m] * ek[k + AL_HALF];
        }
        acc *= rot_at(f, (long)best + (long)i);
        out[i] = ws != 0 ? acc / ws : acc;
    }
    /* the rest of the offset: a line through the phases of out conj(x)
     * over blocks of 64 samples, weighted by their magnitude. The
     * weighted means and the sums of the deviations from them are taken
     * on the way (West 1979): sums of t^2 over a long recording would
     * cancel in float. */
    {
        float sw = 0, mt = 0, mp = 0, ctt = 0, ctp = 0, prev = 0;
        bool first = true;

        for (size_t i0 = 0; i0 + 64 <= n; i0 += 64) {
            fart_cf32_t c = 0;
            float ph, w, tc = (float)i0 + 31.5f;

            for (size_t i = i0; i < i0 + 64; i++)
                c += out[i] * conjf(x[i]);
            w = cabsf(c);
            if (!(w > 0))
                continue;
            ph = cargf(c);
            if (!first) {
                while (ph - prev > (float)M_PI)
                    ph -= 2.0f * (float)M_PI;
                while (ph - prev < -(float)M_PI)
                    ph += 2.0f * (float)M_PI;
            }
            first = false;
            prev = ph;
            sw += w;
            float dt = tc - mt, dp = ph - mp;
            mt += w * dt / sw;
            mp += w * dp / sw;
            ctt += w * dt * (tc - mt);
            ctp += w * dt * (ph - mp);
        }
        if (sw > 0 && ctt > 0) {
            float df = ctp / ctt / (2.0f * (float)M_PI);

            for (size_t i = 0; i < n; i++)
                out[i] *= rot_at(df, (long)i);
            f += df;
        }
    }
    if (info) {
        struct fart_fsum nr = { 0.0f, 0.0f }, ni = { 0.0f, 0.0f },
                         e = { 0.0f, 0.0f };

        for (size_t i = 0; i < n; i++) {
            fart_cf32_t c = out[i] * conjf(x[i]);

            fart_fsum_add(&nr, crealf(c));
            fart_fsum_add(&ni, cimagf(c));
        }
        fart_cf32_t g = (fart_fsum_get(&nr) + I * fart_fsum_get(&ni)) / px;
        info->delay = (float)best + frac;
        info->cfo = f;
        info->gain = g;
        for (size_t i = 0; i < n; i++) {
            fart_cf32_t d = out[i] / g - x[i];

            fart_fsum_add(&e, crealf(d) * crealf(d) + cimagf(d) * cimagf(d));
        }
        info->nmse_db = 10.0f * log10f(fart_fsum_get(&e) / px + 1e-30f);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Measured power amplifier                                            */

int fart_pa_table_read(struct fart_pa_table *t, FILE *f, char *err,
                       size_t errlen)
{
    char buf[256], tail;
    unsigned ln = 0, ver;
    char *l;

    memset(t, 0, sizeof(*t));
    l = next_line(f, buf, sizeof(buf), &ln);
    if (!l || sscanf(l, "fart-pa %u %c", &ver, &tail) != 1 || ver != 1) {
        errf(err, errlen, "line %u: expected \"fart-pa 1\"", ln);
        return -1;
    }
    l = next_line(f, buf, sizeof(buf), &ln);
    if (!l || sscanf(l, "gain_db %f %c", &t->gain_db, &tail) != 1) {
        errf(err, errlen, "line %u: expected \"gain_db G\"", ln);
        return -1;
    }
    while ((l = next_line(f, buf, sizeof(buf), &ln))) {
        float a, g, p;

        if (sscanf(l, "%f %f %f %c", &a, &g, &p, &tail) != 3) {
            errf(err, errlen, "line %u: expected \"DRIVE_DB GAIN_DB "
                 "PHASE_DEG\"", ln);
            return -1;
        }
        if (t->n >= FART_PA_TABLE_MAX ||
            (t->n && !(a > t->in_db[t->n - 1]))) {
            errf(err, errlen, "line %u: at most %u rows, rising drive", ln,
                 FART_PA_TABLE_MAX);
            return -1;
        }
        t->in_db[t->n] = a;
        t->comp_db[t->n] = g;
        t->phase_deg[t->n] = p;
        t->n++;
    }
    if (t->n < 2) {
        errf(err, errlen, "at least 2 rows");
        return -1;
    }
    return (int)t->n;
}

int fart_pa_table_load(struct fart_pa_table *t, const char *path, char *err,
                       size_t errlen)
{
    FILE *f = fopen(path, "r");
    char e2[160];
    int r;

    if (!f) {
        errf(err, errlen, "%s: %s", path, strerror(errno));
        return -1;
    }
    r = fart_pa_table_read(t, f, e2, sizeof(e2));
    fclose(f);
    if (r < 0)
        errf(err, errlen, "%s: %s", path, e2);
    return r;
}

fart_cf32_t fart_pa_table_gain(const struct fart_pa_table *t, float in_db)
{
    unsigned lo = 0, hi = t->n - 1;
    float g, p;

    if (in_db <= t->in_db[0]) {
        g = t->comp_db[0];
        p = t->phase_deg[0];
    } else if (in_db >= t->in_db[hi]) {
        /* saturation: the output of the last row */
        g = t->comp_db[hi] - (in_db - t->in_db[hi]);
        p = t->phase_deg[hi];
    } else {
        while (hi - lo > 1) {
            unsigned m = (lo + hi) / 2;

            if (t->in_db[m] <= in_db)
                lo = m;
            else
                hi = m;
        }
        float u = (in_db - t->in_db[lo]) / (t->in_db[hi] - t->in_db[lo]);
        g = t->comp_db[lo] + u * (t->comp_db[hi] - t->comp_db[lo]);
        p = t->phase_deg[lo] + u * (t->phase_deg[hi] - t->phase_deg[lo]);
    }
    return powf(10.0f, g / 20.0f) * cis(p * (float)M_PI / 180.0f);
}

void fart_pa_table_apply(const struct fart_pa_table *t, float drive_db,
                         fart_cf32_t *x, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        float a = cabsf(x[i]);

        if (a < 1e-9f)
            continue;
        x[i] *= fart_pa_table_gain(t, drive_db + 20.0f * log10f(a));
    }
}
