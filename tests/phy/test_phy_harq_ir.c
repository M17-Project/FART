/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Tests of the incremental redundancy (HARQ): the circular buffer of the
 * LDPC code (ldpc.h), the redundancy version in the PHY header, and the
 * combining of bursts with different RVs and profiles (harq.c, pfec.c).
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "phy_test_util.h"

#include "fart/mac.h"
#include "harq.h"
#include "ldpc.h"

static unsigned get_bit(const uint8_t *b, size_t i)
{
    return (b[i >> 3] >> (7u - (i & 7u))) & 1u;
}

/* ------------------------------------------------------------------ */
/* Circular buffer                                                     */

static void test_buffer(fart_ldpc_t *l)
{
    static const struct { size_t bits; int rate; } v[] = {
        { 40, FART_LDPC_R12 },   { 288, FART_LDPC_R34 },
        { 1632, FART_LDPC_R34 }, { 8 * 1504, FART_LDPC_R12 },
        { 8 * 1504, FART_LDPC_R34 }, { 8 * 1604, FART_LDPC_R34 },
    };
    uint64_t s = 77;
    for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
        struct fart_ldpc_plan pl;
        CHECK(fart_ldpc_plan(v[i].bits, v[i].rate, &pl) == 0, "plan");
        unsigned ncb = fart_ldpc_cb_len(&pl);
        CHECK(ncb == pl.k - 2u * pl.z + FART_LDPC_ROWS * pl.z, "Ncb");
        size_t nb = (size_t)pl.ncw * ncb;
        uint8_t *msg = calloc(v[i].bits / 8 + 8, 1);
        uint8_t *cb = calloc(nb / 8 + 8, 1), *a = calloc(pl.tx_bits / 8 + 8, 1),
                *b = calloc(pl.tx_bits / 8 + 8, 1);
        uint8_t *dec = calloc(v[i].bits / 8 + 8, 1);
        int8_t *llr = calloc(nb, 1);
        rng_bytes(&s, msg, (v[i].bits + 7) / 8);
        fart_ldpc_encode(l, &pl, msg, a);
        fart_ldpc_encode_cb(l, &pl, msg, cb);
        /* the first E bits of the buffer are the burst of today */
        bool same = true;
        for (unsigned c = 0; c < pl.ncw; c++)
            for (unsigned j = 0; j < pl.e; j++)
                same &= get_bit(a, (size_t)c * pl.e + j) ==
                        get_bit(cb, (size_t)c * ncb + j);
        CHECK(same, "cb %zu: RV 0 is the burst of today", i);
        for (unsigned rv = 0; rv < FART_LDPC_RV_MAX; rv++) {
            fart_ldpc_encode_rv(l, &pl, rv, msg, b);
            bool ok = true, inr = true, keep = true;
            for (unsigned c = 0; c < pl.ncw; c++)
                for (unsigned j = 0; j < pl.e; j++) {
                    unsigned p = fart_ldpc_rv_pos(&pl, rv, j);
                    inr &= p < ncb;
                    if (p < ncb)
                        ok &= get_bit(b, (size_t)c * pl.e + j) ==
                              get_bit(cb, (size_t)c * ncb + p);
                    /* RV 0 is the burst of today, and the message and the
                     * core parity are in every RV */
                    if (rv == 0 || j < pl.k + 2u * pl.z)
                        keep &= p == j;
                }
            CHECK(inr && ok && keep, "cb %zu rv %u", i, rv);
            /* each RV decodes alone without noise, from the buffer */
            memset(llr, 0, nb);
            for (unsigned c = 0; c < pl.ncw; c++)
                for (unsigned j = 0; j < pl.e; j++) {
                    unsigned p = fart_ldpc_rv_pos(&pl, rv, j);
                    llr[(size_t)c * ncb + p] =
                        get_bit(b, (size_t)c * pl.e + j) ? -40 : 40;
                }
            unsigned f = fart_ldpc_decode_cb(l, &pl, llr, dec, NULL);
            CHECK(f == 0 && memcmp(dec, msg, (v[i].bits + 7) / 8) == 0,
                  "cb %zu rv %u: decode alone", i, rv);
        }
        /* the buffer decoder with the bits of RV 0 decodes as the decoder
         * of the burst, also with noise */
        int8_t *ll = calloc(pl.tx_bits, 1);
        uint8_t *d2 = calloc(v[i].bits / 8 + 8, 1);
        memset(llr, 0, nb);
        for (unsigned c = 0; c < pl.ncw; c++)
            for (unsigned j = 0; j < pl.e; j++) {
                int x = (get_bit(a, (size_t)c * pl.e + j) ? -12 : 12) +
                        (int)(rng_next(&s) % 31) - 15;
                if (x == 0)
                    x = 1;
                ll[(size_t)c * pl.e + j] = (int8_t)x;
                llr[(size_t)c * ncb + j] = (int8_t)x;
            }
        unsigned f1 = fart_ldpc_decode(l, &pl, ll, dec, NULL, NULL);
        unsigned f2 = fart_ldpc_decode_cb(l, &pl, llr, d2, NULL);
        CHECK(f1 == f2 && memcmp(dec, d2, (v[i].bits + 7) / 8) == 0,
              "cb %zu: buffer decoder = burst decoder (%u %u)", i, f1, f2);
        free(ll);
        free(d2);
        free(msg);
        free(cb);
        free(a);
        free(b);
        free(dec);
        free(llr);
    }
}

