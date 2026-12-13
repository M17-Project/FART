/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Host tests of the link quality of the field UI (linkq.c): GOOD, POOR,
 * BUSY from synthetic status sequences (one poll per second, the counters
 * of fartd as they grow), the hysteresis, the BUSY state of the link, the
 * parser of the new fartd keys, and a recorded sequence of the simulation
 * (FU_TEST_LINKQ_REC, made by tests/linkq_sim.py --record).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "linkq.h"
#include "model.h"
#include "radio.h"

static int fails;

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); \
    fails++; } } while (0)

/*
 * A station on profile 8 (limit 8 dB) and its link peer. One call of
 * poll() is one second: the counters grow by the given amounts.
 */
struct rig {
    struct fu_station st;
    struct fu_neighbour peer;
    struct fu_lq q;
    struct fu_link l;
    double t;
};

/* What happens in one second. */
struct sec {
    double own, chan;          /* fractions of the second */
    unsigned long queue;
    double dlv;                /* MSDUs acknowledged */
    double delay_ms;           /* their mean MAC delay */
    double data, retry;        /* DATA frames sent, of them retries; each
                                * one access */
    double wait_ms;            /* measured wait of each of our accesses */
    double rx;                 /* DATA frames heard */
    double snr;
};

static void timing_p8(struct fu_load *l)
{
    /* a plausible profile 8 of the LinHT (ms): wait for the medium 33.3
     * (DIFS 15.4 and 3.5 slots of 5.1), a small DATA frame 20, SIFS 4,
     * ACK 12, RX latency 5.1 */
    l->access_wait_us = 15360 + 3.5 * 5120;
    l->data_air_ping_us = 20000;
    l->sifs_us = 4000;
    l->ack_air_us = 12000;
    l->rx_latency_us = 5120;
}

static void rig_init(struct rig *r)
{
    memset(r, 0, sizeof(*r));
    fu_model_init(&r->st);
    r->st.profile = 8;
    r->st.load.blocks = 0;
    r->st.load.blocks_busy = 0;
    r->st.load.msdu_delay_s = 0;
    timing_p8(&r->st.load);
    r->peer.addr = 2;
    r->peer.snr_db = 25;
    r->peer.last_heard_s = 0.5;
    r->peer.rx_frames = -1;
    fu_lq_init(&r->q);
    fu_link_init(&r->l);
    fu_link_set(&r->l, true, 0);
    r->t = 100;
}

/* One second; returns the shown class after it. Blocks: 1000 per s. */
static enum fu_lq_class poll1(struct rig *r, const struct sec *s)
{
    struct fu_station *st = &r->st;

    r->t += 1;
    st->time_s += 1;
    st->mac.airtime_tx_s += s->own;
    st->load.blocks += 1000;
    st->load.blocks_busy += 1000 * s->chan;
    st->queue_len = s->queue;
    st->mac.msdu_delivered += (unsigned long long)s->dlv;
    st->load.msdu_delay_s += s->dlv * s->delay_ms / 1e3;
    st->mac.tx_data += (unsigned long long)s->data;
    st->mac.tx_retry += (unsigned long long)s->retry;
    st->mac.access_n += (unsigned long long)s->data;
    st->mac.access_wait_s += s->data * s->wait_ms / 1e3;
    st->mac.rx_data += (unsigned long long)s->rx;
    r->peer.snr_db = s->snr;
    fu_lq_update(&r->q, st, &r->peer, fu_link_snr_min(st->profile), r->t);
    fu_link_busy(&r->l, r->q.shown == FU_LQ_BUSY);
    fu_link_update(&r->l, &r->peer, st->profile, r->t);
    return r->q.shown;
}

static enum fu_lq_class polln(struct rig *r, const struct sec *s, int n)
{
    enum fu_lq_class c = FU_LQ_NONE;

    for (int i = 0; i < n; i++)
        c = poll1(r, s);
    return c;
}

