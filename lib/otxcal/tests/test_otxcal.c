/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Tests of otxcal on synthetic bursts (synth.c): the estimate against the
 * true values, the delay search, the gates, pieces of any size, float
 * against double, the tracker in a simulated loop, and two vectors that
 * the numpy reference model made (vectors/, argument 1: that folder).
 *
 *   test_otxcal [VECTOR_DIR] [-v]
 */
#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "otx_double.h"
#include "otxcal.h"
#include "synth.h"

static int failures, verbose;
#define CHECK(cond, ...)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            failures++;                                                    \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);           \
            fprintf(stderr, __VA_ARGS__);                                  \
            fprintf(stderr, "\n");                                         \
        }                                                                  \
    } while (0)
#define NOTE(...)                                                          \
    do {                                                                   \
        if (verbose)                                                       \
            printf(__VA_ARGS__);                                           \
    } while (0)

static double db20(double v)
{
    return 20.0 * log10(v + 1e-30);
}

static double complex cx(otx_c32 v)
{
    return v.re + I * v.im;
}

static otx_c32 c32(double complex v)
{
    otx_c32 r = { (otx_real)creal(v), (otx_real)cimag(v) };
    return r;
}

/* Delay search and estimate of one burst, in pieces of `piece` samples
 * (0: at once) and `lags` lags per step. 0, or the flags. */
static unsigned run(const struct otx_config *c, const otx_c32 *tx, size_t ntx,
                    const otx_c32 *rx, size_t nrx, otx_c32 pair,
                    size_t piece, unsigned lags, struct otx_result *res,
                    struct otx_delay *dl)
{
    struct otx_est e;
    size_t n, done = 0;

    otx_delay_begin(dl, c);
    while (otx_delay_step(c, dl, tx, ntx, rx, nrx, lags))
        ;
    if (otx_delay_check(c, dl)) {
        memset(res, 0, sizeof(*res));
        res->flags = OTX_F_DELAY;
        return OTX_F_DELAY;
    }
    n = ntx;
    if ((size_t)dl->lag + n > nrx)
        n = nrx - (size_t)dl->lag;
    otx_begin(&e, c, pair, (uint32_t)dl->lag);
    while (done < n) {
        size_t m = piece && n - done > piece ? piece : n - done;

        otx_push(&e, c, tx + done, rx + dl->lag + done, m);
        done += m;
    }
    otx_end(&e, res);
    res->lag = dl->lag;
    return res->flags;
}

/* The flags of a result after the gates of the tracker (tc NULL: the
 * defaults). */
static unsigned gated(const struct otx_track_config *tc,
                      const struct otx_result *res)
{
    struct otx_track_config d;
    struct otx_track t;
    otx_c32 pair = { 0, 0 };

    if (!tc) {
        otx_track_config_default(&d);
#if OTX_TAPS == 1
        d.evm_max = (otx_real)0.316;  /* one tap fits a fractional delay worse */
#endif
        tc = &d;
    }
    otx_track_boot(&t, pair);
    otx_track(&t, tc, res, true, &pair);
    return t.last_flags & ~(unsigned)OTX_F_RANGE;
}

static unsigned run_syn(const struct syn *p, struct otx_config *c,
                        struct syn_out *o, struct otx_result *res,
                        struct otx_delay *dl)
{
    syn_config(p, c);
    if (syn_make(p, o) != 0) {
        fprintf(stderr, "no memory\n");
        exit(1);
    }
    run(c, o->tx, o->ntx, o->rx, o->nrx, c32(p->pair), 0, 64, res, dl);
    return gated(NULL, res);
}

/* The estimate against the true residual over seeds, levels and LOs. */
static void test_accuracy(void)
{
    static const double lo[] = { 31250.0, -31250.0, 15625.0 };
    double worst = 0, worst_g = 0, evm_max = -200;

    for (int s = 0; s < 24; s++) {
        struct syn p;
        struct syn_out o;
        struct otx_config c;
        struct otx_result r;
        struct otx_delay dl;
        unsigned fl;
        double err, gerr;

        syn_defaults(&p);
        p.seed = (uint64_t)s + 1;
        p.lo_hz = lo[s % 3];
        p.craw = (0.05 + 0.04 * s) * cexp(I * (0.3 * s));
        p.pair = -p.craw + 0.01 * cexp(I * (1.7 * s));
        p.delay = 520.0 + 9.37 * s;
        p.n = 512 + 300 * (size_t)s;
        fl = run_syn(&p, &c, &o, &r, &dl);
        err = cabs(cx(r.residual) - o.r);
        gerr = fabs(db20(cabs(cx(r.gain))) - db20(cabs(o.G)));
        CHECK(fl == 0, "seed %d: flags 0x%x", s, fl);
        CHECK(abs(dl.lag - (int)lround(p.delay)) <= 1, "seed %d: lag %d, "
              "delay %.2f", s, dl.lag, p.delay);
        if (err > worst)
            worst = err;
        if (gerr > worst_g)
            worst_g = gerr;
        if (10 * log10(r.evm) > evm_max)
            evm_max = 10 * log10(r.evm);
        NOTE("accuracy seed %2d n %5zu lag %d (%.2f) |r| %.1f dBFS err %.1f "
             "dBFS gain err %.2f dB evm %.1f dB\n", s, p.n, dl.lag, p.delay,
             db20(cabs(o.r)), db20(err), gerr, 10 * log10(r.evm));
        syn_free(&o);
    }
    printf("accuracy: worst residual error %.1f dBFS, gain %.2f dB, EVM up "
           "to %.1f dB (%d taps)\n", db20(worst), worst_g, evm_max, OTX_TAPS);
    CHECK(db20(worst) < -60.0, "residual error %.1f dBFS", db20(worst));
#if OTX_TAPS == 3
    CHECK(worst_g < 0.1, "gain error %.2f dB", worst_g);
#else
    CHECK(worst_g < 1.5, "gain error %.2f dB", worst_g);
#endif
}

