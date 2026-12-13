/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Tests of the payload coding of the burst profiles: the LDPC code
 * (vectors, all lifting sizes, the two decoder kernels), the code switch
 * of the PHY on air, the bit error rate estimate and the Chase combining.
 */
#include "phy_test_util.h"

#include "fart/mac.h"
#include "harq.h"
#include "ldpc.h"
#include "payload.h"
#include "pfec.h"
#include "softber.h"

static uint32_t fnv1a(const uint8_t *d, size_t n)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++)
        h = (h ^ d[i]) * 16777619u;
    return h;
}

/* ------------------------------------------------------------------ */
/* LDPC                                                                */

/* The base graph that the build made from the 3GPP archive
 * (src/phy/CMakeLists.txt). The hash pins version 15.2.0 of
 * TS 38.212: another version of the specification or a change of the
 * generator that alters any element fails here before the code vectors
 * below fail. */
static void test_base_graph(void)
{
    static const struct {
        uint8_t row, col;
        uint16_t v[8];
    } bg[] = {
#include "ldpc_bg2.inc"
    };
    size_t n = sizeof bg / sizeof bg[0];
    CHECK(n == FART_LDPC_EDGES, "base graph: %zu elements", n);
    if (n != FART_LDPC_EDGES)
        return;
    static const uint16_t first[8] = { 9, 174, 0, 72, 3, 156, 143, 145 };
    static const uint16_t row41[8] = { 118, 60, 55, 81, 19, 8, 167, 230 };
    CHECK(bg[0].row == 0 && bg[0].col == 0 &&
          memcmp(bg[0].v, first, sizeof first) == 0, "base graph (0,0)");
    CHECK(bg[n - 2].row == 41 && bg[n - 2].col == 11 &&
          memcmp(bg[n - 2].v, row41, sizeof row41) == 0, "base graph (41,11)");
    uint8_t buf[FART_LDPC_EDGES * 18];
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        buf[k++] = bg[i].row;
        buf[k++] = bg[i].col;
        for (unsigned s = 0; s < 8; s++) {
            buf[k++] = (uint8_t)(bg[i].v[s] >> 8);
            buf[k++] = (uint8_t)bg[i].v[s];
        }
    }
    uint32_t h = fnv1a(buf, k);
    CHECK(h == 0xeb0b4ee4u, "base graph hash %08x", h);
}

static void test_plan(void)
{
    static const struct {
        size_t bits;
        int rate;
        unsigned ncw, k, kb, z, set, rows, e;
    } v[] = {
        { 40, FART_LDPC_R12, 1, 40, 6, 7, 3, 8, 80 },
        { 288, FART_LDPC_R34, 1, 288, 8, 36, 4, 5, 384 },
        { 2080, FART_LDPC_R34, 1, 2080, 10, 208, 6, 6, 2774 },
        { 3840, FART_LDPC_R12, 1, 3840, 10, 384, 1, 12, 7680 },
        { 3848, FART_LDPC_R12, 2, 1924, 10, 208, 6, 12, 3848 },
        { 12832, FART_LDPC_R34, 4, 3208, 10, 352, 5, 6, 4278 },
        { 12032, FART_LDPC_R56, 4, 3008, 10, 320, 2, 4, 3610 },
    };
    for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
        struct fart_ldpc_plan pl;
        CHECK(fart_ldpc_plan(v[i].bits, v[i].rate, &pl) == 0, "plan %zu", i);
        CHECK(pl.ncw == v[i].ncw && pl.k == v[i].k && pl.kb == v[i].kb &&
              pl.z == v[i].z && pl.set == v[i].set && pl.rows == v[i].rows &&
              pl.e == v[i].e && pl.tx_bits == (size_t)pl.ncw * pl.e,
              "plan %zu: C %u K %u Kb %u Z %u set %u rows %u E %u", i, pl.ncw,
              pl.k, pl.kb, pl.z, pl.set, pl.rows, pl.e);
    }
    struct fart_ldpc_plan pl;
    CHECK(fart_ldpc_plan(0, FART_LDPC_R12, &pl) != 0, "plan: no bits");
    CHECK(fart_ldpc_plan(100, 9, &pl) != 0, "plan: bad rate");
    /* the longest frame has the most coded bits (buffer sizes) */
    static const int rates[] = { FART_LDPC_R12, FART_LDPC_R34, FART_LDPC_R56 };
    for (size_t ri = 0; ri < sizeof(rates) / sizeof(rates[0]); ri++) {
        int rate = rates[ri];
        size_t top = 0;
        for (size_t len = 1; len <= 1600; len++) {
            fart_ldpc_plan(8 * (len + 4), rate, &pl);
            CHECK(pl.tx_bits >= top, "rate %d len %zu: fewer bits", rate, len);
            if (pl.tx_bits > top)
                top = pl.tx_bits;
        }
    }
}

