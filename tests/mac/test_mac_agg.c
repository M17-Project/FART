/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Frame aggregation and block acknowledgement: one MAC driven by hand,
 * and two MACs on a link that loses bursts.
 * Sample rate 100 kS/s, block 100 samples (1 ms), airtime 100 + 8 * len.
 */
#include <string.h>

#include "fart/mac.h"
#include "mac_frame.h"
#include "test_util.h"

#define RATE  100000u
#define B     100u
#define NET   0x4D17u
#define ME    1u
#define PEER  2u
#define THIRD 3u
#define AIR(len) (100u + 8u * (len))
#define GAP     100u                  /* G */
#define SIFS    0u
#define BA_AIR  AIR(FART_BA_LEN)      /* 276 */
#define BA_TO   600u                  /* ceil(100 + 276 + 100 + 100) */
#define LOG_MAX 8192
/* duration field (100 us units) for a time in samples (10 us) */
#define DUR(samples) (((samples) + 9u) / 10u)

struct txlog {
    fart_sample_t t0, t1;
    uint8_t type, flags;
    fart_addr_t dst;
    uint16_t dur, seqctl;
    size_t len;
};

struct rig {
    fart_mac_t *m;
    fart_sample_t now;
    bool on_air;
    fart_sample_t t0, t1;
    uint8_t frame[2048];
    size_t len;
    int ntx;
    struct txlog log[LOG_MAX];
    int ndel, del_bad;
    uint32_t expect_seq;
    uint32_t last_seq;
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
    r->t0 = r->now;
    r->t1 = r->t0 + AIR(len);
    memcpy(r->frame, mpdu, len);
    r->len = len;
    if (r->ntx < LOG_MAX) {
        struct txlog *l = &r->log[r->ntx];
        l->t0 = r->t0;
        l->t1 = r->t1;
        l->type = mpdu[0] & 0x1F;
        l->flags = mpdu[1];
        l->dst = fart_get16(mpdu + 4);
        l->dur = fart_get16(mpdu + 8);
        l->seqctl = len >= 12 ? fart_get16(mpdu + 10) : 0;
        l->len = len;
    }
    r->ntx++;
    return 0;
}

/* Test MSDU: 4 bytes sequence, then a pattern that depends on it. */
static size_t make_msdu(uint8_t *buf, uint32_t seq, size_t len)
{
    for (size_t i = 0; i < len; i++)
        buf[i] = (uint8_t)(seq * 31u + i * 7u);
    fart_put32(buf, seq);
    return len;
}

static void cb_deliver(void *u, fart_addr_t src, uint8_t pt,
                       const uint8_t *msdu, size_t len)
{
    struct rig *r = u;
    uint8_t want[4096];
    uint32_t seq = fart_get32(msdu);

    (void)src;
    (void)pt;
    r->ndel++;
    make_msdu(want, seq, len);
    /* the content is right and the order is the order of sending */
    if (memcmp(want, msdu, len) != 0 || seq != r->expect_seq)
        r->del_bad++;
    r->expect_seq = seq + 1;
    r->last_seq = seq;
}

static const struct fart_mac_ops ops = {
    .airtime = cb_airtime, .transmit = cb_transmit, .deliver = cb_deliver,
};

static struct fart_mac_config base_cfg(void)
{
    struct fart_mac_config c;

    memset(&c, 0, sizeof(c));
    c.addr = ME;
    c.network_id = NET;
    c.callsign = "TEST1";
    c.sample_rate = RATE;
    c.max_mpdu = 1600;
    c.seed = 42;
    c.block_samples = B;
    c.flags = FART_MAC_F_NO_HELLO | FART_MAC_F_AGG_ALL;
    c.agg_max_frames = 8;
    c.agg_max_airtime_us = 1000000;
    return c;
}

static void rig_init(struct rig *r, const struct fart_mac_config *c)
{
    memset(r, 0, sizeof(*r));
    r->m = fart_mac_create(c, &ops, r);
}

static void step(struct rig *r)
{
    r->now += B;
    if (r->on_air && r->t1 <= r->now) {
        r->on_air = false;
        fart_mac_tx_done(r->m, r->now);
    }
    fart_mac_tick(r->m, r->now, false, 0.0f);
}

static void steps(struct rig *r, int n)
{
    for (int i = 0; i < n; i++)
        step(r);
}

static bool step_until_tx(struct rig *r, int ntx, int max)
{
    for (int i = 0; i < max && r->ntx < ntx; i++)
        step(r);
    return r->ntx >= ntx;
}

/* Step until the burst on air has ended and the MAC knows it. */
static void finish_burst(struct rig *r)
{
    while (r->on_air)
        step(r);
}

static struct fart_mac_stats stats(struct rig *r)
{
    struct fart_mac_stats s;

    fart_mac_get_stats(r->m, &s);
    return s;
}

static struct fart_frame_hdr hdr(uint8_t type, fart_addr_t src,
                                 fart_addr_t dst, uint16_t dur)
{
    struct fart_frame_hdr h = {
        .version = FART_MAC_VERSION, .type = type, .network_id = NET,
        .dst = dst, .src = src, .duration = dur,
    };
    return h;
}

static void queue(struct rig *r, fart_addr_t dst, uint32_t first, int n,
                  size_t len)
{
    uint8_t pl[2400];

    for (int i = 0; i < n; i++) {
        make_msdu(pl, first + (uint32_t)i, len);
        CHECK_EQ(fart_mac_send(r->m, dst, FART_PT_TEST, pl, len), 0);
    }
}

static void inject_ba(struct rig *r, fart_addr_t src, uint16_t ssn,
                      uint64_t map)
{
    struct fart_frame_hdr h = hdr(FART_FT_BLOCK_ACK, src, ME, 0);
    uint8_t buf[32];
    size_t n = fart_frame_build_ba(buf, sizeof(buf), &h, ssn, 20,
                                   FART_BER_UNKNOWN, map);

    fart_mac_rx(r->m, buf, n, r->now, -40.0f, 20.0f);
}

static void inject_agg(struct rig *r, uint16_t seq, uint32_t msdu_seq,
                       uint8_t flags, size_t len)
{
    struct fart_frame_hdr h = hdr(FART_FT_DATA, PEER, ME, 0);
    uint8_t buf[2048], pl[1600];

    h.flags = (uint8_t)(FART_FF_AGG | flags);
    make_msdu(pl, msdu_seq, len);
    size_t n = fart_frame_build_data(buf, sizeof(buf), &h,
                                     fart_seqctl(seq, 0), FART_PT_TEST, pl,
                                     len);
    fart_mac_rx(r->m, buf, n, r->now, -40.0f, 20.0f);
}

static void inject_bar(struct rig *r, uint16_t ssn, uint16_t dur)
{
    struct fart_frame_hdr h = hdr(FART_FT_BLOCK_ACK_REQ, PEER, ME, dur);
    uint8_t buf[32];
    size_t n = fart_frame_build_bar(buf, sizeof(buf), &h, ssn);

    fart_mac_rx(r->m, buf, n, r->now, -40.0f, 20.0f);
}

/* A DATA frame with its own ACK from PEER. */
static void inject_plain(struct rig *r, uint16_t seq, uint32_t msdu_seq,
                         uint8_t flags, size_t len)
{
    struct fart_frame_hdr h = hdr(FART_FT_DATA, PEER, ME, 0);
    uint8_t buf[2048], pl[1600];

    h.flags = flags;
    make_msdu(pl, msdu_seq, len);
    size_t n = fart_frame_build_data(buf, sizeof(buf), &h,
                                     fart_seqctl(seq, 0), FART_PT_TEST, pl,
                                     len);
    fart_mac_rx(r->m, buf, n, r->now, -40.0f, 20.0f);
}

