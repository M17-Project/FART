/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Relay through the hotspot and COPE (src/mac/relay.c and the section
 * "Relay and COPE" of src/mac/mac.c): the codecs, the pool, and a
 * hotspot with two clients that do not hear each other, on the perfect
 * channel of hotspot_rig.h.
 */
#include <stdlib.h>
#include <string.h>

#include "hotspot_rig.h"
#include "relay.h"
#include "test_util.h"

#define HS  0x0001u
#define CA  0x0010u
#define CC  0x0020u

/* ---------------------------------------------------------- codecs */

static void test_relay_hdr(void)
{
    struct fart_relay_hdr h = { .dst = 0x1234, .src = 0x0042, .rid = 0xBEEF,
                                .pt = FART_PT_IPV4 }, g;
    uint8_t b[8];

    fart_relay_put_hdr(b, &h);
    CHECK_EQ(b[0], 0x34);
    CHECK_EQ(b[1], 0x12);
    CHECK_EQ(b[4], 0xEF);
    CHECK_EQ(b[5], 0xBE);
    CHECK_EQ(b[6], FART_PT_IPV4);
    CHECK_EQ(fart_relay_parse(b, 7, &g), 0);
    CHECK_EQ(g.dst, 0x1234);
    CHECK_EQ(g.src, 0x0042);
    CHECK_EQ(g.rid, 0xBEEF);
    CHECK_EQ(g.pt, FART_PT_IPV4);
    CHECK_EQ(fart_relay_parse(b, 6, &g), -1);
    h.dst = FART_ADDR_BROADCAST;
    fart_relay_put_hdr(b, &h);
    CHECK_EQ(fart_relay_parse(b, 7, &g), -1);
    h.dst = 0x0042; /* to itself */
    fart_relay_put_hdr(b, &h);
    CHECK_EQ(fart_relay_parse(b, 7, &g), -1);
}

static void test_coded_codec(void)
{
    uint8_t n0[40], n1[300], buf[400], out[300];
    struct fart_frame_hdr h = { .version = FART_MAC_VERSION,
        .type = FART_FT_CODED, .network_id = NET, .dst = CA, .src = HS };
    struct fart_coded c = { .dst = { CA, CC }, .seqctl = { 0x0150, 0x0A20 },
                            .len = { 40, 300 }, .key = { 9, 0x1234 } }, p;

    for (unsigned i = 0; i < sizeof(n0); i++)
        n0[i] = (uint8_t)(3 * i + 1);
    for (unsigned i = 0; i < sizeof(n1); i++)
        n1[i] = (uint8_t)(7 * i + 5);
    size_t len = fart_coded_build(buf, sizeof(buf), &h, &c, n0, n1);
    CHECK_EQ(len, FART_CODED_HDR_LEN + 300);
    CHECK_EQ(buf[0] & 0x1F, FART_FT_CODED);
    CHECK_EQ(fart_coded_parse(buf, len, &p), 0);
    CHECK_EQ(p.dst[0], CA);
    CHECK_EQ(p.dst[1], CC);
    CHECK_EQ(p.seqctl[0], 0x0150);
    CHECK_EQ(p.seqctl[1], 0x0A20);
    CHECK_EQ(p.len[0], 40);
    CHECK_EQ(p.len[1], 300);
    CHECK_EQ(p.key[0], 9);
    CHECK_EQ(p.key[1], 0x1234);
    /* receiver 0 holds n1, receiver 1 holds n0 */
    CHECK_EQ(fart_coded_decode(buf, &p, 0, n1, 300, out), 0);
    CHECK(memcmp(out, n0, 40) == 0);
    CHECK_EQ(fart_coded_decode(buf, &p, 1, n0, 40, out), 0);
    CHECK(memcmp(out, n1, 300) == 0);
    CHECK_EQ(fart_coded_decode(buf, &p, 1, n0, 39, out), -1);
    CHECK_EQ(fart_coded_decode(buf, &p, 2, n0, 40, out), -1);
    /* malformed */
    CHECK_EQ(fart_coded_parse(buf, len - 1, &p), -1);
    CHECK_EQ(fart_coded_parse(buf, 23, &p), -1);
    CHECK_EQ(fart_coded_build(buf, len - 1, &h, &c, n0, n1), 0);
    c.dst[1] = CA;
    CHECK_EQ(fart_coded_build(buf, sizeof(buf), &h, &c, n0, n1), len);
    CHECK_EQ(fart_coded_parse(buf, len, &p), -1); /* same receiver twice */
    c.dst[1] = CC;
    c.len[0] = 5; /* shorter than a relay header */
    len = fart_coded_build(buf, sizeof(buf), &h, &c, n0, n1);
    CHECK_EQ(fart_coded_parse(buf, len, &p), -1);
    /* the frame parser knows the minimum length */
    struct fart_frame_hdr fh;
    CHECK_EQ(fart_frame_parse(buf, 23, &fh), -1);
    CHECK_EQ(fart_frame_parse(buf, 24, &fh), 0);
}

