/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * HARQ sender policy of the MAC (src/mac/mac_harq.h): the redundancy
 * version of each transmission, alone and in aggregates, the capability
 * bit, and the copies of a lost aggregate towards a receiver that
 * combines (agg_fail() in mac.c). One MAC driven by hand: 100 kS/s,
 * block 100 samples, airtime 100 + 8 * len.
 */
#include <string.h>

#include "fart/mac.h"
#include "mac_frame.h"
#include "mac_harq.h"
#include "test_util.h"

#define RATE 100000u
#define B    100u
#define NET  0x4D17u
#define ME   1u
#define PEER 2u
#define AIR(len) (100u + 8u * (len))
#define LOG  64

struct rig {
    fart_mac_t *m;
    fart_sample_t now;
    bool on_air;
    fart_sample_t t1;
    uint8_t frame[2048];
    size_t len;
    int ntx;
    /* every frame sent: type, sequence number, RV, the bytes */
    uint8_t type[LOG];
    uint16_t seq[LOG];
    unsigned rv[LOG];
    uint8_t fr[LOG][512];
    size_t flen[LOG];
};

static size_t cb_airtime(void *u, size_t len)
{
    (void)u;
    return AIR(len);
}

static int cb_transmit(void *u, const uint8_t *mpdu, size_t len)
{
    struct rig *r = u;

    if (r->on_air)
        return -1;
    r->on_air = true;
    r->t1 = r->now + AIR(len);
    memcpy(r->frame, mpdu, len);
    r->len = len;
    if (r->ntx < LOG) {
        r->type[r->ntx] = mpdu[0] & 0x1F;
        r->seq[r->ntx] = len >= 12 ? fart_seqctl_seq(fart_get16(mpdu + 10))
                                   : 0;
        r->rv[r->ntx] = fart_mac_tx_rv(r->m);
        r->flen[r->ntx] = len < sizeof(r->fr[0]) ? len : sizeof(r->fr[0]);
        memcpy(r->fr[r->ntx], mpdu, r->flen[r->ntx]);
    }
    r->ntx++;
    return 0;
}

static void cb_deliver(void *u, fart_addr_t src, uint8_t pt,
                       const uint8_t *msdu, size_t len)
{
    (void)u;
    (void)src;
    (void)pt;
    (void)msdu;
    (void)len;
}

static const struct fart_mac_ops ops = {
    .airtime = cb_airtime, .transmit = cb_transmit, .deliver = cb_deliver,
};

static uint32_t rig_harq_lat_us; /* harq_rx_latency_us of rig_init() */
static uint8_t rig_harq_comb;    /* harq_rx_combines of rig_init()   */

static void rig_init(struct rig *r, uint32_t flags, uint8_t agg)
{
    struct fart_mac_config c;

    memset(&c, 0, sizeof(c));
    c.addr = ME;
    c.network_id = NET;
    c.callsign = "TEST1";
    c.sample_rate = RATE;
    c.max_mpdu = 1600;
    c.seed = 7;
    c.block_samples = B;
    c.flags = flags | FART_MAC_F_NO_HELLO;
    c.agg_max_frames = agg;
    c.harq_rx_latency_us = rig_harq_lat_us;
    c.harq_rx_combines = rig_harq_comb;
    memset(r, 0, sizeof(*r));
    r->m = fart_mac_create(&c, &ops, r);
}

static void step(struct rig *r)
{
    r->now += B;
    if (r->on_air && r->t1 <= r->now) {
        r->on_air = false;
        fart_mac_tx_done(r->m, r->now);
    }
    fart_mac_tick(r->m, r->now, false, -100.0f);
}

static bool run_tx(struct rig *r, int max_steps)
{
    int before = r->ntx;

    for (int i = 0; i < max_steps; i++) {
        step(r);
        if (r->ntx > before && !r->on_air)
            return true;
    }
    return false;
}

static void hdr(struct fart_frame_hdr *h, uint8_t type)
{
    memset(h, 0, sizeof(*h));
    h->version = FART_MAC_VERSION;
    h->type = type;
    h->network_id = NET;
    h->dst = ME;
    h->src = PEER;
}

