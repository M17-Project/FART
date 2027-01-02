/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Traffic classes (FART_MAC_F_QOS) and the reverse direction grant
 * (FART_MAC_F_RDG): one MAC driven by hand, as in test_mac_agg.c.
 * Sample rate 100 kS/s, block 100 samples (1 ms), airtime 100 + 8 * len.
 */
#include <math.h>
#include <string.h>

#include "fart/mac.h"
#include "mac_frame.h"
#include "mac_qos.h"
#include "test_util.h"

#define RATE  100000u
#define B     100u
#define NET   0x4D17u
#define ME    1u
#define PEER  2u
#define THIRD 3u
#define AIR(len) (100u + 8u * (len))
#define LOG_MAX 512

struct txlog {
    uint8_t type, flags;
    fart_addr_t dst;
    uint32_t msdu;      /* DATA: first 4 bytes of the MSDU */
};

struct rig {
    fart_mac_t *m;
    fart_sample_t now;
    bool on_air, busy;
    fart_sample_t t1;
    uint8_t frame[2048];
    size_t len;
    int ntx;
    struct txlog log[LOG_MAX];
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
    if (r->ntx < LOG_MAX) {
        struct txlog *l = &r->log[r->ntx];
        l->type = mpdu[0] & 0x1F;
        l->flags = mpdu[1];
        l->dst = fart_get16(mpdu + 4);
        l->msdu = l->type == FART_FT_DATA && len >= FART_DATA_HDR_LEN + 4
                      ? fart_get32(mpdu + FART_DATA_HDR_LEN) : 0;
    }
    r->ntx++;
    return 0;
}

static void cb_deliver(void *u, fart_addr_t src, uint8_t pt,
                       const uint8_t *msdu, size_t len)
{
    (void)u, (void)src, (void)pt, (void)msdu, (void)len;
}

static const struct fart_mac_ops ops = {
    .airtime = cb_airtime, .transmit = cb_transmit, .deliver = cb_deliver,
};

static struct fart_mac_config base_cfg(uint32_t flags)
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
    c.flags = FART_MAC_F_NO_HELLO | FART_MAC_F_AGG_ALL | flags;
    c.agg_max_frames = 16;
    c.agg_max_airtime_us = 1000000;
    return c;
}

static void rig_init(struct rig *r, const struct fart_mac_config *c)
{
    memset(r, 0, sizeof(*r));
    r->m = fart_mac_create(c, &ops, r);
    CHECK(r->m != NULL);
}

