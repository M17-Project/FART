/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Multi-station tests with the frame-level simulator (tools/sim):
 * N real MAC instances on one abstract half-duplex channel.
 */
#include <math.h>
#include <string.h>

#include "macsim.h"
#include "test_util.h"

/* The tests below were made for the random backoff: its analytic model,
 * its collisions. The ordered access has its own tests at the end. */
static void random_default(struct macsim_config *c, int n)
{
    macsim_config_default(c, n);
    c->mac.access = FART_MAC_ACCESS_RANDOM;
}

static void run(struct macsim_config *c, struct macsim_result *r)
{
    CHECK_EQ(macsim_run(c, r), 0);
}

static void test_determinism(void)
{
    struct macsim_config c;
    struct macsim_result a, b, d;

    random_default(&c, 4);
    c.duration_s = 120;
    c.seed = 7;
    run(&c, &a);
    run(&c, &b);
    CHECK(memcmp(&a, &b, sizeof(a)) == 0);
    c.seed = 8;
    run(&c, &d);
    CHECK(a.attempts != d.attempts || a.collisions != d.collisions);
}

static void test_saturation_matches_model(void)
{
    static const int ns[] = { 2, 3, 4, 8 };

    for (int rts = 0; rts < 2; rts++) {
        for (size_t i = 0; i < 4; i++) {
            struct macsim_config c;
            struct macsim_result r;
            struct macsim_model m;

            random_default(&c, ns[i]);
            c.duration_s = 1800;
            c.mac.rts_threshold = rts ? 256 : 0;
            run(&c, &r);
            macsim_model(&c, &m);
            /* no MSDU twice, nearly none lost, the channel is shared */
            CHECK_EQ(r.dup_delivered, 0);
            CHECK(r.msdu_dropped * 100 <= r.msdu_delivered);
            CHECK(r.jain > 0.97);
            CHECK(r.goodput_bps > 0.70 * 62500.0);
            /* simulation and analytic model agree within 3 % */
            CHECK(fabs(r.goodput_bps - m.goodput_bps) < 0.03 * m.goodput_bps);
            CHECK(fabs(r.collision_prob - m.p) < 0.03);
        }
    }
}

static void test_hidden_terminal(void)
{
    struct macsim_config c;
    struct macsim_result basic, rts;

    /* stations 2 and 3 send to station 1 and do not hear each other */
    random_default(&c, 3);
    c.duration_s = 600;
    c.traffic = MACSIM_TRAFFIC_SINK;
    macsim_hide(&c, 1, 2);
    run(&c, &basic);
    c.mac.rts_threshold = 256;
    run(&c, &rts);
    CHECK_EQ(basic.dup_delivered, 0);
    CHECK_EQ(rts.dup_delivered, 0);
    CHECK(basic.collision_prob > 0.5);       /* long frames collide */
    CHECK(rts.goodput_bps > 2.0 * basic.goodput_bps);
    CHECK(rts.goodput_bps > 0.70 * 62500.0);
    CHECK(rts.jain > 0.95);
}

static void test_loss_and_fragments(void)
{
    struct macsim_config c;
    struct macsim_result r;

    random_default(&c, 4);
    c.duration_s = 600;
    c.loss = 0.2;
    c.mac.frag_threshold = 400;
    run(&c, &r);
    CHECK_EQ(r.dup_delivered, 0);
    CHECK(r.msdu_delivered > 500);
    CHECK(r.jain > 0.97);
    uint64_t dup = 0;
    for (int i = 0; i < 4; i++)
        dup += r.st[i].mac.rx_dup;
    CHECK(dup > 0); /* lost ACKs happened and were handled */
}

static void test_light_load_latency(void)
{
    struct macsim_config c;
    struct macsim_result r;

    /* 4 stations, one 100 byte MSDU per second each, HELLO on */
    random_default(&c, 4);
    c.duration_s = 600;
    c.msdu_len = 100;
    c.load_pps = 1.0;
    c.mac.flags = 0;
    run(&c, &r);
    CHECK_EQ(r.dup_delivered, 0);
    CHECK_EQ(r.msdu_dropped, 0);
    /* DATA 18.1 ms + ACK 5.7 ms + ticks: the mean stays under 40 ms */
    CHECK(r.latency_mean_ms > 18.0 && r.latency_mean_ms < 40.0);
    /* all offered traffic arrives: 4 x 590 s x 1/s, Poisson */
    CHECK(r.msdu_delivered > 2200 && r.msdu_delivered < 2520);
}