static void rx_hello(struct rig *r, uint32_t caps)
{
    uint8_t buf[64], v[6];
    struct fart_frame_hdr h;
    size_t len;

    hdr(&h, FART_FT_HELLO);
    h.dst = FART_ADDR_BROADCAST;
    len = fart_frame_build_hello(buf, sizeof(buf), &h, 0x1234u);
    fart_tlv_put(buf, sizeof(buf), &len, FART_TLV_CALLSIGN,
                 (const uint8_t *)"PEER", 4);
    fart_put32(v, caps);
    fart_put16(v + 4, 1600);
    fart_tlv_put(buf, sizeof(buf), &len, FART_TLV_CAPS, v, 6);
    step(r);
    fart_mac_rx(r->m, buf, len, r->now, -20.0f, 12.0f);
}

static void rx_ba(struct rig *r, uint16_t ssn, uint64_t map)
{
    uint8_t buf[64];
    struct fart_frame_hdr h;

    hdr(&h, FART_FT_BLOCK_ACK);
    size_t len = fart_frame_build_ba(buf, sizeof(buf), &h, ssn, 20,
                                     FART_BER_UNKNOWN, map);
    step(r);
    fart_mac_rx(r->m, buf, len, r->now, -20.0f, 12.0f);
}

static void rx_ack(struct rig *r, uint16_t seqctl)
{
    uint8_t buf[64];
    struct fart_frame_hdr h;

    hdr(&h, FART_FT_ACK);
    size_t len = fart_frame_build_ack(buf, sizeof(buf), &h, seqctl, 20);
    step(r);
    fart_mac_rx(r->m, buf, len, r->now, -20.0f, 12.0f);
}

/* Frames a and b of the log are copies of one MPDU: equal in every bit
 * outside fart_mac_harq_mask(), so a receiver can combine them. */
static bool same_outside_mask(const struct rig *r, int a, int b)
{
    uint8_t mask[16];
    size_t ml = fart_mac_harq_mask(mask, sizeof(mask));

    if (r->flen[a] != r->flen[b])
        return false;
    for (size_t k = 0; k < r->flen[a]; k++) {
        uint8_t mk = k < ml ? mask[k] : 0u;
        if ((r->fr[a][k] ^ r->fr[b][k]) & (uint8_t)~mk)
            return false;
    }
    return true;
}

static uint8_t flags_of(const struct rig *r, int k)
{
    return r->fr[k][1];
}

/* Step until frame number n (0 = the first) has left. */
static bool run_until(struct rig *r, int n)
{
    for (int i = 0; i < 40000 && (r->ntx <= n || r->on_air); i++)
        step(r);
    return r->ntx > n && !r->on_air;
}

/* The pure rules. */
static void test_policy(void)
{
    struct fart_mac_harq_tx s;
    const uint64_t keep = 1000;

    memset(&s, 0, sizeof(s));
    static const unsigned want[] = { 0, 1, 2, 3, 0, 1 };
    for (unsigned k = 0; k < 6; k++)
        CHECK_EQ(fart_mac_harq_next_rv(&s, true, 100 + 10 * k, keep),
                 want[k]);
    /* a long pause: the receiver has forgotten, start at RV 0 */
    CHECK_EQ(fart_mac_harq_next_rv(&s, true, 100 + 50 + keep + 1, keep), 0);
    CHECK_EQ(fart_mac_harq_next_rv(&s, true, 100 + 60 + keep + 1, keep), 1);
    /* a peer without incremental redundancy: always RV 0 */
    memset(&s, 0, sizeof(s));
    for (unsigned k = 0; k < 6; k++)
        CHECK_EQ(fart_mac_harq_next_rv(&s, false, 10 * k, keep), 0);
}

/* One MPDU without an ACK: the retransmissions cycle the RV, only
 * towards a peer with the bit and with the flag. */
