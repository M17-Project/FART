/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * FART burst profiles (coherent receiver): detector kernels, AWGN,
 * carrier offset, fractional timing and sample clock offset, collisions,
 * rx_gap(), carrier sense and bursts of another profile of the family.
 */
#include <time.h>

#include "phy_test_util.h"
#include "../../src/phy/fe/kernels.h"

#define PROF1 1u    /* gmsk-25k-r34 */

static double esn0_to_var(unsigned profile, double esn0_db)
{
    return fart_phy_profile_get(profile)->k / pow(10.0, esn0_db / 10.0);
}

/* The portable and the vector kernels give the same bits: both add
 * their products in the same order, and the library is built without
 * fused multiply-add. */
static bool kern_same(const float *a, const float *b, unsigned m)
{
    return memcmp(a, b, m * sizeof(*a)) == 0;
}

/* The portable and the vector kernels give the same result (above). */
static void test_kernels(void)
{
    uint64_t s = 5;
    float x[128], h[128], a[68], b[64], p[64];
    int bad = 0;
    for (int it = 0; it < 2000; it++) {
        for (int i = 0; i < 128; i++) {
            x[i] = (float)(rng_unit(&s) - 0.5) * (it % 7 == 0 ? 1e-6f : 1.0f);
            h[i] = (float)(rng_unit(&s) - 0.5);
        }
        for (int i = 0; i < 68; i++)
            a[i] = (float)(rng_unit(&s) - 0.5);
        for (int i = 0; i < 64; i++) {
            b[i] = (float)(rng_unit(&s) - 0.5);
            p[i] = rng_next(&s) & 1 ? 1.0f : -1.0f;
        }
        unsigned nv = 1 + (unsigned)(rng_next(&s) % 31);
        unsigned n = 4 * (1 + (unsigned)(rng_next(&s) % 16));
        unsigned off = (unsigned)(rng_next(&s) % 4); /* unaligned input */
        float y1[2], y2[2];
        fart_kern_firc_c(x + off, h, nv, y1);
        fart_kern_firc_v(x + off, h, nv, y2);
        float c1 = fart_kern_corr1_c(a + off, p, n);
        float c2 = fart_kern_corr1_v(a + off, p, n);
        float d1 = fart_kern_corr1_c(b, p, n);
        float d2 = fart_kern_corr1_v(b, p, n);
        if (!kern_same(y1, y2, 2) || !kern_same(&c1, &c2, 1) ||
            !kern_same(&d1, &d2, 1))
            bad++;
        /* the two-filter and the block versions: the bits of firc_c */
        if (nv <= 15) {
            unsigned nb = 1 + (unsigned)(rng_next(&s) % 5);
            float yb[2][4 * 5], y3[2], y4[2];
            float ys[2][2 * 5];
            fart_kern_firc_blk_c(x + off, h, nv, nb, ys[0]);
            fart_kern_firc_blk_v(x + off, h, nv, nb, ys[1]);
            fart_kern_firc2_blk_c(x + off, h, h + 64, nv, nb, yb[0]);
            fart_kern_firc2_blk_v(x + off, h, h + 64, nv, nb, yb[1]);
            for (unsigned k = 0; k < nb; k++) {
                const float *xk = x + off + 2 * k;
                fart_kern_firc_c(xk, h, nv, y3);
                fart_kern_firc_c(xk, h + 64, nv, y4);
                for (int w = 0; w < 2; w++)
                    if (!kern_same(ys[w] + 2 * k, y3, 2) ||
                        !kern_same(yb[w] + 4 * k, y3, 2) ||
                        !kern_same(yb[w] + 4 * k + 2, y4, 2))
                        bad++;
            }
        }
    }
    printf("kernels: vector code %s, %d differences in 2000 cases\n",
           fart_kern_have_vector() ? "yes" : "no", bad);
    CHECK(bad == 0, "portable and vector kernels differ");
}