static void test_pool(void)
{
    struct fart_relay_pool p;
    uint8_t d[16];
    size_t len = 0;

    fart_relay_pool_init(&p);
    CHECK(fart_relay_pool_get(&p, 1, 0, 100, &len) == NULL);
    for (unsigned i = 0; i < 2 * FART_RELAY_POOL; i++) {
        memset(d, (int)i, sizeof(d));
        CHECK_EQ(fart_relay_pool_put(&p, (uint16_t)i, d, 1 + i % 16, i), 0);
    }
    /* only the last FART_RELAY_POOL ids are there */
    CHECK(fart_relay_pool_get(&p, FART_RELAY_POOL - 1u, 200, 1000, &len) ==
          NULL);
    const uint8_t *e = fart_relay_pool_get(&p, 2 * FART_RELAY_POOL - 1u, 200,
                                           1000, &len);
    CHECK(e != NULL);
    CHECK_EQ(len, 1 + (2 * FART_RELAY_POOL - 1u) % 16);
    CHECK_EQ(e[0], (uint8_t)(2 * FART_RELAY_POOL - 1u));
    /* an id that was never stored */
    CHECK(fart_relay_pool_get(&p, 5, 200, 1000, &len) == NULL);
    /* too old */
    CHECK(fart_relay_pool_get(&p, 2 * FART_RELAY_POOL - 1u, 5000, 1000,
                              &len) == NULL);
    /* a new MSDU with an id in use replaces the old one */
    memset(d, 0xEE, sizeof(d));
    CHECK_EQ(fart_relay_pool_put(&p, FART_RELAY_POOL + 3u, d, 4, 300), 0);
    e = fart_relay_pool_get(&p, FART_RELAY_POOL + 3u, 300, 1000, &len);
    CHECK(e && len == 4 && e[0] == 0xEE);
    fart_relay_pool_free(&p);
}

/* --------------------------------------------------------- network */

/* What each station got: the counter in the first bytes of each MSDU. */
struct got {
    int n;
    fart_addr_t src[512];
    uint32_t id[512];
    uint8_t pt[512];
    size_t len[512];
    int bad;                     /* content not the expected pattern */
};
static struct got got[NSTA];

static void pattern(uint8_t *b, size_t len, uint32_t id)
{
    for (size_t i = 0; i < len; i++)
        b[i] = (uint8_t)(id * 31u + i * 7u);
    if (len >= 4) {
        b[0] = (uint8_t)id;
        b[1] = (uint8_t)(id >> 8);
        b[2] = (uint8_t)(id >> 16);
        b[3] = (uint8_t)(id >> 24);
    }
}

static void t_deliver(void *u, fart_addr_t src, uint8_t pt,
                      const uint8_t *msdu, size_t len)
{
    struct sta *s = u;
    struct got *g = &got[s->idx];
    uint8_t want[2304];
    uint32_t id = len >= 4 ? (uint32_t)msdu[0] | (uint32_t)msdu[1] << 8 |
                             (uint32_t)msdu[2] << 16 |
                             (uint32_t)msdu[3] << 24 : 0;

    pattern(want, len, id);
    if (memcmp(want, msdu, len) != 0)
        g->bad++;
    if (g->n < 512) {
        g->src[g->n] = src;
        g->id[g->n] = id;
        g->pt[g->n] = pt;
        g->len[g->n] = len;
        g->n++;
    }
}