static void test_single(void)
{
    static const struct { uint32_t flags, caps; bool ir; } v[] = {
        { FART_MAC_F_HARQ_IR, FART_CAP_HARQ | FART_CAP_HARQ_IR, true },
        { FART_MAC_F_HARQ_IR, FART_CAP_HARQ, false },
        { 0, FART_CAP_HARQ | FART_CAP_HARQ_IR, false },
    };
    for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
        struct rig r;
        uint8_t msdu[200];

        rig_init(&r, v[i].flags, 0);
        step(&r);
        step(&r);
        rx_hello(&r, FART_CAP_FRAG | v[i].caps);
        memset(msdu, 0x5A, sizeof(msdu));
        CHECK_EQ(fart_mac_send(r.m, PEER, FART_PT_TEST, msdu, sizeof(msdu)),
                 0);
        int n = 0;
        while (run_tx(&r, 20000) && n < 20)
            n++;
        struct fart_mac_stats st;
        fart_mac_get_stats(r.m, &st);
        CHECK_EQ(st.tx_data, FART_MAC_DEF_RETRY_LIMIT + 1u);
        for (int k = 0; k < r.ntx && k < LOG; k++) {
            CHECK_EQ(r.type[k], FART_FT_DATA);
            CHECK_EQ(r.rv[k], v[i].ir ? (unsigned)k % 4u : 0u);
            /* a plain retransmission differs only in the mask */
            CHECK(same_outside_mask(&r, 0, k));
            CHECK_EQ(!!(flags_of(&r, k) & FART_FF_RETRY), k > 0);
        }
        fart_mac_destroy(r.m);
    }
}

/* Four MSDUs: the first alone, then an aggregate of three. The
 * BLOCK_ACK reports one lost, the next aggregate sends it with RV 1. */
static void test_aggregate(void)
{
    struct rig r;
    uint8_t msdu[100];

    rig_init(&r, FART_MAC_F_HARQ_IR, 4);
    step(&r);
    step(&r);
    rx_hello(&r, FART_CAP_FRAG | FART_CAP_BLOCK_ACK | FART_CAP_HARQ |
                     FART_CAP_HARQ_IR);
    memset(msdu, 0x33, sizeof(msdu));
    for (int i = 0; i < 4; i++)
        CHECK_EQ(fart_mac_send(r.m, PEER, FART_PT_TEST, msdu, sizeof(msdu)),
                 0);
    /* the first MSDU alone opens the window (RV 0, a first copy) */
    CHECK(run_tx(&r, 20000));
    CHECK_EQ(r.type[0], FART_FT_DATA);
    CHECK_EQ(r.rv[0], 0u);
    rx_ack(&r, fart_seqctl(0, 0));
    /* the other three follow each other, one block apart */
    for (int i = 0; i < 20000 && (r.ntx < 4 || r.on_air); i++)
        step(&r);
    CHECK_EQ(r.ntx, 4);
    for (int i = 1; i <= 3; i++) {
        CHECK_EQ(r.type[i], FART_FT_DATA);
        CHECK_EQ(r.seq[i], (uint16_t)i);
        CHECK_EQ(r.rv[i], 0u);
    }
    /* 1 and 3 arrived, 2 is lost; a fourth MSDU joins */
    CHECK_EQ(fart_mac_send(r.m, PEER, FART_PT_TEST, msdu, sizeof(msdu)), 0);
    rx_ba(&r, 2, 0x2u);
    for (int i = 0; i < 20000 && (r.ntx < 6 || r.on_air); i++)
        step(&r);
    CHECK_EQ(r.ntx, 6);
    CHECK_EQ(r.type[4], FART_FT_DATA);
    CHECK_EQ(r.seq[4], 2u);
    CHECK_EQ(r.rv[4], 1u);
    CHECK_EQ(r.type[5], FART_FT_DATA);
    CHECK_EQ(r.seq[5], 4u);
    CHECK_EQ(r.rv[5], 0u);
    fart_mac_destroy(r.m);
}

/* One MSDU opens the window with PEER: a DATA frame with its own ACK.
 * Returns the next sequence number. */
static uint16_t open_window(struct rig *r)
{
    uint8_t msdu[100];
    int f = r->ntx;

    memset(msdu, 0x11, sizeof(msdu));
    CHECK_EQ(fart_mac_send(r->m, PEER, FART_PT_TEST, msdu, sizeof(msdu)), 0);
    CHECK(run_until(r, f));
    CHECK_EQ(r->type[f], FART_FT_DATA);
    CHECK_EQ(flags_of(r, f) & FART_FF_AGG, 0);
    rx_ack(r, fart_seqctl(r->seq[f], 0));
    CHECK_EQ(fart_mac_queue_len(r->m), 0);
    return (uint16_t)(r->seq[f] + 1u);
}

