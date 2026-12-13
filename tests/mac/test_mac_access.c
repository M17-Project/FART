/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Channel access tests: the idle time after the last frame of an
 * exchange, the slots of the ordered access, the open slot, and whole
 * networks in the frame-level simulator.
 *
 * One MAC driven by hand. Sample rate 100 kS/s, block 100 samples
 * (1 ms), airtime 100 + 8 * len. Turnaround 2 ms, receiver latency
 * 3 ms, so that XIFS and DIFS differ.
 */
#include <math.h>
#include <string.h>

#include "fart/mac.h"
#include "mac_frame.h"
#include "macsim.h"
#include "test_util.h"

#define RATE  100000u
#define B     100u
#define NET   0x4D17u
#define ME    5u
#define PEER  2u          /* in front of ME in the order of the addresses */
#define THIRD 9u
#define AIR(len) (100u + 8u * (len))

/* Derived timing of this rig (see mac.c): */
#define SLOT  300u        /* T_B + T_ta */
#define DIFS  900u        /* SIFS 200 + T_rx 300 + T_B 100 + slot 300 */
#define XIFS  400u        /* max(T_rx + T_B, T_ta + 2 T_B) */

struct rig {
    fart_mac_t *m;
    fart_sample_t now;
    bool on_air;
    fart_sample_t t1;
    uint8_t frame[2048];
    int ntx;
    fart_sample_t tx_time[64];
    uint8_t tx_type[64];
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
    if (r->ntx < 64) {
        r->tx_time[r->ntx] = r->now;
        r->tx_type[r->ntx] = mpdu[0] & 0x1F;
    }
    r->ntx++;
    return 0;
}

static void cb_deliver(void *u, fart_addr_t src, uint8_t pt,
                       const uint8_t *msdu, size_t len)
{
    (void)u; (void)src; (void)pt; (void)msdu; (void)len;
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
    c.callsign = "TEST5";
    c.sample_rate = RATE;
    c.max_mpdu = 1600;
    c.seed = 42;
    c.block_samples = B;
    c.turnaround_us = 2000;
    c.phy_rx_latency_us = 3000;
    c.flags = FART_MAC_F_NO_HELLO;
    return c;
}

static void rig_init(struct rig *r, const struct fart_mac_config *c)
{
    memset(r, 0, sizeof(*r));
    r->m = fart_mac_create(c, &ops, r);
}

static void step(struct rig *r, bool busy)
{
    r->now += B;
    if (r->on_air && r->t1 <= r->now) {
        r->on_air = false;
        fart_mac_tx_done(r->m, r->now);
    }
    fart_mac_tick(r->m, r->now, busy, 0.0f);
}

static void steps(struct rig *r, int n)
{
    for (int i = 0; i < n; i++)
        step(r, false);
}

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

static void rx_data(struct rig *r, fart_addr_t src, fart_addr_t dst,
                    uint16_t seq, uint16_t dur, fart_sample_t end)
{
    struct fart_frame_hdr h = hdr(FART_FT_DATA, src, dst, dur);
    uint8_t buf[64], pl[8] = { 0 };
    size_t n = fart_frame_build_data(buf, sizeof(buf), &h,
                                     fart_seqctl(seq, 0), FART_PT_TEST, pl,
                                     sizeof(pl));

    fart_mac_rx(r->m, buf, n, end, -40.0f, 20.0f);
}

static void rx_ack(struct rig *r, fart_addr_t src, fart_addr_t dst,
                   uint16_t seq, fart_sample_t end)
{
    struct fart_frame_hdr h = hdr(FART_FT_ACK, src, dst, 0);
    uint8_t buf[16];
    size_t n = fart_frame_build_ack(buf, sizeof(buf), &h,
                                    fart_seqctl(seq, 0), 20);

    fart_mac_rx(r->m, buf, n, end, -40.0f, 20.0f);
}

/* The ACK for the frame that the MAC sent last. */
static void ack_own(struct rig *r, fart_sample_t end)
{
    struct fart_frame_hdr h = hdr(FART_FT_ACK, fart_get16(r->frame + 4), ME,
                                  0);
    uint8_t buf[16];
    size_t n = fart_frame_build_ack(buf, sizeof(buf), &h,
                                    fart_get16(r->frame + 10), 20);

    fart_mac_rx(r->m, buf, n, end, -40.0f, 20.0f);
}