static void inject_ack(struct rig *r, fart_addr_t src, uint16_t seqctl)
{
    struct fart_frame_hdr h = hdr(FART_FT_ACK, src, ME, 0);
    uint8_t buf[16];
    size_t n = fart_frame_build_ack(buf, sizeof(buf), &h, seqctl, 20);

    fart_mac_rx(r->m, buf, n, r->now, -40.0f, 20.0f);
}

/* The receiver under test owes a BLOCK_ACK: let it send, return it. */
static bool take_ba(struct rig *r, uint16_t *ssn, uint64_t *map)
{
    int before = r->ntx;

    steps(r, 3);
    if (r->ntx != before + 1 || (r->frame[0] & 0x1F) != FART_FT_BLOCK_ACK ||
        r->len != FART_BA_LEN)
        return false;
    *ssn = fart_seqctl_seq(fart_get16(r->frame + 10));
    *map = fart_get64(r->frame + 14);
    finish_burst(r);
    return true;
}

/* Start of the sequence, with no MSDU queued for PEER: the first MSDU
 * goes alone, as a DATA frame with its own ACK, which starts the window
 * of the receiver, and the ACK puts the queue in step. Returns the
 * sequence number of the next MSDU. */
static uint16_t open_window(struct rig *r, int ntx)
{
    queue(r, PEER, 1000, 1, 100);
    CHECK(step_until_tx(r, ntx, 400));
    CHECK_EQ(r->frame[0] & 0x1F, FART_FT_DATA);
    CHECK_EQ(r->frame[1] & (FART_FF_AGG | FART_FF_BA_REQ), 0);
    uint16_t v = fart_get16(r->frame + 10);
    finish_burst(r);
    inject_ack(r, PEER, v);
    return (uint16_t)(fart_seqctl_seq(v) + 1u);
}

/* ------------------------------------------------------------- sender */

static void test_timing(void)
{
    struct fart_mac_config c = base_cfg();
    struct fart_mac_timing t;
    struct rig r;

    rig_init(&r, &c);
    CHECK_EQ(fart_mac_get_timing(r.m, &t), 0);
    CHECK_EQ(t.ba_air, BA_AIR);
    CHECK_EQ(t.ba_timeout, BA_TO);
    CHECK_EQ(t.agg_gap, B);
    fart_mac_destroy(r.m);
}

static void test_aggregate_and_block_ack(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;

    rig_init(&r, &c);
    steps(&r, 10);

    /* first contact: one MSDU alone with its own ACK, no BLOCK_ACK_REQ */
    uint16_t s0 = open_window(&r, 1);
    size_t air = AIR(FART_DATA_HDR_LEN + 100);
    CHECK_EQ(stats(&r).agg_resync, 1);
    CHECK_EQ(stats(&r).tx_bar, 0);
    queue(&r, PEER, 0, 4, 100);
    CHECK_EQ(fart_mac_queue_len(r.m), 4);

    /* the aggregate: 4 DATA frames, in the tick after the one before */
    CHECK(step_until_tx(&r, 5, 200));
    for (int i = 1; i <= 4; i++) {
        CHECK_EQ(r.log[i].type, FART_FT_DATA);
        CHECK(r.log[i].flags & FART_FF_AGG);
        CHECK_EQ(!!(r.log[i].flags & FART_FF_BA_REQ), i == 4);
        CHECK_EQ(r.log[i].flags & (FART_FF_RETRY | FART_FF_MORE_FRAG), 0);
        CHECK_EQ(r.log[i].seqctl, fart_seqctl((uint16_t)(s0 + i - 1), 0));
        CHECK_EQ(r.log[i].len, FART_DATA_HDR_LEN + 100);
        if (i > 1) {
            CHECK(r.log[i].t0 >= r.log[i - 1].t1);
            CHECK(r.log[i].t0 - r.log[i - 1].t1 < B);
        }
        /* duration: the rest of the aggregate and the BLOCK_ACK */
        CHECK_EQ(r.log[i].dur, DUR(GAP + BA_AIR + (4 - i) * (air + B)));
    }
    CHECK(r.log[1].t0 >= r.log[0].t1 + SIFS);
    finish_burst(&r);
    CHECK_EQ(stats(&r).msdu_sent, 1);
    inject_ba(&r, PEER, (uint16_t)(s0 + 4), 0);
    CHECK_EQ(stats(&r).msdu_sent, 5);
    CHECK_EQ(stats(&r).msdu_delivered, 5);
    CHECK_EQ(stats(&r).msdu_bytes_delivered, 500);
    /* each MSDU waited at least the aggregate and the BLOCK_ACK */
    CHECK(stats(&r).msdu_delay_samples >= 4u * (uint64_t)(r.log[4].t1 -
                                                         r.log[1].t0));
    CHECK_EQ(stats(&r).tx_agg, 1);
    CHECK_EQ(stats(&r).tx_agg_mpdu, 4);
    CHECK_EQ(stats(&r).tx_bar, 0);
    CHECK_EQ(stats(&r).rx_ba, 1);
    CHECK_EQ(fart_mac_queue_len(r.m), 0);
    steps(&r, 300);
    CHECK_EQ(r.ntx, 5);

    /* later aggregates need no BLOCK_ACK_REQ */
    queue(&r, PEER, 4, 2, 100);
    CHECK(step_until_tx(&r, 7, 300));
    CHECK_EQ(r.log[5].type, FART_FT_DATA);
    CHECK_EQ(r.log[5].seqctl, fart_seqctl((uint16_t)(s0 + 4), 0));
    CHECK(r.log[6].flags & FART_FF_BA_REQ);
    finish_burst(&r);
    inject_ba(&r, PEER, (uint16_t)(s0 + 6), 0);
    CHECK_EQ(stats(&r).msdu_sent, 7);
    CHECK_EQ(stats(&r).tx_retry, 0);
    fart_mac_destroy(r.m);
}

static void test_selective_retransmission(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;

    rig_init(&r, &c);
    steps(&r, 10);
    uint16_t s0 = open_window(&r, 1);
    queue(&r, PEER, 0, 4, 100);
    CHECK(step_until_tx(&r, 5, 400));
    finish_burst(&r);
    /* the receiver has s0 and s0+2, s0+3: s0+1 is missing */
    inject_ba(&r, PEER, (uint16_t)(s0 + 1), 0x6);
    CHECK_EQ(stats(&r).msdu_sent, 4);
    CHECK_EQ(stats(&r).tx_retry, 1);
    CHECK_EQ(fart_mac_queue_len(r.m), 1);
    /* loss against the position in the aggregate */
    for (int i = 0; i < 4; i++) {
        CHECK_EQ(stats(&r).agg_pos_tx[i], 1);
        CHECK_EQ(stats(&r).agg_pos_lost[i], i == 1);
    }
    CHECK_EQ(stats(&r).agg_pos_tx[4], 0);
    queue(&r, PEER, 4, 2, 100);
    /* next aggregate: the missing MSDU first, with RETRY, then new ones */
    CHECK(step_until_tx(&r, 8, 400));
    CHECK_EQ(r.log[5].type, FART_FT_DATA);
    CHECK_EQ(r.log[5].seqctl, fart_seqctl((uint16_t)(s0 + 1), 0));
    CHECK(r.log[5].flags & FART_FF_RETRY);
    CHECK_EQ(r.log[6].seqctl, fart_seqctl((uint16_t)(s0 + 4), 0));
    CHECK_EQ(r.log[6].flags & FART_FF_RETRY, 0);
    CHECK_EQ(r.log[7].seqctl, fart_seqctl((uint16_t)(s0 + 5), 0));
    CHECK(r.log[7].flags & FART_FF_BA_REQ);
    finish_burst(&r);
    inject_ba(&r, PEER, (uint16_t)(s0 + 6), 0);
    CHECK_EQ(stats(&r).msdu_sent, 7);
    CHECK_EQ(stats(&r).msdu_dropped, 0);
    CHECK_EQ(fart_mac_queue_len(r.m), 0);
    fart_mac_destroy(r.m);
}