static struct fart_mac_ops t_ops;

static uint8_t t_access;

static struct sta *add(struct net *n, uint8_t role, fart_addr_t addr,
                       const char *cs, uint32_t flags, uint8_t agg)
{
    struct fart_mac_config c = rig_cfg(role, addr, cs, FART_MAC_AUTH_OFF,
                                       false);
    static const uint8_t ip[4] = { 10, 73, 0, 1 };
    static const uint8_t first[4] = { 10, 73, 0, 10 };
    struct sta *s = &n->s[n->n];

    c.flags = flags;
    c.agg_max_frames = agg;
    c.rts_threshold = 64; /* the clients are hidden from each other */
    c.queue_limit = 64;
    if (role == FART_MAC_ROLE_HOTSPOT) {
        c.net_name = "RELAY";
        memcpy(c.ipv4, ip, 4);
        c.ipv4_prefix = 24;
        memcpy(c.pool.ipv4_first, first, 4);
        c.pool.ipv4_count = 10;
        c.pool.ipv4_prefix = 24;
    }
    memset(s, 0, sizeof(*s));
    s->net = n;
    s->idx = n->n;
    s->rnd = 0x777 + 31u * (unsigned)n->n;
    c.access = t_access;
    s->m = fart_mac_create(&c, &t_ops, s);
    CHECK(s->m != NULL);
    n->n++;
    return s;
}

/* Hotspot (index 0) and two clients A (1) and C (2) that do not hear
 * each other. Returns after both are associated and all HELLOs are in. */
static void cell(struct net *n, uint32_t hs_flags, uint32_t cl_flags,
                 uint8_t agg)
{
    t_ops = rig_ops;
    t_ops.deliver = t_deliver;
    memset(got, 0, sizeof(got));
    memset(n, 0, sizeof(*n));
    /* COPE codes the MSDUs that wait together in the queue of the
     * hotspot. The numbers of CODED bursts in these tests are the ones
     * of the random access; with the ordered access the hotspot gets
     * the medium between its clients and less waits there. */
    t_access = ((hs_flags | cl_flags) & FART_MAC_F_COPE)
                   ? FART_MAC_ACCESS_RANDOM : FART_MAC_ACCESS_ORDER;
    add(n, FART_MAC_ROLE_HOTSPOT, HS, "TESTH", hs_flags, agg);
    add(n, FART_MAC_ROLE_CLIENT, CA, "TESTA", cl_flags, agg);
    add(n, FART_MAC_ROLE_CLIENT, CC, "TESTC", cl_flags, agg);
    n->cut[1][2] = n->cut[2][1] = true;
    CHECK(net_until_state(n, &n->s[1], FART_ASSOC_ASSOCIATED, 20 * SEC));
    CHECK(net_until_state(n, &n->s[2], FART_ASSOC_ASSOCIATED, 20 * SEC));
    net_run(n, 5 * SEC); /* the HELLOs of the clients reach the hotspot */
}

static void send_ids(struct sta *s, fart_addr_t dst, uint32_t first,
                     unsigned count, size_t len)
{
    uint8_t b[2304];

    for (unsigned i = 0; i < count; i++) {
        pattern(b, len, first + i);
        CHECK_EQ(fart_mac_send(s->m, dst, FART_PT_TEST, b, len), 0);
    }
}

/* Station idx got exactly ids first .. first+count-1 from src, in order. */
static void check_got(int idx, fart_addr_t src, uint32_t first,
                      unsigned count, size_t len)
{
    struct got *g = &got[idx];
    unsigned k = 0;

    CHECK_EQ(g->bad, 0);
    for (int i = 0; i < g->n; i++) {
        if (g->src[i] != src)
            continue;
        CHECK_EQ(g->id[i], first + k);
        CHECK_EQ(g->len[i], len);
        CHECK_EQ(g->pt[i], FART_PT_TEST);
        k++;
    }
    CHECK_EQ(k, count);
}