/* The open slot is the first one after an exchange whose last frame
 * has this sequence number (the hash of the MAC, access_open 2). */
static bool open_first(uint16_t seq)
{
    return ((uint16_t)(seq * 40503u) >> 8) % 2 == 0;
}

/* An exchange of two other stations: a DATA frame of `src` with the
 * sequence number `seq` and its ACK. The carrier is busy while they are
 * on air, the frames come T_rx after their ends. Returns the end of the
 * ACK; the rig stands at the tick in which the ACK is decoded. */
static fart_sample_t other_exchange(struct rig *r, fart_addr_t src,
                                    fart_addr_t dst, uint16_t seq, bool ack)
{
    fart_sample_t d_end, a_end;

    for (int i = 0; i < 3; i++)
        step(r, true);
    d_end = r->now;
    steps(r, 3);
    /* the duration covers the gap and the ACK: 20 * 100 us = 2 ms */
    rx_data(r, src, dst, seq, 20, d_end);
    if (!ack)
        return d_end;
    for (int i = 0; i < 2; i++)
        step(r, true);
    a_end = r->now;
    steps(r, 3);
    rx_ack(r, dst, src, seq, a_end);
    return a_end;
}

/* Send one MSDU on the idle medium and take its ACK: the station is in
 * the order afterwards. Returns the end of the ACK. */
static fart_sample_t own_exchange(struct rig *r, int ntx)
{
    uint8_t pl[8] = { 0 };
    fart_sample_t end;

    fart_mac_send(r->m, PEER, FART_PT_TEST, pl, sizeof(pl));
    CHECK(step_until_tx(r, ntx, 400));
    while (r->on_air)
        step(r, false);
    steps(r, 2);
    end = r->now;
    steps(r, 3);
    ack_own(r, end);
    return end;
}

/* ------------------------------------------------------------------ */

static void test_timing(void)
{
    struct fart_mac_config c;
    struct fart_mac_timing t;

    memset(&c, 0, sizeof(c));
    c.sample_rate = 250000;
    /* virtual medium: the two idle times are the same */
    fart_mac_derive_timing(&c, 250, 1416, 1352, &t);
    CHECK_EQ(t.difs, 500);
    CHECK_EQ(t.xifs, 500);
    /* LinHT, 110 kHz profiles: block 1.024 ms, turnaround 3.5 ms, receiver
     * latency 5.12 ms */
    c.turnaround_us = 3500;
    c.phy_rx_latency_us = 5120;
    fart_mac_derive_timing(&c, 256, 485, 475, &t);
    CHECK_EQ(t.slot, 5 * 256);
    CHECK_EQ(t.difs, 15 * 256);
    CHECK_EQ(t.xifs, 6 * 256);
    /* the carrier sense of the LinHT needs the rest of the block in
     * which a burst arrives and one whole block */
    c.cca_latency_us = 2048;
    fart_mac_derive_timing(&c, 256, 485, 475, &t);
    CHECK_EQ(t.slot, 7 * 256);
    CHECK_EQ(t.difs, 17 * 256);
    CHECK_EQ(t.xifs, 8 * 256);
    c.cca_latency_us = 0;
    /* LinHT, profile 1: 62.5 kS/s, receiver latency 10 ms */
    c.sample_rate = 62500;
    c.phy_rx_latency_us = 10000;
    fart_mac_derive_timing(&c, 64, 978, 950, &t);
    CHECK_EQ(t.difs, 20 * 64);
    CHECK_EQ(t.xifs, 11 * 64);
    /* a long turnaround decides: T_ta + 2 T_B */
    c.sample_rate = 250000;
    c.turnaround_us = 8000;
    c.phy_rx_latency_us = 1000;
    fart_mac_derive_timing(&c, 250, 1416, 1352, &t);
    CHECK_EQ(t.xifs, 2500);
    CHECK(t.xifs <= t.difs);
}

/* A station that is not in the order, on an idle medium: at once. */
static void test_idle_at_once(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;
    uint8_t pl[8] = { 0 };

    rig_init(&r, &c);
    steps(&r, 20);
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
    step(&r, false);
    CHECK_EQ(r.ntx, 1);
    CHECK_EQ(stats(&r).access_turn, 0);
    fart_mac_destroy(r.m);
}

