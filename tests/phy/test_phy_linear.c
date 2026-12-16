/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Linear burst profiles (QPSK, 16QAM, 64QAM, 256QAM; src/phy/lphy.c): profile
 * parameters, level of the burst, soft decoding, AWGN, EVM and SNR estimates, carrier
 * offset, sample timing and clock offset, multipath with and without
 * the equaliser, collisions, rx_gap(), carrier sense and bursts of
 * another profile of the family.
 */
#include <time.h>

#include "phy_test_util.h"

#define NQPSK   2u    /* qpsk-25k-r34   */
#define NQAM16  4u    /* qam16-25k-r34  */
#define NQAM64  5u    /* qam64-25k-r34  */
#define NQAM256 6u    /* qam256-25k-r34 */
#define QPSK12  7u    /* qpsk-110k-r12  */
#define QAM16   10u   /* qam16-110k-r34 */
#define QAM64   11u   /* qam64-110k-r34 */
#define QAM64H  12u   /* qam64-110k-r56 */
#define QAM256  13u   /* qam256-110k-r34 */
#define FIRST   2u
#define LAST    15u

static double esn0_to_var(unsigned profile, double esn0_db)
{
    return fart_phy_profile_symbol_energy(profile) / pow(10.0, esn0_db / 10.0);
}

static double sps_of(unsigned profile)
{
    return fart_phy_linear_profile_get(profile)->sps16 / 16.0;
}

struct cnt_ctx {
    unsigned ok, crc_fail;
    uint8_t last_id;
    fart_sample_t start, end;
    float snr, evm, cfo, rssi;
    const uint8_t *expect;
    size_t expect_len;
    unsigned wrong;
};

static void cnt_cb(void *user, const uint8_t *f, size_t len,
                   const struct fart_phy_rx_meta *m)
{
    struct cnt_ctx *c = user;
    if (!m->crc_ok) {
        c->crc_fail++;
        return;
    }
    if (c->expect && (len != c->expect_len || memcmp(f, c->expect, len) != 0))
        c->wrong++;
    c->ok++;
    c->last_id = m->phy_id;
    c->start = m->start;
    c->end = m->end;
    c->snr = m->snr_db;
    c->evm = m->evm_db;
    c->cfo = m->cfo_hz;
    c->rssi = m->rssi_db;
}

/* One path of the test channel, relative to the first path. */
struct path {
    double delay_sym, gain_db, phase_deg;
};

struct chan {
    double esn0_db;      /* of the first path; 0 = no noise */
    double cfo_hz;
    double delay;        /* samples, a fraction is allowed */
    double ppm;
    struct path echo[2];
    unsigned n_echo;
};

/*
 * Send `frames` bursts of `len` bytes from a transmitter of profile tx
 * through the channel to the receiver p (profile rx). Returns the number
 * of good frames; c collects the callbacks.
 */
static unsigned run_bursts(fart_phy_t *p, unsigned rx, unsigned tx,
                           struct cnt_ctx *c, const struct chan *ch,
                           unsigned frames, size_t len, uint64_t seed,
                           fart_sample_t *t)
{
    const struct fart_phy_profile *pr = fart_phy_profile_get(rx);
    struct fart_phy_config tc = { .profile = tx };
    fart_phy_t *q = fart_phy_create(&tc);
    double sps = sps_of(rx), ph = 0;
    size_t a = q->ops->airtime(q, len), lead = 300, tail = 200;
    size_t n = lead + a + tail;
    fart_cf32_t *x = malloc(a * sizeof(*x));
    fart_cf32_t *y = malloc(n * sizeof(*y));
    fart_cf32_t *e = malloc(n * sizeof(*e));
    uint8_t *fr = malloc(len);
    unsigned before = c->ok;
    for (unsigned f = 0; f < frames; f++) {
        rng_bytes(&seed, fr, len);
        c->expect = fr;
        c->expect_len = len;
        q->ops->modulate(q, fr, len, x, a);
        frac_resample(x, a, (double)lead + ch->delay, ch->ppm, y, n);
        for (unsigned k = 0; k < ch->n_echo; k++) {
            fart_cf32_t g = (fart_cf32_t)(
                pow(10.0, ch->echo[k].gain_db / 20.0) *
                cexp(I * M_PI * ch->echo[k].phase_deg / 180.0));
            frac_resample(x, a, (double)lead + ch->delay +
                                    ch->echo[k].delay_sym * sps,
                          ch->ppm, e, n);
            for (size_t i = 0; i < n; i++)
                y[i] += g * e[i];
        }
        apply_cfo(y, n, ch->cfo_hz, pr->sample_rate, &ph);
        if (ch->esn0_db != 0)
            add_awgn(&seed, y, n, esn0_to_var(tx, ch->esn0_db));
        p->ops->receive(p, y, n, *t);
        *t += n;
    }
    c->expect = NULL;
    free(x);
    free(y);
    free(e);
    free(fr);
    q->ops->destroy(q);
    return c->ok - before;
}