/* An aggregate without a BLOCK_ACK. Towards a receiver with
 * FART_CAP_HARQ the next access sends the same MPDUs again with RETRY,
 * equal to the first copies outside the mask, also when a new MSDU joins
 * the aggregate, and no BLOCK_ACK_REQ. Towards a receiver without the
 * capability (a station of the same network that does not combine) the
 * BLOCK_ACK_REQ comes first. */
static void test_lost_aggregate(void)
{
    for (int harq = 0; harq < 2; harq++) {
        struct fart_mac_stats st;
        struct rig r;
        uint8_t msdu[100];

        rig_init(&r, 0, 4);
        step(&r);
        step(&r);
        rx_hello(&r, FART_CAP_FRAG | FART_CAP_BLOCK_ACK |
                         (harq ? FART_CAP_HARQ : 0u));
        uint16_t s0 = open_window(&r);
        fart_mac_get_stats(r.m, &st);
        uint64_t bar0 = st.tx_bar;
        int f = r.ntx;

        for (int i = 0; i < 2; i++) {
            memset(msdu, 0x40 + i, sizeof(msdu));
            CHECK_EQ(fart_mac_send(r.m, PEER, FART_PT_TEST, msdu,
                                   sizeof(msdu)), 0);
        }
        CHECK(run_until(&r, f + 1));
        for (int i = 0; i < 2; i++) {
            CHECK_EQ(r.type[f + i], FART_FT_DATA);
            CHECK_EQ(r.seq[f + i], (uint16_t)(s0 + i));
            CHECK_EQ(flags_of(&r, f + i) & FART_FF_RETRY, 0);
        }
        CHECK(flags_of(&r, f + 1) & FART_FF_BA_REQ);
        /* no BLOCK_ACK */
        CHECK(run_until(&r, f + 2));
        fart_mac_get_stats(r.m, &st);
        if (!harq) {
            CHECK_EQ(r.type[f + 2], FART_FT_BLOCK_ACK_REQ);
            CHECK_EQ(st.tx_bar, bar0 + 1u);
            rx_ba(&r, s0, 0);
            CHECK(run_until(&r, f + 4));
            CHECK_EQ(r.seq[f + 3], s0);
            CHECK_EQ(r.seq[f + 4], (uint16_t)(s0 + 1));
            CHECK(flags_of(&r, f + 3) & FART_FF_RETRY);
            fart_mac_destroy(r.m);
            continue;
        }
        CHECK(run_until(&r, f + 3));
        for (int i = 0; i < 2; i++) {
            CHECK_EQ(r.type[f + 2 + i], FART_FT_DATA);
            CHECK_EQ(r.seq[f + 2 + i], (uint16_t)(s0 + i));
            CHECK(flags_of(&r, f + 2 + i) & FART_FF_RETRY);
            CHECK(same_outside_mask(&r, f + i, f + 2 + i));
        }
        CHECK(flags_of(&r, f + 3) & FART_FF_BA_REQ);
        /* a new MSDU joins the third copy: the repeated MPDUs still
         * differ only in the mask (BA_REQ moves, the duration grows) */
        memset(msdu, 0x7E, sizeof(msdu));
        CHECK_EQ(fart_mac_send(r.m, PEER, FART_PT_TEST, msdu, sizeof(msdu)),
                 0);
        CHECK(run_until(&r, f + 6));
        for (int i = 0; i < 2; i++) {
            CHECK_EQ(r.seq[f + 4 + i], (uint16_t)(s0 + i));
            CHECK(same_outside_mask(&r, f + i, f + 4 + i));
        }
        CHECK_EQ(flags_of(&r, f + 5) & FART_FF_BA_REQ, 0);
        CHECK_EQ(r.seq[f + 6], (uint16_t)(s0 + 2));
        CHECK_EQ(flags_of(&r, f + 6) & FART_FF_RETRY, 0);
        CHECK(flags_of(&r, f + 6) & FART_FF_BA_REQ);
        rx_ba(&r, (uint16_t)(s0 + 3), 0);
        CHECK_EQ(fart_mac_queue_len(r.m), 0);
        fart_mac_get_stats(r.m, &st);
        CHECK_EQ(st.tx_bar, bar0);
        CHECK_EQ(st.msdu_dropped, 0);
        fart_mac_destroy(r.m);
    }
}

