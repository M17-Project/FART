/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Event tap of the burst PHYs (fart_phy_set_event_tap()) and the header
 * of a burst sent (fart_phy_tx_header()), for the GMSK profile 1 and the
 * linear profiles 3 and 9:
 *   - the tap gets SYNC, HEADER and END of every burst, no SOFT or IQ,
 *     and the rx_cb of a burst comes after the tap of its END;
 *   - the header of the HEADER event is the one of fart_phy_tx_header()
 *     of the sender, also with the LDPC code and another redundancy
 *     version;
 *   - a PHY whose events come from a front end elsewhere
 *     (fart_phy_rx_event()) gives the tap the same events;
 *   - a NULL tap is off;
 *   - rx_cb names the burst of its frame (fart_phy_rx_meta.burst) as the
 *     events do, and fart_phy_linear_rx_source() gives the stored channel
 *     of that burst its station, which the next HEADER names.
 */
#include <string.h>

#include "phy_test_util.h"
#include "fart/fe.h"

#define NB 3u
#define MAXEV 64u

struct tap {
    uint8_t type[MAXEV];
    struct fart_fe_event ev[MAXEV];
    unsigned n;
    unsigned rx_after_end;  /* rx_cb calls that came just after an END */
    unsigned rx;
    uint32_t rx_burst[MAXEV]; /* fart_phy_rx_meta.burst of each rx_cb */
};

static void on_tap(void *user, const struct fart_fe_event *ev)
{
    struct tap *t = user;
    if (t->n < MAXEV) {
        t->type[t->n] = ev->type;
        t->ev[t->n] = *ev;
    }
    t->n++;
}

static void on_rx(void *user, const uint8_t *frame, size_t len,
                  const struct fart_phy_rx_meta *m)
{
    struct tap *t = user;
    (void)frame;
    (void)len;
    if (t->rx < MAXEV)
        t->rx_burst[t->rx] = m->burst;
    t->rx++;
    if (t->n && t->n <= MAXEV && t->type[t->n - 1] == FART_FE_EV_END)
        t->rx_after_end++;
}

static fart_phy_t *open_phy(unsigned id, struct tap *t)
{
    struct fart_phy_config cfg = { .profile = id, .rx_cb = on_rx, .rx_user = t };
    return fart_phy_create(&cfg);
}

/* NB bursts of len[] bytes with 2000 samples of noise around each. */
static size_t make(fart_phy_t *tx, const size_t *len, fart_cf32_t **out,
                   uint8_t hdr[NB][4], uint64_t seed)
{
    size_t total = 2000;
    for (unsigned b = 0; b < NB; b++)
        total += tx->ops->airtime(tx, len[b]) + 2000;
    fart_cf32_t *x = calloc(total, sizeof(*x));
    size_t at = 2000;
    for (unsigned b = 0; b < NB; b++) {
        uint8_t fr[1500];
        rng_bytes(&seed, fr, len[b]);
        CHECK(fart_phy_tx_header(tx, len[b], hdr[b]) == 0, "tx header %u", b);
        long n = tx->ops->modulate(tx, fr, len[b], x + at, total - at);
        at += (size_t)n + 2000;
    }
    add_awgn(&seed, x, total, 1e-4);
    *out = x;
    return total;
}

static void check_trace(const struct tap *t, unsigned id, uint8_t hdr[NB][4],
                        const char *how)
{
    CHECK(t->n == 3 * NB, "p%u %s: %u events, not %u", id, how, t->n, 3 * NB);
    for (unsigned b = 0; b < NB && 3 * b + 2 < t->n; b++) {
        const struct fart_fe_event *e = &t->ev[3 * b];
        CHECK(e[0].type == FART_FE_EV_SYNC && e[1].type == FART_FE_EV_HEADER &&
              e[2].type == FART_FE_EV_END, "p%u %s: burst %u: events %u %u %u", id,
              how, b, e[0].type, e[1].type, e[2].type);
        CHECK(memcmp(e[1].u.header.hdr, hdr[b], 4) == 0,
              "p%u %s: burst %u: header %02x%02x%02x%02x, sent %02x%02x%02x%02x", id,
              how, b, e[1].u.header.hdr[0], e[1].u.header.hdr[1], e[1].u.header.hdr[2],
              e[1].u.header.hdr[3], hdr[b][0], hdr[b][1], hdr[b][2], hdr[b][3]);
    }
    CHECK(t->rx == NB && t->rx_after_end == NB, "p%u %s: rx_cb %u, after END %u", id,
          how, t->rx, t->rx_after_end);
}

struct remote {
    fart_phy_t *be;
};

static void to_be(void *user, const struct fart_fe_event *ev, const void *data,
                  size_t len)
{
    struct remote *r = user;
    fart_phy_rx_event(r->be, ev, data, len);
}

static uint8_t fe_mem[1u << 22];

