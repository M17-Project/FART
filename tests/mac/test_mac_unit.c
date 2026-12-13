/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * MAC unit tests: one MAC (or two on a perfect link) driven by hand.
 * Sample rate 100 kS/s, block 100 samples (1 ms), airtime 100 + 8 * len.
 */
#include <errno.h>
#include <string.h>

#include "fart/mac.h"
#include "mac_frame.h"
#include "test_util.h"

#define RATE  100000u
#define B     100u
#define NET   0x4D17u
#define ME    1u
#define PEER  2u
#define AIR(len) (100u + 8u * (len))

/* Derived timing for this rig (see mac.c): */
#define SLOT     100u
#define DIFS     200u
#define GAP      100u                 /* G */
#define ACK_AIR  AIR(FART_ACK_LEN)    /* 204 */
#define CTS_AIR  AIR(FART_CTS_LEN)    /* 188 */
#define ACK_TO   600u                 /* ceil(100 + 204 + 100 + 100) */

struct rig {
    fart_mac_t *m;
    fart_sample_t now;
    bool on_air, no_tx_done;
    int tx_late;          /* transmit() says: the burst starts this late */
    fart_sample_t t0, t1;
    uint8_t frame[2048];
    size_t len;
    int ntx;
    fart_sample_t tx_time[4096];
    uint8_t tx_flags[4096];
    uint8_t tx_type[4096];
    size_t tx_len[4096];
    /* deliveries */
    int ndel;
    uint8_t del[4096];
    size_t del_len;
    fart_addr_t del_src;
    uint8_t del_pt;
    int del_bad;          /* deliveries that failed the pattern check */
    uint32_t expect_seq;
    /* neighbours and events */
    int nneigh, nlost, nconflict, nchanged;
    fart_addr_t neigh_addr, new_addr;
};

/* The airtime of the PHY in use: times air_mult (test_set_phy). */
static unsigned air_mult = 1;

static size_t cb_airtime(void *u, size_t len)
{
    (void)u;
    return AIR(len) * air_mult;
}

static int cb_transmit(void *u, const uint8_t *mpdu, size_t len)
{
    struct rig *r = u;

    if (r->on_air)
        return -1;
    r->on_air = true;
    r->t0 = r->now + (fart_sample_t)r->tx_late;
    r->t1 = r->t0 + AIR(len) * air_mult;
    memcpy(r->frame, mpdu, len);
    r->len = len;
    if (r->ntx < 4096) {
        r->tx_time[r->ntx] = r->now;
        r->tx_flags[r->ntx] = mpdu[1];
        r->tx_type[r->ntx] = mpdu[0] & 0x1F;
        r->tx_len[r->ntx] = len;
    }
    r->ntx++;
    return r->tx_late;
}

/* Test MSDU: 4 bytes sequence, then a pattern that depends on it. */
static size_t make_msdu(uint8_t *buf, uint32_t seq, size_t len)
{
    for (size_t i = 0; i < len; i++)
        buf[i] = (uint8_t)(seq * 31u + i * 7u);
    if (len >= 4)
        fart_put32(buf, seq);
    return len;
}

static void cb_deliver(void *u, fart_addr_t src, uint8_t pt,
                       const uint8_t *msdu, size_t len)
{
    struct rig *r = u;
    uint8_t want[4096];

    r->ndel++;
    r->del_src = src;
    r->del_pt = pt;
    r->del_len = len;
    memcpy(r->del, msdu, len);
    if (len >= 4) {
        uint32_t seq = fart_get32(msdu);
        make_msdu(want, seq, len);
        if (memcmp(want, msdu, len) != 0 || seq != r->expect_seq)
            r->del_bad++;
        r->expect_seq = seq + 1;
    }
}

static void cb_neighbour(void *u, fart_addr_t a, const uint8_t *tlv,
                         size_t n)
{
    struct rig *r = u;
    (void)n;
    if (tlv) {
        r->nneigh++;
        r->neigh_addr = a;
    }
}

static void cb_event(void *u, int ev, fart_addr_t a)
{
    struct rig *r = u;
    if (ev == FART_MAC_EV_NEIGHBOUR_LOST)
        r->nlost++;
    if (ev == FART_MAC_EV_ADDR_CONFLICT)
        r->nconflict++;
    if (ev == FART_MAC_EV_ADDR_CHANGED) {
        r->nchanged++;
        r->new_addr = a;
    }
}

static const struct fart_mac_ops ops = {
    .airtime = cb_airtime, .transmit = cb_transmit, .deliver = cb_deliver,
    .neighbour = cb_neighbour, .event = cb_event,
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
    c.flags = FART_MAC_F_NO_HELLO;
    return c;
}

static void rig_init(struct rig *r, const struct fart_mac_config *c)
{
    memset(r, 0, sizeof(*r));
    r->m = fart_mac_create(c, &ops, r);
}

/* One block: tx_done if our burst ended, then the tick. */
static void step(struct rig *r, bool busy)
{
    r->now += B;
    if (r->on_air && r->t1 <= r->now) {
        r->on_air = false;
        if (!r->no_tx_done)
            fart_mac_tx_done(r->m, r->now);
    }
    fart_mac_tick(r->m, r->now, busy, 0.0f);
}

static void steps(struct rig *r, int n)
{
    for (int i = 0; i < n; i++)
        step(r, false);
}

/* Step until the MAC starts burst number `ntx` (1-based) or `max` ticks. */
static bool step_until_tx(struct rig *r, int ntx, int max)
{
    for (int i = 0; i < max && r->ntx < ntx; i++)
        step(r, false);
    return r->ntx >= ntx;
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

/* Give the MAC the ACK for the frame it sent last. */
static void inject_ack(struct rig *r, fart_sample_t end)
{
    struct fart_frame_hdr h = hdr(FART_FT_ACK, fart_get16(r->frame + 4), ME, 0);
    uint8_t buf[16];
    size_t n = fart_frame_build_ack(buf, sizeof(buf), &h,
                                    fart_get16(r->frame + 10), 20);
    fart_mac_rx(r->m, buf, n, end, -40.0f, 20.0f);
}

static void inject_data(struct rig *r, fart_addr_t src, fart_addr_t dst,
                        uint16_t seq, uint8_t frag, uint8_t flags,
                        uint16_t dur, const uint8_t *pl, size_t plen,
                        fart_sample_t end)
{
    struct fart_frame_hdr h = hdr(FART_FT_DATA, src, dst, dur);
    uint8_t buf[2048];
    h.flags = flags;
    size_t n = fart_frame_build_data(buf, sizeof(buf), &h,
                                     fart_seqctl(seq, frag), FART_PT_TEST,
                                     pl, plen);
    fart_mac_rx(r->m, buf, n, end, -40.0f, 20.0f);
}

/* ------------------------------------------------------------------ */

static void test_timing_derivation(void)
{
    struct fart_mac_config c;
    struct fart_mac_timing t;

    memset(&c, 0, sizeof(c));
    c.sample_rate = 250000;
    /* virtual medium: 1 ms blocks, no turnaround, ACK 5.664 ms */
    fart_mac_derive_timing(&c, 250, 1416, 1352, &t);
    CHECK_EQ(t.slot, 250);
    CHECK_EQ(t.sifs, 0);
    CHECK_EQ(t.resp_gap, 250);
    CHECK_EQ(t.pifs, 250);
    CHECK_EQ(t.difs, 500);
    CHECK_EQ(t.ack_timeout, 2250); /* ceil(250 + 1416 + 250 + 250) */
    CHECK_EQ(t.cts_timeout, 2250); /* ceil(250 + 1352 + 250 + 250) */
    CHECK_EQ(t.eifs, t.ack_timeout);
    CHECK(t.sifs < t.pifs && t.pifs < t.difs);

    /* radio with 1.5 ms turnaround and 1 ms PHY latency */
    c.turnaround_us = 1500;
    c.phy_rx_latency_us = 1000;
    fart_mac_derive_timing(&c, 250, 1416, 1352, &t);
    CHECK_EQ(t.turnaround, 375);
    CHECK_EQ(t.slot, 750);          /* ceil(250 + 375) */
    CHECK_EQ(t.sifs, 375);
    CHECK_EQ(t.resp_gap, 1250);     /* 375 + 250 + 375 + 250 */
    CHECK_EQ(t.difs, 1750);         /* ceil(375 + 250 + 250 + 750) */
    CHECK_EQ(t.ack_timeout, 4000);  /* ceil(1250 + 1416 + 250 + 250 + 750) */

    /* explicit values win */
    c.slot_us = 5000;
    c.sifs_us = 2000;
    c.difs_us = 9000;
    fart_mac_derive_timing(&c, 250, 1416, 1352, &t);
    CHECK_EQ(t.slot, 1250);
    CHECK_EQ(t.sifs, 500);
    CHECK_EQ(t.difs, 2250);
}

static void test_block_learning(void)
{
    struct fart_mac_config c = base_cfg();
    struct fart_mac_timing t;
    struct rig r;

    c.block_samples = 0;
    rig_init(&r, &c);
    CHECK(r.m != NULL);
    CHECK_EQ(fart_mac_get_timing(r.m, &t), -1);
    step(&r, false);
    CHECK_EQ(fart_mac_get_timing(r.m, &t), -1);
    step(&r, false);
    CHECK_EQ(fart_mac_get_timing(r.m, &t), 0);
    CHECK_EQ(t.block, B);
    CHECK_EQ(t.slot, SLOT);
    CHECK_EQ(t.difs, DIFS);
    CHECK_EQ(t.ack_timeout, ACK_TO);
    fart_mac_destroy(r.m);
}

static void test_create_errors(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;

    c.max_mpdu = 10;
    CHECK(fart_mac_create(&c, &ops, &r) == NULL);
    c = base_cfg();
    c.sample_rate = 0;
    CHECK(fart_mac_create(&c, &ops, &r) == NULL);
    c = base_cfg();
    c.addr = FART_ADDR_BROADCAST;
    CHECK(fart_mac_create(&c, &ops, &r) == NULL);
    CHECK(fart_mac_create(NULL, &ops, &r) == NULL);
}

static void test_immediate_access_and_ack(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;
    uint8_t pl[100];

    rig_init(&r, &c);
    steps(&r, 10); /* medium idle for longer than DIFS */
    make_msdu(pl, 0, sizeof(pl));
    CHECK_EQ(fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl)), 0);
    CHECK_EQ(fart_mac_queue_len(r.m), 1);
    step(&r, false);
    /* idle medium, no backoff pending: the frame goes out at once */
    CHECK_EQ(r.ntx, 1);
    CHECK_EQ(r.tx_time[0], r.now);
    CHECK_EQ(r.len, FART_DATA_HDR_LEN + 100);
    CHECK_EQ(r.frame[0], FART_FT_DATA);
    CHECK_EQ(r.frame[1], 0);
    CHECK_EQ(fart_get16(r.frame + 2), NET);
    CHECK_EQ(fart_get16(r.frame + 4), PEER);
    CHECK_EQ(fart_get16(r.frame + 6), ME);
    /* duration = G + ACK airtime = 304 samples = 3.04 ms -> 31 units */
    CHECK_EQ(fart_get16(r.frame + 8), 31);
    CHECK_EQ(r.frame[12], FART_PT_TEST);
    CHECK(memcmp(r.frame + FART_DATA_HDR_LEN, pl, 100) == 0);

    fart_sample_t end = r.t1;
    while (r.on_air)
        step(&r, false);
    /* a wrong ACK (other sequence) does nothing */
    uint16_t sc = fart_get16(r.frame + 10);
    fart_put16(r.frame + 10, (uint16_t)(sc + 16));
    inject_ack(&r, end + GAP + ACK_AIR);
    CHECK_EQ(stats(&r).rx_ack_unexpected, 1);
    CHECK_EQ(stats(&r).msdu_sent, 0);
    fart_put16(r.frame + 10, sc);
    inject_ack(&r, end + GAP + ACK_AIR);
    CHECK_EQ(stats(&r).msdu_sent, 1);
    CHECK_EQ(stats(&r).tx_ack, 1);
    CHECK_EQ(fart_mac_queue_len(r.m), 0);
    steps(&r, 200);
    CHECK_EQ(r.ntx, 1); /* nothing more to send */
    CHECK_EQ(stats(&r).tx_retry, 0);
    fart_mac_destroy(r.m);
}