static void test_real_radio_timing(void)
{
    struct macsim_config c;
    struct macsim_result r;

    /* 1.5 ms turnaround, PHY hands frames over two blocks late, 4 ms
     * blocks: the derived timing must still give a working network. */
    random_default(&c, 4);
    c.duration_s = 600;
    c.block = 1000;
    c.mac.turnaround_us = 1500;
    c.rx_latency_blocks = 2;
    c.mac.phy_rx_latency_us = 8000;
    run(&c, &r);
    CHECK_EQ(r.dup_delivered, 0);
    CHECK(r.msdu_dropped * 100 <= r.msdu_delivered);
    CHECK(r.jain > 0.95);
    CHECK(r.goodput_bps > 0.6 * 62500.0);
    uint64_t late = 0;
    for (int i = 0; i < 4; i++)
        late += r.st[i].mac.resp_late;
    CHECK_EQ(late, 0);
}

/* Aggregation: the goodput grows as the model says, nothing arrives
 * twice or out of order, with and without frame loss. */
static void test_aggregation(void)
{
    static const int aggs[] = { 1, 4, 16 };
    double last = 0.0;

    for (size_t i = 0; i < 3; i++) {
        struct macsim_config c;
        struct macsim_result r;
        struct macsim_model m;

        /* one sender, real radio timing, 200 byte MSDUs: 8 x the
         * default bit rate would be 26.6 ms per MSDU; here 34.6 ms */
        random_default(&c, 2);
        c.duration_s = 600;
        c.traffic = MACSIM_TRAFFIC_SINK;
        c.msdu_len = 200;
        c.block = 250;
        c.mac.turnaround_us = 3500;
        c.rx_latency_blocks = 5;
        c.mac.phy_rx_latency_us = 5000;
        c.mac.cw_min = 7;
        c.mac.agg_max_frames = (uint8_t)aggs[i];
        c.mac.agg_max_airtime_us = 1000000;
        run(&c, &r);
        macsim_model(&c, &m);
        CHECK_EQ(m.agg, (unsigned)aggs[i]);
        CHECK_EQ(r.dup_delivered, 0);
        CHECK_EQ(r.msdu_dropped, 0);
        CHECK_EQ(r.ba_timeouts, 0);
        CHECK(fabs(r.goodput_bps - m.goodput_bps) < 0.04 * m.goodput_bps);
        CHECK(r.goodput_bps > 1.2 * last);
        if (aggs[i] > 1)
            CHECK(r.agg_mean > 0.95 * aggs[i]);
        last = r.goodput_bps;
    }
    /* the airtime limit ends the aggregate: 1500 byte MSDUs take
     * 196 ms each, 5 fit in one second */
    {
        struct macsim_config c;
        struct macsim_result r;

        random_default(&c, 2);
        c.duration_s = 300;
        c.traffic = MACSIM_TRAFFIC_SINK;
        c.mac.agg_max_frames = 16;
        CHECK_EQ(macsim_agg_frames(&c), 1); /* default limit: 250 ms */
        c.mac.agg_max_airtime_us = 1000000;
        CHECK_EQ(macsim_agg_frames(&c), 5);
        run(&c, &r);
        CHECK(r.agg_mean > 4.9 && r.agg_mean <= 5.0);
        c.mac.agg_max_airtime_us = 400000;
        CHECK_EQ(macsim_agg_frames(&c), 2);
        run(&c, &r);
        CHECK(r.agg_mean > 1.95 && r.agg_mean <= 2.0);
    }
    /* contention and frame loss, 4 stations in a ring */
    for (int rts = 0; rts < 2; rts++) {
        struct macsim_config c;
        struct macsim_result r;
        struct macsim_model m;

        random_default(&c, 4);
        c.duration_s = 900;
        c.msdu_len = 300;
        c.mac.agg_max_frames = 8;
        c.mac.rts_threshold = rts ? 600 : 0;
        run(&c, &r);
        macsim_model(&c, &m);
        CHECK_EQ(r.dup_delivered, 0);
        CHECK(r.msdu_dropped * 100 <= r.msdu_delivered);
        CHECK(r.jain > 0.97);
        CHECK(fabs(r.goodput_bps - m.goodput_bps) < 0.05 * m.goodput_bps);
        c.loss = 0.15;
        run(&c, &r);
        CHECK_EQ(r.dup_delivered, 0);
        /* four saturated stations and loss: some MSDUs wait longer than
         * their lifetime (10 s) */
        CHECK(r.msdu_dropped * 100 <= 3 * r.msdu_delivered);
        /* 15 % of the frames lost costs about 15 % of the goodput,
         * not a whole aggregate for each lost frame */
        CHECK(r.goodput_bps > 0.70 * m.goodput_bps);
        CHECK(r.ba_timeouts > 0);
    }
    /* hidden terminal: the RTS protects the aggregate. Without RTS the
     * BLOCK_ACK_REQ / BLOCK_ACK after each collision does a part of
     * this job. */
    {
        struct macsim_config c;
        struct macsim_result basic, rts;

        random_default(&c, 3);
        c.duration_s = 600;
        c.traffic = MACSIM_TRAFFIC_SINK;
        c.msdu_len = 300;
        c.mac.agg_max_frames = 8;
        macsim_hide(&c, 1, 2);
        run(&c, &basic);
        c.mac.rts_threshold = 600;
        run(&c, &rts);
        CHECK_EQ(basic.dup_delivered, 0);
        CHECK_EQ(rts.dup_delivered, 0);
        CHECK(rts.goodput_bps > 1.2 * basic.goodput_bps);
        CHECK(basic.msdu_dropped > 0);
        /* With RTS every DATA frame of a station is protected, also the
         * one alone that opens or reopens its window, so no ACK times
         * out. The only losses are MSDUs whose window the hidden station
         * blocked for longer than their lifetime: 0 to 8 of about 10 250
         * per seed over the seeds 1 to 18 (zero drops held for seed 1 only
         * by chance). */
        uint64_t ack_to = 0;
        for (int i = 0; i < rts.n; i++)
            ack_to += rts.st[i].mac.ack_timeout;
        CHECK_EQ(ack_to, 0);
        CHECK(rts.msdu_dropped * 1000 <= rts.msdu_delivered);
        CHECK(rts.msdu_dropped * 20 < basic.msdu_dropped);
    }
}