static void send_n(struct rig *r, int n, uint8_t fill)
{
    uint8_t msdu[100];

    for (int i = 0; i < n; i++) {
        memset(msdu, fill + i, sizeof(msdu));
        CHECK_EQ(fart_mac_send(r->m, PEER, FART_PT_TEST, msdu, sizeof(msdu)),
                 0);
    }
}

/* Towards a receiver that combines, a queue out of step sends its data
 * and no BLOCK_ACK_REQ: (1) an MSDU of the window was given up while the
 * receiver holds a later one: the next MSDU goes alone with its own ACK,
 * and the aggregates go on after it; (2) the whole window was given up
 * after retry_limit + 1 accesses without an answer: the same. */
static void test_give_up_harq(void)
{
    struct fart_mac_stats st;
    struct rig r;

    rig_init(&r, 0, 4);
    step(&r);
    step(&r);
    rx_hello(&r, FART_CAP_FRAG | FART_CAP_BLOCK_ACK | FART_CAP_HARQ);
    uint16_t s0 = open_window(&r);

    /* (1) s0 never arrives, s0 + 1 does */
    int f = r.ntx;
    send_n(&r, 2, 0x20);
    CHECK(run_until(&r, f + 1));
    rx_ba(&r, s0, 0x2);
    for (unsigned k = 1; k <= FART_MAC_DEF_RETRY_LIMIT; k++) {
        CHECK(run_until(&r, f + 1 + (int)k));
        CHECK_EQ(r.seq[f + 1 + k], s0);
        rx_ba(&r, s0, 0x2);
    }
    fart_mac_get_stats(r.m, &st);
    CHECK_EQ(st.msdu_dropped, 1);
    f = r.ntx;
    send_n(&r, 2, 0x30);
    CHECK(run_until(&r, f));
    CHECK_EQ(r.type[f], FART_FT_DATA);
    CHECK_EQ(flags_of(&r, f) & (FART_FF_AGG | FART_FF_RETRY), 0);
    CHECK_EQ(r.seq[f], (uint16_t)(s0 + 2));
    rx_ack(&r, fart_seqctl(r.seq[f], 0));
    CHECK(run_until(&r, f + 1));
    CHECK_EQ(flags_of(&r, f + 1), FART_FF_AGG | FART_FF_BA_REQ);
    CHECK_EQ(r.seq[f + 1], (uint16_t)(s0 + 3));
    rx_ba(&r, (uint16_t)(s0 + 4), 0);
    CHECK_EQ(fart_mac_queue_len(r.m), 0);

    /* (2) no answer at all: 8 copies of the aggregate, then given up */
    f = r.ntx;
    send_n(&r, 2, 0x40);
    for (unsigned k = 0; k <= FART_MAC_DEF_RETRY_LIMIT; k++) {
        CHECK(run_until(&r, f + 2 * (int)k + 1));
        CHECK_EQ(r.seq[f + 2 * k], (uint16_t)(s0 + 4));
        CHECK(same_outside_mask(&r, f, f + 2 * (int)k));
    }
    for (int i = 0; i < 3000; i++)
        step(&r);
    fart_mac_get_stats(r.m, &st);
    CHECK_EQ(st.msdu_dropped, 3);
    CHECK_EQ(r.ntx, f + 2 * (FART_MAC_DEF_RETRY_LIMIT + 1));
    f = r.ntx;
    send_n(&r, 2, 0x50);
    CHECK(run_until(&r, f));
    CHECK_EQ(flags_of(&r, f) & FART_FF_AGG, 0);
    rx_ack(&r, fart_seqctl(r.seq[f], 0));
    CHECK(run_until(&r, f + 1));
    CHECK_EQ(flags_of(&r, f + 1), FART_FF_AGG | FART_FF_BA_REQ);
    CHECK_EQ(r.seq[f + 1], (uint16_t)(r.seq[f] + 1u));
    fart_mac_get_stats(r.m, &st);
    CHECK_EQ(st.tx_bar, 0);
    fart_mac_destroy(r.m);
}

static fart_sample_t end_of(const struct rig *r)
{
    return r->t1;
}

static uint16_t dur_of(const struct rig *r, int k)
{
    return fart_get16(r->fr[k] + 8);
}

/* harq_rx_latency_us (H): a retransmission waits H longer for its ACK, an
 * aggregate H longer for each repeated MPDU, and their duration fields
 * grow by the same time; a first transmission keeps its timing. */