static void test_retry_limit(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;
    uint8_t pl[50];

    c.retry_limit = 3;
    c.cw_min = 7;
    c.cw_max = 31;
    rig_init(&r, &c);
    steps(&r, 5);
    make_msdu(pl, 0, sizeof(pl));
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
    steps(&r, 5000);
    /* one first attempt + 3 retries, then the MSDU is dropped */
    CHECK_EQ(r.ntx, 4);
    CHECK_EQ(r.tx_flags[0] & FART_FF_RETRY, 0);
    for (int i = 1; i < 4; i++) {
        CHECK(r.tx_flags[i] & FART_FF_RETRY);
        /* a retry never starts before the ACK timeout, and not later
         * than the timeout plus the largest backoff of that stage */
        fart_sample_t gap = r.tx_time[i] - r.tx_time[i - 1];
        uint32_t cw = (8u << i) - 1u;
        fart_sample_t lo = ((AIR(63) + ACK_TO + B - 1) / B) * B;
        CHECK(gap >= lo);
        CHECK(gap <= lo + (cw > 31 ? 31 : cw) * SLOT);
    }
    struct fart_mac_stats s = stats(&r);
    CHECK_EQ(s.tx_retry, 3);
    CHECK_EQ(s.ack_timeout, 4);
    CHECK_EQ(s.tx_fail, 1);
    CHECK_EQ(s.msdu_dropped, 1);
    CHECK_EQ(s.msdu_sent, 0);
    CHECK_EQ(s.msdu_delivered, 0);
    CHECK_EQ(s.msdu_bytes_delivered, 0);
    CHECK_EQ(fart_mac_queue_len(r.m), 0);

    /* the next MSDU has a new sequence number and no RETRY flag */
    uint16_t seq0 = fart_seqctl_seq(fart_get16(r.frame + 10));
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
    CHECK(step_until_tx(&r, 5, 100));
    CHECK_EQ(r.frame[1] & FART_FF_RETRY, 0);
    CHECK_EQ(fart_seqctl_seq(fart_get16(r.frame + 10)), (seq0 + 1) % 4096);
    fart_mac_destroy(r.m);
}

/* A radio that starts a burst late (transmit() returns the lateness):
 * the response timeout counts from the real end of the burst. */
static void test_late_burst(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;
    uint8_t pl[50];
    const int late = 9 * (int)B + 3;

    c.retry_limit = 2;
    c.cw_min = 7;
    c.cw_max = 31;
    rig_init(&r, &c);
    r.tx_late = late;
    steps(&r, 5);
    make_msdu(pl, 0, sizeof(pl));
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
    steps(&r, 5000);
    CHECK_EQ(r.ntx, 3);
    for (int i = 1; i < 3; i++) {
        fart_sample_t gap = r.tx_time[i] - r.tx_time[i - 1];
        uint32_t cw = (8u << i) - 1u;
        fart_sample_t lo = (((fart_sample_t)late + AIR(63) + ACK_TO + B - 1) / B) * B;
        CHECK(gap >= lo);
        CHECK(gap <= lo + (cw > 31 ? 31 : cw) * SLOT);
    }
    /* the MAC waited for the late end: no "tx_done lost" error */
    CHECK_EQ(stats(&r).tx_error, 0);
    CHECK_EQ(stats(&r).ack_timeout, 3);

    /* an ACK that comes after the late burst is taken */
    make_msdu(pl, 1, sizeof(pl));
    int ntx = r.ntx;
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
    CHECK(step_until_tx(&r, ntx + 1, 2000));
    while (r.on_air)
        step(&r, false);
    steps(&r, 3);
    inject_ack(&r, r.now);
    steps(&r, 50);
    CHECK_EQ(stats(&r).msdu_delivered, 1);
    CHECK_EQ(r.ntx, ntx + 1);
    fart_mac_destroy(r.m);
}

/* The station that sent the last frame of an exchange (here an ACK)
 * counts DIFS from the moment the other stations see that frame end: the
 * end of its burst plus the turnaround (TX and RX pipeline). Measured
 * on two LinHT units: counted from the end of the own TX samples, the
 * slot grid of the ACK sender was about 5 ms (one slot) ahead of the
 * grid of the receiver on air, and accesses in neighbouring slots
 * collided (BLOCK_ACK timeouts on 8 % of the aggregates). */
static void test_difs_after_own_burst(void)
{
    struct fart_mac_config c = base_cfg();
    struct fart_mac_timing t;
    struct rig r;
    uint8_t pl[40];

    c.turnaround_us = 3000; /* 300 samples, 3 blocks */
    rig_init(&r, &c);
    CHECK_EQ(fart_mac_get_timing(r.m, &t), 0);
    CHECK_EQ(t.turnaround, 300);
    steps(&r, 50);
    make_msdu(pl, 0, sizeof(pl));
    inject_data(&r, PEER, ME, 5, 0, 0, 31, pl, sizeof(pl), r.now + 37);
    CHECK(step_until_tx(&r, 1, 100));
    CHECK_EQ(r.frame[0], FART_FT_ACK);
    fart_sample_t ack_end = r.t1;
    while (r.on_air)
        step(&r, false);
    /* a frame that comes after DIFS from the end of our TX samples, but
     * before DIFS from the end that the peer sees: the medium is not yet
     * free, so it waits for DIFS and a backoff from that moment */
    while (r.now < ack_end + t.difs + B)
        step(&r, false);
    CHECK(r.now < ack_end + t.turnaround + t.difs);
    make_msdu(pl, 1, sizeof(pl));
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
    CHECK(step_until_tx(&r, 2, 2000));
    CHECK_EQ(r.frame[0], FART_FT_DATA);
    CHECK(r.tx_time[1] >= ack_end + t.turnaround + t.difs);
    fart_mac_destroy(r.m);
}