/* Encoder vectors: the hash of the coded bits of a fixed message. */
static void test_vectors(fart_ldpc_t *l)
{
    static const struct {
        size_t len;
        int rate;
        unsigned fill;          /* first byte of the message */
        uint32_t hash;
    } v[] = {
        { 5, FART_LDPC_R12, 11, 0x57ccf619u },
        { 36, FART_LDPC_R34, 12, 0x6afb0e7fu },
        { 1604, FART_LDPC_R34, 14, 0xa8f9e1b0u },
        { 1604, FART_LDPC_R12, 15, 0x560dd4dcu },
    };
    uint8_t msg[1604], out[4096];
    for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
        struct fart_ldpc_plan pl;
        for (size_t j = 0; j < v[i].len; j++)
            msg[j] = (uint8_t)(j * 37u + v[i].fill);
        fart_ldpc_plan(8 * v[i].len, v[i].rate, &pl);
        fart_ldpc_encode(l, &pl, msg, out);
        uint32_t h = fnv1a(out, (pl.tx_bits + 7) / 8);
        CHECK(h == v[i].hash, "vector %zu: hash 0x%08x", i, h);
    }
}

/* Every lifting size and rate: a code word without noise passes all
 * parity checks (encoder against the table), and the decoder corrects
 * channel errors. */
static void test_all_sizes(fart_ldpc_t *l)
{
    uint64_t s = 11;
    uint8_t msg[480], dec[480], out[1024];
    static int8_t llr[8192];
    unsigned sizes = 0;
    for (unsigned z = 2; z <= FART_LDPC_Z_MAX; z++) {
        for (int rate = FART_LDPC_R12; rate <= FART_LDPC_R56; rate++) {
            /* K = Kb Z of the plan needs K as an input: try the bits
             * that give this Z */
            unsigned kb = z * 10u > 640 ? 10 : z * 9u > 560 ? 9
                        : z * 8u > 192 ? 8 : 6;
            struct fart_ldpc_plan pl;
            if (fart_ldpc_plan((size_t)kb * z, rate, &pl) != 0 || pl.z != z)
                continue;
            sizes += rate == FART_LDPC_R12;
            size_t nb = (pl.info_bits + 7) / 8;
            rng_bytes(&s, msg, nb);
            if (pl.info_bits % 8)
                msg[nb - 1] &= (uint8_t)(0xff << (8 - pl.info_bits % 8));
            fart_ldpc_encode(l, &pl, msg, out);
            for (size_t i = 0; i < pl.tx_bits; i++)
                llr[i] = ((out[i >> 3] >> (7 - (i & 7))) & 1) ? -40 : 40;
            struct fart_ldpc_result res;
            unsigned fail = fart_ldpc_decode(l, &pl, llr, dec, NULL, &res);
            CHECK(fail == 0 && memcmp(dec, msg, nb) == 0,
                  "Z %u rate %d: clean code word", z, rate);
            /* 2 % of the bits wrong, with a low value */
            for (size_t i = 0; i < pl.tx_bits; i += 50)
                llr[i] = (int8_t)(-llr[i] / 8);
            fail = fart_ldpc_decode(l, &pl, llr, dec, NULL, &res);
            CHECK(fail == 0 && memcmp(dec, msg, nb) == 0,
                  "Z %u rate %d: errors", z, rate);
        }
    }
    /* 51 lifting sizes; 2 to 6 are for blocks below 40 bits, which the
     * plan never makes */
    CHECK(sizes == 46, "lifting sizes tested: %u", sizes);
}