static void test_harq_latency(void)
{
    const uint32_t H = 5000;     /* 50 ms in samples of 100 kS/s */
    const uint16_t HD = 500;     /* 50 ms in duration units      */
    struct fart_mac_timing t;
    struct fart_mac_stats st;
    struct rig r;
    uint8_t msdu[100];

    rig_harq_lat_us = 50000;
    /* one MSDU with its own ACK */
    rig_init(&r, 0, 0);
    CHECK_EQ(fart_mac_get_timing(r.m, &t), 0);
    step(&r);
    rx_hello(&r, FART_CAP_FRAG | FART_CAP_HARQ);
    memset(msdu, 0x61, sizeof(msdu));
    CHECK_EQ(fart_mac_send(r.m, PEER, FART_PT_TEST, msdu, sizeof(msdu)), 0);
    CHECK(run_until(&r, 0));
    fart_sample_t e = end_of(&r);
    /* the ACK of the first copy one block after its timeout is too late */
    while (r.now < e + t.ack_timeout + B)
        step(&r);
    rx_ack(&r, fart_seqctl(r.seq[0], 0));
    fart_mac_get_stats(r.m, &st);
    CHECK_EQ(st.msdu_delivered, 0);
    /* the second copy waits H longer, and says so */
    CHECK(run_until(&r, 1));
    CHECK(flags_of(&r, 1) & FART_FF_RETRY);
    CHECK_EQ(dur_of(&r, 1), dur_of(&r, 0) + HD);
    e = end_of(&r);
    while (r.now < e + t.ack_timeout + H / 2u)
        step(&r);
    rx_ack(&r, fart_seqctl(r.seq[1], 0));
    fart_mac_get_stats(r.m, &st);
    CHECK_EQ(st.msdu_delivered, 1);
    CHECK_EQ(st.ack_timeout, 1);
    fart_mac_destroy(r.m);

    /* an aggregate of two: the copy waits 2 H for its BLOCK_ACK */
    rig_init(&r, 0, 4);
    step(&r);
    rx_hello(&r, FART_CAP_FRAG | FART_CAP_BLOCK_ACK | FART_CAP_HARQ);
    uint16_t s0 = open_window(&r);
    int f = r.ntx;
    send_n(&r, 2, 0x70);
    CHECK(run_until(&r, f + 1));
    e = end_of(&r);
    while (r.now < e + t.ba_timeout + B)
        step(&r);
    rx_ba(&r, (uint16_t)(s0 + 2), 0);
    fart_mac_get_stats(r.m, &st);
    CHECK_EQ(st.msdu_delivered, 1); /* the one that opened the window */
    CHECK(run_until(&r, f + 3));
    CHECK_EQ(dur_of(&r, f + 2), dur_of(&r, f) + 2u * HD);
    CHECK_EQ(dur_of(&r, f + 3), dur_of(&r, f + 1) + 2u * HD);
    e = end_of(&r);
    while (r.now < e + t.ba_timeout + H + H / 2u)
        step(&r);
    rx_ba(&r, (uint16_t)(s0 + 2), 0);
    fart_mac_get_stats(r.m, &st);
    CHECK_EQ(st.msdu_delivered, 3);
    CHECK_EQ(fart_mac_queue_len(r.m), 0);
    fart_mac_destroy(r.m);

    /* a receiver without combining answers a copy as the first
     * transmission: no longer wait and no longer duration field */
    rig_init(&r, 0, 0);
    step(&r);
    rx_hello(&r, FART_CAP_FRAG);
    CHECK_EQ(fart_mac_send(r.m, PEER, FART_PT_TEST, msdu, sizeof(msdu)), 0);
    CHECK(run_until(&r, 0));
    e = end_of(&r);
    while (r.now < e + t.ack_timeout + B)
        step(&r);
    rx_ack(&r, fart_seqctl(r.seq[0], 0));
    CHECK(run_until(&r, 1));
    CHECK(flags_of(&r, 1) & FART_FF_RETRY);
    CHECK_EQ(dur_of(&r, 1), dur_of(&r, 0));
    e = end_of(&r);
    while (r.now < e + t.ack_timeout + B)
        step(&r);
    rx_ack(&r, fart_seqctl(r.seq[1], 0));
    fart_mac_get_stats(r.m, &st);
    CHECK_EQ(st.msdu_delivered, 0);
    CHECK_EQ(st.ack_timeout, 2);
    fart_mac_destroy(r.m);

    rig_harq_lat_us = 0;
}