static void test_awgn(void)
{
    /* 1 dB above the PER cliff of the coded 25 kHz profile. The cliff is
     * there only with soft decisions in the Viterbi decoder; with hard
     * decisions about one frame in ten is lost at this level. */
    struct stream_cfg sc = { .profile = PROF1, .frames = 300, .len_min = 1,
                             .len_max = 256, .gap_min = 100, .gap_max = 1000,
                             .chunk = 4096, .seed = 41,
                             .noise_var = esn0_to_var(PROF1, 5.0) };
    struct stream_result r = run_stream(&sc);
    printf("awgn 5 dB:  ok %u/%u crc_fail %u false %u snr %.1f..%.1f "
           "start_err %ld cfo_err %.1f\n", r.ok, r.sent, r.crc_fail,
           r.false_ok, r.snr_min, r.snr_max, r.start_err_max, r.cfo_err_max);
    CHECK(r.ok == r.sent, "awgn 5 dB lost %u", r.sent - r.ok);
    CHECK(r.false_ok == 0, "awgn false frames");
    CHECK(r.start_err_max <= 1, "burst start error %ld samples", r.start_err_max);

    sc.noise_var = esn0_to_var(PROF1, 20.0);
    sc.seed = 44;
    r = run_stream(&sc);
    printf("awgn 20 dB: ok %u/%u snr %.1f..%.1f start_err %ld cfo_err %.1f\n",
           r.ok, r.sent, r.snr_min, r.snr_max, r.start_err_max, r.cfo_err_max);
    CHECK(r.ok == r.sent, "awgn 20 dB lost %u", r.sent - r.ok);
    CHECK(r.snr_min > 18.5 && r.snr_max < 21.5, "snr estimate %.1f..%.1f",
          r.snr_min, r.snr_max);
    CHECK(r.start_err_max <= 1, "burst start error %ld samples", r.start_err_max);
    CHECK(r.cfo_err_max < 30, "CFO estimate error %.1f Hz", r.cfo_err_max);

    /* below the cliff: frames get lost, never a false CRC-good frame */
    sc.noise_var = esn0_to_var(PROF1, 2.0);
    sc.seed = 42;
    r = run_stream(&sc);
    printf("awgn 2 dB:  ok %u/%u crc_fail %u false %u\n", r.ok, r.sent,
           r.crc_fail, r.false_ok);
    CHECK(r.ok < r.sent, "2 dB should lose frames");
    CHECK(r.ok > 0, "2 dB should not lose all frames");
    CHECK(r.false_ok == 0, "false CRC-good frame in noise");

    /* noise only, 20 s: no frame, and only a few false headers */
    const struct fart_phy_profile *pr = fart_phy_profile_get(PROF1);
    struct fart_phy_config cfg = { .profile = PROF1 };
    fart_phy_t *p = fart_phy_create(&cfg);
    uint64_t s = 43;
    size_t n = 20 * (size_t)pr->sample_rate;
    fart_cf32_t *buf = malloc(n * sizeof(*buf));
    for (size_t i = 0; i < n; i++)
        buf[i] = rng_cgauss(&s, 1.0);
    p->ops->receive(p, buf, n, 0);
    struct fart_phy_stats st;
    fart_phy_get_stats(p, &st);
    printf("noise only 20 s: detections %llu header errors %llu frames %llu\n",
           (unsigned long long)st.detected,
           (unsigned long long)st.header_errors,
           (unsigned long long)(st.crc_ok + st.crc_fail));
    CHECK(st.crc_ok + st.crc_fail == 0, "frames from pure noise");
    CHECK(st.detected <= 20, "too many false detections: %llu",
          (unsigned long long)st.detected);
    CHECK(!p->ops->rx_busy(p), "busy in noise");
    free(buf);
    p->ops->destroy(p);
}