/* Every lag of a window, half a sample, a burst that is not there. */
static void test_delay(void)
{
    int bad = 0;

    for (int lag = 449; lag < 1024; lag += 7) {
        struct syn p;
        struct syn_out o;
        struct otx_config c;
        struct otx_result r;
        struct otx_delay dl;

        syn_defaults(&p);
        p.n = 600;
        p.seed = (uint64_t)lag;
        p.delay = lag + ((lag / 7) % 2 ? 0.5 : 0.0);
        run_syn(&p, &c, &o, &r, &dl);
        if (!(dl.lag == lag || (p.delay > lag && dl.lag == lag + 1)) ||
            otx_delay_check(&c, &dl)) {
            bad++;
            fprintf(stderr, "delay %.1f: lag %d peak %.3f\n", p.delay,
                    dl.lag, (double)dl.peak);
        }
        syn_free(&o);
    }
    CHECK(bad == 0, "%d lags not found", bad);
    {
        /* no burst: noise only */
        struct syn p;
        struct syn_out o;
        struct otx_config c;
        struct otx_result r;
        struct otx_delay dl;
        unsigned fl;

        syn_defaults(&p);
        p.n = 1024;
        p.gain_db = -120;
        p.craw = 0;
        fl = run_syn(&p, &c, &o, &r, &dl);
        NOTE("no burst: lag %d peak %.3f, flags 0x%x\n", dl.lag,
             (double)dl.peak, fl);
        /* noise has its peak anywhere: on the edge, or inside the window,
         * where the fit of nothing fails the gates */
        CHECK(fl & (OTX_F_DELAY | OTX_F_EVM | OTX_F_GAIN | OTX_F_SOLVE),
              "no burst, flags 0x%x", fl);
        syn_free(&o);
        /* outside the window */
        syn_defaults(&p);
        p.delay = 1300;
        fl = run_syn(&p, &c, &o, &r, &dl);
        CHECK(fl != 0, "burst after the window, flags 0x%x", fl);
        syn_free(&o);
    }
}

/* Clipped, another station on top, loop gain out of range, too few
 * samples: the gates of the tracker on the numbers of the estimate. */
static void test_gates(void)
{
    struct otx_track_config tc;
    struct syn p;
    struct syn_out o;
    struct otx_config c;
    struct otx_result r;
    struct otx_delay dl;
    unsigned fl;

    otx_track_config_default(&tc);
    tc.gain_max = 10;
    syn_defaults(&p);
    syn_config(&p, &c);
    syn_make(&p, &o);
    for (size_t i = 0; i < o.nrx; i++) {
        o.rx[i].re *= 400;
        o.rx[i].im *= 400;
        if (o.rx[i].re > 1)
            o.rx[i].re = 1;
        if (o.rx[i].re < -1)
            o.rx[i].re = -1;
    }
    run(&c, o.tx, o.ntx, o.rx, o.nrx, c32(p.pair), 0, 64, &r, &dl);
    fl = gated(&tc, &r);
    CHECK((fl & OTX_F_CLIP) && r.peak >= 1, "clipped: flags 0x%x, peak %f",
          fl, (double)r.peak);
    syn_free(&o);

    /* a burst of another station, 10 dB below ours, on top */
    syn_defaults(&p);
    syn_config(&p, &c);
    syn_make(&p, &o);
    {
        uint64_t seed = 99;
        double complex *y = malloc(o.nrx * sizeof(*y));
        double sig = 0;

        for (size_t i = 0; i < o.ntx; i++)
            sig += cabs(cx(o.rx[600 + i])) * cabs(cx(o.rx[600 + i]));
        syn_signal(&seed, y, o.nrx, 0.5, sqrt(sig / (double)o.ntx) * 0.316);
        for (size_t i = 0; i < o.nrx; i++) {
            o.rx[i].re += (otx_real)creal(y[i] * cexp(I * 0.3 * (double)i));
            o.rx[i].im += (otx_real)cimag(y[i] * cexp(I * 0.3 * (double)i));
        }
        free(y);
    }
    run(&c, o.tx, o.ntx, o.rx, o.nrx, c32(p.pair), 0, 64, &r, &dl);
    fl = gated(NULL, &r);
    NOTE("other station: flags 0x%x evm %.1f dB\n", fl, 10 * log10(r.evm));
    CHECK(fl & OTX_F_EVM, "another station: flags 0x%x, EVM %.1f dB", fl,
          10 * log10(r.evm));
    syn_free(&o);

    /* the loop gain outside the absolute range */
    otx_track_config_default(&tc);
    tc.gain_max = (otx_real)pow(10.0, -47.0 / 20.0);
    syn_defaults(&p);
    syn_config(&p, &c);
    syn_make(&p, &o);
    run(&c, o.tx, o.ntx, o.rx, o.nrx, c32(p.pair), 0, 64, &r, &dl);
    fl = gated(&tc, &r);
    CHECK(fl == OTX_F_GAIN, "gain 6 dB above the range: flags 0x%x", fl);
    syn_free(&o);

    /* too few samples */
    syn_defaults(&p);
    p.n = 300;
    syn_config(&p, &c);
    c.skip = 200;
    c.corr_len = 100;
    syn_make(&p, &o);
    run(&c, o.tx, o.ntx, o.rx, o.nrx, c32(p.pair), 0, 64, &r, &dl);
    fl = gated(NULL, &r);
    CHECK((fl & OTX_F_FEW) && r.n_used <= 100 && r.n_used >= 99,
          "few: flags 0x%x n %u", fl, r.n_used);
    syn_free(&o);
    /* no PLL lock */
    syn_defaults(&p);
    syn_config(&p, &c);
    syn_make(&p, &o);
    run(&c, o.tx, o.ntx, o.rx, o.nrx, c32(p.pair), 0, 64, &r, &dl);
    {
        struct otx_track t;
        otx_c32 d = c32(p.pair);

        otx_track_config_default(&tc);
        otx_track_boot(&t, d);
        CHECK(otx_track(&t, &tc, &r, false, &d) == 1 &&
              t.last_flags == OTX_F_PLL, "no PLL lock: 0x%x", t.last_flags);
    }
    syn_free(&o);
}

