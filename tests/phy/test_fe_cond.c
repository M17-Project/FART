/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Stage cond of the front end (fart/fe.h) against a plain reference of
 * the same receive path with its DC tracker in double: the same blocks
 * and blanked blocks, the same report of a broken stream, for every
 * decimation factor, with muted and lost periods, bursts, the measurement
 * mode, a restart of the stream and a DC that runs away; a constant DC
 * that stays removed after a restart of the stream; and an estimate that
 * is removed from the next block as soon as it is ready, also inside a
 * period. The stage tracks the DC in float, so its samples and its DC
 * estimate may differ from the reference in the last bits: by less than
 * 1e-6 of full scale.
 */
#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fart/dsp.h"
#include "fart/fe.h"

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

#define FIR_M 10u
#define FIR_AS 70.0f
#define BAD_DC 0.5
#define TOL 1e-6

static double max_sdiff, max_dcdiff;

/* ---- the reference ---- */
struct ref {
    unsigned D;
    uint32_t L, P;
    bool conj, dc_off;
    double dc_re, dc_im, floor_p, dc_beta;
    double cal_re, cal_im;
    unsigned cal_left, cal_blocks;
    bool broken;
    fart_fir_decim_t *decim;
    fart_cf32_t *rxf, *rxd, *acc;
    uint32_t acc_n, acc_muted;
    unsigned bad;
    /* output */
    fart_cf32_t *out;
    bool *blank;
    size_t nout, cap;
};

static void ref_emit(struct ref *z, const fart_cf32_t *iq, bool blank)
{
    if (z->nout < z->cap) {
        memcpy(z->out + z->nout * z->L, iq, z->L * sizeof(*iq));
        z->blank[z->nout] = blank;
    }
    z->nout++;
}

static void ref_block_done(struct ref *z, bool measure)
{
    double sr = 0, si = 0, p = 0;

    if (z->cal_left) {
        for (uint32_t i = 0; i < z->L; i++) {
            sr += crealf(z->acc[i]);
            si += cimagf(z->acc[i]);
        }
        z->cal_re += sr / z->L / z->cal_blocks;
        z->cal_im += si / z->L / z->cal_blocks;
        if (--z->cal_left == 0 && !z->dc_off) {
            z->dc_re = z->cal_re;
            z->dc_im = z->cal_im;
        }
        return;
    }
    if (z->acc_muted == 0 && !z->dc_off && !measure) {
        for (uint32_t i = 0; i < z->L; i++) {
            float re = crealf(z->acc[i]), im = cimagf(z->acc[i]);

            sr += re;
            si += im;
            p += re * re + im * im;
        }
        sr /= z->L;
        si /= z->L;
        p /= z->L;
        if (z->floor_p <= 0 || p < z->floor_p)
            z->floor_p = p;
        else
            z->floor_p *= 1.0005;
        if (p <= 8.0 * z->floor_p) {
            z->dc_re += z->dc_beta * sr;
            z->dc_im += z->dc_beta * si;
        }
        if ((fabs(z->dc_re) > BAD_DC || fabs(z->dc_im) > BAD_DC) &&
            !z->broken) {
            z->broken = true;
            z->bad++;
        }
    }
    ref_emit(z, z->acc, z->acc_muted != 0);
}

/* n decimated samples of z->rxd into the block under construction */
static void ref_take(struct ref *z, size_t n, bool mute, bool measure)
{
    for (size_t i = 0; i < n; i++) {
        z->acc[z->acc_n++] = z->rxd[i];
        if (mute)
            z->acc_muted++;
        if (z->acc_n == z->L) {
            ref_block_done(z, measure);
            z->acc_n = 0;
            z->acc_muted = 0;
        }
    }
}

/* The estimate in use is removed from the raw frames of a block as it is
 * at the start of the block, so the frames are converted one block at a
 * time. */
