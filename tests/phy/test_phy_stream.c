/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Streaming receiver and transmitter of the burst profile 1 (cgmsk.c):
 *
 *   - the same stream of bursts in blocks of random size and in one
 *     block gives the same frames and the same RX metadata, bit for bit,
 *     with noise, a carrier offset, a timing offset and a sample clock
 *     offset; also with the LDPC code and the carrier function. The
 *     receiver demodulates and makes its estimates while a burst comes
 *     in, so the size of the blocks changes only the time of the work;
 *   - mod_begin() and mod_pull() in pieces of random size give the
 *     samples of modulate(), bit for bit, also through the front end;
 *   - the vector Viterbi decoder gives the bits of the 32 bit one.
 */
#include "phy_test_util.h"
#include "fart/frontend.h"
#include "fe/conv.h"
#include "phy_internal.h"

/* A Viterbi decoder in a block from malloc() (free() frees it). */
static fart_viterbi_t *vit_new(size_t max_bytes)
{
    size_t n = fart_viterbi_mem_size(max_bytes);
    void *m = malloc(n);
    return m ? fart_viterbi_init(m, n, max_bytes) : NULL;
}

/* One record per callback: everything that the PHY reports. */
struct rec {
    size_t len;
    uint64_t hash;
    struct fart_phy_rx_meta meta;
};

struct log {
    struct rec r[256];
    unsigned n;
};

static void log_cb(void *user, const uint8_t *frame, size_t len,
                   const struct fart_phy_rx_meta *meta)
{
    struct log *l = user;
    if (l->n >= 256)
        return;
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < len; i++)
        h = (h ^ frame[i]) * 1099511628211ull;
    struct rec *r = &l->r[l->n++];
    memset(r, 0, sizeof(*r));
    r->len = len;
    r->hash = h;
    /* field by field: the padding of the struct is not compared */
    r->meta.start = meta->start;
    r->meta.end = meta->end;
    r->meta.rssi_db = meta->rssi_db;
    r->meta.snr_db = meta->snr_db;
    r->meta.evm_db = meta->evm_db;
    r->meta.cfo_hz = meta->cfo_hz;
    r->meta.crc_ok = meta->crc_ok;
    r->meta.phy_id = meta->phy_id;
    r->meta.carrier_valid = meta->carrier_valid;
    r->meta.carrier_i = meta->carrier_i;
    r->meta.carrier_q = meta->carrier_q;
    r->meta.ber_valid = meta->ber_valid;
    r->meta.ber = meta->ber;
    r->meta.ber_post = meta->ber_post;
    r->meta.harq = meta->harq;
}

/* Bit equality of two floats (NaN equals NaN). */
static int feq(float a, float b)
{
    return memcmp(&a, &b, sizeof(a)) == 0;
}

static int rec_eq(const struct rec *a, const struct rec *b)
{
    const struct fart_phy_rx_meta *x = &a->meta, *y = &b->meta;
    return a->len == b->len && a->hash == b->hash && x->start == y->start &&
           x->end == y->end && feq(x->rssi_db, y->rssi_db) &&
           feq(x->snr_db, y->snr_db) && feq(x->evm_db, y->evm_db) &&
           feq(x->cfo_hz, y->cfo_hz) && x->crc_ok == y->crc_ok &&
           x->phy_id == y->phy_id && x->carrier_valid == y->carrier_valid &&
           feq(x->carrier_i, y->carrier_i) && feq(x->carrier_q, y->carrier_q) &&
           x->ber_valid == y->ber_valid && feq(x->ber, y->ber) &&
           feq(x->ber_post, y->ber_post) && x->harq == y->harq;
}

struct variant {
    const char *name;
    int code;          /* FART_PHY_CODE_* */
    bool cc;           /* carrier function */
    double low_if;     /* front end, Hz; 0 = none */
};

static fart_phy_t *open_phy(const struct variant *v, struct log *l)
{
    struct fart_phy_config cfg = { .profile = 1, .rx_cb = log_cb,
                                   .rx_user = l };
    fart_phy_t *p = fart_phy_create(&cfg);
    if (!p)
        return NULL;
    fart_phy_set_code(p, v->code);
    if (v->cc)
        fart_phy_set_carrier_cancel(p, true);
    if (v->low_if != 0) {
        struct fart_rf_config fc = { .low_if_hz = v->low_if };
        p = fart_phy_frontend_wrap(p, 62500, &fc);
    }
    return p;
}

/* A stream of bursts of random length (some of 1500 bytes) at Es/N0
 * es, with a carrier offset, a delay of a fraction of a sample and a
 * sample clock offset per burst. The caller frees *x. */