/* A receiver without FART_CAP_HARQ (here: no HELLO heard) is asked with
 * BLOCK_ACK_REQ after a lost BLOCK_ACK; test_mac_harq.c has the
 * receiver that combines. */
static void test_block_ack_lost(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;

    rig_init(&r, &c);
    steps(&r, 10);
    uint16_t s0 = open_window(&r, 1);
    queue(&r, PEER, 0, 3, 100);
    CHECK(step_until_tx(&r, 4, 400));
    finish_burst(&r);
    fart_sample_t end = r.log[3].t1;
    /* no BLOCK_ACK: after the timeout the MAC asks, it does not send
     * the DATA frames again */
    CHECK(step_until_tx(&r, 5, 400));
    CHECK(r.log[4].t0 >= end + BA_TO);
    CHECK_EQ(stats(&r).ba_timeout, 1);
    CHECK_EQ(r.log[4].type, FART_FT_BLOCK_ACK_REQ);
    CHECK_EQ(r.log[4].seqctl, fart_seqctl(s0, 0));
    finish_burst(&r);
    /* all three arrived, only the BLOCK_ACK was lost */
    inject_ba(&r, PEER, (uint16_t)(s0 + 3), 0);
    CHECK_EQ(stats(&r).msdu_sent, 4);
    CHECK_EQ(stats(&r).tx_agg_mpdu, 3);
    steps(&r, 300);
    CHECK_EQ(r.ntx, 5);

    /* the BLOCK_ACK_REQ is lost too: it is repeated, then answered with
     * "one is missing": that one goes again after SIFS */
    queue(&r, PEER, 3, 2, 100);
    CHECK(step_until_tx(&r, 7, 300));
    finish_burst(&r);
    CHECK(step_until_tx(&r, 8, 400));
    CHECK_EQ(r.log[7].type, FART_FT_BLOCK_ACK_REQ);
    finish_burst(&r);
    CHECK(step_until_tx(&r, 9, 800));
    CHECK_EQ(r.log[8].type, FART_FT_BLOCK_ACK_REQ);
    finish_burst(&r);
    inject_ba(&r, PEER, (uint16_t)(s0 + 4), 0);
    CHECK_EQ(stats(&r).msdu_sent, 5);
    CHECK(step_until_tx(&r, 10, 5));
    CHECK_EQ(r.log[9].type, FART_FT_DATA);
    CHECK_EQ(r.log[9].seqctl, fart_seqctl((uint16_t)(s0 + 4), 0));
    CHECK((r.log[9].flags & (FART_FF_RETRY | FART_FF_BA_REQ)) ==
          (FART_FF_RETRY | FART_FF_BA_REQ));
    finish_burst(&r);
    inject_ba(&r, PEER, (uint16_t)(s0 + 5), 0);
    CHECK_EQ(stats(&r).msdu_sent, 6);
    CHECK_EQ(stats(&r).msdu_dropped, 0);
    fart_mac_destroy(r.m);
}

static void test_limits(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;
    struct fart_mac_params p;

    /* airtime: 3 frames of 1508 samples and 2 gaps fit in 50 ms, 4 do
     * not */
    c.agg_max_airtime_us = 50000;
    rig_init(&r, &c);
    steps(&r, 10);
    uint16_t s0 = open_window(&r, 1);
    queue(&r, PEER, 0, 6, 163);
    CHECK(step_until_tx(&r, 4, 400));
    CHECK(r.log[3].flags & FART_FF_BA_REQ);
    finish_burst(&r);
    inject_ba(&r, PEER, (uint16_t)(s0 + 3), 0);

    /* new parameters: 2 frames per aggregate, from the next access */
    fart_mac_get_params(r.m, &p);
    CHECK_EQ(p.agg_max_frames, 8);
    CHECK_EQ(p.agg_max_airtime_us, 50000);
    p.agg_max_airtime_us = 0;
    CHECK_EQ(fart_mac_set_params(r.m, &p), 0);
    fart_mac_get_params(r.m, &p);
    CHECK_EQ(p.agg_max_airtime_us, FART_MAC_DEF_AGG_AIRTIME_US);
    p.agg_max_airtime_us = 50000;
    CHECK_EQ(p.cw_min, FART_MAC_DEF_CW_MIN);
    p.agg_max_frames = 2;
    p.cw_min = 3;
    CHECK_EQ(fart_mac_set_params(r.m, &p), 0);
    CHECK(step_until_tx(&r, 6, 400));
    CHECK(r.log[5].flags & FART_FF_BA_REQ);
    finish_burst(&r);
    inject_ba(&r, PEER, (uint16_t)(s0 + 5), 0);
    fart_mac_get_params(r.m, &p);
    CHECK_EQ(p.agg_max_frames, 2);
    CHECK_EQ(p.cw_min, 3);
    /* a fragmentation threshold that the queued MSDU sizes do not allow */
    p.frag_threshold = 100;
    CHECK_EQ(fart_mac_set_params(r.m, &p), -1);

    /* aggregation off: the last MSDU goes alone and still with the
     * block acknowledgement? No: with its own ACK. */
    p.frag_threshold = 0;
    p.agg_max_frames = 1;
    CHECK_EQ(fart_mac_set_params(r.m, &p), 0);
    CHECK(step_until_tx(&r, 7, 400));
    CHECK_EQ(r.log[6].type, FART_FT_DATA);
    CHECK_EQ(r.log[6].flags & (FART_FF_AGG | FART_FF_BA_REQ), 0);
    fart_mac_destroy(r.m);

    /* an MSDU that needs fragments ends the aggregate and goes with an
     * ACK per fragment; the receiver moves its window behind it, so the
     * aggregate after it needs no BLOCK_ACK_REQ */
    c = base_cfg();
    c.frag_threshold = 213;
    rig_init(&r, &c);
    steps(&r, 10);
    s0 = open_window(&r, 1);
    queue(&r, PEER, 0, 2, 100);
    queue(&r, PEER, 2, 1, 300);
    queue(&r, PEER, 3, 1, 100);
    CHECK(step_until_tx(&r, 3, 400));
    CHECK(r.log[2].flags & FART_FF_BA_REQ);
    finish_burst(&r);
    inject_ba(&r, PEER, (uint16_t)(s0 + 2), 0);
    CHECK(step_until_tx(&r, 4, 400));
    CHECK_EQ(r.log[3].flags, FART_FF_MORE_FRAG);
    CHECK_EQ(r.log[3].seqctl, fart_seqctl((uint16_t)(s0 + 2), 0));
    for (int f = 0; f < 2; f++) {
        struct fart_frame_hdr h = hdr(FART_FT_ACK, PEER, ME, 0);
        uint8_t buf[16];

        CHECK(step_until_tx(&r, 4 + f, 50));
        finish_burst(&r);
        size_t n = fart_frame_build_ack(buf, sizeof(buf), &h,
                                        fart_get16(r.frame + 10), 20);
        fart_mac_rx(r.m, buf, n, r.now, -40.0f, 20.0f);
    }
    CHECK_EQ(stats(&r).msdu_sent, 4);
    CHECK(step_until_tx(&r, 6, 400));
    CHECK_EQ(r.log[5].type, FART_FT_DATA);
    CHECK_EQ(r.log[5].flags, FART_FF_AGG | FART_FF_BA_REQ);
    CHECK_EQ(r.log[5].seqctl, fart_seqctl((uint16_t)(s0 + 3), 0));
    CHECK_EQ(stats(&r).tx_bar, 0);
    fart_mac_destroy(r.m);
}

