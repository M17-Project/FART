/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Warm start of the header training of the linear front end
 * (fart_fe_set_warm_start()): which bursts train from the stored channel,
 * and when the front end trains cold again or forgets the channel. The
 * bursts go through the front end one by one, in blocks of 64 samples, and
 * the counters of fart_fe_get_stats() tell what happened to each:
 *
 *   - the first burst trains cold, the next ones warm;
 *   - a header that fails does not store its channel, and a failed warm
 *     header trains cold again and drops the stored channel;
 *   - a header that decodes but fits the stored taps much worse (another
 *     channel) trains cold again, but a stronger burst of a station that
 *     is limited by the noise of its transmitter does not;
 *   - a level jump of more than 6 dB trains cold, and so does a stored
 *     channel older than 300 s;
 *   - the stored channels of several stations: each burst starts from the
 *     row nearest to it in carrier offset and level, a ninth station
 *     replaces the row used least recently, and the station of a row
 *     (fart_fe_chan_source()) frees an older row of the same station;
 *   - a new front end (another profile), other equaliser taps and the
 *     setting off (also as FART_FE_SET_COLD of fart/fe_proto.h) start
 *     without a stored channel, and more taps than a stored channel holds
 *     train cold;
 *   - the 110 kHz profiles always train cold.
 */
#include <stdlib.h>
#include <string.h>

#include "phy_test_util.h"
#include "fart/fe.h"
#include "fart/fe_proto.h"
#include "fe/lburst.h"

#define BLOCK 64u
#define GAP   1500u

struct w {
    unsigned profile;
    fart_fe_t *fe;
    fart_sample_t t;
    uint64_t seed;
    unsigned ends;
    /* the training and channel errors of the last HEADER or DROP, its
     * row and the station of the row, and its burst number */
    uint8_t train, nerr;
    uint8_t drop;
    uint8_t row;
    uint16_t row_src;
    uint32_t burst;
};

static uint8_t fe_mem[1u << 20];

static void on_event(void *user, const struct fart_fe_event *ev,
                     const void *data, size_t len)
{
    struct w *w = user;
    (void)data;
    (void)len;
    w->ends += ev->type == FART_FE_EV_END;
    if (ev->type == FART_FE_EV_HEADER) {
        w->train = ev->u.header.train;
        w->nerr = ev->u.header.nerr;
        w->row = ev->u.header.row;
        w->row_src = ev->u.header.row_src;
        w->burst = ev->burst;
        w->drop = 0;
        CHECK((w->train == FART_FE_TRAIN_WARM || w->train == FART_FE_TRAIN_FAILED ||
               w->train == FART_FE_TRAIN_WORSE) == (w->row != FART_FE_ROW_NONE),
              "train %u with row %u", w->train, w->row);
        CHECK(ev->u.header.gain > 0.5f && ev->u.header.noise > 0.0f &&
              ev->u.header.noise < 0.1f, "gain %.3f noise %.4f of the header",
              ev->u.header.gain, ev->u.header.noise);
    } else if (ev->type == FART_FE_EV_DROP) {
        w->train = ev->u.drop.train;
        w->nerr = ev->u.drop.nerr;
        w->row = ev->u.drop.row;
        w->row_src = ev->u.drop.row_src;
        w->burst = ev->burst;
        w->drop = ev->u.drop.reason;
    }
}

static void start(struct w *w, unsigned profile, uint64_t seed)
{
    struct fart_fe_rx_config rc = { .profile = profile, .block = 256 };
    struct fart_fe_sink sink = { on_event, w };
    size_t ms = fart_fe_mem_size(&rc);
    CHECK(ms > 0 && ms <= sizeof(fe_mem), "mem_size %zu", ms);
    /* the same memory as the front end before, as fartd and the M33 reuse
     * theirs: nothing of it may carry over */
    w->profile = profile;
    w->ends = 0;
    w->fe = fart_fe_init(fe_mem, ms, &rc, &sink);
    CHECK(w->fe != NULL, "init profile %u", profile);
    w->seed = seed;
}

/* Turn over header symbol k of the burst x (as test_fe_golden.c). */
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
    double complex jn = cpow(I, (double)((LP_SYNC_SYMS + k) & 3u));
    double s = creal(c / e * conj(jn)) >= 0 ? 1.0 : -1.0;
    for (size_t i = 0; i < n; i++)
        x[i] -= (fart_cf32_t)(2.0 * s * jn) * p[i];
    free(a);
    free(p);
    free(pu.tab);
}