static size_t make_stream(fart_phy_t *p, uint64_t *s, double es,
                          fart_cf32_t **x)
{
    size_t total = 0, cap = 0;
    fart_cf32_t *strm = NULL;
    for (int b = 0; b < 8; b++) {
        size_t len = b % 3 == 0 ? 1500 : (size_t)rng_range(s, 1, 400);
        uint8_t fr[1500];
        rng_bytes(s, fr, len);
        size_t a = p->ops->airtime(p, len), gap = rng_range(s, 300, 1300);
        size_t seg = gap + a + 40;
        fart_cf32_t *tx = calloc(a, sizeof(*tx));
        p->ops->modulate(p, fr, len, tx, a);
        if (total + seg > cap) {
            cap = 2 * (total + seg);
            strm = realloc(strm, cap * sizeof(*strm));
        }
        frac_resample(tx, a, (double)gap + rng_unit(s),
                      b % 2 ? 20.0 : -20.0, strm + total, seg);
        double ph = 6.28 * rng_unit(s);
        apply_cfo(strm + total, seg, (rng_unit(s) - 0.5) * 1500.0, 62500,
                  &ph);
        total += seg;
        free(tx);
    }
    add_awgn(s, strm, total,
             fart_phy_profile_symbol_energy(1) / pow(10.0, es / 10.0));
    *x = strm;
    return total;
}

/* Feed n samples in blocks of random size 1 .. maxb (0: one block). */
static void feed(fart_phy_t *p, const fart_cf32_t *x, size_t n,
                 uint64_t seed, size_t maxb)
{
    size_t off = 0;
    while (off < n) {
        size_t m = maxb ? rng_range(&seed, 1, (uint32_t)maxb) : n;
        if (m > n - off)
            m = n - off;
        p->ops->receive(p, x + off, m, 1000 + off);
        off += m;
    }
}

static void test_rx_blocks(void)
{
    static const struct variant vs[] = {
        { "conv", FART_PHY_CODE_CONV, false, 0 },
        { "ldpc", FART_PHY_CODE_LDPC, false, 0 },
        { "conv+cc", FART_PHY_CODE_CONV, true, 0 },
    };
    static const double es[] = { 1.5, 2.5, 4.0, 25.0 };
    unsigned frames = 0, good = 0;
    for (unsigned vi = 0; vi < sizeof(vs) / sizeof(vs[0]); vi++)
        for (unsigned ei = 0; ei < sizeof(es) / sizeof(es[0]); ei++) {
            static struct log ref, l;
            memset(&ref, 0, sizeof(ref));
            uint64_t s = 77 + 13 * vi + ei;
            fart_phy_t *p = open_phy(&vs[vi], &ref);
            CHECK(p != NULL, "create %s", vs[vi].name);
            if (!p)
                return;
            fart_cf32_t *x;
            size_t n = make_stream(p, &s, es[ei], &x);
            /* reference: one block */
            feed(p, x, n, 0, 0);
            p->ops->destroy(p);
            frames += ref.n;
            for (unsigned i = 0; i < ref.n; i++)
                good += ref.r[i].meta.crc_ok;
            /* blocks of random size from 1 sample up */
            static const size_t maxb[] = { 1, 7, 62, 300, 5000 };
            for (unsigned bi = 0; bi < sizeof(maxb) / sizeof(maxb[0]); bi++) {
                memset(&l, 0, sizeof(l));
                p = open_phy(&vs[vi], &l);
                feed(p, x, n, 1000 + bi, maxb[bi]);
                p->ops->destroy(p);
                CHECK(l.n == ref.n, "%s Es/N0 %.1f blocks <= %zu: %u frames, "
                      "not %u", vs[vi].name, es[ei], maxb[bi], l.n, ref.n);
                for (unsigned i = 0; i < l.n && i < ref.n; i++)
                    CHECK(rec_eq(&l.r[i], &ref.r[i]),
                          "%s Es/N0 %.1f blocks <= %zu: frame %u differs",
                          vs[vi].name, es[ei], maxb[bi], i);
            }
            free(x);
        }
    /* the test must have frames with and without a good CRC, and with
     * decisions that the decoder corrected (low Es/N0) */
    CHECK(good > 60 && frames > good + 10, "%u frames, %u good", frames, good);
    printf("rx: %u frames (%u with a good CRC) equal in all block sizes\n",
           frames, good);
}