static void test_retry_limit_and_dead_destination(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;

    c.retry_limit = 2;
    c.cw_max = 31;
    rig_init(&r, &c);
    steps(&r, 10);
    /* PEER never answers; THIRD does. Each destination has its queue:
     * THIRD is served between the attempts for PEER. */
    queue(&r, PEER, 0, 2, 100);
    queue(&r, THIRD, 100, 2, 100);
    int ba_third = 0, ack_third = 0, data_peer = 0;
    for (int i = 0; i < 8000 && stats(&r).msdu_delivered +
                                    stats(&r).msdu_dropped < 4; i++) {
        int before = r.ntx;
        step(&r);
        if (r.ntx == before)
            continue;
        const struct txlog *l = &r.log[r.ntx - 1];
        if (l->dst == PEER) {
            /* out of step: each MSDU goes alone */
            CHECK_EQ(l->type, FART_FT_DATA);
            CHECK_EQ(l->flags & FART_FF_AGG, 0);
            data_peer++;
            continue;
        }
        if (l->type == FART_FT_DATA && !(l->flags & FART_FF_AGG)) {
            finish_burst(&r);
            inject_ack(&r, THIRD, l->seqctl);
            ack_third++;
        } else if (l->flags & FART_FF_BA_REQ) {
            finish_burst(&r);
            inject_ba(&r, THIRD,
                      (uint16_t)(fart_seqctl_seq(l->seqctl) + 1), 0);
            ba_third++;
        }
    }
    CHECK_EQ(ack_third, 1);
    CHECK_EQ(ba_third, 1);
    CHECK_EQ(stats(&r).msdu_delivered, 2);
    CHECK_EQ(fart_mac_queue_len(r.m), 0);
    /* 3 attempts for each of the two MSDUs to PEER, then they are gone */
    CHECK_EQ(data_peer, 6);
    CHECK_EQ(stats(&r).tx_bar, 0);
    CHECK_EQ(stats(&r).msdu_dropped, 2);
    CHECK_EQ(stats(&r).tx_fail, 2);
    fart_mac_destroy(r.m);

    /* the receiver answers, but one MSDU never arrives: it is given up
     * after the retry limit and the next aggregate starts with a
     * BLOCK_ACK_REQ that moves the window */
    rig_init(&r, &c);
    steps(&r, 10);
    uint16_t s0 = open_window(&r, 1);
    queue(&r, PEER, 0, 2, 100);
    int n = 1;
    for (int round = 0; round < 3; round++) {
        n += round == 0 ? 2 : 1;
        CHECK(step_until_tx(&r, n, 400));
        finish_burst(&r);
        inject_ba(&r, PEER, s0, 0x2); /* s0 is missing, s0 + 1 is there */
    }
    CHECK_EQ(stats(&r).msdu_sent, 2);
    CHECK_EQ(stats(&r).msdu_dropped, 1);
    CHECK_EQ(stats(&r).tx_retry, 3);
    /* the queue is empty: a BLOCK_ACK_REQ alone tells the receiver, so
     * that the MSDU it holds (s0 + 1) does not wait for the timer */
    CHECK_EQ(fart_mac_queue_len(r.m), 0);
    CHECK(step_until_tx(&r, n + 1, 400));
    CHECK_EQ(r.log[n].type, FART_FT_BLOCK_ACK_REQ);
    CHECK_EQ(r.log[n].seqctl, fart_seqctl((uint16_t)(s0 + 2), 0));
    finish_burst(&r);
    inject_ba(&r, PEER, (uint16_t)(s0 + 2), 0);
    steps(&r, 300);
    CHECK_EQ(r.ntx, n + 1);
    fart_mac_destroy(r.m);

    /* the same with MSDUs in the queue, towards a receiver without
     * combining: the BLOCK_ACK_REQ moves the window and the aggregate
     * follows in the same access (test_mac_harq.c has the receiver that
     * combines, which gets the oldest MSDU alone) */
    rig_init(&r, &c);
    steps(&r, 10);
    s0 = open_window(&r, 1);
    queue(&r, PEER, 0, 2, 100);
    n = 1;
    for (int round = 0; round < 3; round++) {
        n += round == 0 ? 2 : 1;
        CHECK(step_until_tx(&r, n, 400));
        finish_burst(&r);
        if (round == 2)
            queue(&r, PEER, 2, 2, 100);
        inject_ba(&r, PEER, s0, 0x2);
    }
    CHECK_EQ(stats(&r).msdu_dropped, 1);
    CHECK(step_until_tx(&r, n + 1, 400));
    CHECK_EQ(r.log[n].type, FART_FT_BLOCK_ACK_REQ);
    CHECK_EQ(r.log[n].seqctl, fart_seqctl((uint16_t)(s0 + 2), 0));
    finish_burst(&r);
    inject_ba(&r, PEER, (uint16_t)(s0 + 2), 0);
    CHECK(step_until_tx(&r, n + 3, 400));
    CHECK_EQ(r.log[n + 2].flags, FART_FF_AGG | FART_FF_BA_REQ);
    CHECK_EQ(r.log[n + 2].seqctl, fart_seqctl((uint16_t)(s0 + 3), 0));
    finish_burst(&r);
    inject_ba(&r, PEER, (uint16_t)(s0 + 4), 0);
    CHECK_EQ(stats(&r).msdu_sent, 4);
    CHECK_EQ(fart_mac_queue_len(r.m), 0);
    fart_mac_destroy(r.m);
}