/* The job (delay search and estimate in slices, rx from lag_min on) gives
 * the bits of the separate calls. */
static void test_job(void)
{
    static const unsigned lags[] = { 1, 16, 1000 };
    static const unsigned samples[] = { 1, 128, 100000 };
    struct syn p;
    struct syn_out o;
    struct otx_config c;
    struct otx_result r0, r;
    struct otx_delay d0;
    struct otx_job j;

    syn_defaults(&p);
    p.n = 2000;
    syn_config(&p, &c);
    c.skip = 40;
    syn_make(&p, &o);
    run(&c, o.tx, o.ntx, o.rx, o.nrx, c32(p.pair), 0, 64, &r0, &d0);
    for (size_t a = 0; a < 3; a++)
        for (size_t b = 0; b < 3; b++) {
            otx_job_begin(&j, &c, c32(p.pair), o.tx, o.ntx,
                          o.rx + c.lag_min, o.nrx - (size_t)c.lag_min);
            while (otx_job_step(&j, lags[a], samples[b], &r))
                ;
            CHECK(r.lag == r0.lag && r.flags == 0 &&
                  cabs(cx(r.residual) - cx(r0.residual)) < 1e-6 &&
                  cabs(cx(r.gain) - cx(r0.gain)) < 1e-9 &&
                  fabs(r.evm - r0.evm) <= 1e-3 * r0.evm,
                  "job, %u lags, %u samples: lag %d (%d), flags 0x%x", lags[a],
                  samples[b], r.lag, r0.lag, r.flags);
        }
    /* a window where the burst is not: the peak on the edge */
    c.lag_min = 900;
    c.lag_max = 1000;
    otx_job_begin(&j, &c, c32(p.pair), o.tx, o.ntx, o.rx + c.lag_min,
                  o.nrx - (size_t)c.lag_min);
    while (otx_job_step(&j, 16, 512, &r))
        ;
    CHECK(gated(NULL, &r) != 0, "burst outside the window: flags 0x%x",
          gated(NULL, &r));
    syn_free(&o);
}

/* The die temperature sensor of the SX1255 on Q: found by its level, the
 * mean over the second half of its samples, wherever the burst lies. */
static void test_mean(void)
{
    otx_c32 rx[3000], m, sd;
    uint64_t seed = 3;
    uint32_t n;

    for (size_t i = 0; i < 3000; i++) {
        bool in = i >= 250 && i < 250 + 2000;

        rx[i].re = (otx_real)(1e-3 * syn_gauss(&seed));
        rx[i].im = (otx_real)((in ? -0.7 : 0.01) + 1e-4 * syn_gauss(&seed));
    }
    n = otx_sensor_mean(rx, 3000, &m, &sd);
    CHECK(n == 1000 && fabs(m.im + 0.7) < 1e-4 && sd.im < 2e-4,
          "mean: n %u, %f sd %f", n, (double)m.im, (double)sd.im);
    /* a short burst late in the window: the same */
    for (size_t i = 0; i < 3000; i++)
        rx[i].im = (otx_real)((i >= 2600 && i < 2900 ? -0.7 : 0.01) +
                              1e-4 * syn_gauss(&seed));
    n = otx_sensor_mean(rx, 3000, &m, &sd);
    CHECK(n == 150 && fabs(m.im + 0.7) < 1e-4, "short burst: n %u", n);
    /* no sensor: nothing */
    for (size_t i = 0; i < 3000; i++)
        rx[i].im = (otx_real)(0.01 + 1e-4 * syn_gauss(&seed));
    CHECK(otx_sensor_mean(rx, 3000, &m, &sd) == 0, "no sensor");
}