static void ref_period(struct ref *z, const int32_t *iq, bool hold,
                       bool measure)
{
    const float scale = 1.0f / 2147483648.0f;
    const bool mute = (hold && !measure) || !iq;
    size_t nd = z->P / z->D;

    for (size_t i = 0; i < nd;) {
        size_t n = z->L - z->acc_n;
        const float dre = (float)z->dc_re, dim = (float)z->dc_im;

        if (n > nd - i)
            n = nd - i;
        if (mute) {
            memset(z->rxf, 0, n * z->D * sizeof(fart_cf32_t));
        } else {
            for (size_t j = 0; j < n * z->D; j++) {
                const int32_t *f = iq + 2 * (i * z->D + j);
                float re = (float)f[0] * scale;
                float im = (float)f[1] * scale;

                if (z->conj)
                    im = -im;
                z->rxf[j] = (re - dre) + (im - dim) * I;
            }
        }
        if (z->decim)
            fart_fir_decim_execute_block(z->decim, z->rxf, (unsigned)n, z->rxd);
        else
            memcpy(z->rxd, z->rxf, n * sizeof(fart_cf32_t));
        ref_take(z, n, mute, measure);
        i += n;
    }
}

/* the first estimate of the new stream starts from the estimate in use,
 * which is removed from its samples */
static void ref_restart(struct ref *z)
{
    z->cal_left = z->cal_blocks;
    z->cal_re = z->dc_re;
    z->cal_im = z->dc_im;
    z->floor_p = 0;
    z->acc_n = z->acc_muted = 0;
    z->broken = false;
    if (z->decim)
        fart_fir_decim_reset(z->decim);
}

/* ---- the stage ---- */
struct got {
    uint32_t L;
    fart_cf32_t *out;
    bool *blank;
    size_t nout, cap;
};

static void got_block(void *user, const fart_cf32_t *iq, bool blank)
{
    struct got *g = user;
    if (g->nout < g->cap) {
        memcpy(g->out + g->nout * g->L, iq, g->L * sizeof(*iq));
        g->blank[g->nout] = blank;
    }
    g->nout++;
}

static uint64_t rs;
static double ur(void)
{
    rs = rs * 6364136223846793005ULL + 1442695040888963407ULL;
    return (double)(rs >> 11) / 9007199254740992.0;
}