static void test_cfo(void)
{
    /* +-3 kHz at 20.8 kBd */
    static const unsigned ids[] = { PROF1 };
    for (unsigned j = 0; j < 1; j++) {
        const struct fart_phy_profile *pr =
            fart_phy_profile_get(ids[j]);
        double rs = (double)pr->sample_rate / pr->k;
        for (int i = -2; i <= 2; i++) {
            double f = i * 0.072 * rs; /* 1.5 kHz steps on the 25 kHz one */
            struct stream_cfg sc = { .profile = ids[j], .frames = 100,
                                     .len_min = 1, .len_max = 256,
                                     .gap_min = 100, .gap_max = 1000,
                                     .chunk = 4096, .seed = 50 + i,
                                     .noise_var = esn0_to_var(ids[j], 9.0),
                                     .cfo_hz = f };
            struct stream_result r = run_stream(&sc);
            printf("profile %u cfo %+.0f Hz: ok %u/%u cfo_err %.1f Hz\n",
                   ids[j], f, r.ok, r.sent, r.cfo_err_max);
            CHECK(r.ok == r.sent, "cfo %+.0f lost %u", f, r.sent - r.ok);
            CHECK(r.cfo_err_max < 0.004 * rs, "CFO estimate error %.1f Hz",
                  r.cfo_err_max);
        }
    }
}

/* Fractional start and sample clock offset of the transmitter. */
struct cnt_ctx {
    unsigned ok, crc_fail;
    uint8_t last_id;
    fart_sample_t last_start;
};

static void cnt_cb(void *user, const uint8_t *f, size_t len,
                   const struct fart_phy_rx_meta *m)
{
    struct cnt_ctx *c = user;
    if (m->crc_ok)
        c->ok++;
    else
        c->crc_fail++;
    c->last_id = m->phy_id;
    c->last_start = m->start;
}

