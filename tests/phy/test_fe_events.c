/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Events of the receiver front end (fart/fe.h), on the front end alone in
 * a static block of memory, for the linear and the GMSK framing:
 *   - a burst gives SYNC, HEADER, the symbols of the header (linear: SOFT
 *     without soft bits), SOFT events of the payload that follow each
 *     other without a hole and add up to the symbols and soft bits that
 *     HEADER announced, and END at the end of the burst; GMSK: IQ events
 *     with the samples of the burst, in order and each before the SOFT
 *     event whose symbols need them;
 *   - each SYNC has a new burst number, and every later event of the
 *     burst carries it;
 *   - a gap in the samples during a burst gives DROP (gap), a stronger
 *     burst inside an open one with capture gives DROP (capture) and a
 *     SYNC of the new burst, and noise alone gives no event;
 *   - the events do not depend on the size of the blocks of samples;
 *   - the events do not depend on the absolute sample index: a stream
 *     that crosses 2^31 or 2^32 gives the same events, shifted.
 */
#include "phy_test_util.h"
#include "fart/fe.h"

#define MAXEV 4096

struct trace {
    struct fart_fe_event ev[MAXEV];
    size_t len[MAXEV];
    uint64_t hash[MAXEV];
    unsigned n;
};

static void on_event(void *user, const struct fart_fe_event *ev,
                     const void *data, size_t len)
{
    struct trace *t = user;
    if (t->n >= MAXEV)
        return;
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < len; i++)
        h = (h ^ ((const uint8_t *)data)[i]) * 1099511628211ull;
    t->ev[t->n] = *ev;
    t->len[t->n] = len;
    t->hash[t->n] = h;
    t->n++;
}

static uint8_t fe_mem[1u << 20];

static fart_fe_t *open_fe(unsigned id, struct trace *t, float capture_db)
{
    struct fart_fe_rx_config c = { .profile = id };
    struct fart_fe_sink sink = { on_event, t };
    size_t n = fart_fe_mem_size(&c);
    CHECK(n > 0 && n <= sizeof(fe_mem), "profile %u: mem_size %zu", id, n);
    CHECK(fart_fe_init(fe_mem, n - 1, &c, &sink) == NULL, "short block");
    fart_fe_t *fe = fart_fe_init(fe_mem, n, &c, &sink);
    CHECK(fe != NULL, "init");
    if (fe && capture_db > 0)
        fart_fe_set_capture(fe, capture_db);
    return fe;
}

/* Bursts of the lengths len[] at Es/N0 es (dB), a gap of 2000 samples
 * between them, burst b at amp[b] relative to the first; burst `inside`
 * (if >= 0) starts in the middle of the burst before it. */
static size_t make(unsigned id, const size_t *len, const double *amp,
                   unsigned nb, int inside, double es, uint64_t seed,
                   fart_cf32_t **out)
{
    struct fart_phy_config c = { .profile = id };
    fart_phy_t *tx = fart_phy_create(&c);
    size_t cap = 4000, pos = 2000;
    for (unsigned b = 0; b < nb; b++)
        cap += tx->ops->airtime(tx, len[b]) + 2000;
    fart_cf32_t *x = calloc(cap, sizeof(*x));
    uint64_t s = seed;
    for (unsigned b = 0; b < nb; b++) {
        uint8_t fr[1600];
        rng_bytes(&s, fr, len[b]);
        size_t a = tx->ops->airtime(tx, len[b]);
        fart_cf32_t *y = calloc(a, sizeof(*y));
        tx->ops->modulate(tx, fr, len[b], y, a);
        if ((int)b == inside)
            pos -= tx->ops->airtime(tx, len[b - 1]) / 2 + 2000;
        for (size_t i = 0; i < a; i++)
            x[pos + i] += (float)amp[b] * y[i];
        pos += a + 2000;
        free(y);
    }
    add_awgn(&s, x, cap, fart_phy_profile_symbol_energy(id) /
                             pow(10.0, es / 10.0));
    tx->ops->destroy(tx);
    *out = x;
    return cap;
}