static void run_idle(struct net *n, unsigned max_ms)
{
    for (unsigned i = 0; i < max_ms; i++) {
        bool busy = false;
        for (int k = 0; k < n->n; k++)
            if (fart_mac_queue_len(n->s[k].m))
                busy = true;
        if (!busy)
            break;
        net_step(n);
    }
    net_run(n, 2 * SEC);
}

/* Without relay, the hidden clients can not reach each other. */
static void test_no_relay(void)
{
    struct net n;

    uint8_t b[100] = { 0 };

    cell(&n, 0, 0, 0);
    /* C is not a partner of A: A does not hear it */
    CHECK_EQ(fart_mac_send(n.s[1].m, CC, FART_PT_TEST, b, sizeof(b)), -1);
    CHECK_EQ(fart_mac_send(n.s[1].m, CC, FART_PT_TEST, b, sizeof(b)), -1);
    run_idle(&n, 30 * SEC);
    CHECK_EQ(got[2].n, 0);
    CHECK_EQ(sta_stats(&n.s[1]).tx_not_partner, 2);
    CHECK_EQ(sta_stats(&n.s[0]).relay_fwd, 0);
    net_free(&n);
}

/* The relay sends directly only to a partner: a peer that A hears is
 * not one, so its MSDU goes to the hotspot, which relays only to its
 * clients and drops it. */
static void test_relay_direct_partner_only(void)
{
    struct net n;
    uint8_t b[100] = { 0 };

    cell(&n, FART_MAC_F_RELAY, FART_MAC_F_RELAY, 0);
    add(&n, FART_MAC_ROLE_PEER, 0x40, "TESTP", 0, 0);
    net_run(&n, 5 * SEC);
    struct fart_mac_neighbour nb[4];
    size_t k = fart_mac_get_neighbours(n.s[1].m, nb, 4);
    bool heard = false;
    for (size_t i = 0; i < k && i < 4; i++)
        if (nb[i].addr == 0x40)
            heard = !nb[i].partner;
    CHECK(heard);
    CHECK_EQ(fart_mac_send(n.s[1].m, 0x40, FART_PT_TEST, b, sizeof(b)), 0);
    run_idle(&n, 10 * SEC);
    CHECK_EQ(sta_stats(&n.s[1]).relay_tx, 1);
    CHECK_EQ(sta_stats(&n.s[0]).relay_drop, 1);
    CHECK_EQ(got[3].n, 0);
    net_free(&n);
}

/* The CAPS bits follow the flags. */
static void test_caps(void)
{
    struct net n;
    struct fart_mac_neighbour nb[4];

    cell(&n, FART_MAC_F_RELAY | FART_MAC_F_COPE,
         FART_MAC_F_RELAY | FART_MAC_F_COPE, 0);
    size_t k = fart_mac_get_neighbours(n.s[1].m, nb, 4);
    CHECK_EQ(k, 1);
    CHECK((nb[0].caps & FART_CAP_RELAY) && (nb[0].caps & FART_CAP_COPE));
    k = fart_mac_get_neighbours(n.s[0].m, nb, 4);
    CHECK_EQ(k, 2);
    for (size_t i = 0; i < k; i++) {
        CHECK(!(nb[i].caps & FART_CAP_RELAY)); /* only a hotspot relays */
        CHECK(nb[i].caps & FART_CAP_COPE);
    }
    net_free(&n);
    /* a client without relay does not announce COPE */
    cell(&n, FART_MAC_F_RELAY, FART_MAC_F_COPE, 0);
    k = fart_mac_get_neighbours(n.s[0].m, nb, 4);
    for (size_t i = 0; i < k; i++)
        CHECK(!(nb[i].caps & FART_CAP_COPE));
    k = fart_mac_get_neighbours(n.s[1].m, nb, 4);
    CHECK(k == 1 && (nb[0].caps & FART_CAP_RELAY) &&
          !(nb[0].caps & FART_CAP_COPE));
    net_free(&n);
}