static const struct sec IDLE = { .own = 0.02, .chan = 0.03, .dlv = 0,
                                 .snr = 25 };
/* the game at 20 packets/s each way on profile 8: the channel is full,
 * the queue grows, the MSDUs wait about 1.5 s, collisions give retries;
 * each access waits DIFS and about 3 slots */
static const struct sec GAME = { .own = 0.45, .chan = 0.50, .queue = 12,
                                 .dlv = 9, .delay_ms = 1500, .data = 10,
                                 .wait_ms = 30, .retry = 1, .rx = 10,
                                 .snr = 25 };

/* Idle and good: GOOD at once, stays; the probe is on time. */
static void test_idle(void)
{
    struct rig r;

    rig_init(&r);
    CHECK(poll1(&r, &IDLE) == FU_LQ_GOOD);
    fu_lq_probe(&r.q, true, 180, r.t);
    fu_link_answer(&r.l, true, r.t);
    CHECK(polln(&r, &IDLE, 20) == FU_LQ_GOOD && r.q.why == FU_LQW_OK);
    CHECK(r.l.state == FL_LINK);
    CHECK(fabs(r.q.m.own - 0.02) < 1e-9 && fabs(r.q.m.chan - 0.03) < 1e-9);
    CHECK(fabs(r.q.m.use - 0.05) < 1e-9);
    /* t_acc = 15.36 + 3.5 * 5.12 + 20 + 4 + 12 + 5.12 = 74.4 ms */
    CHECK(fabs(r.q.m.t_acc_ms - 74.4) < 1e-6);
    /* the idle RTT: two accesses */
    CHECK(fabs(r.q.m.rtt_exp_ms - (2 * 74.4 + FU_LQ_RTT_HOST_MS)) < 1e-6);
    /* no access in the window: the MAC time is the airtime */
    CHECK(fabs(r.q.m.acc - 0.05) < 1e-9 && r.q.m.backlog == 0);
    CHECK(!strcmp(fu_lq_name(FU_LQ_GOOD), "GOOD") &&
          !strcmp(fu_lq_name(FU_LQ_BUSY), "BUSY") &&
          !strcmp(fu_lq_name(FU_LQ_POOR), "POOR") &&
          !strcmp(fu_lq_name(FU_LQ_NONE), "--"));
}

/* The game saturates the channel: BUSY after the hold time, the link
 * BUSY and not CONNECTING although the probes are lost; then idle again:
 * GOOD after FU_LQ_HOLD_GOOD_S and never POOR on the way. */