static void feed(fart_fe_t *fe, const fart_cf32_t *x, size_t n, size_t blk,
                 fart_sample_t t0)
{
    for (size_t o = 0; o < n; o += blk)
        fart_fe_samples(fe, x + o, n - o < blk ? n - o : blk, t0 + o);
}

/* The events of each burst in order; returns the number of complete
 * bursts (SYNC .. END). */
static unsigned check_order(const struct trace *t, unsigned id)
{
    unsigned done = 0;
    uint32_t burst = 0;
    int state = 0; /* 0 none, 1 after SYNC, 2 after HEADER */
    uint32_t nsym = 0, nbits = 0, next_sym = 0, next_bit = 0;
    bool lin = id != 1;
    fart_sample_t start = 0, iq_next = 0;
    unsigned k = fart_phy_profile_get(id)->k;
    for (unsigned i = 0; i < t->n; i++) {
        const struct fart_fe_event *e = &t->ev[i];
        CHECK(e->framing == (lin ? FART_PHY_FRAMING_LINEAR
                                 : FART_PHY_FRAMING_GMSK), "framing");
        switch (e->type) {
        case FART_FE_EV_SYNC:
            CHECK(state == 0, "p%u ev %u: SYNC inside a burst", id, i);
            CHECK(e->burst == burst + 1, "p%u: burst %u after %u", id,
                  e->burst, burst);
            CHECK(e->u.sync.sub < e->u.sync.sub_steps, "sub");
            burst = e->burst;
            start = e->index;
            state = 1;
            break;
        case FART_FE_EV_HEADER:
            CHECK(state == 1 && e->burst == burst, "p%u ev %u: HEADER", id, i);
            /* the bursts of these tests are clean: no channel error in
             * their headers; the linear framing trains its equaliser */
            CHECK(e->u.header.nerr == 0 &&
                  (lin ? e->u.header.train != FART_FE_TRAIN_NONE &&
                         e->u.header.gain > 0.5f
                       : e->u.header.train == FART_FE_TRAIN_NONE),
                  "p%u ev %u: nerr %u train %u gain %.2f", id, i, e->u.header.nerr,
                  e->u.header.train, e->u.header.gain);
            nsym = e->u.header.nsym;
            nbits = e->u.header.nbits;
            /* linear: the header symbols come first; GMSK: the payload
             * after lead, sync and header, up to the tail */
            next_sym = lin ? 64 : 130;
            if (!lin)
                nsym -= 4;
            next_bit = 0;
            iq_next = start + 2 * k + 1;
            state = 2;
            break;
        case FART_FE_EV_IQ:
            CHECK(!lin && state == 2 && e->burst == burst, "p%u ev %u: IQ", id,
                  i);
            CHECK(e->index == iq_next && t->len[i] == 8u * e->u.iq.n,
                  "p%u ev %u: IQ at %llu, not %llu", id, i,
                  (unsigned long long)e->index, (unsigned long long)iq_next);
            iq_next += e->u.iq.n;
            break;
        case FART_FE_EV_SOFT: {
            const struct fart_fe_soft *s = &e->u.soft;
            CHECK(state == 2 && e->burst == burst, "p%u ev %u: SOFT", id, i);
            CHECK(s->first_sym == next_sym && s->first_bit == next_bit,
                  "p%u ev %u: SOFT %u/%u after %u/%u", id, i, s->first_sym,
                  s->first_bit, next_sym, next_bit);
            CHECK(t->len[i] == (lin ? s->nsym * 12u + s->nbits : 2u * s->nsym),
                  "SOFT data");
            if (!lin)
                CHECK(s->nbits == s->nsym &&
                      iq_next >= start + (s->first_sym + s->nsym) * k,
                      "p%u ev %u: SOFT before its samples", id, i);
            next_sym += s->nsym;
            next_bit += s->nbits;
            break;
        }
        case FART_FE_EV_END:
            CHECK(state == 2 && e->burst == burst, "p%u ev %u: END", id, i);
            CHECK(next_sym == nsym && next_bit == nbits,
                  "p%u: END after %u of %u symbols, %u of %u bits", id,
                  next_sym, nsym, next_bit, nbits);
            CHECK(!lin || e->u.end.power_n > 0, "power");
            state = 0;
            done++;
            break;
        case FART_FE_EV_DROP:
            CHECK(state != 0 && e->burst == burst, "p%u ev %u: DROP", id, i);
            state = 0;
            break;
        default:
            CHECK(0, "event type %u", e->type);
        }
    }
    return done;
}