struct burst {
    double es_db;          /* Es/N0 against the noise of a burst of amp 1 */
    float amp;             /* level */
    float echo;            /* an echo of this level 3 samples later */
    unsigned nflip;        /* header symbols turned over (20 fail it) */
    double tx_db;          /* signal to noise ratio of the transmitter, 0
                              = no noise of its own */
    float cfo_hz;          /* carrier offset */
};

/* One burst of 300 bytes with GAP samples of noise on both sides into the
 * front end; returns the counters after it. */
static struct fart_fe_stats feed(struct w *w, const struct burst *b)
{
    struct fart_phy_config pc = { .profile = w->profile };
    fart_phy_t *tx = fart_phy_create(&pc);
    const size_t len = 300;
    uint8_t fr[300];
    rng_bytes(&w->seed, fr, len);
    size_t a = tx->ops->airtime(tx, len), n = a + 2 * GAP;
    fart_cf32_t *y = calloc(a, sizeof(*y)), *x = calloc(n, sizeof(*x));
    tx->ops->modulate(tx, fr, len, y, a);
    tx->ops->destroy(tx);
    for (unsigned i = 0; i < b->nflip; i++)
        flip_symbol(w->profile, y, a, 5u + 3u * i);
    if (b->tx_db > 0)
        add_awgn(&w->seed, y, a, fart_phy_profile_symbol_energy(w->profile) /
                                     pow(10.0, b->tx_db / 10.0));
    double fs = fart_phy_profile_get(w->profile)->sample_rate;
    for (size_t i = 0; i < a; i++) {
        x[GAP + i] += b->amp * y[i];
        if (i >= 3)
            x[GAP + i] += b->amp * b->echo * y[i - 3];
        x[GAP + i] *= (fart_cf32_t)cexp(I * 2.0 * M_PI * b->cfo_hz * (double)i / fs);
    }
    add_awgn(&w->seed, x, n, fart_phy_profile_symbol_energy(w->profile) /
                                 pow(10.0, b->es_db / 10.0));
    for (size_t o = 0; o < n; o += BLOCK) {
        size_t k = n - o < BLOCK ? n - o : BLOCK;
        fart_fe_samples(w->fe, x + o, k, w->t);
        w->t += k;
    }
    free(x);
    free(y);
    struct fart_fe_stats st;
    fart_fe_get_stats(w->fe, &st);
    return st;
}

static const struct burst clean = { 25, 1.0f, 0, 0, 0, 0 };

static void test_first_cold_then_warm(void)
{
    struct w w = { 0 };
    start(&w, 4, 1);
    struct fart_fe_stats s = feed(&w, &clean);
    CHECK(s.detected == 1 && s.warm == 0 && w.ends == 1, "first burst cold: warm %llu",
          (unsigned long long)s.warm);
    CHECK(w.train == FART_FE_TRAIN_NOCHAN && w.nerr == 0, "first: train %u nerr %u",
          w.train, w.nerr);
    for (int i = 0; i < 3; i++)
        s = feed(&w, &clean);
    CHECK(w.train == FART_FE_TRAIN_WARM && w.nerr == 0, "next: train %u nerr %u",
          w.train, w.nerr);
    CHECK(s.warm == 3 && s.warm_failed == 0 && s.warm_worse == 0 && w.ends == 4,
          "next three warm: warm %llu failed %llu worse %llu ends %u",
          (unsigned long long)s.warm, (unsigned long long)s.warm_failed,
          (unsigned long long)s.warm_worse, w.ends);
}

static void test_store_after_good_header_only(void)
{
    struct w w = { 0 };
    start(&w, 2, 2);
    const struct burst bad = { 25, 1.0f, 0, 20, 0, 0 };
    struct fart_fe_stats s = feed(&w, &bad);
    CHECK(s.detected == 1 && s.header_errors == 1, "header with 20 wrong symbols fails");
    CHECK(w.drop == FART_FE_DROP_HEADER && w.train == FART_FE_TRAIN_NOCHAN &&
          w.nerr != FART_FE_NERR_NONE, "drop: train %u nerr %u", w.train,
          w.nerr);
    s = feed(&w, &clean);
    CHECK(s.warm == 0 && w.ends == 1, "no channel stored by a failed header: warm %llu",
          (unsigned long long)s.warm);
    s = feed(&w, &clean);
    CHECK(s.warm == 1 && w.ends == 2, "stored by the good one");
}