static void test_busy(void)
{
    struct rig r;
    double t_start;
    bool poor = false;

    rig_init(&r);
    polln(&r, &IDLE, 5);
    fu_lq_probe(&r.q, true, 180, r.t);
    fu_link_answer(&r.l, true, r.t);
    polln(&r, &IDLE, 2);
    CHECK(r.l.state == FL_LINK);
    t_start = r.t;
    /* the first second of the game: the MAC delay is high, raw BUSY, the
     * screen waits */
    CHECK(poll1(&r, &GAME) == FU_LQ_GOOD && r.q.raw == FU_LQ_BUSY);
    CHECK(r.q.raw_why == FU_LQW_LOAD);
    while (r.q.shown != FU_LQ_BUSY && r.t < t_start + 20)
        poll1(&r, &GAME);
    CHECK(r.q.shown == FU_LQ_BUSY);
    CHECK(r.t - t_start >= FU_LQ_HOLD_S + 1 && r.t - t_start <= FU_LQ_HOLD_S + 2);
    CHECK(r.l.state == FL_BUSY && fu_link_up(r.l.state));
    CHECK(!strcmp(fu_link_name(FL_BUSY), "BUSY"));
    /* probes lost: two in a row would end ACTIVE; BUSY stays */
    fu_lq_probe(&r.q, false, NAN, r.t);
    fu_link_answer(&r.l, false, r.t);
    poll1(&r, &GAME);
    fu_lq_probe(&r.q, false, NAN, r.t);
    fu_link_answer(&r.l, false, r.t);
    CHECK(polln(&r, &GAME, 10) == FU_LQ_BUSY && r.l.state == FL_BUSY);
    CHECK(r.q.m.probe_lost && r.q.m.delivered);
    CHECK(polln(&r, &GAME, 20) == FU_LQ_BUSY && r.l.state == FL_BUSY);
    /* the airtime 0.95, 10 accesses of ours per second with a wait of
     * 30 ms and SIFS 4 ms, 10 of the peer with DIFS, the same wait beyond
     * it and SIFS: 1.63 of MAC time; 9 MSDUs of 1.5 s per second: 13.5 in
     * the MAC on average */
    CHECK(fabs(r.q.m.acc - (0.95 + 10 * 0.034 + 10 * 0.034)) < 1e-9);
    CHECK(fabs(r.q.m.access_ms - 1e3 * 1.63 / 20) < 1e-9);
    CHECK(fabs(r.q.m.backlog - 13.5) < 1e-9);
    /* LED as ACTIVE, probe every 10 s */
    CHECK(fu_led_green(&r.l, r.l.t_state + 1.0));
    r.l.t_probe = r.t;
    CHECK(!fu_link_probe_due(&r.l, r.t + 5) &&
          fu_link_probe_due(&r.l, r.t + FU_LINK_PROBE_LINK_S));
    /* the game ends: GOOD after the hold, never POOR (the lost probes
     * were under load) */
    t_start = r.t;
    for (int i = 0; i < 30; i++)
        poor |= poll1(&r, &IDLE) == FU_LQ_POOR;
    CHECK(!poor && r.q.shown == FU_LQ_GOOD);
    /* the probe answers again, the link ACTIVE */
    fu_lq_probe(&r.q, true, 190, r.t);
    fu_link_answer(&r.l, true, r.t);
    CHECK(poll1(&r, &IDLE) == FU_LQ_GOOD && r.l.state == FL_LINK);
}

/* Hysteresis: a short dip of the load, one fast probe or one second of
 * an idle channel do not end BUSY; a short burst does not start it. */
static void test_hysteresis(void)
{
    struct rig r;
    struct sec dip = GAME;
    /* one second with a few waiting MSDUs */
    struct sec burst = { .own = 0.3, .chan = 0.3, .dlv = 3, .delay_ms = 300,
                         .data = 3, .rx = 3, .snr = 25 };
    int changes = 0;
    enum fu_lq_class last;

    rig_init(&r);
    polln(&r, &IDLE, 5);
    /* a short burst: GOOD all the time */
    CHECK(polln(&r, &burst, 1) == FU_LQ_GOOD);
    for (int i = 0; i < 10; i++)
        changes += poll1(&r, &IDLE) != FU_LQ_GOOD;
    CHECK(changes == 0);
    /* BUSY, then dips every 4 s: use, acc and backlog between the exit
     * 0.35 and the enter 0.50, the queue 2 (above the exit 1) */
    last = polln(&r, &GAME, 10);
    CHECK(last == FU_LQ_BUSY);
    dip.own = 0.12;
    dip.chan = 0.12;
    dip.queue = 2;
    dip.delay_ms = 400;        /* above half of the 200 ms threshold */
    dip.data = 3;              /* acc 0.24 + 6 * 34 ms = 0.44 */
    dip.rx = 3;
    dip.dlv = 1;               /* backlog 0.4 */
    for (int i = 0; i < 40; i++) {
        enum fu_lq_class c = poll1(&r, i % 4 == 1 ? &dip : &GAME);

        if (i == 20)
            fu_lq_probe(&r.q, true, 250, r.t);  /* one fast probe */
        changes += c != last;
        last = c;
    }
    CHECK(changes == 0 && last == FU_LQ_BUSY);
    /* one idle second inside the game */
    poll1(&r, &IDLE);
    CHECK(polln(&r, &GAME, 2) == FU_LQ_BUSY);
}

