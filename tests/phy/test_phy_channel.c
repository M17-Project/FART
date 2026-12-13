/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Channel effects: AWGN, carrier offset, collisions, a burst cut by
 * rx_gap(), carrier sense, the energy detector and the bandwidth table.
 */
#include "phy_test_util.h"

/* The profile under test: the default profile, or the profile id given
 * as the first argument. */
static unsigned DEF = FART_PHY_DEFAULT_PROFILE;
/* Es/N0 below the PER cliff of the profile: frames must get lost. */
static double low_esn0_db = 9.0;

static double esn0_to_var(unsigned profile, double esn0_db)
{
    return fart_phy_profile_get(profile)->k / pow(10.0, esn0_db / 10.0);
}

static void test_awgn(void)
{
    /* 6 dB above the measured PER cliff: no loss expected */
    struct stream_cfg sc = { .profile = DEF, .frames = 300, .len_min = 1,
                             .len_max = 256, .gap_min = 200, .gap_max = 2000,
                             .chunk = 4096, .seed = 41,
                             .noise_var = esn0_to_var(DEF, 20.0) };
    struct stream_result r = run_stream(&sc);
    printf("awgn 20 dB: ok %u/%u crc_fail %u false %u snr %.1f..%.1f "
           "start_err %ld cfo_err %.1f\n", r.ok, r.sent, r.crc_fail,
           r.false_ok, r.snr_min, r.snr_max, r.start_err_max, r.cfo_err_max);
    CHECK(r.ok == r.sent, "awgn 20 dB lost %u", r.sent - r.ok);
    CHECK(r.false_ok == 0, "awgn false frames");
    CHECK(r.snr_min > 18.5 && r.snr_max < 21.5, "snr estimate %.1f..%.1f",
          r.snr_min, r.snr_max);
    CHECK(r.start_err_max <= 2, "burst start error %ld samples", r.start_err_max);
    CHECK(r.cfo_err_max < 30, "CFO estimate error %.1f Hz", r.cfo_err_max);

    /* low SNR: frames get lost, but never a false CRC-good frame */
    sc.noise_var = esn0_to_var(DEF, low_esn0_db);
    sc.seed = 42;
    r = run_stream(&sc);
    printf("awgn %.0f dB:  ok %u/%u crc_fail %u false %u\n", low_esn0_db,
           r.ok, r.sent, r.crc_fail, r.false_ok);
    CHECK(r.ok < r.sent, "%.0f dB should lose frames", low_esn0_db);
    CHECK(r.false_ok == 0, "false CRC-good frame in noise");

    /* noise only, long: no frames at all */
    sc.frames = 0;
    struct fart_phy_stats st;
    const struct fart_phy_profile *pr = fart_phy_profile_get(DEF);
    int got = 0;
    struct fart_phy_config cfg = { .profile = DEF };
    fart_phy_t *p = fart_phy_create(&cfg);
    uint64_t s = 43;
    size_t n = 4 * pr->sample_rate; /* 4 s */
    fart_cf32_t *buf = malloc(n * sizeof(*buf));
    for (size_t i = 0; i < n; i++)
        buf[i] = rng_cgauss(&s, 1.0);
    p->ops->receive(p, buf, n, 0);
    fart_phy_get_stats(p, &st);
    got = (int)(st.crc_ok + st.crc_fail);
    printf("noise only 4 s: detections %llu header errors %llu frames %d\n",
           (unsigned long long)st.detected,
           (unsigned long long)st.header_errors, got);
    CHECK(got == 0, "frames from pure noise");
    free(buf);
    p->ops->destroy(p);
}