/* Relay without coding: one way and both ways, the source is the
 * originator, the bytes arrive unchanged. */
static void test_relay(void)
{
    struct net n;

    cell(&n, FART_MAC_F_RELAY, FART_MAC_F_RELAY, 0);
    send_ids(&n.s[1], CC, 100, 10, 300);
    send_ids(&n.s[2], CA, 500, 10, 50);
    run_idle(&n, 60 * SEC);
    check_got(2, CA, 100, 10, 300);
    check_got(1, CC, 500, 10, 50);
    struct fart_mac_stats h = sta_stats(&n.s[0]);
    CHECK_EQ(h.relay_fwd, 20);
    CHECK_EQ(h.relay_drop, 0);
    CHECK_EQ(h.cope_tx, 0);
    CHECK_EQ(sta_stats(&n.s[1]).relay_tx, 10);
    CHECK_EQ(sta_stats(&n.s[2]).relay_rx, 10);
    CHECK_EQ(got[0].n, 0); /* the hotspot delivers nothing of it */
    /* the client still talks to the hotspot directly */
    send_ids(&n.s[1], HS, 900, 1, 20);
    run_idle(&n, 10 * SEC);
    CHECK_EQ(got[0].n, 1);
    CHECK_EQ(sta_stats(&n.s[1]).relay_tx, 10);
    /* broadcasts are not relayed */
    uint8_t b[20];
    pattern(b, sizeof(b), 77);
    CHECK_EQ(fart_mac_send(n.s[1].m, FART_ADDR_BROADCAST, FART_PT_TEST, b,
                           sizeof(b)), 0);
    run_idle(&n, 10 * SEC);
    CHECK_EQ(got[2].n, 10);
    /* the upper layer can not send the relay payload type itself */
    CHECK_EQ(fart_mac_send(n.s[1].m, CC, FART_PT_RELAY, b, sizeof(b)), -1);
    net_free(&n);
}

/* COPE: two flows in opposite directions are coded; everything arrives
 * once and in order; fewer bursts of the hotspot than MSDUs it relays. */
static void cope_both_ways(uint8_t agg, size_t la, size_t lc,
                           unsigned min_coded)
{
    struct net n;

    cell(&n, FART_MAC_F_RELAY | FART_MAC_F_COPE,
         FART_MAC_F_RELAY | FART_MAC_F_COPE, agg);
    send_ids(&n.s[1], CC, 1000, 30, la);
    send_ids(&n.s[2], CA, 2000, 30, lc);
    run_idle(&n, 120 * SEC);
    check_got(2, CA, 1000, 30, la);
    check_got(1, CC, 2000, 30, lc);
    struct fart_mac_stats h = sta_stats(&n.s[0]);
    struct fart_mac_stats a = sta_stats(&n.s[1]);
    struct fart_mac_stats c = sta_stats(&n.s[2]);
    CHECK_EQ(h.relay_fwd, 60);
    CHECK(h.cope_tx >= min_coded);
    CHECK_EQ(h.cope_tx_native, 2 * h.cope_tx);
    CHECK_EQ(a.cope_rx_nokey + c.cope_rx_nokey, 0);
    /* a CODED burst can be repeated (collision of the hidden clients) */
    CHECK(a.cope_rx_decoded + c.cope_rx_decoded <= 2 * h.cope_tx);
    CHECK(a.cope_rx_decoded + c.cope_rx_decoded >= h.cope_tx);
    printf("  %u MPDUs per aggregate, %zu B / %zu B: %llu CODED bursts, "
           "%llu DATA bursts of the hotspot for 60 MSDUs\n", agg ? agg : 1u,
           la, lc, (unsigned long long)h.cope_tx,
           (unsigned long long)h.tx_data);
    CHECK_EQ(h.msdu_dropped, 0);
    CHECK_EQ(h.msdu_delivered, 60);
    if (agg <= 1)
        CHECK(h.tx_data < 60);
    net_free(&n);
}