/* An idle link recorded on two LinHT units, profile 8, cw_min 31: the
 * link probes and the pings, one DATA frame of ours or of the peer about
 * every second, each sent after DIFS without a backoff (exchange
 * 19.6 ms). The model of cw_min / 2 slots per access gave acc up to
 * 0.23 in the first polls and above 0.1 in 14 % of the seconds; the
 * measured wait keeps it well below 0.1. Before the
 * first access of ours in a window the model stands in for the wait of
 * the peer, so the first frame here is ours. */
static void test_idle_measured(void)
{
    struct rig r;
    struct sec own = { .own = 0.008, .chan = 0.004, .data = 1,
                       .wait_ms = 15.4, .snr = 25 };
    struct sec peer = { .own = 0.004, .chan = 0.008, .rx = 1, .snr = 25 };
    struct sec quiet = { .snr = 25 };
    double max_acc = 0;

    rig_init(&r);
    /* random access, cw_min 31: DIFS and 15.5 slots */
    r.st.load.access_wait_us = 15360 + 15.5 * 5120;
    CHECK(fu_lq_access_ms(&r.st.load) > 100);
    for (int i = 0; i < 60; i++) {
        poll1(&r, i % 3 == 1 ? &own : i % 3 == 2 ? &peer : &quiet);
        if (isfinite(r.q.m.acc) && r.q.m.acc > max_acc)
            max_acc = r.q.m.acc;
        CHECK(r.q.shown == FU_LQ_GOOD);
    }
    CHECK(max_acc > 0.01 && max_acc < 0.1);
    /* about 20 ms per access: DIFS, SIFS and the airtime */
    CHECK(r.q.m.access_ms > 15 && r.q.m.access_ms < 40);
    CHECK(fabs(r.q.wait_ms - 15.4) < 1e-6);
}

/* SNR below the limit: POOR, also under load (never BUSY), with the
 * 2 dB hysteresis of ACTIVE. */
static void test_poor_snr(void)
{
    struct rig r;
    struct sec weak = IDLE, weak_game = GAME, edge = IDLE;

    rig_init(&r);
    polln(&r, &IDLE, 5);
    weak.snr = 4;
    CHECK(polln(&r, &weak, 2) == FU_LQ_GOOD && r.q.raw == FU_LQ_POOR);
    CHECK(polln(&r, &weak, 3) == FU_LQ_POOR && r.q.why == FU_LQW_SNR);
    CHECK(r.l.state == FL_FOUND);
    weak_game.snr = 5;
    CHECK(polln(&r, &weak_game, 20) == FU_LQ_POOR);
    /* back above the limit (8 dB): the load of the window goes first */
    CHECK(polln(&r, &IDLE, 15) == FU_LQ_GOOD);
    /* 6.5 dB: below 8, but above 8 - 2 while GOOD */
    edge.snr = 6.5;
    CHECK(polln(&r, &edge, 10) == FU_LQ_GOOD);
    edge.snr = 5.5;
    CHECK(polln(&r, &edge, 5) == FU_LQ_POOR);
    /* from POOR, 7 dB is not enough */
    edge.snr = 7;
    CHECK(polln(&r, &edge, 10) == FU_LQ_POOR);
}

/* Good SNR, but the peer does not answer on an idle channel (it hears
 * us badly): POOR, not BUSY. Retries without load: POOR. */