static void run_case(unsigned D, uint32_t L, bool conj, bool dc_off,
                     bool runaway, uint64_t seed)
{
    const uint32_t P = 256;
    const unsigned periods = 3000;
    struct ref z;
    memset(&z, 0, sizeof(z));
    z.D = D;
    z.L = L;
    z.P = P;
    z.conj = conj;
    z.dc_off = dc_off;
    z.dc_beta = 1.0 - exp(-2.0 * M_PI * 10.0 * L / 62500.0);
    z.cal_blocks = 50000u * 62500u / 1000000u / L + 1;
    z.cal_left = z.cal_blocks;
    z.rxf = calloc(P, sizeof(fart_cf32_t));
    z.rxd = calloc(P, sizeof(fart_cf32_t));
    z.acc = calloc(L, sizeof(fart_cf32_t));
    z.cap = (size_t)periods * P / D / L + 1;
    z.out = calloc(z.cap * L, sizeof(fart_cf32_t));
    z.blank = calloc(z.cap, sizeof(bool));
    if (D > 1) {
        /* pass band gain 1 */
        unsigned n = 4 * FIR_M + 4;
        fart_cf32_t x[8], last = 0;
        z.decim = fart_fir_decim_create(D, FIR_M, FIR_AS);
        for (unsigned i = 0; i < D; i++)
            x[i] = 1.0f;
        for (unsigned i = 0; i < n; i++)
            fart_fir_decim_execute(z.decim, x, &last);
        fart_fir_decim_set_scale(z.decim, 1.0f / crealf(last));
        fart_fir_decim_reset(z.decim);
    }

    struct fart_fe_cond_config cc = {
        .decim = D, .fir_m = FIR_M, .fir_as = FIR_AS, .block_len = L,
        .cal_blocks = z.cal_blocks, .dc_beta = (float)z.dc_beta,
        .dc_off = dc_off, .conj = conj, .bad_dc = (float)BAD_DC,
    };
    size_t sz = fart_fe_cond_mem_size(&cc);
    CHECK(sz > 0, "mem_size");
    void *mem = malloc(sz);
    CHECK(fart_fe_cond_init(mem, sz - 16, &cc) == NULL, "short block");
    fart_fe_cond_t *c = fart_fe_cond_init(mem, sz, &cc);
    CHECK(c != NULL, "init");
    struct got g = { .L = L, .cap = z.cap };
    g.out = calloc(z.cap * L, sizeof(fart_cf32_t));
    g.blank = calloc(z.cap, sizeof(bool));

    int32_t *iq = malloc(2 * P * sizeof(int32_t));
    unsigned bad = 0;
    rs = seed;
    double dci = 0.01, dcq = -0.02, ph = 0;
    for (unsigned k = 0; k < periods; k++) {
        bool hold = (k / 40) % 7 == 3, measure = (k / 100) % 9 == 5;
        bool lost = k % 97 == 11;
        bool burst = (k / 13) % 5 == 2;
        if (runaway)
            dci += 0.0005;
        for (uint32_t i = 0; i < P; i++) {
            double re = dci + 1e-3 * (ur() - 0.5), im = dcq + 1e-3 * (ur() - 0.5);
            if (burst) {
                ph += 0.3;
                re += 0.3 * cos(ph);
                im += 0.3 * sin(ph);
            }
            double a = 2147483647.0;
            iq[2 * i] = (int32_t)fmax(-a, fmin(a, re * 2147483648.0));
            iq[2 * i + 1] = (int32_t)fmax(-a, fmin(a, im * 2147483648.0));
        }
        if (k == 1750) {
            ref_restart(&z);
            fart_fe_cond_restart(c);
        }
        ref_period(&z, lost ? NULL : iq, hold, measure);
        bad += (unsigned)fart_fe_cond_period(c, lost ? NULL : iq, P,
                                             hold && !measure, !measure,
                                             got_block, &g);
    }
    CHECK(g.nout == z.nout, "D %u: blocks %zu, reference %zu", D, g.nout, z.nout);
    size_t n = g.nout < z.nout ? g.nout : z.nout;
    if (n > z.cap)
        n = z.cap;
    double sd = 0;
    for (size_t i = 0; i < n * L; i++) {
        double e = cabs((double complex)g.out[i] - (double complex)z.out[i]);
        sd = e > sd ? e : sd;
    }
    CHECK(sd < TOL, "D %u L %u conj %d: samples differ by %g", D, L, conj, sd);
    max_sdiff = sd > max_sdiff ? sd : max_sdiff;
    CHECK(memcmp(g.blank, z.blank, n * sizeof(bool)) == 0, "D %u: blanked blocks", D);
    float di, dq;
    fart_fe_cond_dc(c, &di, &dq);
    double dd = fmax(fabs(di - z.dc_re), fabs(dq - z.dc_im));
    CHECK(dd < TOL, "D %u: DC %g %g, reference %g %g", D, (double)di,
          (double)dq, z.dc_re, z.dc_im);
    max_dcdiff = dd > max_dcdiff ? dd : max_dcdiff;
    CHECK(bad == z.bad, "D %u: bad DC %u, reference %u", D, bad, z.bad);
    CHECK(fart_fe_cond_broken(c) == z.broken, "broken");
    CHECK(fart_fe_cond_cal_bad(c) ==
              (fabs(z.cal_re) > BAD_DC || fabs(z.cal_im) > BAD_DC), "cal_bad");
    if (runaway)
        CHECK(bad == 1, "a runaway DC is reported once per stream (%u)", bad);
    free(iq);
    free(g.out);
    free(g.blank);
    free(mem);
    fart_fir_decim_destroy(z.decim);
    free(z.rxf);
    free(z.rxd);
    free(z.acc);
    free(z.out);
    free(z.blank);
}

