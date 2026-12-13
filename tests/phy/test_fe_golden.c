/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Golden event streams of the linear receiver front end (lfe.c): fixed
 * synthetic recordings go through the front end in blocks of 64 samples,
 * as on the M33, and each case gives the number of its events and a hash
 * of their records (fart_fe_proto_encode() and the data). The hashes are
 * in data/fe_golden.txt. A change of the front end that must not change
 * any bit of its output (a faster loop, a table instead of a call) keeps
 * the file. A change within rounding writes it anew in the same commit,
 * and its commit message gives the differences:
 *
 *   test_fe_golden data/fe_golden.txt              check
 *   test_fe_golden data/fe_golden.txt --write      write the file anew
 *   test_fe_golden data/fe_golden.txt --dump DIR   also DIR/<case>.fev
 *
 * The .fev files are the record stream of fart/fe_proto.h, as fart-fe and
 * fart-m33 write it, for a comparison of two builds outside this test.
 *
 * The front end and the recordings call libm, whose last bits differ
 * between versions of the C library (glibc 2.39 and 2.43 give other
 * events). The file therefore starts with a fingerprint of the libm
 * functions in use, and on a machine with another one the test is
 * skipped (exit 77, which ctest shows as skipped). The file is made in
 * the container of the CI (ubuntu:26.04).
 *
 * Every case runs with the warm start of the header training off
 * (fart_fe_set_warm_start()), as the front end was before it, and the
 * cases of the 25 kHz profiles also with it on (the default), as
 * "<case>/warm".
 *
 * The cases: per profile a clean channel, the edge of the payload, the
 * edge of the header (pi/2-BPSK at 3 dB, most headers with a few wrong
 * decisions), two paths with a carrier offset and a fractional delay, the
 * carrier cancellation on, other equaliser sizes, a capture, and headers
 * with wrong symbols at chosen places (1, 2, 3 and 9 of them, the first
 * and the last header symbol among them, also with the largest
 * equaliser), made by turning those symbols over in the transmitted
 * waveform, so that the decisions of pass 2 of the header training are
 * wrong at known places.
 */
#include <stdlib.h>
#include <string.h>

#include "phy_test_util.h"
#include "fart/fe.h"
#include "fart/fe_proto.h"
#include "fe/lburst.h"

#define BLOCK 64u

enum kind { CLEAN, EDGE, HDR_EDGE, PATHS, FLIP };

struct gcase {
    const char *name;
    unsigned profile;
    enum kind kind;
    double es_db;          /* Es/N0 of the bursts */
    unsigned nb;           /* bursts */
    bool cc;               /* carrier cancellation */
    unsigned ff, fb;       /* equaliser; 0 = default */
    float capture_db;      /* a stronger burst inside the first one */
    unsigned flip[9];      /* FLIP: header symbols turned over */
    unsigned nflip;
};

static const struct gcase cases[] = {
    { "p2-clean", 2, CLEAN, 30, 4, false, 0, 0, 0, {0}, 0 },
    { "p2-edge", 2, EDGE, 4.5, 8, false, 0, 0, 0, {0}, 0 },
    { "p2-hdredge", 2, HDR_EDGE, 3, 12, false, 0, 0, 0, {0}, 0 },
    { "p2-paths", 2, PATHS, 18, 4, false, 0, 0, 0, {0}, 0 },
    { "p2-cc", 2, PATHS, 18, 4, true, 0, 0, 0, {0}, 0 },
    { "p3-clean", 3, CLEAN, 30, 4, true, 0, 0, 0, {0}, 0 },
    { "p3-edge", 3, EDGE, 7, 8, true, 0, 0, 0, {0}, 0 },
    { "p3-capture", 3, CLEAN, 25, 2, false, 0, 0, 3.0f, {0}, 0 },
    { "p4-clean", 4, CLEAN, 30, 4, false, 0, 0, 0, {0}, 0 },
    { "p4-edge", 4, EDGE, 10, 8, true, 0, 0, 0, {0}, 0 },
    { "p4-paths", 4, PATHS, 22, 4, true, 0, 0, 0, {0}, 0 },
    { "p5-clean", 5, CLEAN, 30, 4, true, 0, 0, 0, {0}, 0 },
    { "p5-edge", 5, EDGE, 15.5, 8, false, 0, 0, 0, {0}, 0 },
    { "p6-clean", 6, CLEAN, 35, 4, false, 0, 0, 0, {0}, 0 },
    { "p6-edge", 6, EDGE, 21, 8, true, 0, 0, 0, {0}, 0 },
    { "p6-paths", 6, PATHS, 30, 4, false, 0, 0, 0, {0}, 0 },
    { "p8-edge", 8, EDGE, 4.5, 6, true, 0, 0, 0, {0}, 0 },
    { "p11-paths", 11, PATHS, 24, 4, false, 0, 0, 0, {0}, 0 },
    { "p3-ff1", 3, CLEAN, 30, 2, false, 1, 0, 0, {0}, 0 },
    { "p4-ff15fb5", 4, PATHS, 22, 3, true, 15, 5, 0, {0}, 0 },
    { "p5-ff33fb8", 5, PATHS, 25, 2, true, 33, 8, 0, {0}, 0 },
    { "p2-flip1", 2, FLIP, 15, 2, false, 0, 0, 0, {37}, 1 },
    { "p4-flip2", 4, FLIP, 15, 2, true, 0, 0, 0, {0, 79}, 2 },
    { "p6-flip9", 6, FLIP, 18, 2, false, 0, 0, 0,
      {3, 11, 20, 28, 41, 50, 59, 67, 76}, 9 },
    { "p5-flip9cc", 5, FLIP, 18, 2, true, 15, 5, 0,
      {2, 12, 21, 30, 39, 48, 57, 66, 75}, 9 },
    { "p4-flip3max", 4, FLIP, 20, 2, true, 33, 8, 0, {5, 40, 70}, 3 },
};
#define NCASES ((unsigned)(sizeof(cases) / sizeof(cases[0])))