static void test_cfo(void)
{
    const struct fart_phy_profile *pr = fart_phy_profile_get(DEF);
    /* +-0.4 % of fs is inside the measured tolerance (about 0.5 %) */
    double f = 0.004 * pr->sample_rate;
    for (int sgn = -1; sgn <= 1; sgn += 2) {
        struct stream_cfg sc = { .profile = DEF, .frames = 100, .len_min = 1,
                                 .len_max = 256, .gap_min = 200,
                                 .gap_max = 1000, .chunk = 4096,
                                 .seed = 50 + sgn,
                                 .noise_var = esn0_to_var(DEF, 20.0),
                                 .cfo_hz = sgn * f };
        struct stream_result r = run_stream(&sc);
        printf("cfo %+.0f Hz: ok %u/%u cfo_err %.1f Hz\n", sgn * f, r.ok,
               r.sent, r.cfo_err_max);
        CHECK(r.ok == r.sent, "cfo %+.0f lost %u", sgn * f, r.sent - r.ok);
        CHECK(r.cfo_err_max < 30, "CFO estimate error %.1f Hz", r.cfo_err_max);
    }
}

/* Collisions: two bursts overlap with random delay, power and phase. */
struct coll_ctx {
    const uint8_t *a, *b;
    size_t la, lb;
    unsigned ok_a, ok_b, false_ok, crc_fail;
};

static void coll_cb(void *user, const uint8_t *f, size_t len,
                    const struct fart_phy_rx_meta *m)
{
    struct coll_ctx *c = user;
    if (!m->crc_ok) {
        c->crc_fail++;
        return;
    }
    if (len == c->la && !memcmp(f, c->a, len))
        c->ok_a++;
    else if (len == c->lb && !memcmp(f, c->b, len))
        c->ok_b++;
    else
        c->false_ok++;
}

static void test_collision(void)
{
    struct coll_ctx c;
    struct fart_phy_config cfg = { .profile = DEF, .rx_cb = coll_cb,
                                   .rx_user = &c };
    fart_phy_t *p = fart_phy_create(&cfg);
    const struct fart_phy_profile *pr = fart_phy_profile_get(DEF);
    uint64_t s = 61;
    uint8_t a[256], b[256];
    size_t cap = 2 * p->ops->airtime(p, 256) + 4000;
    fart_cf32_t *x = malloc(cap * sizeof(*x));
    fart_cf32_t *y = malloc(cap * sizeof(*y));
    unsigned trials = 300, ok_a = 0, ok_b = 0, fails = 0, falses = 0;
    fart_sample_t t = 0;
    for (unsigned i = 0; i < trials; i++) {
        memset(&c, 0, sizeof(c));
        c.la = rng_range(&s, 16, 256);
        c.lb = rng_range(&s, 16, 256);
        rng_bytes(&s, a, c.la);
        rng_bytes(&s, b, c.lb);
        c.a = a;
        c.b = b;
        size_t na = p->ops->airtime(p, c.la), nb = p->ops->airtime(p, c.lb);
        size_t lead = 1000;
        /* B starts anywhere from before A to the end of A */
        size_t db = lead + rng_range(&s, 0, (uint32_t)na) - lead / 2;
        size_t n = (lead + na > db + nb ? lead + na : db + nb) + 1000;
        memset(x, 0, n * sizeof(*x));
        p->ops->modulate(p, a, c.la, x + lead, na);
        p->ops->modulate(p, b, c.lb, y, nb);
        double gdb = (rng_unit(&s) - 0.5) * 12.0; /* B -6..+6 dB */
        double ph = 2 * M_PI * rng_unit(&s);
        double df = (rng_unit(&s) - 0.5) * 0.002 * pr->sample_rate;
        fart_cf32_t g = (fart_cf32_t)(pow(10, gdb / 20) * cexp(I * ph));
        double php = 0;
        apply_cfo(y, nb, df, pr->sample_rate, &php);
        for (size_t k = 0; k < nb; k++)
            x[db + k] += g * y[k];
        add_awgn(&s, x, n, esn0_to_var(DEF, 25.0));
        p->ops->receive(p, x, n, t);
        t += n;
        ok_a += c.ok_a;
        ok_b += c.ok_b;
        fails += c.crc_fail;
        falses += c.false_ok;
    }
    printf("collisions %u: A ok %u, B ok %u, crc_fail %u, false %u\n", trials,
           ok_a, ok_b, fails, falses);
    CHECK(falses == 0, "false CRC-good frame in collisions");
    CHECK(ok_a + ok_b < 2 * trials, "collisions had no effect");
    free(x);
    free(y);
    p->ops->destroy(p);
}