static void test_fallback_on_header_failure(void)
{
    struct w w = { 0 };
    start(&w, 3, 3);
    feed(&w, &clean);
    feed(&w, &clean);
    const struct burst bad = { 25, 1.0f, 0, 20, 0, 0 };
    struct fart_fe_stats s = feed(&w, &bad);
    CHECK(s.warm == 2 && s.warm_failed == 1 && s.header_errors == 1,
          "failed warm header trained cold: warm %llu failed %llu errors %llu",
          (unsigned long long)s.warm, (unsigned long long)s.warm_failed,
          (unsigned long long)s.header_errors);
    CHECK(w.drop == FART_FE_DROP_HEADER && w.train == FART_FE_TRAIN_FAILED,
          "failed warm: drop %u train %u", w.drop, w.train);
    s = feed(&w, &clean);
    CHECK(w.train == FART_FE_TRAIN_NOCHAN, "after it no channel: train %u", w.train);
    CHECK(s.warm == 2 && w.ends == 3, "the stored channel is gone: warm %llu",
          (unsigned long long)s.warm);
    s = feed(&w, &clean);
    CHECK(s.warm == 3, "and stored again");
}

static void test_fallback_on_worse_fit(void)
{
    struct w w = { 0 };
    start(&w, 4, 4);
    feed(&w, &clean);
    feed(&w, &clean);
    /* another channel at the same level: an echo half as strong */
    const struct burst echo = { 25, 0.8f, 0.5f, 0, 0, 0 };
    struct fart_fe_stats s = feed(&w, &echo);
    CHECK(s.warm == 2 && s.warm_worse == 1 && s.warm_failed == 0 && w.ends == 3,
          "worse fit trained cold: warm %llu worse %llu failed %llu ends %u",
          (unsigned long long)s.warm, (unsigned long long)s.warm_worse,
          (unsigned long long)s.warm_failed, w.ends);
    CHECK(w.train == FART_FE_TRAIN_WORSE, "worse: train %u", w.train);
    /* the cold training stored the new channel, which fits the next burst */
    s = feed(&w, &echo);
    CHECK(s.warm == 3 && s.warm_worse == 1, "the new channel is stored: worse %llu",
          (unsigned long long)s.warm_worse);
}

/* The transmitter noise 20 dB below the signal, far above the noise of
 * the channel: a burst 5 dB stronger fits the taps as well as the stored
 * one did, not 5 dB better, and keeps the warm start. */
static void test_stronger_burst(void)
{
    struct w w = { 0 };
    start(&w, 4, 10);
    const struct burst weak = { 35, 0.56f, 0, 0, 20, 0 }, strong = { 35, 1.0f, 0, 0, 20, 0 };
    feed(&w, &weak);
    feed(&w, &weak);
    struct fart_fe_stats s = feed(&w, &strong);
    CHECK(s.warm == 2 && s.warm_worse == 0 && w.train == FART_FE_TRAIN_WARM && w.ends == 3,
          "a stronger burst keeps the warm start: warm %llu worse %llu train %u",
          (unsigned long long)s.warm, (unsigned long long)s.warm_worse, w.train);
}

static void test_level_jump(void)
{
    struct w w = { 0 };
    start(&w, 2, 5);
    feed(&w, &clean);
    const struct burst weak = { 25, 0.25f, 0, 0, 0, 0 }; /* 12 dB weaker */
    struct fart_fe_stats s = feed(&w, &weak);
    CHECK(s.warm == 0 && w.ends == 2, "12 dB level jump trains cold: warm %llu",
          (unsigned long long)s.warm);
    CHECK(w.train == FART_FE_TRAIN_LEVEL, "level jump: train %u", w.train);
    s = feed(&w, &weak);
    CHECK(s.warm == 1, "the weak channel is stored");
}

