/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Stage txcond of the front end (fart/fe.h) against a reference
 * transmit conversion in this file, with its scaling and limiting in
 * double: bursts
 * of random samples with peaks above full scale, every interpolation
 * factor, both signs of Q, low and full level, in pieces of any length,
 * and the tail of the filter at the end of a burst. The stage scales in
 * float, so a value may differ from the reference by the rounding of a
 * float near 2^31: less than 2^-23 of full scale.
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
#define TOL 256.0      /* 2^-23 of full scale */

/* ---- the reference: tx_convert(), fir_unity() and burst_end() ---- */
struct ref {
    unsigned D;
    double level;
    bool conj;
    fart_fir_interp_t *ip;
    fart_cf32_t *up;
};

static void ref_init(struct ref *r, unsigned D, double level, bool conj,
                     size_t max_in)
{
    r->D = D;
    r->level = level;
    r->conj = conj;
    r->ip = NULL;
    r->up = malloc(max_in * D * sizeof(fart_cf32_t));
    if (D > 1) {
        fart_cf32_t y[8];
        r->ip = fart_fir_interp_create(D, FIR_M, FIR_AS);
        for (unsigned i = 0; i < 4 * FIR_M + 4; i++)
            fart_fir_interp_execute(r->ip, 1.0f, y);
        fart_fir_interp_set_scale(r->ip, 1.0f / crealf(y[0]));
        fart_fir_interp_reset(r->ip);
    }
}

static size_t ref_convert(struct ref *r, const fart_cf32_t *x, size_t n,
                          int32_t *out)
{
    const double fs = 2147483647.0 * r->level;
    size_t frames = n * r->D;
    if (r->ip) {
        fart_fir_interp_execute_block(r->ip, x, n, r->up);
        x = r->up;
    }
    for (size_t i = 0; i < frames; i++) {
        double re = fs * crealf(x[i]);
        double im = fs * cimagf(x[i]);
        if (r->conj)
            im = -im;
        if (re > 2147483647.0) re = 2147483647.0;
        if (re < -2147483647.0) re = -2147483647.0;
        if (im > 2147483647.0) im = 2147483647.0;
        if (im < -2147483647.0) im = -2147483647.0;
        out[2 * i] = (int32_t)lrint(re);
        out[2 * i + 1] = (int32_t)lrint(im);
    }
    return frames;
}

static size_t ref_end(struct ref *r, int32_t *out)
{
    fart_cf32_t z[2 * FIR_M];
    if (!r->ip)
        return 0;
    memset(z, 0, sizeof(z));
    return ref_convert(r, z, 2 * FIR_M, out);
}

static void ref_free(struct ref *r)
{
    if (r->ip)
        fart_fir_interp_destroy(r->ip);
    free(r->up);
}

/* ---- the test ---- */
static uint64_t rng = 0x1234;
static double urand(void)
{
    rng = rng * 6364136223846793005ull + 1442695040888963407ull;
    return (double)(rng >> 11) / 9007199254740992.0;
}

static double max_diff;

static void compare(const int32_t *a, const int32_t *b, size_t frames,
                    const char *what)
{
    for (size_t i = 0; i < 2 * frames; i++) {
        double d = fabs((double)a[i] - (double)b[i]);
        if (d > max_diff)
            max_diff = d;
        if (d > TOL) {
            CHECK(0, "%s: value %zu: %d against %d", what, i, (int)a[i],
                  (int)b[i]);
            return;
        }
    }
}

static void run(unsigned D, float level, bool conj)
{
    const size_t max_in = 1024, n = 5000;
    struct fart_fe_txcond_config cfg = {
        .interp = D, .fir_m = FIR_M, .fir_as = FIR_AS, .max_in = max_in,
        .level = level, .conj = conj,
    };
    size_t sz = fart_fe_txcond_mem_size(&cfg);
    CHECK(sz > 0, "mem size D %u", D);
    void *mem = malloc(sz);
    fart_fe_txcond_t *c = fart_fe_txcond_init(mem, sz, &cfg);
    CHECK(c != NULL, "init D %u", D);
    CHECK(fart_fe_txcond_init(mem, sz - 1, &cfg) == NULL, "short block");
    struct ref r;
    ref_init(&r, D, level, conj, max_in);
    fart_cf32_t *x = malloc(n * sizeof(*x));
    int32_t *a = malloc(2 * max_in * D * sizeof(int32_t));
    int32_t *b = malloc(2 * max_in * D * sizeof(int32_t));
    char what[64];
    snprintf(what, sizeof(what), "D %u level %.2f conj %d", D, level, conj);
    for (int burst = 0; burst < 3; burst++) {
        for (size_t i = 0; i < n; i++) {
            /* a few peaks above full scale, which the limiter takes */
            double amp = urand() < 0.01 ? 1.3 : 0.7;
            x[i] = (float)(amp * (2 * urand() - 1)) +
                   I * (float)(amp * (2 * urand() - 1));
        }
        fart_fe_txcond_start(c);
        if (r.ip)
            fart_fir_interp_reset(r.ip);
        for (size_t done = 0; done < n;) {
            size_t m = 1 + (size_t)(urand() * (double)max_in);
            if (m > n - done)
                m = n - done;
            size_t fa = fart_fe_txcond_run(c, x + done, m, a);
            size_t fb = ref_convert(&r, x + done, m, b);
            CHECK(fa == m * D && fa == fb, "%s: frames %zu", what, fa);
            compare(a, b, fa, what);
            done += m;
        }
        size_t fa = fart_fe_txcond_end(c, a);
        size_t fb = ref_end(&r, b);
        CHECK(fa == fb, "%s: tail %zu against %zu", what, fa, fb);
        compare(a, b, fa, what);
    }
    free(x);
    free(a);
    free(b);
    free(mem);
    ref_free(&r);
}

int main(void)
{
    static const unsigned Ds[] = { 1, 2, 4, 8 };
    for (unsigned k = 0; k < 4; k++) {
        run(Ds[k], 0.5f, false);
        run(Ds[k], 1.0f, true);
        run(Ds[k], 0.03f, false);
    }
    struct fart_fe_txcond_config bad = { .interp = 3, .fir_m = FIR_M,
                                         .fir_as = FIR_AS, .max_in = 64,
                                         .level = 0.5f };
    CHECK(fart_fe_txcond_mem_size(&bad) == 0, "interp 3");
    bad.interp = 2;
    bad.level = 0;
    CHECK(fart_fe_txcond_mem_size(&bad) == 0, "level 0");
    bad.level = 0.5f;
    bad.max_in = FIR_M;
    CHECK(fart_fe_txcond_mem_size(&bad) == 0, "max_in < 2 fir_m");
    printf("txcond against the reference: largest difference %.0f of 2^31\n",
           max_diff);
    if (failures)
        fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