/* A burst cut by rx_gap() must not decode; the next one must. */
struct gap_ctx {
    unsigned ok, crc_fail;
};

static void gap_cb(void *user, const uint8_t *f, size_t len,
                   const struct fart_phy_rx_meta *m)
{
    struct gap_ctx *c = user;
    if (m->crc_ok)
        c->ok++;
    else
        c->crc_fail++;
}

static void test_gap(void)
{
    struct gap_ctx c = { 0 };
    struct fart_phy_config cfg = { .profile = DEF, .rx_cb = gap_cb,
                                   .rx_user = &c };
    fart_phy_t *p = fart_phy_create(&cfg);
    uint8_t fr[200];
    uint64_t s = 71;
    rng_bytes(&s, fr, sizeof(fr));
    size_t a = p->ops->airtime(p, sizeof(fr));
    size_t lead = 500;
    fart_cf32_t *x = calloc(lead + a + 500, sizeof(*x));
    p->ops->modulate(p, fr, sizeof(fr), x + lead, a);
    size_t half = lead + a / 2;
    fart_sample_t t = 0;

    CHECK(!p->ops->rx_busy(p), "busy before any input");
    /* 1: explicit rx_gap in the middle, stream continues */
    p->ops->receive(p, x, half, t);
    CHECK(p->ops->rx_busy(p), "not busy in the middle of a burst");
    p->ops->rx_gap(p);
    CHECK(!p->ops->rx_busy(p), "busy after rx_gap");
    p->ops->receive(p, x + half, lead + a + 500 - half, t + half);
    t += lead + a + 500;
    CHECK(c.ok == 0 && c.crc_fail == 0, "frame across rx_gap decoded");
    CHECK(!p->ops->rx_busy(p), "busy after the burst");

    /* 2: sample index jump without rx_gap (blanked block) */
    p->ops->receive(p, x, half, t);
    t += half + 10000;
    p->ops->receive(p, x + half, lead + a + 500 - half, t);
    t += lead + a + 500 - half;
    CHECK(c.ok == 0 && c.crc_fail == 0, "frame across index jump decoded");

    /* 3: the next complete burst decodes */
    p->ops->receive(p, x, lead + a + 500, t);
    t += lead + a + 500;
    CHECK(c.ok == 1, "frame after gap not decoded (%u)", c.ok);
    struct fart_phy_stats st;
    fart_phy_get_stats(p, &st);
    CHECK(st.gaps == 2, "gap counter %llu", (unsigned long long)st.gaps);
    printf("rx_gap: ok %u crc_fail %u gaps %llu\n", c.ok, c.crc_fail,
           (unsigned long long)st.gaps);

    /* rx_busy is true from preamble detection to the end of the burst */
    struct gap_ctx c2 = { 0 };
    cfg.rx_user = &c2;
    fart_phy_t *q = fart_phy_create(&cfg);
    size_t first = 0, last = 0;
    for (size_t i = 0; i < lead + a + 500; i++) {
        q->ops->receive(q, &x[i], 1, i);
        if (q->ops->rx_busy(q)) {
            if (!first)
                first = i;
            last = i;
        }
    }
    const struct fart_phy_profile *pr = fart_phy_profile_get(DEF);
    printf("rx_busy: from %+ld to %+ld samples relative to burst start/end\n",
           (long)first - (long)lead, (long)last - (long)(lead + a));
    CHECK(first > lead && first < lead + 70 * pr->k, "busy start %zu", first);
    CHECK(last + 1 == lead + a, "busy end %zu", last);
    q->ops->destroy(q);
    free(x);
    p->ops->destroy(p);
}