/* Pieces of any size and any lag count give the same bits. */
static void test_pieces(void)
{
    static const size_t pieces[] = { 1, 7, 255, 256, 257, 1000 };
    static const unsigned lags[] = { 1, 3, 1000 };
    struct syn p;
    struct syn_out o;
    struct otx_config c;
    struct otx_result r0, r;
    struct otx_delay d0, dl;

    syn_defaults(&p);
    p.n = 3000;
    syn_config(&p, &c);
    c.skip = 37;
    c.n_max = 2500;
    syn_make(&p, &o);
    run(&c, o.tx, o.ntx, o.rx, o.nrx, c32(p.pair), 0, 64, &r0, &d0);
    CHECK(r0.n_used == 2500, "n_max: %u", r0.n_used);
    for (size_t i = 0; i < sizeof(pieces) / sizeof(pieces[0]); i++)
        for (size_t j = 0; j < sizeof(lags) / sizeof(lags[0]); j++) {
            run(&c, o.tx, o.ntx, o.rx, o.nrx, c32(p.pair), pieces[i], lags[j],
                &r, &dl);
            CHECK(dl.lag == d0.lag && dl.peak == d0.peak &&
                  !memcmp(&r, &r0, sizeof(r)), "pieces of %zu, %u lags: "
                  "another result", pieces[i], lags[j]);
        }
    syn_free(&o);
}

/* The float build against the double build of the same source: residual
 * to -70 dBFS, EVM to 0.5 dB, 256 to 250 000 samples, pairs to 0.95. */
static void test_precision(void)
{
    static const size_t ns[] = { 256, 1000, 4096, 30000, 250000 };
    static const double pm[] = { 0.0, 0.3, 0.7, 0.95 };
    double worst = 0, worst_evm = 0;

    for (size_t a = 0; a < sizeof(ns) / sizeof(ns[0]); a++)
        for (size_t b = 0; b < sizeof(pm) / sizeof(pm[0]); b++) {
            struct syn p;
            struct syn_out o;
            struct otx_config c;
            struct otx_result r;
            struct otx_delay dl;
            struct otxd_in in;
            struct otxd_out out;
            double err, ee;

            syn_defaults(&p);
            p.n = ns[a];
            p.seed = 1000 + a * 10 + b;
            p.craw = pm[b] * cexp(I * (0.5 + (double)b));
            p.pair = -p.craw * 0.999;
            p.rms = 0.25 * (1.0 - pm[b] * 0.5);
            run_syn(&p, &c, &o, &r, &dl);
            memset(&in, 0, sizeof(in));
            in.tx = (const float *)o.tx;
            in.rx = (const float *)o.rx;
            in.n = o.ntx;
            in.lag = (uint32_t)dl.lag;
            in.rot[0] = c.rot.re;
            in.rot[1] = c.rot.im;
            in.pair[0] = (float)creal(p.pair);
            in.pair[1] = (float)cimag(p.pair);
            in.n_max = c.n_max;
            otxd_run(&in, &out);
            err = cabs(cx(r.residual) - (out.residual[0] + I * out.residual[1]));
            ee = fabs(10 * log10(r.evm) - 10 * log10(out.evm));
            NOTE("precision n %6zu pair %.2f: residual %.1f dBFS, float - "
                 "double %.1f dBFS, EVM %.2f dB (diff %.3f dB)\n", ns[a],
                 pm[b], db20(cabs(o.r)), db20(err), 10 * log10(out.evm), ee);
            if (err > worst)
                worst = err;
            if (ee > worst_evm)
                worst_evm = ee;
            syn_free(&o);
        }
    printf("precision: float - double at most %.1f dBFS, EVM %.3f dB\n",
           db20(worst), worst_evm);
    CHECK(db20(worst) < -70, "float - double %.1f dBFS", db20(worst));
    CHECK(worst_evm < 0.5, "EVM float - double %.2f dB", worst_evm);
}

/* One observed burst of the simulated loop: the transmitter has the raw
 * leak craw (and the PA off bias in BOOT), the pair d. */
static int observe(struct syn *p, double complex craw, otx_c32 d,
                   struct otx_result *r)
{
    struct syn_out o;
    struct otx_config c;
    struct otx_delay dl;
    unsigned fl;

    p->craw = craw;
    p->pair = cx(d);
    p->seed++;
    fl = run_syn(p, &c, &o, r, &dl);
    syn_free(&o);
    return (int)fl;
}

/* The tracker in a loop: a raw leak that drifts by drift_db of its size
 * with a time constant of a quarter of the run, a bootstrap with the PA
 * off that is biased by 1 %, then every burst in CONVERGE and every 10th
 * in TRACK. */
static void loop_sim(double c0, double drift_db, int bursts, double *med,
                     int *reboots, double *excursion, double *first)
{
    struct otx_track_config tc;
    struct otx_track t;
    struct syn p;
    struct otx_result r;
    otx_c32 d = { 0, 0 };
    double *res = calloc((size_t)bursts, sizeof(double));
    double complex craw0 = c0 * cexp(I * 1.0), mu, nu;
    int nres = 0;

    otx_track_config_default(&tc);
    syn_defaults(&p);
    p.n = 1024;
    *reboots = 0;
    *excursion = 0;
    *first = NAN;
    syn_munu(&p, &mu, &nu);
    memset(&t, 0, sizeof(t));
    for (int b = 0; b < bursts; b++) {
        double f = 1.0 - exp(-(double)b / (bursts / 4.0));
        double complex craw = craw0 * (1.0 + (pow(10.0, drift_db / 20.0) - 1.0)
                                           * f * cexp(I * (2.0 + (double)b /
                                                                 bursts)));
        double air;
        bool obs;
        int rc;

        if (t.state == OTX_NONE) {
            /* bootstrap: PA off, its leak 1 % away, boot_shots bursts */
            otx_track_boot(&t, d);
            do {
                observe(&p, craw + 0.01 * c0 * cexp(I * 0.4), d, &r);
                rc = otx_track(&t, &tc, &r, true, &d);
            } while (rc == 3);
            if (b > 0)
                (*reboots)++;
            if (rc != 0)
                continue;
        }
        /* the carrier of the burst on the air, in the units of r */
        air = cabs((craw + mu * cx(d) + nu * conj(cx(d))) / mu);
        if (b >= bursts / 2)
            res[nres++] = air;
        if (b == 0)
            *first = air;
        obs = t.state == OTX_CONVERGE || b % 10 == 0;
        if (!obs)
            continue;
        observe(&p, craw, d, &r);
        otx_track(&t, &tc, &r, true, &d);
        if (t.state == OTX_TRACK && cabs(cx(d) - cx(t.anchor)) > *excursion)
            *excursion = cabs(cx(d) - cx(t.anchor));
    }
    for (int i = 0; i < nres; i++)
        for (int j = i + 1; j < nres; j++)
            if (res[j] < res[i]) {
                double x = res[i];

                res[i] = res[j];
                res[j] = x;
            }
    *med = nres ? res[nres / 2] : NAN;
    free(res);
}