static void test_backoff_freeze(void)
{
    struct fart_mac_config c = base_cfg();
    uint8_t pl[20] = { 0 };
    uint64_t slots_seen = 0;
    int runs = 200;

    /* Many seeds: the backoff is uniform in [0, cw_min]. (A post-TX
     * backoff of 0 is drawn again, because the medium is busy when the
     * next frame arrives; so 0 is a little less frequent.) */
    for (int seed = 0; seed < runs; seed++) {
        struct rig r;
        c.seed = 1000 + (uint64_t)seed;
        c.access = FART_MAC_ACCESS_RANDOM;
        c.cw_min = 15;
        rig_init(&r, &c);
        steps(&r, 5);
        fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
        step(&r, false);
        fart_sample_t end = r.t1;
        while (r.on_air)
            step(&r, false);
        inject_ack(&r, end + GAP + ACK_AIR);
        /* The medium is busy for 30 blocks: the counter must not move. */
        fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
        for (int i = 0; i < 30; i++)
            step(&r, true);
        CHECK_EQ(r.ntx, 1);
        CHECK_EQ(stats(&r).backoff_slots, 0);
        CHECK_EQ(stats(&r).cca_busy, 30);
        fart_sample_t idle_from = r.now;
        CHECK(step_until_tx(&r, 2, 100));
        /* access = DIFS + k slots after the last busy block, k in 0..15 */
        fart_sample_t wait = r.tx_time[1] - idle_from;
        CHECK(wait >= DIFS);
        CHECK((wait - DIFS) % SLOT == 0);
        uint64_t k = (wait - DIFS) / SLOT;
        CHECK(k <= 15);
        CHECK_EQ(stats(&r).backoff_slots, k);
        slots_seen += k;
        fart_mac_destroy(r.m);
    }
    /* mean of U[0,15] is 7.5; 200 draws: the mean is within +/- 1.5 */
    double mean = (double)slots_seen / runs;
    CHECK(mean > 6.0 && mean < 9.5);
}

static void test_rx_ack_and_dedup(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;
    uint8_t pl[40];

    rig_init(&r, &c);
    steps(&r, 5);
    make_msdu(pl, 0, sizeof(pl));
    fart_sample_t end = r.now + 37; /* burst end inside the next block */
    inject_data(&r, PEER, ME, 5, 0, 0, 31, pl, sizeof(pl), end);
    step(&r, false);
    /* ACK in the first tick after the frame end (SIFS = 0) */
    CHECK_EQ(r.ntx, 1);
    CHECK_EQ(r.len, FART_ACK_LEN);
    CHECK_EQ(r.frame[0], FART_FT_ACK);
    CHECK_EQ(fart_get16(r.frame + 4), PEER);
    CHECK_EQ(fart_get16(r.frame + 6), ME);
    CHECK_EQ(fart_get16(r.frame + 8), 0);
    CHECK_EQ(fart_get16(r.frame + 10), fart_seqctl(5, 0));
    CHECK_EQ((int8_t)r.frame[12], 40); /* 20 dB in 0.5 dB steps */
    CHECK_EQ(r.ndel, 1);
    CHECK_EQ(r.del_src, PEER);
    CHECK_EQ(r.del_pt, FART_PT_TEST);
    CHECK_EQ(r.del_len, sizeof(pl));
    CHECK_EQ(r.del_bad, 0);
    steps(&r, 5);

    /* The same frame again with RETRY: ACK again, no second delivery. */
    inject_data(&r, PEER, ME, 5, 0, FART_FF_RETRY, 31, pl, sizeof(pl),
                r.now + 10);
    step(&r, false);
    CHECK_EQ(r.ntx, 2);
    CHECK_EQ(r.frame[0], FART_FT_ACK);
    CHECK_EQ(r.ndel, 1);
    CHECK_EQ(stats(&r).rx_dup, 1);
    steps(&r, 5);

    /* Same sequence number without RETRY is a new MSDU (wrap-around). */
    r.expect_seq = 0;
    inject_data(&r, PEER, ME, 5, 0, 0, 31, pl, sizeof(pl), r.now + 10);
    step(&r, false);
    CHECK_EQ(r.ndel, 2);
    steps(&r, 5);

    /* Another source with the same sequence number is not a duplicate. */
    r.expect_seq = 0;
    inject_data(&r, 9, ME, 5, 0, FART_FF_RETRY, 31, pl, sizeof(pl),
                r.now + 10);
    step(&r, false);
    CHECK_EQ(r.ndel, 3);
    CHECK_EQ(stats(&r).rx_dup, 1);
    steps(&r, 5);

    /* Broadcast: delivered, never acknowledged. */
    int ntx = r.ntx;
    r.expect_seq = 0;
    inject_data(&r, PEER, FART_ADDR_BROADCAST, 6, 0, 0, 0, pl, sizeof(pl),
                r.now + 10);
    steps(&r, 5);
    CHECK_EQ(r.ndel, 4);
    CHECK_EQ(r.ntx, ntx);

    /* A frame for another station: no ACK, no delivery. */
    inject_data(&r, PEER, 7, 7, 0, 0, 0, pl, sizeof(pl), r.now + 10);
    steps(&r, 5);
    CHECK_EQ(r.ndel, 4);
    CHECK_EQ(r.ntx, ntx);
    fart_mac_destroy(r.m);
}

static void test_filters(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;
    uint8_t buf[64];
    uint8_t pl[8] = { 0 };

    rig_init(&r, &c);
    steps(&r, 5);
    /* other network */
    struct fart_frame_hdr h = hdr(FART_FT_DATA, PEER, ME, 0);
    h.network_id = NET + 1;
    size_t n = fart_frame_build_data(buf, sizeof(buf), &h, 0, FART_PT_TEST,
                                     pl, sizeof(pl));
    fart_mac_rx(r.m, buf, n, r.now + 10, 0, 0);
    steps(&r, 5);
    CHECK_EQ(r.ntx, 0);
    CHECK_EQ(r.ndel, 0);
    CHECK_EQ(stats(&r).rx_other_net, 1);
    /* other protocol version */
    buf[0] |= 1u << 5;
    fart_mac_rx(r.m, buf, n, r.now + 10, 0, 0);
    steps(&r, 5);
    CHECK_EQ(stats(&r).rx_bad_version, 1);
    CHECK_EQ(r.ntx, 0);
    /* too short */
    fart_mac_rx(r.m, buf, 5, r.now + 10, 0, 0);
    CHECK_EQ(stats(&r).rx_malformed, 1);
    /* reserved frame type: counted, ignored */
    h = hdr(FART_FT_GRANT, PEER, ME, 0);
    fart_frame_put_hdr(buf, &h);
    fart_mac_rx(r.m, buf, FART_HDR_LEN, r.now + 10, 0, 0);
    steps(&r, 5);
    CHECK_EQ(stats(&r).rx_unsupported, 1);
    CHECK_EQ(r.ntx, 0);
    fart_mac_destroy(r.m);
}

static void test_nav(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;
    uint8_t pl[8] = { 0 };

    rig_init(&r, &c);
    steps(&r, 5);
    /* DATA from 2 to 3 reserves 30 ms (300 units) after its end. */
    fart_sample_t end = r.now + 50;
    CHECK(fart_mac_reserved_until(r.m) <= r.now);
    inject_data(&r, PEER, 3, 1, 0, 0, 300, pl, sizeof(pl), end);
    /* the station knows that the medium is reserved until then */
    CHECK_EQ(fart_mac_reserved_until(r.m), end + 3000);
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
    CHECK(step_until_tx(&r, 1, 200));
    fart_sample_t nav_end = end + 3000;
    CHECK(r.tx_time[0] >= nav_end + DIFS);
    CHECK(r.tx_time[0] <= nav_end + DIFS + B + 31 * SLOT);
    CHECK_EQ(stats(&r).nav_set, 1);
    fart_mac_destroy(r.m);

    /* The ACK of the same exchange (duration 0) ends the NAV early. */
    rig_init(&r, &c);
    steps(&r, 5);
    end = r.now + 50;
    inject_data(&r, PEER, 3, 1, 0, 0, 300, pl, sizeof(pl), end);
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
    steps(&r, 3);
    struct fart_frame_hdr h = hdr(FART_FT_ACK, 3, PEER, 0);
    uint8_t buf[16];
    size_t n = fart_frame_build_ack(buf, sizeof(buf), &h, fart_seqctl(1, 0), 0);
    fart_sample_t ack_end = r.now + 20;
    fart_mac_rx(r.m, buf, n, ack_end, 0, 0);
    CHECK(step_until_tx(&r, 1, 200));
    CHECK(r.tx_time[0] >= ack_end + DIFS);
    CHECK(r.tx_time[0] < nav_end);
    fart_mac_destroy(r.m);
}

static void test_eifs(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;
    uint8_t pl[8] = { 0 };

    rig_init(&r, &c);
    steps(&r, 5);
    fart_sample_t end = r.now + 50;
    fart_mac_rx_bad(r.m, end);
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
    CHECK(step_until_tx(&r, 1, 200));
    CHECK(r.tx_time[0] >= end + ACK_TO); /* EIFS = ACK timeout */
    CHECK_EQ(stats(&r).rx_bad, 1);
    fart_mac_destroy(r.m);

    /* A good frame after the bad one ends the EIFS state. */
    c.access = FART_MAC_ACCESS_RANDOM;
    c.cw_min = 1; /* backoff of at most one slot */
    c.cw_max = 1;
    rig_init(&r, &c);
    steps(&r, 5);
    end = r.now + 50;
    fart_mac_rx_bad(r.m, end);
    inject_data(&r, PEER, 3, 1, 0, 0, 0, pl, sizeof(pl), end + 60);
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
    CHECK(step_until_tx(&r, 1, 200));
    CHECK(r.tx_time[0] >= end + 60 + DIFS);
    CHECK(r.tx_time[0] < end + ACK_TO);
    fart_mac_destroy(r.m);

    /* FART_MAC_F_NO_EIFS */
    c.flags |= FART_MAC_F_NO_EIFS;
    rig_init(&r, &c);
    steps(&r, 5);
    end = r.now + 50;
    fart_mac_rx_bad(r.m, end);
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
    CHECK(step_until_tx(&r, 1, 200));
    CHECK(r.tx_time[0] < end + ACK_TO);
    fart_mac_destroy(r.m);
}