static void test_energy(void)
{
    fart_fe_energy_t *e = fart_fe_energy_create(256);
    CHECK(e != NULL, "energy create");
    CHECK(fart_fe_energy_create(0) == NULL, "zero window");
    fart_cf32_t z[512] = { 0 };
    CHECK(fart_fe_energy_process(e, z, 512) <= -149.0f, "silence floor");
    uint64_t s = 81;
    size_t n = 100000;
    fart_cf32_t *x = malloc(n * sizeof(*x));
    for (size_t i = 0; i < n; i++)
        x[i] = rng_cgauss(&s, 0.01); /* -20 dBFS */
    float db = 0;
    for (size_t off = 0; off < n; off += 1000)
        db = fart_fe_energy_process(e, x + off, 1000);
    printf("energy: noise -20 dBFS -> %.2f dBFS (256-sample window)\n", db);
    CHECK(fabsf(db + 20.0f) < 1.0f, "energy %.2f", db);
    /* a long window is more exact */
    fart_fe_energy_t *e2 = fart_fe_energy_create(65536);
    db = fart_fe_energy_process(e2, x, n);
    CHECK(fabsf(db + 20.0f) < 0.1f, "energy long %.2f", db);
    /* GMSK burst is 0 dBFS */
    struct fart_phy_config cfg = { .profile = DEF };
    fart_phy_t *p = fart_phy_create(&cfg);
    uint8_t fr[64] = { 1 };
    size_t a = p->ops->airtime(p, sizeof(fr));
    fart_cf32_t *b = malloc(a * sizeof(*b));
    p->ops->modulate(p, fr, sizeof(fr), b, a);
    fart_fe_energy_reset(e);
    db = fart_fe_energy_process(e, b, a / 2);
    CHECK(fabsf(db) < 0.1f, "burst energy %.2f", db);
    fart_fe_energy_reset(e);
    db = fart_fe_energy_process(e, z, 10);
    CHECK(db <= -149.0f, "reset");
    free(b);
    p->ops->destroy(p);
    free(x);
    fart_fe_energy_destroy(e);
    fart_fe_energy_destroy(e2);
}

static void test_bw_table(void)
{
    unsigned np = fart_phy_profile_count();
    for (unsigned id = 1; id <= np; id++) {
        const struct fart_phy_profile *pr = fart_phy_profile_get(id);
        struct fart_phy_config cfg = { .profile = id };
        fart_phy_t *p = fart_phy_create(&cfg);
        struct bw_result bw = measure_bw(p, pr->sample_rate, 7, NULL);
        CHECK(fabs(bw.bw99_hz - pr->occupied_bw_hz) <= 0.02 * bw.bw99_hz,
              "profile %u table bw %.0f, measured %.0f", id,
              pr->occupied_bw_hz, bw.bw99_hz);
        p->ops->destroy(p);
    }
}

int main(int argc, char **argv)
{
    const struct fart_phy_profile *pr;

    if (argc > 1)
        DEF = (unsigned)atoi(argv[1]);
    pr = fart_phy_profile_get(DEF);
    if (!pr) {
        fprintf(stderr, "unknown profile %u\n", DEF);
        return 2;
    }
    /* The coherent receiver of the FART burst works about 10 dB lower. */
    low_esn0_db = pr->framing == FART_PHY_FRAMING_GMSK ? 2.0 : 9.0;
    printf("profile %u %s\n", pr->id, pr->name);
    test_awgn();
    test_cfo();
    test_collision();
    test_gap();
    test_energy();
    test_bw_table();
    if (test_failures)
        fprintf(stderr, "%d failures\n", test_failures);
    return test_failures ? 1 : 0;
}