/* A constant DC, removed in the first stream, is removed after a restart
 * of the stream too (the transceiver sleeps between receptions): the
 * first estimate of the new stream sees samples from which the old
 * estimate is already removed. Without the tracker, so that only the
 * first estimate removes the DC. It takes effect in the block after the
 * one in which it is ready, and the decimator holds samples from before
 * for one more block, so the check is on a later block. */
static void restart_keeps_dc(unsigned D)
{
    const uint32_t L = 64, P = 256;
    const double dci = 0.05, dcq = -0.03;
    struct fart_fe_cond_config cc;
    fart_fe_cond_stream(&cc, D, 62500, L, 10.0f, false);
    size_t sz = fart_fe_cond_mem_size(&cc);
    void *mem = malloc(sz);
    fart_fe_cond_t *c = fart_fe_cond_init(mem, sz, &cc);
    CHECK(c != NULL, "init");
    struct got g = { .L = L, .cap = 1 };
    g.out = calloc(L, sizeof(fart_cf32_t));
    g.blank = calloc(1, sizeof(bool));
    int32_t *iq = malloc(2 * P * sizeof(int32_t));
    rs = 11;
    for (unsigned stream = 0; stream < 3; stream++) {
        if (stream)
            fart_fe_cond_restart(c);
        for (unsigned k = 0; k < 3; k++) {
            g.nout = 0;
            while (g.nout == 0) {
                for (uint32_t i = 0; i < P; i++) {
                    iq[2 * i] = (int32_t)((dci + 1e-3 * (ur() - 0.5)) *
                                          2147483648.0);
                    iq[2 * i + 1] = (int32_t)((dcq + 1e-3 * (ur() - 0.5)) *
                                              2147483648.0);
                }
                fart_fe_cond_period(c, iq, P, false, false, got_block, &g);
            }
        }
        double complex m = 0;
        for (uint32_t i = 0; i < L; i++)
            m += g.out[i];
        m /= L;
        float di, dq;
        fart_fe_cond_dc(c, &di, &dq);
        CHECK(cabs(m) < 1e-3 && fabs(di - dci) < 1e-3 && fabs(dq - dcq) < 1e-3,
              "D %u stream %u: mean %g %g after the DC removal, DC %g %g", D,
              stream, creal(m), cimag(m), (double)di, (double)dq);
        CHECK(!fart_fe_cond_cal_bad(c), "D %u stream %u: cal_bad", D, stream);
    }
    free(iq);
    free(g.out);
    free(g.blank);
    free(mem);
}

/* A constant DC with the tracker on, from a stage that has no estimate
 * yet: four blocks per period, and the first estimate is ready at the
 * start of a period. The blocks after it, also those of the same period,
 * have the DC removed, and the tracker does not pull the estimate beyond
 * the DC (with the estimate of the start of the period in all blocks it
 * saw the whole DC again in three blocks and went to 0.059). The
 * decimator of D 2 holds samples from before the estimate for a few
 * samples of the first block, hence the looser limit there. */