static void test_profile(unsigned id, int code, unsigned rv)
{
    static const size_t len[NB] = { 40, 333, 1200 };
    struct tap t0 = { 0 }, t1 = { 0 }, t2 = { 0 };
    fart_phy_t *tx = open_phy(id, &t0);
    if (code >= 0)
        CHECK(fart_phy_set_code(tx, code) == 0, "p%u code %d", id, code);
    CHECK(fart_phy_set_tx_rv(tx, rv) == 0 || rv == 0, "p%u rv %u", id, rv);
    uint8_t hdr[NB][4];
    fart_cf32_t *x;
    size_t n = make(tx, len, &x, hdr, 100 + id);
    CHECK(fart_phy_tx_header(tx, 0, hdr[0]) == -1, "p%u: no header of 0 bytes", id);

    /* the front end in the PHY */
    fart_phy_t *rx = open_phy(id, &t1);
    CHECK(fart_phy_set_event_tap(rx, on_tap, &t1) == 0, "p%u: tap", id);
    for (size_t o = 0; o < n; o += 256)
        rx->ops->receive(rx, x + o, n - o < 256 ? n - o : 256, o);
    check_trace(&t1, id, hdr, "local");

    /* the front end elsewhere, its events into a back end */
    fart_phy_t *be = open_phy(id, &t2);
    CHECK(fart_phy_set_event_tap(be, on_tap, &t2) == 0, "p%u: tap remote", id);
    struct remote r = { be };
    struct fart_fe_rx_config rc = { .profile = id };
    struct fart_fe_sink sink = { to_be, &r };
    size_t ms = fart_fe_mem_size(&rc);
    fart_fe_t *fe = ms <= sizeof(fe_mem) ? fart_fe_init(fe_mem, ms, &rc, &sink) : NULL;
    CHECK(fe != NULL, "p%u: front end", id);
    if (fe) {
        for (size_t o = 0; o < n; o += 256)
            fart_fe_samples(fe, x + o, n - o < 256 ? n - o : 256, o);
        check_trace(&t2, id, hdr, "remote");
        size_t ne = t1.n < MAXEV ? t1.n : MAXEV;
        CHECK(t1.n == t2.n && memcmp(t1.ev, t2.ev, ne * sizeof(t1.ev[0])) == 0,
              "p%u: the same events local and remote", id);
    }

    /* off: the bursts again, and no event comes */
    CHECK(fart_phy_set_event_tap(rx, NULL, NULL) == 0, "p%u: tap off", id);
    rx->ops->rx_gap(rx);
    rx->ops->receive(rx, x, n, 10 * n);
    CHECK(t1.n == 3 * NB && t1.rx == 2 * NB, "p%u: no events with the tap off, rx %u",
          id, t1.rx);

    free(x);
    tx->ops->destroy(tx);
    rx->ops->destroy(rx);
    be->ops->destroy(be);
}

/* Profile 3 with the warm start: the station of each frame goes back to
 * the front end after receive() returns, as fartd does it. */
static void test_source(void)
{
    static const size_t len[NB] = { 40, 333, 1200 };
    struct tap t0 = { 0 }, t1 = { 0 };
    fart_phy_t *tx = open_phy(3, &t0);
    uint8_t hdr[NB][4];
    fart_cf32_t *x;
    size_t n = make(tx, len, &x, hdr, 7);
    fart_phy_t *rx = open_phy(3, &t1);
    CHECK(fart_phy_set_event_tap(rx, on_tap, &t1) == 0, "tap");
    unsigned named = 0;
    for (size_t o = 0; o < n; o += 256) {
        rx->ops->receive(rx, x + o, n - o < 256 ? n - o : 256, o);
        for (; named < t1.rx; named++)
            CHECK(fart_phy_linear_rx_source(rx, t1.rx_burst[named], 0x0077) == 0,
                  "rx_source %u", named);
    }
    check_trace(&t1, 3, hdr, "source");
    for (unsigned b = 0; b < NB && 3 * b + 2 < t1.n; b++) {
        const struct fart_fe_event *h = &t1.ev[3 * b + 1];
        CHECK(t1.rx_burst[b] == h->burst, "burst %u: rx_cb names burst %u, the events %u", b,
              t1.rx_burst[b], h->burst);
        CHECK(b == 0 ? h->u.header.train == FART_FE_TRAIN_NOCHAN && h->u.header.row == 0 &&
                           h->u.header.row_src == FART_FE_SRC_NONE
                     : h->u.header.train == FART_FE_TRAIN_WARM && h->u.header.row == 1 &&
                           h->u.header.row_src == 0x0077,
              "burst %u: train %u row %u station %#x", b, h->u.header.train, h->u.header.row,
              h->u.header.row_src);
    }
    CHECK(fart_phy_linear_rx_source(tx, 1, 0x0077) == 0, "a linear PHY");
    struct tap tg = { 0 };
    fart_phy_t *g = open_phy(1, &tg);
    CHECK(fart_phy_linear_rx_source(g, 1, 0x0077) == -1, "not for GMSK");
    free(x);
    tx->ops->destroy(tx);
    rx->ops->destroy(rx);
    g->ops->destroy(g);
}

int main(void)
{
    test_profile(1, -1, 0);
    test_profile(3, -1, 0);
    test_profile(3, FART_PHY_CODE_LDPC, 2);
    test_profile(9, -1, 1);
    test_source();
    if (test_failures) {
        printf("%d failures\n", test_failures);
        return 1;
    }
    printf("PASS\n");
    return 0;
}