static void test_rts_before_aggregate(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;

    c.rts_threshold = 300; /* one MPDU is shorter, the aggregate is not */
    rig_init(&r, &c);
    steps(&r, 10);
    struct fart_frame_hdr h = hdr(FART_FT_CTS, PEER, ME, 0);
    uint8_t buf[16];
    size_t n = fart_frame_build_cts(buf, sizeof(buf), &h, 20);
    /* the MSDU that opens the window is below the threshold, but it
     * replaces the BLOCK_ACK_REQ that protected the aggregate: RTS */
    queue(&r, PEER, 1000, 1, 100);
    CHECK(step_until_tx(&r, 1, 400));
    CHECK_EQ(r.log[0].type, FART_FT_RTS);
    finish_burst(&r);
    fart_mac_rx(r.m, buf, n, r.now, -40.0f, 20.0f);
    CHECK(step_until_tx(&r, 2, 50));
    CHECK_EQ(r.log[1].type, FART_FT_DATA);
    CHECK_EQ(r.log[1].flags & FART_FF_AGG, 0);
    finish_burst(&r);
    inject_ack(&r, PEER, r.log[1].seqctl);
    uint16_t s0 = (uint16_t)(fart_seqctl_seq(r.log[1].seqctl) + 1u);
    /* the aggregate is above the threshold */
    queue(&r, PEER, 0, 3, 100);
    CHECK(step_until_tx(&r, 3, 400));
    CHECK_EQ(r.log[2].type, FART_FT_RTS);
    size_t air = AIR(FART_DATA_HDR_LEN + 100);
    CHECK_EQ(r.log[2].dur, DUR(3 * GAP + AIR(FART_CTS_LEN) + 3 * air + 2 * B +
                               BA_AIR));
    finish_burst(&r);
    fart_mac_rx(r.m, buf, n, r.now, -40.0f, 20.0f);
    CHECK(step_until_tx(&r, 6, 200));
    CHECK_EQ(r.log[3].type, FART_FT_DATA);
    CHECK(r.log[5].flags & FART_FF_BA_REQ);
    finish_burst(&r);
    inject_ba(&r, PEER, (uint16_t)(s0 + 3), 0);
    /* in step, one MSDU alone is below the threshold: no RTS */
    queue(&r, PEER, 3, 1, 100);
    CHECK(step_until_tx(&r, 7, 400));
    CHECK_EQ(r.log[6].type, FART_FT_DATA);
    fart_mac_destroy(r.m);
}

/* The capability decides: no aggregate to a station that did not
 * announce the block acknowledgement. */
static void test_capability(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;
    uint8_t buf[128];
    uint8_t v[6];

    c.flags = 0; /* HELLO on, no AGG_ALL */
    c.hello_interval_ms = 600000;
    rig_init(&r, &c);
    /* our HELLO has the capability bit */
    CHECK(step_until_tx(&r, 1, 2000));
    CHECK_EQ(r.frame[0] & 0x1F, FART_FT_HELLO);
    const uint8_t *val;
    size_t vl;
    CHECK_EQ(fart_mac_tlv_find(r.frame + FART_HELLO_HDR_LEN,
                               r.len - FART_HELLO_HDR_LEN, FART_TLV_CAPS,
                               &val, &vl), 0);
    CHECK(fart_get32(val) & FART_CAP_BLOCK_ACK);
    finish_burst(&r);

    /* PEER: an old station. THIRD: knows the block acknowledgement. */
    for (fart_addr_t a = PEER; a <= THIRD; a++) {
        struct fart_frame_hdr h = hdr(FART_FT_HELLO, a, FART_ADDR_BROADCAST,
                                      0);
        size_t n = fart_frame_build_hello(buf, sizeof(buf), &h, 77u + a);

        fart_put32(v, FART_CAP_FRAG | FART_CAP_RTS_CTS |
                      (a == THIRD ? FART_CAP_BLOCK_ACK : 0));
        fart_put16(v + 4, 1600);
        fart_tlv_put(buf, sizeof(buf), &n, FART_TLV_CAPS, v, 6);
        fart_mac_rx(r.m, buf, n, r.now, -40.0f, 20.0f);
    }
    steps(&r, 10);
    int n0 = r.ntx;
    queue(&r, PEER, 0, 2, 100);
    CHECK(step_until_tx(&r, n0 + 1, 300));
    CHECK_EQ(r.log[n0].type, FART_FT_DATA);
    CHECK_EQ(r.log[n0].flags, 0); /* plain DATA, wants an ACK */
    CHECK_EQ(r.log[n0].dst, PEER);
    finish_burst(&r);
    struct fart_frame_hdr h = hdr(FART_FT_ACK, PEER, ME, 0);
    size_t n = fart_frame_build_ack(buf, sizeof(buf), &h,
                                    fart_get16(r.frame + 10), 20);
    fart_mac_rx(r.m, buf, n, r.now, -40.0f, 20.0f);
    CHECK_EQ(stats(&r).msdu_sent, 1);
    fart_mac_destroy(r.m);

    rig_init(&r, &c);
    CHECK(step_until_tx(&r, 1, 2000));
    finish_burst(&r);
    h = hdr(FART_FT_HELLO, THIRD, FART_ADDR_BROADCAST, 0);
    n = fart_frame_build_hello(buf, sizeof(buf), &h, 80);
    fart_put32(v, FART_CAP_BLOCK_ACK);
    fart_put16(v + 4, 1600);
    fart_tlv_put(buf, sizeof(buf), &n, FART_TLV_CAPS, v, 6);
    fart_mac_rx(r.m, buf, n, r.now, -40.0f, 20.0f);
    steps(&r, 10);
    n0 = r.ntx;
    queue(&r, THIRD, 0, 2, 100);
    /* the first MSDU alone opens the window, the second is aggregated */
    CHECK(step_until_tx(&r, n0 + 1, 300));
    CHECK_EQ(r.log[n0].type, FART_FT_DATA);
    CHECK_EQ(r.log[n0].flags, 0);
    finish_burst(&r);
    inject_ack(&r, THIRD, r.log[n0].seqctl);
    CHECK(step_until_tx(&r, n0 + 2, 400));
    CHECK_EQ(r.log[n0 + 1].flags, FART_FF_AGG | FART_FF_BA_REQ);
    fart_mac_destroy(r.m);

    /* a station that is configured as an old one says so */
    c.flags = FART_MAC_F_NO_BLOCK_ACK;
    rig_init(&r, &c);
    CHECK(step_until_tx(&r, 1, 2000));
    CHECK_EQ(fart_mac_tlv_find(r.frame + FART_HELLO_HDR_LEN,
                               r.len - FART_HELLO_HDR_LEN, FART_TLV_CAPS,
                               &val, &vl), 0);
    CHECK_EQ(fart_get32(val) & FART_CAP_BLOCK_ACK, 0);
    fart_mac_destroy(r.m);
}

/* ----------------------------------------------------------- receiver */