/* The portable and the vector kernel give the same values. */
static void test_kernels(fart_ldpc_t *l)
{
    uint64_t s = 5;
    enum { N = 384 };
    static int16_t ta[FART_LDPC_ROW_MAX][N], ra[FART_LDPC_ROW_MAX][N];
    static int16_t tb[FART_LDPC_ROW_MAX][N], rb[FART_LDPC_ROW_MAX][N];
    for (unsigned d = 2; d <= FART_LDPC_ROW_MAX; d++) {
        int16_t *pa[FART_LDPC_ROW_MAX], *qa[FART_LDPC_ROW_MAX];
        int16_t *pb[FART_LDPC_ROW_MAX], *qb[FART_LDPC_ROW_MAX];
        for (unsigned e = 0; e < d; e++) {
            for (unsigned i = 0; i < N; i++) {
                /* small and large values, zeros, equal values */
                int v = (int)rng_range(&s, 0, 16382) - 8191;
                if (i % 7 == 0)
                    v = (int)rng_range(&s, 0, 6) - 3;
                ta[e][i] = tb[e][i] = (int16_t)v;
                int r = (int)rng_range(&s, 0, 400) - 200;
                ra[e][i] = rb[e][i] = (int16_t)r;
            }
            pa[e] = ta[e];
            qa[e] = ra[e];
            pb[e] = tb[e];
            qb[e] = rb[e];
        }
        fart_ldpc_kern_layer_c(pa, qa, d, N);
        fart_ldpc_kern_layer_v(pb, qb, d, N);
        CHECK(memcmp(ta, tb, sizeof(int16_t) * N * d) == 0 &&
              memcmp(ra, rb, sizeof(int16_t) * N * d) == 0,
              "kernel: %u elements", d);
    }
    /* the whole decoder, with noise near the limit of the code */
    static uint8_t msg[1604], out[4096], d1[1604], d2[1604];
    static int8_t llr[26000];
    static int16_t p1[26000], p2[26000];
    struct fart_ldpc_plan pl;
    fart_ldpc_plan(8 * 1604, FART_LDPC_R34, &pl);
    unsigned differ = 0, bad = 0;
    for (int f = 0; f < 6; f++) {
        rng_bytes(&s, msg, sizeof(msg));
        fart_ldpc_encode(l, &pl, msg, out);
        double sigma = sqrt(0.5 / pow(10.0, (1.3 + 0.2 * f) / 10.0));
        for (size_t i = 0; i < pl.tx_bits; i++) {
            double u1 = rng_unit(&s), u2 = rng_unit(&s);
            double g = sqrt(-2 * log(u1)) * cos(2 * M_PI * u2);
            double y = (((out[i >> 3] >> (7 - (i & 7))) & 1) ? -1.0 : 1.0) +
                       sigma * g;
            double v = 12.0 * y / (sigma * sigma);
            llr[i] = (int8_t)(v > 127 ? 127 : v < -127 ? -127 : v);
        }
        fart_ldpc_set_portable(l, true);
        unsigned f1 = fart_ldpc_decode(l, &pl, llr, d1, p1, NULL);
        fart_ldpc_set_portable(l, false);
        unsigned f2 = fart_ldpc_decode(l, &pl, llr, d2, p2, NULL);
        differ += f1 != f2 || memcmp(d1, d2, sizeof(d1)) != 0 ||
                  memcmp(p1, p2, pl.tx_bits * sizeof(*p1)) != 0;
        bad += memcmp(d1, msg, sizeof(msg)) != 0;
    }
    CHECK(differ == 0, "decoder: portable and vector results differ");
    CHECK(bad <= 4, "decoder: %u of 6 frames wrong", bad);
    printf("ldpc: vector kernel %d\n", fart_ldpc_kern_have_vector());
}

/* ------------------------------------------------------------------ */
/* Bit error rate estimate                                             */