static void test_reset(void)
{
    struct w w = { 0 };
    start(&w, 2, 6);
    feed(&w, &clean);
    feed(&w, &clean);
    /* another profile: a new front end in the same memory */
    start(&w, 4, 7);
    struct fart_fe_stats s = feed(&w, &clean);
    CHECK(s.detected == 1 && s.warm == 0, "new profile starts cold");
    s = feed(&w, &clean);
    CHECK(s.warm == 1, "and warm after it");
    /* other equaliser taps */
    CHECK(fart_fe_set_equaliser(w.fe, 5, 2) == 0, "equaliser");
    s = feed(&w, &clean);
    CHECK(s.warm == 1, "other taps start cold: warm %llu", (unsigned long long)s.warm);
    /* off, and on again: no stored channel left */
    CHECK(fart_fe_set_warm_start(w.fe, false) == 0, "off");
    s = feed(&w, &clean);
    CHECK(s.warm == 1 && w.train == FART_FE_TRAIN_COLD, "off trains cold: train %u",
          w.train);
    CHECK(fart_fe_set_warm_start(w.fe, true) == 0, "on");
    s = feed(&w, &clean);
    CHECK(s.warm == 1, "on again starts cold");
    s = feed(&w, &clean);
    CHECK(s.warm == 2 && w.ends == 6, "and warm after it: warm %llu ends %u",
          (unsigned long long)s.warm, w.ends);
    /* more taps than a stored channel holds: always cold */
    CHECK(fart_fe_set_equaliser(w.fe, 15, 5) == 0, "equaliser");
    feed(&w, &clean);
    s = feed(&w, &clean);
    CHECK(s.warm == 2 && w.train == FART_FE_TRAIN_COLD && w.ends == 8,
          "15 and 5 taps train cold: warm %llu train %u", (unsigned long long)s.warm, w.train);
}

static void test_age(void)
{
    struct w w = { 0 };
    start(&w, 2, 11);
    feed(&w, &clean);
    /* 301 s later: the gap does not drop the stored channel, its age does */
    w.t += 301u * fart_phy_profile_get(2)->sample_rate;
    struct fart_fe_stats s = feed(&w, &clean);
    CHECK(s.warm == 0 && w.train == FART_FE_TRAIN_AGE && w.ends == 2, "old channel: train %u",
          w.train);
    s = feed(&w, &clean);
    CHECK(s.warm == 1 && w.ends == 3, "and warm after it");
}

/* Four stations in turn, two levels 9 dB apart and two carrier offsets
 * 400 Hz apart, one of them with an echo: after its first burst each
 * station starts from its own row every time. */
static void test_table_stations(void)
{
    struct w w = { 0 };
    start(&w, 4, 12);
    const struct burst st[4] = {
        { 25, 1.0f, 0, 0, 0, 0 }, { 25, 0.35f, 0, 0, 0, 0 },
        { 25, 1.0f, 0, 0, 0, 400 }, { 25, 0.35f, 0.3f, 0, 0, 400 },
    };
    /* the first burst of each: the reason of the nearest row */
    const uint8_t cold[4] = { FART_FE_TRAIN_NOCHAN, FART_FE_TRAIN_LEVEL, FART_FE_TRAIN_CFO,
                              FART_FE_TRAIN_LEVEL };
    uint8_t row[4] = { 0 };
    struct fart_fe_stats s;
    for (unsigned k = 0; k < 4; k++) {
        s = feed(&w, &st[k]);
        CHECK(w.train == cold[k] && w.row == FART_FE_ROW_NONE, "station %u first: train %u", k,
              w.train);
    }
    for (unsigned n = 0; n < 3; n++)
        for (unsigned k = 0; k < 4; k++) {
            s = feed(&w, &st[k]);
            CHECK(w.train == FART_FE_TRAIN_WARM, "station %u round %u: train %u", k, n,
                  w.train);
            if (n == 0) {
                row[k] = w.row;
                for (unsigned j = 0; j < k; j++)
                    CHECK(row[j] != row[k], "stations %u and %u share row %u", j, k, row[k]);
            }
            CHECK(w.row == row[k], "station %u round %u: row %u, not %u", k, n, w.row,
                  row[k]);
        }
    CHECK(s.warm == 12 && s.warm_failed == 0 && s.warm_worse == 0 && s.chan_new == 4 &&
              s.chan_replaced == 0 && w.ends == 16,
          "warm %llu failed %llu worse %llu new %llu replaced %llu ends %u",
          (unsigned long long)s.warm, (unsigned long long)s.warm_failed,
          (unsigned long long)s.warm_worse, (unsigned long long)s.chan_new,
          (unsigned long long)s.chan_replaced, w.ends);
}

/* n stations 200 Hz apart in turn: 8 fit the rows, 9 replace the row used
 * least recently at each burst, so that none starts warm. */