static void step(struct rig *r)
{
    r->now += B;
    if (r->on_air && r->t1 <= r->now) {
        r->on_air = false;
        fart_mac_tx_done(r->m, r->now);
    }
    fart_mac_tick(r->m, r->now, r->busy, 0.0f);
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

static void finish_burst(struct rig *r)
{
    while (r->on_air)
        step(r);
}

/* Step until a frame that asks for the BLOCK_ACK has been sent and has
 * ended. Returns the number of frames sent. */
static int run_to_ba_req(struct rig *r, int max)
{
    int before = r->ntx;

    for (int i = 0; i < max; i++) {
        if (r->ntx > before && r->ntx <= LOG_MAX &&
            (r->log[r->ntx - 1].flags & FART_FF_BA_REQ) && !r->on_air)
            break;
        step(r);
    }
    return r->ntx - before;
}

static struct fart_mac_stats stats(struct rig *r)
{
    struct fart_mac_stats s;

    fart_mac_get_stats(r->m, &s);
    return s;
}

static struct fart_frame_hdr hdr(uint8_t type, fart_addr_t src,
                                 fart_addr_t dst)
{
    struct fart_frame_hdr h = {
        .version = FART_MAC_VERSION, .type = type, .network_id = NET,
        .dst = dst, .src = src,
    };
    return h;
}

static int send(struct rig *r, fart_addr_t dst, uint32_t id, size_t len,
                unsigned cls)
{
    uint8_t pl[1600];

    memset(pl, 0x5A, len);
    fart_put32(pl, id);
    return fart_mac_send_class(r->m, dst, FART_PT_TEST, pl, len, cls);
}

static void inject_ba(struct rig *r, fart_addr_t src, uint16_t ssn)
{
    struct fart_frame_hdr h = hdr(FART_FT_BLOCK_ACK, src, ME);
    uint8_t buf[32];
    size_t n = fart_frame_build_ba(buf, sizeof(buf), &h, ssn, 20,
                                   FART_BER_UNKNOWN, 0);

    fart_mac_rx(r->m, buf, n, r->now, -40.0f, 20.0f);
}

/* An aggregate of one MPDU from PEER that asks for the BLOCK_ACK. */
static void inject_agg(struct rig *r, uint16_t seq, uint8_t flags)
{
    struct fart_frame_hdr h = hdr(FART_FT_DATA, PEER, ME);
    uint8_t buf[256], pl[40] = { 0 };

    h.flags = (uint8_t)(FART_FF_AGG | FART_FF_BA_REQ | flags);
    size_t n = fart_frame_build_data(buf, sizeof(buf), &h,
                                     fart_seqctl(seq, 0), FART_PT_TEST, pl,
                                     sizeof(pl));
    fart_mac_rx(r->m, buf, n, r->now, -40.0f, 20.0f);
}

/* The first access to `dst`, with no MSDU queued for it: one MSDU of
 * the control class alone, with its own ACK, which starts the window of
 * the receiver. Returns the next sequence number. */
static uint16_t open_window(struct rig *r, fart_addr_t dst, int ntx)
{
    CHECK_EQ(send(r, dst, 999, 60, FART_MAC_CLASS_CONTROL), 0);
    CHECK(step_until_tx(r, ntx, 400));
    CHECK_EQ(r->frame[0] & 0x1F, FART_FT_DATA);
    CHECK_EQ(r->frame[1] & FART_FF_AGG, 0);
    CHECK_EQ(fart_get16(r->frame + 4), dst);
    uint16_t sc = fart_get16(r->frame + 10);
    finish_burst(r);
    struct fart_frame_hdr h = hdr(FART_FT_ACK, dst, ME);
    uint8_t buf[16];
    size_t n = fart_frame_build_ack(buf, sizeof(buf), &h, sc, 20);
    fart_mac_rx(r->m, buf, n, r->now, -40.0f, 20.0f);
    return (uint16_t)(fart_seqctl_seq(sc) + 1u);
}

/* ------------------------------------------------------------ classes */

static void run_order(uint32_t flags, const uint32_t *want, int nwant)
{
    struct fart_mac_config c = base_cfg(flags);
    struct rig r;

    rig_init(&r, &c);
    steps(&r, 10);
    uint16_t s0 = open_window(&r, PEER, 1);
    CHECK_EQ(send(&r, PEER, 1, 100, FART_MAC_CLASS_BULK), 0);
    CHECK_EQ(send(&r, PEER, 2, 100, FART_MAC_CLASS_BEST_EFFORT), 0);
    CHECK_EQ(send(&r, PEER, 3, 100, FART_MAC_CLASS_BULK), 0);
    CHECK_EQ(send(&r, PEER, 4, 100, FART_MAC_CLASS_INTERACTIVE), 0);
    CHECK_EQ(send(&r, PEER, 5, 100, FART_MAC_CLASS_BEST_EFFORT), 0);
    CHECK(step_until_tx(&r, 1 + nwant, 400));
    for (int i = 0; i < nwant; i++) {
        CHECK_EQ(r.log[1 + i].type, FART_FT_DATA);
        CHECK_EQ(r.log[1 + i].msdu, want[i]);
    }
    finish_burst(&r);
    inject_ba(&r, PEER, (uint16_t)(s0 + nwant));
    CHECK_EQ(stats(&r).msdu_delivered, 6);
    fart_mac_destroy(r.m);
}

static void test_class_order(void)
{
    static const uint32_t fifo[] = { 1, 2, 3, 4, 5 };
    static const uint32_t prio[] = { 4, 2, 5, 1, 3 };

    run_order(0, fifo, 5);              /* without QoS: one FIFO */
    run_order(FART_MAC_F_QOS, prio, 5); /* by class, FIFO in a class */
}

static void test_class_counters(void)
{
    struct fart_mac_config c = base_cfg(FART_MAC_F_QOS);
    struct rig r;

    rig_init(&r, &c);
    steps(&r, 2);
    send(&r, PEER, 1, 50, FART_MAC_CLASS_CONTROL);
    send(&r, PEER, 2, 50, FART_MAC_CLASS_BULK);
    send(&r, PEER, 3, 50, 77); /* out of range: best effort */
    CHECK_EQ(stats(&r).qos_queued[FART_MAC_CLASS_CONTROL], 1);
    CHECK_EQ(stats(&r).qos_queued[FART_MAC_CLASS_BULK], 1);
    CHECK_EQ(stats(&r).qos_queued[FART_MAC_CLASS_BEST_EFFORT], 1);
    fart_mac_destroy(r.m);

    /* without the flag every MSDU is best effort */
    c = base_cfg(0);
    rig_init(&r, &c);
    send(&r, PEER, 1, 50, FART_MAC_CLASS_INTERACTIVE);
    CHECK_EQ(stats(&r).qos_queued[FART_MAC_CLASS_BEST_EFFORT], 1);
    CHECK_EQ(stats(&r).qos_queued[FART_MAC_CLASS_INTERACTIVE], 0);
    fart_mac_destroy(r.m);
}

static void test_pushout(void)
{
    struct fart_mac_config c = base_cfg(FART_MAC_F_QOS);
    struct rig r;

    c.queue_limit = 4;
    rig_init(&r, &c);
    steps(&r, 2);
    uint16_t s0 = open_window(&r, PEER, 1);
    r.busy = true; /* nothing leaves the queue */
    for (uint32_t i = 1; i <= 3; i++)
        CHECK_EQ(send(&r, PEER, i, 100, FART_MAC_CLASS_BULK), 0);
    CHECK_EQ(send(&r, THIRD, 4, 100, FART_MAC_CLASS_BEST_EFFORT), 0);
    /* full: a bulk MSDU is refused, an interactive one pushes out the
     * newest bulk MSDU, a best effort one the next */
    CHECK_EQ(send(&r, PEER, 5, 100, FART_MAC_CLASS_BULK), -1);
    CHECK_EQ(send(&r, PEER, 6, 100, FART_MAC_CLASS_INTERACTIVE), 0);
    CHECK_EQ(send(&r, PEER, 7, 100, FART_MAC_CLASS_BEST_EFFORT), 0);
    CHECK_EQ(stats(&r).qos_pushout, 2);
    CHECK_EQ(stats(&r).queue_full, 1);
    CHECK_EQ(fart_mac_queue_len(r.m), 4);
    /* only best effort and higher left now, besides bulk 1 */
    CHECK_EQ(send(&r, PEER, 8, 100, FART_MAC_CLASS_BEST_EFFORT), 0);
    CHECK_EQ(send(&r, PEER, 9, 100, FART_MAC_CLASS_BEST_EFFORT), -1);
    CHECK_EQ(stats(&r).qos_pushout, 3);

    r.busy = false;
    CHECK(step_until_tx(&r, 4, 400));
    CHECK_EQ(r.log[1].msdu, 6);
    CHECK_EQ(r.log[2].msdu, 7);
    CHECK_EQ(r.log[3].msdu, 8);
    finish_burst(&r);
    inject_ba(&r, PEER, (uint16_t)(s0 + 3));
    fart_mac_destroy(r.m);
}

static void test_codel(void)
{
    struct mac_qos_codel cd;
    const uint64_t TG = 100, IV = 1000;
    uint64_t t = 0;

    memset(&cd, 0, sizeof(cd));
    /* below the target, or the last packet: never */
    CHECK(!mac_qos_codel(&cd, t += 10, 50, true, TG, IV));
    CHECK(!mac_qos_codel(&cd, t += 10, 5000, false, TG, IV));
    /* above the target: the first drop after one interval */
    CHECK(!mac_qos_codel(&cd, t = 100, 200, true, TG, IV));
    CHECK(!mac_qos_codel(&cd, t = 1099, 200, true, TG, IV));
    CHECK(mac_qos_codel(&cd, t = 1100, 200, true, TG, IV));
    CHECK(cd.dropping);
    /* the next drops come after IV / sqrt(count) */
    CHECK(!mac_qos_codel(&cd, t = 2099, 200, true, TG, IV));
    CHECK(mac_qos_codel(&cd, t = 2100, 200, true, TG, IV));
    uint64_t next = 2100 + (uint64_t)(IV / sqrt(2.0));
    CHECK(!mac_qos_codel(&cd, next - 1, 200, true, TG, IV));
    CHECK(mac_qos_codel(&cd, next, 200, true, TG, IV));
    CHECK_EQ(cd.count, 3);
    /* below the target: the dropping state ends */
    CHECK(!mac_qos_codel(&cd, next + 1, 50, true, TG, IV));
    CHECK(!cd.dropping);

    /* the share of the airtime */
    struct mac_qos_share s = { 0 };
    for (uint64_t k = 0; k < 2000; k++)
        mac_qos_share_add(&s, k * 10, 5.0, 1000.0);   /* 50 % */
    double f = mac_qos_share_get(&s, 20000, 1000.0);
    CHECK(f > 0.45 && f < 0.55);
    CHECK(mac_qos_share_get(&s, 30000, 1000.0) < 0.01);
}

/* CoDel in the MAC: a standing queue of best effort MSDUs loses some,
 * interactive MSDUs are never dropped. */
static void test_aqm_in_mac(void)
{
    struct fart_mac_config c = base_cfg(FART_MAC_F_QOS);
    struct rig r;
    uint32_t id = 0;

    c.qos_target_ms = 20;
    c.qos_interval_ms = 80;
    c.queue_limit = 64;
    c.agg_max_frames = 2;
    c.agg_max_airtime_us = 80000; /* two MPDUs of 400 B (33 ms each) */
    rig_init(&r, &c);
    steps(&r, 2);
    uint16_t ssn = open_window(&r, PEER, 1);
    for (int i = 0; i < 20; i++)
        send(&r, PEER, ++id, 400, FART_MAC_CLASS_BEST_EFFORT);
    for (int round = 0; round < 40; round++) {
        int sent = run_to_ba_req(&r, 4000);
        if (!sent)
            break;
        ssn = (uint16_t)(ssn + sent);
        inject_ba(&r, PEER, ssn);
        /* the queue is fed: two new MSDUs per aggregate of two */
        send(&r, PEER, ++id, 400, FART_MAC_CLASS_BEST_EFFORT);
        send(&r, PEER, ++id, 400, FART_MAC_CLASS_BEST_EFFORT);
        if (round % 5 == 0)
            send(&r, PEER, ++id, 400, FART_MAC_CLASS_INTERACTIVE);
    }
    struct fart_mac_stats s = stats(&r);
    CHECK(s.qos_aqm_drop > 0);
    CHECK_EQ(s.msdu_dropped, s.qos_aqm_drop);
    fart_mac_destroy(r.m);
}

/* Callback `replaces`: the first byte of the number of an MSDU is
 * its flow, and a higher number makes a lower one useless. An odd one is
 * never replaced. */
static bool cb_replaces(void *u, uint8_t pt, const uint8_t *msdu, size_t len,
                        const uint8_t *old, size_t old_len, bool *flow)
{
    struct rig *r = u;
    uint32_t a = fart_get32(msdu), b = fart_get32(old);

    CHECK(r->m != NULL);
    CHECK_EQ(pt, FART_PT_TEST);
    CHECK(len >= 4 && old_len >= 4);
    *flow = a >> 24 == b >> 24;
    return *flow && a > b && !(b & 1u);
}

static void test_replaces(void)
{
    struct fart_mac_config c = base_cfg(FART_MAC_F_QOS);
    const unsigned be = FART_MAC_CLASS_BEST_EFFORT;
    const uint32_t F1 = 1u << 24, F2 = 2u << 24;
    /* what is left of the queue below, in this order */
    const uint32_t want[] = { F1 + 8, F2 + 3, F1 + 10, F2 + 4, F1 + 12 };
    struct fart_mac_ops o = ops;
    struct rig r;

    o.replaces = cb_replaces;
    memset(&r, 0, sizeof(r));
    r.m = fart_mac_create(&c, &o, &r);
    CHECK(r.m != NULL);
    open_window(&r, PEER, 1);
    r.busy = true;
    steps(&r, 5);
    CHECK_EQ(send(&r, PEER, F1 + 2, 60, be), 0);
    CHECK_EQ(send(&r, PEER, F2 + 3, 60, be), 0);
    CHECK_EQ(fart_mac_queue_len(r.m), 2);
    CHECK_EQ(send(&r, PEER, F1 + 8, 60, be), 0); /* in place of F1 + 2 */
    CHECK_EQ(fart_mac_queue_len(r.m), 2);
    CHECK_EQ(stats(&r).qos_replaced, 1);
    /* another length, then one for the last of its flow only */
    CHECK_EQ(send(&r, PEER, F1 + 10, 61, be), 0);
    CHECK_EQ(send(&r, PEER, F2 + 4, 60, be), 0); /* F2 + 3 is odd */
    size_t n = fart_mac_queue_len(r.m);
    CHECK_EQ(send(&r, PEER, F1 + 12, 60, be), 0);  /* F1 + 10 is longer */
    CHECK_EQ(fart_mac_queue_len(r.m), n + 1);
    CHECK_EQ(send(&r, THIRD, F1 + 14, 60, be), 0); /* another station */
    CHECK_EQ(fart_mac_queue_len(r.m), n + 2);
    CHECK_EQ(stats(&r).qos_replaced, 1);
    CHECK_EQ(send(&r, THIRD, F1 + 16, 60, be), 0);
    CHECK_EQ(fart_mac_queue_len(r.m), n + 2);
    CHECK_EQ(stats(&r).qos_replaced, 2);
    /* on air in the order of the queue */
    int k0 = r.ntx;
    size_t k = 0;
    r.busy = false;
    run_to_ba_req(&r, 4000);
    for (int i = k0; i < r.ntx && k < 5; i++)
        if (r.log[i].type == FART_FT_DATA && r.log[i].msdu == want[k])
            k++;
    CHECK_EQ(k, 5);
    /* they wait for the BLOCK_ACK now and may have to go out again */
    n = fart_mac_queue_len(r.m);
    CHECK_EQ(send(&r, PEER, F1 + 18, 60, be), 0);
    CHECK_EQ(fart_mac_queue_len(r.m), n + 1);
    CHECK_EQ(stats(&r).qos_replaced, 2);
    fart_mac_destroy(r.m);
}

/* A bulk job that waits for the medium gives way to interactive. */
static void test_preempt(void)
{
    struct fart_mac_config c = base_cfg(FART_MAC_F_QOS);
    struct rig r;

    rig_init(&r, &c);
    steps(&r, 2);
    r.busy = true;
    send(&r, PEER, 1, 100, FART_MAC_CLASS_BULK);
    steps(&r, 3); /* the job for PEER waits */
    send(&r, THIRD, 2, 100, FART_MAC_CLASS_INTERACTIVE);
    CHECK_EQ(stats(&r).qos_preempt, 1);
    r.busy = false;
    CHECK(step_until_tx(&r, 1, 300));
    CHECK_EQ(r.log[0].dst, THIRD);
    fart_mac_destroy(r.m);
}

/* Short aggregates while interactive MSDUs come; one lower MSDU always
 * fits. */
static void test_agg_cap(void)
{
    for (int qos = 0; qos < 2; qos++) {
        struct fart_mac_config c = base_cfg(qos ? FART_MAC_F_QOS : 0);
        struct rig r;

        c.qos_agg_cap_ms = 5;     /* below one MPDU of 100 B (9.04 ms) */
        rig_init(&r, &c);
        steps(&r, 2);
        uint16_t s0 = open_window(&r, PEER, 1);
        send(&r, PEER, 1, 40, FART_MAC_CLASS_INTERACTIVE);
        for (uint32_t i = 2; i <= 9; i++)
            send(&r, PEER, i, 100, FART_MAC_CLASS_BEST_EFFORT);
        int sent = run_to_ba_req(&r, 2000);
        CHECK_EQ(sent, qos ? 2 : 9);
        inject_ba(&r, PEER, (uint16_t)(s0 + sent));
        fart_mac_destroy(r.m);
    }
}

static void heard_exchange(struct rig *r, fart_addr_t init, fart_addr_t peer);

/* The MAC reports when the interactive class takes more than half of
 * the airtime, but it keeps the class of every MSDU: the caller moves
 * whole flows (fart/qos.h), so that no MSDU overtakes an earlier one of
 * its flow. */
static void test_share_cap(void)
{
    struct fart_mac_config c = base_cfg(FART_MAC_F_QOS);
    struct fart_mac_qos_info qi;
    struct rig r;
    uint32_t id = 0;
    bool over = false;

    c.queue_limit = 64;
    rig_init(&r, &c);
    steps(&r, 2);
    fart_mac_qos_get(r.m, &qi);
    CHECK(qi.inter_share <= qi.share_max);
    CHECK(fabs(qi.share_max - 0.5) < 1e-9);
    uint16_t ssn = open_window(&r, PEER, 1);
    send(&r, PEER, ++id, 1000, FART_MAC_CLASS_INTERACTIVE);
    for (int round = 0; round < 60; round++) {
        CHECK_EQ(run_to_ba_req(&r, 4000), 1);
        ssn = (uint16_t)(ssn + 1);
        inject_ba(&r, PEER, ssn);
        fart_mac_qos_get(r.m, &qi);
        over |= qi.inter_share > qi.share_max;
        /* nothing else waits, and PEER only answers */
        CHECK(!qi.contended);
        CHECK(qi.tx_share >= qi.inter_share);
        send(&r, PEER, ++id, 1000, FART_MAC_CLASS_INTERACTIVE);
    }
    CHECK(over);
    CHECK_EQ(stats(&r).qos_queued[FART_MAC_CLASS_INTERACTIVE], id);
    CHECK_EQ(stats(&r).qos_queued[FART_MAC_CLASS_BEST_EFFORT], 0);
    fart_mac_destroy(r.m);

    /* without traffic classes never */
    c = base_cfg(0);
    rig_init(&r, &c);
    fart_mac_qos_get(r.m, &qi);
    CHECK(qi.inter_share == 0.0 && qi.share_max == 0.0 && !qi.contended);
    fart_mac_destroy(r.m);
}

/* Contention: an MSDU of a lower class that waits longer than the CoDel
 * target, or another station that starts exchanges. The numbers of the
 * MSDUs tell when the last lower one has left. */
static void test_contention(void)
{
    struct fart_mac_config c = base_cfg(FART_MAC_F_QOS);
    struct fart_mac_qos_info qi;
    struct rig r;

    c.access_active_ms = 100;
    rig_init(&r, &c);
    steps(&r, 2);
    fart_mac_qos_get(r.m, &qi);
    CHECK(!qi.contended);
    CHECK_EQ(qi.next, 0);
    CHECK_EQ(qi.lower_first, 0);
    uint16_t s0 = open_window(&r, PEER, 1);

    /* a best effort MSDU while the medium is busy */
    r.busy = true;
    CHECK_EQ(send(&r, PEER, 1, 100, FART_MAC_CLASS_BEST_EFFORT), 0);
    CHECK_EQ(send(&r, PEER, 2, 100, FART_MAC_CLASS_INTERACTIVE), 0);
    fart_mac_qos_get(r.m, &qi);
    CHECK(!qi.contended);
    CHECK_EQ(qi.next, 3);
    CHECK_EQ(qi.lower_first, 1);
    steps(&r, 1000);
    fart_mac_qos_get(r.m, &qi);
    CHECK(qi.contended);
    r.busy = false;
    CHECK_EQ(run_to_ba_req(&r, 2000), 2);
    inject_ba(&r, PEER, (uint16_t)(s0 + 2));
    CHECK_EQ(fart_mac_queue_len(r.m), 0);
    fart_mac_qos_get(r.m, &qi);
    CHECK(!qi.contended);
    CHECK_EQ(qi.lower_first, qi.next);

    /* THIRD starts an exchange: other traffic on the medium */
    heard_exchange(&r, THIRD, PEER);
    fart_mac_qos_get(r.m, &qi);
    CHECK(qi.contended);
    steps(&r, 2000);  /* more than ten access_active_ms */
    fart_mac_qos_get(r.m, &qi);
    CHECK(!qi.contended);
    fart_mac_destroy(r.m);

    /* A queue full of interactive MSDUs refuses a best effort one, which
     * then never waits in the queue: that is contention too, for the
     * time constant of the share. */
    c = base_cfg(FART_MAC_F_QOS);
    c.queue_limit = 4;
    rig_init(&r, &c);
    steps(&r, 2);
    r.busy = true;
    for (uint32_t i = 1; i <= 4; i++)
        CHECK_EQ(send(&r, PEER, i, 100, FART_MAC_CLASS_INTERACTIVE), 0);
    fart_mac_qos_get(r.m, &qi);
    CHECK(!qi.contended);
    CHECK(send(&r, PEER, 5, 100, FART_MAC_CLASS_BEST_EFFORT) < 0);
    fart_mac_qos_get(r.m, &qi);
    CHECK(qi.contended);
    CHECK_EQ(qi.lower_first, qi.next);
    steps(&r, 2100);
    fart_mac_qos_get(r.m, &qi);
    CHECK(!qi.contended);
    fart_mac_destroy(r.m);
}

/* ---------------------------------------------- reverse direction grant */

/* An exchange that ME hears: `init` sends DATA, `peer` answers with
 * ACK. Only `init` is active for the access order then. */
static void heard_exchange(struct rig *r, fart_addr_t init, fart_addr_t peer)
{
    struct fart_frame_hdr h = hdr(FART_FT_DATA, init, peer);
    uint8_t buf[64], pl[8] = { 0 };
    size_t n = fart_frame_build_data(buf, sizeof(buf), &h, fart_seqctl(5, 0),
                                     FART_PT_TEST, pl, sizeof(pl));

    fart_mac_rx(r->m, buf, n, r->now, -40.0f, 20.0f);
    h = hdr(FART_FT_ACK, peer, init);
    n = fart_frame_build_ack(buf, sizeof(buf), &h, fart_seqctl(5, 0), 20);
    fart_mac_rx(r->m, buf, n, r->now, -40.0f, 20.0f);
}

/* An exchange of ME with THIRD: an aggregate, answered with BLOCK_ACK.
 * THIRD only answers. */
static void own_exchange(struct rig *r)
{
    uint16_t s = open_window(r, THIRD, r->ntx + 1);
    send(r, THIRD, 9, 60, FART_MAC_CLASS_BEST_EFFORT);
    run_to_ba_req(r, 300);
    inject_ba(r, THIRD, (uint16_t)(s + 1));
    CHECK_EQ(fart_mac_queue_len(r->m), 0);
}

/* THIRD took part in an exchange only as the answering station. */
enum answer {
    ANSWER_NONE,
    ANSWER_HEARD, /* to PEER, right before the aggregate of PEER */
    ANSWER_OWN,   /* to ME, before the exchange of ME with PEER */
    ANSWER_OLD,   /* to PEER, rdg_answer_age_ms before that exchange */
};

static uint32_t rdg_chain_ms; /* of the next rdg_setup(); 0 = default */
static bool rdg_third;        /* THIRD is active in the next rdg_setup() */
static enum answer rdg_answer;    /* and this in the next rdg_setup() */
static uint32_t rdg_answer_age_ms;

/* ME opened its window to PEER; PEER sends an aggregate; ME has MSDUs
 * for PEER. Returns the rig with the BLOCK_ACK of ME on air. */
static void rdg_setup(struct rig *r, uint32_t flags, uint8_t agg_flags,
                      uint16_t *s0)
{
    struct fart_mac_config c = base_cfg(flags);

    c.rdg_chain_ms = rdg_chain_ms;
    rig_init(r, &c);
    steps(r, 2);
    if (rdg_answer == ANSWER_OWN)
        own_exchange(r);
    if (rdg_answer == ANSWER_OLD) {
        heard_exchange(r, PEER, THIRD);
        steps(r, (int)(rdg_answer_age_ms * (RATE / 1000u) / B));
    }
    int n0 = r->ntx;
    *s0 = open_window(r, PEER, n0 + 1);
    send(r, PEER, 1, 60, FART_MAC_CLASS_BEST_EFFORT);
    CHECK(step_until_tx(r, n0 + 2, 300));
    finish_burst(r);
    inject_ba(r, PEER, (uint16_t)(*s0 + 1));
    /* PEER sends: the medium is busy, our new MSDUs wait */
    r->busy = true;
    steps(r, 3);
    send(r, PEER, 2, 60, FART_MAC_CLASS_INTERACTIVE);
    send(r, PEER, 3, 60, FART_MAC_CLASS_BEST_EFFORT);
    steps(r, 3);
    r->busy = false;
    if (rdg_third)
        heard_exchange(r, THIRD, PEER);
    if (rdg_answer == ANSWER_HEARD)
        heard_exchange(r, PEER, THIRD);
    inject_agg(r, 100, agg_flags);
}

static void test_rdg(void)
{
    struct rig r;
    uint16_t s0;

    rdg_setup(&r, FART_MAC_F_QOS | FART_MAC_F_RDG, 0, &s0);
    CHECK(step_until_tx(&r, 3, 20));
    CHECK_EQ(r.log[2].type, FART_FT_BLOCK_ACK);
    finish_burst(&r);
    fart_sample_t ba_end = r.now;
    /* our aggregate follows in the next tick, without DIFS and backoff */
    CHECK(step_until_tx(&r, 4, 3));
    CHECK(r.now - ba_end <= B);
    CHECK_EQ(r.log[3].type, FART_FT_DATA);
    CHECK(r.log[3].flags & FART_FF_RDG);
    CHECK(r.log[3].flags & FART_FF_AGG);
    CHECK_EQ(r.log[3].msdu, 2);
    finish_burst(&r);
    CHECK(step_until_tx(&r, 5, 3));
    CHECK_EQ(r.log[4].msdu, 3);
    CHECK(r.log[4].flags & FART_FF_BA_REQ);
    CHECK(r.log[4].flags & FART_FF_RDG);
    finish_burst(&r);
    inject_ba(&r, PEER, (uint16_t)(s0 + 3));
    CHECK_EQ(stats(&r).rdg_tx, 1);
    CHECK_EQ(stats(&r).msdu_delivered, 4); /* with the one that opened the window */
    CHECK_EQ(fart_mac_queue_len(r.m), 0);
    fart_mac_destroy(r.m);
}

/* The aggregate of PEER came in a grant itself. */
static void test_rdg_chain(void)
{
    struct rig r;
    uint16_t s0;
    fart_sample_t ba_end;

    /* a link of two: ME grants the reverse direction to its peer, so
     * that the two stations take turns without a new channel access */
    rdg_setup(&r, FART_MAC_F_QOS | FART_MAC_F_RDG, FART_FF_RDG, &s0);
    CHECK(step_until_tx(&r, 3, 20));
    CHECK_EQ(r.log[2].type, FART_FT_BLOCK_ACK);
    finish_burst(&r);
    ba_end = r.now;
    CHECK(step_until_tx(&r, 4, 3));
    CHECK(r.now - ba_end <= B);
    CHECK(r.log[3].flags & FART_FF_RDG);
    CHECK_EQ(stats(&r).rdg_tx, 1);
    CHECK_EQ(stats(&r).rdg_rx, 1);
    fart_mac_destroy(r.m);

    /* the exchange is older than the limit: a normal access, after the
     * idle time that follows an exchange */
    rdg_chain_ms = 1;
    rdg_setup(&r, FART_MAC_F_QOS | FART_MAC_F_RDG, FART_FF_RDG, &s0);
    rdg_chain_ms = 0;
    CHECK(step_until_tx(&r, 3, 20));
    finish_burst(&r);
    ba_end = r.now;
    CHECK(step_until_tx(&r, 4, 2000));
    CHECK(r.now - ba_end > B);
    CHECK_EQ(r.log[3].flags & FART_FF_RDG, 0);
    CHECK_EQ(stats(&r).rdg_tx, 0);
    CHECK_EQ(stats(&r).rdg_rx, 1);
    fart_mac_destroy(r.m);

    /* a third station is active: it must get its slot, no chain */
    rdg_third = true;
    rdg_setup(&r, FART_MAC_F_QOS | FART_MAC_F_RDG, FART_FF_RDG, &s0);
    rdg_third = false;
    CHECK(step_until_tx(&r, 3, 20));
    finish_burst(&r);
    ba_end = r.now;
    CHECK(step_until_tx(&r, 4, 2000));
    CHECK(r.now - ba_end > B);
    CHECK_EQ(r.log[3].flags & FART_FF_RDG, 0);
    CHECK_EQ(stats(&r).rdg_tx, 0);
    fart_mac_destroy(r.m);

    /* the first grant of an exchange does not depend on the others */
    rdg_third = true;
    rdg_setup(&r, FART_MAC_F_QOS | FART_MAC_F_RDG, 0, &s0);
    rdg_third = false;
    CHECK(step_until_tx(&r, 3, 20));
    finish_burst(&r);
    CHECK(step_until_tx(&r, 4, 3));
    CHECK(r.log[3].flags & FART_FF_RDG);
    fart_mac_destroy(r.m);
}

/* Whether ME answers an aggregate of PEER that came in a grant with
 * another grant, after rdg_setup() with the current settings. */
static void rdg_chain_check(bool chain)
{
    struct rig r;
    uint16_t s0;
    fart_sample_t ba_end;
    int n;

    rdg_setup(&r, FART_MAC_F_QOS | FART_MAC_F_RDG, FART_FF_RDG, &s0);
    n = r.ntx;
    CHECK(step_until_tx(&r, n + 1, 20));
    CHECK_EQ(r.log[n].type, FART_FT_BLOCK_ACK);
    finish_burst(&r);
    ba_end = r.now;
    CHECK(step_until_tx(&r, n + 2, 2000));
    CHECK_EQ(r.log[n + 1].dst, PEER);
    if (chain) {
        CHECK(r.now - ba_end <= B);
        CHECK(r.log[n + 1].flags & FART_FF_RDG);
        CHECK_EQ(stats(&r).rdg_tx, 1);
    } else {
        CHECK(r.now - ba_end > B);
        CHECK_EQ(r.log[n + 1].flags & FART_FF_RDG, 0);
        CHECK_EQ(stats(&r).rdg_tx, 0);
    }
    fart_mac_destroy(r.m);
}

/* A third station that only answers, as the receiver of a TCP flow
 * does with its TCP ACKs in grants, never starts an exchange and is not
 * active for the access order. With the flows PEER->THIRD and ME->PEER
 * (or PEER->ME and ME->THIRD) a chain of grants between ME and PEER
 * would keep the medium from the station that serves THIRD. */
static void test_rdg_chain_answering(void)
{
    /* ME hears PEER send to THIRD: PEER is the station in the middle */
    rdg_answer = ANSWER_HEARD;
    rdg_chain_check(false);

    /* ME sent to THIRD itself: ME is the station in the middle */
    rdg_answer = ANSWER_OWN;
    rdg_chain_check(false);

    /* THIRD counts for two activity times (2 x 2000 ms by default) */
    rdg_answer = ANSWER_OLD;
    rdg_answer_age_ms = 3500;
    rdg_chain_check(false);

    /* then only two stations are left, and they chain again */
    rdg_answer_age_ms = 4000;
    rdg_chain_check(true);

    rdg_answer = ANSWER_NONE;
    rdg_answer_age_ms = 0;
}

static void test_rdg_not(void)
{
    struct rig r;
    uint16_t s0;
    fart_sample_t ba_end;

    /* without the flag: a normal access */
    rdg_setup(&r, FART_MAC_F_QOS, 0, &s0);
    CHECK(step_until_tx(&r, 3, 20));
    finish_burst(&r);
    ba_end = r.now;
    CHECK(step_until_tx(&r, 4, 2000));
    CHECK(r.now - ba_end > B);
    CHECK_EQ(r.log[3].flags & FART_FF_RDG, 0);
    CHECK_EQ(stats(&r).rdg_tx, 0);
    fart_mac_destroy(r.m);
}

/* The capability bit is in the HELLO. */
static void test_rdg_cap(void)
{
    struct fart_mac_config c = base_cfg(FART_MAC_F_RDG);
    struct rig r;

    c.flags &= ~FART_MAC_F_NO_HELLO;
    rig_init(&r, &c);
    CHECK(step_until_tx(&r, 1, 3000));
    CHECK_EQ(r.log[0].type, FART_FT_HELLO);
    bool found = false;
    for (size_t off = 14; off + 2 <= r.len; off += 2u + r.frame[off + 1])
        if (r.frame[off] == FART_TLV_CAPS && r.frame[off + 1] >= 4)
            found = (fart_get32(r.frame + off + 2) & FART_CAP_RDG) != 0;
    CHECK(found);
    fart_mac_destroy(r.m);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    RUN(test_class_order);
    RUN(test_class_counters);
    RUN(test_pushout);
    RUN(test_codel);
    RUN(test_aqm_in_mac);
    RUN(test_replaces);
    RUN(test_preempt);
    RUN(test_agg_cap);
    RUN(test_share_cap);
    RUN(test_contention);
    RUN(test_rdg);
    RUN(test_rdg_chain);
    RUN(test_rdg_chain_answering);
    RUN(test_rdg_not);
    RUN(test_rdg_cap);
    TEST_END();
}