/* After a frame that asks for an answer the idle time is DIFS. After
 * the ACK that ends the exchange it is XIFS. The station is not in the
 * order: it takes the open slot after 0 to 3 of its turns. */
static void test_idle_time(void)
{
    uint8_t pl[8] = { 0 };

    for (int seed = 0; seed < 40; seed++) {
        struct fart_mac_config c = base_cfg();
        struct rig r;
        fart_sample_t end, wait;

        c.seed = 500 + (uint64_t)seed;
        /* no ACK: DIFS from the end of the reservation, then the open
         * slot is the first one of two (PEER is active) */
        rig_init(&r, &c);
        steps(&r, 5);
        fart_mac_send(r.m, THIRD, FART_PT_TEST, pl, sizeof(pl));
        r.ntx = 0;
        end = other_exchange(&r, PEER, THIRD, 7, false);
        /* the first frame went out on the idle medium before */
        CHECK(step_until_tx(&r, 1, 400));
        wait = r.tx_time[0] - (end + 20 * 10);
        CHECK(wait >= DIFS);
        fart_mac_destroy(r.m);

        /* with the ACK: XIFS. The sequence number 6 puts the open slot
         * behind the slot of PEER, 4 in front of it. */
        CHECK(open_first(4) && !open_first(6));
        for (uint16_t seq = 4; seq <= 6; seq += 2) {
            fart_sample_t first = open_first(seq) ? 0 : SLOT;

            rig_init(&r, &c);
            steps(&r, 5);
            for (int i = 0; i < 3; i++)
                step(&r, true);
            fart_mac_send(r.m, THIRD, FART_PT_TEST, pl, sizeof(pl));
            end = other_exchange(&r, PEER, THIRD, seq, true);
            CHECK_EQ(r.ntx, 0);
            CHECK(step_until_tx(&r, 1, 400));
            wait = r.tx_time[0] - end;
            CHECK(wait >= XIFS + first);
            CHECK(wait < DIFS + first + 3 * 2 * SLOT);
            /* in the first tick of an open slot, rounds of two slots */
            CHECK((wait - XIFS - first) % (2 * SLOT) < B);
            CHECK((wait - XIFS - first) / (2 * SLOT) <= 3);
            CHECK_EQ(stats(&r).access_xifs, 1);
            CHECK_EQ(stats(&r).access_turn, 0);
            fart_mac_destroy(r.m);
        }
    }
}

/* A PHY that is quick hands the last frame of an exchange to the MAC
 * in the tick of the block that holds its end, and the carrier sense
 * can still report the block behind that end (the transmitter of the
 * sender is keyed a little longer, the filters ring). That block
 * belongs to the frame: the idle time stays XIFS from the end of the
 * frame, as for the station that sent it. Carrier in later blocks is a
 * new burst, and DIFS counts from its end. */
static void test_tail_after_last_frame(void)
{
    uint8_t pl[8] = { 0 };

    CHECK(open_first(4) && !open_first(6));
    for (int tail = 0; tail <= 3; tail++) {
        for (uint16_t seq = 4; seq <= 6; seq += 2) {
            fart_sample_t first = open_first(seq) ? 0 : SLOT;
            struct fart_mac_config c = base_cfg();
            struct rig r;
            fart_sample_t end, wait;

            c.seed = 900 + (uint64_t)tail;
            rig_init(&r, &c);
            steps(&r, 5);
            for (int i = 0; i < 3; i++)
                step(&r, true);
            fart_mac_send(r.m, THIRD, FART_PT_TEST, pl, sizeof(pl));
            other_exchange(&r, PEER, THIRD, seq, false);
            step(&r, true);
            /* the ACK ends in the next block and comes at once */
            end = r.now + 70;
            rx_ack(&r, THIRD, PEER, seq, end);
            step(&r, true);
            for (int i = 0; i < tail; i++)
                step(&r, true);
            CHECK_EQ(r.ntx, 0);
            CHECK(step_until_tx(&r, 1, 400));
            if (tail <= 1) {
                wait = r.tx_time[0] - end;
                CHECK(wait >= XIFS + first);
                CHECK((wait - XIFS - first) % (2 * SLOT) < B);
                CHECK_EQ(stats(&r).access_xifs, 1);
            } else {
                wait = r.tx_time[0] - (end + 30 + (fart_sample_t)tail * B);
                CHECK(wait >= DIFS);
                CHECK_EQ(stats(&r).access_xifs, 0);
            }
            fart_mac_destroy(r.m);
        }
    }
}