static void test_receiver_order(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;
    uint16_t ssn;
    uint64_t map;

    rig_init(&r, &c);
    steps(&r, 10);
    /* BLOCK_ACK_REQ at 100 from a new sender: answered, duration as a
     * CTS */
    inject_bar(&r, 100, 500);
    CHECK(take_ba(&r, &ssn, &map));
    CHECK_EQ(ssn, 100);
    CHECK_EQ(map, 0);
    CHECK_EQ(fart_get16(r.frame + 8), 500 - DUR(GAP + BA_AIR) + 1);
    CHECK_EQ(fart_get16(r.frame + 4), PEER);

    /* aggregate 100..103 without 101: 100 goes up, 102 and 103 wait */
    inject_agg(&r, 100, 0, 0, 50);
    inject_agg(&r, 102, 2, 0, 50);
    CHECK_EQ(r.ntx, 1); /* no ACK for a frame of an aggregate */
    inject_agg(&r, 103, 3, FART_FF_BA_REQ, 50);
    CHECK_EQ(r.ndel, 1);
    CHECK(take_ba(&r, &ssn, &map));
    CHECK_EQ(ssn, 101);
    CHECK_EQ(map, 0x6);
    CHECK_EQ(fart_get16(r.frame + 8), 0);
    CHECK_EQ(stats(&r).rx_reorder_held, 2);
    /* a copy of a held frame is a duplicate */
    inject_agg(&r, 102, 2, FART_FF_RETRY, 50);
    CHECK_EQ(stats(&r).rx_dup, 1);
    /* the missing one comes: all three go up, in order */
    inject_agg(&r, 101, 1, FART_FF_RETRY | FART_FF_BA_REQ, 50);
    CHECK_EQ(r.ndel, 4);
    CHECK_EQ(r.del_bad, 0);
    CHECK(take_ba(&r, &ssn, &map));
    CHECK_EQ(ssn, 104);
    CHECK_EQ(map, 0);
    /* an old frame again (its BLOCK_ACK was lost): not delivered twice */
    inject_agg(&r, 101, 1, FART_FF_RETRY | FART_FF_BA_REQ, 50);
    CHECK_EQ(r.ndel, 4);
    CHECK_EQ(stats(&r).rx_dup, 2);
    CHECK(take_ba(&r, &ssn, &map));
    CHECK_EQ(ssn, 104);

    /* the sender gave up 104: its BLOCK_ACK_REQ moves the window and
     * the held 105 goes up */
    inject_agg(&r, 105, 4, FART_FF_BA_REQ, 50);
    CHECK(take_ba(&r, &ssn, &map));
    CHECK_EQ(ssn, 104);
    CHECK_EQ(map, 0x2);
    CHECK_EQ(r.ndel, 4);
    inject_bar(&r, 105, 0);
    CHECK(take_ba(&r, &ssn, &map));
    CHECK_EQ(ssn, 106);
    CHECK_EQ(r.ndel, 5);
    CHECK_EQ(stats(&r).rx_reorder_skip, 1);
    /* a BLOCK_ACK_REQ for an older window start changes nothing */
    inject_bar(&r, 101, 0);
    CHECK(take_ba(&r, &ssn, &map));
    CHECK_EQ(ssn, 106);

    /* timer: 107 waits for 106 for agg_reorder_ms, then it goes up */
    inject_agg(&r, 107, 5, 0, 50);
    CHECK_EQ(r.ndel, 5);
    steps(&r, 9900);
    CHECK_EQ(r.ndel, 5);
    steps(&r, 400);
    CHECK_EQ(r.ndel, 6);
    CHECK_EQ(stats(&r).rx_reorder_timeout, 1);
    /* the late 106 is not delivered behind 107 */
    inject_agg(&r, 106, 99, FART_FF_BA_REQ, 50);
    CHECK_EQ(r.ndel, 6);
    CHECK(take_ba(&r, &ssn, &map));
    CHECK_EQ(ssn, 108);

    /* a sequence number beyond the window moves it: 110 waits for 108
     * and 109, then 108 + 70 arrives */
    inject_agg(&r, 110, 6, 0, 50);
    inject_agg(&r, 178, 7, FART_FF_BA_REQ, 50);
    CHECK_EQ(r.ndel, 7); /* 110 went up; 178 waits at the window end */
    CHECK(take_ba(&r, &ssn, &map));
    CHECK_EQ(ssn, 115);
    CHECK_EQ(map, 1ull << 63);

    /* a DATA frame with its own ACK between aggregates: the held MSDU
     * goes up first, the window continues behind it */
    struct fart_frame_hdr h = hdr(FART_FT_DATA, PEER, ME, 0);
    uint8_t buf[256], pl[64];
    make_msdu(pl, 8, 50);
    size_t n = fart_frame_build_data(buf, sizeof(buf), &h,
                                     fart_seqctl(179, 0), FART_PT_TEST, pl,
                                     50);
    fart_mac_rx(r.m, buf, n, r.now, -40.0f, 20.0f);
    CHECK_EQ(r.ndel, 9);
    CHECK_EQ(r.del_bad, 0);
    steps(&r, 3);
    CHECK_EQ(r.frame[0] & 0x1F, FART_FT_ACK);
    finish_burst(&r);
    inject_agg(&r, 180, 9, FART_FF_BA_REQ, 50);
    CHECK_EQ(r.ndel, 10);
    CHECK_EQ(r.del_bad, 0);
    CHECK(take_ba(&r, &ssn, &map));
    CHECK_EQ(ssn, 181);

    /* a new run of the sender with other sequence numbers: its first
     * MSDU goes alone and the window starts behind it */
    inject_plain(&r, 7, 10, 0, 50);
    CHECK_EQ(r.ndel, 11);
    steps(&r, 3);
    CHECK_EQ(r.frame[0] & 0x1F, FART_FT_ACK);
    finish_burst(&r);
    inject_agg(&r, 8, 11, FART_FF_BA_REQ, 50);
    CHECK_EQ(r.ndel, 12);
    CHECK_EQ(r.del_bad, 0);
    CHECK(take_ba(&r, &ssn, &map));
    CHECK_EQ(ssn, 9);
    /* a fragment in an aggregate is not valid */
    h = hdr(FART_FT_DATA, PEER, ME, 0);
    h.flags = FART_FF_AGG | FART_FF_MORE_FRAG;
    n = fart_frame_build_data(buf, sizeof(buf), &h, fart_seqctl(8, 0),
                              FART_PT_TEST, pl, 50);
    fart_mac_rx(r.m, buf, n, r.now, -40.0f, 20.0f);
    CHECK_EQ(stats(&r).rx_malformed, 1);
    CHECK_EQ(r.ndel, 12);
    fart_mac_destroy(r.m);
}

/* The window at a DATA frame with its own ACK: it starts there, so a lost
 * first MPDU of the next aggregate is reported missing. The oldest MSDU
 * of the window sent alone (the sender gave up an earlier one) goes up
 * before the MSDUs held behind it, and a copy of a held MSDU is not
 * delivered twice. */
static void test_receiver_plain(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;
    uint16_t ssn;
    uint64_t map;

    rig_init(&r, &c);
    steps(&r, 10);
    inject_plain(&r, 50, 0, 0, 50);
    CHECK_EQ(r.ndel, 1);
    steps(&r, 3);
    CHECK_EQ(r.frame[0] & 0x1F, FART_FT_ACK);
    finish_burst(&r);
    /* 51 is lost, 52 and 53 arrive */
    inject_agg(&r, 52, 2, 0, 50);
    inject_agg(&r, 53, 3, FART_FF_BA_REQ, 50);
    CHECK(take_ba(&r, &ssn, &map));
    CHECK_EQ(ssn, 51);
    CHECK_EQ(map, 0x6);
    CHECK_EQ(r.ndel, 1);
    /* 51 alone: it goes up, then 52 and 53 */
    inject_plain(&r, 51, 1, FART_FF_RETRY, 50);
    CHECK_EQ(r.ndel, 4);
    CHECK_EQ(r.del_bad, 0);
    steps(&r, 3);
    CHECK_EQ(r.frame[0] & 0x1F, FART_FT_ACK);
    finish_burst(&r);
    /* 54 is given up by the sender, 55 is held; 55 alone is a copy */
    inject_agg(&r, 55, 4, FART_FF_BA_REQ, 50);
    CHECK(take_ba(&r, &ssn, &map));
    CHECK_EQ(ssn, 54);
    CHECK_EQ(map, 0x2);
    inject_plain(&r, 55, 4, FART_FF_RETRY, 50);
    CHECK_EQ(r.ndel, 5);
    CHECK_EQ(r.del_bad, 0);
    CHECK_EQ(stats(&r).rx_dup, 1);
    CHECK_EQ(stats(&r).rx_reorder_skip, 1);
    steps(&r, 3);
    CHECK_EQ(r.frame[0] & 0x1F, FART_FT_ACK);
    finish_burst(&r);
    inject_agg(&r, 56, 5, FART_FF_BA_REQ, 50);
    CHECK_EQ(r.ndel, 6);
    CHECK(take_ba(&r, &ssn, &map));
    CHECK_EQ(ssn, 57);
    CHECK_EQ(map, 0);
    fart_mac_destroy(r.m);
}