/* The tracker follows a slow drift; k_min sets how slow (see
 * test_track_noise()): a ramp of rho per observation leaves rho / k_min. */
static void test_tracker(void)
{
    double med, exc, first;
    int reboots;

    /* a leak of -42 dBFS that grows by 3 dB */
    loop_sim(0.008, 3.0, 4000, &med, &reboots, &exc, &first);
    printf("tracker, drifting leak: residual median %.1f dBFS, first "
           "burst %.1f dBFS, %d bootstraps again, excursion %.4f\n",
           db20(med), db20(first), reboots, exc);
    CHECK(db20(med) < -55, "median %.1f dBFS", db20(med));
    CHECK(reboots == 0, "%d bootstraps", reboots);
    /* the LinHT at 50 mW: a leak near full scale that drifts by 0.05 dB */
    loop_sim(0.9, 0.05, 4000, &med, &reboots, &exc, &first);
    printf("tracker, leak 0.9: residual median %.1f dBFS, first burst "
           "%.1f dBFS, %d bootstraps again, excursion %.4f\n", db20(med),
           db20(first), reboots, exc);
    CHECK(db20(med) < -50, "median %.1f dBFS", db20(med));
    CHECK(db20(first) < -36, "first burst %.1f dBFS", db20(first));
    CHECK(reboots == 0 && exc <= 0.05, "%d bootstraps, excursion %.4f",
          reboots, exc);
    /* a drift of 1 dB of a leak of 0.9 is 0.1: beyond the bound */
    loop_sim(0.9, 1.0, 4000, &med, &reboots, &exc, &first);
    printf("tracker, leak 0.9 drifting 1 dB: residual median %.1f dBFS, "
           "%d bootstraps again, excursion %.4f\n", db20(med), reboots, exc);
    CHECK(reboots >= 1 && exc <= 0.05, "bound: %d bootstraps, excursion %.4f",
          reboots, exc);
}