/* The random access keeps DIFS after every frame. */
static void test_random_keeps_difs(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;
    uint8_t pl[8] = { 0 };
    fart_sample_t end;

    c.access = FART_MAC_ACCESS_RANDOM;
    rig_init(&r, &c);
    steps(&r, 5);
    for (int i = 0; i < 3; i++)
        step(&r, true);
    fart_mac_send(r.m, THIRD, FART_PT_TEST, pl, sizeof(pl));
    end = other_exchange(&r, PEER, THIRD, 7, true);
    CHECK(step_until_tx(&r, 1, 400));
    CHECK(r.tx_time[0] - end >= DIFS);
    CHECK_EQ(stats(&r).access_xifs, 0);
    fart_mac_destroy(r.m);
}

/* A station in the order: its own slot, no backoff. PEER (address 2)
 * and this station (5) are active. After an exchange of PEER this
 * station is the next; after its own exchange it is the last. */
static void test_own_slot(void)
{
    for (uint16_t seq = 4; seq <= 6; seq += 2) {
        struct fart_mac_config c = base_cfg();
        struct rig r;
        uint8_t pl[8] = { 0 };
        /* the open slot comes first after this last ACK, or it does not */
        fart_sample_t open = open_first(seq) ? SLOT : 0;
        fart_sample_t end, wait;

        rig_init(&r, &c);
        steps(&r, 20);
        own_exchange(&r, 1);
        /* PEER's exchange; a frame of this station waits meanwhile */
        for (int i = 0; i < 3; i++)
            step(&r, true);
        fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
        end = other_exchange(&r, PEER, THIRD, seq, true);
        CHECK_EQ(r.ntx, 1);
        CHECK(step_until_tx(&r, 2, 400));
        wait = r.tx_time[1] - end;
        /* the slot right behind PEER, in its first tick */
        CHECK(wait >= XIFS + open);
        CHECK(wait < XIFS + open + B);
        CHECK_EQ(stats(&r).access_turn, 1);
        CHECK_EQ(stats(&r).backoff_slots, 0);

        /* now this station was the last: PEER's slot comes first. The
         * sequence number of its own frame decides on the open slot. */
        while (r.on_air)
            step(&r, false);
        steps(&r, 2);
        end = r.now;
        steps(&r, 3);
        open = open_first(fart_seqctl_seq(fart_get16(r.frame + 10))) ? SLOT
                                                                     : 0;
        fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
        ack_own(&r, end);
        CHECK(step_until_tx(&r, 3, 400));
        wait = r.tx_time[2] - end;
        CHECK(wait >= XIFS + open + SLOT);
        CHECK(wait < XIFS + open + SLOT + B);
        CHECK_EQ(stats(&r).access_turn, 2);
        fart_mac_destroy(r.m);
    }
}

/* A frame that failed in the own slot goes there again, after 0 or 1
 * turns. After the second failure the repetitions take a random backoff
 * over all slots, and they are not counted as turns. */
static void test_failure_in_own_slot(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;
    uint8_t pl[8] = { 0 };

    rig_init(&r, &c);
    steps(&r, 20);
    own_exchange(&r, 1);
    for (int i = 0; i < 3; i++)
        step(&r, true);
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
    other_exchange(&r, PEER, THIRD, 7, true);
    CHECK(step_until_tx(&r, 2, 400));
    /* the first frame went in the open slot, this one in the own slot */
    CHECK_EQ(stats(&r).access_turn, 1);
    CHECK_EQ(stats(&r).access_backoff, 1);
    /* no ACK: the own slot again */
    CHECK(step_until_tx(&r, 3, 2000));
    CHECK_EQ(stats(&r).tx_retry, 1);
    CHECK_EQ(stats(&r).access_turn, 2);
    CHECK_EQ(stats(&r).access_backoff, 1);
    /* no ACK again: any slot */
    CHECK(step_until_tx(&r, 4, 2000));
    CHECK_EQ(stats(&r).tx_retry, 2);
    CHECK_EQ(stats(&r).access_turn, 2);
    CHECK_EQ(stats(&r).access_backoff, 2);
    while (r.on_air)
        step(&r, false);
    steps(&r, 2);
    ack_own(&r, r.now);
    CHECK_EQ(stats(&r).msdu_delivered, 2);
    /* the next frame that fails in the own slot goes to any slot at
     * once: the station that it does not hear is still there */
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
    CHECK(step_until_tx(&r, 5, 400));
    CHECK_EQ(stats(&r).access_turn, 3);
    CHECK(step_until_tx(&r, 6, 2000));
    CHECK_EQ(stats(&r).access_turn, 3);
    CHECK_EQ(stats(&r).access_backoff, 3);
    fart_mac_destroy(r.m);
}