static unsigned count(const struct trace *t, int type, int reason)
{
    unsigned n = 0;
    for (unsigned i = 0; i < t->n; i++)
        if (t->ev[i].type == type &&
            (reason < 0 || t->ev[i].u.drop.reason == reason))
            n++;
    return n;
}

static struct trace t1, t2;

static void test_bursts(unsigned id)
{
    static const size_t len[] = { 40, 700, 13, 1500 };
    static const double amp[] = { 1, 1, 1, 1 };
    fart_cf32_t *x;
    size_t n = make(id, len, amp, 4, -1, 25.0, id, &x);

    memset(&t1, 0, sizeof(t1));
    fart_fe_t *fe = open_fe(id, &t1, 0);
    feed(fe, x, n, 100000, 1000);
    unsigned done = check_order(&t1, id);
    CHECK(done == 4, "p%u: %u bursts, not 4", id, done);
    CHECK(count(&t1, FART_FE_EV_SOFT, -1) > 8, "p%u: SOFT in chunks", id);

    /* the same events in blocks of 333 samples; only the cuts of the
     * SOFT and IQ events differ */
    memset(&t2, 0, sizeof(t2));
    fe = open_fe(id, &t2, 0);
    feed(fe, x, n, 333, 1000);
    unsigned e1 = 0, e2 = 0;
    for (unsigned i = 0; i < t1.n; i++)
        e1 += t1.ev[i].type != FART_FE_EV_SOFT && t1.ev[i].type != FART_FE_EV_IQ;
    for (unsigned i = 0; i < t2.n; i++)
        e2 += t2.ev[i].type != FART_FE_EV_SOFT && t2.ev[i].type != FART_FE_EV_IQ;
    CHECK(e1 == e2 && check_order(&t2, id) == 4,
          "p%u: other events in blocks of 333", id);

    /* a gap in the third burst */
    memset(&t2, 0, sizeof(t2));
    fe = open_fe(id, &t2, 0);
    size_t cut = 2000 + 3 * 2000 + 1000;
    struct fart_phy_config c = { .profile = id };
    fart_phy_t *tx = fart_phy_create(&c);
    cut += tx->ops->airtime(tx, len[0]) + tx->ops->airtime(tx, len[1]) +
           tx->ops->airtime(tx, len[2]) + tx->ops->airtime(tx, len[3]) / 2;
    tx->ops->destroy(tx);
    feed(fe, x, cut, 5000, 1000);
    feed(fe, x + cut + 50, n - cut - 50, 5000, 1000 + cut + 50);
    check_order(&t2, id);
    CHECK(count(&t2, FART_FE_EV_DROP, FART_FE_DROP_GAP) == 1,
          "p%u: DROP gap", id);
    CHECK(count(&t2, FART_FE_EV_END, -1) == 3, "p%u: 3 bursts before the gap",
          id);
    free(x);

    /* noise alone */
    memset(&t2, 0, sizeof(t2));
    fe = open_fe(id, &t2, 0);
    fart_cf32_t *z = calloc(200000, sizeof(*z));
    uint64_t s = 99;
    add_awgn(&s, z, 200000, 1.0);
    feed(fe, z, 200000, 4096, 0);
    free(z);
    CHECK(count(&t2, FART_FE_EV_HEADER, -1) == 0 &&
          count(&t2, FART_FE_EV_END, -1) == 0, "p%u: a burst in noise", id);
    printf("p%u: %u events, %u bursts\n", id, t1.n, done);
}