/* ------------------------------------------------------------------ */
/* On air                                                              */

struct rx {
    fart_phy_t *phy;
    const uint8_t *sent;
    size_t sent_len;
    int ok, wrong, harq;
    struct fart_phy_rx_meta meta;
};

static void rx_cb(void *user, const uint8_t *frame, size_t len,
                  const struct fart_phy_rx_meta *m)
{
    struct rx *r = user;
    r->meta = *m;
    if (!m->crc_ok)
        return;
    if (len == r->sent_len && memcmp(frame, r->sent, len) == 0) {
        r->ok++;
        r->harq += m->harq;
    } else {
        r->wrong++;
    }
}

static fart_phy_t *mk(unsigned id, struct rx *r)
{
    struct fart_phy_config cfg = { .profile = id, .rx_cb = r ? rx_cb : NULL,
                                   .rx_user = r };
    fart_phy_t *p = fart_phy_create(&cfg);
    CHECK(p != NULL, "create %u", id);
    if (r) {
        memset(r, 0, sizeof(*r));
        r->phy = p;
    }
    return p;
}

/* One burst of the PHY p to n receivers at Es/N0 es dB (of the profile
 * of p; no noise from 90 on). */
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

static void set_harq(fart_phy_t *p, bool ir, unsigned entries,
                     uint32_t protect_ms)
{
    uint8_t mask[16];
    struct fart_phy_harq_config hc = { .entries = entries, .mask = mask,
                                       .ir = ir, .protect_ms = protect_ms };
    hc.mask_len = fart_mac_harq_mask(mask, sizeof(mask));
    CHECK(fart_phy_set_harq(p, &hc) == 0, "set_harq ir %d", ir);
}

/* A retransmission: the retry flag and another duration field. */
static void retry_fields(uint8_t *fr, int k, uint64_t *s)
{
    fr[0] = 0x00;
    fr[1] = (uint8_t)(0x40 | (k ? 0x01 : 0));
    fr[8] = (uint8_t)rng_next(s);
    fr[9] = (uint8_t)rng_next(s);
}

/* Every RV decodes alone without noise; the header carries it. */
static void test_rv_alone(void)
{
    uint64_t s = 5;
    fart_sample_t t = 0;
    struct rx r;
    fart_phy_t *tx = mk(10, NULL);
    mk(10, &r);
    set_harq(r.phy, true, 2, 0);
    static uint8_t fr[1500];
    CHECK(fart_phy_set_tx_rv(tx, 4) == -1, "rv 4 refused");
    for (unsigned rv = 0; rv < 4; rv++) {
        CHECK(fart_phy_set_tx_rv(tx, rv) == 0 && fart_phy_get_tx_rv(tx) == rv,
              "set rv %u", rv);
        rng_bytes(&s, fr, sizeof(fr));
        int b = r.ok;
        size_t a0 = tx->ops->airtime(tx, sizeof(fr));
        send(tx, &r, 1, fr, sizeof(fr), 99, &s, &t);
        CHECK(r.ok == b + 1 && r.wrong == 0, "rv %u alone", rv);
        CHECK(tx->ops->airtime(tx, sizeof(fr)) == a0, "rv %u: airtime", rv);
    }
    struct fart_phy_harq_stats st;
    fart_phy_get_harq_stats(r.phy, &st);
    CHECK(st.rx_rv[0] == 1 && st.rx_rv[1] == 1 && st.rx_rv[2] == 1 &&
          st.rx_rv[3] == 1, "rx_rv counters");
    /* the convolutional code has no RV: the header says 0 */
    CHECK(fart_phy_set_code(tx, FART_PHY_CODE_CONV) == 0, "conv");
    fart_phy_set_tx_rv(tx, 2);
    int b = r.ok;
    send(tx, &r, 1, fr, sizeof(fr), 99, &s, &t);
    CHECK(r.ok == b + 1, "conv burst with tx rv 2");
    fart_phy_get_harq_stats(r.phy, &st);
    CHECK(st.rx_rv[2] == 1, "conv burst counted as LDPC");
    tx->ops->destroy(tx);
    r.phy->ops->destroy(r.phy);
}