/* ------------------------------------------------------------------ */

static void test_profiles(void)
{
    for (unsigned id = 1; id <= fart_phy_profile_count(); id++) {
        const struct fart_phy_profile *pr = fart_phy_profile_get(id);
        const struct fart_phy_linear_profile *lin =
            fart_phy_linear_profile_get(id);
        bool linear = pr->framing == FART_PHY_FRAMING_LINEAR;
        CHECK(linear == (lin != NULL), "profile %u: linear parameters", id);
        CHECK(linear == (id >= FIRST && id <= LAST), "profile %u: id range", id);
        if (!linear) {
            CHECK(fart_phy_profile_symbol_energy(id) == (double)pr->k,
                  "profile %u: symbol energy", id);
            continue;
        }
        struct fart_phy_config cfg = { .profile = id };
        fart_phy_t *p = fart_phy_create(&cfg);
        CHECK(p != NULL, "create %u", id);
        if (!p)
            continue;
        struct fart_phy_info info;
        p->ops->get_info(p, &info);
        double rs = 16.0 * pr->sample_rate / lin->sps16;
        CHECK(fabs(info.symbol_rate - rs) < 1.0, "profile %u symbol rate", id);
        CHECK(fabs(lin->symbol_rate - rs) < 1.0, "profile %u table rate", id);
        CHECK(fabs(info.raw_bit_rate - rs * lin->bits_per_symbol) <
              1e-6 * rs * lin->bits_per_symbol,
              "profile %u raw bit rate", id);
        CHECK(pr->k == lin->sps16 / 16u, "profile %u k", id);
        CHECK(info.occupied_bw_hz < 1.25 * rs, "profile %u bandwidth", id);

        /* level: the mean is tx_rms, no sample is above full scale, and
         * only a few samples are limited */
        uint64_t s = 900 + id;
        size_t len = 1500, a = p->ops->airtime(p, len);
        fart_cf32_t *x = malloc(a * sizeof(*x));
        uint8_t *fr = malloc(len);
        double sum = 0, pk = 0;
        size_t cnt = 0, lim = 0;
        for (int f = 0; f < 20; f++) {
            rng_bytes(&s, fr, len);
            p->ops->modulate(p, fr, len, x, a);
            for (size_t i = 0; i < a; i++) {
                double pw = crealf(x[i]) * crealf(x[i]) +
                            cimagf(x[i]) * cimagf(x[i]);
                if (pw > pk)
                    pk = pw;
                if (pw > 0.9999)
                    lim++;
                if (i >= a / 20 && i < a - a / 20) {
                    sum += pw;
                    cnt++;
                }
            }
        }
        double mean_db = 10 * log10(sum / cnt);
        double want_db = 20 * log10(lin->tx_rms);
        printf("profile %u %-14s mean %.2f dBFS (table %.2f), peak %.2f "
               "dBFS, limited %zu of %zu samples\n", id, pr->name, mean_db,
               want_db, 10 * log10(pk), lim, 20 * a);
        CHECK(fabs(mean_db - want_db) < 0.2, "profile %u mean level", id);
        CHECK(pk <= 1.0 + 1e-5, "profile %u peak above full scale", id);
        CHECK((double)lim < 1e-4 * 20.0 * (double)a, "profile %u: %zu samples "
              "limited", id, lim);
        CHECK(fabs(fart_phy_profile_symbol_energy(id) -
                   lin->sps16 / 16.0 * lin->tx_rms * lin->tx_rms) < 1e-6,
              "profile %u symbol energy", id);
        free(x);
        free(fr);

        CHECK(fart_phy_linear_set_equaliser(p, 0, 0) != 0, "ff 0 accepted");
        CHECK(fart_phy_linear_set_equaliser(p, 4, 0) != 0, "even ff accepted");
        CHECK(fart_phy_linear_set_equaliser(p, 35, 0) != 0, "ff 35 accepted");
        CHECK(fart_phy_linear_set_equaliser(p, 7, 9) != 0, "fb 9 accepted");
        CHECK(fart_phy_linear_set_equaliser(p, 9, 2) == 0, "ff 9 fb 2 refused");
        p->ops->destroy(p);
    }
    struct fart_phy_config g = { .profile = 1 };
    fart_phy_t *p = fart_phy_create(&g);
    CHECK(fart_phy_linear_set_equaliser(p, 7, 0) != 0,
          "equaliser on a GMSK profile");
    p->ops->destroy(p);
}