/* A station that hears an aggregate of others keeps quiet until the
 * BLOCK_ACK is over. */
static void test_nav_of_aggregate(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;
    struct fart_frame_hdr h = hdr(FART_FT_DATA, PEER, THIRD, 300);
    uint8_t buf[256], pl[64];

    rig_init(&r, &c);
    steps(&r, 10);
    h.flags = FART_FF_AGG;
    make_msdu(pl, 0, 50);
    size_t n = fart_frame_build_data(buf, sizeof(buf), &h, fart_seqctl(5, 0),
                                     FART_PT_TEST, pl, 50);
    fart_mac_rx(r.m, buf, n, r.now, -40.0f, 20.0f);
    fart_sample_t end = r.now;
    queue(&r, THIRD, 0, 1, 100);
    CHECK(step_until_tx(&r, 1, 2000));
    CHECK(r.log[0].t0 >= end + 3000 + 200); /* NAV 30 ms, then DIFS */
    CHECK_EQ(r.ndel, 0);
    CHECK_EQ(stats(&r).nav_set, 1);
    fart_mac_destroy(r.m);
}

/* ------------------------------------------------------------ two MACs */

struct link {
    struct rig a, b;
    int drop_every;   /* drop one burst in n at random (0 = none) */
    uint32_t lcg;
    int count, dropped;
};

static void link_init(struct link *l, const struct fart_mac_config *ca_in,
                      const struct fart_mac_config *cb_in)
{
    struct fart_mac_config ca = *ca_in, cb = *cb_in;

    memset(l, 0, sizeof(*l));
    ca.addr = ME;
    ca.seed = ca_in->seed + 1;
    cb.addr = PEER;
    cb.seed = cb_in->seed + 2;
    rig_init(&l->a, &ca);
    rig_init(&l->b, &cb);
}

static void link_step(struct link *l)
{
    struct rig *r[2] = { &l->a, &l->b };
    bool busy[2];
    fart_sample_t T = l->a.now + B;

    for (int i = 0; i < 2; i++) {
        struct rig *o = r[1 - i];
        busy[i] = !r[i]->on_air && o->on_air && o->t0 < T;
    }
    for (int i = 0; i < 2; i++) {
        struct rig *x = r[i], *o = r[1 - i];
        x->now = T;
        if (x->on_air && x->t1 <= T) {
            x->on_air = false;
            fart_mac_tx_done(x->m, T);
            l->count++;
            l->lcg = l->lcg * 1103515245u + 12345u;
            bool drop = l->drop_every &&
                        (l->lcg >> 16) % (uint32_t)l->drop_every == 0;
            if (o->on_air && o->t0 < x->t1)
                drop = true; /* half-duplex */
            if (drop) {
                l->dropped++;
                fart_mac_rx_bad(o->m, x->t1);
            } else {
                fart_mac_rx(o->m, x->frame, x->len, x->t1, -40.0f, 20.0f);
            }
        }
    }
    for (int i = 0; i < 2; i++)
        fart_mac_tick(r[i]->m, T, busy[i], 0.0f);
}

static void link_destroy(struct link *l)
{
    fart_mac_destroy(l->a.m);
    fart_mac_destroy(l->b.m);
}

/* Send `count` MSDUs from a to b and, with `both`, as many from b to a. */
static void link_transfer(struct link *l, int count, bool both,
                          size_t max_len, int max_steps)
{
    struct rig *r[2] = { &l->a, &l->b };
    uint8_t pl[FART_MAC_MSDU_MAX];
    int sent[2] = { 0, both ? 0 : count };

    for (int i = 0; i < max_steps; i++) {
        for (int k = 0; k < 2; k++) {
            while (sent[k] < count && fart_mac_queue_len(r[k]->m) < 12) {
                size_t len = 4 + ((size_t)sent[k] * 397u) % (max_len - 3);
                make_msdu(pl, (uint32_t)sent[k], len);
                if (fart_mac_send(r[k]->m, k ? ME : PEER, FART_PT_TEST, pl,
                                  len) != 0)
                    break;
                sent[k]++;
            }
        }
        link_step(l);
        if (sent[0] == count && sent[1] == count &&
            fart_mac_queue_len(l->a.m) == 0 &&
            fart_mac_queue_len(l->b.m) == 0 && !l->a.on_air &&
            !l->b.on_air && i % 50 == 0)
            break;
    }
}

static void test_link_clean(void)
{
    struct fart_mac_config c = base_cfg();
    struct link l;
    struct fart_mac_stats sa, sb;

    link_init(&l, &c, &c);
    link_transfer(&l, 200, false, 1500, 2000000);
    sa = stats(&l.a);
    sb = stats(&l.b);
    CHECK_EQ(l.b.ndel, 200);
    CHECK_EQ(l.b.del_bad, 0);
    CHECK_EQ(sa.msdu_delivered, 200);
    CHECK_EQ(sa.tx_retry, 0);
    CHECK_EQ(sa.tx_agg_mpdu, 199); /* the first MSDU went alone */
    CHECK_EQ(sa.tx_bar, 0);
    CHECK_EQ(sb.rx_dup, 0);
    CHECK_EQ(sb.tx_ba, sa.tx_agg);
    CHECK_EQ(sa.tx_ack, 1);
    CHECK_EQ(sb.tx_ack, 0);
    CHECK(sa.tx_agg <= 200 / 8 + 12); /* most aggregates are full */
    link_destroy(&l);
}

static void test_link_loss(void)
{
    struct fart_mac_config c = base_cfg();
    struct link l;
    struct fart_mac_stats sa, sb;

    c.agg_max_frames = 16;
    c.retry_limit = 20; /* no MSDU is given up, also with 1 loss in 3 */
    for (int every = 3; every <= 9; every += 2) {
        link_init(&l, &c, &c);
        l.drop_every = every; /* DATA, BLOCK_ACK and BLOCK_ACK_REQ */
        link_transfer(&l, 300, false, 600, 4000000);
        sa = stats(&l.a);
        sb = stats(&l.b);
        /* every MSDU arrives once, in the order of sending */
        CHECK_EQ(l.b.ndel, 300);
        CHECK_EQ(l.b.del_bad, 0);
        CHECK_EQ(sa.msdu_delivered, 300);
        CHECK_EQ(sa.msdu_dropped, 0);
        CHECK(sa.tx_retry > 0);
        CHECK(sa.ba_timeout > 0);
        CHECK(sb.rx_reorder_held > 0);
        CHECK_EQ(sb.rx_reorder_timeout, 0);
        CHECK_EQ(sb.rx_reorder_skip, 0);
        /* only the lost frames go again */
        CHECK(sa.tx_agg_mpdu < 300u * (unsigned)every / (unsigned)(every - 1)
                               + 60u);
        CHECK(l.dropped > 0);
        link_destroy(&l);
    }
}