static void test_cope(void)
{
    cope_both_ways(0, 400, 400, 10);
}

static void test_cope_unequal(void)
{
    cope_both_ways(0, 1200, 40, 10); /* data one way, short packets back */
}

static void test_cope_with_aggregation(void)
{
    /* With deep queues the hotspot sends aggregates, not CODED frames */
    cope_both_ways(16, 400, 400, 0);
}

/* Light traffic with aggregation on: the queues hold one MSDU, the
 * hotspot codes, and coded MSDUs and aggregates mix without loss. How
 * often the two single MSDUs wait together at the hotspot depends on the
 * phase of the rounds: with 0.6 s between them it happens four times. */
static void test_cope_mixed_with_aggregates(void)
{
    struct net n;

    cell(&n, FART_MAC_F_RELAY | FART_MAC_F_COPE,
         FART_MAC_F_RELAY | FART_MAC_F_COPE, 16);
    uint32_t ia = 1, ic = 1001;
    for (int round = 0; round < 12; round++) {
        unsigned k = round % 3 == 0 ? 6u : 1u; /* bursts and single MSDUs */
        send_ids(&n.s[1], CC, ia, k, 300);
        send_ids(&n.s[2], CA, ic, k, 300);
        ia += k;
        ic += k;
        net_run(&n, 600);
    }
    run_idle(&n, 120 * SEC);
    check_got(2, CA, 1, ia - 1, 300);
    check_got(1, CC, 1001, ic - 1001, 300);
    struct fart_mac_stats h = sta_stats(&n.s[0]);
    CHECK(h.cope_tx >= 1);
    CHECK(h.tx_agg >= 1);
    CHECK_EQ(h.msdu_dropped, 0);
    printf("  aggregation on, light load: %llu CODED bursts, %llu aggregates\n",
           (unsigned long long)h.cope_tx, (unsigned long long)h.tx_agg);
    net_free(&n);
}

/* Without COPE at one client the hotspot does not code. */
static void test_cope_needs_both(void)
{
    struct net n;

    cell(&n, FART_MAC_F_RELAY | FART_MAC_F_COPE, FART_MAC_F_RELAY, 0);
    send_ids(&n.s[1], CC, 1, 10, 200);
    send_ids(&n.s[2], CA, 50, 10, 200);
    run_idle(&n, 60 * SEC);
    check_got(2, CA, 1, 10, 200);
    check_got(1, CC, 50, 10, 200);
    CHECK_EQ(sta_stats(&n.s[0]).cope_tx, 0);
    net_free(&n);
}

/* Step until the hotspot starts a CODED burst while no client sends:
 * a burst that meets another one is lost for both receivers. */
static bool until_coded(struct net *n, unsigned ms)
{
    int before = n->s[0].ntx[FART_FT_CODED];

    for (unsigned i = 0; i < ms; i++) {
        net_step(n);
        if (n->s[0].ntx[FART_FT_CODED] != before) {
            if (!n->s[1].on_air && !n->s[2].on_air)
                return true;
            before = n->s[0].ntx[FART_FT_CODED];
        }
    }
    return false;
}

/* One receiver misses the CODED frame: the other one acknowledges, the
 * missing MSDU goes again as normal DATA. One ACK is lost: the native
 * retransmission is a duplicate at the receiver and is dropped there. */