/* Every linear profile has a convolutional code (payload.h; the soft
 * decoder is tested in test_phy_conv), but the profiles 12 and 15, whose
 * rate 5/6 is a rate of the LDPC code alone. */
static void test_profile_codes(void)
{
    for (unsigned id = FIRST; id <= LAST; id++) {
        const struct fart_phy_profile *pr = fart_phy_profile_get(id);
        CHECK(pr->fec == FART_PHY_FEC_CONV_R12 ||
              pr->fec == FART_PHY_FEC_CONV_R34 ||
              ((id == QAM64H || id == 15) && pr->fec == FART_PHY_FEC_LDPC_R56),
              "profile %u: code", id);
    }
}

/* Es/N0 of a 1 % PER for 256 bytes with the LDPC code (the default of
 * the linear profiles) is about 2.4 dB (7), 11.4 dB (10), 16.8 dB (11),
 * 4.7 dB (2) and 11.4 dB (4), 17 dB (5), 18.5 dB (12) and 23 dB (6,
 * 13); see fart-phytest point. */
static void test_awgn(void)
{
    static const struct {
        unsigned id;
        double good, bad;
    } t[] = { { QPSK12, 7.0, 1.0 }, { QAM16, 16.0, 10.0 },
              { QAM64, 21.5, 15.5 }, { NQPSK, 10.0, 3.0 },
              { NQAM16, 16.0, 10.0 }, { NQAM64, 21.5, 15.5 },
              { NQAM256, 28.0, 21.0 }, { QAM64H, 23.0, 17.0 },
              { QAM256, 28.0, 21.0 } };
    for (unsigned j = 0; j < sizeof(t) / sizeof(t[0]); j++) {
        struct stream_cfg sc = { .profile = t[j].id, .frames = 200,
                                 .len_min = 1, .len_max = 400,
                                 .gap_min = 100, .gap_max = 1000,
                                 .chunk = 4096, .seed = 41 + j,
                                 .noise_var = esn0_to_var(t[j].id, t[j].good) };
        struct stream_result r = run_stream(&sc);
        printf("profile %u awgn %.1f dB: ok %u/%u crc_fail %u false %u snr "
               "%.1f..%.1f start_err %ld cfo_err %.1f\n", t[j].id, t[j].good,
               r.ok, r.sent, r.crc_fail, r.false_ok, r.snr_min, r.snr_max,
               r.start_err_max, r.cfo_err_max);
        CHECK(r.ok == r.sent, "profile %u: lost %u", t[j].id, r.sent - r.ok);
        CHECK(r.false_ok == 0, "profile %u: false frames", t[j].id);
        CHECK(r.start_err_max <= 1, "profile %u: burst start error %ld samples", t[j].id,
              r.start_err_max);
        CHECK(r.snr_min > t[j].good - 2.5 && r.snr_max < t[j].good + 2.5,
              "profile %u: snr estimate %.1f..%.1f", t[j].id, r.snr_min,
              r.snr_max);

        /* below the cliff: frames get lost, never a false good frame */
        sc.noise_var = esn0_to_var(t[j].id, t[j].bad);
        sc.len_min = 200;
        sc.seed = 51 + j;
        r = run_stream(&sc);
        printf("profile %u awgn %.1f dB: ok %u/%u crc_fail %u false %u\n",
               t[j].id, t[j].bad, r.ok, r.sent, r.crc_fail, r.false_ok);
        CHECK(r.ok < r.sent, "profile %u: %.1f dB should lose frames",
              t[j].id, t[j].bad);
        CHECK(r.false_ok == 0, "profile %u: false frame", t[j].id);
    }

    /* noise only, 10 s: no frame, and only a few false headers, at both
     * symbol rates */
    static const unsigned nid[] = { QPSK12, NQAM16 };
    for (unsigned j = 0; j < 2; j++) {
        const struct fart_phy_profile *pr =
            fart_phy_profile_get(nid[j]);
        struct fart_phy_config cfg = { .profile = nid[j] };
        fart_phy_t *p = fart_phy_create(&cfg);
        uint64_t s = 43 + j;
        size_t n = 10 * (size_t)pr->sample_rate;
        fart_cf32_t *buf = malloc(n * sizeof(*buf));
        for (size_t i = 0; i < n; i++)
            buf[i] = rng_cgauss(&s, 1.0);
        p->ops->receive(p, buf, n, 0);
        struct fart_phy_stats st;
        fart_phy_get_stats(p, &st);
        printf("profile %u noise only 10 s: detections %llu header errors "
               "%llu frames %llu\n", nid[j],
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
}

/* EVM and SNR estimates, RSSI. */
static void test_estimates(void)
{
    static const unsigned ids[] = { QPSK12, QAM16, QAM64 };
    for (unsigned j = 0; j < 3; j++) {
        struct cnt_ctx c = { 0 };
        struct fart_phy_config cfg = { .profile = ids[j], .rx_cb = cnt_cb,
                                       .rx_user = &c };
        const struct fart_phy_linear_profile *lin =
            fart_phy_linear_profile_get(ids[j]);
        fart_phy_t *p = fart_phy_create(&cfg);
        fart_sample_t t = 0;
        struct chan ch = { 0 };
        unsigned ok = run_bursts(p, ids[j], ids[j], &c, &ch, 5, 300, 7, &t);
        printf("profile %u clean: ok %u evm %.1f dB snr %.1f dB rssi %.2f "
               "dBFS\n", ids[j], ok, c.evm, c.snr, c.rssi);
        CHECK(ok == 5, "profile %u clean", ids[j]);
        CHECK(c.evm < -38.0f, "profile %u clean evm %.1f", ids[j], c.evm);
        CHECK(c.snr == -c.evm, "snr is not -evm");
        CHECK(fabs(c.rssi - 20 * log10(lin->tx_rms)) < 0.5, "rssi %.2f",
              c.rssi);
        double sum = 0;
        ch.esn0_db = 24.0;
        c.ok = 0;
        for (int k = 0; k < 20; k++) {
            ok = run_bursts(p, ids[j], ids[j], &c, &ch, 1, 300, 70 + k, &t);
            CHECK(ok == 1, "profile %u at 24 dB", ids[j]);
            sum += c.evm;
        }
        printf("profile %u at 24 dB: mean evm %.2f dB\n", ids[j], sum / 20);
        CHECK(fabs(sum / 20 + 24.0) < 1.0, "profile %u evm %.2f at 24 dB",
              ids[j], sum / 20);
        CHECK(c.wrong == 0, "wrong frame content");
        p->ops->destroy(p);
    }
}

/* The header says the profile: one receiver for the whole family. */
static void test_family(void)
{
    static const struct {
        unsigned rx, tx0, tx1;
    } fam[] = { { QAM64, 7, 11 }, { NQPSK, 2, 4 } };
    for (unsigned j = 0; j < 2; j++) {
        struct cnt_ctx c = { 0 };
        struct fart_phy_config cfg = { .profile = fam[j].rx, .rx_cb = cnt_cb,
                                       .rx_user = &c };
        fart_phy_t *p = fart_phy_create(&cfg);
        fart_sample_t t = 0;
        struct chan ch = { .esn0_db = 30.0 };
        for (unsigned tx = fam[j].tx0; tx <= fam[j].tx1; tx++) {
            unsigned ok = run_bursts(p, fam[j].rx, tx, &c, &ch, 3, 700,
                                     80 + tx, &t);
            CHECK(ok == 3 && c.last_id == tx, "rx %u, burst of %u: ok %u id %u",
                  fam[j].rx, tx, ok, c.last_id);
        }
        CHECK(c.wrong == 0, "wrong frame content");
        printf("family: profile %u decoded bursts of %u..%u: %u\n", fam[j].rx,
               fam[j].tx0, fam[j].tx1, c.ok);
        /* a burst of the other symbol rate is not a frame */
        struct fart_phy_config oc = { .profile = j ? QPSK12 : NQPSK };
        fart_phy_t *o = fart_phy_create(&oc);
        uint8_t fr[100] = { 1, 2, 3 };
        size_t a = o->ops->airtime(o, sizeof(fr));
        fart_cf32_t *x = calloc(a + 500, sizeof(*x));
        o->ops->modulate(o, fr, sizeof(fr), x + 250, a);
        unsigned before = c.ok + c.crc_fail;
        p->ops->receive(p, x, a + 500, t);
        CHECK(c.ok + c.crc_fail == before, "burst of another family decoded");
        free(x);
        o->ops->destroy(o);
        p->ops->destroy(p);
    }
}

static void test_cfo(void)
{
    /* the range is +-1/4 of the symbol rate with 2.5 and 3 samples per
     * symbol (lag of the detector: 2 symbols) */
    static const unsigned ids[] = { QPSK12, QAM64, NQAM16 };
    static const double esn0[] = { 8.0, 23.0, 17.0 };
    for (unsigned j = 0; j < 3; j++) {
        double rs = fart_phy_linear_profile_get(ids[j])->symbol_rate;
        static const double rel[] = { -0.2, -0.05, 0.01, 0.2 };
        for (unsigned i = 0; i < 4; i++) {
            double f = rel[i];
            struct stream_cfg sc = { .profile = ids[j], .frames = 60,
                                     .len_min = 1, .len_max = 300,
                                     .gap_min = 100, .gap_max = 1000,
                                     .chunk = 4096, .seed = 300 + 10 * j + i,
                                     .noise_var = esn0_to_var(ids[j], esn0[j]),
                                     .cfo_hz = f * rs };
            struct stream_result r = run_stream(&sc);
            printf("profile %u cfo %+.0f Hz: ok %u/%u cfo_err %.1f Hz\n",
                   ids[j], sc.cfo_hz, r.ok, r.sent, r.cfo_err_max);
            CHECK(r.ok == r.sent, "profile %u cfo %+.0f Hz: lost %u", ids[j],
                  sc.cfo_hz, r.sent - r.ok);
            CHECK(r.false_ok == 0, "false frame");
            CHECK(r.cfo_err_max < 0.002 * rs, "profile %u cfo error %.1f Hz",
                  ids[j], r.cfo_err_max);
        }
    }
}

/* Fraction of a sample, and a transmitter clock that is 40 ppm off: the
 * longest burst moves by more than half a symbol. */
static void test_timing(void)
{
    static const unsigned ids[] = { QPSK12, QAM16, QAM64, NQAM16 };
    static const double esn0[] = { 8.0, 17.0, 23.0, 17.0 };
    static const double delay[] = { 0.0, 0.25, 0.5, 0.8 };
    static const double ppm[] = { 40.0, -40.0, 20.0, 0.0 };
    for (unsigned j = 0; j < 4; j++) {
        struct cnt_ctx c = { 0 };
        struct fart_phy_config cfg = { .profile = ids[j], .rx_cb = cnt_cb,
                                       .rx_user = &c };
        fart_phy_t *p = fart_phy_create(&cfg);
        fart_sample_t t = 0;
        for (unsigned i = 0; i < 4; i++) {
            struct chan ch = { .esn0_db = esn0[j], .delay = delay[i],
                               .ppm = ppm[i] };
            fart_sample_t t0 = t;
            unsigned ok = run_bursts(p, ids[j], ids[j], &c, &ch, 1, 1600,
                                     400 + 10 * j + i, &t);
            long err = (long)c.start - (long)(t0 + 300);
            printf("profile %u delay %.2f clock %+.0f ppm, 1600 B: %s, start "
                   "%+ld, snr %.1f dB\n", ids[j], delay[i], ppm[i],
                   ok ? "ok" : "LOST", err, c.snr);
            CHECK(ok == 1, "profile %u delay %.2f ppm %.0f lost", ids[j],
                  delay[i], ppm[i]);
            CHECK(labs(err) <= 1, "burst start error %ld samples", err);
            CHECK(c.snr > esn0[j] - 2.0, "profile %u ppm %.0f: snr %.1f",
                  ids[j], ppm[i], c.snr);
        }
        CHECK(c.wrong == 0, "wrong frame content");
        p->ops->destroy(p);
    }
}

/*
 * Two paths. The equaliser (default taps) decodes what one complex gain
 * (--eq 1) does not.
 */
static void test_multipath(void)
{
    static const struct {
        unsigned id;
        double esn0;
        struct path e;
    } t[] = {
        { QPSK12, 6.0, { 1.0, -2.0, 180.0 } },
        { QAM16, 24.0, { 0.5, -6.0, 90.0 } },
        { QAM16, 24.0, { 1.0, -8.0, 30.0 } },
        { QAM64, 30.0, { 0.5, -8.0, 200.0 } },
        { NQAM16, 24.0, { 1.5, -8.0, 120.0 } },
    };
    for (unsigned j = 0; j < sizeof(t) / sizeof(t[0]); j++) {
        unsigned ok[2];
        float snr[2] = { 0, 0 };
        for (unsigned eq = 0; eq < 2; eq++) {
            struct cnt_ctx c = { 0 };
            struct fart_phy_config cfg = { .profile = t[j].id, .rx_cb = cnt_cb,
                                           .rx_user = &c };
            fart_phy_t *p = fart_phy_create(&cfg);
            if (!eq)
                CHECK(fart_phy_linear_set_equaliser(p, 1, 0) == 0, "eq off");
            fart_sample_t ts = 0;
            struct chan ch = { .esn0_db = t[j].esn0, .delay = 0.3,
                               .echo = { t[j].e }, .n_echo = 1 };
            ok[eq] = run_bursts(p, t[j].id, t[j].id, &c, &ch, 40, 500,
                                500 + j, &ts);
            snr[eq] = c.snr;
            CHECK(c.wrong == 0, "wrong frame content");
            p->ops->destroy(p);
        }
        printf("profile %u, echo %.1f symbols %.0f dB %.0f deg, Es/N0 %.0f "
               "dB: ok %u/40 without, %u/40 with the equaliser (snr %.1f "
               "dB)\n", t[j].id, t[j].e.delay_sym, t[j].e.gain_db,
               t[j].e.phase_deg, t[j].esn0, ok[0], ok[1], snr[1]);
        CHECK(ok[1] == 40, "profile %u echo %u: equaliser lost %u", t[j].id,
              j, 40 - ok[1]);
        CHECK(ok[0] < 20, "profile %u echo %u: %u frames without the "
              "equaliser", t[j].id, j, ok[0]);
    }
}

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
    static const unsigned ids[] = { QPSK12, QAM16 };
    for (unsigned j = 0; j < 2; j++) {
        struct coll_ctx c;
        struct fart_phy_config cfg = { .profile = ids[j], .rx_cb = coll_cb,
                                       .rx_user = &c };
        fart_phy_t *p = fart_phy_create(&cfg);
        const struct fart_phy_profile *pr =
            fart_phy_profile_get(ids[j]);
        uint64_t s = 61 + j;
        uint8_t a[256], b[256];
        size_t cap = 2 * p->ops->airtime(p, 256) + 4000;
        fart_cf32_t *x = malloc(cap * sizeof(*x));
        fart_cf32_t *y = malloc(cap * sizeof(*y));
        unsigned trials = 600, ok_a = 0, ok_b = 0, fails = 0, falses = 0;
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
            add_awgn(&s, x, n, esn0_to_var(ids[j], 30.0));
            p->ops->receive(p, x, n, t);
            t += n;
            ok_a += c.ok_a;
            ok_b += c.ok_b;
            fails += c.crc_fail;
            falses += c.false_ok;
        }
        printf("profile %u collisions %u: A ok %u, B ok %u, crc_fail %u, "
               "false %u\n", ids[j], trials, ok_a, ok_b, fails, falses);
        CHECK(falses == 0, "false CRC-good frame in collisions");
        CHECK(ok_a + ok_b < 2 * trials, "collisions had no effect");
        CHECK(!p->ops->rx_busy(p), "busy after the collisions");
        free(x);
        free(y);
        p->ops->destroy(p);
    }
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
    struct fart_phy_config cfg = { .profile = QAM16, .rx_cb = cnt_cb,
                                   .rx_user = &c };
    fart_phy_t *p = fart_phy_create(&cfg);
    double sps = sps_of(QAM16);
    uint8_t fr[200];
    uint64_t s = 71;
    rng_bytes(&s, fr, sizeof(fr));
    size_t a = p->ops->airtime(p, sizeof(fr));
    size_t lead = 500, n = lead + a + 500;
    fart_cf32_t *x = calloc(n, sizeof(*x));
    p->ops->modulate(p, fr, sizeof(fr), x + lead, a);
    add_awgn(&s, x, n, esn0_to_var(QAM16, 22.0));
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

    /* 3: a gap just before a burst */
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
           ((double)first - (double)lead) / sps,
           (long)last - (long)(lead + a));
    CHECK(c2.ok == 1, "burst in single samples not decoded");
    CHECK(c2.start == lead && c2.end == lead + a, "start %llu end %llu",
          (unsigned long long)c2.start, (unsigned long long)c2.end);
    CHECK(first > lead && (double)first < (double)lead + 84.0 * sps,
          "busy start %zu", first);
    CHECK(last + 1 == lead + a, "busy end %zu", last);
    q->ops->destroy(q);
    free(x);
    p->ops->destroy(p);
}