/* The state machine of the tracker on made-up results. */
static void test_states(void)
{
    struct otx_track_config tc;
    struct otx_track t;
    struct otx_result r;
    otx_c32 d = { 0.5f, 0 }, z = { 0, 0 };
    int rc;

    otx_track_config_default(&tc);
    tc.boot_shots = 1;
    memset(&r, 0, sizeof(r));
    memset(&t, 0, sizeof(t));
    r.gain.re = 0.01f;
    r.n_used = 1000;
    CHECK(otx_track(&t, &tc, &r, true, &d) == 2 && d.re == 0,
          "NONE: bootstrap");
    otx_track_boot(&t, z);
    r.residual.re = 0.8f;
    r.evm = 0.1f;
    CHECK(otx_track(&t, &tc, &r, true, &d) == 1 && t.state == OTX_BOOT &&
          t.last_flags == OTX_F_EVM, "BOOT: a bad result is rejected");
    r.evm = 0.001f;
    CHECK(otx_track(&t, &tc, &r, false, &d) == 1, "BOOT: no PLL lock");
    rc = otx_track(&t, &tc, &r, true, &d);
    CHECK(rc == 0 && t.state == OTX_CONVERGE && fabsf(d.re + 0.8f) < 1e-6f,
          "BOOT: k = 1 (rc %d, %f)", rc, (double)d.re);
    /* CONVERGE: the first result with k = 1, limited to step_max */
    r.residual.re = 0.2f;
    rc = otx_track(&t, &tc, &r, true, &d);
    CHECK(rc == 0 && fabsf(d.re + 0.85f) < 1e-6f, "CONVERGE: step limited "
          "to 0.05 (%f)", (double)d.re);
    /* then k = 1/2, 1/3, ...: the mean of the estimates of the pair */
    r.residual.re = 0.01f;
    otx_track(&t, &tc, &r, true, &d);
    CHECK(fabsf(d.re + 0.855f) < 1e-6f, "k = 1/2 (%f)", (double)d.re);
    r.residual.re = 0.003f;
    otx_track(&t, &tc, &r, true, &d);
    CHECK(fabsf(d.re + 0.856f) < 1e-6f, "k = 1/3 (%f)", (double)d.re);
    /* the absolute gain window, whatever the gain before */
    r.gain.re = 0.5f;
    CHECK(otx_track(&t, &tc, &r, true, &d) == 1 &&
          t.last_flags == OTX_F_GAIN, "gain above the window");
    r.gain.re = 0.02f;
    r.residual.re = 0;
    while (t.state == OTX_CONVERGE)
        CHECK(otx_track(&t, &tc, &r, true, &d) == 0, "CONVERGE");
    CHECK(t.used == tc.conv_n, "TRACK after %u results (%u)", tc.conv_n,
          t.used);
    /* TRACK: a step of k_min at the latest */
    for (int i = 0; i < 600; i++)
        otx_track(&t, &tc, &r, true, &d);
    {
        float before = d.re;

        r.residual.re = 0.01f;
        otx_track(&t, &tc, &r, true, &d);
        CHECK(fabsf(d.re - before + 0.01f * (float)tc.k_min) < 1e-7f,
              "TRACK: k_min (%g)", (double)(before - d.re));
    }
    /* a residual that pushes the pair out of the bound: NONE, the anchor
     * is the seed */
    r.residual.re = 1.0f;
    for (rc = 0; rc == 0;)
        rc = otx_track(&t, &tc, &r, true, &d);
    CHECK(rc == 2 && t.state == OTX_NONE &&
          fabsf(d.re - t.anchor.re) < 1 && fabsf(d.re + 0.856f) < 1e-3f,
          "TRACK: the bound (rc %d, seed %f)", rc, (double)d.re);
    /* rejects_max rejects in a row: NONE with the pair as the seed */
    otx_track_boot(&t, d);
    r.residual.re = 0.001f;
    otx_track(&t, &tc, &r, true, &d);
    r.evm = 1;
    for (int i = 0; i < tc.rejects_max - 1; i++)
        CHECK(otx_track(&t, &tc, &r, true, &d) == 1, "reject %d", i);
    CHECK(otx_track(&t, &tc, &r, true, &d) == 2 && t.state == OTX_NONE &&
          fabsf(d.re + 0.857f) < 1e-3f, "8 rejects: bootstrap (%f)",
          (double)d.re);
    /* CONVERGE stays within conv_bound of the pair of the bootstrap: a
     * biased observation that pushes the pair away gives NONE with that
     * pair as the seed */
    {
        int moves = 0;

        r.evm = 0.001f;
        r.residual.re = 0.5f;
        otx_track_boot(&t, z);
        CHECK(otx_track(&t, &tc, &r, true, &d) == 0 && t.state == OTX_CONVERGE &&
              fabsf(d.re + 0.5f) < 1e-6f, "bootstrap at -0.5 (%f)", (double)d.re);
        /* steps of 0.04, 0.02, 0.013, 0.01, 0.008, 0.0067 (0.098 away),
         * and the seventh of 0.0057 would leave 0.1 */
        r.residual.re = 0.04f;
        while ((rc = otx_track(&t, &tc, &r, true, &d)) == 0)
            moves++;
        CHECK(rc == 2 && t.state == OTX_NONE && fabsf(d.re + 0.5f) < 1e-6f &&
              moves == 6, "CONVERGE: the bound (rc %d, %d moves, seed %f)", rc,
              moves, (double)d.re);
    }
    /* the pair may not leave pair_max */
    otx_track_boot(&t, z);
    r.evm = 0.001f;
    r.residual.re = 1.2f;
    CHECK(otx_track(&t, &tc, &r, true, &d) == 1 &&
          (t.last_flags & OTX_F_RANGE), "pair larger than pair_max");
    /* the clip level and the samples */
    r.residual.re = 0.1f;
    r.peak = 0.99f;
    CHECK(otx_track(&t, &tc, &r, true, &d) == 1 &&
          t.last_flags == OTX_F_CLIP, "clipped");
    r.peak = 0.1f;
    r.n_used = 100;
    CHECK(otx_track(&t, &tc, &r, true, &d) == 1 &&
          t.last_flags == OTX_F_FEW, "few samples");
    r.n_used = 1000;

    /* eight shots: the first with k = 1, the others averaged */
    tc.boot_shots = 8;
    otx_track_boot(&t, z);
    r.gain.re = 0.01f;
    r.residual.re = 0.8f;
    r.residual.im = 0;
    rc = otx_track(&t, &tc, &r, true, &d);
    CHECK(rc == 3 && t.state == OTX_BOOT && fabsf(d.re + 0.8f) < 1e-6f,
          "shot 1: provisional pair (rc %d, %f)", rc, (double)d.re);
    r.residual.re = 0.01f;
    for (int i = 2; i <= 4; i++)
        CHECK(otx_track(&t, &tc, &r, true, &d) == 3 &&
              fabsf(d.re + 0.8f) < 1e-6f, "shot %d: pair stays", i);
    /* a spoiled shot starts again from the seed */
    r.evm = 1;
    CHECK(otx_track(&t, &tc, &r, true, &d) == 1 && t.state == OTX_BOOT &&
          t.shots == 0 && d.re == 0, "spoiled shot: again from the seed");
    r.evm = 0.001f;
    r.residual.re = 0.8f;
    CHECK(otx_track(&t, &tc, &r, true, &d) == 3, "shot 1 again");
    for (int i = 2; i <= 7; i++) {
        r.residual.re = i % 2 ? 0.012f : 0.008f;
        r.residual.im = i % 2 ? 0.002f : -0.002f;
        CHECK(otx_track(&t, &tc, &r, true, &d) == 3, "shot %d", i);
    }
    r.residual.re = 0.010f;
    r.residual.im = 0;
    rc = otx_track(&t, &tc, &r, true, &d);
    CHECK(rc == 0 && t.state == OTX_CONVERGE && fabsf(d.re + 0.81f) < 2e-4f &&
          fabsf(d.im) < 1e-6f, "shot 8: the mean of shots 2..8 (rc %d, "
          "%f%+fj)", rc, (double)d.re, (double)d.im);

    /* a seed that spoils every shot: the bootstrap goes on from 0 after
     * rejects_max of them in a row */
    {
        const otx_c32 seed = { 0.6f, -0.3f };

        otx_track_boot(&t, seed);
        r.evm = 1;
        for (int i = 0; i < tc.rejects_max - 1; i++)
            CHECK(otx_track(&t, &tc, &r, true, &d) == 1 &&
                  d.re == seed.re && d.im == seed.im,
                  "bad seed: reject %d from the seed", i);
        CHECK(otx_track(&t, &tc, &r, true, &d) == 1 && t.state == OTX_BOOT &&
              d.re == 0 && d.im == 0 && t.start.re == 0 && t.rejects == 0,
              "bad seed: from 0 after %u rejects (%f%+fj)", tc.rejects_max,
              (double)d.re, (double)d.im);
        r.evm = 0.001f;
        r.residual.re = 0.8f;
        CHECK(otx_track(&t, &tc, &r, true, &d) == 3 && fabsf(d.re + 0.8f) < 1e-6f,
              "bad seed: shot 1 from 0 (%f)", (double)d.re);
    }
}