/*
 * Two transmissions at a level where one seldom decodes: no combining,
 * Chase combining (the sender repeats RV 0), incremental redundancy (RV 0
 * then RV 1). tx2 sends the retransmission (another profile of the
 * family, or the same PHY).
 */
static void test_combine(unsigned id1, unsigned id2, double es1, double es2,
                         size_t len, int frames, int *out_plain, int *out_cc,
                         int *out_ir)
{
    uint64_t s = 1000 + id1 * 10 + id2;
    fart_sample_t t = 0;
    struct rx r[3];
    fart_phy_t *tx1 = mk(id1, NULL), *tx2 = mk(id2, NULL);
    mk(id1, &r[0]);
    mk(id1, &r[1]);
    mk(id1, &r[2]);
    set_harq(r[1].phy, false, 4, 0);
    set_harq(r[2].phy, true, 4, 0);
    static uint8_t fr[1600];
    int done[2][3] = { { 0 } };
    for (int f = 0; f < frames; f++) {
        rng_bytes(&s, fr, len);
        bool ok[2][3] = { { false } };
        for (int ir = 0; ir < 2; ir++) {
            for (int k = 0; k < 2; k++) {
                fart_phy_t *tx = k ? tx2 : tx1;
                retry_fields(fr, k, &s);
                fart_phy_set_tx_rv(tx, ir ? (unsigned)k : 0u);
                int b[3] = { r[0].ok, r[1].ok, r[2].ok };
                send(tx, r, 3, fr, len, k ? es2 : es1, &s, &t);
                for (int i = 0; i < 3; i++)
                    ok[ir][i] |= r[i].ok > b[i];
            }
            for (int i = 0; i < 3; i++)
                done[ir][i] += ok[ir][i];
        }
    }
    struct fart_phy_harq_stats sc, si;
    fart_phy_get_harq_stats(r[1].phy, &sc);
    fart_phy_get_harq_stats(r[2].phy, &si);
    printf("harq-ir profiles %u -> %u at %.1f / %.1f dB, %zu B, %d frames: "
           "plain %d, chase rx + rv0 sender %d, ir rx + rv0 sender %d, "
           "ir rx + rv 0,1 sender %d (chase mem %zu B, ir mem %zu B)\n",
           id1, id2, es1, es2, len, frames, done[0][0], done[0][1],
           done[0][2], done[1][2], sc.mem_bytes, si.mem_bytes);
    for (int i = 0; i < 3; i++)
        CHECK(r[i].wrong == 0, "combine: wrong frame at receiver %d", i);
    CHECK(si.mem_bytes > sc.mem_bytes, "ir needs more memory");
    *out_plain = done[0][0];
    *out_cc = done[0][1];
    *out_ir = done[1][2];
    tx1->ops->destroy(tx1);
    tx2->ops->destroy(tx2);
    for (int i = 0; i < 3; i++)
        r[i].phy->ops->destroy(r[i].phy);
}

/* Buffer limits: a frame that decodes alone frees its kept burst; when
 * all entries are young, a new failed burst is not kept. */
static void test_limits(void)
{
    uint64_t s = 9;
    fart_sample_t t = 0;
    struct rx r;
    fart_phy_t *tx = mk(8, NULL);
    mk(8, &r);
    set_harq(r.phy, true, 2, 60000);
    static uint8_t fr[3][400];
    struct fart_phy_harq_stats st;
    /* frame 0 fails, then decodes alone: its entry goes */
    rng_bytes(&s, fr[0], sizeof(fr[0]));
    retry_fields(fr[0], 0, &s);
    send(tx, &r, 1, fr[0], sizeof(fr[0]), 2.5, &s, &t);
    fart_phy_get_harq_stats(r.phy, &st);
    CHECK(st.stored == 1, "limits: kept (%llu)", (unsigned long long)st.stored);
    retry_fields(fr[0], 1, &s);
    fart_phy_set_tx_rv(tx, 1);
    send(tx, &r, 1, fr[0], sizeof(fr[0]), 99, &s, &t);
    fart_phy_get_harq_stats(r.phy, &st);
    CHECK(r.ok == 1 && st.freed == 1 && st.combined == 0,
          "limits: decoded alone frees the entry (ok %d freed %llu)", r.ok,
          (unsigned long long)st.freed);
    /* three frames fail, two entries, protect 60 s: the third takes the
     * place of the second */
    fart_phy_set_tx_rv(tx, 0);
    for (int i = 0; i < 3; i++) {
        rng_bytes(&s, fr[i], sizeof(fr[i]));
        retry_fields(fr[i], 0, &s);
        send(tx, &r, 1, fr[i], sizeof(fr[i]), 2.5, &s, &t);
    }
    fart_phy_get_harq_stats(r.phy, &st);
    CHECK(st.stored == 4 && st.not_kept == 1, "limits: stored %llu not kept "
          "%llu", (unsigned long long)st.stored,
          (unsigned long long)st.not_kept);
    /* the first one is still there: its retransmission at a level that
     * fails alone combines */
    int b = r.ok;
    retry_fields(fr[0], 1, &s);
    fart_phy_set_tx_rv(tx, 1);
    send(tx, &r, 1, fr[0], sizeof(fr[0]), 2.5, &s, &t);
    fart_phy_get_harq_stats(r.phy, &st);
    CHECK(st.combined >= 1, "limits: oldest entry combined");
    (void)b;
    tx->ops->destroy(tx);
    r.phy->ops->destroy(r.phy);
}