/* Back to back bursts and small receive() blocks. */
static void test_stream(void)
{
    static const unsigned ids[] = { QPSK12, QAM64, NQAM16 };
    for (unsigned j = 0; j < 3; j++) {
        unsigned gap2 = fart_phy_linear_profile_get(ids[j])->sps16 / 8u;
        struct stream_cfg sc = { .profile = ids[j], .frames = 200,
                                 .len_min = 1, .len_max = 128, .gap_min = 0,
                                 .gap_max = gap2, .chunk = 4096,
                                 .seed = 21 + j };
        struct stream_result r = run_stream(&sc);
        printf("profile %u back to back: ok %u/%u crc_fail %u false %u dup %u "
               "start_err %ld end_err %ld\n", ids[j], r.ok, r.sent,
               r.crc_fail, r.false_ok, r.dup, r.start_err_max, r.end_err_max);
        CHECK(r.ok == r.sent && r.crc_fail == 0 && r.false_ok == 0 &&
              r.dup == 0, "profile %u back to back", ids[j]);
        CHECK(r.start_err_max <= 1 && r.end_err_max == 0, "burst limits");
        static const size_t chunks[] = { 1, 7, 128 };
        for (unsigned i = 0; i < 3; i++) {
            sc = (struct stream_cfg){ .profile = ids[j], .frames = 60,
                                      .len_min = 1, .len_max = 200,
                                      .gap_min = 0, .gap_max = 500,
                                      .chunk = chunks[i],
                                      .seed = 31 + 10 * j + i };
            r = run_stream(&sc);
            CHECK(r.ok == r.sent && r.crc_fail == 0 && r.false_ok == 0 &&
                  r.dup == 0, "profile %u chunk %zu: ok %u/%u", ids[j],
                  chunks[i], r.ok, r.sent);
            CHECK(r.start_err_max <= 1 && r.end_err_max == 0, "burst limits");
        }
    }
}

int main(void)
{
    test_profiles();
    test_profile_codes();
    test_awgn();
    test_estimates();
    test_family();
    test_cfo();
    test_timing();
    test_multipath();
    test_collision();
    test_gap();
    test_stream();
    if (test_failures)
        fprintf(stderr, "%d failures\n", test_failures);
    return test_failures ? 1 : 0;
}