/* Flows: a game in both directions next to TCP on a slow channel with
 * the radio timing. Aggregation carries the game, the traffic classes
 * and the reverse direction grant make it faster, and TCP keeps most of
 * its goodput. Deterministic for the seed. */
static void test_flows_qos(void)
{
    static const uint32_t flags[3] = { 0, FART_MAC_F_QOS | FART_MAC_F_RDG,
                                       FART_MAC_F_QOS | FART_MAC_F_RDG };
    static const uint8_t agg[3] = { 1, 16, 16 };
    struct macsim_result r[3];

    for (int i = 0; i < 3; i++) {
        struct macsim_config c;

        random_default(&c, 2);
        c.duration_s = 120;
        c.block = 250;
        c.mac.turnaround_us = 3500;
        c.rx_latency_blocks = 5;
        c.mac.phy_rx_latency_us = 5000;
        c.mac.agg_max_frames = agg[i];
        c.mac.flags |= flags[i];
        c.mac_backlog = i == 2 ? 1000 : 0;
        CHECK_EQ(macsim_flow_parse("tcp:2>1:tcp:1500:256:e", &c.flow[0]), 0);
        CHECK_EQ(macsim_flow_parse("g12:1>2:cbr:68:10:i", &c.flow[1]), 0);
        CHECK_EQ(macsim_flow_parse("g21:2>1:cbr:68:10:i", &c.flow[2]), 0);
        CHECK_EQ(macsim_flow_parse("ping:1>2:ping:84:1:i", &c.flow[3]), 0);
        c.nflows = 4;
        if (i == 1)
            c.mac.flags &= ~FART_MAC_F_RDG;
        run(&c, &r[i]);
    }
    /* without aggregation the game does not fit */
    CHECK(r[0].flow[1].delivered < 0.9 * r[0].flow[1].sent);
    for (int i = 1; i < 3; i++)
        CHECK(r[i].flow[1].delivered > 0.98 * r[i].flow[1].sent);
    /* classes and grant: game and ping faster, TCP goes on */
    CHECK(r[2].flow[1].lat_p50_ms < r[1].flow[1].lat_p50_ms);
    CHECK(r[2].flow[3].lat_p50_ms < 0.5 * r[0].flow[3].lat_p50_ms);
    CHECK(r[2].flow[0].goodput_bps > 0.5 * r[1].flow[0].goodput_bps);
    CHECK(r[2].rdg_tx > 0 && r[1].rdg_tx == 0);
    /* the flow parser */
    struct macsim_flow f;
    CHECK_EQ(macsim_flow_parse("x:1>1:cbr:68:10", &f), -1);
    CHECK_EQ(macsim_flow_parse("x:1>2:cbr:10:10", &f), -1);
    CHECK_EQ(macsim_flow_parse("x:1>2:what:68:10", &f), -1);
    CHECK_EQ(macsim_flow_parse("x:1>2:cbr:68:10:q", &f), -1);
    CHECK_EQ(macsim_flow_parse("x:1>2:tcp:1500:64:b:i", &f), 0);
    CHECK_EQ(f.cls, FART_MAC_CLASS_BULK);
    CHECK_EQ(f.ack_cls, FART_MAC_CLASS_INTERACTIVE);
}