static void test_poor_no_load(void)
{
    struct rig r;
    struct sec retries = IDLE;

    rig_init(&r);
    polln(&r, &IDLE, 5);
    fu_lq_probe(&r.q, false, NAN, r.t);
    CHECK(polln(&r, &IDLE, 4) == FU_LQ_POOR && r.q.why == FU_LQW_LATE);
    /* a late probe (2 s) on an idle channel: POOR too */
    fu_lq_probe(&r.q, true, 2000, r.t);
    CHECK(polln(&r, &IDLE, 5) == FU_LQ_POOR);
    /* the probe gets old: no evidence, GOOD */
    CHECK(polln(&r, &IDLE, (int)FU_LQ_PROBE_S + 8) == FU_LQ_GOOD);

    rig_init(&r);
    polln(&r, &IDLE, 5);
    retries.data = 4;
    retries.retry = 3;
    retries.dlv = 1;
    retries.delay_ms = 900;
    CHECK(polln(&r, &retries, 5) == FU_LQ_POOR && r.q.why == FU_LQW_RETRY);

    /* the peer hears us badly while the game runs: most of our frames
     * need a retry, collisions alone stay far below 50 %: POOR, not BUSY */
    rig_init(&r);
    polln(&r, &IDLE, 5);
    retries = GAME;
    retries.retry = 7;
    CHECK(polln(&r, &retries, 8) == FU_LQ_POOR && r.q.why == FU_LQW_RETRY);
}

/* Load and delay, but nothing of ours is acknowledged: POOR (no_ack). */
static void test_no_ack(void)
{
    struct rig r;
    struct sec stuck = GAME;

    rig_init(&r);
    stuck.dlv = 0;
    stuck.data = 10;
    stuck.retry = 2;
    fu_lq_probe(&r.q, false, NAN, r.t);
    CHECK(polln(&r, &stuck, 8) == FU_LQ_POOR && r.q.why == FU_LQW_NO_ACK);
    CHECK(!r.q.m.delivered);
}

/* A full channel that still delivers in time: GOOD (ok_load). */
static void test_good_under_load(void)
{
    struct rig r;
    struct sec busy_ok = { .own = 0.30, .chan = 0.40, .queue = 1,
                           .dlv = 2, .delay_ms = 120, .data = 2,
                           .retry = 0, .rx = 2, .snr = 25 };

    rig_init(&r);
    fu_lq_probe(&r.q, true, 220, r.t);
    CHECK(polln(&r, &busy_ok, 10) == FU_LQ_GOOD && r.q.why == FU_LQW_OK_LOAD);
}

/* A fartd without the new keys: no channel use from the blocks, no MAC
 * delay, the default RTT. The queue and the probe still give BUSY. */
static void test_old_fartd(void)
{
    struct rig r;

    rig_init(&r);
    fu_load_init(&r.st.load);
    CHECK(fu_lq_rtt_expected_ms(&r.st.load) == FU_LQ_RTT_DEFAULT_MS);
    fu_lq_probe(&r.q, true, 250, r.t);
    CHECK(polln(&r, &IDLE, 5) == FU_LQ_GOOD);
    CHECK(isnan(r.q.m.chan) && isnan(r.q.m.delay_ms));
    fu_lq_probe(&r.q, false, NAN, r.t);
    CHECK(polln(&r, &GAME, 6) == FU_LQ_BUSY);
}

/* fartd starts again: the counters go back to 0, no negative values. */
static void test_restart(void)
{
    struct rig r;

    rig_init(&r);
    polln(&r, &GAME, 10);
    r.st.time_s = 0;
    r.st.mac.airtime_tx_s = 0;
    r.st.mac.msdu_delivered = 0;
    r.st.mac.tx_data = 0;
    r.st.mac.tx_retry = 0;
    r.st.load.blocks = r.st.load.blocks_busy = r.st.load.msdu_delay_s = 0;
    poll1(&r, &IDLE);
    CHECK(r.q.n == 1 && isnan(r.q.m.use));
    poll1(&r, &IDLE);
    CHECK(r.q.m.use >= 0 && r.q.m.use < 0.1);
}