static void dc_inside_period(unsigned D)
{
    const uint32_t L = 64, P = 4 * L * D;
    const double dci = 0.05, dcq = -0.03;
    const double lim = D == 1 ? 2e-4 : 2e-3;
    struct fart_fe_cond_config cc;
    fart_fe_cond_stream(&cc, D, 62500, L, 10.0f, false);
    CHECK(cc.cal_blocks % 4 == 1, "cal_blocks %u", cc.cal_blocks);
    size_t sz = fart_fe_cond_mem_size(&cc);
    void *mem = malloc(sz);
    fart_fe_cond_t *c = fart_fe_cond_init(mem, sz, &cc);
    CHECK(c != NULL, "init");
    struct got g = { .L = L, .cap = 64 };
    g.out = calloc(g.cap * L, sizeof(fart_cf32_t));
    g.blank = calloc(g.cap, sizeof(bool));
    int32_t *iq = malloc(2 * P * sizeof(int32_t));
    double worst_dc = 0, worst_mean = 0;
    rs = 12;
    for (unsigned k = 0; k < 20; k++) {
        for (uint32_t i = 0; i < P; i++) {
            iq[2 * i] = (int32_t)((dci + 1e-4 * (ur() - 0.5)) * 2147483648.0);
            iq[2 * i + 1] = (int32_t)((dcq + 1e-4 * (ur() - 0.5)) *
                                      2147483648.0);
        }
        fart_fe_cond_period(c, iq, P, false, true, got_block, &g);
        if (g.nout == 0)
            continue;
        float di, dq;
        fart_fe_cond_dc(c, &di, &dq);
        double e = fmax(fabs(di - dci), fabs(dq - dcq));
        worst_dc = e > worst_dc ? e : worst_dc;
    }
    CHECK(g.nout > 8 && g.nout <= g.cap, "D %u: %zu blocks", D, g.nout);
    for (size_t b = D == 1 ? 0 : 1; b < g.nout && b < g.cap; b++) {
        double complex m = 0;
        for (uint32_t i = 0; i < L; i++)
            m += g.out[b * L + i];
        m /= L;
        worst_mean = cabs(m) > worst_mean ? cabs(m) : worst_mean;
    }
    CHECK(worst_dc < lim, "D %u: DC estimate off by %g", D, worst_dc);
    CHECK(worst_mean < lim, "D %u: block mean %g after the DC removal", D,
          worst_mean);
    free(iq);
    free(g.out);
    free(g.blank);
    free(mem);
}

int main(void)
{
    struct fart_fe_cond_config bad = { .decim = 3, .block_len = 64,
                                       .cal_blocks = 1, .fir_m = 10 };
    CHECK(fart_fe_cond_mem_size(&bad) == 0, "decim 3");
    bad.decim = 2;
    bad.block_len = 0;
    CHECK(fart_fe_cond_mem_size(&bad) == 0, "block 0");
    {
        /* the stream of the LinHT: 125 kS/s to profile 1 */
        struct fart_fe_cond_config c;
        struct fart_fe_txcond_config t;

        fart_fe_cond_stream(&c, 2, 62500, 64, 10.0f, true);
        CHECK(c.decim == 2 && c.fir_m == FART_FE_STREAM_FIR_M &&
              c.block_len == 64 && c.cal_blocks == 49 && c.conj &&
              !c.dc_off && c.bad_dc == 0.5f &&
              fabsf(c.dc_beta - 0.0623f) < 1e-3f, "stream cond %u %g",
              c.cal_blocks, (double)c.dc_beta);
        CHECK(fart_fe_cond_mem_size(&c) > 0, "stream cond is valid");
        fart_fe_cond_stream(&c, 2, 62500, 64, -1.0f, false);
        CHECK(c.dc_off && !c.conj, "stream cond without DC removal");
        fart_fe_txcond_stream(&t, 4, 256, 0.5f, true);
        CHECK(t.interp == 4 && t.fir_m == FART_FE_STREAM_FIR_M &&
              t.max_in == 256 && t.level == 0.5f && t.conj &&
              fart_fe_txcond_mem_size(&t) > 0, "stream txcond");
    }
    run_case(1, 64, false, false, false, 1);
    run_case(2, 64, true, false, false, 2);
    run_case(4, 64, false, false, false, 3);
    run_case(8, 32, false, false, false, 4);
    run_case(2, 256, false, true, false, 5);
    run_case(2, 64, false, false, true, 6);
    restart_keeps_dc(1);
    restart_keeps_dc(2);
    dc_inside_period(1);
    dc_inside_period(2);
    if (failures)
        fprintf(stderr, "%d failures\n", failures);
    else
        printf("fe_cond: ok, samples within %.3g, DC within %.3g of the "
               "reference\n", max_sdiff, max_dcdiff);
    return failures ? 1 : 0;
}