/* A station leaves the order when it starts no exchange for the
 * activity time: then PEER has no slot any more and this station, which
 * is not active either, sends at once on the idle medium. */
static void test_activity_ends(void)
{
    struct fart_mac_config c = base_cfg();
    struct rig r;
    uint8_t pl[8] = { 0 };

    c.access_active_ms = 500;
    rig_init(&r, &c);
    steps(&r, 5);
    other_exchange(&r, PEER, THIRD, 7, true);
    steps(&r, 600);
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
    step(&r, false);
    CHECK_EQ(r.ntx, 1);
    fart_mac_destroy(r.m);

    /* inside the activity time it waits for the open slot */
    rig_init(&r, &c);
    steps(&r, 5);
    other_exchange(&r, PEER, THIRD, 7, true);
    steps(&r, 300);
    fart_mac_send(r.m, PEER, FART_PT_TEST, pl, sizeof(pl));
    CHECK(step_until_tx(&r, 1, 400));
    CHECK((r.tx_time[0] - r.now) % B == 0);
    fart_mac_destroy(r.m);
}

/* Stations that are stopped in the same block must not send their LEAVE
 * in the same block: nothing would show the collision. */
static void test_leave_spread(uint8_t access)
{
    bool seen[64] = { false };
    int distinct = 0;

    for (int seed = 0; seed < 40; seed++) {
        struct fart_mac_config c = base_cfg();
        struct rig r;

        c.access = access;
        c.flags = 0;
        c.seed = 900 + (uint64_t)seed;
        rig_init(&r, &c);
        CHECK(step_until_tx(&r, 1, 2000)); /* the first HELLO */
        while (r.on_air)
            step(&r, false);
        steps(&r, 100);
        fart_sample_t t0 = r.now;
        fart_mac_shutdown(r.m);
        CHECK(step_until_tx(&r, 2, 400));
        CHECK_EQ(r.tx_type[1], FART_FT_LEAVE);
        unsigned k = (unsigned)((r.tx_time[1] - t0) / B);
        if (k < 64 && !seen[k]) {
            seen[k] = true;
            distinct++;
        }
        fart_mac_destroy(r.m);
    }
    CHECK(distinct >= 6);
}

static void test_leave_spread_order(void)
{
    test_leave_spread(FART_MAC_ACCESS_ORDER);
}

static void test_leave_spread_random(void)
{
    test_leave_spread(FART_MAC_ACCESS_RANDOM);
}

/* ------------------------------------------------------ whole networks */

static void run(struct macsim_config *c, struct macsim_result *r)
{
    CHECK_EQ(macsim_run(c, r), 0);
}

/* Saturated stations that hear each other: a round robin without
 * collisions, more goodput than the random backoff. */
static void test_sim_saturation(void)
{
    static const int ns[] = { 2, 4, 8 };

    for (size_t i = 0; i < 3; i++) {
        struct macsim_config c;
        struct macsim_result o, x;

        macsim_config_default(&c, ns[i]);
        c.duration_s = 600;
        run(&c, &o);
        c.mac.access = FART_MAC_ACCESS_RANDOM;
        run(&c, &x);
        CHECK_EQ(o.dup_delivered, 0);
        CHECK_EQ(o.msdu_dropped, 0);
        CHECK(o.collision_prob < 0.005);
        CHECK(o.jain > 0.999);
        CHECK(o.goodput_bps > 1.05 * x.goodput_bps);
        CHECK(o.latency_p95_ms < x.latency_p95_ms);
    }
}

/* The same with radios as they are: each burst on air one turnaround
 * after its tick, each station with its own block phase. */