/* Not heard: "--" at once; the link off resets it (fu_app). */
static void test_none_and_app(void)
{
    struct rig r;
    struct fu_app a;

    rig_init(&r);
    polln(&r, &IDLE, 3);
    r.t += 1;
    CHECK(fu_lq_update(&r.q, &r.st, NULL, 8, r.t) && r.q.shown == FU_LQ_NONE);

    fu_app_init(&a);
    a.peer = r.peer;
    a.peer_seen = true;
    CHECK(!fu_app_link_quality(&a, &r.st, true, 1) && a.lq.shown == FU_LQ_NONE);
    fu_link_set(&a.link, true, 1);
    CHECK(fu_app_link_quality(&a, &r.st, true, 2) && a.lq.shown == FU_LQ_GOOD);
    a.lq.shown = FU_LQ_BUSY;
    fu_link_busy(&a.link, true);
    fu_link_set(&a.link, false, 3);
    CHECK(fu_app_link_quality(&a, &r.st, true, 3));
    CHECK(a.lq.shown == FU_LQ_NONE && !a.link.busy);
}

/* The fartd keys of the load and the timing. */
static void test_parse(void)
{
    struct fu_station st;
    static const char reply[] =
        "ok\n"
        "status.time_s=10.000\n"
        "status.queue_len=7\n"
        "mac.msdu_delivered=40\n"
        "mac.msdu_delay_s=12.250\n"
        "phy.blocks=39062\n"
        "phy.blocks_cca_busy=20011\n"
        "timing.slot_us=5120\n"
        "timing.difs_us=15360\n"
        "timing.access_wait_us=13824\n"
        "timing.sifs_us=4096\n"
        "timing.ack_air_us=11000\n"
        "timing.rx_latency_us=5120\n"
        "timing.data_air_ping_us=21500\n"
        "timing.cw_min=7\n"
        "mac.access_n=12\n"
        "mac.access_wait_s=0.375\n"
        "mac.rx_agg_mpdu=30\n"
        "mac.tx_ba=4\n";

    fu_model_init(&st);
    CHECK(isnan(st.load.blocks) && isnan(st.load.msdu_delay_s) &&
          isnan(st.load.access_wait_us));
    CHECK(fu_model_parse(&st, reply) == 0);
    CHECK(st.queue_len == 7 && st.load.blocks == 39062 &&
          st.load.blocks_busy == 20011 && st.load.msdu_delay_s == 12.25);
    CHECK(st.load.access_wait_us == 13824 &&
          st.load.data_air_ping_us == 21500 &&
          st.load.sifs_us == 4096);
    CHECK(st.mac.access_n == 12 && st.mac.access_wait_s == 0.375 &&
          st.mac.rx_agg_mpdu == 30 && st.mac.tx_ba == 4);
    CHECK(fabs(fu_lq_access_ms(&st.load) -
               (13.824 + 21.5 + 4.096 + 11 + 5.12)) < 1e-9);
}

/*
 * A recorded sequence of the simulation: blocks of fartd keys with the
 * time and the phase, and the probes:
 *   @phase idle
 *   @t 12.00
 *   status.time_s=...            (the keys that linkq uses)
 *   neighbour addr=0x0002 ...
 *   @probe 1 183.2               (ok, RTT ms)
 * Each "@t" block is one poll. Checks the classes in the second half of
 * each phase: idle GOOD, load and oneway BUSY, weak POOR, recover GOOD at
 * its end and never POOR.
 */