/* The duration field of the first frame after a lost aggregate of two:
 * the BLOCK_ACK_REQ towards a receiver without combining, the copies
 * towards one with it. */
static uint16_t lost_agg_dur(uint32_t lat_us, uint32_t caps)
{
    struct rig r;
    uint16_t d;
    int f;

    rig_harq_lat_us = lat_us;
    rig_init(&r, 0, 4);
    step(&r);
    rx_hello(&r, FART_CAP_FRAG | FART_CAP_BLOCK_ACK | caps);
    open_window(&r);
    f = r.ntx;
    send_n(&r, 2, 0x70);
    CHECK(run_until(&r, f + 1));
    CHECK(run_until(&r, f + 2));
    d = dur_of(&r, f + 2);
    fart_mac_destroy(r.m);
    rig_harq_lat_us = 0;
    return d;
}

/* Towards a receiver without combining the frames after a lost
 * aggregate reserve no time for a combined decode, and towards one with
 * it they do. */
static void test_harq_latency_peer(void)
{
    CHECK_EQ(lost_agg_dur(50000, 0), lost_agg_dur(0, 0));
    CHECK(lost_agg_dur(50000, FART_CAP_HARQ) > lost_agg_dur(0, FART_CAP_HARQ));
}

/* Time from the end of the last frame until the MAC counts a BLOCK_ACK
 * timeout. */
static fart_sample_t wait_ba_timeout(struct rig *r)
{
    struct fart_mac_stats st;

    fart_mac_get_stats(r->m, &st);
    uint64_t n = st.ba_timeout;
    fart_sample_t e = end_of(r);
    for (int i = 0; i < 100000 && st.ba_timeout == n; i++) {
        step(r);
        fart_mac_get_stats(r->m, &st);
    }
    return r->now - e;
}

/* An aggregate of 16 MPDUs of which `retx` are retransmissions waits
 * min(retx, harq_rx_combines) times H longer for its BLOCK_ACK, and its
 * duration fields grow by the same time. Returns that time in samples,
 * from the timeout, after checking that the duration field agrees. */
static fart_sample_t agg_reserve(uint8_t comb, int retx)
{
    const uint32_t H = 5000;     /* 50 ms in samples of 100 kS/s */
    const uint16_t HD = 500;     /* 50 ms in duration units      */
    struct fart_mac_timing t;
    struct rig r;

    rig_harq_lat_us = 50000;
    rig_harq_comb = comb;
    rig_init(&r, 0, 16);
    CHECK_EQ(fart_mac_get_timing(r.m, &t), 0);
    step(&r);
    rx_hello(&r, FART_CAP_FRAG | FART_CAP_BLOCK_ACK | FART_CAP_HARQ);
    uint16_t s0 = open_window(&r);
    int f = r.ntx;
    /* the first aggregate: 16 first transmissions, no extra time */
    send_n(&r, 16, 0x20);
    CHECK(run_until(&r, f + 15));
    CHECK_EQ(flags_of(&r, f + 15) & FART_FF_RETRY, 0);
    fart_sample_t d = wait_ba_timeout(&r);
    CHECK(d >= t.ba_timeout && d < t.ba_timeout + 2u * B);
    /* it went again whole: a BLOCK_ACK says the last `retx` are lost, and
     * new MSDUs fill the next aggregate up to 16 */
    CHECK(run_until(&r, f + 31));
    send_n(&r, 16 - retx, 0x40);
    rx_ba(&r, (uint16_t)(s0 + 16 - retx), 0);
    int g = r.ntx;
    CHECK(run_until(&r, g + 15));
    int nretx = 0;
    for (int k = g; k < g + 16; k++)
        nretx += !!(flags_of(&r, k) & FART_FF_RETRY);
    CHECK_EQ(nretx, retx);
    unsigned n = (unsigned)retx < (comb ? comb : 2u) ? (unsigned)retx
                                                     : (comb ? comb : 2u);
    d = wait_ba_timeout(&r);
    CHECK(d >= t.ba_timeout + n * H && d < t.ba_timeout + n * H + 2u * B);
    /* the last MPDU reserves the BLOCK_ACK: the same extra time */
    CHECK_EQ(dur_of(&r, g + 15), dur_of(&r, f + 15) + n * HD);
    fart_mac_destroy(r.m);
    rig_harq_lat_us = 0;
    rig_harq_comb = 0;
    return d - t.ba_timeout;
}