static void test_tx_pieces(void)
{
    static const double lif[] = { 0, 7000, 15625 };
    static const size_t lens[] = { 1, 2, 27, 100, 777, 1500 };
    uint64_t s = 5;
    unsigned n_ok = 0;
    for (unsigned fi = 0; fi < 3; fi++) {
        struct variant v = { "tx", FART_PHY_CODE_CONV, false, lif[fi] };
        struct log l;
        fart_phy_t *p = open_phy(&v, &l);
        CHECK(p && p->ops->mod_begin && p->ops->mod_pull, "no mod_pull");
        if (!p || !p->ops->mod_begin)
            return;
        for (int code = 0; code < 2; code++) {
            fart_phy_set_code(fart_phy_frontend_inner(p), code);
            for (unsigned li = 0; li < sizeof(lens) / sizeof(lens[0]); li++) {
                uint8_t fr[1500];
                rng_bytes(&s, fr, lens[li]);
                size_t a = p->ops->airtime(p, lens[li]);
                fart_cf32_t *w = calloc(a, sizeof(*w));
                fart_cf32_t *q = calloc(a + 8, sizeof(*q));
                CHECK(p->ops->modulate(p, fr, lens[li], w, a) == (long)a,
                      "modulate");
                for (int rep = 0; rep < 3; rep++) {
                    memset(q, 0, (a + 8) * sizeof(*q));
                    CHECK(p->ops->mod_begin(p, fr, lens[li]) == (long)a,
                          "mod_begin");
                    size_t pos = 0, m;
                    uint32_t maxb = rep == 0 ? 1 : rep == 1 ? 62 : 3000;
                    while ((m = p->ops->mod_pull(p, q + pos,
                                                 rng_range(&s, 1, maxb))) > 0)
                        pos += m;
                    CHECK(pos == a, "pulled %zu of %zu", pos, a);
                    CHECK(p->ops->mod_pull(p, q + pos, 8) == 0, "after end");
                    bool same = memcmp(w, q, a * sizeof(*w)) == 0;
                    CHECK(same, "low IF %.0f code %d len %zu pieces <= %u: "
                          "samples differ", lif[fi], code, lens[li], maxb);
                    n_ok += same;
                }
                free(w);
                free(q);
            }
        }
        p->ops->destroy(p);
    }
    printf("tx: %u bursts in pieces equal to modulate()\n", n_ok);
}

static void test_viterbi(void)
{
    fart_viterbi_t *v = vit_new(1600);
    static const int codes[] = { FART_PHY_FEC_CONV_R12, FART_PHY_FEC_CONV_R34,
                                 FART_CONV_K9_R12 };
    uint64_t s = 9;
    unsigned bad = 0, runs = 0;
    for (int it = 0; it < 400; it++) {
        int c = codes[it % 3];
        size_t nb = c == FART_CONV_K9_R12 ? 4 : rng_range(&s, 1, 1600);
        size_t ne = fart_conv_enc_bytes(c, nb);
        uint8_t *msg = malloc(nb), *enc = malloc(ne), *soft = malloc(8 * ne);
        uint8_t *o1 = malloc(nb), *o2 = malloc(nb);
        rng_bytes(&s, msg, nb);
        fart_conv_encode(c, msg, nb, enc);
        int mode = (it / 3) % 4;
        for (size_t i = 0; i < 8 * ne; i++) {
            unsigned bit = (enc[i / 8] >> (7 - i % 8)) & 1u;
            uint64_t r = rng_next(&s);
            switch (mode) {
            case 0: /* noise around the code word */
                soft[i] = (uint8_t)(bit ? 160 + r % 96 : r % 96);
                if (r % 7 == 0)
                    soft[i] = (uint8_t)(255 - soft[i]);
                break;
            case 1: /* random */
                soft[i] = (uint8_t)r;
                break;
            case 2: /* only the extremes: the largest metrics */
                soft[i] = r & 1 ? 255 : 0;
                break;
            default: /* many equal metrics */
                soft[i] = (uint8_t)(127 + r % 2);
                break;
            }
        }
        fart_viterbi_set_scalar(v, true);
        fart_viterbi_decode(v, c, soft, nb, o1);
        fart_viterbi_set_scalar(v, false);
        fart_viterbi_decode(v, c, soft, nb, o2);
        bad += memcmp(o1, o2, nb) != 0;
        runs++;
        free(msg);
        free(enc);
        free(soft);
        free(o1);
        free(o2);
    }
    free(v);
    CHECK(bad == 0, "vector Viterbi differs in %u of %u runs", bad, runs);
    printf("viterbi: %u runs, vector and 32 bit decoder equal\n", runs);
}

int main(void)
{
    test_viterbi();
    test_tx_pieces();
    test_rx_blocks();
    if (test_failures)
        fprintf(stderr, "%d failures\n", test_failures);
    return test_failures ? 1 : 0;
}