static void test_timing(void)
{
    static const unsigned ids[] = { PROF1 };
    static const double ppm[] = { 0, 0, 0, 40, -40 };
    static const double dly[] = { 0.25, 0.5, 0.75, 0.3, 0.6 };
    for (unsigned j = 0; j < 1; j++) {
        const struct fart_phy_profile *pr =
            fart_phy_profile_get(ids[j]);
        struct cnt_ctx c = { 0 };
        struct fart_phy_config cfg = { .profile = ids[j], .rx_cb = cnt_cb,
                                       .rx_user = &c };
        fart_phy_t *p = fart_phy_create(&cfg);
        uint64_t s = 91 + j;
        size_t len = pr->max_frame_len;
        size_t a = p->ops->airtime(p, len), lead = 300, n = lead + a + 300;
        uint8_t *fr = malloc(len);
        fart_cf32_t *x = malloc(a * sizeof(*x));
        fart_cf32_t *y = malloc(n * sizeof(*y));
        fart_sample_t t = 0;
        for (unsigned i = 0; i < 5; i++) {
            unsigned before = c.ok;
            rng_bytes(&s, fr, len);
            p->ops->modulate(p, fr, len, x, a);
            memset(y, 0, n * sizeof(*y));
            frac_resample(x, a, dly[i], ppm[i], y + lead, a + 200);
            add_awgn(&s, y, n, esn0_to_var(ids[j], 10.0));
            p->ops->receive(p, y, n, t);
            long e = (long)c.last_start - (long)(t + lead);
            printf("profile %u delay %.2f clock %+.0f ppm, %zu B: %s, start "
                   "%+ld\n", ids[j], dly[i], ppm[i], len,
                   c.ok == before + 1 ? "ok" : "LOST", e);
            CHECK(c.ok == before + 1, "profile %u delay %.2f ppm %.0f lost",
                  ids[j], dly[i], ppm[i]);
            CHECK(e >= 0 && e <= 1, "start %+ld", e);
            t += n;
        }
        free(fr);
        free(x);
        free(y);
        p->ops->destroy(p);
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
    struct fart_phy_config cfg = { .profile = PROF1, .rx_cb = coll_cb,
                                   .rx_user = &c };
    fart_phy_t *p = fart_phy_create(&cfg);
    const struct fart_phy_profile *pr = fart_phy_profile_get(PROF1);
    uint64_t s = 61;
    uint8_t a[256], b[256];
    size_t cap = 2 * p->ops->airtime(p, 256) + 4000;
    fart_cf32_t *x = malloc(cap * sizeof(*x));
    fart_cf32_t *y = malloc(cap * sizeof(*y));
    unsigned trials = 1000, ok_a = 0, ok_b = 0, fails = 0, falses = 0;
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
        add_awgn(&s, x, n, esn0_to_var(PROF1, 25.0));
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
    CHECK(!p->ops->rx_busy(p), "busy after the collisions");
    free(x);
    free(y);
    p->ops->destroy(p);
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void test_gap(void)
{
    struct cnt_ctx c = { 0 };
    struct fart_phy_config cfg = { .profile = PROF1, .rx_cb = cnt_cb,
                                   .rx_user = &c };
    fart_phy_t *p = fart_phy_create(&cfg);
    const struct fart_phy_profile *pr = fart_phy_profile_get(PROF1);
    uint8_t fr[200];
    uint64_t s = 71;
    rng_bytes(&s, fr, sizeof(fr));
    size_t a = p->ops->airtime(p, sizeof(fr));
    size_t lead = 500, n = lead + a + 500;
    fart_cf32_t *x = calloc(n, sizeof(*x));
    p->ops->modulate(p, fr, sizeof(fr), x + lead, a);
    add_awgn(&s, x, n, esn0_to_var(PROF1, 15.0));
    size_t half = lead + a / 2;
    fart_sample_t t = 0;

    CHECK(!p->ops->rx_busy(p), "busy before any input");
    /* 1: explicit rx_gap in the middle, stream continues */
    p->ops->receive(p, x, half, t);
    CHECK(p->ops->rx_busy(p), "not busy in the middle of a burst");
    p->ops->rx_gap(p);
    CHECK(!p->ops->rx_busy(p), "busy after rx_gap");
    p->ops->receive(p, x + half, n - half, t + half);
    t += n;
    CHECK(c.ok == 0 && c.crc_fail == 0, "frame across rx_gap decoded");
    CHECK(!p->ops->rx_busy(p), "busy after the burst");

    /* 2: sample index jump without rx_gap (blanked block) */
    p->ops->receive(p, x, half, t);
    t += half + 10000;
    p->ops->receive(p, x + half, n - half, t);
    t += n - half;
    CHECK(c.ok == 0 && c.crc_fail == 0, "frame across index jump decoded");

    /* 3: a gap just before a burst: the burst decodes when the whole
     * sync word is after the gap */
    p->ops->receive(p, x, lead - 1, t);
    p->ops->rx_gap(p);
    p->ops->receive(p, x + lead - 1, n - (lead - 1), t + lead - 1);
    t += n;
    CHECK(c.ok == 1, "frame right after a gap not decoded (%u)", c.ok);
    struct fart_phy_stats st;
    fart_phy_get_stats(p, &st);
    CHECK(st.gaps == 3, "gap counter %llu", (unsigned long long)st.gaps);

    /* rx_gap clears a few small buffers. The mean time per call is
     * printed, so that changes to this path can be compared. */
    double t0 = now_s();
    for (int i = 0; i < 1000; i++)
        p->ops->rx_gap(p);
    double per = (now_s() - t0) / 1000;
    printf("rx_gap: ok %u crc_fail %u, %.2f us per call\n", c.ok, c.crc_fail,
           per * 1e6);
    CHECK(per < 200e-6, "rx_gap takes %.1f us", per * 1e6);

    /* rx_busy: true from the end of the sync word to the burst end */
    struct cnt_ctx c2 = { 0 };
    cfg.rx_user = &c2;
    fart_phy_t *q = fart_phy_create(&cfg);
    size_t first = 0, last = 0;
    for (size_t i = 0; i < n; i++) {
        q->ops->receive(q, &x[i], 1, i);
        if (q->ops->rx_busy(q)) {
            if (!first)
                first = i;
            last = i;
        }
    }
    printf("rx_busy: from %+ld (%.1f symbols) to %+ld samples relative to "
           "burst start/end\n", (long)first - (long)lead,
           ((double)first - (double)lead) / pr->k,
           (long)last - (long)(lead + a));
    CHECK(c2.ok == 1, "burst in single samples not decoded");
    CHECK(first > lead && first < lead + 56 * pr->k, "busy start %zu", first);
    CHECK(last + 1 == lead + a, "busy end %zu", last);
    q->ops->destroy(q);
    free(x);
    p->ops->destroy(p);
}

/* A receiver decodes the bursts of its profile with either payload code
 * (the code bit of the PHY header), and no burst of a linear profile at
 * the same sample rate. */
static void test_family(void)
{
    static const struct { unsigned id; int code; bool ok; } tx[] = {
        { PROF1, FART_PHY_CODE_CONV, true },
        { PROF1, FART_PHY_CODE_LDPC, true },
        { 2, FART_PHY_CODE_LDPC, false },   /* qpsk-25k-r34, 62.5 kS/s */
    };
    struct cnt_ctx c = { 0 };
    struct fart_phy_config cfg = { .profile = PROF1, .rx_cb = cnt_cb,
                                   .rx_user = &c };
    fart_phy_t *rx = fart_phy_create(&cfg);
    uint8_t fr[300];
    uint64_t s = 81;
    fart_sample_t t = 0;
    for (unsigned i = 0; i < sizeof(tx) / sizeof(tx[0]); i++) {
        struct fart_phy_config tc = { .profile = tx[i].id };
        fart_phy_t *p = fart_phy_create(&tc);
        CHECK(fart_phy_set_code(p, tx[i].code) == 0, "code %d", tx[i].code);
        rng_bytes(&s, fr, sizeof(fr));
        size_t a = p->ops->airtime(p, sizeof(fr)), n = a + 600;
        fart_cf32_t *x = calloc(n, sizeof(*x));
        p->ops->modulate(p, fr, sizeof(fr), x + 300, a);
        add_awgn(&s, x, n, esn0_to_var(PROF1, 15.0));
        unsigned before = c.ok;
        rx->ops->receive(rx, x, n, t);
        t += n;
        if (tx[i].ok)
            CHECK(c.ok == before + 1 && c.last_id == tx[i].id,
                  "burst of profile %u code %d: ok %u id %u", tx[i].id,
                  tx[i].code, c.ok - before, c.last_id);
        else
            CHECK(c.ok == before, "burst of profile %u decoded", tx[i].id);
        CHECK(!rx->ops->rx_busy(rx), "busy after the burst");
        free(x);
        p->ops->destroy(p);
    }
    printf("family: profile %u decoded its bursts with both codes: %u\n",
           PROF1, c.ok);
    rx->ops->destroy(rx);
}

static void expect_all(const char *what, const struct stream_cfg *sc)
{
    struct stream_result r = run_stream(sc);
    printf("%-30s sent %4u ok %4u crc_fail %u false %u dup %u start_err %ld\n",
           what, r.sent, r.ok, r.crc_fail, r.false_ok, r.dup, r.start_err_max);
    CHECK(r.ok == r.sent, "%s: lost %u frames", what, r.sent - r.ok);
    CHECK(r.crc_fail == 0, "%s: crc failures", what);
    CHECK(r.false_ok == 0 && r.dup == 0, "%s: false or duplicate", what);
    CHECK(r.start_err_max <= 1, "%s: burst start error %ld samples", what, r.start_err_max);
    CHECK(r.end_err_max == 0, "%s: end != start + airtime", what);
}

static void test_stream(void)
{
    /* back to back with noise, and every block size */
    struct stream_cfg sc = { .profile = PROF1, .frames = 300, .len_min = 1,
                             .len_max = 128, .gap_min = 0, .gap_max = 6,
                             .chunk = 4096, .seed = 21,
                             .noise_var = esn0_to_var(PROF1, 12.0) };
    expect_all("back to back, gap 0..2 sym", &sc);
    static const size_t chunks[] = { 1, 7, 128, 4096, 100000 };
    for (unsigned i = 0; i < 5; i++) {
        char name[64];
        snprintf(name, sizeof(name), "chunk %zu", chunks[i]);
        sc = (struct stream_cfg){ .profile = PROF1, .frames = 100,
                                  .len_min = 1, .len_max = 200, .gap_min = 0,
                                  .gap_max = 500, .chunk = chunks[i],
                                  .seed = 31 + i,
                                  .noise_var = esn0_to_var(PROF1, 12.0) };
        expect_all(name, &sc);
    }
}

/*
 * The end of a burst must not look like the start of a new one. The
 * detector and the verify step compare their correlation with the
 * power in their window. Just after a burst the window holds a few
 * strong symbols and then noise: when these few symbols agree with the
 * start of the sync word, the ratio is high. The receiver must reject
 * such a candidate, else each short frame (ACK) has a chance of a few
 * percent to leave a "header error" and 5 ms of false carrier sense
 * behind. Seen on the LinHT units: 8 in 378 bursts.
 *
 * A burst that lost its first symbols must still decode: the same check
 * must not reject it.
 */
static void test_burst_end(void)
{
    static const unsigned ids[] = { PROF1 };
    for (unsigned j = 0; j < 1; j++) {
        struct cnt_ctx c = { 0 };
        struct fart_phy_config cfg = { .profile = ids[j], .rx_cb = cnt_cb,
                                       .rx_user = &c };
        fart_phy_t *p = fart_phy_create(&cfg);
        const struct fart_phy_profile *pr =
            fart_phy_profile_get(ids[j]);
        struct fart_phy_stats st;
        uint64_t s = 91 + j;
        uint8_t fr[64];
        const unsigned frames = 3000;
        size_t cap = p->ops->airtime(p, sizeof(fr)) + 400 * pr->k;
        fart_cf32_t *x = malloc(cap * sizeof(*x));
        fart_sample_t t = 0;

        for (unsigned i = 0; i < frames; i++) {
            /* short frames, as ACK (13 bytes) and small DATA frames */
            size_t len = i % 2 ? 13 : rng_range(&s, 1, sizeof(fr));
            size_t a = p->ops->airtime(p, len);
            size_t lead = 60 * pr->k, n = lead + a + 300 * pr->k;
            rng_bytes(&s, fr, len);
            memset(x, 0, n * sizeof(*x));
            p->ops->modulate(p, fr, len, x + lead, a);
            add_awgn(&s, x, n, esn0_to_var(ids[j], 17.0));
            p->ops->receive(p, x, n, t);
            t += n;
        }
        fart_phy_get_stats(p, &st);
        printf("burst end, profile %u: %u bursts, ok %u, detected %llu, "
               "header errors %llu\n", ids[j], frames, c.ok,
               (unsigned long long)st.detected,
               (unsigned long long)st.header_errors);
        CHECK(c.ok == frames, "profile %u: lost %u", ids[j], frames - c.ok);
        /* Before the check in the verify step: 2 % (61 to 64 of 3000).
         * With it: at most 4 of 3000; the limit is 0.2 %. */
        CHECK(st.header_errors <= frames / 500, "profile %u: %llu false "
              "bursts at the end of a burst", ids[j],
              (unsigned long long)st.header_errors);
        CHECK(st.detected == frames + st.header_errors, "profile %u: "
              "detected %llu", ids[j], (unsigned long long)st.detected);
        /* the first 18 symbols of the burst are missing (a late
         * receiver, or a hole in the transmitter): the frame decodes */
        unsigned before = c.ok, cut_ok = 0;
        for (unsigned i = 0; i < 200; i++) {
            size_t len = 13;
            size_t a = p->ops->airtime(p, len);
            size_t lead = 60 * pr->k, n = lead + a + 300 * pr->k;
            rng_bytes(&s, fr, len);
            memset(x, 0, n * sizeof(*x));
            p->ops->modulate(p, fr, len, x + lead, a);
            memset(x + lead, 0, 18 * pr->k * sizeof(*x));
            add_awgn(&s, x, n, esn0_to_var(ids[j], 17.0));
            p->ops->receive(p, x, n, t);
            t += n;
        }
        cut_ok = c.ok - before;
        printf("burst start cut by 18 symbols, profile %u: ok %u of 200\n",
               ids[j], cut_ok);
        CHECK(cut_ok >= 190, "profile %u: bursts with a cut start: %u of "
              "200", ids[j], cut_ok);
        free(x);
        p->ops->destroy(p);
    }
}

int main(void)
{
    test_kernels();
    test_awgn();
    test_cfo();
    test_timing();
    test_collision();
    test_gap();
    test_family();
    test_stream();
    test_burst_end();
    if (test_failures)
        fprintf(stderr, "%d failures\n", test_failures);
    return test_failures ? 1 : 0;
}