static void test_recorded(const char *path)
{
    FILE *f = fopen(path, "r");
    struct fu_app a;
    struct fu_station st;
    char line[1024], phase[16] = "", block[8192];
    size_t blen = 0;
    double t = 0;
    struct { char name[16]; int n, good, poor, busy, first; } ph[8];
    int nph = 0, polls = 0;
    enum fu_lq_class log[4096];
    int logph[4096];

    if (!f) {
        fprintf(stderr, "no recording %s\n", path);
        fails++;
        return;
    }
    memset(ph, 0, sizeof(ph));
    fu_app_init(&a);
    a.uc.peer = 2;
    fu_model_init(&st);
    fu_link_set(&a.link, true, 0);
    for (;;) {
        bool eof = !fgets(line, sizeof(line), f);

        if (eof || !strncmp(line, "@t ", 3) || !strncmp(line, "@probe ", 7) ||
            !strncmp(line, "@phase ", 7)) {
            if (blen) {
                /* the poll of the block before */
                block[blen] = '\0';
                if (fu_model_parse(&st, block) == 0)
                    fu_app_refresh(&a, &st);
                fu_app_link_quality(&a, &st, true, t);
                fu_link_update(&a.link, a.peer_seen ? &a.peer : NULL,
                               st.profile, t);
                if (polls < 4096 && nph) {
                    log[polls] = a.lq.shown;
                    logph[polls] = nph - 1;
                    polls++;
                }
                blen = 0;
            }
            if (eof)
                break;
        }
        if (!strncmp(line, "@phase ", 7)) {
            sscanf(line + 7, "%15s", phase);
            if (nph < 8) {
                snprintf(ph[nph].name, sizeof(ph[nph].name), "%s", phase);
                ph[nph].first = polls;
                nph++;
            }
        } else if (!strncmp(line, "@t ", 3)) {
            t = strtod(line + 3, NULL);
            blen = (size_t)snprintf(block, sizeof(block), "ok\n");
        } else if (!strncmp(line, "@probe ", 7)) {
            int ok = atoi(line + 7);
            double rtt = strtod(strchr(line + 7, ' ') + 1, NULL);

            fu_link_answer(&a.link, ok, t);
            fu_lq_probe(&a.lq, ok, ok ? rtt : NAN, t);
        } else if (blen && blen + strlen(line) < sizeof(block) - 1) {
            memcpy(block + blen, line, strlen(line));
            blen += strlen(line);
        }
    }
    fclose(f);
    /* the second half of each phase */
    for (int k = 0; k < nph; k++) {
        int end = k + 1 < nph ? ph[k + 1].first : polls;
        int from = ph[k].first + (end - ph[k].first) / 2;

        for (int i = from; i < end; i++) {
            ph[k].n++;
            ph[k].good += log[i] == FU_LQ_GOOD;
            ph[k].poor += log[i] == FU_LQ_POOR;
            ph[k].busy += log[i] == FU_LQ_BUSY;
        }
        (void)logph;
        printf("recorded %s: %d polls, GOOD %d, POOR %d, BUSY %d\n",
               ph[k].name, ph[k].n, ph[k].good, ph[k].poor, ph[k].busy);
        if (!ph[k].n)
            continue;
        if (!strcmp(ph[k].name, "idle"))
            CHECK(ph[k].good == ph[k].n);
        else if (!strncmp(ph[k].name, "recover", 7))
            /* the queues drain first: GOOD at the end, never POOR */
            CHECK(ph[k].poor == 0 && log[end - 1] == FU_LQ_GOOD);
        else if (!strcmp(ph[k].name, "load") || !strcmp(ph[k].name, "oneway"))
            CHECK(ph[k].busy == ph[k].n);
        else if (!strcmp(ph[k].name, "weak"))
            CHECK(ph[k].poor == ph[k].n);
    }
    CHECK(nph >= 4);
}

int main(int argc, char **argv)
{
    test_idle();
    test_busy();
    test_hysteresis();
    test_idle_measured();
    test_poor_snr();
    test_poor_no_load();
    test_no_ack();
    test_good_under_load();
    test_old_fartd();
    test_restart();
    test_none_and_app();
    test_parse();
    test_recorded(argc > 1 ? argv[1] : FU_TEST_LINKQ_REC);
    if (fails) {
        fprintf(stderr, "%d checks failed\n", fails);
        return 1;
    }
    printf("linkq: ok\n");
    return 0;
}