static void test_sim_real_radio(void)
{
    for (uint64_t seed = 1; seed <= 5; seed++) {
        struct macsim_config c;
        struct macsim_result r;

        macsim_config_default(&c, 4);
        c.duration_s = 300;
        c.seed = seed;
        c.block = 256;                 /* 1.024 ms at 250 kS/s */
        c.mac.turnaround_us = 3500;
        c.tx_delay = 875;              /* 3.5 ms */
        c.tick_phase = true;
        c.rx_latency_blocks = 5;
        c.mac.phy_rx_latency_us = 5120;
        run(&c, &r);
        CHECK_EQ(r.msdu_dropped, 0);
        CHECK(r.collision_prob < 0.01);
        CHECK(r.jain > 0.999);
    }
}

/* Two stations with a game both ways, aggregation and reverse grants,
 * on radios as they are. The station that sent the last BLOCK_ACK of an
 * exchange knows the end of that burst in its TX samples, the other
 * station a turnaround later in its RX samples. Both must count XIFS
 * and their slots from the same moment, or the two meet whenever the
 * sender of the BLOCK_ACK has the slot behind the other station. */
static void test_sim_grant_real_radio(void)
{
    for (uint64_t seed = 1; seed <= 6; seed++) {
        struct macsim_config c;
        struct macsim_result r;

        macsim_config_default(&c, 2);
        c.duration_s = 120;
        c.warmup_s = 5;
        c.seed = seed;
        c.block = 256;
        c.mac.turnaround_us = 3500;
        c.tx_delay = 875;
        c.tick_phase = true;
        c.cca_blocks = 1;
        c.mac.cca_latency_us = 2048;
        c.rx_latency_blocks = 1;
        c.mac.phy_rx_latency_us = 5120;
        c.mac.agg_max_frames = 16;
        c.mac.flags |= FART_MAC_F_QOS | FART_MAC_F_RDG;
        c.nflows = 2;
        CHECK_EQ(macsim_flow_parse("a:1>2:cbr:80:20:i", &c.flow[0]), 0);
        CHECK_EQ(macsim_flow_parse("b:2>1:cbr:80:20:i", &c.flow[1]), 0);
        run(&c, &r);
        CHECK(r.attempts > 500);
        CHECK(r.collisions * 100 <= r.attempts);
        CHECK(r.ba_timeouts * 100 <= r.aggregates);
        CHECK(r.flow[0].delivered > 0.99 * r.flow[0].sent);
        CHECK(r.flow[1].delivered > 0.99 * r.flow[1].sent);
    }
}

/* The same link with receivers that decode a frame in the block of its
 * end and whose carrier sense still reports the 0.4 ms behind a burst.
 * A station with the end of a BLOCK_ACK in the last part of one of its
 * blocks then has a busy block behind the frame. When it counted DIFS
 * from that block and the other station XIFS from the frame, their
 * slots lay 3 to 4 ms apart and the first frame of every seventh access
 * was lost. */
static void test_sim_grant_tail(void)
{
    for (uint64_t seed = 1; seed <= 6; seed++) {
        struct macsim_config c;
        struct macsim_result r;

        macsim_config_default(&c, 2);
        c.duration_s = 120;
        c.warmup_s = 5;
        c.seed = seed;
        c.block = 256;
        c.mac.turnaround_us = 3500;
        c.tx_delay = 875;
        c.tick_phase = true;
        c.cca_blocks = 1;
        c.mac.cca_latency_us = 2048;
        c.cca_tail = 100;              /* 0.4 ms */
        c.rx_latency_blocks = 0;
        c.mac.phy_rx_latency_us = 5120;
        c.mac.agg_max_frames = 16;
        c.mac.flags |= FART_MAC_F_QOS | FART_MAC_F_RDG;
        c.nflows = 2;
        CHECK_EQ(macsim_flow_parse("a:1>2:cbr:80:20:i", &c.flow[0]), 0);
        CHECK_EQ(macsim_flow_parse("b:2>1:cbr:80:20:i", &c.flow[1]), 0);
        run(&c, &r);
        CHECK(r.attempts > 500);
        CHECK(r.collisions * 100 <= r.attempts);
        CHECK(r.access_xifs * 100 >= r.access_n * 98);
        CHECK(r.flow[0].delivered > 0.99 * r.flow[0].sent);
        CHECK(r.flow[1].delivered > 0.99 * r.flow[1].sent);
    }
}