static void test_link_both_directions(void)
{
    struct fart_mac_config c = base_cfg();
    struct link l;

    c.cw_min = 7;
    link_init(&l, &c, &c);
    /* With one burst in six lost, an MSDU runs out of its attempts in
     * about one loss pattern in 50: 32 of 1600 patterns with the old
     * rule of the access order for an exchange without its last frame,
     * 34 with the new one. Pattern 0 is one of them with the new rule,
     * pattern 1 has no such loss with either rule. */
    l.lcg = 1;
    l.drop_every = 6;
    link_transfer(&l, 200, true, 400, 4000000);
    CHECK_EQ(l.a.ndel, 200);
    CHECK_EQ(l.b.ndel, 200);
    CHECK_EQ(l.a.del_bad, 0);
    CHECK_EQ(l.b.del_bad, 0);
    CHECK_EQ(stats(&l.a).msdu_dropped, 0);
    CHECK_EQ(stats(&l.b).msdu_dropped, 0);
    link_destroy(&l);
}

/* A station with aggregation and one without work together, with the
 * capability from the HELLO frames. */
static void test_link_mixed(void)
{
    struct fart_mac_config ca = base_cfg(), cb = base_cfg();
    struct link l;
    struct fart_mac_stats sa, sb;

    ca.flags = 0;                       /* HELLO on, aggregation on     */
    cb.flags = FART_MAC_F_NO_BLOCK_ACK; /* an old station               */
    cb.agg_max_frames = 0;
    ca.hello_interval_ms = cb.hello_interval_ms = 2000;
    link_init(&l, &ca, &cb);
    for (int i = 0; i < 3000; i++)
        link_step(&l); /* the HELLO frames */
    link_transfer(&l, 60, true, 400, 2000000);
    sa = stats(&l.a);
    sb = stats(&l.b);
    CHECK_EQ(l.a.ndel, 60);
    CHECK_EQ(l.b.ndel, 60);
    CHECK_EQ(l.a.del_bad + l.b.del_bad, 0);
    CHECK_EQ(sa.tx_agg + sb.tx_agg, 0);
    CHECK_EQ(sa.tx_bar + sb.tx_bar, 0);
    CHECK(sa.tx_ack >= 60);
    link_destroy(&l);

    /* both new: aggregates in both directions */
    cb = ca;
    link_init(&l, &ca, &cb);
    for (int i = 0; i < 3000; i++)
        link_step(&l);
    link_transfer(&l, 60, true, 400, 2000000);
    sa = stats(&l.a);
    sb = stats(&l.b);
    CHECK_EQ(l.a.ndel, 60);
    CHECK_EQ(l.b.ndel, 60);
    CHECK_EQ(l.a.del_bad + l.b.del_bad, 0);
    CHECK(sa.tx_agg > 0 && sb.tx_agg > 0);
    CHECK_EQ(sa.tx_bar + sb.tx_bar, 0);
    link_destroy(&l);
}

/* Chase combining in a network where not every station combines: A
 * announces FART_CAP_HARQ, B does not (a constrained station). B repeats
 * a lost aggregate to A without a request, A asks B with BLOCK_ACK_REQ
 * as before. Every MSDU arrives once and in order in both directions,
 * and the same holds when both stations combine. */
static void test_link_harq_mixed(void)
{
    for (int both = 0; both < 2; both++) {
        struct fart_mac_config ca = base_cfg(), cb = base_cfg();
        struct fart_mac_stats sa, sb;
        struct link l;

        ca.flags = FART_MAC_F_HARQ;
        cb.flags = both ? FART_MAC_F_HARQ : 0u;
        ca.retry_limit = cb.retry_limit = 20;
        ca.hello_interval_ms = cb.hello_interval_ms = 2000;
        link_init(&l, &ca, &cb);
        for (int i = 0; i < 3000; i++)
            link_step(&l); /* the HELLO frames */
        l.lcg = 1;
        l.drop_every = 5;
        link_transfer(&l, 200, true, 400, 4000000);
        sa = stats(&l.a);
        sb = stats(&l.b);
        CHECK_EQ(l.a.ndel, 200);
        CHECK_EQ(l.b.ndel, 200);
        CHECK_EQ(l.a.del_bad + l.b.del_bad, 0);
        CHECK_EQ(sa.msdu_dropped + sb.msdu_dropped, 0);
        CHECK(sa.ba_timeout > 0 && sb.ba_timeout > 0);
        /* towards A no request at all */
        CHECK_EQ(sb.tx_bar, 0);
        if (both)
            CHECK_EQ(sa.tx_bar, 0);
        else
            CHECK(sa.tx_bar > 0);
        link_destroy(&l);
    }
}

/* The receiver starts again in the middle (it loses its window); the
 * sender starts again with other sequence numbers. */
static void test_link_restart(void)
{
    struct fart_mac_config c = base_cfg();
    struct link l;

    link_init(&l, &c, &c);
    link_transfer(&l, 40, false, 300, 1000000);
    CHECK_EQ(l.b.ndel, 40);
    /* new receiver */
    fart_mac_destroy(l.b.m);
    struct fart_mac_config cb = c;
    cb.addr = PEER;
    cb.seed = 99;
    l.b.m = fart_mac_create(&cb, &ops, &l.b);
    l.b.on_air = false;
    l.b.ndel = 0;
    l.b.expect_seq = 0;
    link_transfer(&l, 40, false, 300, 1000000);
    CHECK_EQ(l.b.ndel, 40);
    CHECK_EQ(l.b.del_bad, 0);
    /* new sender: its sequence numbers start again at 0, the receiver
     * still has the window of the old run */
    fart_mac_destroy(l.a.m);
    struct fart_mac_config ca = c;
    ca.seed = 77;
    l.a.m = fart_mac_create(&ca, &ops, &l.a);
    l.a.on_air = false;
    l.b.ndel = 0;
    l.b.expect_seq = 0;
    link_transfer(&l, 40, false, 300, 1000000);
    CHECK_EQ(l.b.ndel, 40);
    CHECK_EQ(l.b.del_bad, 0);
    CHECK_EQ(stats(&l.a).msdu_dropped, 0);
    link_destroy(&l);
}

static void test_shutdown_in_aggregate(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;

    rig_init(&r, &c);
    steps(&r, 10);
    open_window(&r, 1);
    queue(&r, PEER, 0, 6, 100);
    CHECK(step_until_tx(&r, 2, 400));
    queue(&r, THIRD, 0, 2, 100);
    CHECK(step_until_tx(&r, 3, 200)); /* the second MPDU is on air */
    CHECK_EQ(r.log[2].dst, PEER);
    CHECK_EQ(fart_mac_shutdown(r.m), 0);
    CHECK_EQ(stats(&r).msdu_dropped, 2); /* the queue of THIRD */
    steps(&r, 3000);
    CHECK(fart_mac_idle(r.m));
    CHECK_EQ(stats(&r).msdu_dropped, 8);
    CHECK_EQ(fart_mac_queue_len(r.m), 0);
    fart_mac_destroy(r.m);
}

int main(void)
{
    RUN(test_timing);
    RUN(test_aggregate_and_block_ack);
    RUN(test_selective_retransmission);
    RUN(test_block_ack_lost);
    RUN(test_limits);
    RUN(test_retry_limit_and_dead_destination);
    RUN(test_rts_before_aggregate);
    RUN(test_capability);
    RUN(test_receiver_order);
    RUN(test_receiver_plain);
    RUN(test_nav_of_aggregate);
    RUN(test_link_clean);
    RUN(test_link_loss);
    RUN(test_link_both_directions);
    RUN(test_link_mixed);
    RUN(test_link_harq_mixed);
    RUN(test_link_restart);
    RUN(test_shutdown_in_aggregate);
    TEST_END();
}