static void test_softber(void)
{
    uint64_t s = 21;
    enum { N = 20000 };
    static uint8_t soft[N], ref[N / 8];
    rng_bytes(&s, ref, sizeof(ref));
    for (int step = 0; step < 5; step++) {
        /* level mu, noise sigma: LLR = 2 mu y / sigma^2 */
        double mu = 40.0, sigma = 60.0 - 10.0 * step;
        size_t err = 0;
        for (size_t i = 0; i < N; i++) {
            double u1 = rng_unit(&s), u2 = rng_unit(&s);
            double g = sqrt(-2 * log(u1)) * cos(2 * M_PI * u2);
            unsigned b = (ref[i >> 3] >> (7 - (i & 7))) & 1u;
            double y = (b ? mu : -mu) + sigma * g;
            double v = 127.5 + y;
            soft[i] = v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v;
            err += (soft[i] > 127) != b;
        }
        float tr = (float)err / N;
        float cnt = fart_softber_count(soft, ref, N);
        float scale = (float)(2.0 * mu / (sigma * sigma));
        double est = fart_softber_soft(soft, N, scale);
        double sc = fart_softber_scale_blind(soft, N);
        double est2 = fart_softber_soft(soft, N, (float)sc);
        CHECK(cnt == tr, "softber: count");
        /* the estimate in float against the same sum in double */
        double ref_est = 0;
        for (size_t i = 0; i < N; i++)
            ref_est += 1.0 / (1.0 + exp((double)scale *
                                        fabs((double)soft[i] - 127.5)));
        ref_est /= N;
        CHECK(fabs(est / ref_est - 1.0) < 1e-5,
              "softber: float %.7f, double %.7f", est, ref_est);
        CHECK(fabs(est / tr - 1.0) < 0.12, "softber: known scale, true %.4f "
              "estimate %.4f", tr, est);
        /* the blind scale needs values that the range 0 to 255 does
         * not cut */
        CHECK(sigma > 45 || fabs(est2 / tr - 1.0) < 0.25,
              "softber: blind scale, true %.4f estimate %.4f", tr, est2);
    }
    int16_t v[4] = { 0, 0, 0, 0 };
    CHECK(fart_softber_llr(v, 4, 1.0) == 0.5, "softber: no information");
}

/* ------------------------------------------------------------------ */
/* On air                                                              */

struct rx {
    fart_phy_t *phy;
    const uint8_t *sent;
    size_t sent_len;
    int events, ok, wrong, harq;
    struct fart_phy_rx_meta meta;
    double true_ber;
};

static void rx_cb(void *user, const uint8_t *frame, size_t len,
                  const struct fart_phy_rx_meta *m)
{
    struct rx *r = user;
    r->events++;
    r->meta = *m;
    r->true_ber = fart_phy_true_ber(r->phy, r->sent, r->sent_len);
    if (!m->crc_ok)
        return;
    if (len == r->sent_len && memcmp(frame, r->sent, len) == 0) {
        r->ok++;
        r->harq += m->harq;
    } else {
        r->wrong++;
    }
}

static size_t p_air(fart_phy_t *p, size_t len)
{
    return p->ops->airtime(p, len);
}

static fart_phy_t *open_rx(unsigned id, int code, struct rx *r)
{
    struct fart_phy_config cfg = { .profile = id, .rx_cb = rx_cb,
                                   .rx_user = r };
    memset(r, 0, sizeof(*r));
    r->phy = fart_phy_create(&cfg);
    if (r->phy && fart_phy_set_code(r->phy, code) != 0) {
        r->phy->ops->destroy(r->phy);
        r->phy = NULL;
    }
    return r->phy;
}

/* One burst of the PHY p to n receivers, Es/N0 es dB (no noise above
 * 90). */
static void send(fart_phy_t *p, struct rx *r, unsigned n, const uint8_t *fr,
                 size_t len, double es, uint64_t *s, fart_sample_t *t)
{
    struct fart_phy_info info;
    p->ops->get_info(p, &info);
    size_t a = p->ops->airtime(p, len), gap = 600, tot = gap + a + 200;
    fart_cf32_t *buf = calloc(tot, sizeof(*buf));
    CHECK(p->ops->modulate(p, fr, len, buf + gap, a) == (long)a, "modulate");
    if (es < 90)
        add_awgn(s, buf, tot, fart_phy_profile_symbol_energy(info.phy_id) /
                                  pow(10.0, es / 10.0));
    for (unsigned i = 0; i < n; i++) {
        r[i].sent = fr;
        r[i].sent_len = len;
        for (size_t off = 0; off < tot; off += 1000)
            r[i].phy->ops->receive(r[i].phy, buf + off,
                                   tot - off < 1000 ? tot - off : 1000,
                                   *t + off);
    }
    *t += tot;
    free(buf);
}