static void test_rts_cts_responder(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;
    uint8_t buf[16];
    uint8_t pl[8] = { 0 };

    rig_init(&r, &c);
    steps(&r, 5);
    /* RTS for us that reserves 50 ms */
    struct fart_frame_hdr h = hdr(FART_FT_RTS, PEER, ME, 500);
    size_t n = fart_frame_build_rts(buf, sizeof(buf), &h);
    fart_mac_rx(r.m, buf, n, r.now + 30, 0, 12.0f);
    step(&r, false);
    CHECK_EQ(r.ntx, 1);
    CHECK_EQ(r.len, FART_CTS_LEN);
    CHECK_EQ(r.frame[0], FART_FT_CTS);
    CHECK_EQ(fart_get16(r.frame + 4), PEER);
    /* 50 ms - (G + CTS airtime = 288 samples = 2.88 ms) = 47.12 ms */
    CHECK_EQ(fart_get16(r.frame + 8), 472);
    CHECK_EQ((int8_t)r.frame[10], 24);
    steps(&r, 10);

    /* RTS for another station: no CTS; the NAV holds our frame. But no
     * CTS and no data follow, so the MAC frees the NAV again. */
    h = hdr(FART_FT_RTS, PEER, 3, 5000); /* 500 ms */
    n = fart_frame_build_rts(buf, sizeof(buf), &h);
    fart_sample_t end = r.now + 30;
    fart_mac_rx(r.m, buf, n, end, 0, 0);
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
    CHECK(step_until_tx(&r, 2, 1000));
    CHECK_EQ(r.frame[0], FART_FT_DATA);
    CHECK_EQ(stats(&r).nav_reset, 1);
    CHECK(r.tx_time[1] >= end + 2 * GAP + CTS_AIR + SLOT);
    CHECK(r.tx_time[1] < end + 10000);
    fart_mac_destroy(r.m);

    /* With a NAV set by others, we do not answer an RTS. */
    rig_init(&r, &c);
    steps(&r, 5);
    inject_data(&r, 4, 3, 1, 0, 0, 1000, pl, sizeof(pl), r.now + 10);
    h = hdr(FART_FT_RTS, PEER, ME, 500);
    n = fart_frame_build_rts(buf, sizeof(buf), &h);
    fart_mac_rx(r.m, buf, n, r.now + 60, 0, 0);
    steps(&r, 20);
    CHECK_EQ(r.ntx, 0);
    fart_mac_destroy(r.m);
}

static void test_rts_cts_sender(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;
    uint8_t pl[100];
    uint8_t buf[16];

    c.rts_threshold = 64;
    rig_init(&r, &c);
    steps(&r, 5);
    make_msdu(pl, 0, sizeof(pl));
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
    step(&r, false);
    CHECK_EQ(r.ntx, 1);
    CHECK_EQ(r.len, FART_RTS_LEN);
    CHECK_EQ(r.frame[0], FART_FT_RTS);
    /* 3 G + CTS + DATA(113 bytes) + ACK = 300 + 188 + 1004 + 204 */
    CHECK_EQ(fart_get16(r.frame + 8), (1696 * 10 + 99) / 100);
    fart_sample_t end = r.t1;
    while (r.on_air)
        step(&r, false);
    struct fart_frame_hdr h = hdr(FART_FT_CTS, PEER, ME, 100);
    size_t n = fart_frame_build_cts(buf, sizeof(buf), &h, 0);
    fart_sample_t cts_end = end + GAP + CTS_AIR;
    fart_mac_rx(r.m, buf, n, cts_end, 0, 0);
    while (r.now < cts_end)
        step(&r, false);
    if (r.ntx < 2)
        step(&r, false);
    /* DATA follows the CTS after SIFS, without a new backoff */
    CHECK_EQ(r.ntx, 2);
    CHECK_EQ(r.frame[0], FART_FT_DATA);
    CHECK(r.tx_time[1] < cts_end + B + 1);
    end = r.t1;
    while (r.on_air)
        step(&r, false);
    inject_ack(&r, end + GAP + ACK_AIR);
    CHECK_EQ(stats(&r).msdu_sent, 1);
    CHECK_EQ(stats(&r).tx_rts, 1);

    /* No CTS: CTS timeout, then RTS again. A short frame needs no RTS. */
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
    CHECK(step_until_tx(&r, 4, 2000));
    CHECK_EQ(r.tx_type[2], FART_FT_RTS);
    CHECK_EQ(r.tx_type[3], FART_FT_RTS);
    CHECK(stats(&r).cts_timeout >= 1);
    fart_mac_destroy(r.m);

    rig_init(&r, &c);
    steps(&r, 5);
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, 20);
    step(&r, false);
    CHECK_EQ(r.frame[0], FART_FT_DATA);
    fart_mac_destroy(r.m);
}

static void test_hello_and_neighbours(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;
    const uint8_t *v;
    size_t vl;

    c.flags = 0;
    c.hello_interval_ms = 2000;
    c.ipv4[0] = 10; c.ipv4[1] = 73; c.ipv4[2] = 0; c.ipv4[3] = 1;
    c.ipv4_prefix = 24;
    rig_init(&r, &c);
    /* first HELLO within one second */
    CHECK(step_until_tx(&r, 1, 1100));
    CHECK_EQ(r.frame[0], FART_FT_HELLO);
    CHECK_EQ(fart_get16(r.frame + 4), FART_ADDR_BROADCAST);
    CHECK_EQ(fart_get16(r.frame + 6), ME);
    CHECK_EQ(fart_get16(r.frame + 8), 0);
    const uint8_t *tlv = r.frame + FART_HELLO_HDR_LEN;
    size_t tl = r.len - FART_HELLO_HDR_LEN;
    CHECK_EQ(fart_mac_tlv_find(tlv, tl, FART_TLV_CALLSIGN, &v, &vl), 0);
    CHECK(vl == 5 && memcmp(v, "TEST1", 5) == 0);
    CHECK_EQ(fart_mac_tlv_find(tlv, tl, FART_TLV_IPV4, &v, &vl), 0);
    CHECK(vl == 5 && v[0] == 10 && v[3] == 1 && v[4] == 24);
    CHECK_EQ(fart_mac_tlv_find(tlv, tl, FART_TLV_CAPS, &v, &vl), 0);
    CHECK(vl == 6 && (fart_get32(v) & FART_CAP_FRAG));
    CHECK_EQ(fart_get16(v + 4), 1600);
    CHECK_EQ(fart_mac_tlv_find(tlv, tl, FART_TLV_HELLO_INT, &v, &vl), 0);
    CHECK_EQ(fart_get16(v), 20);
    /* periodic: interval 2 s +/- 25 % */
    CHECK(step_until_tx(&r, 3, 6000));
    for (int i = 1; i < 3; i++) {
        fart_sample_t d = r.tx_time[i] - r.tx_time[i - 1];
        CHECK(d >= 1400 * B && d <= 2700 * B);
    }

    while (r.on_air)
        step(&r, false);
    /* A HELLO from a new neighbour: table, callback, quick answer. */
    uint8_t buf[64];
    struct fart_frame_hdr h = hdr(FART_FT_HELLO, 7, FART_ADDR_BROADCAST, 0);
    size_t n = fart_frame_build_hello(buf, sizeof(buf), &h, 0x1111);
    const uint8_t ip[5] = { 10, 73, 0, 7, 24 };
    const uint8_t hi[2] = { 20, 0 }; /* 2 s */
    fart_tlv_put(buf, sizeof(buf), &n, FART_TLV_CALLSIGN,
                 (const uint8_t *)"TEST7", 5);
    fart_tlv_put(buf, sizeof(buf), &n, FART_TLV_IPV4, ip, 5);
    fart_tlv_put(buf, sizeof(buf), &n, FART_TLV_HELLO_INT, hi, 2);
    fart_tlv_put(buf, sizeof(buf), &n, 0x7F, ip, 3); /* unknown TLV */
    int ntx = r.ntx;
    fart_sample_t t = r.now + 10;
    fart_mac_rx(r.m, buf, n, t, -50.0f, 15.0f);
    CHECK_EQ(r.nneigh, 1);
    CHECK_EQ(r.neigh_addr, 7);
    struct fart_mac_neighbour nb[4];
    CHECK_EQ(fart_mac_get_neighbours(r.m, nb, 4), 1);
    CHECK_EQ(nb[0].addr, 7);
    CHECK(strcmp(nb[0].callsign, "TEST7") == 0);
    CHECK(nb[0].has_ipv4 && nb[0].ipv4[3] == 7 && nb[0].ipv4_prefix == 24);
    CHECK_EQ(nb[0].uid, 0x1111);
    CHECK(step_until_tx(&r, ntx + 1, 1100)); /* answer within about 1 s */
    CHECK(r.tx_time[ntx] >= t + 100 * B);
    CHECK_EQ(r.frame[0], FART_FT_HELLO);

    /* A burst that the PHY reports just before its end (end is after the
     * tick that follows) must not make the neighbour "lost": this was an
     * unsigned underflow in the age of the neighbour. More than one
     * housekeeping period of such frames. */
    for (int i = 0; i < 400; i++) {
        fart_mac_rx(r.m, buf, n, r.now + B + 5, -50.0f, 15.0f);
        step(&r, false);
    }
    CHECK_EQ(r.nlost, 0);
    CHECK_EQ(fart_mac_get_neighbours(r.m, nb, 4), 1);
    while (r.on_air)
        step(&r, false);

    /* Not heard again: lost after 3.5 x its interval (7 s). */
    steps(&r, 6000);
    CHECK_EQ(r.nlost, 0);
    steps(&r, 1500);
    CHECK_EQ(r.nlost, 1);
    CHECK_EQ(fart_mac_get_neighbours(r.m, nb, 4), 0);
    fart_mac_destroy(r.m);
}