/* Two saturated stations and a third that starts later, all with best
 * effort frames: the open slot lets it in. */
static void test_sim_newcomer(void)
{
    struct macsim_config c;
    struct macsim_result r;

    macsim_config_default(&c, 3);
    c.duration_s = 120;
    c.warmup_s = 5;
    c.mac.agg_max_frames = 16;
    c.mac.flags |= FART_MAC_F_QOS;
    c.nflows = 3;
    CHECK_EQ(macsim_flow_parse("a:1>2:sat:1500:0:e", &c.flow[0]), 0);
    CHECK_EQ(macsim_flow_parse("b:2>1:sat:1500:0:e", &c.flow[1]), 0);
    CHECK_EQ(macsim_flow_parse("new:3>1:cbr:200:2:e", &c.flow[2]), 0);
    c.flow[2].start_s = 30;
    run(&c, &r);
    CHECK(r.flow[2].delivered > 0.95 * r.flow[2].sent);
    CHECK(r.flow[2].lat_p95_ms < 3000.0);
    CHECK(r.flow[0].goodput_bps > 0.3 * r.goodput_bps);
}

/* One saturated station with aggregates of a fixed size and a second
 * one with a few frames per second, without traffic classes: the second
 * station depends on the open slot coming first now and then. The
 * sequence numbers of the first go up in equal steps. */
static void test_sim_open_slot(void)
{
    static const unsigned aggs[] = { 2, 8, 16 };

    for (size_t i = 0; i < 3; i++) {
        struct macsim_config c;
        struct macsim_result r;

        macsim_config_default(&c, 2);
        c.duration_s = 120;
        c.warmup_s = 5;
        c.mac.agg_max_frames = (uint8_t)aggs[i];
        c.mac.rdg_chain_ms = 1;
        c.nflows = 2;
        CHECK_EQ(macsim_flow_parse("a:1>2:sat:400:0:e", &c.flow[0]), 0);
        CHECK_EQ(macsim_flow_parse("b:2>1:cbr:200:5:e", &c.flow[1]), 0);
        run(&c, &r);
        CHECK(r.flow[1].delivered > 0.98 * r.flow[1].sent);
        CHECK(r.flow[1].lat_p95_ms < 1500.0);
    }
}

/* Two stations that do not hear each other send to a third. The order
 * does not help them, the random repetitions must still carry the
 * traffic, as well as the random access does. */
static void test_sim_hidden(void)
{
    struct macsim_config c;
    struct macsim_result o, x;

    macsim_config_default(&c, 3);
    c.duration_s = 600;
    c.traffic = MACSIM_TRAFFIC_SINK;
    c.msdu_len = 200;
    macsim_hide(&c, 1, 2);
    run(&c, &o);
    c.mac.access = FART_MAC_ACCESS_RANDOM;
    run(&c, &x);
    printf("  hidden: order %.0f bit/s, %llu dropped of %llu, p_col %.2f; "
           "random %.0f bit/s, %llu dropped, p_col %.2f\n", o.goodput_bps,
           (unsigned long long)o.msdu_dropped,
           (unsigned long long)o.msdu_delivered, o.collision_prob,
           x.goodput_bps, (unsigned long long)x.msdu_dropped,
           x.collision_prob);
    CHECK_EQ(o.dup_delivered, 0);
    CHECK(o.msdu_dropped * 20 <= o.msdu_delivered);
    CHECK(o.goodput_bps > x.goodput_bps);
    CHECK(o.jain > 0.9);
}

int main(void)
{
    RUN(test_timing);
    RUN(test_idle_at_once);
    RUN(test_idle_time);
    RUN(test_tail_after_last_frame);
    RUN(test_random_keeps_difs);
    RUN(test_own_slot);
    RUN(test_failure_in_own_slot);
    RUN(test_activity_ends);
    RUN(test_leave_spread_order);
    RUN(test_leave_spread_random);
    RUN(test_sim_saturation);
    RUN(test_sim_real_radio);
    RUN(test_sim_grant_real_radio);
    RUN(test_sim_grant_tail);
    RUN(test_sim_newcomer);
    RUN(test_sim_open_slot);
    RUN(test_sim_hidden);
    TEST_END();
}