static void test_table_rows(unsigned n)
{
    struct w w = { 0 };
    start(&w, 2, 13);
    struct fart_fe_stats s;
    for (unsigned r = 0; r < 2; r++)
        for (unsigned k = 0; k < n; k++) {
            const struct burst b = { 25, 1.0f, 0, 0, 0, -800.0f + 200.0f * (float)k };
            s = feed(&w, &b);
        }
    if (n <= 8)
        CHECK(s.warm == n && s.chan_new == n && s.chan_replaced == 0 && w.ends == 2 * n,
              "%u stations: warm %llu new %llu replaced %llu", n, (unsigned long long)s.warm,
              (unsigned long long)s.chan_new, (unsigned long long)s.chan_replaced);
    else
        CHECK(s.warm == 0 && s.chan_new == 2 * n && s.chan_replaced == 2 * n - 8 &&
                  w.ends == 2 * n,
              "%u stations: warm %llu new %llu replaced %llu", n, (unsigned long long)s.warm,
              (unsigned long long)s.chan_new, (unsigned long long)s.chan_replaced);
}

/* The station of a row: a cold training of station 0x1234 at another
 * level stores a second row, and its tag frees the first one. */
static void test_table_source(void)
{
    struct w w = { 0 };
    start(&w, 4, 14);
    const struct burst strong = { 25, 1.0f, 0, 0, 0, 0 }, weak = { 25, 0.25f, 0, 0, 0, 0 };
    feed(&w, &strong);
    CHECK(fart_fe_chan_source(w.fe, w.burst, 0x1234) == 0, "tag the first row");
    feed(&w, &strong);
    CHECK(w.train == FART_FE_TRAIN_WARM && w.row_src == 0x1234, "its station: %#x", w.row_src);
    struct fart_fe_stats s = feed(&w, &weak);
    CHECK(w.train == FART_FE_TRAIN_LEVEL, "12 dB weaker: train %u", w.train);
    CHECK(fart_fe_chan_source(w.fe, w.burst, 0x1234) == 0, "tag the second row");
    s = feed(&w, &weak);
    CHECK(w.train == FART_FE_TRAIN_WARM && w.row_src == 0x1234, "warm from the second row");
    fart_fe_get_stats(w.fe, &s);
    CHECK(s.chan_tagged == 2 && s.chan_merged == 1, "tagged %llu merged %llu",
          (unsigned long long)s.chan_tagged, (unsigned long long)s.chan_merged);
    /* the first row is gone: the strong level trains cold */
    feed(&w, &strong);
    CHECK(w.train == FART_FE_TRAIN_LEVEL, "first row dropped: train %u", w.train);
    /* a burst number without a row, and no station */
    CHECK(fart_fe_chan_source(w.fe, w.burst + 100u, 0x1234) == 0, "no row of that burst");
    CHECK(fart_fe_chan_source(w.fe, w.burst, FART_FE_SRC_NONE) == -1, "no station");
    fart_fe_get_stats(w.fe, &s);
    CHECK(s.chan_tagged == 2, "nothing tagged");
}

/* The setting of a front end on another core (fart/fe_proto.h). */
static void test_settings_cold(void)
{
    struct w w = { 0 };
    start(&w, 5, 9);
    struct fart_fe_settings set = { .profile = 5, .flags = FART_FE_SET_COLD };
    CHECK(fart_fe_settings_apply(w.fe, &set) == 0, "settings");
    feed(&w, &clean);
    struct fart_fe_stats s = feed(&w, &clean);
    CHECK(s.detected == 2 && s.warm == 0 && w.ends == 2, "FART_FE_SET_COLD trains cold");
}

static void test_110k_and_gmsk(void)
{
    struct w w = { 0 };
    start(&w, 9, 8);
    feed(&w, &clean);
    struct fart_fe_stats s = feed(&w, &clean);
    CHECK(s.detected == 2 && s.warm == 0 && w.ends == 2 && w.train == FART_FE_TRAIN_COLD,
          "110 kHz profile always cold: train %u", w.train);
    struct fart_fe_rx_config rc = { .profile = 1 };
    size_t ms = fart_fe_mem_size(&rc);
    fart_fe_t *g = ms <= sizeof(fe_mem) ? fart_fe_init(fe_mem, ms, &rc, NULL) : NULL;
    CHECK(g && fart_fe_set_warm_start(g, true) == -1, "GMSK has no warm start");
    CHECK(g && fart_fe_chan_source(g, 1, 0x1234) == -1, "and no stored channels");
}

int main(void)
{
    test_first_cold_then_warm();
    test_store_after_good_header_only();
    test_fallback_on_header_failure();
    test_fallback_on_worse_fit();
    test_stronger_burst();
    test_level_jump();
    test_age();
    test_table_stations();
    test_table_rows(8);
    test_table_rows(9);
    test_table_source();
    test_reset();
    test_settings_cold();
    test_110k_and_gmsk();
    if (test_failures)
        fprintf(stderr, "%d failures\n", test_failures);
    return test_failures ? 1 : 0;
}