static void test_address_conflict(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;
    uint8_t buf[32];

    /* static address: report only */
    rig_init(&r, &c);
    steps(&r, 5);
    struct fart_frame_hdr h = hdr(FART_FT_HELLO, ME, FART_ADDR_BROADCAST, 0);
    size_t n = fart_frame_build_hello(buf, sizeof(buf), &h, 0xFFFFFFFFu);
    fart_mac_rx(r.m, buf, n, r.now + 10, 0, 0);
    CHECK_EQ(r.nconflict, 1);
    CHECK_EQ(r.nchanged, 0);
    CHECK_EQ(fart_mac_get_addr(r.m), ME);
    CHECK_EQ(stats(&r).addr_conflict, 1);
    CHECK_EQ(fart_mac_get_neighbours(r.m, NULL, 0), 0);
    fart_mac_destroy(r.m);

    /* automatic address, claim established (the first HELLO and the
     * probe time are over): the station with the lower UID moves. The
     * tentative claim and the other rules are in test_mac_addr.c. */
    c.addr = FART_ADDR_NONE;
    c.flags = 0;
    rig_init(&r, &c);
    fart_addr_t a0 = fart_mac_get_addr(r.m);
    CHECK(a0 != FART_ADDR_NONE && a0 != FART_ADDR_BROADCAST);
    steps(&r, 1100 + (int)FART_MAC_DEF_ADDR_PROBE_MS);
    h = hdr(FART_FT_HELLO, a0, FART_ADDR_BROADCAST, 0);
    n = fart_frame_build_hello(buf, sizeof(buf), &h, 0); /* lower UID */
    fart_mac_rx(r.m, buf, n, r.now + 10, 0, 0);
    CHECK_EQ(r.nconflict, 1);
    CHECK_EQ(fart_mac_get_addr(r.m), a0); /* the other one must move */
    n = fart_frame_build_hello(buf, sizeof(buf), &h, 0xFFFFFFFFu);
    fart_mac_rx(r.m, buf, n, r.now + 10, 0, 0);
    CHECK_EQ(r.nconflict, 2);
    CHECK_EQ(r.nchanged, 1);
    fart_addr_t a1 = fart_mac_get_addr(r.m);
    CHECK(a1 != a0 && a1 == r.new_addr);
    /* it announces the new address soon */
    int ntx = r.ntx;
    CHECK(step_until_tx(&r, ntx + 1, 1200));
    CHECK_EQ(r.frame[0], FART_FT_HELLO);
    CHECK_EQ(fart_get16(r.frame + 6), a1);
    fart_mac_destroy(r.m);
}

static void test_queue_limits(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;
    uint8_t pl[FART_MAC_MSDU_MAX + 1] = { 0 };

    c.queue_limit = 4;
    rig_init(&r, &c);
    for (int i = 0; i < 4; i++)
        CHECK_EQ(fart_mac_send(r.m, PEER, FART_PT_TEST, pl, 10), 0);
    CHECK_EQ(fart_mac_send(r.m, PEER, FART_PT_TEST, pl, 10), -1);
    CHECK_EQ(stats(&r).queue_full, 1);
    CHECK_EQ(fart_mac_queue_len(r.m), 4);
    /* 1600 byte MPDUs: an MSDU over 1587 bytes goes in two fragments */
    CHECK_EQ(fart_mac_max_msdu(r.m), FART_MAC_MSDU_MAX);
    CHECK_EQ(fart_mac_send(r.m, PEER, FART_PT_TEST, pl,
                           FART_MAC_MSDU_MAX + 1), -1);
    CHECK_EQ(fart_mac_send(r.m, ME, FART_PT_TEST, pl, 10), -1);
    CHECK_EQ(fart_mac_send(r.m, FART_ADDR_NONE, FART_PT_TEST, pl, 10), -1);
    fart_mac_destroy(r.m);

    /* a small fragment size limits the MSDU: 16 fragments of 50 bytes */
    c.frag_threshold = 63;
    rig_init(&r, &c);
    CHECK_EQ(fart_mac_max_msdu(r.m), 800);
    CHECK_EQ(fart_mac_send(r.m, PEER, FART_PT_TEST, pl, 800), 0);
    CHECK_EQ(fart_mac_send(r.m, PEER, FART_PT_TEST, pl, 801), -1);
    fart_mac_destroy(r.m);

    /* MSDU lifetime: an old MSDU is dropped, not sent */
    c = base_cfg();
    c.msdu_lifetime_ms = 100;
    rig_init(&r, &c);
    steps(&r, 5);
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, 10);
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, 10);
    for (int i = 0; i < 300; i++)
        step(&r, true); /* medium busy for 300 ms */
    steps(&r, 5000);
    CHECK_EQ(stats(&r).msdu_expired, 1); /* the first was in service */
    fart_mac_destroy(r.m);
}

static void test_tx_done_watchdog(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;
    uint8_t pl[10] = { 0 };

    rig_init(&r, &c);
    r.no_tx_done = true;
    steps(&r, 5);
    fart_mac_send(r.m, FART_ADDR_BROADCAST, FART_PT_TEST, pl, sizeof(pl));
    fart_mac_send(r.m, FART_ADDR_BROADCAST, FART_PT_TEST, pl, sizeof(pl));
    steps(&r, 200);
    /* the daemon never said tx_done, but the MAC goes on */
    CHECK_EQ(r.ntx, 2);
    CHECK_EQ(stats(&r).tx_error, 2);
    CHECK_EQ(stats(&r).msdu_sent, 2);
    fart_mac_destroy(r.m);
}

/* ---------------------------------------------- two MACs on one link */

struct link {
    struct rig a, b;
    int drop_every;   /* drop one burst in n at random (0 = none) */
    uint32_t lcg;
    int count, dropped;
};

static void link_init(struct link *l, const struct fart_mac_config *c)
{
    struct fart_mac_config ca = *c, cb = *c;

    memset(l, 0, sizeof(*l));
    ca.addr = ME;
    ca.seed = c->seed + 1;
    cb.addr = PEER;
    cb.seed = c->seed + 2;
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
            /* half-duplex: the peer hears us only if it was silent */
            if (o->on_air && o->t0 < x->t1)
                drop = true;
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

/* Send `count` MSDUs of mixed lengths from a to b (or broadcast). */
static void link_transfer(struct link *l, int count, fart_addr_t dst,
                          size_t max_len, int max_steps)
{
    uint8_t pl[FART_MAC_MSDU_MAX];
    int sent = 0;

    for (int i = 0; i < max_steps; i++) {
        if (sent < count && fart_mac_queue_len(l->a.m) < 2) {
            size_t len = 4 + ((size_t)sent * 397u) % (max_len - 3);
            if (sent == 0)
                len = max_len;
            make_msdu(pl, (uint32_t)sent, len);
            if (fart_mac_send(l->a.m, dst, FART_PT_TEST, pl, len) == 0)
                sent++;
        }
        link_step(l);
        if (sent == count && fart_mac_queue_len(l->a.m) == 0 &&
            !l->a.on_air && !l->b.on_air && i % 50 == 0)
            break;
    }
}

static void test_fragmentation(void)
{
    struct fart_mac_config c = base_cfg();
    struct link l;
    struct fart_mac_stats sa, sb;

    c.frag_threshold = 213; /* 200 payload bytes per fragment */
    link_init(&l, &c);
    link_transfer(&l, 40, PEER, 2304, 400000);
    sa = stats(&l.a);
    sb = stats(&l.b);
    CHECK_EQ(l.b.ndel, 40);
    CHECK_EQ(l.b.del_bad, 0); /* content and order are right */
    CHECK_EQ(sa.msdu_sent, 40);
    CHECK_EQ(sa.tx_retry, 0);
    CHECK_EQ(sb.rx_dup, 0);
    CHECK(sa.tx_data > 40);
    CHECK_EQ(sa.tx_data, sb.rx_data);
    CHECK_EQ(sa.tx_ack, sa.tx_data);
    /* first MSDU: 2304 bytes in 12 fragments of 192 bytes (MPDUs of 205
     * bytes), equal instead of 11 of 200 and a tail of 104; a burst of at
     * most 1 s, here all 12 fit (12 x 23 ms) */
    for (int i = 0; i < 11; i++)
        CHECK(l.a.tx_flags[i] & FART_FF_MORE_FRAG);
    CHECK_EQ(l.a.tx_flags[11] & FART_FF_MORE_FRAG, 0);
    for (int i = 0; i < 12; i++)
        CHECK_EQ(l.a.tx_len[i], 13 + 192);
    /* fragments of a burst follow at SIFS: DATA + G + ACK, on the grid */
    fart_sample_t d = l.a.tx_time[1] - l.a.tx_time[0];
    CHECK(d <= ((AIR(13 + 192) + B - 1) / B) * B + ((ACK_AIR + B - 1) / B) * B + B);
    link_destroy(&l);
}

/* The split of an MSDU into fragments of equal size (fart_mac_frag_len):
 * N = ceil(len / payload) fragments, the first len mod N one byte
 * longer, so that no fragment is a short tail. */
static void test_fragment_sizes(void)
{
    static const struct { size_t len, pl, n, first, last; } v[] = {
        { 100, 200, 1, 100, 100 },    /* fits: one fragment          */
        { 200, 200, 1, 200, 200 },    /* exactly the payload         */
        { 201, 200, 2, 101, 100 },    /* payload + 1: two halves     */
        { 400, 200, 2, 200, 200 },    /* exactly 2 x payload         */
        { 401, 200, 3, 134, 133 },
        { 1600, 1587, 2, 800, 800 },  /* profile 1: no tail of 13 B  */
        { 1601, 1587, 2, 801, 800 },
        { 2304, 200, 12, 192, 192 },
        { 2305, 200, 12, 193, 192 },
        { 3, 1, 3, 1, 1 },
    };
    for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
        size_t off = 0, n = 0, min = SIZE_MAX, max = 0, first = 0, last = 0;

        while (off < v[i].len) {
            size_t f = fart_mac_frag_len(v[i].len, v[i].pl, off);
            CHECK(f > 0 && f <= v[i].pl);
            if (!n)
                first = f;
            last = f;
            min = f < min ? f : min;
            max = f > max ? f : max;
            off += f;
            n++;
        }
        CHECK_EQ(off, v[i].len);
        CHECK_EQ(n, v[i].n);
        CHECK_EQ(first, v[i].first);
        CHECK_EQ(last, v[i].last);
        CHECK(max - min <= 1);
        CHECK_EQ(fart_mac_frag_len(v[i].len, v[i].pl, v[i].len), 0);
    }
    CHECK_EQ(fart_mac_frag_len(100, 0, 0), 0);
}