struct run {
    uint64_t hash;
    unsigned n, headers, ends;
    uint32_t seq;
    FILE *dump;
};

static void fnv(uint64_t *h, const void *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        *h = (*h ^ ((const uint8_t *)p)[i]) * 1099511628211ull;
}

static void on_event(void *user, const struct fart_fe_event *ev,
                     const void *data, size_t len)
{
    struct run *r = user;
    uint8_t rec[FART_FE_PROTO_RECORD];
    fart_fe_proto_encode(ev, r->seq++, (uint32_t)len, rec);
    fnv(&r->hash, rec, sizeof(rec));
    fnv(&r->hash, data, len);
    r->n++;
    r->headers += ev->type == FART_FE_EV_HEADER;
    r->ends += ev->type == FART_FE_EV_END;
    if (r->dump) {
        fwrite(rec, sizeof(rec), 1, r->dump);
        if (len)
            fwrite(data, 1, len, r->dump);
    }
}

/* Turn over header symbol k of the burst x (S symbols from sample 0):
 * the symbol, estimated by the matched filter of the noiseless burst,
 * subtracted twice. */
static void flip_symbol(unsigned id, fart_cf32_t *x, size_t n, unsigned k)
{
    const struct fart_phy_profile *pr = fart_phy_profile_get(id);
    const struct fart_phy_linear_profile *lin = fart_phy_linear_profile_get(id);
    struct lp_pulse pu = { .m = pr->m, .spsq = lin->sps16 * (LP_Q / 16u),
                           .a = pr->bt };
    pu.n = lp_pulse_len(pu.m, pu.spsq);
    pu.tab = calloc(pu.n, sizeof(float));
    lp_pulse_build(&pu);
    size_t sn = LP_SYNC_SYMS + k + 1;
    fart_cf32_t *a = calloc(sn, sizeof(*a));
    fart_cf32_t *p = calloc(n, sizeof(*p));
    a[sn - 1] = 1.0f;
    lp_synth(&pu, a, sn, 0, lin->tx_rms, 0, n, p);
    double complex c = 0;
    double e = 0;
    for (size_t i = 0; i < n; i++) {
        c += x[i] * conj(p[i]);
        e += creal(p[i] * conj(p[i]));
    }
    /* pi/2-BPSK: +- j^n */
    double complex jn = cpow(I, (double)((LP_SYNC_SYMS + k) & 3u));
    double s = creal(c / e * conj(jn)) >= 0 ? 1.0 : -1.0;
    for (size_t i = 0; i < n; i++)
        x[i] -= (fart_cf32_t)(2.0 * s * jn) * p[i];
    free(a);
    free(p);
    free(pu.tab);
}

/* The recording of case c: bursts with 1500 samples of noise between
 * them; returns its length. */