/* A profile with a rate of the LDPC code alone (12, rate 5/6): no
 * switch to the convolutional code, the LDPC bit in every header. */
static void test_ldpc_only(void)
{
    const struct fart_phy_profile *pr = fart_phy_profile_get(12);
    const struct fart_phy_linear_profile *lin =
        fart_phy_linear_profile_get(12);
    static const size_t lens[] = { 1, 20, 77, 256, 476, 957, 1437, 1600 };
    static uint8_t fr[1600];
    uint64_t s = 78;
    fart_sample_t t = 0;
    struct rx r;
    int sent = 0;

    CHECK(pr->fec == FART_PHY_FEC_LDPC_R56 && !fart_pfec_has_conv(pr) &&
          fart_pfec_ldpc_rate(pr) == FART_LDPC_R56 &&
          fart_payload_bytes(pr->fec, 100) == 0, "profile 12: code");
    CHECK(fart_pfec_is_ldpc(FART_PHY_CODE_CONV, pr), "profile 12: is_ldpc");
    CHECK(open_rx(12, FART_PHY_CODE_CONV, &r) == NULL,
          "profile 12: convolutional code accepted");
    CHECK(open_rx(12, FART_PHY_CODE_LDPC, &r) != NULL &&
          fart_phy_get_code(r.phy) == FART_PHY_CODE_LDPC, "create 12");
    for (size_t k = 0; k < sizeof(lens) / sizeof(lens[0]); k++) {
        size_t d = (fart_pfec_ldpc_bits(pr, lens[k]) + 5) / 6;
        size_t S = 144 + d + (d + 15) / 16;

        CHECK(p_air(r.phy, lens[k]) ==
                  ((S + 2 * pr->m) * lin->sps16 + 15) / 16 + 1,
              "profile 12 len %zu: airtime", lens[k]);
        rng_bytes(&s, fr, lens[k]);
        send(r.phy, &r, 1, fr, lens[k], 100, &s, &t);
        sent++;
    }
    CHECK(r.ok == sent && r.wrong == 0, "profile 12 clean: %d of %d", r.ok,
          sent);
    for (int f = 0; f < 40; f++) {
        rng_bytes(&s, fr, 300);
        send(r.phy, &r, 1, fr, 300, 21.0, &s, &t);
    }
    CHECK(r.ok == sent + 40 && r.wrong == 0, "profile 12 at 21 dB: %d of 40",
          r.ok - sent);
    r.phy->ops->destroy(r.phy);
}