static void test_fragmentation_with_loss(void)
{
    struct fart_mac_config c = base_cfg();
    struct link l;
    struct fart_mac_stats sa, sb;

    c.frag_threshold = 213;
    for (int every = 3; every <= 7; every += 2) {
        link_init(&l, &c);
        l.drop_every = every; /* DATA and ACK frames are lost */
        link_transfer(&l, 30, PEER, 1500, 2000000);
        sa = stats(&l.a);
        sb = stats(&l.b);
        CHECK_EQ(l.b.ndel, 30);
        CHECK_EQ(l.b.del_bad, 0);
        CHECK_EQ(sa.msdu_sent, 30);
        CHECK_EQ(sa.msdu_dropped, 0);
        CHECK(sa.tx_retry > 0);
        CHECK(sb.rx_dup > 0); /* lost ACKs made duplicates */
        CHECK(l.dropped > 0);
        link_destroy(&l);
    }
}

static void test_broadcast_fragments(void)
{
    struct fart_mac_config c = base_cfg();
    struct link l;

    c.frag_threshold = 113;
    link_init(&l, &c);
    link_transfer(&l, 10, FART_ADDR_BROADCAST, 1000, 200000);
    CHECK_EQ(l.b.ndel, 10);
    CHECK_EQ(l.b.del_bad, 0);
    CHECK_EQ(l.b.ntx, 0); /* nobody acknowledges a broadcast */
    CHECK_EQ(stats(&l.a).msdu_sent, 10);
    link_destroy(&l);
}

/* msdu_delivered counts at the sender (acknowledged unicast MSDUs),
 * msdu_received at the receiver; MSDUs and bytes agree. */
static void test_msdu_counters(void)
{
    struct fart_mac_config c = base_cfg();
    struct link l;
    struct fart_mac_stats sa, sb;

    /* unicast, one MPDU per MSDU: the first has 400 bytes, the rest 100 */
    link_init(&l, &c);
    link_transfer(&l, 20, PEER, 400, 400000);
    sa = stats(&l.a);
    sb = stats(&l.b);
    CHECK_EQ(l.b.ndel, 20);
    CHECK_EQ(sa.msdu_delivered, 20);
    CHECK_EQ(sa.msdu_bytes_delivered, sa.msdu_bytes_sent);
    CHECK_EQ(sa.msdu_bytes_delivered, sb.msdu_bytes_received);
    CHECK(sa.msdu_bytes_delivered >= 400);
    CHECK_EQ(sa.msdu_received, 0);
    CHECK_EQ(sa.msdu_bytes_received, 0);
    CHECK_EQ(sb.msdu_received, 20);
    CHECK_EQ(sb.msdu_delivered, 0);     /* the receiver sent nothing */
    CHECK_EQ(sb.msdu_bytes_delivered, 0);
    link_destroy(&l);

    /* fragments and lost frames: an MSDU counts once, with all its bytes */
    c.frag_threshold = 213;
    link_init(&l, &c);
    l.drop_every = 5;
    link_transfer(&l, 15, PEER, 1500, 2000000);
    sa = stats(&l.a);
    sb = stats(&l.b);
    CHECK_EQ(sa.msdu_delivered, 15);
    CHECK_EQ(sb.msdu_received, 15);
    CHECK_EQ(sa.msdu_bytes_delivered, sb.msdu_bytes_received);
    CHECK(sa.tx_retry > 0);
    link_destroy(&l);

    /* broadcast: sent, but never "delivered" (nobody acknowledges) */
    c.frag_threshold = 0;
    link_init(&l, &c);
    link_transfer(&l, 5, FART_ADDR_BROADCAST, 300, 200000);
    sa = stats(&l.a);
    sb = stats(&l.b);
    CHECK_EQ(sa.msdu_sent, 5);
    CHECK_EQ(sa.msdu_delivered, 0);
    CHECK_EQ(sa.msdu_bytes_delivered, 0);
    CHECK_EQ(sb.msdu_received, 5);
    CHECK_EQ(sb.msdu_bytes_received, sa.msdu_bytes_sent);
    link_destroy(&l);
}

static void test_burst_limit(void)
{
    struct fart_mac_config c = base_cfg();
    struct link l;

    c.frag_threshold = 213;
    c.max_burst_us = 50000; /* 50 ms: two fragments of 192 bytes with
                               their ACKs (about 22 ms each) */
    link_init(&l, &c);
    link_transfer(&l, 5, PEER, 2304, 400000);
    CHECK_EQ(l.b.ndel, 5);
    CHECK_EQ(l.b.del_bad, 0);
    /* Between bursts the sender contends again: gap of DIFS or more
     * after the ACK. Inside a burst the next fragment follows at once. */
    int long_gaps = 0, short_gaps = 0;
    for (int i = 1; i < 12; i++) {
        fart_sample_t d = l.a.tx_time[i] - l.a.tx_time[i - 1];
        fart_sample_t burst = ((AIR(205) + B - 1) / B) * B +
                              ((ACK_AIR + B - 1) / B) * B + B;
        if (d > burst)
            long_gaps++;
        else
            short_gaps++;
    }
    CHECK(long_gaps >= 4);
    CHECK(short_gaps >= 4);
    link_destroy(&l);
}

static void test_duty_cycle(void)
{
    struct fart_mac_config c = base_cfg();
    struct link l;
    uint8_t pl[500];

    c.duty_cycle_pct = 10;
    c.duty_window_ms = 1000;
    link_init(&l, &c);
    make_msdu(pl, 0, sizeof(pl));
    l.b.expect_seq = 0;
    int steps_n = 60000; /* 60 s */
    for (int i = 0; i < steps_n; i++) {
        if (fart_mac_queue_len(l.a.m) == 0) {
            make_msdu(pl, l.b.expect_seq + (uint32_t)fart_mac_queue_len(l.a.m),
                      sizeof(pl));
            fart_mac_send(l.a.m, PEER, FART_PT_TEST, pl, sizeof(pl));
        }
        link_step(&l);
    }
    struct fart_mac_stats s = stats(&l.a);
    double duty = (double)s.airtime_tx_samples / ((double)steps_n * B);
    CHECK(duty > 0.08 && duty <= 0.11);
    CHECK(s.duty_defer > 0);
    CHECK(l.b.ndel > 100);
    link_destroy(&l);
}

/* Without reasm_timeout_ms a partial MSDU waits one MSDU lifetime plus
 * the longest burst for its next fragment, also after a change of the
 * lifetime: a fragment that needed many copies is not lost. */
static void test_reassembly_timeout_follows_lifetime(void)
{
    struct fart_mac_config c = base_cfg();
    struct fart_mac_params p;
    struct rig r;
    uint8_t pl[50];

    c.msdu_lifetime_ms = 30000;
    rig_init(&r, &c);
    steps(&r, 5);
    make_msdu(pl, 0, sizeof(pl));
    /* the second fragment 8 s after the first one */
    inject_data(&r, PEER, ME, 1, 0, FART_FF_MORE_FRAG, 0, pl, 25, r.now + 10);
    steps(&r, 8000);
    inject_data(&r, PEER, ME, 1, 1, 0, 0, pl + 25, 25, r.now + 10);
    steps(&r, 10);
    CHECK_EQ(r.ndel, 1);
    CHECK_EQ(r.del_bad, 0);
    CHECK_EQ(stats(&r).reasm_timeout, 0);

    /* given up after 30 s + 1 s of burst, not before (the check runs
     * every 250 ms) */
    inject_data(&r, PEER, ME, 2, 0, FART_FF_MORE_FRAG, 0, pl, 25, r.now + 10);
    steps(&r, 30700);
    CHECK_EQ(stats(&r).reasm_timeout, 0);
    steps(&r, 600);
    CHECK_EQ(stats(&r).reasm_timeout, 1);

    /* a shorter lifetime of a new profile shortens the timeout */
    fart_mac_get_params(r.m, &p);
    p.msdu_lifetime_ms = 10000;
    CHECK_EQ(fart_mac_set_params(r.m, &p), 0);
    inject_data(&r, PEER, ME, 3, 0, FART_FF_MORE_FRAG, 0, pl, 25, r.now + 10);
    steps(&r, 10700);
    CHECK_EQ(stats(&r).reasm_timeout, 1);
    steps(&r, 600);
    CHECK_EQ(stats(&r).reasm_timeout, 2);
    fart_mac_destroy(r.m);
}