/* The growth of the BLOCK_ACK timeout stops at harq_rx_combines (2 by
 * default): 0, 1, 2 and 16 retransmitted MPDUs, and the key at 1 and
 * 16. */
static void test_harq_reserve_cap(void)
{
    const fart_sample_t H = 5000;

    CHECK(agg_reserve(0, 0) < H);
    CHECK(agg_reserve(0, 1) / H == 1);
    CHECK(agg_reserve(0, 2) / H == 2);
    CHECK(agg_reserve(0, 16) / H == 2);
    CHECK(agg_reserve(1, 16) / H == 1);
    CHECK(agg_reserve(16, 16) / H == 16);
}

/* The HELLO announces incremental redundancy. */
static void test_caps(void)
{
    for (int on = 0; on < 2; on++) {
        struct fart_mac_config c;
        struct rig r;
        const uint8_t *v;
        size_t vl;

        memset(&c, 0, sizeof(c));
        c.addr = ME;
        c.network_id = NET;
        c.callsign = "TEST1";
        c.sample_rate = RATE;
        c.max_mpdu = 1600;
        c.seed = 7;
        c.block_samples = B;
        c.flags = FART_MAC_F_HARQ | (on ? FART_MAC_F_HARQ_IR : 0);
        memset(&r, 0, sizeof(r));
        r.m = fart_mac_create(&c, &ops, &r);
        CHECK(run_tx(&r, 2000));
        CHECK_EQ(r.frame[0] & 0x1F, FART_FT_HELLO);
        CHECK_EQ(r.rv[0], 0u);
        CHECK_EQ(fart_mac_tlv_find(r.frame + FART_HELLO_HDR_LEN,
                                   r.len - FART_HELLO_HDR_LEN, FART_TLV_CAPS,
                                   &v, &vl), 0);
        uint32_t caps = fart_get32(v);
        CHECK_EQ(!!(caps & FART_CAP_HARQ_IR), on);
        CHECK(caps & FART_CAP_HARQ);
        fart_mac_destroy(r.m);
    }
}

/* A new profile at run time: fart_mac_set_phy() says whether its PHY
 * combines, and the next HELLO announces it. */
static void test_caps_profile_change(void)
{
    struct fart_mac_config c;
    struct fart_mac_phy ph;
    struct rig r;
    const uint8_t *v;
    size_t vl;

    memset(&c, 0, sizeof(c));
    c.addr = ME;
    c.network_id = NET;
    c.callsign = "TEST1";
    c.sample_rate = RATE;
    c.max_mpdu = 1600;
    c.seed = 7;
    c.block_samples = B;
    c.flags = FART_MAC_F_HARQ;
    memset(&r, 0, sizeof(r));
    r.m = fart_mac_create(&c, &ops, &r);
    for (int on = 1; on >= 0; on--) {
        int f = r.ntx;

        if (!on) {
            memset(&ph, 0, sizeof(ph));
            ph.max_mpdu = 1600;
            ph.harq = false;
            CHECK_EQ(fart_mac_set_phy(r.m, &ph), 0);
        }
        CHECK(run_until(&r, f));
        CHECK_EQ(r.type[f], FART_FT_HELLO);
        CHECK_EQ(fart_mac_tlv_find(r.fr[f] + FART_HELLO_HDR_LEN,
                                   r.flen[f] - FART_HELLO_HDR_LEN,
                                   FART_TLV_CAPS, &v, &vl), 0);
        CHECK_EQ(!!(fart_get32(v) & FART_CAP_HARQ), on);
    }
    fart_mac_destroy(r.m);
}

int main(void)
{
    RUN(test_policy);
    RUN(test_single);
    RUN(test_aggregate);
    RUN(test_lost_aggregate);
    RUN(test_give_up_harq);
    RUN(test_harq_latency);
    RUN(test_harq_latency_peer);
    RUN(test_harq_reserve_cap);
    RUN(test_caps);
    RUN(test_caps_profile_change);
    TEST_END();
}