/* The LDPC code in place of the convolutional code of a profile. */
static void test_code_switch(void)
{
    static const struct {
        unsigned id;
        int rate;
        double es;      /* all of 40 frames of 300 B must decode */
    } v[] = {
        { 1, FART_LDPC_R34, 6.0 },
        { 2, FART_LDPC_R34, 7.0 },
        { 3, FART_LDPC_R12, 10.0 },
        { 4, FART_LDPC_R34, 13.0 },
        { 5, FART_LDPC_R34, 19.5 },
        { 6, FART_LDPC_R34, 25.5 },
        { 7, FART_LDPC_R12, 4.0 },
        { 8, FART_LDPC_R34, 7.0 },
        { 9, FART_LDPC_R12, 10.0 },
        { 10, FART_LDPC_R34, 13.0 },
        { 11, FART_LDPC_R34, 19.0 },
        { 13, FART_LDPC_R34, 25.5 },
    };
    uint64_t s = 77;
    static uint8_t fr[1600];
    struct rx r[2];

    /* a bad value */
    CHECK(open_rx(1, FART_PHY_CODE_CONV, &r[0]) != NULL, "code: conv");
    CHECK(fart_phy_set_code(r[0].phy, 7) == -1 &&
          fart_phy_get_code(r[0].phy) == FART_PHY_CODE_CONV, "code: bad value");
    r[0].phy->ops->destroy(r[0].phy);

    for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
        const struct fart_phy_profile *pr =
            fart_phy_profile_get(v[i].id);
        fart_sample_t t = 0;
        CHECK(fart_pfec_ldpc_rate(pr) == v[i].rate, "profile %u: rate",
              v[i].id);
        CHECK(open_rx(v[i].id, FART_PHY_CODE_LDPC, &r[0]) != NULL &&
              fart_phy_get_code(r[0].phy) == FART_PHY_CODE_LDPC,
              "create %u", v[i].id);
        /* the header names the code: a receiver that sends with the
         * other code reads the bursts too */
        CHECK(open_rx(v[i].id, FART_PHY_CODE_CONV, &r[1]) != NULL,
              "create %u", v[i].id);
        /* no noise: lengths around the limits of the code blocks */
        static const size_t lens[] = { 1, 2, 13, 20, 21, 76, 77, 255, 256,
                                       475, 476, 477, 955, 956, 957, 1436,
                                       1437, 1500, 1599, 1600 };
        int sent = 0;
        for (size_t k = 0; k < sizeof(lens) / sizeof(lens[0]); k++) {
            rng_bytes(&s, fr, lens[k]);
            send(r[0].phy, r, 2, fr, lens[k], 100, &s, &t);
            sent++;
            CHECK(r[0].meta.phy_id == v[i].id && r[0].meta.ber_valid &&
                  r[0].meta.ber < 1e-3 && r[0].meta.ber_post < 1e-6 &&
                  r[0].true_ber == 0.0,
                  "profile %u len %zu: meta (ber %g post %g true %g)",
                  v[i].id, lens[k], r[0].meta.ber, r[0].meta.ber_post,
                  r[0].true_ber);
        }
        CHECK(r[0].ok == sent && r[0].wrong == 0,
              "profile %u clean: %d of %d", v[i].id, r[0].ok, sent);
        CHECK(r[1].ok == sent && r[1].wrong == 0,
              "profile %u, receiver with the other code: %d of %d", v[i].id,
              r[1].ok, sent);
        /* and the other way round */
        rng_bytes(&s, fr, 200);
        send(r[1].phy, r, 1, fr, 200, 100, &s, &t);
        sent++;
        CHECK(r[0].ok == sent && isnan(r[0].meta.ber_post) &&
              p_air(r[1].phy, 200) != 0,
              "profile %u: burst with the convolutional code", v[i].id);
        /* airtime: the header has 80 symbols, the payload the bits of
         * the code (Equations phy-cg-airtime and phy-lin-airtime) */
        for (size_t len = 1; len <= pr->max_frame_len; len += 37) {
            size_t bl = fart_pfec_ldpc_bits(pr, len);
            size_t bc = 8u * fart_payload_bytes(pr->fec, len);
            const struct fart_phy_linear_profile *lin =
                fart_phy_linear_profile_get(v[i].id);
            for (int c = 0; c < 2; c++) {
                size_t b = c ? bc : bl, want;
                if (lin) {
                    size_t d = (b + lin->bits_per_symbol - 1) /
                               lin->bits_per_symbol;
                    size_t S = 144 + d + (d + 15) / 16;
                    want = ((S + 2 * pr->m) * lin->sps16 + 15) / 16 + 1;
                } else {
                    want = pr->k * (134 + b);
                }
                CHECK(p_air(r[c].phy, len) == want,
                      "profile %u code %d len %zu: airtime %zu, formula %zu",
                      v[i].id, !c, len, p_air(r[c].phy, len), want);
            }
            /* the two codes have the same number of bits within 3 bytes
             * (the convolutional code has tail bits) */
            CHECK(bl + 24 >= bc && bl <= bc + 16,
                  "profile %u len %zu: %zu and %zu coded bits", v[i].id, len,
                  bl, bc);
        }
        /* with noise */
        int before = r[0].ok;
        double st = 0, se = 0;
        for (int f = 0; f < 40; f++) {
            rng_bytes(&s, fr, 300);
            send(r[0].phy, r, 1, fr, 300, v[i].es, &s, &t);
            st += r[0].true_ber;
            se += r[0].meta.ber;
        }
        CHECK(r[0].ok - before == 40 && r[0].wrong == 0,
              "profile %u at %.1f dB: %d of 40", v[i].id, v[i].es,
              r[0].ok - before);
        CHECK(st > 0 && se / st > 0.6 && se / st < 1.6,
              "profile %u: bit error rate true %.4f estimate %.4f", v[i].id,
              st / 40, se / 40);
        printf("profile %u %s with LDPC at %.1f dB: 40 of 40, bit error rate "
               "true %.4f estimate %.4f\n", v[i].id, pr->name, v[i].es,
               st / 40, se / 40);
        r[0].phy->ops->destroy(r[0].phy);
        r[1].phy->ops->destroy(r[1].phy);
    }
}