static void test_cope_losses(void)
{
    struct net n;

    cell(&n, FART_MAC_F_RELAY | FART_MAC_F_COPE,
         FART_MAC_F_RELAY | FART_MAC_F_COPE, 0);
    send_ids(&n.s[1], CC, 1, 20, 300);
    send_ids(&n.s[2], CA, 101, 20, 300);
    CHECK(until_coded(&n, 60 * SEC));
    /* C does not hear the CODED frame, and it sends nothing meanwhile:
     * a hidden C would meet the late ACK of A at the hotspot */
    n.cut[0][2] = true;
    fart_mac_set_tx_enable(n.s[2].m, false);
    net_run(&n, 100);
    n.cut[0][2] = false;
    fart_mac_set_tx_enable(n.s[2].m, true);
    run_idle(&n, 60 * SEC);
    check_got(1, CC, 101, 20, 300);
    check_got(2, CA, 1, 20, 300);
    struct fart_mac_stats h = sta_stats(&n.s[0]);
    CHECK(h.cope_ack_split >= 1);
    CHECK_EQ(h.msdu_delivered, 40);
    CHECK_EQ(h.msdu_dropped, 0);

    /* now the ACK of C is lost: the hotspot repeats the MSDU for C as
     * normal DATA, C drops it as a duplicate */
    uint64_t split = h.cope_ack_split;
    uint64_t dup = sta_stats(&n.s[2]).rx_dup;
    send_ids(&n.s[1], CC, 21, 20, 300);
    send_ids(&n.s[2], CA, 121, 20, 300);
    CHECK(until_coded(&n, 60 * SEC));
    n.cut[2][0] = true;                 /* the hotspot does not hear C */
    net_run(&n, 100);
    n.cut[2][0] = false;
    run_idle(&n, 60 * SEC);
    check_got(1, CC, 101, 40, 300);
    check_got(2, CA, 1, 40, 300);
    CHECK(sta_stats(&n.s[0]).cope_ack_split > split);
    CHECK(sta_stats(&n.s[2]).rx_dup > dup);
    CHECK_EQ(sta_stats(&n.s[0]).msdu_delivered, 80);
    net_free(&n);
}

/* A CODED frame whose key is not in the pool is not acknowledged. */
static void test_cope_nokey(void)
{
    struct net n;
    uint8_t n0[40], n1[40], buf[128];
    struct fart_relay_hdr r0 = { .dst = CA, .src = CC, .rid = 1,
                                 .pt = FART_PT_TEST };
    struct fart_relay_hdr r1 = { .dst = CC, .src = CA, .rid = 99,
                                 .pt = FART_PT_TEST };

    cell(&n, FART_MAC_F_RELAY | FART_MAC_F_COPE,
         FART_MAC_F_RELAY | FART_MAC_F_COPE, 0);
    memset(n0, 1, sizeof(n0));
    memset(n1, 2, sizeof(n1));
    fart_relay_put_hdr(n0, &r0);
    fart_relay_put_hdr(n1, &r1);
    struct fart_frame_hdr h = { .version = FART_MAC_VERSION,
        .type = FART_FT_CODED, .network_id = NET, .dst = CA, .src = HS };
    struct fart_coded c = { .dst = { CA, CC }, .seqctl = { 0x10, 0x20 },
                            .len = { 40, 40 }, .key = { 99, 1 } };
    size_t len = fart_coded_build(buf, sizeof(buf), &h, &c, n0, n1);
    int acks = n.s[1].ntx[FART_FT_ACK];
    fart_mac_rx(n.s[1].m, buf, len, n.now, -40.0f, 20.0f);
    net_run(&n, 1 * SEC);
    CHECK_EQ(sta_stats(&n.s[1]).cope_rx, 1);
    CHECK_EQ(sta_stats(&n.s[1]).cope_rx_nokey, 1);
    CHECK_EQ(n.s[1].ntx[FART_FT_ACK], acks);
    CHECK_EQ(got[1].n, 0);
    net_free(&n);
}

int main(void)
{
    /* helpers of hotspot_rig.h that this test does not use */
    (void)net_add;
    (void)rig_db;
    RUN(test_relay_hdr);
    RUN(test_coded_codec);
    RUN(test_pool);
    RUN(test_no_relay);
    RUN(test_relay_direct_partner_only);
    RUN(test_caps);
    RUN(test_relay);
    RUN(test_cope);
    RUN(test_cope_unequal);
    RUN(test_cope_with_aggregation);
    RUN(test_cope_mixed_with_aggregates);
    RUN(test_cope_needs_both);
    RUN(test_cope_losses);
    RUN(test_cope_nokey);
    TEST_END();
}