/* Two profiles of one group: 1 at a third of the bit rate of 2. */
static size_t two_profiles(void *user, uint8_t p, size_t len)
{
    (void)user;
    if (p != 1 && p != 2)
        return 0;
    return (250u + 8u * len) * (p == 1 ? 12u : 4u);
}

/* Responses on the data profile: station 2 (profile 2, fast) sends to
 * station 1 (profile 1, slow), with HELLO frames for the capability. */
static void test_resp_profile(void)
{
    struct macsim_config c;
    struct macsim_result off, on, old;

    random_default(&c, 2);
    c.duration_s = 300;
    c.traffic = MACSIM_TRAFFIC_SINK;
    c.mac.flags &= ~FART_MAC_F_NO_HELLO;
    c.base_profile = 2;
    c.profile[0] = 1;
    c.airtime_profile_fn = two_profiles;
    /* as before the option: the receiver answers on its slow profile,
     * the sender expects the ACK on its own and gives up too early */
    run(&c, &off);
    c.mac.flags |= FART_MAC_F_RESP_PROFILE;
    run(&c, &on);
    /* the receiver is an older station: it answers on profile 1, and
     * the sender waits for that longer ACK */
    c.flags_off[0] = FART_MAC_F_RESP_PROFILE;
    run(&c, &old);

    CHECK_EQ(off.resp_profile, 0);
    CHECK(off.ack_timeouts > 100);
    CHECK(on.resp_profile > 1000);
    CHECK_EQ(on.resp_profile, on.st[0].mac.tx_resp_profile);
    /* a few HELLO frames collide with DATA */
    CHECK(on.ack_timeouts <= 10);
    CHECK(on.goodput_bps > 5.0 * off.goodput_bps);
    CHECK_EQ(old.resp_profile, 0);
    CHECK(old.ack_timeouts <= 10);
    /* the slow ACK costs a little */
    CHECK(old.goodput_bps < on.goodput_bps);
    CHECK(old.goodput_bps > 0.9 * on.goodput_bps);
}

int main(void)
{
    RUN(test_determinism);
    RUN(test_saturation_matches_model);
    RUN(test_hidden_terminal);
    RUN(test_loss_and_fragments);
    RUN(test_light_load_latency);
    RUN(test_real_radio_timing);
    RUN(test_aggregation);
    RUN(test_flows_qos);
    RUN(test_resp_profile);
    TEST_END();
}