/* Chase combining: a level where one burst seldom decodes; the
 * retransmission has other flags and another duration. */
static void test_harq(unsigned id, int code, double es, size_t len,
                      int min_gain)
{
    uint64_t s = 1000 + id;
    struct rx r[2];
    fart_sample_t t = 0;
    static uint8_t fr[1600];
    uint8_t mask[16];
    open_rx(id, code, &r[0]);
    open_rx(id, code, &r[1]);
    size_t mlen = fart_mac_harq_mask(mask, sizeof(mask));
    CHECK(mlen == 10 && mask[1] == 0x81 && mask[8] == 0xff && mask[9] == 0xff,
          "harq mask");
    struct fart_phy_harq_config hc = { .entries = 4, .mask = mask,
                                       .mask_len = mlen };
    CHECK(fart_phy_set_harq(r[1].phy, &hc) == 0, "set_harq");
    struct fart_phy_harq_stats st;
    CHECK(fart_phy_get_harq_stats(r[0].phy, &st) == -1, "harq stats: off");
    int done[2] = { 0, 0 };
    const int frames = 30;
    for (int f = 0; f < frames; f++) {
        rng_bytes(&s, fr, len);
        bool ok[2] = { false, false };
        for (int k = 0; k < 2; k++) {
            fr[1] = (uint8_t)(0x40 | (k ? 0x01 : 0) | (f & 1 ? 0x80 : 0));
            fr[8] = (uint8_t)rng_next(&s);
            fr[9] = (uint8_t)rng_next(&s);
            int b0 = r[0].ok, b1 = r[1].ok;
            send(r[0].phy, r, 2, fr, len, es, &s, &t);
            ok[0] |= r[0].ok > b0;
            ok[1] |= r[1].ok > b1;
        }
        done[0] += ok[0];
        done[1] += ok[1];
    }
    fart_phy_get_harq_stats(r[1].phy, &st);
    printf("harq profile %u code %d at %.1f dB, %zu B: 2 transmissions, %d of %d "
           "without, %d with combining (kept %llu, combined %llu, recovered "
           "%llu)\n", id, code, es, len, done[0], frames, done[1],
           (unsigned long long)st.stored, (unsigned long long)st.combined,
           (unsigned long long)st.recovered);
    CHECK(r[0].wrong == 0 && r[1].wrong == 0, "harq %u: wrong frame", id);
    CHECK(done[1] >= done[0] + min_gain && r[1].harq > 0 &&
          st.recovered == (uint64_t)r[1].harq,
          "harq %u: %d without, %d with", id, done[0], done[1]);
    CHECK(fart_phy_set_harq(r[1].phy, NULL) == 0, "harq off");
    r[0].phy->ops->destroy(r[0].phy);
    r[1].phy->ops->destroy(r[1].phy);
}

int main(void)
{
    fart_ldpc_t *l = fart_ldpc_create();
    CHECK(l != NULL, "ldpc create");
    if (!l)
        return 1;
    test_base_graph();
    test_plan();
    test_vectors(l);
    test_all_sizes(l);
    test_kernels(l);
    fart_ldpc_destroy(l);
    test_softber();
    test_code_switch();
    test_ldpc_only();
    test_harq(8, FART_PHY_CODE_LDPC, 2.5, 1500, 8);
    test_harq(8, FART_PHY_CODE_CONV, 4.5, 1500, 8);
    test_harq(10, FART_PHY_CODE_LDPC, 9.0, 300, 8);
    printf("test_phy_ldpc: %d failures\n", test_failures);
    return test_failures ? 1 : 0;
}