/* The bursts of test_bursts() with the stream index starting at t0, so
 * that the stream crosses t0 + n/2: the same events as from index 1000,
 * each index shifted by t0 - 1000. On a target with a 32 bit long (the
 * Cortex-M33) this checks that no sample index goes through long. */
static void test_index(unsigned id, fart_sample_t mid)
{
    static const size_t len[] = { 40, 700, 13, 1500 };
    static const double amp[] = { 1, 1, 1, 1 };
    fart_cf32_t *x;
    size_t n = make(id, len, amp, 4, -1, 25.0, id, &x);
    fart_sample_t t0 = mid - n / 2;

    memset(&t1, 0, sizeof(t1));
    feed(open_fe(id, &t1, 0), x, n, 4096, 1000);
    memset(&t2, 0, sizeof(t2));
    feed(open_fe(id, &t2, 0), x, n, 4096, t0);
    free(x);
    CHECK(check_order(&t2, id) == 4 && t1.n == t2.n,
          "p%u from %llu: %u events, not %u", id, (unsigned long long)t0,
          t2.n, t1.n);
    for (unsigned i = 0; i < t1.n && i < t2.n; i++) {
        const struct fart_fe_event *a = &t1.ev[i], *b = &t2.ev[i];
        bool same = a->type == b->type && a->burst == b->burst &&
                    t1.len[i] == t2.len[i] && t1.hash[i] == t2.hash[i] &&
                    (a->index == 0 ? b->index == 0
                                   : b->index - t0 == a->index - 1000);
        CHECK(same, "p%u from %llu: event %u type %u at %llu, not %u at %llu",
              id, (unsigned long long)t0, i, b->type,
              (unsigned long long)b->index, a->type,
              (unsigned long long)(a->index - 1000 + t0));
        if (!same)
            break;
    }
}

/* A burst 12 dB stronger starts in the middle of the first one. */
static void test_capture(unsigned id)
{
    static const size_t len[] = { 600, 300 };
    static const double amp[] = { 1, 4 };
    fart_cf32_t *x;
    size_t n = make(id, len, amp, 2, 1, 25.0, 7 + id, &x);
    memset(&t1, 0, sizeof(t1));
    fart_fe_t *fe = open_fe(id, &t1, 3.0f);
    feed(fe, x, n, 1024, 0);
    check_order(&t1, id);
    CHECK(count(&t1, FART_FE_EV_DROP, FART_FE_DROP_CAPTURE) == 1,
          "p%u: DROP capture", id);
    CHECK(count(&t1, FART_FE_EV_END, -1) == 1, "p%u: the strong burst", id);
    struct fart_fe_stats st;
    fart_fe_get_stats(fe, &st);
    CHECK(st.captured == 1, "p%u: captured %llu", id,
          (unsigned long long)st.captured);
    free(x);
}

int main(void)
{
    struct fart_fe_rx_config c = { .profile = 99 };
    CHECK(fart_fe_mem_size(&c) == 0, "unknown profile");
    test_bursts(1);
    test_bursts(3);
    test_bursts(8);
    for (unsigned id = 1; id <= 8; id += 7) {
        test_index(id, UINT64_C(1) << 31);
        test_index(id, UINT64_C(1) << 32);
        test_index(id, UINT64_C(3) << 40);
    }
    test_capture(1);
    test_capture(4);
    test_capture(10);
    if (test_failures)
        fprintf(stderr, "%d failures\n", test_failures);
    else
        printf("fe_events: ok\n");
    return test_failures ? 1 : 0;
}