static size_t make(const struct gcase *c, uint64_t seed, fart_cf32_t **out)
{
    static const size_t lens[] = { 20, 300, 1200, 60, 700, 13, 400, 90,
                                   150, 33, 520, 8 };
    struct fart_phy_config pc = { .profile = c->profile };
    fart_phy_t *tx = fart_phy_create(&pc);
    const size_t gap = 1500;
    size_t cap = 2 * gap;
    for (unsigned b = 0; b < c->nb; b++)
        cap += tx->ops->airtime(tx, lens[b % 12]) + gap;
    fart_cf32_t *x = calloc(cap, sizeof(*x));
    uint64_t s = seed;
    size_t pos = gap;
    for (unsigned b = 0; b < c->nb; b++) {
        size_t len = lens[b % 12];
        uint8_t fr[1600];
        rng_bytes(&s, fr, len);
        size_t a = tx->ops->airtime(tx, len);
        fart_cf32_t *y = calloc(a, sizeof(*y));
        tx->ops->modulate(tx, fr, len, y, a);
        if (c->kind == FLIP)
            for (unsigned i = 0; i < c->nflip; i++)
                flip_symbol(c->profile, y, a, c->flip[i]);
        float amp = 1.0f;
        size_t at = pos;
        if (c->capture_db > 0 && b == 1) {
            /* 12 dB stronger, in the middle of the first burst */
            amp = 4.0f;
            at = gap + tx->ops->airtime(tx, lens[0]) / 2;
        }
        for (size_t i = 0; i < a && at + i < cap; i++)
            x[at + i] += amp * y[i];
        pos += a + gap;
        free(y);
    }
    tx->ops->destroy(tx);
    if (c->kind == PATHS) {
        /* two echoes, a carrier offset of 0.2 % of the sample rate and a
         * fractional delay */
        fart_cf32_t *y = calloc(cap, sizeof(*y));
        for (size_t i = 0; i < cap; i++) {
            y[i] = x[i];
            if (i >= 2)
                y[i] += 0.3f * cexpf(1.0f * I) * x[i - 2];
            if (i >= 5)
                y[i] += 0.12f * cexpf(-2.0f * I) * x[i - 5];
        }
        double ph = 0.3;
        apply_cfo(y, cap, 0.002, 1.0, &ph);
        frac_resample(y, cap, 0.37, 0.0, x, cap);
        free(y);
    }
    add_awgn(&s, x, cap, fart_phy_profile_symbol_energy(c->profile) /
                             pow(10.0, c->es_db / 10.0));
    *out = x;
    return cap;
}

/* FNV-1a of the results of the libm functions that the front end, the
 * modulator and this test call, at fixed arguments */
static uint64_t libm_print(void)
{
    uint64_t h = 1469598103934665603ull;
    uint64_t s = 12345;
    for (int i = 0; i < 256; i++) {
        double u = rng_unit(&s) * 40.0 - 20.0, v = rng_unit(&s) * 4.0 - 2.0;
        float x = (float)u, y = (float)v;
        float f[] = { cosf(x), sinf(x), expf(y), logf(fabsf(x) + 1e-3f),
                      powf(fabsf(y) + 0.5f, 1.3f), erff(y), erfcf(y), log10f(fabsf(x) + 1e-3f),
                      cargf(x + I * y), cabsf(x + I * y), crealf(cexpf(I * x)),
                      cimagf(cexpf(I * x)), atan2f(y, x), sqrtf(fabsf(x)) };
        double d[] = { cos(u), sin(u), exp(v), log(fabs(u) + 1e-3), sqrt(fabs(u)),
                       atan2(v, u), pow(fabs(v) + 0.5, 1.3), creal(cexp(I * u)) };
        fnv(&h, f, sizeof(f));
        fnv(&h, d, sizeof(d));
    }
    return h;
}

static uint8_t fe_mem[1u << 20];

/* The 25 kHz profiles have the warm start. */
static bool has_warm(const struct gcase *c)
{
    return fart_phy_linear_profile_get(c->profile)->symbol_rate <= 25000u;
}