static void test_reassembly_errors(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;
    uint8_t pl[50];

    c.reasm_timeout_ms = 500;
    rig_init(&r, &c);
    steps(&r, 5);
    make_msdu(pl, 0, sizeof(pl));
    /* fragment 0 only, then silence: timeout frees the buffer */
    inject_data(&r, PEER, ME, 1, 0, FART_FF_MORE_FRAG, 0, pl, 50, r.now + 10);
    steps(&r, 400);
    CHECK_EQ(stats(&r).reasm_timeout, 0);
    steps(&r, 400);
    CHECK_EQ(stats(&r).reasm_timeout, 1);
    /* the late second fragment is acknowledged but not delivered */
    int ntx = r.ntx;
    inject_data(&r, PEER, ME, 1, 1, 0, 0, pl, 50, r.now + 10);
    steps(&r, 10);
    CHECK_EQ(r.ntx, ntx + 1);
    CHECK_EQ(r.ndel, 0);
    CHECK_EQ(stats(&r).rx_frag_drop, 1);

    /* a missing fragment: 0, then 2 */
    inject_data(&r, PEER, ME, 2, 0, FART_FF_MORE_FRAG, 0, pl, 50, r.now + 10);
    steps(&r, 10);
    inject_data(&r, PEER, ME, 2, 2, 0, 0, pl, 50, r.now + 10);
    steps(&r, 10);
    CHECK_EQ(r.ndel, 0);
    CHECK_EQ(stats(&r).rx_frag_drop, 2);

    /* more data than the largest MSDU: dropped, memory stays bounded */
    inject_data(&r, PEER, ME, 3, 0, FART_FF_MORE_FRAG, 0, pl, 50, r.now + 10);
    steps(&r, 10);
    uint8_t big[1500] = { 0 };
    inject_data(&r, PEER, ME, 3, 1, FART_FF_MORE_FRAG, 0, big, 1500,
                r.now + 10);
    steps(&r, 30);
    inject_data(&r, PEER, ME, 3, 2, FART_FF_MORE_FRAG, 0, big, 1500,
                r.now + 10);
    steps(&r, 30);
    CHECK_EQ(r.ndel, 0);
    CHECK_EQ(stats(&r).rx_frag_drop, 3);

    /* many sources with open fragments: only 8 buffers, no crash */
    for (int s = 0; s < 20; s++) {
        inject_data(&r, (fart_addr_t)(100 + s), ME, 1, 0, FART_FF_MORE_FRAG,
                    0, pl, 50, r.now + 10);
        steps(&r, 10);
    }
    CHECK(stats(&r).rx_frag_drop >= 3 + 12);
    /* a complete two-fragment MSDU still works */
    r.expect_seq = 0;
    make_msdu(pl, 0, 50);
    inject_data(&r, PEER, ME, 9, 0, FART_FF_MORE_FRAG, 0, pl, 25, r.now + 10);
    steps(&r, 10);
    inject_data(&r, PEER, ME, 9, 1, 0, 0, pl + 25, 25, r.now + 10);
    steps(&r, 10);
    CHECK_EQ(r.ndel, 1);
    CHECK_EQ(r.del_len, 50);
    CHECK_EQ(r.del_bad, 0);
    fart_mac_destroy(r.m);
}

static void test_callsign_in_every_frame(void)
{
    struct fart_mac_config c = base_cfg();
    struct link l;
    struct rig r;
    char cs[FART_CALLSIGN_CHARS + 1];
    uint8_t pl[100];

    c.flags |= FART_MAC_F_CALLSIGN_ALL;
    c.callsign = "OE/TEST1/P";
    rig_init(&r, &c);
    CHECK(r.m != NULL);
    struct fart_mac_timing t;
    fart_mac_get_timing(r.m, &t);
    CHECK_EQ(t.ack_air, AIR(FART_ACK_LEN + 11)); /* timers know the field */
    steps(&r, 5);
    make_msdu(pl, 0, sizeof(pl));
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
    step(&r, false);
    CHECK_EQ(r.len, FART_DATA_HDR_LEN + 100 + 11);
    CHECK(r.frame[1] & FART_FF_CALLSIGN);
    fart_callsign_unpack(r.frame + r.len - 11, cs);
    CHECK(strcmp(cs, "OE/TEST1/P") == 0);
    CHECK(memcmp(r.frame + FART_DATA_HDR_LEN, pl, 100) == 0);
    fart_mac_destroy(r.m);

    /* the ACK carries it too */
    rig_init(&r, &c);
    steps(&r, 5);
    inject_data(&r, PEER, ME, 1, 0, 0, 0, pl, sizeof(pl), r.now + 10);
    step(&r, false);
    CHECK_EQ(r.len, FART_ACK_LEN + 11);
    CHECK(r.frame[1] & FART_FF_CALLSIGN);
    fart_callsign_unpack(r.frame + r.len - 11, cs);
    CHECK(strcmp(cs, "OE/TEST1/P") == 0);
    fart_mac_destroy(r.m);

    /* a callsign that can not be packed is refused */
    c.callsign = "bad call";
    CHECK(fart_mac_create(&c, &ops, &r) == NULL);
    c.callsign = "";
    CHECK(fart_mac_create(&c, &ops, &r) == NULL);

    /* a link with fragments works with the field on both sides ... */
    c.callsign = "TEST1";
    c.frag_threshold = 213;
    link_init(&l, &c);
    link_transfer(&l, 20, PEER, 2304, 400000);
    CHECK_EQ(l.b.ndel, 20);
    CHECK_EQ(l.b.del_bad, 0);
    CHECK_EQ(stats(&l.a).tx_retry, 0);
    link_destroy(&l);

    /* ... and a station without the flag still receives such frames */
    struct fart_mac_config cb = base_cfg();
    cb.frag_threshold = 213;
    memset(&l, 0, sizeof(l));
    c.addr = ME;
    cb.addr = PEER;
    cb.seed = 77;
    rig_init(&l.a, &c);
    rig_init(&l.b, &cb);
    link_transfer(&l, 20, PEER, 1500, 400000);
    CHECK_EQ(l.b.ndel, 20);
    CHECK_EQ(l.b.del_bad, 0);
    link_destroy(&l);
}

static void test_tx_inhibit_and_auth_flag(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;
    uint8_t pl[20] = { 0 };

    rig_init(&r, &c);
    steps(&r, 5);
    fart_mac_set_tx_enable(r.m, false);
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
    inject_data(&r, PEER, ME, 1, 0, 0, 0, pl, sizeof(pl), r.now + 10);
    steps(&r, 500);
    CHECK_EQ(r.ntx, 0);  /* no data, no ACK */
    CHECK_EQ(r.ndel, 1); /* the receiver still works */
    fart_mac_set_tx_enable(r.m, true);
    CHECK(step_until_tx(&r, 1, 50));
    CHECK_EQ(r.frame[0], FART_FT_DATA);
    while (r.on_air)
        step(&r, false);

    /* a frame with the reserved AUTH flag is dropped, not acknowledged */
    int ntx = r.ntx, ndel = r.ndel;
    inject_data(&r, PEER, ME, 2, 0, FART_FF_AUTH, 0, pl, sizeof(pl),
                r.now + 10);
    steps(&r, 3);
    CHECK_EQ(r.ndel, ndel);
    CHECK_EQ(r.ntx, ntx);
    CHECK_EQ(stats(&r).rx_unsupported, 1);
    fart_mac_destroy(r.m);
}

static void test_config_check(void)
{
    struct fart_mac_config c = base_cfg();
    const char *err = "x";
    struct rig r;

    CHECK_EQ(fart_mac_config_check(&c, &err), 0);
    CHECK(err == NULL);
    static const char *const good[] = { "N0CALL", "N0ABC/p", "N1CALL-4", "" };
    for (size_t i = 0; i < 4; i++) {
        c.callsign = good[i];
        CHECK_EQ(fart_mac_config_check(&c, &err), 0);
    }
    c.callsign = NULL;
    CHECK_EQ(fart_mac_config_check(&c, &err), 0);
    static const char *const bad[] = {
        "N0 CALL", "N0CALL!", "N0CALL_1", "ABCDEFGHIJ0123456", "\xC5\x98",
    };
    for (size_t i = 0; i < 5; i++) {
        c.callsign = bad[i];
        err = NULL;
        CHECK_EQ(fart_mac_config_check(&c, &err), -1);
        CHECK(err != NULL && strstr(err, "callsign") != NULL);
        CHECK(fart_mac_create(&c, &ops, &r) == NULL);
    }
    CHECK_EQ(fart_mac_config_check(NULL, &err), -1);
    CHECK_EQ(fart_mac_config_check(&c, NULL), -1); /* err may be NULL */

    /* the callsign goes on air in upper case */
    c = base_cfg();
    c.flags = 0;
    c.callsign = "n0abc/p";
    rig_init(&r, &c);
    CHECK(step_until_tx(&r, 1, 1100));
    const uint8_t *v;
    size_t vl;
    CHECK_EQ(fart_mac_tlv_find(r.frame + FART_HELLO_HDR_LEN,
                               r.len - FART_HELLO_HDR_LEN, FART_TLV_CALLSIGN,
                               &v, &vl), 0);
    CHECK(vl == 7 && memcmp(v, "N0ABC/P", 7) == 0);
    fart_mac_destroy(r.m);

    /* an identification interval over 10 minutes is clamped */
    c.hello_interval_ms = 3600000;
    rig_init(&r, &c);
    CHECK(step_until_tx(&r, 1, 1100));
    CHECK_EQ(fart_mac_tlv_find(r.frame + FART_HELLO_HDR_LEN,
                               r.len - FART_HELLO_HDR_LEN, FART_TLV_HELLO_INT,
                               &v, &vl), 0);
    CHECK_EQ(fart_get16(v), 6000); /* 600 s in units of 100 ms */
    fart_mac_destroy(r.m);
}