/* The noise of the pair in TRACK. One estimate of the residual scatters
 * by sigma (the residual of a converged pair was -40 to -50 dBFS per
 * observed burst on a LinHT at level 2, so sigma is about -44 dBFS).
 * With k the pair scatters by sigma sqrt(k / (2 - k)): k = 0.5 gave
 * -49 dBFS, the jitter of 0.005 seen on the unit; k_min = 1/32 gives
 * sigma - 18 dB, about -62 dBFS. A smaller k_min is quieter on a fixed
 * leak, but the leak drifts while the PA warms up: with two LinHT on a
 * cable k_min = 1/256 left the residual on one side for ten minutes
 * and the carrier at the peer at -41 to -61 dBFS, 1/32 at -48 to -61. */
static void test_track_noise(void)
{
    struct otx_track_config tc;
    struct otx_track t;
    struct otx_result r;
    const double sigma = 0.0063;          /* -44 dBFS */
    const double complex target = 0.5 * cexp(I * 0.3);
    otx_c32 d = { 0, 0 };
    uint64_t seed = 21;
    double e2 = 0;
    int n = 0;

    otx_track_config_default(&tc);
    otx_track_boot(&t, d);
    memset(&r, 0, sizeof(r));
    r.gain.re = 0.01f;
    r.n_used = 1000;
    r.evm = 0.001f;
    for (int i = 0; i < 6000; i++) {
        double complex est = cx(d) - target + sigma * (syn_gauss(&seed) + I *
                             syn_gauss(&seed)) / sqrt(2.0);

        r.residual = c32(est);
        if (t.state == OTX_BOOT && t.shots == 0)
            r.residual = c32(cx(d) - target);   /* a clean bootstrap */
        otx_track(&t, &tc, &r, true, &d);
        if (i >= 2000) {
            e2 += pow(cabs(cx(d) - target), 2);
            n++;
        }
    }
    printf("tracker: estimates scattered by %.1f dBFS leave the pair "
           "%.1f dBFS rms off in TRACK\n", db20(sigma), db20(sqrt(e2 / n)));
    CHECK(db20(sqrt(e2 / n)) < -60.0, "pair noise %.1f dBFS",
          db20(sqrt(e2 / n)));
}

/* Why eight shots: a residual that one estimate gets wrong in proportion
 * to its size (the loop gain of a fractional delay, the phase of G, 1.2 %
 * scatter and 1.5 % bias as the bootstraps of two LinHT Rev C against the
 * tracked pair) and a small additive noise. One shot from the zero pair
 * leaves the proportional error of the whole leak; the shots 2..8 see only
 * the residual of the first. */
static double boot_model(int shots, uint64_t *seed)
{
    struct otx_track_config tc;
    struct otx_track t;
    struct otx_result r;
    otx_c32 d = { 0, 0 };
    double complex c = 0.9 * cexp(I * 1.1);
    double complex bias = 0.015 * cexp(I * -0.7);
    int rc;

    otx_track_config_default(&tc);
    tc.boot_shots = (uint8_t)shots;
    otx_track_boot(&t, d);
    memset(&r, 0, sizeof(r));
    r.gain.re = 0.006f;
    r.n_used = 1000;
    do {
        double complex e = bias + 0.012 * (syn_gauss(seed) + I *
                                           syn_gauss(seed)) / sqrt(2.0);
        double complex n = 0.003 * (syn_gauss(seed) + I * syn_gauss(seed)) /
                           sqrt(2.0);
        double complex est = (c + cx(d)) * (1.0 + e) + n;

        r.residual.re = (otx_real)creal(est);
        r.residual.im = (otx_real)cimag(est);
        rc = otx_track(&t, &tc, &r, true, &d);
    } while (rc == 3);
    return cabs(c + cx(d));
}