static struct run run_case(const struct gcase *c, unsigned idx, bool warm,
                           const char *dir)
{
    struct run r = { .hash = 1469598103934665603ull };
    char name[64];
    snprintf(name, sizeof(name), "%s%s", c->name, warm ? "/warm" : "");
    if (dir) {
        char fn[512];
        snprintf(fn, sizeof(fn), "%s/%s%s.fev", dir, c->name, warm ? "-warm" : "");
        r.dump = fopen(fn, "wb");
        CHECK(r.dump != NULL, "%s", fn);
    }
    fart_cf32_t *x;
    size_t n = make(c, 1000u + idx, &x);
    struct fart_fe_rx_config rc = { .profile = c->profile, .block = 256 };
    struct fart_fe_sink sink = { on_event, &r };
    size_t ms = fart_fe_mem_size(&rc);
    CHECK(ms > 0 && ms <= sizeof(fe_mem), "%s: mem_size %zu", c->name, ms);
    fart_fe_t *fe = fart_fe_init(fe_mem, ms, &rc, &sink);
    CHECK(fe != NULL, "%s: init", c->name);
    if (fe) {
        CHECK(fart_fe_set_warm_start(fe, warm) == 0, "warm start");
        if (c->cc)
            CHECK(fart_fe_set_carrier_cancel(fe, true) == 0, "cc");
        if (c->ff)
            CHECK(fart_fe_set_equaliser(fe, c->ff, c->fb) == 0, "equaliser");
        if (c->capture_db > 0)
            CHECK(fart_fe_set_capture(fe, c->capture_db) == 0, "capture");
        for (size_t o = 0; o < n; o += BLOCK)
            fart_fe_samples(fe, x + o, n - o < BLOCK ? n - o : BLOCK, 5000 + o);
    }
    free(x);
    if (r.dump)
        fclose(r.dump);
    /* the strong cases decode every burst (a capture: the stronger one) */
    if (c->kind == CLEAN || c->kind == PATHS || c->kind == FLIP) {
        unsigned want = c->capture_db > 0 ? 1u : c->nb;
        CHECK(r.ends == want, "%s: %u of %u bursts", name, r.ends, want);
    }
    printf("%-17s %5u events, %2u headers, %2u ends\n", name, r.n, r.headers,
           r.ends);
    return r;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: test_fe_golden FILE [--write | --dump DIR]\n");
        return 2;
    }
    bool write = argc > 2 && !strcmp(argv[2], "--write");
    const char *dir = argc > 3 && !strcmp(argv[2], "--dump") ? argv[3] : NULL;
    struct run res[NCASES], resw[NCASES];
    unsigned nw = 0;
    for (unsigned i = 0; i < NCASES; i++) {
        res[i] = run_case(&cases[i], i, false, dir);
        if (has_warm(&cases[i])) {
            resw[i] = run_case(&cases[i], i, true, dir);
            nw++;
        }
    }
    if (write) {
        FILE *f = fopen(argv[1], "w");
        CHECK(f != NULL, "%s", argv[1]);
        if (!f)
            return 1;
        fprintf(f, "# test_fe_golden: case, events, FNV-1a 64 of the records\n");
        fprintf(f, "libm %016llx\n", (unsigned long long)libm_print());
        for (unsigned i = 0; i < NCASES; i++)
            fprintf(f, "%s %u %016llx\n", cases[i].name, res[i].n,
                    (unsigned long long)res[i].hash);
        for (unsigned i = 0; i < NCASES; i++)
            if (has_warm(&cases[i]))
                fprintf(f, "%s/warm %u %016llx\n", cases[i].name, resw[i].n,
                        (unsigned long long)resw[i].hash);
        fclose(f);
        printf("fe_golden: wrote %s\n", argv[1]);
        return test_failures ? 1 : 0;
    }
    FILE *f = fopen(argv[1], "r");
    CHECK(f != NULL, "%s", argv[1]);
    if (!f)
        return 1;
    char line[256];
    unsigned seen = 0;
    while (fgets(line, sizeof(line), f)) {
        char name[64];
        unsigned n;
        unsigned long long h;
        if (sscanf(line, "libm %llx", &h) == 1) {
            if (h != libm_print()) {
                printf("fe_golden: skipped, the libm of this machine (%016llx) is not the one "
                       "of the file (%016llx)\n", (unsigned long long)libm_print(), h);
                fclose(f);
                return 77;
            }
            continue;
        }
        if (line[0] == '#' || sscanf(line, "%63s %u %llx", name, &n, &h) != 3)
            continue;
        char *sl = strchr(name, '/');
        bool warm = sl && !strcmp(sl, "/warm");
        if (sl)
            *sl = 0;
        for (unsigned i = 0; i < NCASES; i++) {
            if (strcmp(cases[i].name, name) || (warm && !has_warm(&cases[i])))
                continue;
            const struct run *r = warm ? &resw[i] : &res[i];
            seen++;
            CHECK(r->n == n && r->hash == h,
                  "%s%s: %u events, hash %016llx, the file has %u, %016llx", name,
                  warm ? "/warm" : "", r->n, (unsigned long long)r->hash, n, h);
        }
    }
    fclose(f);
    CHECK(seen == NCASES + nw, "%u of %u cases in the file", seen, NCASES + nw);
    if (test_failures)
        fprintf(stderr, "%d failures\n", test_failures);
    else
        printf("fe_golden: %u cases ok\n", NCASES + nw);
    return test_failures ? 1 : 0;
}