static void test_identification_start_and_end(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;
    uint8_t pl[30] = { 0 };
    const uint8_t *v;
    size_t vl;

    c.flags = 0;
    c.callsign = "N1CALL-4";
    rig_init(&r, &c);
    CHECK(fart_mac_idle(r.m));
    /* Data is queued at once: the HELLO still goes first. */
    step(&r, false);
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
    CHECK(!fart_mac_idle(r.m));
    CHECK(step_until_tx(&r, 2, 200));
    CHECK_EQ(r.tx_type[0], FART_FT_HELLO);
    CHECK_EQ(r.tx_type[1], FART_FT_DATA);
    CHECK(r.tx_time[0] <= 5 * B); /* as soon as the channel allows */
    fart_sample_t end = r.t1;
    while (r.on_air)
        step(&r, false);
    inject_ack(&r, end + GAP + ACK_AIR);
    steps(&r, 50);
    CHECK(fart_mac_idle(r.m));

    /* Shutdown: queued data is dropped, three LEAVE frames (a LEAVE has
     * no ACK), then silence. */
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
    int ntx = r.ntx;
    CHECK_EQ(fart_mac_shutdown(r.m), 0);
    CHECK_EQ(fart_mac_shutdown(r.m), -1);
    CHECK(!fart_mac_idle(r.m));
    CHECK_EQ(fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl)), -1);
    int n = 0;
    while (!fart_mac_idle(r.m) && n++ < 200)
        step(&r, false);
    CHECK(fart_mac_idle(r.m));
    CHECK(n < 300); /* bounded: 3 x (DIFS + backoff + airtime) */
    CHECK_EQ(r.ntx, ntx + 3);
    for (int i = ntx; i < ntx + 3; i++)
        CHECK_EQ(r.tx_type[i], FART_FT_LEAVE);
    /* each copy after DIFS and its own backoff */
    CHECK(r.tx_time[ntx + 1] >= r.tx_time[ntx] + DIFS);
    CHECK(r.tx_time[ntx + 2] >= r.tx_time[ntx + 1] + DIFS);
    CHECK_EQ(r.frame[0], FART_FT_LEAVE);
    CHECK_EQ(fart_get16(r.frame + 4), FART_ADDR_BROADCAST);
    CHECK_EQ(fart_mac_tlv_find(r.frame + FART_HELLO_HDR_LEN,
                               r.len - FART_HELLO_HDR_LEN, FART_TLV_CALLSIGN,
                               &v, &vl), 0);
    CHECK(vl == 8 && memcmp(v, "N1CALL-4", 8) == 0);
    /* silent for ever: no HELLO, no ACK */
    inject_data(&r, PEER, ME, 1, 0, 0, 0, pl, sizeof(pl), r.now + 10);
    steps(&r, 30000);
    CHECK_EQ(r.ntx, ntx + 3);
    fart_mac_destroy(r.m);

    /* Shutdown in the middle of an exchange: still three LEAVEs, bounded. */
    rig_init(&r, &c);
    step(&r, false);
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
    CHECK(step_until_tx(&r, 2, 200)); /* HELLO, DATA; no ACK will come */
    fart_mac_shutdown(r.m);
    n = 0;
    while (!fart_mac_idle(r.m) && n++ < 500)
        step(&r, false);
    CHECK(fart_mac_idle(r.m));
    CHECK_EQ(r.ntx, 5);
    CHECK_EQ(r.frame[0], FART_FT_LEAVE);
    fart_mac_destroy(r.m);

    /* A LEAVE from a neighbour removes it from the table. */
    rig_init(&r, &c);
    steps(&r, 5);
    uint8_t buf[64];
    struct fart_frame_hdr h = hdr(FART_FT_HELLO, 7, FART_ADDR_BROADCAST, 0);
    size_t len = fart_frame_build_hello(buf, sizeof(buf), &h, 0x77);
    fart_tlv_put(buf, sizeof(buf), &len, FART_TLV_CALLSIGN,
                 (const uint8_t *)"TEST7", 5);
    fart_mac_rx(r.m, buf, len, r.now + 10, 0, 0);
    CHECK_EQ(fart_mac_get_neighbours(r.m, NULL, 0), 1);
    buf[0] = FART_FT_LEAVE;
    fart_mac_rx(r.m, buf, len, r.now + 50, 0, 0);
    CHECK_EQ(fart_mac_get_neighbours(r.m, NULL, 0), 0);
    CHECK_EQ(r.nlost, 1);
    fart_mac_destroy(r.m);
}


/* A new PHY at run time (fart_mac_set_phy): only while the MAC is quiet;
 * the MSDU that waits for the channel goes back to its queue and leaves
 * with the new PHY; the timing follows the new airtime. */
static void test_set_phy(void)
{
    struct fart_mac_config c = base_cfg();
    struct fart_mac_phy p = { .max_mpdu = 1600, .block_samples = B };
    struct fart_mac_timing t;
    struct rig r;
    uint8_t pl[100];
    fart_sample_t end;

    air_mult = 1;
    rig_init(&r, &c);
    steps(&r, 10);
    make_msdu(pl, 0, sizeof(pl));
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
    step(&r, false);
    CHECK_EQ(r.ntx, 1);
    /* on air, then waiting for the ACK: not quiet */
    CHECK(!fart_mac_quiet(r.m));
    errno = 0;
    CHECK_EQ(fart_mac_set_phy(r.m, &p), -1);
    CHECK_EQ(errno, EBUSY);
    end = r.t1;
    while (r.on_air)
        step(&r, false);
    CHECK(!fart_mac_quiet(r.m));
    inject_ack(&r, end + GAP + ACK_AIR);
    CHECK(fart_mac_quiet(r.m));
    CHECK_EQ(stats(&r).msdu_sent, 1);

    /* an MSDU in the backoff of a busy channel */
    make_msdu(pl, 1, sizeof(pl));
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
    for (int i = 0; i < 5; i++)
        step(&r, true);
    CHECK_EQ(r.ntx, 1);
    CHECK(fart_mac_quiet(r.m));
    CHECK_EQ(fart_mac_queue_len(r.m), 1);
    /* too small for the largest MSDU */
    p.max_mpdu = 20;
    errno = 0;
    CHECK_EQ(fart_mac_set_phy(r.m, &p), -1);
    CHECK_EQ(errno, EINVAL);
    /* a PHY with twice the airtime and a receive latency */
    size_t msdu_max = fart_mac_max_msdu(r.m);
    air_mult = 2;
    p.max_mpdu = 1600;
    p.phy_rx_latency_us = 2000;
    CHECK_EQ(fart_mac_set_phy(r.m, &p), 0);
    CHECK_EQ(fart_mac_queue_len(r.m), 1);
    CHECK_EQ(fart_mac_get_timing(r.m, &t), 0);
    CHECK_EQ(t.ack_air, 2 * AIR(FART_ACK_LEN));
    CHECK_EQ(t.rx_latency, 200);
    CHECK_EQ(fart_mac_max_msdu(r.m), msdu_max);
    /* the MSDU leaves with the new PHY, as a first attempt */
    CHECK(step_until_tx(&r, 2, 200));
    CHECK_EQ(r.frame[1] & FART_FF_RETRY, 0);
    CHECK_EQ(fart_get32(r.frame + FART_DATA_HDR_LEN), 1);
    CHECK_EQ(r.t1 - r.t0, 2 * AIR(FART_DATA_HDR_LEN + 100));
    end = r.t1;
    while (r.on_air)
        step(&r, false);
    inject_ack(&r, end + t.resp_gap + t.ack_air);
    CHECK_EQ(stats(&r).msdu_sent, 2);
    CHECK_EQ(stats(&r).tx_retry, 0);
    CHECK_EQ(stats(&r).msdu_dropped, 0);
    fart_mac_destroy(r.m);
    air_mult = 1;
}

int main(void)
{
    RUN(test_timing_derivation);
    RUN(test_block_learning);
    RUN(test_create_errors);
    RUN(test_immediate_access_and_ack);
    RUN(test_retry_limit);
    RUN(test_late_burst);
    RUN(test_backoff_freeze);
    RUN(test_difs_after_own_burst);
    RUN(test_rx_ack_and_dedup);
    RUN(test_filters);
    RUN(test_nav);
    RUN(test_eifs);
    RUN(test_rts_cts_responder);
    RUN(test_rts_cts_sender);
    RUN(test_hello_and_neighbours);
    RUN(test_address_conflict);
    RUN(test_queue_limits);
    RUN(test_tx_done_watchdog);
    RUN(test_fragment_sizes);
    RUN(test_fragmentation);
    RUN(test_fragmentation_with_loss);
    RUN(test_broadcast_fragments);
    RUN(test_msdu_counters);
    RUN(test_burst_limit);
    RUN(test_duty_cycle);
    RUN(test_reassembly_errors);
    RUN(test_reassembly_timeout_follows_lifetime);
    RUN(test_callsign_in_every_frame);
    RUN(test_tx_inhibit_and_auth_flag);
    RUN(test_config_check);
    RUN(test_identification_start_and_end);
    RUN(test_set_phy);
    TEST_END();
}