static void test_boot_shots(void)
{
    uint64_t seed = 11;
    double e1 = 0, e8 = 0, w8 = 0;
    const int runs = 400;

    for (int i = 0; i < runs; i++) {
        double a = boot_model(1, &seed), b = boot_model(8, &seed);

        e1 += a * a;
        e8 += b * b;
        if (b > w8)
            w8 = b;
    }
    e1 = sqrt(e1 / runs);
    e8 = sqrt(e8 / runs);
    printf("bootstrap, proportional error 1.2 %% + 1.5 %% bias: one shot "
           "%.1f dBFS rms, eight shots %.1f dBFS rms (worst %.1f)\n",
           db20(e1), db20(e8), db20(w8));
    CHECK(db20(e1) > -38 && db20(e8) < -50 && db20(w8) < -45,
          "one shot %.1f, eight %.1f, worst %.1f dBFS", db20(e1), db20(e8),
          db20(w8));
}

/* ------------------------------------------- vectors of the numpy model */

static otx_c32 *load_cf32(const char *dir, const char *name, size_t *n)
{
    char path[600];
    FILE *f;
    long sz;
    otx_c32 *b;

    snprintf(path, sizeof(path), "%s/%s", dir, name);
    f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc((size_t)sz);
    *n = (size_t)sz / 8;
    if (!b || fread(b, 8, *n, f) != *n) {
        free(b);
        b = NULL;
    }
    fclose(f);
    return b;
}

/* vectors/NAME.txt: "key value..." lines; py_* is the estimate of the
 * numpy model, true_* what the burst was made with. */
static void test_vectors(const char *dir)
{
    char path[600], line[256], name[64];
    FILE *list;

    snprintf(path, sizeof(path), "%s/LIST", dir);
    list = fopen(path, "r");
    CHECK(list != NULL, "%s missing", path);
    if (!list)
        return;
    while (fscanf(list, "%63s", name) == 1) {
        double fs = 0, lo = 0, pair[2] = { 0 }, tr[2] = { 0 }, py[2] = { 0 };
        double pyg = 0, pyevm = 0;
        int lag = -1, pylag = -1;
        size_t ntx, nrx;
        otx_c32 *tx, *rx;
        struct otx_config c;
        struct otx_result r;
        struct otx_delay dl;
        struct syn p;
        FILE *f;

        snprintf(path, sizeof(path), "%s/%s.txt", dir, name);
        f = fopen(path, "r");
        CHECK(f != NULL, "%s missing", path);
        if (!f)
            continue;
        while (fgets(line, sizeof(line), f)) {
            sscanf(line, "fs %lf", &fs);
            sscanf(line, "lo_hz %lf", &lo);
            sscanf(line, "pair %lf %lf", &pair[0], &pair[1]);
            sscanf(line, "true_residual %lf %lf", &tr[0], &tr[1]);
            sscanf(line, "py_residual %lf %lf", &py[0], &py[1]);
            sscanf(line, "py_gain_db %lf", &pyg);
            sscanf(line, "py_evm_db %lf", &pyevm);
            sscanf(line, "py_lag %d", &pylag);
            sscanf(line, "true_lag %d", &lag);
        }
        fclose(f);
        snprintf(path, sizeof(path), "%s.tx.cf32", name);
        tx = load_cf32(dir, path, &ntx);
        snprintf(path, sizeof(path), "%s.rx.cf32", name);
        rx = load_cf32(dir, path, &nrx);
        CHECK(tx && rx, "%s: samples missing", name);
        if (tx && rx) {
            double complex mine, truth = tr[0] + I * tr[1],
                                 ref = py[0] + I * py[1];

            syn_defaults(&p);
            p.fs = fs;
            p.lo_hz = lo;
            syn_config(&p, &c);
            run(&c, tx, ntx, rx, nrx, c32(pair[0] + I * pair[1]), 0, 64, &r,
                &dl);
            mine = cx(r.residual);
            printf("vector %s: lag %d (python %d), residual %.1f dBFS, C - "
                   "python %.1f dBFS, C - true %.1f dBFS, python - true "
                   "%.1f dBFS, gain %.2f dB (python %.2f), EVM %.1f dB "
                   "(python %.1f)\n", name, r.lag, pylag, db20(cabs(truth)),
                   db20(cabs(mine - ref)), db20(cabs(mine - truth)),
                   db20(cabs(ref - truth)), db20(cabs(cx(r.gain))), pyg,
                   10 * log10(r.evm), pyevm);
            CHECK(r.flags == 0, "%s: flags 0x%x", name, r.flags);
            CHECK(r.lag == pylag, "%s: lag %d, python %d", name, r.lag, pylag);
            CHECK(db20(cabs(mine - ref)) < -60, "%s: C - python %.1f dBFS",
                  name, db20(cabs(mine - ref)));
            CHECK(fabs(db20(cabs(cx(r.gain))) - pyg) < 1.5, "%s: gain", name);
        }
        free(tx);
        free(rx);
    }
    fclose(list);
}

int main(int argc, char **argv)
{
    const char *vec = NULL;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v"))
            verbose = 1;
        else
            vec = argv[i];
    }
    test_states();
    test_track_noise();
    test_accuracy();
    test_delay();
    test_gates();
    test_job();
    test_mean();
    test_pieces();
    test_precision();
    test_tracker();
    test_boot_shots();
    if (vec)
        test_vectors(vec);
    if (failures) {
        printf("%d failures\n", failures);
        return 1;
    }
    printf("PASS (%d taps)\n", OTX_TAPS);
    return 0;
}