/* Two MSDUs of one flow differ in a few bits (here every payload byte
 * is one higher, as in the traffic generator of fartd): the message bits
 * correlate, the parity bits do not. They must not be combined, the
 * retransmission of the first one must. */
static void test_near_frames(bool ir)
{
    uint64_t s = 31;
    fart_sample_t t = 0;
    struct rx r;
    fart_phy_t *tx = mk(10, NULL);
    mk(10, &r);
    set_harq(r.phy, ir, 4, 0);
    static uint8_t a[1500], b[1500];
    struct fart_phy_harq_stats st;
    rng_bytes(&s, a, sizeof(a));
    retry_fields(a, 0, &s);
    memcpy(b, a, sizeof(b));
    for (size_t i = 16; i < sizeof(b); i++)
        b[i] = (uint8_t)(a[i] + 1);
    b[11] = (uint8_t)(a[11] + 1);   /* the next sequence number */
    send(tx, &r, 1, a, sizeof(a), 8.5, &s, &t);
    send(tx, &r, 1, b, sizeof(b), 8.5, &s, &t);
    fart_phy_get_harq_stats(r.phy, &st);
    CHECK(st.combined == 0 && st.mismatch >= 1 && st.stored == 2,
          "near frames ir %d: combined %llu mismatch %llu stored %llu", ir,
          (unsigned long long)st.combined, (unsigned long long)st.mismatch,
          (unsigned long long)st.stored);
    retry_fields(a, 1, &s);
    fart_phy_set_tx_rv(tx, ir ? 1u : 0u);
    int ok = r.ok;
    send(tx, &r, 1, a, sizeof(a), 8.5, &s, &t);
    fart_phy_get_harq_stats(r.phy, &st);
    CHECK(st.combined == 1 && r.wrong == 0, "near frames ir %d: the "
          "retransmission combines (%llu)", ir,
          (unsigned long long)st.combined);
    printf("near frames ir %d: mismatch %llu, retransmission %s\n", ir,
           (unsigned long long)st.mismatch, r.ok > ok ? "decoded" : "failed");
    tx->ops->destroy(tx);
    r.phy->ops->destroy(r.phy);
}

int main(void)
{
    fart_ldpc_t *l = fart_ldpc_create();
    CHECK(l != NULL, "ldpc create");
    if (!l)
        return 1;
    test_buffer(l);
    fart_ldpc_destroy(l);
    test_rv_alone();
    int p, c, i;
    /* same profile: incremental redundancy as good as chase (QPSK: chase
     * decodes 30 and incremental redundancy 26 to 30 of 30, depending on
     * the seed) or better (16-QAM) */
    test_combine(8, 8, 2.5, 2.5, 1500, 30, &p, &c, &i);
    CHECK(c >= p + 8 && i + 4 >= c, "8 -> 8: plain %d chase %d ir %d", p, c,
          i);
    test_combine(10, 10, 8.0, 8.0, 1500, 20, &p, &c, &i);
    CHECK(c >= p + 5 && i >= c + 2, "10 -> 10: plain %d chase %d ir %d", p, c,
          i);
    /* the retransmission on a more robust profile of the family (rate
     * 1/2 after 3/4): only the receiver with incremental redundancy
     * combines them */
    test_combine(8, 7, 2.0, -1.5, 1500, 20, &p, &c, &i);
    CHECK(i >= p + 8 && i > c, "8 -> 7: plain %d chase %d ir %d", p, c, i);
    test_limits();
    test_near_frames(false);
    test_near_frames(true);
    printf("test_phy_harq_ir: %d failures\n", test_failures);
    return test_failures ? 1 : 0;
}
