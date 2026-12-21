/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host tests of the field UI core (no display, no fartd). */
#define _XOPEN_SOURCE 700
#include <ftw.h>
#include <linux/input.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "app.h"
#include "backlight.h"
#include "fieldlog.h"
#include "input.h"
#include "json.h"
#include "model.h"
#include "radio.h"

static int fails;

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); \
    fails++; } } while (0)
#define NEAR(a, b) CHECK(fabs((double)(a) - (double)(b)) < 1e-6)

/* Lines in the format of src/daemon/ctl.c (status, neighbours, mac, phy,
 * test), plus the per-neighbour keys that the LinHT bring-up adds. */
static const char reply_all[] =
    "ok\n"
    "status.name=fart0\n"
    "status.callsign=N5CALL-C\n"
    "status.address=0x1a2b\n"
    "status.address_mode=auto\n"
    "status.time_s=12.500\n"
    "status.pid=2797470\n"
    "status.phy_profile=1\n"
    "status.phy_name=gmsk-25k-r34\n"
    "status.rf_center_hz=438100000\n"
    "status.tx_enable=1\n"
    "status.tx_inhibit_reason=none\n"
    "status.tx_active=0\n"
    "status.txpower=low\n"
    "status.txpower_pa=0\n"
    "status.queue_len=2\n"
    "status.neighbours=2\n"
    "status.ipv4=10.73.0.3/24\n"
    "status.max_msdu=1500\n"
    "status.traffic=off\n"
    "neighbour addr=0x00b1 callsign=N5CALL-B ipv4=10.73.0.4/24 "
    "last_heard_s=1.25 rssi_dbfs=-61.5 snr_db=18.2 max_mpdu=255 caps=0x1 "
    "cfo_hz=-312 rx_frames=40 tx_retry=3 role=peer partner=1\n"
    "neighbour addr=0x00c2 callsign=- ipv4=- last_heard_s=75.00 "
    "rssi_dbfs=-90.0 snr_db=2.5 max_mpdu=255 caps=0x1 role=peer partner=1\n"
    "mac.msdu_delivered=120\n"
    "mac.msdu_bytes_delivered=48000\n"
    "mac.tx_retry=7\n"
    "mac.tx_fail=1\n"
    "mac.airtime_tx_s=3.250\n"
    "mac.tx_duty=0.0125\n"
    "phy.crc_ok=500\n"
    "phy.crc_fail=4\n"
    "phy.bursts_tx=99\n"
    "phy.raw_bit_rate=62500.0\n"
    "phy.noise_floor_dbfs=nan\n"
    "peer ipv4=10.73.0.4 addr=0x00b1 source=hello\n"
    "test.traffic=on\n"
    "test.tx=10\n";

static void test_model(void)
{
    struct fu_station st;
    char b[32];

    fu_model_init(&st);
    CHECK(st.txpower_pa == -1 && st.txpower[0] == '\0');
    CHECK(fu_model_parse(&st, "error: unknown command\n") == -1);
    CHECK(fu_model_parse(&st, reply_all) == 0);
    CHECK(!strcmp(st.callsign, "N5CALL-C"));
    CHECK(st.addr == 0x1a2b);
    CHECK(st.pid == 2797470);
    CHECK(st.profile == 1);
    CHECK(!strcmp(st.phy_name, "gmsk-25k-r34"));
    NEAR(st.rf_center_hz, 438100000.0);
    CHECK(st.tx_enable && !st.tx_active);
    CHECK(!strcmp(st.txpower, "low") && st.txpower_pa == 0);
    CHECK(st.queue_len == 2);
    CHECK(st.max_msdu == 1500);
    CHECK(st.n_nb == 2);
    CHECK(st.nb[0].addr == 0xb1);
    CHECK(!strcmp(st.nb[0].callsign, "N5CALL-B"));
    CHECK(!strcmp(st.nb[0].ipv4, "10.73.0.4"));
    NEAR(st.nb[0].rssi_db, -61.5);
    NEAR(st.nb[0].snr_db, 18.2);
    CHECK(st.nb[0].has_cfo);
    NEAR(st.nb[0].cfo_hz, -312);
    CHECK(st.nb[0].rx_frames == 40 && st.nb[0].tx_retry == 3);
    CHECK(st.nb[1].ipv4[0] == '\0');
    CHECK(!st.nb[1].has_cfo);
    CHECK(st.nb[1].rx_frames == -1);
    CHECK(st.mac.msdu_bytes_delivered == 48000);
    CHECK(st.mac.tx_retry == 7 && st.mac.tx_fail == 1);
    NEAR(st.mac.tx_duty, 0.0125);
    CHECK(st.phy.crc_fail == 4 && st.phy.bursts_tx == 99);
    NEAR(st.phy.raw_bit_rate, 62500);
    CHECK(st.test.traffic_on && st.test.tx == 10);

    /* A status without rows empties the neighbour table. */
    CHECK(fu_model_parse(&st, "ok\nstatus.neighbours=0\n"
                              "status.tx_enable=0\n"
                              "status.tx_inhibit_reason=operator\n") == 0);
    CHECK(st.n_nb == 0);
    CHECK(!st.tx_enable && !strcmp(st.inhibit_reason, "operator"));
    CHECK(!fu_tx_auto_inhibit(&st));
    {
        fu_fmt_tx_state(b, sizeof(b), &st);
        CHECK(!strcmp(b, "TX INH operator"));
        /* fartd inhibits TX for over-temperature. */
        CHECK(fu_model_parse(&st, "ok\nstatus.tx_enable=0\n"
                                  "status.tx_inhibit_reason=temp\n") == 0);
        CHECK(!st.tx_enable && !strcmp(st.inhibit_reason, "temp"));
        fu_fmt_tx_state(b, sizeof(b), &st);
        CHECK(!strcmp(b, "TX INH temp"));
        CHECK(fu_tx_auto_inhibit(&st));
        CHECK(fu_model_parse(&st, "ok\nstatus.tx_enable=0\n"
                                  "status.tx_inhibit_reason=idle\n") == 0);
        fu_fmt_tx_state(b, sizeof(b), &st);
        CHECK(!strcmp(b, "TX INH idle"));
        CHECK(fu_tx_auto_inhibit(&st));
        CHECK(fu_model_parse(&st, "ok\nstatus.tx_enable=1\n"
                                  "status.tx_inhibit_reason=none\n") == 0);
        fu_fmt_tx_state(b, sizeof(b), &st);
        CHECK(!strcmp(b, "TX ON"));
        CHECK(!fu_tx_auto_inhibit(&st));
    }
    /* A reply without status or rows keeps the table. */
    CHECK(fu_model_parse(&st, reply_all) == 0 && st.n_nb == 2);
    CHECK(fu_model_parse(&st, "ok\nmac.tx_retry=8\n") == 0);
    CHECK(st.n_nb == 2 && st.mac.tx_retry == 8);

    fu_fmt_freq(b, sizeof(b), 438100000);
    CHECK(!strcmp(b, "438.1000 MHz"));
    fu_fmt_rate(b, sizeof(b), 4850);
    CHECK(!strcmp(b, "4.8 kb/s") || !strcmp(b, "4.9 kb/s"));
    fu_fmt_age(b, sizeof(b), 150);
    CHECK(!strcmp(b, "2m") || !strcmp(b, "3m"));
}

static void test_txpower(void)
{
    struct fu_txpower t;

    fu_txpower_parse(&t, "ok\ntxpower.index=2\ntxpower.name=full\n"
                         "txpower.pa=0\ntxpower.count=4\n"
                         "level index=0 name=min pa=0\n"
                         "level index=3 name=pa pa=1\n");
    CHECK(t.ok && !strcmp(t.name, "full") && t.index == 2 && t.pa == 0);
    fu_txpower_parse(&t, "error: PA not allowed\n");
    CHECK(!t.ok && !t.unsupported && !strcmp(t.error, "PA not allowed"));
    fu_txpower_parse(&t, "error: unknown command 'txpower', try help\n");
    CHECK(!t.ok && t.unsupported);
    fu_txpower_parse(&t, "ok\n");
    CHECK(!t.ok && t.error[0]);
    fu_txpower_parse(&t, "");
    CHECK(!t.ok && t.error[0]);
}

static void test_side(void)
{
    struct fu_side p;

    /* Values as the input layer passes them: 1 = pressed, 0 = released.
     * The PTT: only the hold of 1.5 s, a short press does nothing. */
    fu_btn_init(&p, FU_PTT_LONG_S);
    CHECK(fu_side_input(&p, 0, 0.0) == FU_SIDE_NONE); /* idle release */
    CHECK(fu_side_wait(&p, 0.0) < 0);
    CHECK(fu_side_input(&p, 1, 10.0) == FU_SIDE_NONE);
    CHECK(fu_side_input(&p, 2, 10.1) == FU_SIDE_NONE); /* repeat */
    CHECK(fu_side_input(&p, 0, 10.2) == FU_SIDE_NONE);   /* short */
    CHECK(fu_side_input(&p, 1, 11.0) == FU_SIDE_NONE);
    CHECK(fu_side_input(&p, 1, 11.3) == FU_SIDE_NONE); /* double press */
    NEAR(fu_side_wait(&p, 11.5), 1.0);
    CHECK(fu_side_tick(&p, 12.4) == FU_SIDE_NONE);
    CHECK(fu_side_tick(&p, 12.5) == FU_SIDE_LONG);
    CHECK(fu_side_tick(&p, 12.6) == FU_SIDE_NONE);
    CHECK(fu_side_wait(&p, 12.6) < 0);
    CHECK(fu_side_input(&p, 0, 13.0) == FU_SIDE_UP);
    CHECK(fu_side_input(&p, 0, 13.1) == FU_SIDE_NONE);
    /* held without a timer tick: reported at the release */
    CHECK(fu_side_input(&p, 1, 14.0) == FU_SIDE_NONE);
    CHECK(fu_side_input(&p, 0, 15.6) == FU_SIDE_LONG);
    /* a release without a press does nothing */
    fu_btn_init(&p, FU_PTT_LONG_S);
    CHECK(fu_side_input(&p, 0, 20.0) == FU_SIDE_NONE);
    /* The side button and the PTT are not keys of the screens. */
    CHECK(fu_key_from_evdev(KEY_O, 0) == FK_NONE);
    CHECK(fu_key_from_evdev(KEY_P, 0) == FK_NONE);
    fu_input_set_btn_inverted(false);
    CHECK(fu_input_is_press(KEY_P, 1) && !fu_input_is_press(KEY_P, 0));
    CHECK(fu_input_is_press(KEY_O, 1) && fu_input_is_press(KEY_ENTER, 1));
    fu_input_set_btn_inverted(true);
    CHECK(fu_input_is_press(KEY_P, 0) && !fu_input_is_press(KEY_P, 1));
    CHECK(fu_input_is_press(KEY_O, 0) && fu_input_is_press(KEY_ENTER, 1) &&
          !fu_input_is_press(KEY_ENTER, 0));
    fu_input_set_btn_inverted(false);
    CHECK(fu_key_from_name("p1") == FK_LEFT && fu_key_from_name("p2") ==
          FK_RIGHT);
}
/* fu_input_read() of the side button and the PTT through a pipe, with
 * the events of both keypad drivers. */
struct btn_log {
    int n;
    int code[8], value[8];
};

static void btn_cb(int code, int value, void *ctx)
{
    struct btn_log *l = ctx;

    if (l->n < 8) {
        l->code[l->n] = code;
        l->value[l->n] = value;
        l->n++;
    }
}

static void key_cb(enum fu_key k, void *ctx)
{
    (void)k;
    (void)ctx;
}

static void put_ev(int fd, int code, int value)
{
    struct input_event e;

    memset(&e, 0, sizeof(e));
    e.type = EV_KEY;
    e.code = (unsigned short)code;
    e.value = value;
    CHECK(write(fd, &e, sizeof(e)) == (ssize_t)sizeof(e));
}

static void test_btn_polarity(void)
{
    struct btn_log l;
    struct fu_side p;
    int fds[2];

    /* the old driver holds both as pressed at rest, the new one none */
    CHECK(fu_input_btn_guess_inverted(true, true));
    CHECK(!fu_input_btn_guess_inverted(false, false));
    CHECK(!fu_input_btn_guess_inverted(true, false));   /* one held */
    CHECK(!fu_input_btn_guess_inverted(false, true));
    CHECK(fu_input_btn_value(KEY_ENTER, 1) == 1);

    CHECK(pipe(fds) == 0);
    /* The keypad driver since 2026-11-15: 1 on the press of the PTT. */
    fu_input_set_btn_inverted(false);
    memset(&l, 0, sizeof(l));
    put_ev(fds[1], KEY_P, 1);
    put_ev(fds[1], KEY_O, 1);
    put_ev(fds[1], KEY_O, 0);
    close(fds[1]);
    fu_input_read(fds[0], key_cb, btn_cb, &l);
    close(fds[0]);
    CHECK(l.n == 3 && l.code[0] == KEY_P && l.value[0] == 1 &&
          l.code[1] == KEY_O && l.value[1] == 1 && l.value[2] == 0);
    /* the PTT held 1.5 s switches the link while it is still held (the
     * bug: the press read as a release, the release as a press, so the
     * link switched 1.5 s after the release) */
    fu_btn_init(&p, FU_PTT_LONG_S);
    CHECK(fu_side_input(&p, l.value[0], 10.0) == FU_SIDE_NONE);
    CHECK(fu_side_tick(&p, 11.5) == FU_SIDE_LONG);
    CHECK(fu_side_input(&p, 0, 12.0) == FU_SIDE_UP);
    CHECK(fu_side_tick(&p, 14.0) == FU_SIDE_NONE);

    /* The old driver: 0 on the press, the UI gets 1 all the same. */
    CHECK(pipe(fds) == 0);
    fu_input_set_btn_inverted(true);
    memset(&l, 0, sizeof(l));
    put_ev(fds[1], KEY_P, 0);
    put_ev(fds[1], KEY_P, 1);
    close(fds[1]);
    fu_input_read(fds[0], key_cb, btn_cb, &l);
    close(fds[0]);
    CHECK(l.n == 2 && l.value[0] == 1 && l.value[1] == 0);
    fu_input_set_btn_inverted(false);
}

static void test_side_ping(void)
{
    struct fu_station st;
    struct fu_app a;
    struct fu_action act;

    fu_model_init(&st);
    fu_model_parse(&st, "ok\nstatus.neighbours=3\n"
        "neighbour addr=0x0001 callsign=A ipv4=10.73.0.2/24 rssi_dbfs=-80 "
        "partner=1\n"
        "neighbour addr=0x0002 callsign=B ipv4=- rssi_dbfs=-40 partner=1\n"
        "neighbour addr=0x0003 callsign=C ipv4=10.73.0.4/24 rssi_dbfs=-60 "
        "partner=1\n");
    fu_app_init(&a);
    /* No chosen peer: the strongest station heard is the link peer (B,
     * which has no IPv4: refused). */
    fu_app_refresh(&a, &st);
    CHECK(a.peer.addr == 2 && a.peer_auto && a.peer_seen);
    CHECK(!fu_app_side_ping(&a, &st, 0, &act) && act.type == FA_NONE);
    CHECK(!strcmp(a.toast, "no IPv4 for ping"));
    /* A chosen peer wins over the strongest. */
    a.uc.peer = 1;
    fu_app_refresh(&a, &st);
    CHECK(a.peer.addr == 1 && !a.peer_auto);
    CHECK(fu_app_side_ping(&a, &st, 0, &act) && act.target.addr == 1);
    CHECK(act.type == FA_PING && act.side && act.value == 3);
    a.screen = FS_PEER;
    CHECK(fu_app_side_ping(&a, &st, 0, &act) && a.screen == FS_PEER);
    /* Not while a test runs. */
    fu_ping_begin(&a.test, &st.nb[0], 3, 0);
    CHECK(!fu_app_side_ping(&a, &st, 0, &act) && a.screen == FS_PEER);
    /* A chosen peer that is not heard; the PEER view station then. */
    fu_app_init(&a);
    a.uc.peer = 9;
    fu_app_refresh(&a, &st);
    CHECK(a.peer.addr == 9 && !a.peer_seen);
    CHECK(!fu_app_side_ping(&a, &st, 0, &act) &&
          !strcmp(a.toast, "link peer not heard"));
    a.screen = FS_PEER;
    a.target = st.nb[2];
    CHECK(fu_app_side_ping(&a, &st, 0, &act) && act.target.addr == 3);
    /* Nobody heard, none chosen. */
    fu_app_init(&a);
    fu_model_parse(&st, "ok\nstatus.neighbours=0\n");
    fu_app_refresh(&a, &st);
    CHECK(a.peer.addr == 0);
    CHECK(!fu_app_side_ping(&a, &st, 0, &act) &&
          !strcmp(a.toast, "no stations heard"));
}
/* The side menu: the layout of the keys, the hot actions, the lock. */
static void test_side_menu(void)
{
    struct fu_station st;
    struct fu_app a;
    struct fu_action act;
    struct fu_levels l;
    char lab[16], val[16];

    fu_model_init(&st);
    fu_model_parse(&st, "ok\nstatus.phy_profile=13\nstatus.txpower=b+9\n"
        "status.rf_center_hz=438100000\nstatus.tx_enable=1\n"
        "status.neighbours=1\n"
        "neighbour addr=0x0001 callsign=N5CALL-B ipv4=10.73.0.2/24 "
        "rssi_dbfs=-60 partner=1\n");
    st.valid = true;
    fu_app_init(&a);
    fu_app_refresh(&a, &st);
    /* the layout of the keypad: 1 2 3 / 4 5 6 / 7 8 9 */
    CHECK(fu_hot_keys[0] == HK_LOCK && fu_hot_keys[4] == HK_PING &&
          fu_hot_keys[8] == HK_VOLUME && fu_hot_keys[5] == HK_PERF);
    fu_hot_text(&a, &st, 2, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(lab, "prof") && !strcmp(val, "P13"));
    fu_hot_text(&a, &st, 5, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(lab, "ping") && !strcmp(val, "N5CALL-B"));
    fu_hot_text(&a, &st, 9, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(lab, "vol") && !strcmp(val, "60%"));
    CHECK(!strcmp(fu_hot_name(HK_LOCK), "keylock"));

    /* closed: the digits do nothing. The side button opens the menu as
     * soon as it goes down, not after a hold, and its release closes it;
     * during a field or PA test it stays closed (the hold stops the test) */
    CHECK(!fu_app_key(&a, &st, FK_2, 0, &act) && act.type == FA_NONE);
    fu_app_side(&a, true);
    CHECK(a.menu);
    fu_app_side(&a, false);
    CHECK(!a.menu);
    a.ft_active = true;
    fu_app_side(&a, true);
    CHECK(!a.menu);
    a.ft_active = false;
    a.pa_active = true;
    fu_app_side(&a, true);
    CHECK(!a.menu);
    a.pa_active = false;
    fu_app_side(&a, true);
    CHECK(fu_app_key(&a, &st, FK_2, 0, &act) && act.type == FA_SET_PROFILE &&
          act.value == 1 && act.side);      /* 13 -> 1 */
    st.profile = 3;
    fu_app_hot(&a, &st, 2, 0, &act);
    CHECK(act.value == 4);
    CHECK(!fu_app_key(&a, &st, FK_ENTER, 0, &act) && act.type == FA_NONE &&
          a.screen == FS_STATUS);           /* other keys: nothing */
    /* the profile waits while fartd restarts or a test runs */
    snprintf(a.busy, sizeof(a.busy), "fartd restarts");
    a.busy_until = 10;
    fu_app_hot(&a, &st, 2, 1, &act);
    CHECK(act.type == FA_NONE && !strcmp(a.toast, "fartd restarts"));
    a.busy[0] = '\0';
    a.ft_active = true;
    fu_app_hot(&a, &st, 3, 1, &act);
    CHECK(act.type == FA_NONE && !strcmp(a.toast, "test in progress"));
    fu_app_hot(&a, &st, 7, 1, &act);
    CHECK(act.type == FA_NONE);             /* no link switch in a test */
    a.ft_active = false;
    fu_app_hot(&a, &st, 3, 1, &act);
    CHECK(act.type == FA_TXPOWER_NEXT);

    /* TX: the next allowed level; PA levels only when they may be used */
    CHECK(fu_levels_parse(&l, "ok\ntxpower.index=1\ntxpower.pa_allow=1\n"
        "level index=0 name=bench pa=0 allowed=1\n"
        "level index=1 name=b+9 pa=0 allowed=1\n"
        "level index=2 name=2W pa=1 allowed=1\n"
        "level index=3 name=3W pa=1 allowed=0\n") == 0);
    CHECK(fu_level_next(&l, false) == 0);   /* 2W skipped, back to bench */
    CHECK(fu_level_next(&l, true) == 2);
    l.cur = 2;
    CHECK(fu_level_next(&l, true) == 0);    /* 3W not allowed */
    l.n = 1;
    l.cur = 0;
    CHECK(fu_level_next(&l, true) == -1);   /* no other level */

    /* RX attenuation: 0, 10, 20, 30, 40 dB, then 0 again */
    NEAR(fu_rxatt_next(NAN), 10);
    NEAR(fu_rxatt_next(10.0), 20);
    NEAR(fu_rxatt_next(12.5), 20);
    NEAR(fu_rxatt_next(40.0), 0);
    st.att1_db = 5;
    st.att2_db = 5;
    fu_app_hot(&a, &st, 4, 1, &act);
    CHECK(act.type == FA_RX_ATT && act.value == 20);

    /* ping and perf of the link peer; perf asks first */
    fu_app_hot(&a, &st, 5, 1, &act);
    CHECK(act.type == FA_PING && act.side && act.target.addr == 1);
    fu_app_hot(&a, &st, 6, 1, &act);
    CHECK(act.type == FA_NONE && a.screen == FS_CONFIRM &&
          a.confirm_for == CF_PERF_START && a.test_target.addr == 1 &&
          a.confirm_back == FS_STATUS);
    a.screen = FS_CHOOSE;                   /* from an editor: to its tab */
    a.tab = FS_SET;
    fu_app_hot(&a, &st, 6, 1, &act);
    CHECK(a.screen == FS_CONFIRM && a.confirm_back == FS_SET);
    a.screen = FS_STATUS;
    a.tab = FS_STATUS;
    st.tx_enable = 0;
    fu_app_hot(&a, &st, 6, 1, &act);
    CHECK(a.screen == FS_STATUS && !strcmp(a.toast, "TX is inhibited"));
    st.tx_enable = 1;

    /* link on as with the PTT; marks with a running number */
    fu_app_hot(&a, &st, 7, 1, &act);
    CHECK(act.type == FA_LINK && act.value == 1);
    fu_app_hot(&a, &st, 8, 1, &act);
    CHECK(act.type == FA_MARK && act.value == 1 && act.side);
    fu_app_hot(&a, &st, 8, 1, &act);
    CHECK(act.value == 2);
    fu_hot_text(&a, &st, 8, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(val, "next 3"));

    /* volume: MUTE, 10, 25, 50, 100 %, MUTE; from a value of SET to the
     * next step; the same value as Tone vol of SET, stored as SET does */
    a.uc.volume = 0;
    {
        static const int want[] = { 10, 25, 50, 100, 0, 10 };

        for (int i = 0; i < 6; i++) {
            fu_app_hot(&a, &st, 9, 1, &act);
            CHECK(act.type == FA_UICONF && a.uc.volume == want[i]);
        }
    }
    CHECK(!strcmp(a.toast, "volume 10 %"));
    a.uc.volume = 100;
    fu_app_hot(&a, &st, 9, 1, &act);
    CHECK(a.uc.volume == 0 && !strcmp(a.toast, "volume MUTE"));
    fu_hot_text(&a, &st, 9, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(val, "MUTE"));
    fu_set_row_text(&a, &st, SR_VOLUME, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(val, "0 %"));
    CHECK(fu_volume_next(60) == 100 && fu_volume_next(30) == 50 &&
          fu_volume_next(5) == 10);

    /* the lock: every key ignored, the side menu still opens and only its
     * key 1 works, which unlocks */
    fu_app_hot(&a, &st, 1, 1, &act);
    CHECK(act.type == FA_KEYLOCK && act.value == 1 && a.keylock);
    CHECK(fu_hot_enabled(&a, 1) && !fu_hot_enabled(&a, 5));
    fu_app_side(&a, false);
    CHECK(fu_app_key(&a, &st, FK_RIGHT, 2, &act) && act.type == FA_NONE &&
          a.screen == FS_STATUS && !strcmp(a.toast, "keys locked"));
    fu_app_side(&a, true);
    fu_app_hot(&a, &st, 8, 2, &act);
    CHECK(act.type == FA_NONE && a.mark_no == 2);
    fu_hot_text(&a, &st, 1, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(val, "locked"));
    CHECK(fu_app_key(&a, &st, FK_1, 3, &act) && act.type == FA_KEYLOCK &&
          act.value == 0 && !a.keylock && !strcmp(a.toast, "keys unlocked"));
    fu_app_side(&a, false);
    CHECK(fu_app_key(&a, &st, FK_RIGHT, 4, &act) && a.screen == FS_HEAR);
}
static int rm_entry(const char *p, const struct stat *sb, int flag,
                    struct FTW *f)
{
    (void)sb; (void)flag; (void)f;
    return remove(p);
}

/* A small text file in the test directory. */
static void put_text(const char *dir, const char *name, const char *text)
{
    char path[300];
    FILE *f;

    snprintf(path, sizeof(path), "%s/%s", dir, name);
    f = fopen(path, "w");
    CHECK(f != NULL);
    if (f) {
        fputs(text, f);
        fclose(f);
    }
}

static long get_num(const char *dir, const char *name)
{
    char path[300], b[32] = "";
    FILE *f;

    snprintf(path, sizeof(path), "%s/%s", dir, name);
    f = fopen(path, "r");
    if (!f)
        return -99;
    if (!fgets(b, sizeof(b), f))
        b[0] = '\0';
    fclose(f);
    return atol(b);
}

/* The backlight: off after the time of ui.conf, the press that turns it
 * on is dropped, and the PWM channel of TPM3 in a sysfs of plain files. */
static void test_backlight(void)
{
    struct fu_app a;
    struct fu_uiconf u;
    struct fu_station st;
    struct fu_action act;
    struct fu_backlight b;
    char dir[] = "/tmp/fu-bl-XXXXXX", path[400], chip[300], lab[16], val[32];
    char kchip[300], kpath[400];

    fu_uiconf_init(&u);
    CHECK(u.backlight_min == 0);
    fu_uiconf_parse(&u, "backlight_off_min = 5\n");
    CHECK(u.backlight_min == 5);
    fu_uiconf_parse(&u, "backlight_off_min = 7\n");   /* not a choice */
    CHECK(u.backlight_min == 5);
    fu_uiconf_parse(&u, "backlight_off_min = never\n");
    CHECK(u.backlight_min == 0);
    {
        char t[512];

        u.backlight_min = 30;
        fu_uiconf_text(&u, t, sizeof(t));
        CHECK(strstr(t, "backlight_off_min = 30\n") != NULL);
    }

    fu_app_init(&a);
    fu_model_init(&st);
    CHECK(!fu_bl_press(&a, 100.0));
    CHECK(fu_bl_wait(&a, 100.0) < 0);       /* never */
    CHECK(!fu_bl_tick(&a, 1e6));
    a.uc.backlight_min = 1;
    NEAR(fu_bl_wait(&a, 130.0), 30.0);
    CHECK(!fu_bl_tick(&a, 159.0));
    CHECK(!fu_bl_press(&a, 159.0));          /* a press: 60 s again */
    CHECK(!fu_bl_tick(&a, 218.0));
    CHECK(fu_bl_tick(&a, 219.0) && a.bl_off);
    CHECK(fu_bl_wait(&a, 300.0) < 0 && !fu_bl_tick(&a, 300.0));
    CHECK(fu_bl_press(&a, 300.0) && !a.bl_off);  /* only wakes */
    CHECK(!fu_bl_press(&a, 301.0));              /* the next one acts */

    /* SET: the row and the choice */
    fu_set_row_text(&a, &st, SR_BACKLIGHT, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(lab, "Backlight off") && !strcmp(val, "1 min"));
    a.screen = FS_SET;
    a.set_sel = SR_BACKLIGHT;
    fu_app_key(&a, &st, FK_ENTER, 1, &act);
    CHECK(a.screen == FS_CHOOSE && a.choose_for == CH_BACKLIGHT &&
          a.choose_sel == 1 && a.choose_n == FU_BL_CHOICES);
    fu_choose_item(&a, 0, val, sizeof(val));
    CHECK(!strcmp(val, "never"));
    fu_app_key(&a, &st, FK_DOWN, 1, &act);
    fu_app_key(&a, &st, FK_ENTER, 1, &act);
    CHECK(act.type == FA_UICONF && a.uc.backlight_min == 5 &&
          a.screen == FS_SET);
    fu_set_row_text(&a, &st, SR_BACKLIGHT, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(val, "5 min"));

    /* the PWM chip of TPM3 found by its device, not by its number */
    CHECK(mkdtemp(dir) != NULL);
    snprintf(path, sizeof(path), "%s/devices/soc/424f0000.pwm/pwm/pwmchip0", dir);
    for (char *p = path + strlen(dir) + 1; *p; p++)
        if (*p == '/') {
            *p = '\0';
            mkdir(path, 0755);
            *p = '/';
        }
    mkdir(path, 0755);
    snprintf(path, sizeof(path), "%s/devices/soc/424e0000.pwm/pwm/pwmchip4", dir);
    for (char *p = path + strlen(dir) + 1; *p; p++)
        if (*p == '/') {
            *p = '\0';
            mkdir(path, 0755);
            *p = '/';
        }
    mkdir(path, 0755);
    snprintf(path, sizeof(path), "%s/class", dir);
    mkdir(path, 0755);
    snprintf(path, sizeof(path), "%s/class/pwmchip0", dir);
    CHECK(symlink("../devices/soc/424f0000.pwm/pwm/pwmchip0", path) == 0);
    snprintf(path, sizeof(path), "%s/class/pwmchip4", dir);
    CHECK(symlink("../devices/soc/424e0000.pwm/pwm/pwmchip4", path) == 0);
    snprintf(path, sizeof(path), "%s/class", dir);
    CHECK(fu_backlight_find(chip, sizeof(chip), path, FU_BL_PWM_DEV) == 0);
    CHECK(strstr(chip, "/class/pwmchip4") != NULL);
    CHECK(fu_backlight_find(chip, sizeof(chip), path, "42500000.pwm") == -1);

    /* no backlight control: nothing written */
    CHECK(fu_backlight_open(&b, "") == -1);
    CHECK(fu_backlight_set(&b, false) == -1);
    /* both chips found in the class directory: TPM3 the display, TPM4
     * the keypad */
    snprintf(path, sizeof(path), "%s/class", dir);
    CHECK(fu_backlight_open(&b, path) == 0 && b.state == -1);
    CHECK(strstr(b.out[FU_BL_LCD].chip, "/class/pwmchip4") != NULL);
    CHECK(strstr(b.out[FU_BL_KBD].chip, "/class/pwmchip0") != NULL);
    /* the channels not exported: export written, then they must exist */
    snprintf(chip, sizeof(chip), "%s/devices/soc/424e0000.pwm/pwm/pwmchip4", dir);
    snprintf(kchip, sizeof(kchip), "%s/devices/soc/424f0000.pwm/pwm/pwmchip0",
             dir);
    put_text(chip, "export", "");
    put_text(kchip, "export", "");
    CHECK(fu_backlight_set(&b, false) == -1);
    CHECK(get_num(chip, "export") == FU_BL_PWM_CHANNEL);
    CHECK(get_num(kchip, "export") == FU_BL_PWM_CHANNEL);
    /* exported (as the kernel does it after the write): off, then on,
     * both outputs together */
    snprintf(path, sizeof(path), "%s/pwm3", chip);
    snprintf(kpath, sizeof(kpath), "%s/pwm3", kchip);
    CHECK(mkdir(path, 0755) == 0 && mkdir(kpath, 0755) == 0);
    for (int i = 0; i < 2; i++) {
        const char *p = i ? kpath : path;

        put_text(p, "period", "0");
        put_text(p, "duty_cycle", "0");
        put_text(p, "enable", "0");
    }
    CHECK(fu_backlight_set(&b, false) == 0 && b.state == 0);
    CHECK(fu_backlight_dark(&b));
    for (int i = 0; i < 2; i++) {
        const char *p = i ? kpath : path;

        CHECK(get_num(p, "period") == FU_BL_PERIOD_NS &&
              get_num(p, "duty_cycle") == 0 && get_num(p, "enable") == 1);
    }
    CHECK(fu_backlight_set(&b, true) == 0 && b.state == 1);
    CHECK(!fu_backlight_dark(&b));
    CHECK(get_num(path, "duty_cycle") == FU_BL_PERIOD_NS);
    CHECK(get_num(kpath, "duty_cycle") == FU_BL_PERIOD_NS);
    /* a board without the keypad chip: the display alone */
    snprintf(path, sizeof(path), "%s/class/pwmchip0", dir);
    CHECK(unlink(path) == 0);
    snprintf(path, sizeof(path), "%s/class", dir);
    CHECK(fu_backlight_open(&b, path) == 0 && !b.out[FU_BL_KBD].chip[0]);
    CHECK(fu_backlight_set(&b, false) == 0 && b.state == 0);
    CHECK(get_num(kpath, "duty_cycle") == FU_BL_PERIOD_NS);
    nftw(dir, rm_entry, 16, FTW_DEPTH | FTW_PHYS);
}
static const char status_json[] =
    "{\"time\":\"2026-11-17T10:00:00Z\",\"session\":"
    "\"/var/lib/fart-field/20261117T095900Z-N5CALL-C\",\n"
    " \"cpu_temp_c\":48.2,\n"
    " \"battery\":{\"vbat_v\":7.42,\"ibat_a\":-0.31,\"soc_pct\":null,"
    "\"charging\":\"not charging\"},\n"
    " \"gnss\":{\"fix\":true,\"lat\":49.1,\"lon\":16.6,\"alt_m\":null,"
    "\"sats\":9,\"utc\":\"2026-11-17T10:00:00Z\"},"
    " \"fartd\":{\"up\":true}, \"list\":[1,{\"a\":\"}\"}]}";

static void test_json_field(void)
{
    struct fu_field f;
    double d;
    bool b;
    char s[32];

    CHECK(fu_json_number(status_json, "battery.vbat_v", &d) && d == 7.42);
    CHECK(!fu_json_number(status_json, "battery.soc_pct", &d));
    CHECK(!fu_json_number(status_json, "battery.nothing", &d));
    CHECK(fu_json_bool(status_json, "gnss.fix", &b) && b);
    CHECK(fu_json_string(status_json, "gnss.utc", s, sizeof(s)));
    CHECK(!strcmp(s, "2026-11-17T10:00:00Z"));
    CHECK(fu_json_bool(status_json, "fartd.up", &b) && b);

    CHECK(fu_field_parse(&f, "not json") == -1);
    CHECK(fu_field_parse(&f, status_json) == 0);
    CHECK(f.valid && f.has_vbat && !f.has_soc && f.has_ibat);
    NEAR(f.ibat_a, -0.31);
    CHECK(!strcmp(f.charging, "not charging"));
    CHECK(f.has_gnss_fix && f.gnss_fix && f.has_sats && f.sats == 9);
    CHECK(!strcmp(f.session, "20261117T095900Z-N5CALL-C"));
    CHECK(f.has_cpu_temp);
    NEAR(f.cpu_temp_c, 48.2);
    CHECK(fu_field_parse(&f, "{\"battery\":{\"charging\":true}}") == 0);
    CHECK(!strcmp(f.charging, "charging"));
    CHECK(!f.has_cpu_temp);               /* not in the file */
}

static enum fu_temp_level level_at(double c)
{
    struct fu_field f = { .valid = true, .has_cpu_temp = true,
                          .cpu_temp_c = c };

    return fu_temp_level(&f);
}

static struct fu_prop P(const char *name, char type, double d, const char *str)
{
    struct fu_prop p;

    memset(&p, 0, sizeof(p));
    snprintf(p.name, sizeof(p.name), "%s", name);
    p.type = type;
    p.d = d;
    snprintf(p.s, sizeof(p.s), "%s", str ? str : "");
    return p;
}

/* STA: TX level in dBm, the RX gain reduction, the CPU load. */
static void test_sta_values(void)
{
    struct fu_station st;
    struct fu_cpu c;

    fu_model_init(&st);
    CHECK(isnan(fu_rx_reduction(&st)) && isnan(st.txpower_dbm));
    CHECK(fu_model_parse(&st, reply_all) == 0);
    CHECK(fu_model_parse(&st, "ok\nstatus.txpower=-63dBm*\n"
                              "status.txpower_dbm=-63\n") == 0);
    CHECK(st.txpower_dbm == -63 && st.n_nb == 2);   /* table kept */
    CHECK(!st.txdc_state[0]);
    fu_model_parse(&st, "ok\nstatus.txdc_state=converge\n");
    CHECK(!strcmp(st.txdc_state, "converge"));
    /* "radio": the helper default gains (-1) count as the base */
    CHECK(fu_model_parse(&st, "ok\nradio.att1_db=0.0\nradio.att2_db=0.0\n"
                              "radio.rx_lna_db=-1\nradio.rx_pga_db=-1\n") == 0);
    CHECK(fu_rx_reduction(&st) == 0 && st.n_nb == 2);
    fu_model_parse(&st, "ok\nradio.att1_db=10.5\nradio.att2_db=31.5\n"
                        "radio.rx_lna_db=36\nradio.rx_pga_db=21\n");
    NEAR(fu_rx_reduction(&st), 10.5 + 31.5 + 12 + 3);

    {
        char b[32];

        fu_fmt_bytes(b, sizeof(b), 512);
        CHECK(!strcmp(b, "512B"));
        fu_fmt_bytes(b, sizeof(b), 12345);
        CHECK(!strcmp(b, "12.3k"));
        fu_fmt_bytes(b, sizeof(b), 4.5e6);
        CHECK(!strcmp(b, "4.5M"));
        fu_fmt_bytes(b, sizeof(b), 1.25e9);
        CHECK(!strcmp(b, "1.2G") || !strcmp(b, "1.3G"));
        fu_fmt_bytes(b, sizeof(b), -1);
        CHECK(!strcmp(b, "--"));
        fu_fmt_clock(b, sizeof(b), 1794908700L, true);
        CHECK(!strcmp(b, "2026-11-17 09:45Z"));
        fu_fmt_clock(b, sizeof(b), 1794908700L, false);
        CHECK(strlen(b) <= 26);              /* one line of the LCD */
    }
    memset(&c, 0, sizeof(c));
    CHECK(fu_cpu_update(&c, "cpu  10 0 10 80 0 0 0 0 0 0\n"
                            "cpu0 5 0 5 40 0 0 0 0\n"
                            "cpu1 5 0 5 40 0 0 0 0\nintr 1\n") == 2);
    CHECK(c.load[0] < 0 && c.load[1] < 0);          /* the first call */
    fu_cpu_update(&c, "cpu  0\ncpu0 15 0 15 60 0 0 0 0\n"
                      "cpu1 5 0 5 140 0 0 0 0\n");
    NEAR(c.load[0], 0.5);
    NEAR(c.load[1], 0.0);
}

/* The rate selection of fartd: the ends of its ladder in the mac section
 * and the profiles in use in the neighbour rows. */
static void test_rate_auto(void)
{
    struct fu_station st;
    struct fu_app a;
    char lab[16], val[24];

    fu_model_init(&st);
    fu_app_init(&a);
    CHECK(fu_model_parse(&st, reply_all) == 0);
    st.valid = true;
    /* a fartd that reports neither: fixed */
    CHECK(!fu_rate_auto(&st) && st.nb[0].tx_profile == 0 &&
          st.nb[0].rx_profile == 0);
    fu_set_row_text(&a, &st, SR_PROFILE, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(val, "1 gmsk-25k"));
    CHECK(fu_model_parse(&st, "ok\nstatus.phy_profile=7\n"
        "status.phy_name=qpsk-110k-r12\nstatus.neighbours=1\n"
        "neighbour addr=0x00b1 callsign=N0CALL-B ipv4=- last_heard_s=1.0 "
        "rssi_dbfs=-60 snr_db=30 profile=7 tx_profile=13 rx_profile=12 "
        "role=peer partner=1\n"
        "mac.rate=snr-v\nmac.rate_profile_lo=7\nmac.rate_profile_hi=13\n")
          == 0);
    CHECK(fu_rate_auto(&st) && st.rate_lo == 7 && st.rate_hi == 13);
    CHECK(st.n_nb == 1 && st.nb[0].tx_profile == 13 &&
          st.nb[0].rx_profile == 12);
    fu_set_row_text(&a, &st, SR_PROFILE, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(val, "7 auto 7-13"));
    /* rate = snr-v in a group without a rate table: no selection runs */
    CHECK(fu_model_parse(&st, "ok\nmac.rate=snr-v\nmac.rate_profile_lo=0\n"
                              "mac.rate_profile_hi=0\n") == 0);
    CHECK(!fu_rate_auto(&st));
    fu_set_row_text(&a, &st, SR_PROFILE, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(val, "7 qpsk-110"));
}

/* Battery and GNSS from the D-Bus properties of linht-chargerd and
 * linht-gnssd (the seam of sysbus.c). */
static void test_bus_props(void)
{
    struct fu_field f;
    struct fu_prop ch[] = {
        P("Faults", 's', 0, ""), P("BatteryVoltage", 'd', 8.444, NULL),
        P("BatteryCurrent", 'd', 0.403, NULL),
        P("StateOfChargePercent", 'd', 100, NULL),
        P("State", 's', 0, "full-hold"), P("UsbPresent", 'b', 1, NULL),
    };
    struct fu_prop gn[] = {
        P("Fix", 's', 0, "3D"), P("Valid", 'b', 1, NULL),
        P("SatellitesUsed", 'u', 9, NULL), P("CnoBest", 'd', 44.5, NULL),
        P("Health", 's', 0, "ok"),
    };

    /* the logger values never stay: the bus or nothing */
    CHECK(fu_field_parse(&f, status_json) == 0 && f.has_vbat);
    CHECK(fu_field_charger_props(&f, ch, -1) == -1 && !f.has_vbat &&
          !f.has_soc && !f.bat_bus);
    CHECK(fu_field_charger_props(&f, ch, 6) == 0 && f.bat_bus && f.valid);
    NEAR(f.vbat_v, 8.444);
    CHECK(f.has_ibat && f.has_soc && f.soc_pct == 100 &&
          !strcmp(f.charging, "full"));
    ch[4] = P("State", 's', 0, "charging");
    fu_field_charger_props(&f, ch, 6);
    CHECK(!strcmp(f.charging, "charging"));
    CHECK(f.bat_mode == FU_BAT_CHARGING);
    ch[4] = P("State", 's', 0, "quiet");
    fu_field_charger_props(&f, ch, 6);
    CHECK(!strcmp(f.charging, "discharging") && f.bat_mode == FU_BAT_QUIET);
    /* the colour of the battery: what the charger does */
    {
        static const struct { const char *state; int mode; } m[] = {
            { "on-battery", FU_BAT_DISCHARGING }, { "charging", FU_BAT_CHARGING },
            { "full", FU_BAT_FULL }, { "full-hold", FU_BAT_FULL },
            { "quiet", FU_BAT_QUIET }, { "charge-off", FU_BAT_QUIET },
            { "fault", FU_BAT_FAULT }, { "chip-error", FU_BAT_FAULT },
        };

        for (size_t i = 0; i < sizeof(m) / sizeof(m[0]); i++) {
            ch[4] = P("State", 's', 0, m[i].state);
            fu_field_charger_props(&f, ch, 6);
            CHECK(f.bat_mode == m[i].mode);
        }
        ch[4] = P("State", 's', 0, "full-hold");
        CHECK(fu_field_charger_props(&f, ch, -1) == -1 &&
              f.bat_mode == FU_BAT_UNKNOWN);
    }
    /* SoC unknown (-1) and a service without the voltage */
    ch[3] = P("StateOfChargePercent", 'd', -1, NULL);
    fu_field_charger_props(&f, ch, 6);
    CHECK(!f.has_soc && f.has_vbat);
    CHECK(fu_field_charger_props(&f, ch, 1) == -1 && !f.has_vbat);

    CHECK(fu_field_gnss_props(&f, gn, -1) == -1 && !f.has_gnss &&
          !f.has_gnss_fix);
    CHECK(fu_field_gnss_props(&f, gn, 5) == 0 && f.has_gnss && f.gnss_fix &&
          !strcmp(f.gnss_fixs, "3D") && f.sats == 9 && f.has_cno &&
          f.cno_best == 44.5);
    gn[0] = P("Fix", 's', 0, "none");
    gn[1] = P("Valid", 'b', 0, NULL);
    gn[3] = P("CnoBest", 'd', NAN, NULL);
    fu_field_gnss_props(&f, gn, 5);
    CHECK(f.has_gnss && !f.gnss_fix && !f.has_cno);
}

/* The info page of STA: the battery of Charger1, uptime, load, version. */
static void test_info(void)
{
    struct fu_field f;
    struct fu_prop ch[] = {
        P("BatteryVoltage", 'd', 7.86, NULL), P("StateOfChargePercent", 'd', 81, NULL),
        P("State", 's', 0, "on-battery"), P("CapacityLearnedWh", 'd', 18.4, NULL),
        P("CapacityReliable", 'b', 0, NULL), P("RunTimeRemainingSec", 'x', 22320, NULL),
        P("TimeToFullSec", 'x', -1, NULL),
    };
    double l[3];
    char b[32];

    memset(&f, 0, sizeof(f));
    CHECK(fu_field_charger_props(&f, ch, 7) == 0);
    CHECK(!strcmp(f.bat_state, "on-battery") && f.cap_reliable == 0 &&
          f.ttf_s == -1);
    NEAR(f.cap_wh, 18.4);
    NEAR(f.runtime_s, 22320);
    ch[2] = P("State", 's', 0, "charging");
    ch[4] = P("CapacityReliable", 'b', 1, NULL);
    ch[5] = P("RunTimeRemainingSec", 'x', -1, NULL);
    ch[6] = P("TimeToFullSec", 'x', 3900, NULL);
    fu_field_charger_props(&f, ch, 7);
    CHECK(f.cap_reliable == 1 && f.runtime_s == -1 && f.ttf_s == 3900);
    /* an older chargerd without them */
    fu_field_charger_props(&f, ch, 3);
    CHECK(isnan(f.cap_wh) && f.cap_reliable == -1 && f.runtime_s == -1);
    CHECK(fu_field_charger_props(&f, ch, -1) == -1 && !f.bat_state[0]);

    NEAR(fu_uptime_parse("274563.12 541230.40\n"), 274563.12);
    CHECK(fu_uptime_parse("") == -1);
    fu_loadavg_parse("0.42 0.38 0.40 1/123 4567\n", l);
    NEAR(l[0], 0.42);
    NEAR(l[2], 0.40);
    fu_loadavg_parse("x", l);
    CHECK(l[0] == -1 && l[1] == -1 && l[2] == -1);
    fu_fmt_uptime(b, sizeof(b), 274563);
    CHECK(!strcmp(b, "3d 04:16"));
    fu_fmt_uptime(b, sizeof(b), 3720);
    CHECK(!strcmp(b, "01:02"));
    fu_fmt_uptime(b, sizeof(b), -1);
    CHECK(!strcmp(b, "--"));
    fu_fmt_dur(b, sizeof(b), 45);
    CHECK(!strcmp(b, "45 s"));
    fu_fmt_dur(b, sizeof(b), 720);
    CHECK(!strcmp(b, "12 min"));
    fu_fmt_dur(b, sizeof(b), 22320);
    CHECK(!strcmp(b, "6:12 h"));
    fu_fmt_dur(b, sizeof(b), 3 * 86400);
    CHECK(!strcmp(b, "3 d"));
    fu_fmt_dur(b, sizeof(b), NAN);
    CHECK(!strcmp(b, "--"));
    CHECK(fu_kv_value("version=v2026.11.26-5a32952\ncommit=5a32952\n", "commit",
                      b, sizeof(b)) == 0 && !strcmp(b, "5a32952"));
    CHECK(fu_kv_value("version=v2026.11.26-5a32952\n", "version", b,
                      sizeof(b)) == 0 && !strcmp(b, "v2026.11.26-5a32952"));
    CHECK(fu_kv_value("built=x\n", "version", b, sizeof(b)) == -1);
}

/* The source of the clock: GNSS, NTP, the RTC at boot, or none. */
static void test_clock_source(void)
{
    struct fu_field f;
    struct fu_prop gn[] = {
        P("Fix", 's', 0, "3D"), P("LastTimeSync", 's', 0, "2026-11-21T08:56:01Z"),
        P("SystemClockMode", 's', 0, "auto"),
    };
    long long t = fu_utc_parse("2026-11-21T08:56:01Z");
    double age;

    CHECK(t == 1795251361LL);
    CHECK(fu_utc_parse("") == 0 && fu_utc_parse("2026-11-21 08:56") == 0);
    memset(&f, 0, sizeof(f));
    /* nothing known: none, and a clock before 2026 is never right */
    CHECK(fu_clock_source(&f, t, &age) == FU_CLK_NONE && isnan(age));
    f.rtc_set = t - 600;
    CHECK(fu_clock_source(&f, t, &age) == FU_CLK_RTC);
    NEAR(age, 600);
    CHECK(fu_clock_source(&f, 1708000000LL, &age) == FU_CLK_NONE);
    /* NTP keeps the clock: before the RTC of the boot */
    f.ntp_synced = true;
    CHECK(fu_clock_source(&f, t, &age) == FU_CLK_NTP && isnan(age));
    /* linht-gnssd set it: before NTP (the local ntpd of old images) */
    CHECK(fu_field_gnss_props(&f, gn, 3) == 0 && !strcmp(f.gnss_clock, "auto"));
    CHECK(fu_clock_source(&f, t + 125, &age) == FU_CLK_GNSS);
    NEAR(age, 125);
    CHECK(fu_clock_letter(FU_CLK_GNSS) == 'G' && fu_clock_letter(FU_CLK_NTP) == 'N' &&
          fu_clock_letter(FU_CLK_RTC) == 'R' && fu_clock_letter(FU_CLK_NONE) == '-');
    CHECK(!strcmp(fu_clock_name(FU_CLK_RTC), "RTC"));
    /* system_clock = off: gnssd writes only the RTC, the clock is not its */
    gn[2] = P("SystemClockMode", 's', 0, "off");
    fu_field_gnss_props(&f, gn, 3);
    CHECK(fu_clock_source(&f, t, &age) == FU_CLK_NTP);
    /* a gnssd that has not synced: empty, and the props are reset */
    gn[1] = P("LastTimeSync", 's', 0, "");
    gn[2] = P("SystemClockMode", 's', 0, "auto");
    fu_field_gnss_props(&f, gn, 3);
    f.ntp_synced = false;
    CHECK(fu_clock_source(&f, t, &age) == FU_CLK_RTC);
    fu_field_gnss_props(&f, gn, -1);
    CHECK(!f.gnss_sync[0] && !f.gnss_clock[0]);
}

static void test_cpu_temp(void)
{
    struct fu_field f;
    char b[8];

    /* Parsing: number, null, negative; the battery die temperature of
     * the same file is not the CPU temperature. */
    CHECK(fu_field_parse(&f, "{\"cpu_temp_c\":48.2,\"battery\":"
                             "{\"tdie_c\":41.5}}") == 0);
    CHECK(f.has_cpu_temp);
    NEAR(f.cpu_temp_c, 48.2);
    fu_fmt_temp(b, sizeof(b), &f);
    CHECK(!strcmp(b, "48C"));
    CHECK(fu_temp_level(&f) == FU_TEMP_NORMAL);

    CHECK(fu_field_parse(&f, "{\"cpu_temp_c\":null,\"battery\":"
                             "{\"tdie_c\":41.5}}") == 0);
    CHECK(!f.has_cpu_temp);
    fu_fmt_temp(b, sizeof(b), &f);
    CHECK(!strcmp(b, "--"));
    CHECK(fu_temp_level(&f) == FU_TEMP_UNKNOWN);

    CHECK(fu_field_parse(&f, "{\"cpu_temp_c\":-5.4}") == 0);
    fu_fmt_temp(b, sizeof(b), &f);
    CHECK(f.has_cpu_temp && !strcmp(b, "-5C"));
    CHECK(fu_temp_level(&f) == FU_TEMP_NORMAL);

    CHECK(fu_field_parse(&f, "{\"cpu_temp_c\":88.4}") == 0);
    fu_fmt_temp(b, sizeof(b), &f);
    CHECK(!strcmp(b, "88C"));
    CHECK(fu_temp_level(&f) == FU_TEMP_HOT);

    /* No status file at all. */
    memset(&f, 0, sizeof(f));
    fu_fmt_temp(b, sizeof(b), &f);
    CHECK(!strcmp(b, "--") && fu_temp_level(&f) == FU_TEMP_UNKNOWN);

    /* Thresholds: amber above 75 C, red above 85 C. */
    CHECK(level_at(-20) == FU_TEMP_NORMAL);
    CHECK(level_at(48) == FU_TEMP_NORMAL);
    CHECK(level_at(75.0) == FU_TEMP_NORMAL);
    CHECK(level_at(75.1) == FU_TEMP_WARN);
    CHECK(level_at(85.0) == FU_TEMP_WARN);
    CHECK(level_at(85.1) == FU_TEMP_HOT);
    CHECK(level_at(100) == FU_TEMP_HOT);
}

static void test_events(void)
{
    struct fu_event e;
    char dir[] = "/tmp/fu-test-XXXXXX", sess[96], fb[96], path[128],
         buf[2048];
    const char *where = NULL;
    FILE *f;
    size_t n;

    fu_event_begin(&e, "ui", "mark", 0, 5);
    fu_event_int(&e, "number", 3);
    fu_event_str(&e, "note", "a \"q\"\n");
    fu_event_num(&e, "x", NAN, 1);
    fu_event_bool(&e, "ok", true);
    fu_event_end(&e);
    CHECK(!strcmp(e.buf, "{\"time\":\"1970-01-01T00:00:00.005Z\",\"src\":"
                         "\"ui\",\"type\":\"mark\",\"number\":3,\"note\":"
                         "\"a \\\"q\\\" \",\"x\":null,\"ok\":true}\n"));

    CHECK(mkdtemp(dir) != NULL);
    snprintf(sess, sizeof(sess), "%s/current", dir);
    snprintf(fb, sizeof(fb), "%s/sub/ui-events.jsonl", dir);
    /* No session: the fallback file (its directory is created). */
    CHECK(fu_event_write(&e, sess, fb, &where) == 0);
    CHECK(!strcmp(where, "fallback"));
    CHECK(access(fb, R_OK) == 0);
    /* With a session directory: <session>/events.jsonl. */
    CHECK(mkdir(sess, 0755) == 0);
    CHECK(fu_event_write(&e, sess, fb, &where) == 0);
    CHECK(fu_event_write(&e, sess, fb, &where) == 0);
    CHECK(!strcmp(where, "session"));
    snprintf(path, sizeof(path), "%s/events.jsonl", sess);
    f = fopen(path, "r");
    CHECK(f != NULL);
    if (f) {
        n = fread(buf, 1, sizeof(buf) - 1, f);
        buf[n] = '\0';
        fclose(f);
        CHECK(n == 2 * e.len);
    }
    unlink(path);
    rmdir(sess);
    unlink(fb);
    snprintf(path, sizeof(path), "%s/sub", dir);
    rmdir(path);
    rmdir(dir);
}

static void test_keys(void)
{
    CHECK(fu_key_from_evdev(KEY_ENTER, 1) == FK_ENTER);
    CHECK(fu_key_from_evdev(KEY_ENTER, 0) == FK_NONE);
    CHECK(fu_key_from_evdev(KEY_ENTER, 2) == FK_NONE);
    CHECK(fu_key_from_evdev(KEY_UP, 2) == FK_UP);
    CHECK(fu_key_from_evdev(KEY_KPASTERISK, 1) == FK_STAR);
    CHECK(fu_key_from_evdev(KEY_BACKSLASH, 1) == FK_HASH);
    CHECK(fu_key_from_evdev(KEY_0, 1) == FK_0);
    CHECK(fu_key_from_evdev(KEY_9, 1) == FK_9);
    /* PTT and the side button are not screen keys (inverted values). */
    CHECK(fu_key_from_evdev(KEY_P, 0) == FK_NONE);
    CHECK(fu_key_from_evdev(KEY_P, 1) == FK_NONE);
    CHECK(fu_key_from_evdev(KEY_O, 0) == FK_NONE);
    CHECK(fu_key_from_name("star") == FK_STAR);
    CHECK(fu_key_from_name("7") == FK_7);
    CHECK(fu_key_from_name("bogus") == FK_NONE);
}

static void press(struct fu_app *a, const struct fu_station *st,
                  enum fu_key k, struct fu_action *act)
{
    fu_app_key(a, st, k, 100.0, act);
}

/* To a tab with P2 only (no digit shortcuts). */
static void tab(struct fu_app *a, const struct fu_station *st,
                enum fu_screen t, struct fu_action *act)
{
    for (int i = 0; i < 8 && fu_screen_tab(a, a->screen) != t; i++)
        press(a, st, FK_RIGHT, act);
}

static void test_app(void)
{
    struct fu_station st;
    struct fu_app a;
    struct fu_action act;

    memset(&st, 0, sizeof(st));
    fu_model_parse(&st, reply_all);
    st.valid = true;
    fu_app_init(&a);

    /* four tabs: STA HEAR SET TEST */
    press(&a, &st, FK_RIGHT, &act);
    CHECK(a.screen == FS_HEAR);
    press(&a, &st, FK_LEFT, &act);
    press(&a, &st, FK_LEFT, &act);
    CHECK(a.screen == FS_TEST);
    press(&a, &st, FK_LEFT, &act);
    CHECK(a.screen == FS_SET);
    /* no hidden shortcuts: digits, star, hash and 0 do nothing here */
    {
        static const enum fu_key none[] = { FK_1, FK_2, FK_4, FK_0, FK_STAR,
                                            FK_HASH, FK_8, FK_9 };

        for (size_t i = 0; i < sizeof(none) / sizeof(none[0]); i++) {
            CHECK(!fu_app_key(&a, &st, none[i], 100.0, &act) &&
                  act.type == FA_NONE && a.screen == FS_SET);
        }
    }
    tab(&a, &st, FS_STATUS, &act);
    CHECK(a.screen == FS_STATUS);
    /* ENTER on STA does nothing: the link and TX follow the PTT only */
    CHECK(!fu_app_key(&a, &st, FK_ENTER, 100.0, &act) && act.type == FA_NONE &&
          a.screen == FS_STATUS);
    st.tx_enable = true;
    CHECK(!fu_app_key(&a, &st, FK_HASH, 100.0, &act) && act.type == FA_NONE);
    CHECK(!fu_app_key(&a, &st, FK_UP, 100.0, &act) && a.sta_page == SP_STATUS);
    press(&a, &st, FK_DOWN, &act);
    CHECK(a.sta_page == SP_INFO);          /* the unit */
    press(&a, &st, FK_DOWN, &act);
    CHECK(a.sta_page == SP_COUNTERS);
    CHECK(!fu_app_key(&a, &st, FK_DOWN, 100.0, &act) &&
          a.sta_page == SP_COUNTERS);       /* the last page */
    press(&a, &st, FK_UP, &act);
    press(&a, &st, FK_UP, &act);
    CHECK(a.sta_page == SP_STATUS);

    /* HEAR: ENTER opens the PEER view in the same tab */
    tab(&a, &st, FS_HEAR, &act);
    CHECK(a.screen == FS_HEAR);
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_DOWN, &act);
    CHECK(a.sel == 1);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_PEER && a.target.addr == 0xc2);
    CHECK(fu_screen_tab(&a, a.screen) == FS_HEAR);
    /* Ping needs an IPv4 address: the second station has none */
    a.peer_sel = PX_PING;
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_NONE && a.screen == FS_PEER && a.toast[0]);
    press(&a, &st, FK_ESC, &act);
    CHECK(a.screen == FS_HEAR && !a.hear_peer);
    press(&a, &st, FK_UP, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_PEER && a.target.addr == 0xb1 && a.peer_sel == 0);
    /* the actions: UP from the first goes to the last */
    press(&a, &st, FK_UP, &act);
    CHECK(a.peer_sel == PX_SETPEER);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_SET_PEER && act.target.addr == 0xb1 &&
          a.screen == FS_PEER);
    a.uc.peer = 0xb1;
    press(&a, &st, FK_ENTER, &act);       /* the peer: clear */
    CHECK(act.type == FA_SET_PEER && act.target.addr == 0);
    a.peer_sel = PX_PING;
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_PING && act.value == 5 && act.target.addr == 0xb1 &&
          !act.side && a.screen == FS_PEER);
    /* aim, search, tune: all stay in the view */
    a.peer_sel = PX_AIM;
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_AIM && act.value == 1 && a.screen == FS_PEER);
    a.aim = true;
    a.focus = a.target;
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_AIM && act.value == 0);
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_DOWN, &act);
    CHECK(a.peer_sel == PX_SEARCH);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_SEARCH && act.value == 1);
    fu_app_refresh(&a, &st);               /* the CFO of the target */
    CHECK(a.cfo.n == 1);
    press(&a, &st, FK_UP, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_CONFIRM && a.confirm_for == CF_TUNE);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_TUNE && a.screen == FS_PEER);
    /* the link peer is listed while it is not heard: aim at it */
    {
        struct fu_app b;
        struct fu_station e;

        fu_app_init(&b);
        memset(&e, 0, sizeof(e));
        e.valid = true;
        CHECK(fu_hear_count(&b, &e) == 0);
        b.uc.peer = 7;
        fu_app_refresh(&b, &e);
        CHECK(fu_hear_count(&b, &e) == 1 && fu_hear_peer_row(&b, &e, 0));
        tab(&b, &e, FS_HEAR, &act);
        press(&b, &e, FK_ENTER, &act);
        CHECK(b.screen == FS_PEER && b.target.addr == 7 && !b.target_seen);
        press(&b, &e, FK_ENTER, &act);
        CHECK(act.type == FA_AIM && act.value == 1 && act.target.addr == 7);
        /* heard: the row of the table, no extra row */
        CHECK(fu_hear_count(&a, &st) == 2);
        b.uc.peer = 0xb1;
        CHECK(fu_hear_count(&b, &st) == 2 && !fu_hear_peer_row(&b, &st, 1));
    }
    /* tab keys leave the view, HEAR brings it back */
    press(&a, &st, FK_RIGHT, &act);
    CHECK(a.screen == FS_SET);
    tab(&a, &st, FS_HEAR, &act);
    CHECK(a.screen == FS_PEER);

    /* While a test runs, a new one is refused; 0 does not stop it (the
     * run screen does) */
    fu_ping_begin(&a.test, &a.target, 3, 100.0);
    a.peer_sel = PX_PING;
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_NONE && a.screen == FS_PEER);
    press(&a, &st, FK_0, &act);
    CHECK(a.screen == FS_PEER && act.type == FA_NONE);
    fu_ping_end(&a.test, true, "");

    /* Perf: minutes, then a confirmation, then the action, in HEAR. */
    a.peer_sel = PX_PERF;
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_EDIT && a.edit_for == ED_PERF_MINUTES);
    press(&a, &st, FK_5, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_CONFIRM && a.confirm_for == CF_PERF_START);
    press(&a, &st, FK_ESC, &act);
    CHECK(a.screen == FS_PEER);
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_9, &act);
    press(&a, &st, FK_9, &act);
    CHECK(a.edit_value == 60);            /* clamped */
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_PERF && act.value == 60 && act.target.addr == 0xb1 &&
          a.screen == FS_RUN && a.run_back == FS_PEER);
    CHECK(fu_screen_tab(&a, a.screen) == FS_HEAR);
    press(&a, &st, FK_ESC, &act);
    CHECK(a.screen == FS_PEER);

    /* TEST: the field test first, no ping or perf (PEER view, side
     * menu); a running test opens its run screen */
    tab(&a, &st, FS_TEST, &act);
    CHECK(a.screen == FS_TEST && a.test_sel == TI_FIELD);
    press(&a, &st, FK_UP, &act);
    CHECK(a.test_sel == TI_LAST && TI_N == 5);
    press(&a, &st, FK_DOWN, &act);
    fu_ping_begin(&a.test, &st.nb[0], 5, 100.0);
    tab(&a, &st, FS_HEAR, &act);
    tab(&a, &st, FS_TEST, &act);              /* a test runs: shown */
    CHECK(a.screen == FS_RUN);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_CONFIRM && a.confirm_for == CF_TEST_STOP);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_STOP && a.screen == FS_RUN);
    fu_ping_end(&a.test, true, "");
    press(&a, &st, FK_ESC, &act);
    CHECK(a.screen == FS_TEST);
    a.test_sel = TI_LAST;
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_RUN);
    press(&a, &st, FK_ESC, &act);
    a.test_sel = TI_FIELD;
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_FT_MENU);
    press(&a, &st, FK_ESC, &act);

    /* Mark: an item of TEST, a number, ENTER; the next proposes +1. */
    a.test_sel = TI_MARK;
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_EDIT && a.edit_value == 1);
    press(&a, &st, FK_7, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_MARK && act.value == 7 && a.screen == FS_TEST);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.edit_value == 8);
    press(&a, &st, FK_ESC, &act);
    CHECK(a.screen == FS_TEST);
}

static void test_ping(void)
{
    struct fu_test t;
    struct fu_neighbour n = { .addr = 0xb1 };

    fu_ping_begin(&t, &n, 4, 0);
    CHECK(!fu_ping_line(&t.ping, "PING 10.73.0.4 (10.73.0.4) from 10.73.0.3 "
                                 "radio0: 56(84) bytes of data."));
    CHECK(fu_ping_line(&t.ping, "64 bytes from 10.73.0.4: icmp_seq=1 ttl=64 "
                                "time=120 ms"));
    CHECK(fu_ping_line(&t.ping, "no answer yet for icmp_seq=2"));
    CHECK(fu_ping_line(&t.ping, "64 bytes from 10.73.0.4: icmp_seq=3 ttl=64 "
                                "time=80.5 ms"));
    CHECK(!fu_ping_line(&t.ping, "64 bytes from 10.73.0.4: icmp_seq=3 ttl=64 "
                                 "time=90 ms (DUP!)"));
    CHECK(t.ping.sent == 3 && t.ping.recv == 2);
    NEAR(t.ping.min_ms, 80.5);
    NEAR(t.ping.max_ms, 120);
    NEAR(t.ping.sum_ms / t.ping.recv, 100.25);
    NEAR(fu_ping_loss_pct(&t.ping), 100.0 / 3);
    CHECK(fu_ping_line(&t.ping, "4 packets transmitted, 2 received, 50% "
                                "packet loss, time 3004ms"));
    CHECK(t.ping.sent == 4);
    NEAR(fu_ping_loss_pct(&t.ping), 50);
    fu_ping_end(&t, true, "");
    CHECK(t.state == TS_DONE);
}

static void test_perf(void)
{
    struct fu_station st;
    struct fu_test t;
    struct fu_neighbour n = { .addr = 0xb1 };

    /* 1 min at 9600 bit/s, 1200 B MSDU: 576000 bit / 9600 bit = 60 + 1 */
    CHECK(fu_perf_cap(1, 9600, 1200) == 61);
    CHECK(fu_perf_cap(2, 0, 1000) > 0);

    memset(&st, 0, sizeof(st));
    st.mac.msdu_bytes_delivered = 1000;
    st.mac.tx_retry = 5;
    fu_perf_begin(&t, &n, 1, 1200, 61, &st, 10.0);
    CHECK(t.state == TS_RUNNING);
    st.mac.msdu_bytes_delivered = 2200;   /* +1200 B in 1 s */
    st.mac.tx_retry = 6;
    CHECK(!fu_perf_sample(&t, &st, 11.0));
    NEAR(t.perf.rate_bps, 9600);
    NEAR(t.perf.avg_bps, 9600);
    st.mac.msdu_bytes_delivered = 2200;   /* nothing in 1 s */
    CHECK(!fu_perf_sample(&t, &st, 12.0));
    NEAR(t.perf.rate_bps, 0);
    NEAR(t.perf.avg_bps, 4800);
    NEAR(t.perf.peak_bps, 9600);
    CHECK(t.perf.nhist == 2);
    for (int i = 0; i < 100; i++)
        fu_perf_sample(&t, &st, 13.0 + i * 0.5);
    CHECK(t.perf.nhist == FU_PERF_HIST);
    CHECK(fu_perf_sample(&t, &st, 70.0));  /* the planned minute is over */
    CHECK(t.perf.last.retry - t.perf.base.retry == 1);
    fu_perf_end(&t, true, "");
    CHECK(t.state == TS_DONE);
    CHECK(!fu_perf_sample(&t, &st, 71.0));
}

/* PA test: menu, questions, start, stop by any key, back after the end. */
static void test_patest(void)
{
    static const char run[] =
        "{\"state\":\"running\",\"mode\":\"real\",\"phase\":\"gmsk\","
        "\"step\":9,\"steps\":26,\"pa\":true,\"elapsed_s\":151.2,"
        "\"total_s\":388,\"vbat\":7.912,\"ibat\":-0.884,\"tdie\":38.5,"
        "\"cpu\":46.0,\"pa_line\":1,\"reason\":\"\",\"drive_db\":-12.5,"
        "\"est_out_dbm\":29.8}";
    static const char end[] =
        "{\"state\":\"stopped\",\"mode\":\"real\",\"phase\":\"safe\","
        "\"step\":9,\"steps\":26,\"pa\":false,\"reason\":\"stopped by "
        "the operator\"}";
    struct fu_station st;
    struct fu_app a;
    struct fu_action act;
    struct fu_patest t;
    const char *const *q;

    CHECK(fu_patest_parse(&t, run) == 0);
    CHECK(t.valid && t.pa && t.step == 9 && t.steps == 26);
    CHECK(!strcmp(t.mode, "real") && !strcmp(t.phase, "gmsk"));
    NEAR(t.drive_db, -12.5);
    NEAR(t.vbat, 7.912);
    CHECK(t.has_drive && t.pa_line == 1);
    CHECK(!fu_patest_final(&t));
    CHECK(fu_patest_parse(&t, end) == 0 && fu_patest_final(&t));
    CHECK(!t.has_drive);
    CHECK(fu_patest_parse(&t, "{\"battery\":{}}") != 0);
    CHECK(fu_patest_questions(0, &q) == 2 && fu_patest_questions(1, &q) == 5);

    memset(&st, 0, sizeof(st));
    fu_app_init(&a);
    tab(&a, &st, FS_TEST, &act);
    CHECK(a.screen == FS_TEST);
    a.test_sel = TI_PATEST;
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_PA_MENU && a.pa_mode == 0);
    press(&a, &st, FK_DOWN, &act);
    CHECK(a.pa_mode == 1);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_PA_ASK && a.pa_ask == 0);
    /* ESC in the questions: nothing starts */
    press(&a, &st, FK_ESC, &act);
    CHECK(a.screen == FS_TEST && act.type == FA_NONE && !a.pa_active);
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_PA_ASK && a.pa_mode == 1);
    for (int i = 0; i < 4; i++) {
        press(&a, &st, FK_ENTER, &act);
        CHECK(act.type == FA_NONE && a.screen == FS_PA_ASK);
    }
    press(&a, &st, FK_5, &act);            /* not an answer */
    CHECK(act.type == FA_NONE && a.screen == FS_PA_ASK);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_PA_START && act.value == 1);
    CHECK(a.screen == FS_PA_RUN && a.pa_active);
    /* real test: keys never stop it, they are logged */
    CHECK(fu_pa_real_running(&a));
    press(&a, &st, FK_LEFT, &act);
    CHECK(act.type == FA_PA_KEY && act.value == FK_LEFT &&
          a.screen == FS_PA_RUN);
    fu_patest_parse(&a.pa, run);
    press(&a, &st, FK_7, &act);
    CHECK(act.type == FA_PA_KEY);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_PA_KEY);
    /* the stop: the side button held 1.5 s, longer than any burst */
    {
        struct fu_side sd;

        memset(&sd, 0, sizeof(sd));
        fu_side_input(&sd, 1, 10.0);            /* pressed */
        CHECK(!fu_pa_hold(&sd, 10.74));         /* a burst long: no */
        CHECK(!fu_pa_hold(&sd, 11.4));
        CHECK(fu_pa_hold(&sd, 11.5));
        fu_side_input(&sd, 0, 11.6);            /* released */
        CHECK(!fu_pa_hold(&sd, 12.0));
    }
    /* after the end ENTER goes back */
    fu_patest_parse(&a.pa, end);
    press(&a, &st, FK_7, &act);
    CHECK(act.type == FA_NONE && a.screen == FS_PA_RUN);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_TEST && !a.pa_active);
    /* the dry run has two questions, and any key stops it */
    press(&a, &st, FK_ENTER, &act);           /* TEST: PA test */
    press(&a, &st, FK_ENTER, &act);           /* dry run */
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_PA_START && act.value == 0);
    CHECK(!fu_pa_real_running(&a));
    press(&a, &st, FK_7, &act);
    CHECK(act.type == FA_PA_STOP);
}

static void test_ftest(void)
{
    static const char run[] =
        "{\"state\":\"running\",\"sched\":\"quick\",\"role\":\"A\","
        "\"run\":\"20261119T081500Z\",\"peer\":\"N5CALL-B\",\"step\":3,"
        "\"steps\":15,\"step_name\":\"P4 bench\",\"test\":\"per256 AB\","
        "\"link\":\"up\",\"reason\":\"\",\"warn\":\"\",\"pa_both\":false,"
        "\"pa_local\":false,\"pa_conf\":false,\"pa_why\":\"config pa_allow = no\","
        "\"elapsed_s\":312.5,\"vbat\":7.71,\"pbat\":-1.4,\"soc\":64,"
        "\"snr\":23.4,\"rssi\":null,\"n_ok\":2,\"n_fail\":0,\"n_skip\":10,"
        "\"plan\":\"b+9-PA2 4.6m\",\"txl\":\"+20\",\"rx\":35.0,\"scan\":false}";
    static const char res[] =
        "ok\tP1 bench\tSNR 33 12.1 kb/s\nfail\tP2 bench\tno link\n"
        "skip\tP4 PA1\tPA not allowed: config pa_allow = no\n..\tP4 bench\t\n"
        "bad line\nok\tP8 PA2\tSNR 21 120.4 kb/s\t63/58\n"
        "skip\tP11 PA2\ttoo strong for RX at this distance\t\n";
    struct fu_ftest t;
    struct fu_ftres r[FU_FT_RES_MAX];
    struct fu_station st;
    struct fu_app a;
    struct fu_action act;

    CHECK(fu_ftest_parse(&t, run) == 0);
    CHECK(t.valid && t.step == 3 && t.steps == 15 && !strcmp(t.role, "A"));
    CHECK(!strcmp(t.step_name, "P4 bench") && !strcmp(t.link, "up"));
    CHECK(!t.pa_both && t.n_skip == 10 && isnan(t.rssi));
    NEAR(t.snr, 23.4);
    CHECK(!strcmp(t.plan, "b+9-PA2 4.6m") && !strcmp(t.txl, "+20") && !t.scan);
    NEAR(t.rx, 35.0);
    CHECK(!fu_ftest_final(&t));
    CHECK(fu_ftest_parse(&t, "{\"state\":\"done\",\"sched\":\"full\"}") == 0 &&
          fu_ftest_final(&t));
    CHECK(fu_ftest_parse(&t, "{\"state\":\"waiting\",\"sched\":\"full\"}") == 0 &&
          !fu_ftest_final(&t));
    CHECK(fu_ftest_parse(&t, "{\"state\":\"x\"}") != 0);
    /* the role fields of the runner; missing = empty or 0 */
    CHECK(fu_ftest_parse(&t, "{\"state\":\"listening\",\"sched\":\"quick\","
                         "\"ft_role\":\"listener\",\"run_no\":3,\"runs_ok\":2,"
                         "\"runs_failed\":1,\"last_outcome\":\"done\","
                         "\"last_run\":\"20261120-101500\",\"txl\":\"2.9W\"}") == 0);
    CHECK(!strcmp(t.state, "listening") && !strcmp(t.ft_role, "listener") &&
          t.run_no == 3 && t.runs_ok == 2 && t.runs_failed == 1 &&
          !strcmp(t.last_outcome, "done") &&
          !strcmp(t.last_run, "20261120-101500") && !strcmp(t.txl, "2.9W") &&
          !fu_ftest_final(&t));
    CHECK(fu_ftest_parse(&t, "{\"state\":\"calling\",\"sched\":\"full\","
                         "\"ft_role\":\"caller\",\"txl\":\"b+9\"}") == 0 &&
          !strcmp(t.ft_role, "caller") && !fu_ftest_final(&t));
    CHECK(fu_ftest_parse(&t, "{\"state\":\"running\",\"sched\":\"full\"}") == 0 &&
          t.ft_role[0] == 0 && t.run_no == 0 && t.runs_ok == 0 &&
          t.runs_failed == 0 && t.last_run[0] == 0);
    /* the listener without the PA: the caller it heard and the callers
     * heard without a run; the caller: its call without a reply */
    CHECK(fu_ftest_parse(&t, "{\"state\":\"answering\",\"sched\":\"quick\","
                         "\"ft_role\":\"listener\",\"pa_local\":false,"
                         "\"heard_n\":2,\"heard_snr\":5.9,"
                         "\"heard_call\":\"N5CALL-C\"}") == 0);
    CHECK(!t.pa_local && t.heard_n == 2 && !strcmp(t.heard_call, "N5CALL-C"));
    NEAR(t.heard_snr, 5.9);
    CHECK(fu_ftest_parse(&t, "{\"state\":\"listening\",\"sched\":\"quick\","
                         "\"heard_snr\":null}") == 0 &&
          isnan(t.heard_snr) && t.heard_n == 0 && t.heard_call[0] == 0 &&
          isnan(t.call_s) && t.call_lv[0] == 0 && !t.call_heard);
    CHECK(fu_ftest_parse(&t, "{\"state\":\"calling\",\"sched\":\"quick\","
                         "\"ft_role\":\"caller\",\"call_s\":252,"
                         "\"call_lv\":\"b+9-2W\",\"call_heard\":false}") == 0 &&
          !strcmp(t.call_lv, "b+9-2W") && !t.call_heard && t.call_s >= FU_FT_NOREPLY_S);
    NEAR(t.call_s, 252.0);
    CHECK(fu_ftest_results(r, FU_FT_RES_MAX, res) == 6);
    CHECK(!strcmp(r[0].v, "ok") && !strcmp(r[1].why, "no link"));
    CHECK(!strcmp(r[3].v, "..") && r[3].why[0] == '\0' && r[3].rx[0] == '\0');
    CHECK(!strcmp(r[4].rx, "63/58") && !strcmp(r[4].why, "SNR 21 120.4 kb/s"));
    {
        /* a result line fits the LCD: name (8) + space + text */
        char line[64];

        fu_ftres_text(&r[4], line, sizeof(line));
        CHECK(!strcmp(line, "63/58 SNR 21 12"));
        CHECK(strlen(line) <= FU_FT_LINE_W - 9);
        fu_ftres_text(&r[5], line, sizeof(line));
        CHECK(!strncmp(line, "too strong", 10) && strlen(line) <= FU_FT_LINE_W - 9);
    }
    CHECK(fu_ftest_results(r, 2, res) == 2);
    {
        /* the screen list: passed steps first, then failed, then not run,
         * the skips as one line per reason */
        static const char flat[] =
            "skip\tP1 bench\ttoo weak to link\t0/0\n"
            "skip\tP2 bench\ttoo weak to link\t0/0\n"
            "ok\tP11 2W\tSNR 30 146.0 kb/s PER 2%\t30/28\n"
            "fail\tP11 50mW\tno link\t40/40\n"
            "skip\tP4 50mW\tnot in the time budget\t\n"
            "ok\tP1 1W\tSNR 27 9.0 kb/s\t25/30\n"
            "..\tP2 2W\t\t34/34\n";
        struct fu_ftres in[16], v[16];
        char line[64];
        int n = fu_ftest_results(in, 16, flat), fp = -1;
        int m = fu_ftres_view(in, n, v, 16, &fp);

        CHECK(m == 6 && fp == 3);
        CHECK(!strcmp(v[0].name, "P11 2W") && !strcmp(v[0].why, "30dB 146k 2%"));
        CHECK(!strcmp(v[1].name, "P1 1W") && !strcmp(v[1].why, "27dB 9.0k"));
        CHECK(!strcmp(v[2].v, "fail") && !strcmp(v[2].why, "no link") && !v[2].rx[0]);
        CHECK(!strcmp(v[3].v, "..") && !strcmp(v[3].rx, "34/34"));
        CHECK(!strcmp(v[4].name, "2 skip") && !strcmp(v[4].why, "too weak"));
        CHECK(!strcmp(v[5].name, "1 skip") && !strcmp(v[5].why, "no time"));
        fu_ftres_text(&v[0], line, sizeof(line));
        CHECK(!strcmp(line, "30dB 146k 2%") && strlen(line) <= FU_FT_LINE_W - 9);
    }
    {
        /* full and all: the goodput without and with aggregation; a text
         * longer than the line drops the "k", then the "dB" */
        static const char pair[] =
            "ok\tP10 2W\tSNR 14 118/163k PER 1%\t30/28\n"
            "ok\tP10 1W\tSNR 12 118/163k\t30/28\n"
            "ok\tP1 1W\tSNR 27 4.3/9.4k\t25/30\n"
            "ok\tP11 50mW\tSNR 11 118/163k PER 12%\t25/30\n"
            "ok\tP11 2W\tSNR 33 1600/2100k PER 3%\t25/30\n";
        struct fu_ftres in[8], v[8];
        int n = fu_ftest_results(in, 8, pair);
        int m = fu_ftres_view(in, n, v, 8, NULL);

        CHECK(m == 5);
        CHECK(!strcmp(v[0].why, "14dB 118/163 1%"));
        CHECK(!strcmp(v[4].why, "33 1600/2100 3%"));
        CHECK(!strcmp(v[1].why, "12dB 118/163k"));
        CHECK(!strcmp(v[2].why, "27dB 4.3/9.4k"));
        CHECK(!strcmp(v[3].why, "11 118/163 12%"));
        for (int i = 0; i < m; i++)
            CHECK(strlen(v[i].why) <= FU_FT_LINE_W - 9);
    }

    memset(&st, 0, sizeof(st));
    fu_app_init(&a);
    CHECK(a.ft_pa_conf == -1);
    {
        /* every item of the TEST menu fits a line of the LCD */
        char b[32];

        for (int i = 0; i < TI_N; i++) {
            fu_test_item_text(&a, i, b, sizeof(b));
            CHECK(strlen(b) <= 24 && b[0]);
        }
    }
    tab(&a, &st, FS_TEST, &act);
    a.test_sel = TI_FIELD;
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_FT_MENU && a.ft_sched == 0);
    press(&a, &st, FK_ESC, &act);
    CHECK(a.screen == FS_TEST);
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    /* the role screen: CALLER by default */
    CHECK(a.screen == FS_FT_ROLE && a.ft_role_sel == 1 && !a.ft_listener);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_FT_ASK && a.ft_sched == 1 && a.ft_ask_sel == 0);
    press(&a, &st, FK_ESC, &act);          /* cancel: nothing starts */
    CHECK(a.screen == FS_TEST && act.type == FA_NONE && !a.ft_active);
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_5, &act);            /* not an answer */
    press(&a, &st, FK_0, &act);            /* no shortcut either */
    CHECK(a.screen == FS_FT_ASK && act.type == FA_NONE);
    press(&a, &st, FK_DOWN, &act);         /* "No: start without PA" */
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_FT_START && act.value == 1 && a.ft_active);
    CHECK(a.screen == FS_FT_RUN && fu_ft_running(&a) && fu_test_owns_radio(&a));
    fu_ftest_parse(&a.ft, run);
    a.ft_nres = fu_ftest_results(a.ftres, FU_FT_RES_MAX, res);
    /* keys never stop it; scrolling only shows */
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_FT_KEY && a.screen == FS_FT_RUN);
    press(&a, &st, FK_HASH, &act);
    CHECK(act.type == FA_FT_KEY);
    press(&a, &st, FK_DOWN, &act);
    CHECK(act.type == FA_NONE && a.ft_scroll == 1);
    press(&a, &st, FK_DOWN, &act);
    CHECK(a.ft_scroll == 2);               /* 6 lines, 3 shown */
    /* the PA test cannot start meanwhile */
    fu_ftest_parse(&a.ft, "{\"state\":\"stopped\",\"sched\":\"quick\"}");
    CHECK(!fu_ft_running(&a));
    /* the result screen is still open, but fartd.service is back: the
     * transmitter follows the link again */
    CHECK(a.ft_active && !fu_test_owns_radio(&a));
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_TEST && !a.ft_active);
    /* antenna confirmed: FU_FT_ANTENNA + schedule (DOWN twice from
     * full: all, then quick) */
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_FT_START && act.value == FU_FT_ANTENNA);
    press(&a, &st, FK_9, &act);
    CHECK(act.type == FA_FT_KEY && a.screen == FS_FT_RUN);
    /* the third schedule: all (UP from quick), antenna confirmed */
    fu_ftest_parse(&a.ft, "{\"state\":\"stopped\",\"sched\":\"quick\"}");
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_ENTER, &act);
    a.ft_sched = 0;
    press(&a, &st, FK_UP, &act);
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_FT_ASK && a.ft_sched == 2);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_FT_START && act.value == 2 + FU_FT_ANTENNA &&
          !strcmp(fu_ft_sched_name[act.value % FU_FT_ANTENNA], "all"));
    fu_ftest_parse(&a.ft, "{\"state\":\"stopped\",\"sched\":\"all\"}");
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_TEST);

    /* The role screen: UP/DOWN moves, ESC back to the schedule, ENTER
     * takes it; the next start proposes the role chosen last. */
    a.ft_sched = 0;
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_FT_ROLE && a.ft_role_sel == 1);
    press(&a, &st, FK_UP, &act);
    CHECK(a.screen == FS_FT_ROLE && a.ft_role_sel == 0);
    press(&a, &st, FK_DOWN, &act);
    CHECK(a.ft_role_sel == 1);
    press(&a, &st, FK_DOWN, &act);
    CHECK(a.ft_role_sel == 0);
    press(&a, &st, FK_7, &act);            /* no hidden keys */
    CHECK(a.screen == FS_FT_ROLE && act.type == FA_NONE && a.ft_role_sel == 0);
    press(&a, &st, FK_ESC, &act);
    CHECK(a.screen == FS_FT_MENU && act.type == FA_NONE && !a.ft_listener);
    press(&a, &st, FK_ENTER, &act);        /* not taken: CALLER again */
    CHECK(a.screen == FS_FT_ROLE && a.ft_role_sel == 1);
    press(&a, &st, FK_DOWN, &act);         /* LISTENER */
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_FT_ASK && a.ft_listener);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_FT_START &&
          act.value == 0 + FU_FT_ANTENNA + FU_FT_LISTENER &&
          (act.value & FU_FT_LISTENER) &&
          !strcmp(fu_ft_sched_name[(act.value % FU_FT_ANTENNA) % FU_FT_SCHEDS],
                  "quick"));
    /* the listener states run: keys do not stop the test */
    fu_ftest_parse(&a.ft, "{\"state\":\"listening\",\"sched\":\"quick\","
                   "\"ft_role\":\"listener\"}");
    CHECK(fu_ft_running(&a));
    press(&a, &st, FK_ESC, &act);
    CHECK(act.type == FA_FT_KEY && a.screen == FS_FT_RUN);
    fu_ftest_parse(&a.ft, "{\"state\":\"answering\",\"sched\":\"quick\"}");
    CHECK(fu_ft_running(&a));
    fu_ftest_parse(&a.ft, "{\"state\":\"calling\",\"sched\":\"quick\"}");
    CHECK(fu_ft_running(&a));
    fu_ftest_parse(&a.ft, "{\"state\":\"stopped\",\"sched\":\"quick\"}");
    CHECK(!fu_ft_running(&a));
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_TEST);
    /* the next start proposes LISTENER; without the antenna, as caller */
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_FT_ROLE && a.ft_role_sel == 0);
    press(&a, &st, FK_UP, &act);           /* CALLER */
    press(&a, &st, FK_ENTER, &act);
    CHECK(!a.ft_listener);
    press(&a, &st, FK_DOWN, &act);         /* no antenna */
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_FT_START && act.value == 0 &&
          !(act.value & FU_FT_LISTENER) && !(act.value & FU_FT_ANTENNA));
    /* ESC of the antenna question still cancels to TEST */
    fu_ftest_parse(&a.ft, "{\"state\":\"stopped\",\"sched\":\"quick\"}");
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_FT_ASK);
    press(&a, &st, FK_ESC, &act);
    CHECK(a.screen == FS_TEST && !a.ft_active);
}

/* Parsers and rules of radio.c. */
static void test_radio(void)
{
    struct fu_levels l;
    struct fu_profile p[FU_PROFILES_MAX];
    struct fu_radio r;
    struct fu_uiconf u;
    struct fu_search srch;
    struct fu_cfo_avg cfo;
    double off[FU_SEARCH_MAX], corr = 0;
    char b[1024];

    /* "txpower" of fartd */
    CHECK(fu_levels_parse(&l, "ok\ntxpower.index=1\ntxpower.name=b+9\n"
        "txpower.pa_allow=1\ntxpower.pa_max_drive_db=-20.5\n"
        "level index=0 name=-63dBm* pa=0 dbm=-63.0 allowed=1 calibrated=0 "
        "estimated=1 drive_db=-16.5\n"
        "level index=1 name=2W pa=1 dbm=33.4 allowed=1 calibrated=1 "
        "estimated=0 drive_db=-20.5\n"
        "level index=2 name=2.9W pa=1 dbm=34.6 allowed=0 calibrated=1 "
        "estimated=0 drive_db=-18.5\n") == 0);
    CHECK(l.n == 3 && l.cur == 1 && l.pa_allow && l.pa_max_drive_db == -20.5);
    CHECK(!strcmp(l.lv[2].name, "2.9W") && l.lv[2].pa && !l.lv[2].allowed);
    CHECK(fu_level_refusal(&l, 0) == NULL && fu_level_refusal(&l, 1) == NULL);
    CHECK(!strcmp(fu_level_refusal(&l, 2), "drive limit"));
    l.pa_allow = false;
    CHECK(!strcmp(fu_level_refusal(&l, 2), "PA not allowed"));
    CHECK(fu_levels_parse(&l, "error: x\n") == -1);

    /* the CAL mark: status.txdc_state of fartd */
    CHECK(fu_cal_state("track") == FU_CAL_OK);
    CHECK(fu_cal_state("none") == FU_CAL_STALE && fu_cal_state("boot") ==
          FU_CAL_STALE && fu_cal_state("converge") == FU_CAL_STALE);
    CHECK(fu_cal_state("off") == FU_CAL_OFF);
    CHECK(fu_cal_state("") == FU_CAL_UNKNOWN);     /* an older fartd */

    /* "profiles" of fartd, and the built-in bandwidths */
    CHECK(fu_profiles_parse(p, FU_PROFILES_MAX, "ok\nprofile id=1 name=gmsk-25k-r34 "
          "sample_rate=62500 occupied_bw_hz=21484\nprofile id=7 name=qpsk-110k-r12 "
          "sample_rate=250000 occupied_bw_hz=110290\n") == 2);
    CHECK(fu_profile_bw(p, 2, 7) == 110290 && fu_profile_bw(p, 0, 3) == 22330 &&
          fu_profile_bw(p, 0, 1) == 21484 && fu_profile_bw(p, 0, 2) == 22330);
    CHECK(fu_profile_rate(p, 2, 1) == 62500 && fu_profile_rate(p, 0, 10) == 250000 &&
          fu_profile_rate(p, 0, 4) == 62500 && fu_profile_rate(p, 0, 6) == 62500 &&
          fu_profile_rate(p, 0, 7) == 250000);

    /* the file that fartd.ini includes */
    fu_radio_init(&r);
    r.center_hz = 435000000;
    r.corr_hz = -350;
    r.profile = 2;
    fu_radio_ini_text(&r, b, sizeof(b));
    CHECK(strstr(b, "[radio]\ncenter_hz = 435000000\nfreq_corr_hz = -350\n"));
    CHECK(strstr(b, "[phy]\nprofile = 2\n") && !strstr(b, "[txpower]"));
    fu_radio_init(&r);
    fu_radio_ini_parse(&r, b);
    CHECK(r.center_hz == 435000000 && r.corr_hz == -350 && r.profile == 2 &&
          r.txidx == -1);
    fu_radio_ini_parse(&r, "[txpower]\nindex = 3 # bench\n[phy]\nprofile=4\n");
    CHECK(r.txidx == 3 && r.profile == 4 && r.center_hz == 435000000);
    /* the PA lock: [txpower] pa_allow, also without a start level */
    CHECK(r.pa_allow == -1);
    r.pa_allow = 0;
    r.txidx = -1;
    fu_radio_ini_text(&r, b, sizeof(b));
    CHECK(strstr(b, "[txpower]\npa_allow = no\n") && !strstr(b, "index ="));
    /* the TX level is never written: fartd keeps the level chosen last
     * (index = last), an index here would replace it */
    r.txidx = 2;
    r.pa_allow = 1;
    fu_radio_ini_text(&r, b, sizeof(b));
    CHECK(strstr(b, "[txpower]\npa_allow = yes\n") && !strstr(b, "index"));
    fu_radio_init(&r);
    fu_radio_ini_parse(&r, b);
    CHECK(r.pa_allow == 1 && r.txidx == -1);

    /* band: 430 to 440 MHz with the signal inside */
    CHECK(fu_band_ok(438.1e6, 21484, 430e6, 440e6));
    CHECK(fu_band_ok(430.011e6, 21484, 430e6, 440e6));
    CHECK(!fu_band_ok(430.010e6, 21484, 430e6, 440e6));
    CHECK(!fu_band_ok(439.95e6, 110290, 430e6, 440e6));

    /* tune: the peer is 412 Hz above our receiver -> correction up */
    CHECK(fu_tune_corr(-100, 412.4) == 312);
    CHECK(fu_tune_here(0x5a1e, 0x2b40) && !fu_tune_here(0x2b40, 0x5a1e));
    fu_cfo_reset(&cfo, 7);
    CHECK(isnan(fu_cfo_mean(&cfo)));
    fu_cfo_add(&cfo, 10, 400);
    fu_cfo_add(&cfo, 10, 900);          /* same frame: not counted */
    fu_cfo_add(&cfo, 11, 500);
    CHECK(cfo.n == 2 && fu_cfo_mean(&cfo) == 450);
    for (int i = 0; i < 20; i++)
        fu_cfo_add(&cfo, 20 + i, 100);
    CHECK(cfo.n == FU_CFO_N && fu_cfo_mean(&cfo) == 100);

    /* search: steps through the offsets until a frame of the peer */
    CHECK(fu_search_offsets(off, FU_SEARCH_MAX, "0, 2000, -2000, 4000, -4000") == 5);
    CHECK(off[2] == -2000 && fu_search_offsets(off, FU_SEARCH_MAX, "1,x") == -1);
    CHECK(fu_search_offsets(off, FU_SEARCH_MAX, "") == -1);
    fu_search_offsets(off, FU_SEARCH_MAX, "0, 2000, -2000");
    fu_search_start(&srch, off, 3, -100, 4, 10.0, -1);
    CHECK(srch.on && fu_search_corr(&srch) == -100);
    CHECK(!fu_search_tick(&srch, 13.0, -1, &corr));
    CHECK(fu_search_tick(&srch, 14.0, -1, &corr) && corr == 1900);
    CHECK(fu_search_tick(&srch, 18.0, -1, &corr) && corr == -2100);
    CHECK(fu_search_tick(&srch, 22.0, -1, &corr) && corr == -100 &&
          srch.rounds == 1);
    CHECK(!fu_search_tick(&srch, 23.0, 5, &corr) && srch.found && !srch.on);
    CHECK(fu_search_corr(&srch) == -100);
    /* a peer still in the table (old frames) is found only by a new frame */
    fu_search_start(&srch, off, 3, 0, 4, 0.0, 40);
    CHECK(!fu_search_tick(&srch, 1.0, 40, &corr) && srch.on);
    CHECK(fu_search_tick(&srch, 4.0, 40, &corr) && corr == 2000);
    CHECK(!fu_search_tick(&srch, 5.0, 41, &corr) && srch.found);
    CHECK(fu_search_corr(&srch) == 2000);

    /* pitch: log scale, 300 to 2400 Hz, clamped */
    NEAR(fu_tone_pitch(-110, false), 300);
    NEAR(fu_tone_pitch(-10, false), 2400);
    NEAR(fu_tone_pitch(-200, false), 300);
    NEAR(fu_tone_pitch(20, true), sqrt(300.0 * 2400.0));
    CHECK(fu_tone_pitch(-60, false) > fu_tone_pitch(-61, false));
    CHECK(fu_tone_pitch(NAN, true) == 0);

    /* speaker level: the volume of SET scales the samples, 0 % is exact
     * silence, the path is fixed (field-test.py uses the same numbers) */
    CHECK(fu_sound_amp(0) == 0 && fu_sound_amp(-5) == 0);
    NEAR(fu_sound_amp(100), FU_SOUND_PEAK);
    NEAR(fu_sound_amp(150), FU_SOUND_PEAK);
    NEAR(fu_sound_amp(60), 0.36);
    NEAR(20 * log10(fu_sound_amp(50) / fu_sound_amp(100)), 20 * log10(0.5));
    for (int v = 1; v <= 100; v++)
        CHECK(fu_sound_amp(v) > fu_sound_amp(v - 1));
    {
        char path[300];

        fu_speaker_path_cmds(path, sizeof(path));
        CHECK(strstr(path, "sset 'DAC Left Input' 'Left Data'\n") &&
              strstr(path, "sset 'DAC' 127\n") &&
              strstr(path, "sset 'Output Left From Left DAC' on\n") &&
              strstr(path, "sset 'Speaker' on\n") &&
              strstr(path, "sset 'Speaker Driver' 1 on\n") &&
              strstr(path, "sset 'Speaker Analog' 127\n"));
    }

    /* key guard: presses during a burst and up to 50 ms after it */
    /* last burst: from 100.000 to 100.040, answer at 100.100 */
    CHECK(fu_guard_drop(100.020, 100.100, false, 100, 60, 50));
    CHECK(fu_guard_drop(100.085, 100.100, false, 100, 60, 50));
    CHECK(!fu_guard_drop(100.095, 100.100, false, 100, 60, 50));
    CHECK(fu_guard_drop(99.997, 100.100, false, 100, 60, 50));
    CHECK(!fu_guard_drop(99.990, 100.100, false, 100, 60, 50));
    /* on air now since 100.080 */
    CHECK(fu_guard_drop(100.090, 100.100, true, 20, -1, 50));
    CHECK(!fu_guard_drop(100.050, 100.100, true, 20, -1, 50));
    CHECK(!fu_guard_drop(100.0, 100.1, false, -1, -1, 50));

    /* the radio keys of the rate of a profile (field-test.py make_ini) */
    {
        static const char ini[] =
            "[radio]\nbackend = linht-hwd   # comment\nradio_rate = 125000\n"
            "ctl_cmd = /opt/fart/bin/fart-linht-ctl --freq %f --rate 125 "
            "--lna 48 --tx-bw-hz %b\n[phy]\nprofile = 1\n"
            "include = -/etc/fart/radio.ini\n";
        char v[64];

        CHECK(fu_ini_get(ini, "radio", "backend", v, sizeof(v)) &&
              !strcmp(v, "linht-hwd"));
        CHECK(fu_ini_get(ini, "phy", "profile", v, sizeof(v)) && !strcmp(v, "1"));
        CHECK(!fu_ini_get(ini, "phy", "backend", v, sizeof(v)));
        {
            struct fu_radio q;
            char txt[1024];

            /* SET, Backend: [radio] backend of radio.ini, read back, and
             * the backend of the rate keys */
            fu_radio_init(&q);
            q.center_hz = 438.1e6;
            snprintf(q.backend, sizeof(q.backend), "linht-m33");
            fu_radio_ini_text(&q, txt, sizeof(txt));
            CHECK(fu_ini_get(txt, "radio", "backend", v, sizeof(v)) &&
                  !strcmp(v, "linht-m33"));
            fu_radio_init(&q);
            fu_radio_ini_parse(&q, txt);
            CHECK(!strcmp(q.backend, "linht-m33"));
            snprintf(q.backend, sizeof(q.backend), "virtual");
            CHECK(fu_radio_rate_keys(&q, 250000, ini) == 0 && !q.rate_set);
        }
        fu_radio_init(&r);
        r.center_hz = 438.1e6;
        r.profile = 8;
        CHECK(fu_radio_rate_keys(&r, 250000, ini) == 0 && r.rate_set);
        CHECK(r.radio_rate == 250000 && r.block_len == 256);
        CHECK(!strcmp(r.ctl_cmd, "/opt/fart/bin/fart-linht-ctl --freq %f "
                      "--rate 250 --lna 48 --tx-bw-hz %b"));
        fu_radio_ini_text(&r, b, sizeof(b));
        CHECK(strstr(b, "radio_rate = 250000\nblock_len = 256\n"
                        "ctl_cmd = /opt/fart/bin/"
                        "fart-linht-ctl --freq %f --rate 250 "));
        CHECK(!strstr(b, "period"));
        CHECK(strstr(b, "[phy]\nprofile = 8\n"));
        /* the 350 kHz profiles */
        CHECK(fu_radio_rate_keys(&r, 500000, ini) == 0 && r.rate_set &&
              r.radio_rate == 500000 && r.block_len == 256 &&
              strstr(r.ctl_cmd, "--rate 500 "));
        /* the rate of fartd.ini: no keys, fartd.ini stays the place */
        r.profile = 2;
        CHECK(fu_radio_rate_keys(&r, 62500, ini) == 0 && !r.rate_set);
        fu_radio_ini_text(&r, b, sizeof(b));
        CHECK(!strstr(b, "radio_rate") && !strstr(b, "ctl_cmd"));
        /* a 110 kHz fartd.ini and a 25 kHz profile */
        CHECK(fu_radio_rate_keys(&r, 62500, "[radio]\nradio_rate = 250000\n"
              "block_len = 256\nctl_cmd = x --rate 250\n") == 0 &&
              r.rate_set && r.radio_rate == 125000 && r.block_len == 64 &&
              !strcmp(r.ctl_cmd, "x --rate 125"));
        /* linht-m33 runs the SX1255 too */
        r.rate_set = false;
        CHECK(fu_radio_rate_keys(&r, 250000, "[radio]\nbackend = linht-m33\n"
                                 "radio_rate = 125000\n") == 0 && r.rate_set &&
              r.radio_rate == 250000);
        /* another backend: nothing */
        CHECK(fu_radio_rate_keys(&r, 250000, "[radio]\nbackend = virtual\n")
              == 0 && !r.rate_set);
        /* a helper without --rate cannot be changed */
        CHECK(fu_radio_rate_keys(&r, 250000, "[radio]\nctl_cmd = x\n") == -1);
        /* the parser does not take the rate keys back */
        fu_radio_init(&r);
        fu_radio_ini_parse(&r, "[radio]\nradio_rate = 250000\n[phy]\nprofile=8\n");
        CHECK(!r.rate_set && r.profile == 8);
    }

    /* the callsign of SET, and the line of fartd.ini that it changes */
    {
        static const char *const ok[] = { "N5CALL", "N5CALL-C", "2N0CALL",
                                          "N0CALL-12", "QQ0A", "0Q1AA" };
        static const char *const bad[] = { "NN", "NN5", "N5CALL-", "N5CALL-ABC",
                                           "n5call", "5CALL", "N5CALLXX",
                                           "NCALL", "N5-CALL", "N5CAL9" };
        char out[512];

        for (size_t i = 0; i < sizeof(ok) / sizeof(ok[0]); i++)
            CHECK(fu_callsign_ok(ok[i]));
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
            CHECK(!fu_callsign_ok(bad[i]));
        CHECK(fu_ini_set("[station]\nname = x\ncallsign = N0CALL            # yours\n"
                         "[mac]\ncallsign_all = no\n", "station", "callsign",
                         "N1CALL", out, sizeof(out)) == 0);
        CHECK(!strcmp(out, "[station]\nname = x\ncallsign = N1CALL            # yours\n"
                           "[mac]\ncallsign_all = no\n"));
        CHECK(fu_ini_set("[mac]\ncallsign = X\n", "station", "callsign", "Y",
                         out, sizeof(out)) == -1);   /* not in [station] */
    }

    /* link.conf: the keys of the UI, set in place */
    {
        struct fu_linkconf lc;
        char out[512];

        fu_linkconf_init(&lc);
        CHECK(!lc.ui_link && !lc.charge);
        fu_linkconf_parse(&lc, "# x\ncharge = yes  # c\nui_link = on\n");
        CHECK(lc.ui_link && lc.charge);
        CHECK(fu_conf_set("a = 1\n# charge = yes\ncharge = no   # keep\n"
                          "dhcp = no\n", "charge", "yes", out, sizeof(out)) == 0);
        CHECK(!strcmp(out, "a = 1\n# charge = yes\ncharge = yes   # keep\n"
                           "dhcp = no\n"));
        CHECK(fu_conf_set("a = 1\n", "ui_link", "no", out, sizeof(out)) == 0 &&
              !strcmp(out, "a = 1\nui_link = no\n"));
        CHECK(fu_conf_set("charger = 1\n", "charge", "no", out, sizeof(out))
              == 0 && !strcmp(out, "charger = 1\ncharge = no\n"));
        CHECK(fu_conf_set("a = 1\n", "ui_link", "no", out, 8) == -1);
    }
#ifdef FU_TEST_LINK_CONF
    /* The installed link.conf: about 3 kB, ui_link near the end. The UI
     * reads it at its start with an 8 kB buffer (a 1 kB one lost
     * ui_link, so a restarted UI saw Laptop net off). */
    {
        static char in[8192], out[8400];
        struct fu_linkconf lc;
        FILE *f = fopen(FU_TEST_LINK_CONF, "r");
        size_t n = f ? fread(in, 1, sizeof(in) - 1, f) : 0;

        if (f)
            fclose(f);
        in[n] = '\0';
        CHECK(n > 1024 && n < sizeof(in) - 1024);
        CHECK(fu_conf_set(in, "ui_link", "yes", out, sizeof(out)) == 0);
        fu_linkconf_init(&lc);
        fu_linkconf_parse(&lc, out);
        CHECK(lc.ui_link && !lc.charge);
    }
#endif

    /* settings of the UI */
    fu_uiconf_init(&u);
    CHECK(u.volume == 60 && !u.tone_snr && u.aim_hello_ms == 500);
    fu_uiconf_parse(&u, "volume = 130\ntone = snr\nsearch_offsets_hz = 0, 3000 \n"
                    "search_dwell_s = 6\naim_hello_ms = 50\n");
    CHECK(u.volume == 100 && u.tone_snr && !strcmp(u.offsets, "0, 3000") &&
          u.dwell_s == 6 && u.aim_hello_ms == 500);
    fu_uiconf_text(&u, b, sizeof(b));
    fu_uiconf_init(&u);
    fu_uiconf_parse(&u, b);
    CHECK(u.volume == 100 && u.tone_snr && u.dwell_s == 6);
    CHECK(u.peer == 0 && u.link_hello_ms == 2000);
    fu_uiconf_parse(&u, "peer = 0x5a1e\nlink_hello_ms = 3000\n");
    fu_uiconf_text(&u, b, sizeof(b));
    fu_uiconf_init(&u);
    fu_uiconf_parse(&u, b);
    CHECK(u.peer == 0x5a1e && u.link_hello_ms == 3000);
}

/* Radio menu, power list, PA question, link screen. */
/* SET: the editor of every row, the power list, the PA question. */
static void test_app_radio(void)
{
    struct fu_station st;
    struct fu_app a;
    struct fu_action act;
    char lab[16], val[24];

    memset(&st, 0, sizeof(st));
    fu_model_parse(&st, reply_all);
    st.valid = true;
    fu_app_init(&a);

    tab(&a, &st, FS_SET, &act);
    CHECK(a.screen == FS_SET && a.set_sel == SR_CALLSIGN);
    fu_set_row_text(&a, &st, SR_CALLSIGN, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(lab, "Callsign") && !strcmp(val, "N5CALL-C"));
    /* the callsign: multi-tap like a phone keypad */
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_TEXT && !strcmp(a.text, "N5CALL-C"));
    CHECK(fu_screen_tab(&a, a.screen) == FS_SET);
    for (int i = 0; i < 8; i++)
        press(&a, &st, FK_LEFT, &act);        /* P1 deletes */
    CHECK(a.text[0] == '\0');
    press(&a, &st, FK_6, &act);
    press(&a, &st, FK_6, &act);               /* M N */
    press(&a, &st, FK_1, &act);               /* 1 */
    press(&a, &st, FK_2, &act);
    press(&a, &st, FK_2, &act);
    press(&a, &st, FK_2, &act);               /* A B C */
    press(&a, &st, FK_RIGHT, &act);           /* P2: the next character */
    press(&a, &st, FK_2, &act);               /* A */
    press(&a, &st, FK_5, &act);
    press(&a, &st, FK_5, &act);
    press(&a, &st, FK_5, &act);               /* J K L */
    press(&a, &st, FK_RIGHT, &act);
    press(&a, &st, FK_5, &act);
    press(&a, &st, FK_5, &act);
    press(&a, &st, FK_5, &act);               /* J K L */
    CHECK(!strcmp(a.text, "N1CALL"));
    press(&a, &st, FK_1, &act);
    press(&a, &st, FK_1, &act);               /* 1 - */
    CHECK(!strcmp(a.text, "N1CALL-"));
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_NONE && a.screen == FS_TEXT &&
          !strcmp(a.toast, "not a callsign"));
    press(&a, &st, FK_RIGHT, &act);
    press(&a, &st, FK_DOWN, &act);            /* picker on the last character */
    CHECK(!strcmp(a.text, "N1CALL9"));         /* "-" back to "9" */
    press(&a, &st, FK_UP, &act);
    press(&a, &st, FK_UP, &act);              /* "-", then around to "A" */
    CHECK(!strcmp(a.text, "N1CALLA"));
    press(&a, &st, FK_LEFT, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_CALLSIGN && !strcmp(a.text, "N1CALL") &&
          a.screen == FS_SET);
    /* a tap of the same key later: a new character */
    fu_text_tap(&a, 2, 200.0);
    fu_text_tap(&a, 2, 201.5);
    CHECK(!strcmp(a.text, "N1CALLAA"));
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_ESC, &act);             /* cancel */
    CHECK(a.screen == FS_SET && act.type == FA_NONE);
    press(&a, &st, FK_DOWN, &act);
    CHECK(a.set_sel == SR_ADDR);
    press(&a, &st, FK_DOWN, &act);
    CHECK(a.set_sel == SR_ROLE);
    /* a peer: the rows of the client and the hotspot are skipped */
    press(&a, &st, FK_DOWN, &act);
    CHECK(a.set_sel == SR_FREQ);
    fu_set_row_text(&a, &st, SR_FREQ, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(lab, "Freq") && !strcmp(val, "438.100"));
    /* frequency in kHz, the band is checked; ESC cancels */
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_EDIT && a.edit_for == ED_FREQ_KHZ &&
          a.edit_value == 438100);
    press(&a, &st, FK_ESC, &act);
    CHECK(a.screen == FS_SET && act.type == FA_NONE);
    press(&a, &st, FK_ENTER, &act);
    a.edit_value = 439995;
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_NONE && !strcmp(a.toast, "signal outside band"));
    press(&a, &st, FK_LEFT, &act);         /* delete a digit */
    CHECK(a.edit_value == 43999);
    a.edit_value = 432500;
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_SET_FREQ && act.value == 432500 && a.screen == FS_SET);

    /* correction: signed with '#', steps of 50 Hz */
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_EDIT && a.edit_for == ED_CORR_HZ && a.edit_value == 0);
    press(&a, &st, FK_3, &act);
    press(&a, &st, FK_5, &act);
    press(&a, &st, FK_0, &act);
    press(&a, &st, FK_HASH, &act);
    press(&a, &st, FK_UP, &act);
    CHECK(a.edit_value == -300);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_SET_CORR && act.value == -300);

    /* profile: a 110 kHz profile from a 25 kHz one is allowed (main.c
     * writes the radio keys of the rate); the band is checked */
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_EDIT && a.edit_for == ED_PROFILE && a.edit_value == 1);
    press(&a, &st, FK_8, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_SET_PROFILE && act.value == 8 && a.screen == FS_SET);
    st.rf_center_hz = 430.02e6;
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_8, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_NONE && !strcmp(a.toast, "too wide here"));
    press(&a, &st, FK_ESC, &act);
    st.rf_center_hz = 438.1e6;
    /* busy: the radio rows wait */
    snprintf(a.busy, sizeof(a.busy), "fartd restarts");
    a.busy_until = 200;
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_SET && !strcmp(a.toast, "fartd restarts"));
    a.busy[0] = '\0';

    /* backend: only the two of the LinHT; linht-m33 only when the unit
     * can run it, and with a profile that it runs */
    press(&a, &st, FK_DOWN, &act);
    CHECK(a.set_sel == SR_BACKEND);
    {
        char blab[24], bval[32];
        unsigned prof = st.profile;

        st.backend[0] = '\0';
        press(&a, &st, FK_ENTER, &act);
        CHECK(a.screen == FS_SET && act.type == FA_NONE &&
              !strcmp(a.toast, "set in fartd.ini"));
        snprintf(st.backend, sizeof(st.backend), "linht-hwd");
        fu_set_row_text(&a, &st, SR_BACKEND, blab, sizeof(blab), bval, sizeof(bval));
        CHECK(!strcmp(blab, "Backend") && !strcmp(bval, "linht-hwd"));
        CHECK(!strcmp(fu_backend_short("linht-hwd"), "hwd") &&
              !strcmp(fu_backend_short("linht-m33"), "m33") &&
              !strcmp(fu_backend_short("alsa"), ""));
        snprintf(a.m33_why, sizeof(a.m33_why), "no m33-shm region");
        press(&a, &st, FK_ENTER, &act);
        CHECK(a.screen == FS_CHOOSE && a.choose_for == CH_BACKEND &&
              a.choose_sel == FU_BACKEND_HWD && !strcmp(fu_choose_title(&a), "RADIO BACKEND"));
        fu_choose_item(&a, FU_BACKEND_M33, bval, sizeof(bval));
        CHECK(!strcmp(bval, "linht-m33: n/a"));
        press(&a, &st, FK_ENTER, &act);
        CHECK(a.screen == FS_SET && act.type == FA_NONE); /* the same backend */
        press(&a, &st, FK_ENTER, &act);
        press(&a, &st, FK_DOWN, &act);
        press(&a, &st, FK_ENTER, &act);
        CHECK(a.screen == FS_CHOOSE && act.type == FA_NONE &&
              !strcmp(a.toast, "no m33-shm region"));
        a.m33_why[0] = '\0';
        fu_choose_item(&a, FU_BACKEND_M33, bval, sizeof(bval));
        CHECK(!strcmp(bval, "linht-m33: M33, P1-6"));
        /* a 110 kHz profile: the highest 25 kHz one on linht-m33, the same
         * one on linht-hwd */
        st.profile = 8;
        CHECK(fu_backend_profile(&a, &st, FU_BACKEND_M33) == 6);
        CHECK(fu_backend_profile(&a, &st, FU_BACKEND_HWD) == 8);
        st.profile = 3;
        CHECK(fu_backend_profile(&a, &st, FU_BACKEND_M33) == 3);
        press(&a, &st, FK_ENTER, &act);
        CHECK(act.type == FA_SET_BACKEND && act.value == FU_BACKEND_M33 && a.screen == FS_SET);
        /* back from linht-m33 */
        snprintf(st.backend, sizeof(st.backend), "linht-m33");
        press(&a, &st, FK_ENTER, &act);
        CHECK(a.choose_sel == FU_BACKEND_M33);
        press(&a, &st, FK_UP, &act);
        press(&a, &st, FK_ENTER, &act);
        CHECK(act.type == FA_SET_BACKEND && act.value == FU_BACKEND_HWD);
        snprintf(st.backend, sizeof(st.backend), "linht-hwd");
        st.profile = prof;
    }

    /* power: the list; a PA level asks for the antenna once */
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_POWER_LIST && a.screen == FS_CHOOSE &&
          a.choose_for == CH_POWER);
    fu_levels_parse(&a.levels, "ok\ntxpower.index=0\ntxpower.pa_allow=1\n"
        "txpower.pa_max_drive_db=-20.5\n"
        "level index=0 name=bench pa=0 allowed=1 drive_db=-16.5\n"
        "level index=1 name=2W pa=1 allowed=1 drive_db=-20.5\n"
        "level index=2 name=2.9W pa=1 allowed=0 drive_db=-18.5\n");
    press(&a, &st, FK_UP, &act);
    CHECK(a.choose_sel == 2);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_NONE && !strcmp(a.toast, "drive limit") &&
          a.screen == FS_CHOOSE);
    press(&a, &st, FK_UP, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_NONE && a.screen == FS_CONFIRM &&
          a.confirm_for == CF_PA_LEVEL);
    press(&a, &st, FK_ESC, &act);
    CHECK(a.screen == FS_SET && !a.pa_confirmed);
    press(&a, &st, FK_ENTER, &act);
    a.choose_sel = 1;
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_SET_POWER && act.value == 1 && a.pa_confirmed &&
          a.screen == FS_SET);
    press(&a, &st, FK_ENTER, &act);
    a.choose_sel = 1;
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_SET_POWER && a.screen == FS_SET);   /* no question */
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_ESC, &act);                            /* cancel */
    CHECK(a.screen == FS_SET && act.type == FA_NONE);

    /* PA lock: one state, open only when the field test and fartd
     * both allow the PA */
    press(&a, &st, FK_DOWN, &act);
    CHECK(a.set_sel == SR_PA);
    CHECK(fu_pa_lock_state(&a) == FU_PA_LOCKED);   /* nothing known */
    a.ft_pa_conf = 1;
    CHECK(fu_pa_lock_state(&a) == FU_PA_LOCKED);   /* fartd unknown */
    a.fartd_pa = 0;
    CHECK(fu_pa_lock_state(&a) == FU_PA_LOCKED);
    fu_set_row_text(&a, &st, SR_PA, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(lab, "PA lock") && !strcmp(val, "locked"));
    a.fartd_pa = 1;
    CHECK(fu_pa_lock_state(&a) == FU_PA_OPEN);
    fu_set_row_text(&a, &st, SR_PA, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(val, "open"));
    /* locking is immediate */
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_PA_LOCK && act.value == 0 && a.screen == FS_SET);
    a.ft_pa_conf = 0;
    a.fartd_pa = 0;
    CHECK(fu_pa_lock_state(&a) == FU_PA_LOCKED &&
          !strcmp(fu_pa_lock_name(FU_PA_LOCKED), "locked"));
    /* unlocking: ENTER alone does nothing, ESC cancels */
    a.pa_confirmed = false;
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_PA_HOLD && act.type == FA_NONE);
    CHECK(fu_screen_tab(&a, a.screen) == FS_SET);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_PA_HOLD && act.type == FA_NONE);
    press(&a, &st, FK_ESC, &act);
    CHECK(a.screen == FS_SET && act.type == FA_NONE && a.toast[0]);
    CHECK(!fu_app_enter_held(&a, 100));       /* not on the hold screen */
    /* held: the antenna question; ESC keeps the lock */
    press(&a, &st, FK_ENTER, &act);
    CHECK(fu_app_enter_held(&a, 100));
    CHECK(a.screen == FS_CONFIRM && a.confirm_for == CF_PA_UNLOCK);
    press(&a, &st, FK_ESC, &act);
    CHECK(a.screen == FS_SET && act.type == FA_NONE && !a.pa_confirmed);
    /* ENTER: unlock, and the antenna counts for the PA levels */
    press(&a, &st, FK_ENTER, &act);
    fu_app_enter_held(&a, 100);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_PA_LOCK && act.value == 1 && a.pa_confirmed &&
          a.screen == FS_SET);
    a.ft_pa_conf = 1;
    a.fartd_pa = 1;
    CHECK(fu_pa_lock_state(&a) == FU_PA_OPEN);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_PA_LOCK && act.value == 0);

    /* Link: the same as the PTT held, after a question; "no" first */
    press(&a, &st, FK_DOWN, &act);
    CHECK(a.set_sel == SR_LINK);
    fu_set_row_text(&a, &st, SR_LINK, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(lab, "Link") && !strcmp(val, "off"));
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_CHOOSE && a.choose_for == CH_LINK &&
          a.choose_sel == 0 && act.type == FA_NONE);
    CHECK(!strcmp(fu_choose_title(&a), "LINK ON?"));
    CHECK(fu_screen_tab(&a, a.screen) == FS_SET);
    fu_choose_item(&a, 0, val, sizeof(val));
    CHECK(!strcmp(val, "no"));
    fu_choose_item(&a, 1, val, sizeof(val));
    CHECK(!strcmp(val, "yes, link on"));
    press(&a, &st, FK_ENTER, &act);                   /* "no" */
    CHECK(a.screen == FS_SET && act.type == FA_NONE);
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_ESC, &act);                     /* cancel */
    CHECK(a.screen == FS_SET && act.type == FA_NONE);
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_LINK && act.value == 1 && a.screen == FS_SET);
    a.link.on = true;                                 /* main.c did it */
    fu_set_row_text(&a, &st, SR_LINK, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(val, "on"));
    press(&a, &st, FK_ENTER, &act);
    CHECK(!strcmp(fu_choose_title(&a), "LINK OFF?"));
    fu_choose_item(&a, 1, val, sizeof(val));
    CHECK(!strcmp(val, "yes, link off"));
    /* the PTT switches it meanwhile: still what the question said */
    a.link.on = false;
    press(&a, &st, FK_UP, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_LINK && act.value == 0);
    /* not while the field test runs, like the PTT */
    a.ft_active = true;
    a.ft.valid = true;
    snprintf(a.ft.state, sizeof(a.ft.state), "listening");
    CHECK(fu_app_link_locked(&a));
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_SET && act.type == FA_NONE &&
          !strcmp(a.toast, "test in progress"));
    a.ft_active = false;
    a.ft.valid = false;
    CHECK(!fu_app_link_locked(&a));

    /* tone volume, tone source, aim interval: ui.conf */
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.edit_for == ED_VOLUME && a.edit_value == 60);
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_UICONF && a.uc.volume == 50);
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_CHOOSE && a.choose_for == CH_TONE);
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_UICONF && a.uc.tone_snr);
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.edit_for == ED_AIM_MS && a.edit_value == 500);
    press(&a, &st, FK_UP, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_UICONF && a.uc.aim_hello_ms == 600);
    press(&a, &st, FK_DOWN, &act);
    CHECK(a.set_sel == SR_BACKLIGHT);
    /* link mode keys: link.conf */
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.choose_for == CH_LINKNET && a.choose_sel == 0);
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_LINKCONF && a.lc.ui_link);
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.choose_for == CH_CHARGE);
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_LINKCONF && a.lc.charge);
    fu_set_row_text(&a, &st, SR_CHARGE, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(val, "charge"));
    /* the last row, then around to the first */
    press(&a, &st, FK_DOWN, &act);
    CHECK(a.set_sel == SR_SEARCH);
    /* shown only, the label and the note say what it is */
    fu_set_row_text(&a, &st, SR_SEARCH, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(lab, "Search offs") && !strcmp(val, "0,2,-2,4,-4kHz"));
    {
        char t[16];

        fu_search_text("0, 1500, -1500, 3000, -3000, 6000, -6000", t, sizeof(t));
        CHECK(!strcmp(t, "7x up to 6kHz"));
        fu_search_text("0, 500", t, sizeof(t));
        CHECK(!strcmp(t, "0,0.5kHz"));
        fu_search_text("x", t, sizeof(t));
        CHECK(!strcmp(t, "--"));
    }
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_NONE && a.screen == FS_SET &&
          !strcmp(a.toast, "change in ui.conf (Hz)"));
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_DOWN, &act);
    CHECK(a.set_sel == SR_KEY);
    press(&a, &st, FK_DOWN, &act);
    CHECK(a.set_sel == SR_CALLSIGN);
    /* no fartd: the radio rows wait, the UI rows work */
    st.valid = false;
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_SET && !strcmp(a.toast, "no fartd"));
}

/* Link state, PTT, LED. */
static void test_link(void)
{
    struct fu_link l;
    struct fu_neighbour p;
    struct fu_app a;
    struct fu_action act;

    memset(&p, 0, sizeof(p));
    p.addr = 2;
    p.snr_db = 20;
    p.last_heard_s = 1;
    p.rx_frames = 10;
    fu_link_init(&l);
    CHECK(!fu_link_update(&l, &p, 1, 0) && l.state == FL_OFF);
    CHECK(!strcmp(fu_link_name(FL_OFF), "OFF") &&
          !strcmp(fu_link_name(FL_FOUND), "CONNECTING"));
    CHECK(fu_link_snr_min(1) == 7 && fu_link_snr_min(11) == 21 &&
          fu_link_snr_min(2) == 8 && fu_link_snr_min(8) == 8 &&
          fu_link_snr_min(13) == 27);
    /* on: searching until the peer is heard */
    fu_link_set(&l, true, 10);
    CHECK(l.state == FL_SEARCH);
    CHECK(!fu_link_update(&l, NULL, 1, 11) && l.state == FL_SEARCH);
    p.last_heard_s = 40;
    fu_link_update(&l, &p, 1, 12);
    CHECK(l.state == FL_SEARCH);
    /* heard: connecting; the probe is due at once */
    p.last_heard_s = 1;
    CHECK(fu_link_update(&l, &p, 1, 13) && l.state == FL_FOUND);
    CHECK(fu_link_probe_due(&l, 13));
    l.t_probe = 13;
    CHECK(!fu_link_probe_due(&l, 15) && fu_link_probe_due(&l, 17));
    /* the echo: active */
    fu_link_answer(&l, true, 14);
    CHECK(fu_link_update(&l, &p, 1, 14) && l.state == FL_LINK);
    CHECK(!fu_link_probe_due(&l, 20) && fu_link_probe_due(&l, 23));
    /* SNR: hysteresis of 2 dB below the limit of the profile */
    p.snr_db = 6;
    fu_link_update(&l, &p, 1, 15);
    CHECK(l.state == FL_LINK);
    p.snr_db = 4.9;
    fu_link_update(&l, &p, 1, 16);
    CHECK(l.state == FL_FOUND);
    p.snr_db = 6;
    fu_link_update(&l, &p, 1, 17);
    CHECK(l.state == FL_FOUND);
    p.snr_db = 20;
    fu_link_update(&l, &p, 1, 18);
    CHECK(l.state == FL_LINK);
    /* 18 dB is too low for profile 11 (21 dB, 19 with the hysteresis) */
    p.snr_db = 18;
    fu_link_update(&l, &p, 11, 19);
    CHECK(l.state == FL_FOUND);
    fu_link_update(&l, &p, 1, 20);
    p.snr_db = 20;
    /* two probes without an echo: connecting again */
    fu_link_answer(&l, false, 25);
    fu_link_update(&l, &p, 1, 25);
    CHECK(l.state == FL_LINK);
    fu_link_answer(&l, false, 35);
    fu_link_update(&l, &p, 1, 35);
    CHECK(l.state == FL_FOUND);
    fu_link_answer(&l, true, 40);
    fu_link_update(&l, &p, 1, 40);
    CHECK(l.state == FL_LINK);
    /* the answer gets old */
    fu_link_update(&l, &p, 1, 40 + FU_LINK_REV_S + 1);
    CHECK(l.state == FL_FOUND);
    /* not heard for long: searching */
    p.last_heard_s = 31;
    fu_link_update(&l, &p, 1, 80);
    CHECK(l.state == FL_SEARCH);
    /* off */
    fu_link_set(&l, false, 90);
    CHECK(l.state == FL_OFF && !l.on);

    /* LED: off; fast blink while searching; a flash per new frame while
     * connecting; on with an off-blink every 3 s while active */
    fu_link_init(&l);
    CHECK(!fu_led_green(&l, 5) && fu_led_next(&l, 5) < 0);
    fu_link_set(&l, true, 100);
    CHECK(fu_led_green(&l, 100.05) && !fu_led_green(&l, 100.2) &&
          fu_led_green(&l, 100.3));
    NEAR(fu_led_next(&l, 100.05), 0.075);
    p.last_heard_s = 1;
    p.rx_frames = 10;
    fu_link_update(&l, &p, 1, 101);       /* first sight: no flash */
    CHECK(l.state == FL_FOUND && !fu_led_green(&l, 101.01));
    p.rx_frames = 11;
    fu_link_update(&l, &p, 1, 102);
    CHECK(fu_led_green(&l, 102.01) && !fu_led_green(&l, 102.1));
    NEAR(fu_led_next(&l, 102.0), FU_LED_FLASH_S);
    CHECK(fu_led_next(&l, 102.2) < 0);
    fu_link_answer(&l, true, 103);
    fu_link_update(&l, &p, 1, 103);
    CHECK(l.state == FL_LINK);
    CHECK(!fu_led_green(&l, 103.1) && fu_led_green(&l, 103.2) &&
          fu_led_green(&l, 105.9) && !fu_led_green(&l, 106.05));
    NEAR(fu_led_next(&l, 104.0), 2.0);

    /* PTT: link on also without a peer (the strongest heard becomes
     * the peer), off always */
    fu_app_init(&a);
    CHECK(fu_app_ptt(&a, 0, &act) && act.type == FA_LINK && act.value == 1);
    fu_link_set(&a.link, true, 0);
    a.uc.peer = 0;
    CHECK(fu_app_ptt(&a, 0, &act) && act.type == FA_LINK && act.value == 0);
}

/* The laptop network follows the link AND Laptop net, in every order. */
static void test_net(void)
{
    struct fu_app a;
    char b[32];

    /* Laptop net on, then the link on; the link off stops it */
    fu_app_init(&a);
    a.lc.ui_link = true;
    CHECK(fu_net_step(&a, 0) == FU_NET_KEEP);
    CHECK(fu_net_text(&a, 0, b, sizeof(b)) == 0);
    fu_link_set(&a.link, true, 1);
    CHECK(fu_net_step(&a, 1) == FU_NET_START && a.net_on);
    CHECK(fu_net_step(&a, 2) == FU_NET_KEEP);
    CHECK(fu_net_text(&a, 2, b, sizeof(b)) == 2 && !strcmp(b, "starting"));
    snprintf(a.link_line, sizeof(a.link_line), "LINK 1>2 PC");
    CHECK(fu_net_text(&a, 3, b, sizeof(b)) == 1 && !strcmp(b, "up 1>2 PC"));
    CHECK(fu_net_step(&a, 100) == FU_NET_KEEP);
    fu_link_set(&a.link, false, 101);
    CHECK(fu_net_step(&a, 101) == FU_NET_STOP && !a.net_on);
    CHECK(fu_net_step(&a, 102) == FU_NET_KEEP);

    /* the link on, then Laptop net on (the field case of Rev B) */
    fu_app_init(&a);
    fu_link_set(&a.link, true, 0);
    CHECK(fu_net_step(&a, 0) == FU_NET_KEEP);
    CHECK(fu_net_text(&a, 0, b, sizeof(b)) == 4 && !strcmp(b, "off"));
    a.lc.ui_link = true;
    CHECK(fu_net_step(&a, 5) == FU_NET_START);
    /* Laptop net off while the link is on */
    a.lc.ui_link = false;
    CHECK(fu_net_step(&a, 6) == FU_NET_STOP);
    CHECK(fu_net_text(&a, 6, b, sizeof(b)) == 4);

    /* not up: asked again every FU_NET_RETRY_S, shown as down */
    fu_app_init(&a);
    a.lc.ui_link = true;
    fu_link_set(&a.link, true, 0);
    CHECK(fu_net_step(&a, 0) == FU_NET_START);
    CHECK(fu_net_step(&a, FU_NET_RETRY_S - 1) == FU_NET_KEEP);
    CHECK(fu_net_text(&a, FU_NET_RETRY_S + 1, b, sizeof(b)) == 3 &&
          !strcmp(b, "down"));
    CHECK(fu_net_step(&a, FU_NET_RETRY_S) == FU_NET_START);
    CHECK(fu_net_step(&a, FU_NET_RETRY_S + 1) == FU_NET_KEEP);
    snprintf(a.link_line, sizeof(a.link_line), "LINK 1>- noPC");
    CHECK(fu_net_step(&a, 3 * FU_NET_RETRY_S) == FU_NET_KEEP);

    /* a restart of the UI with the link on: a new start (no-op when it
     * runs); with Laptop net off a link mode of someone else stays */
    fu_app_init(&a);
    a.lc.ui_link = true;
    fu_link_set(&a.link, true, 0);
    CHECK(fu_net_step(&a, 0) == FU_NET_START);
    fu_app_init(&a);
    fu_link_set(&a.link, true, 0);
    snprintf(a.link_line, sizeof(a.link_line), "LINK 1>2 PC");
    CHECK(fu_net_step(&a, 0) == FU_NET_KEEP);
    CHECK(fu_net_text(&a, 0, b, sizeof(b)) == 1);
}

/* SET, Address: the row, the choice, the number entry, the conflict. */
static void test_app_addr(void)
{
    struct fu_station st;
    struct fu_app a;
    struct fu_action act;
    char lab[16], val[24], item[32];

    memset(&st, 0, sizeof(st));
    fu_model_parse(&st, reply_all);
    st.valid = true;
    fu_app_init(&a);
    CHECK(st.addr == 0x1a2b && !strcmp(st.addr_mode, "auto"));
    CHECK(!fu_addr_conflict(&st));

    tab(&a, &st, FS_SET, &act);
    press(&a, &st, FK_DOWN, &act);
    CHECK(a.set_sel == SR_ADDR);
    fu_set_row_text(&a, &st, SR_ADDR, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(lab, "Address") && !strcmp(val, "1A2B auto"));
    /* ENTER: the choice, "keep it" first, so ENTER twice changes nothing */
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_CHOOSE && a.choose_for == CH_ADDR &&
          a.choose_sel == AI_KEEP && act.type == FA_NONE);
    CHECK(!strcmp(fu_choose_title(&a), "STATION ADDRESS"));
    fu_choose_item(&a, AI_NEW, item, sizeof(item));
    CHECK(!strcmp(item, "new random"));
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_SET && act.type == FA_NONE);
    /* the address of the callsign */
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_SET_ADDR && act.value == FU_ADDR_AUTO &&
          a.screen == FS_SET);
    /* a new random one */
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_SET_ADDR && act.value == FU_ADDR_NEW);
    /* by hand: a number of 1 to 65534, decimal */
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_UP, &act);              /* around to the last item */
    CHECK(a.choose_sel == AI_MANUAL);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_EDIT && a.edit_for == ED_ADDR &&
          a.edit_value == 0x1a2b && act.type == FA_NONE);
    press(&a, &st, FK_9, &act);
    press(&a, &st, FK_9, &act);
    press(&a, &st, FK_9, &act);
    press(&a, &st, FK_9, &act);
    press(&a, &st, FK_9, &act);
    CHECK(a.edit_value == 65534);             /* clamped to the largest */
    for (int i = 0; i < 5; i++)
        press(&a, &st, FK_LEFT, &act);
    press(&a, &st, FK_0, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_EDIT && !strcmp(a.toast, "value too small"));
    /* the address of a station that is heard is refused here already */
    CHECK(st.n_nb > 0);
    a.edit_value = (int)st.nb[0].addr;
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_EDIT && act.type == FA_NONE &&
          !strcmp(a.toast, "a station has it"));
    a.edit_value = 66;
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_SET_ADDR && act.value == 66 && a.screen == FS_SET);

    /* fartd moved by itself after a conflict: an overlay, once */
    fu_app_addr_watch(&a, &st, 10.0);
    CHECK(a.overlay_until < 10.0);            /* the first poll says nothing */
    st.addr = 0x7777;
    st.addr_moved = 1;
    fu_app_addr_watch(&a, &st, 11.0);
    CHECK(!strcmp(a.overlay_title, "NEW ADDRESS") &&
          !strcmp(a.overlay, "0x7777") && !strcmp(a.overlay_sub, "was 0x1A2B") &&
          !a.overlay_bad && a.overlay_until > 11.0);
    a.overlay_until = 0;
    fu_app_addr_watch(&a, &st, 12.0);
    CHECK(a.overlay_until == 0);
    /* a change from the SET row has its own overlay */
    st.addr = 66;
    st.addr_moved = 2;
    a.addr_by_ui = true;
    fu_app_addr_watch(&a, &st, 13.0);
    CHECK(a.overlay_until == 0);

    /* a conflict that fartd can not solve (a fixed address): the row in
     * words, a red overlay at once and again every 30 s, the way out
     * first in the choice */
    snprintf(st.addr_mode, sizeof(st.addr_mode), "fixed");
    snprintf(st.addr_state, sizeof(st.addr_state), "conflict");
    snprintf(st.addr_with, sizeof(st.addr_with), "N3CALL");
    CHECK(fu_addr_conflict(&st));
    fu_set_row_text(&a, &st, SR_ADDR, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(val, "0042 CONFLICT"));
    fu_app_addr_watch(&a, &st, 20.0);
    CHECK(!strcmp(a.overlay_title, "ADDRESS") && !strcmp(a.overlay, "CONFLICT") &&
          !strcmp(a.overlay_sub, "N3CALL SET:Address") && a.overlay_bad &&
          a.overlay_until > 20.0);
    a.overlay_until = 0;
    fu_app_addr_watch(&a, &st, 30.0);
    CHECK(a.overlay_until == 0);              /* not at every poll */
    fu_app_addr_watch(&a, &st, 20.0 + FU_ADDR_REMIND_S);
    CHECK(a.overlay_until > 0);               /* but again while it lasts */
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_CHOOSE && a.choose_sel == AI_NEW);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_SET_ADDR && act.value == FU_ADDR_NEW);
    /* over */
    snprintf(st.addr_state, sizeof(st.addr_state), "ok");
    a.overlay_until = 0;
    fu_app_addr_watch(&a, &st, 100.0);
    CHECK(!fu_addr_conflict(&st) && a.overlay_until == 0 && !a.addr_conf);
    fu_set_row_text(&a, &st, SR_ADDR, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(val, "0042 fix"));
    /* a fartd without the address state (an older one): the address only */
    st.addr_mode[0] = '\0';
    fu_set_row_text(&a, &st, SR_ADDR, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strncmp(val, "0042", 4));
}

/* Signed links: "all" with the auth keys of the neighbours and of this
 * station, and "keys" (src/daemon/ctl.c: show_neighbours, show_auth,
 * show_keys). */
static const char reply_auth[] =
    "ok\n"
    "status.callsign=N5CALL-C\n"
    "status.address=0x1a2b\n"
    "status.phy_profile=1\n"
    "status.neighbours=3\n"
    "neighbour addr=0x00b1 callsign=N5CALL-B ipv4=10.73.0.4/24 "
    "last_heard_s=1.25 rssi_dbfs=-61.5 snr_db=18.2 max_mpdu=255 caps=0x1 "
    "cfo_hz=-312 rx_frames=40 tx_retry=3 auth=verified key=0a1b2c3d4e5f6071 "
    "fp=7K3M-Q9TX-B2HD-0VNC key_state=verified auth_req=1 "
    "asked_key_age_s=-1.0 role=peer partner=1\n"
    "neighbour addr=0x00c2 callsign=N1CALL-1 ipv4=10.73.0.5/24 "
    "last_heard_s=3.00 rssi_dbfs=-80.0 snr_db=9.5 max_mpdu=255 caps=0x1 "
    "auth=unknown-key key=1122334455667788 fp=- key_state=- auth_req=0 "
    "asked_key_age_s=12.5 role=peer partner=1\n"
    "neighbour addr=0x00d3 callsign=N2CALL ipv4=- last_heard_s=9.00 "
    "rssi_dbfs=-85.0 snr_db=6.0 max_mpdu=255 caps=0x1 auth=unsigned key=- "
    "fp=- key_state=- auth_req=0 asked_key_age_s=200.0 role=peer partner=1\n"
    "auth.mode=verify-if-known\n"
    "auth.sign=1\n"
    "auth.key_id=99aabbccddeeff00\n"
    "auth.fp=AB12-CD34-EF56-GH78\n"
    "auth.keys_verified=1\n";

static const char reply_keys[] =
    "ok\n"
    "key callsign=N5CALL-B fp=7K3M-Q9TX-B2HD-0VNC state=verified hotspot=0 "
    "since=1763800000 present=1 id=0a1b2c3d4e5f6071 pub=00\n"
    "key callsign=N1CALL-1 fp=R2D2-C3P0-XY12-ZZ34 state=heard hotspot=0 "
    "since=1763800100 present=1 id=1122334455667788 pub=00\n"
    "key callsign=N3CALL fp=DDDD-EEEE-FFFF-0000 state=denied hotspot=0 "
    "since=1763800200 present=1 id=5566778899aabbcc pub=00\n"
    /* passes (verify if known): a neighbour too, another key is verified
     * for its callsign */
    "stranger addr=0x00c2 callsign=N1CALL-1 why=unknown-key "
    "fp=R2D2-C3P0-XY12-ZZ34 id=1122334455667788 passes=1 key_changed=1 "
    "hotspot=0 joined=0 asked_key_age_s=12.5 age_s=3.0 rssi_dbfs=-80.0 "
    "snr_db=9.5 frames=4\n"
    /* refused: not in the neighbour table */
    "stranger addr=0x0007 callsign=N3CALL why=denied fp=- "
    "id=5566778899aabbcc passes=0 key_changed=0 hotspot=0 joined=0 "
    "asked_key_age_s=-1.0 age_s=20.0 rssi_dbfs=-70.0 snr_db=12.0 frames=9\n"
    "stranger addr=0x0009 callsign=N0WXYZ why=unsigned fp=- id=- passes=0 "
    "key_changed=0 hotspot=0 joined=0 asked_key_age_s=-1.0 age_s=5.0 "
    "rssi_dbfs=-75.0 snr_db=10.0 frames=2\n"
    "stranger addr=0x000a callsign=N4CALL why=not-hotspot "
    "fp=HHHH-JJJJ-KKKK-MMMM id=0101010101010101 passes=0 key_changed=0 "
    "hotspot=1 joined=0 asked_key_age_s=-1.0 age_s=7.0 rssi_dbfs=-66.0 "
    "snr_db=15.0 frames=3\n";

static void test_auth_model(void)
{
    struct fu_station st;
    const struct fu_neighbour *n;
    char b[40];

    fu_model_init(&st);
    CHECK(st.auth_sign == -1 && !st.auth_mode[0]);
    CHECK(fu_model_parse(&st, reply_auth) == 0);
    CHECK(!strcmp(st.auth_mode, "verify-if-known") && st.auth_sign == 1 &&
          !strcmp(st.auth_fp, "AB12-CD34-EF56-GH78"));
    CHECK(st.n_nb == 3);
    n = &st.nb[0];
    CHECK(!strcmp(n->auth, "verified") && !strcmp(n->key_id, "0a1b2c3d4e5f6071") &&
          !strcmp(n->fp, "7K3M-Q9TX-B2HD-0VNC") &&
          !strcmp(n->key_state, "verified") && n->auth_req &&
          !strcmp(n->role, "peer") && n->partner);
    NEAR(n->asked_key_age_s, -1.0);
    CHECK(!fu_key_asked(n));
    n = &st.nb[1];
    CHECK(!strcmp(n->auth, "unknown-key") && !n->fp[0] && !n->key_state[0]);
    CHECK(fu_key_asked(n));                /* 12.5 s ago */
    CHECK(!fu_key_asked(&st.nb[2]));       /* 200 s ago: over */
    /* the old neighbour rows without the auth keys: no key state */
    {
        struct fu_station o;

        fu_model_init(&o);
        fu_model_parse(&o, reply_all);
        CHECK(!o.nb[0].auth[0] && fu_key_state(&o.nb[0]) == FU_KS_NONE &&
              fu_key_mark(FU_KS_NONE) == ' ');
        NEAR(o.nb[0].asked_key_age_s, -1.0);
    }

    /* "keys": an error reply changes nothing */
    CHECK(fu_model_parse_keys(&st, "error: unknown command 'keys'\n") == -1);
    CHECK(!st.keys_valid && st.n_sx == 0);
    CHECK(fu_model_parse_keys(&st, reply_keys) == 0);
    CHECK(st.keys_valid && st.n_keys == 3 && st.n_sx == 4);
    CHECK(!strcmp(st.keys[1].callsign, "N1CALL-1") &&
          !strcmp(st.keys[1].state, "heard") && st.keys[1].present &&
          st.keys[1].since == 1763800100 &&
          !strcmp(st.keys[1].id, "1122334455667788"));
    CHECK(st.sx[0].addr == 0xc2 && !st.sx[0].refused && st.sx[0].key_changed);
    CHECK(st.sx[1].addr == 7 && st.sx[1].refused &&
          !strcmp(st.sx[1].why, "denied") && !strcmp(st.sx[1].callsign, "N3CALL"));
    NEAR(st.sx[1].last_heard_s, 20.0);
    NEAR(st.sx[1].rssi_db, -70.0);
    CHECK(st.sx[1].rx_frames == 9);
    /* the fingerprint of a refused key comes from the key list */
    CHECK(!strcmp(st.sx[1].fp, "DDDD-EEEE-FFFF-0000") &&
          !strcmp(st.sx[1].key_state, "denied"));
    CHECK(!strcmp(st.sx[2].auth, "unsigned") && st.sx[2].refused);
    CHECK(!strcmp(st.sx[3].role, "hotspot") &&
          !strcmp(st.sx[3].why, "not-hotspot"));
    /* the neighbour gets its stranger row and the key of its id */
    n = &st.nb[1];
    CHECK(n->key_changed && !strcmp(n->why, "unknown-key") &&
          !strcmp(n->fp, "R2D2-C3P0-XY12-ZZ34") &&
          !strcmp(n->key_state, "heard"));
    /* ... also after the next "all" */
    fu_model_parse(&st, reply_auth);
    CHECK(st.nb[1].key_changed && !strcmp(st.nb[1].fp, "R2D2-C3P0-XY12-ZZ34"));
    /* a station by address: neighbours first, then the refused ones */
    CHECK(fu_station_find(&st, 0xb1) == &st.nb[0]);
    CHECK(fu_station_find(&st, 7) == &st.sx[1]);
    CHECK(fu_station_find(&st, 0xc2) == &st.nb[1]);
    CHECK(fu_station_find(&st, 0x77) == NULL && fu_station_find(&st, 0) == NULL);

    /* one state, one mark, one line for each station */
    CHECK(fu_key_state(&st.nb[0]) == FU_KS_VERIFIED && fu_key_mark(FU_KS_VERIFIED) == '+');
    CHECK(fu_key_state(&st.nb[1]) == FU_KS_CHANGED && fu_key_mark(FU_KS_CHANGED) == '!');
    CHECK(fu_key_state(&st.nb[2]) == FU_KS_UNSIGNED && fu_key_mark(FU_KS_UNSIGNED) == '-');
    CHECK(fu_key_state(&st.sx[1]) == FU_KS_DENIED && fu_key_mark(FU_KS_DENIED) == 'X');
    CHECK(fu_key_state(&st.sx[3]) == FU_KS_BAD && fu_key_mark(FU_KS_BAD) == '!');
    CHECK(fu_key_mark(FU_KS_HEARD) == '?');
    fu_key_text(&st.nb[0], b, sizeof(b));
    CHECK(!strcmp(b, "key verified"));
    fu_key_text(&st.nb[1], b, sizeof(b));
    CHECK(!strcmp(b, "KEY CHANGED"));
    fu_key_text(&st.nb[2], b, sizeof(b));
    CHECK(!strcmp(b, "not signed"));
    fu_key_text(&st.sx[1], b, sizeof(b));
    CHECK(!strcmp(b, "refused: key denied"));
    fu_key_text(&st.sx[2], b, sizeof(b));
    CHECK(!strcmp(b, "refused: not signed"));
    fu_key_text(&st.sx[3], b, sizeof(b));
    CHECK(!strcmp(b, "refused: not a hotspot key"));
    {
        struct fu_neighbour h = st.nb[1];

        h.key_changed = false;
        CHECK(fu_key_state(&h) == FU_KS_HEARD);
        fu_key_text(&h, b, sizeof(b));
        CHECK(!strcmp(b, "key heard, not verified") && strlen(b) <= 26);
        h.fp[0] = '\0';
        fu_key_text(&h, b, sizeof(b));
        CHECK(!strcmp(b, "unknown key"));
        h.refused = true;
        snprintf(h.why, sizeof(h.why), "unknown-key");
        fu_key_text(&h, b, sizeof(b));
        CHECK(!strcmp(b, "refused: unknown key"));
        snprintf(h.why, sizeof(h.why), "bad-signature");
        fu_key_text(&h, b, sizeof(b));
        CHECK(fu_key_state(&h) == FU_KS_BAD && !strcmp(b, "refused: bad signature"));
        snprintf(h.why, sizeof(h.why), "clock");
        fu_key_text(&h, b, sizeof(b));
        CHECK(!strcmp(b, "refused: clock differs"));
    }
    /* the fingerprint in groups, for the large screens */
    fu_fp_group("7K3M-Q9TX-B2HD-0VNC", 0, b, sizeof(b));
    CHECK(!strcmp(b, "7K3M"));
    fu_fp_group("7K3M-Q9TX-B2HD-0VNC", 3, b, sizeof(b));
    CHECK(!strcmp(b, "0VNC"));
    fu_fp_group("", 1, b, sizeof(b));
    CHECK(!strcmp(b, "--"));
}

static void test_auth_app(void)
{
    struct fu_station st;
    struct fu_app a;
    struct fu_action act;
    int acts[PX_N], n;
    char b[64], lab[16], val[24];

    fu_model_init(&st);
    fu_model_parse(&st, reply_auth);
    fu_model_parse_keys(&st, reply_keys);
    st.valid = true;
    fu_app_init(&a);

    /* HEAR: three neighbours, then the three refused stations */
    {
        struct fu_hear_item it[FU_HEAR_MAX];

        CHECK(fu_hear_count(&a, &st) == 6);
        CHECK(fu_hear_items(&a, &st, it, FU_HEAR_MAX) == 6);
        CHECK(it[2].kind == HI_STATION && it[2].i == 2 && it[2].lines == 2);
        CHECK(it[3].kind == HI_REFUSED && it[3].i == 1);
        CHECK(it[5].kind == HI_REFUSED && it[5].i == 3);
        /* the link peer not heard: its row after the refused ones */
        a.uc.peer = 0x0042;
        CHECK(fu_hear_count(&a, &st) == 7 && fu_hear_peer_row(&a, &st, 6) &&
              !fu_hear_peer_row(&a, &st, 3));
        a.uc.peer = 0;
    }

    /* a verified neighbour: the usual actions, then deny and forget */
    tab(&a, &st, FS_HEAR, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_PEER && a.target.addr == 0xb1);
    n = fu_peer_acts(&a, acts);
    CHECK(n == PX_SETPEER + 3 && acts[0] == PX_AIM &&
          acts[PX_SETPEER + 1] == PX_KEY_DENY &&
          acts[PX_SETPEER + 2] == PX_KEY_FORGET);
    press(&a, &st, FK_UP, &act);           /* around to the last action */
    CHECK(a.peer_sel == n - 1);
    fu_peer_act_text(&a, acts[a.peer_sel], b, sizeof(b));
    CHECK(!strcmp(b, "Forget key"));
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_KEY && act.value == KA_FORGET && act.target.addr == 0xb1);
    fu_key_cmd(KA_FORGET, &act.target, b, sizeof(b));
    CHECK(!strcmp(b, "forget 7K3M-Q9TX-B2HD-0VNC"));
    press(&a, &st, FK_UP, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_KEY && act.value == KA_DENY);
    fu_key_cmd(KA_DENY, &act.target, b, sizeof(b));
    CHECK(!strcmp(b, "deny 7K3M-Q9TX-B2HD-0VNC"));
    press(&a, &st, FK_ESC, &act);

    /* A heard key with another verified key for the callsign: fartd
     * refuses to confirm a second key, so the action is Replace key
     * (and no Confirm key), then Deny key. It asks first, cancel sends
     * nothing, and ENTER sends "replace" with the callsign of the
     * screen, which denies the old key and confirms this one in one
     * step. */
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.target.addr == 0xc2 && a.target.key_changed);
    n = fu_peer_acts(&a, acts);
    CHECK(n == PX_SETPEER + 3 && acts[PX_SETPEER + 1] == PX_KEY_REPLACE &&
          acts[PX_SETPEER + 2] == PX_KEY_DENY);
    for (int i = 0; i < n; i++)
        CHECK(acts[i] != PX_KEY_TRUST && acts[i] != PX_KEY_FORGET);
    a.peer_sel = PX_SETPEER + 1;
    fu_peer_act_text(&a, acts[a.peer_sel], b, sizeof(b));
    CHECK(!strcmp(b, "Replace key"));
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_NONE && a.screen == FS_CONFIRM &&
          a.confirm_for == CF_KEY_REPLACE);
    CHECK(fu_screen_tab(&a, a.screen) == FS_HEAR);
    press(&a, &st, FK_ESC, &act);          /* cancel: nothing is sent */
    CHECK(act.type == FA_NONE && a.screen == FS_PEER &&
          !strcmp(a.toast, "old key kept"));
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_DOWN, &act);         /* no other key confirms */
    CHECK(act.type == FA_NONE && a.screen == FS_CONFIRM);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_KEY && act.value == KA_REPLACE &&
          act.target.addr == 0xc2 && a.screen == FS_PEER);
    fu_key_cmd(KA_REPLACE, &act.target, b, sizeof(b));
    CHECK(!strcmp(b, "replace N1CALL-1 R2D2-C3P0-XY12-ZZ34"));
    press(&a, &st, FK_ESC, &act);

    /* an unsigned neighbour: no key actions */
    a.sel = 2;
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.target.addr == 0xd3 && fu_peer_acts(&a, acts) == PX_SETPEER + 1);
    press(&a, &st, FK_ESC, &act);

    /* a refused station (only in "keys"): its key actions only */
    a.sel = 3;
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_PEER && a.target.addr == 7 && a.target.refused);
    fu_app_refresh(&a, &st);
    CHECK(a.target_seen && a.target.refused);
    n = fu_peer_acts(&a, acts);
    CHECK(n == 1 && acts[0] == PX_KEY_TRUST);  /* no forget of a denial */
    press(&a, &st, FK_DOWN, &act);
    CHECK(a.peer_sel == 0);                /* one action, around */
    press(&a, &st, FK_ESC, &act);
    /* refused, not signed: nothing to do with a key */
    a.sel = 4;
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.target.addr == 9 && fu_peer_acts(&a, acts) == 0);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_NONE && a.screen == FS_PEER);
    press(&a, &st, FK_ESC, &act);
    /* a BEACON of a known key without the hotspot mark: confirm it as a
     * hotspot key */
    a.sel = 5;
    press(&a, &st, FK_ENTER, &act);
    n = fu_peer_acts(&a, acts);
    CHECK(n == 2 && acts[0] == PX_KEY_TRUST && acts[1] == PX_KEY_DENY);
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_KEY && act.value == KA_TRUST);
    fu_key_cmd(KA_TRUST, &act.target, b, sizeof(b));
    CHECK(!strcmp(b, "trust HHHH-JJJJ-KKKK-MMMM hotspot"));
    press(&a, &st, FK_ESC, &act);

    /* SET: Signed links, the modes with the names of the screen */
    tab(&a, &st, FS_SET, &act);
    a.set_sel = SR_AUTH;
    fu_set_row_text(&a, &st, SR_AUTH, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(lab, "Signed links") && !strcmp(val, "open"));
    CHECK(fu_set_row_fartd(SR_AUTH) && fu_set_row_fartd(SR_KEY) &&
          !fu_set_row_fartd(SR_SEARCH));
    CHECK(fu_auth_mode_index("require") == 2 && fu_auth_mode_index("x") == -1);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_CHOOSE && a.choose_for == CH_AUTH && a.choose_sel == 1);
    CHECK(!strcmp(fu_choose_title(&a), "SIGNED LINKS"));
    for (int i = 0; i < FU_AUTH_MODES; i++) {
        fu_choose_item(&a, i, b, sizeof(b));
        CHECK(strlen(b) <= 24 && !strncmp(b, fu_auth_mode_text[i],
                                          strlen(fu_auth_mode_text[i])));
    }
    press(&a, &st, FK_ENTER, &act);        /* the same mode: no restart */
    CHECK(a.screen == FS_SET && act.type == FA_NONE);
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_SET_AUTH && act.value == 2 &&
          !strcmp(fu_auth_mode[act.value], "require"));
    /* Station key: the own fingerprint, "New key" behind a question */
    a.set_sel = SR_KEY;
    fu_set_row_text(&a, &st, SR_KEY, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(lab, "Station key") && !strcmp(val, "AB12-CD34.."));
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_KEY && act.type == FA_NONE &&
          fu_screen_tab(&a, a.screen) == FS_SET);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_CONFIRM && a.confirm_for == CF_NEW_KEY &&
          act.type == FA_NONE);
    press(&a, &st, FK_ESC, &act);
    CHECK(a.screen == FS_KEY && !strcmp(a.toast, "key kept"));
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_NEW_KEY && a.screen == FS_KEY);
    press(&a, &st, FK_ESC, &act);
    CHECK(a.screen == FS_SET);
    /* ESC on a tab: nothing without a menu, else a question */
    press(&a, &st, FK_ESC, &act);
    CHECK(a.screen == FS_SET && act.type == FA_NONE);
    a.can_exit = true;
    for (int t = FS_STATUS; t < FS_NTABS; t++) {
        a.screen = (enum fu_screen)t;
        press(&a, &st, FK_ESC, &act);
        CHECK(a.screen == FS_CONFIRM && a.confirm_for == CF_EXIT &&
              act.type == FA_NONE);
        press(&a, &st, FK_ESC, &act);
        CHECK(a.screen == (enum fu_screen)t && act.type == FA_NONE);
    }
    press(&a, &st, FK_ESC, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_EXIT);
    a.ft_active = true;                    /* not during a test */
    press(&a, &st, FK_ESC, &act);
    CHECK(a.screen == FS_TEST && !strcmp(a.toast, "stop the test first"));
    a.ft_active = false;
    a.can_exit = false;
    a.screen = FS_SET;
    /* while fartd restarts or a test runs: no new key */
    fu_app_toast(&a, "", 0);
    a.ft_active = true;
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_SET && !strcmp(a.toast, "test in progress"));
    a.ft_active = false;
    /* no key yet, and a fartd without signed links */
    snprintf(st.auth_fp, sizeof(st.auth_fp), "-");
    fu_set_row_text(&a, &st, SR_KEY, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(val, "none"));
    st.auth_mode[0] = '\0';
    fu_set_row_text(&a, &st, SR_KEY, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(val, "-"));
    fu_set_row_text(&a, &st, SR_AUTH, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(val, "-"));
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_SET && !strcmp(a.toast, "fartd without keys"));
    st.valid = false;
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_SET && !strcmp(a.toast, "no fartd"));
}

/* The waterfall of TEST as the app sees the module (wfall_app.h, tested
 * on its own in test_wfall_app.c): the row, the refusals, open and leave,
 * the PTT while tuned, the side menu of the waterfall, the backlight. */
static void test_waterfall_app(void)
{
    struct fu_station st;
    struct fu_app a;
    struct fu_action act;
    char lab[16], val[16];

    fu_model_init(&st);
    fu_model_parse(&st, "ok\nstatus.phy_profile=1\n"
        "status.rf_center_hz=437000000\nstatus.tx_enable=0\n"
        "status.occupied_bw_hz=21484\nstatus.neighbours=0\n");
    st.valid = true;
    fu_app_init(&a);
    fu_app_refresh(&a, &st);
    tab(&a, &st, FS_TEST, &act);
    a.test_sel = TI_WATERFALL;
    {
        char b[32];

        fu_test_item_text(&a, TI_WATERFALL, b, sizeof(b));
        CHECK(!strcmp(b, "Waterfall"));
    }
    /* refused while a test owns the radio, or fartd restarts */
    a.ft_active = true;
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_TEST && !a.wf.open &&
          !strcmp(a.toast, "stop the test first"));
    a.ft_active = false;
    snprintf(a.busy, sizeof(a.busy), "fartd restarts");
    a.busy_until = 1000;
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_TEST && !a.wf.open);
    a.busy[0] = '\0';
    fu_app_key(&a, &st, FK_ENTER, 10.0, &act);
    CHECK(a.screen == FS_WATERFALL && a.wf.open && act.type == FA_NONE &&
          !fu_wfa_tuned(&a.wf));
    NEAR(a.wf.home_hz, 437e6);
    CHECK(fu_screen_tab(&a, a.screen) == FS_TEST);
    /* tuned (the module took "scan"): the PTT is refused */
    a.wf.hz = 437.025e6;
    CHECK(!fu_app_ptt(&a, 20.0, &act) && act.type == FA_NONE &&
          !strcmp(a.toast, "leave the waterfall first"));
    /* ESC asks inside the module; the screen stays the waterfall's */
    press(&a, &st, FK_ESC, &act);
    CHECK(a.screen == FS_WATERFALL && a.wf.asking);
    press(&a, &st, FK_ENTER, &act);           /* "no" */
    CHECK(a.screen == FS_TEST && !a.wf.open);
    /* not tuned: ESC leaves at once */
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_WATERFALL);
    press(&a, &st, FK_ESC, &act);
    CHECK(a.screen == FS_TEST && !a.wf.open);

    /* the side menu of the waterfall: lock, profile, RX att, rec, mark,
     * vol; the other cells empty. TEST itself has no side menu. */
    fu_app_side(&a, true);
    CHECK(!a.menu);
    fu_app_side(&a, false);
    fu_app_key(&a, &st, FK_ENTER, 50.0, &act);
    CHECK(a.screen == FS_WATERFALL);
    fu_app_side(&a, true);
    CHECK(a.menu);
    CHECK(fu_hot_at(&a, 1) == HK_LOCK && fu_hot_at(&a, 2) == HK_PROFILE &&
          fu_hot_at(&a, 3) == HK_N && fu_hot_at(&a, 4) == HK_RXATT &&
          fu_hot_at(&a, 5) == HK_REC && fu_hot_at(&a, 6) == HK_N &&
          fu_hot_at(&a, 7) == HK_N && fu_hot_at(&a, 8) == HK_MARK &&
          fu_hot_at(&a, 9) == HK_VOLUME);
    CHECK(!fu_hot_enabled(&a, 3) && !fu_hot_enabled(&a, 7));
    fu_app_key(&a, &st, FK_7, 60.0, &act);
    CHECK(act.type == FA_NONE);             /* no link from here */
    /* rec: the cell of the module */
    fu_hot_text(&a, &st, 5, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(lab, "rec") && !strcmp(val, "--"));
    CHECK(fu_rec_parse(&a.wf.rec, "ok\nrec.active=0\nrec.dir=/x\n"
                       "rec.left_s=752\n") == 0);
    fu_hot_text(&a, &st, 5, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(val, "12m left"));
    /* the profile (the width) and the RX attenuation act as elsewhere */
    fu_app_key(&a, &st, FK_2, 65.0, &act);
    CHECK(act.type == FA_SET_PROFILE && act.value == 2);
    fu_app_key(&a, &st, FK_4, 66.0, &act);
    CHECK(act.type == FA_RX_ATT);
    fu_app_side(&a, false);

    /* the backlight goes off: the waterfall stays open (no idle close),
     * the press that lights the display is dropped and the screen is
     * still the waterfall with its rows */
    a.uc.backlight_min = 1;
    fu_bl_press(&a, 100.0);
    CHECK(fu_bl_tick(&a, 100.0 + 61.0) && a.bl_off);
    CHECK(a.wf.open && a.screen == FS_WATERFALL);
    CHECK(fu_bl_press(&a, 100.0 + 3600.0) && !a.bl_off);
    CHECK(a.wf.open && a.screen == FS_WATERFALL);
    press(&a, &st, FK_ESC, &act);
    CHECK(a.screen == FS_TEST);

    /* with the link on it only looks, and the PTT works */
    a.link.on = true;
    fu_app_key(&a, &st, FK_ENTER, 2000.0, &act);
    CHECK(a.screen == FS_WATERFALL);
    CHECK(fu_app_ptt(&a, 2001.0, &act) && act.type == FA_LINK && act.value == 0);
    press(&a, &st, FK_ESC, &act);
    CHECK(a.screen == FS_TEST);
    a.link.on = false;
}

/* The channel busy question at link on, and QRM while the link is on. */
static void test_busy_link(void)
{
    struct fu_station st;
    struct fu_app a;
    struct fu_action act;
    struct fu_busy b;
    char t[40], lab[16], val[16];

    CHECK(fu_busy_parse(&b, "error: unknown command 'busy', try help\n") == -1);
    CHECK(fu_busy_parse(&b, "ok\nbusy.state=busy\nbusy.cause=share\n"
          "busy.share_pct=45\nbusy.fart_pct=3\nbusy.window_s=10\n"
          "busy.peak_dbfs=-48.0\nbusy.floor_dbfs=-72.0\nbusy.carrier_db=6.0\n"
          "busy.carrier_hz=-3200\n") == 0);
    CHECK(b.valid && !strcmp(b.state, "busy") && !strcmp(b.cause, "share"));
    NEAR(b.share_pct, 45);
    NEAR(b.floor_dbfs, -72);
    fu_busy_text(b.cause, b.share_pct, b.window_s, b.carrier_db, t, sizeof(t));
    CHECK(!strcmp(t, "busy 45 % of 10 s"));
    fu_busy_text("carrier", 3, 10, 22.4, t, sizeof(t));
    CHECK(!strcmp(t, "carrier +22 dB"));
    fu_busy_text("share+carrier", 30, 0, 22, t, sizeof(t));
    CHECK(!strcmp(t, "busy 30 %"));

    fu_model_init(&st);
    CHECK(isnan(st.busy_share_pct) && !st.busy_state[0]);
    fu_model_parse(&st, "ok\nstatus.phy_profile=8\n"
        "status.rf_center_hz=437000000\nstatus.busy_state=busy\n"
        "status.busy_cause=carrier\nstatus.busy_share_pct=4\n"
        "status.busy_carrier_db=22.0\nstatus.scan=1\nstatus.neighbours=0\n");
    st.valid = true;
    CHECK(!strcmp(st.busy_state, "busy") && !strcmp(st.busy_cause, "carrier") &&
          st.scan);
    NEAR(st.busy_carrier_db, 22);
    fu_app_init(&a);

    /* the question (main.c opens it when "busy" says busy at link on):
     * cancel first, then waterfall, then link on anyway */
    a.screen = FS_STATUS;
    fu_app_busy_question(&a, &st, &b);
    CHECK(a.screen == FS_CHOOSE && a.choose_for == CH_BUSY &&
          a.choose_sel == BQ_CANCEL && a.choose_back == FS_STATUS &&
          !strcmp(fu_choose_title(&a), "CHANNEL BUSY 437.0000 P8"));
    fu_choose_item(&a, BQ_CANCEL, t, sizeof(t));
    CHECK(!strcmp(t, "cancel"));
    fu_choose_item(&a, BQ_ANYWAY, t, sizeof(t));
    CHECK(!strcmp(t, "link on anyway"));
    CHECK(fu_screen_tab(&a, a.screen) == FS_STATUS);
    /* cancel and ESC: the link stays off */
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_NONE && a.screen == FS_STATUS &&
          !strcmp(a.toast, "link stays off"));
    fu_app_busy_question(&a, &st, &b);
    press(&a, &st, FK_ESC, &act);
    CHECK(act.type == FA_NONE && a.screen == FS_STATUS);
    /* link on anyway: FA_LINK with FU_LINK_ANYWAY (no second question) */
    fu_app_busy_question(&a, &st, &b);
    press(&a, &st, FK_UP, &act);
    CHECK(a.choose_sel == BQ_ANYWAY);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_LINK && act.value == FU_LINK_ANYWAY &&
          a.screen == FS_STATUS);
    /* waterfall: it opens */
    fu_app_busy_question(&a, &st, &b);
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_WATERFALL && a.wf.open);
    press(&a, &st, FK_ESC, &act);
    /* from the Link row of SET (after its own question): back to SET */
    a.screen = FS_SET;
    a.tab = FS_SET;
    fu_app_busy_question(&a, &st, &b);
    CHECK(a.choose_back == FS_SET);
    press(&a, &st, FK_ESC, &act);
    CHECK(a.screen == FS_SET);

    /* QRM: with the first busy state while the link is on, until the
     * link is off */
    a.link.on = false;
    CHECK(!fu_app_qrm_update(&a, &st) && !a.qrm);   /* link off: STA line */
    a.link.on = true;
    CHECK(fu_app_qrm_update(&a, &st) && a.qrm);
    snprintf(st.busy_state, sizeof(st.busy_state), "clear");
    CHECK(!fu_app_qrm_update(&a, &st) && a.qrm);     /* held */
    a.link.on = false;
    CHECK(fu_app_qrm_update(&a, &st) && !a.qrm);
    a.link.on = true;
    CHECK(!fu_app_qrm_update(&a, &st) && !a.qrm);    /* clear: none */

    /* the side menu of STA keeps its cells; the field test has none */
    a.link.on = false;
    a.screen = FS_STATUS;
    fu_wfa_close(&a.wf);
    fu_hot_text(&a, &st, 3, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(lab, "TX") && fu_hot_at(&a, 7) == HK_LINK);
    a.screen = FS_FT_MENU;
    fu_app_side(&a, true);
    CHECK(!a.menu);
    a.screen = FS_STATUS;
    fu_app_side(&a, true);
    CHECK(a.menu);
    fu_app_side(&a, false);

    /* the field test status: QRM of the runner */
    {
        struct fu_ftest f;

        CHECK(fu_ftest_parse(&f, "{\"state\":\"calling\",\"sched\":\"quick\","
              "\"busy\":\"busy\",\"busy_pct\":45,\"busy_cause\":\"share\"}") == 0);
        CHECK(!strcmp(f.busy, "busy"));
        NEAR(f.busy_pct, 45);
        CHECK(fu_ftest_parse(&f, "{\"state\":\"calling\",\"sched\":\"quick\"}") == 0);
        CHECK(!f.busy[0] && isnan(f.busy_pct));
    }
}

/* ---------------------------------------------------------------- roles */

/* A client associated with N0HOST of FART-NET, in the fields of
 * src/daemon/ctl.c: its hotspot and a client of the same network are
 * partners, a peer is not; two networks, one with spaces in its name. */
static const char reply_client[] =
    "ok\n"
    "status.callsign=N0CALL-C\n"
    "status.role=client\n"
    "status.uplink=-\n"
    "status.neighbours=3\n"
    "neighbour addr=0x7d01 callsign=N0HOST ipv4=10.73.0.1/24 rssi_dbfs=-61 "
    "snr_db=19.5 last_heard_s=2.0 rx_frames=10 auth=verified role=hotspot "
    "partner=1\n"
    "neighbour addr=0x0e3a callsign=N0CALL-1 ipv4=10.73.0.13/24 "
    "rssi_dbfs=-77 snr_db=11.0 last_heard_s=4.0 role=client partner=1\n"
    "neighbour addr=0x00b1 callsign=N0CALL-B ipv4=- rssi_dbfs=-58 "
    "snr_db=21.0 last_heard_s=1.0 role=peer partner=0\n"
    "assoc.role=client\n"
    "assoc.state=associated\n"
    "assoc.hotspot=0x7d01\n"
    "assoc.hotspot_callsign=N0HOST\n"
    "assoc.network_name=FART-NET\n"
    "assoc.network_want=any\n"
    "assoc.closed=1\n"
    "assoc.reject_reason=none\n"
    "assoc.lease_left_s=412.0\n"
    "assoc.ipv4=10.73.0.12/24\n"
    "assoc.gateway=10.73.0.1\n"
    "assoc.dns=44.1.1.1\n"
    "assoc.uplink=1\n"
    "network addr=0x7d01 callsign=N0HOST name=FART-NET closed=1 uplink=1 "
    "offer=ipv4,ipv6 auth=verified key_state=verified key_hotspot=1 "
    "fp=M2XQ-7HTD-3KZP-W9RC rssi_dbfs=-61.0 snr_db=19.5 age_s=2.0 "
    "selected=1 reject=none\n"
    "network addr=0x6c22 callsign=N0CALL-7 name=OPEN NET 2 closed=0 uplink=0 "
    "offer=ipv4 auth=unsigned key_state=- key_hotspot=0 fp=- "
    "rssi_dbfs=-84.0 snr_db=8.5 age_s=3.0 selected=0 reject=policy\n";

/* A hotspot with a present client, a client away and an uplink. */
static const char reply_hotspot[] =
    "ok\n"
    "status.callsign=N0CALL-H\n"
    "status.role=hotspot\n"
    "status.uplink=up\n"
    "status.ipv4=10.73.0.1/24\n"
    "status.neighbours=2\n"
    "neighbour addr=0x5a1e callsign=N0CALL-B ipv4=10.73.0.12/24 "
    "rssi_dbfs=-58 snr_db=21.0 last_heard_s=1.0 role=client partner=1\n"
    "neighbour addr=0x7d01 callsign=N0HOST ipv4=- rssi_dbfs=-61 "
    "snr_db=19.5 last_heard_s=2.0 role=hotspot partner=0\n"
    "assoc.role=hotspot\n"
    "assoc.network_name=N0CALL-H\n"
    "assoc.closed=1\n"
    "assoc.open=0\n"
    "assoc.clients=2\n"
    "assoc.uplink=1\n"
    "assoc.dns=-\n"
    "client addr=0x5a1e callsign=N0CALL-B auth=verified key=5a1e00112233aabb "
    "active=1 present=1 lease_left_s=597.0 ipv4=10.73.0.12/24\n"
    "client addr=0x4c04 callsign=N0CALL-4 auth=verified key=- active=1 "
    "present=0 lease_left_s=300.0 ipv4=10.73.0.14/24\n"
    "wake.mode=silent\n"
    "wake.state=awake\n"
    "wake.clients_present=1\n"
    "uplink.interface=usb0\n"
    "uplink.state=up\n"
    "uplink.ipv4=routed\n";

static void test_roles_model(void)
{
    struct fu_station st;
    struct fu_roleconf c, r;
    char t[1024];

    fu_model_init(&st);
    CHECK(st.wake_clients_present == -1 && st.assoc.uplink == -1);
    CHECK(fu_model_parse(&st, reply_client) == 0);
    CHECK(!strcmp(st.role, "client") && !strcmp(st.uplink, "-"));
    CHECK(st.n_nb == 3 && !strcmp(st.nb[0].role, "hotspot") &&
          st.nb[0].partner && !st.nb[2].partner);
    CHECK(!strcmp(st.assoc.state, "associated") && st.assoc.hotspot == 0x7d01 &&
          !strcmp(st.assoc.hotspot_callsign, "N0HOST") &&
          !strcmp(st.assoc.network_name, "FART-NET") &&
          !strcmp(st.assoc.network_want, "any") && st.assoc.closed == 1 &&
          !strcmp(st.assoc.gateway, "10.73.0.1") && st.assoc.uplink == 1 &&
          !strcmp(st.assoc.dns, "44.1.1.1"));
    NEAR(st.assoc.lease_left_s, 412.0);
    CHECK(st.n_net == 2 && st.net[0].selected && st.net[0].key_hotspot &&
          st.net[0].closed && st.net[0].uplink &&
          !strcmp(st.net[0].fp, "M2XQ-7HTD-3KZP-W9RC"));
    /* a name with spaces, "none" as no reject, the reason kept */
    CHECK(!strcmp(st.net[1].name, "OPEN NET 2") && !st.net[1].closed &&
          !strcmp(st.net[1].auth, "unsigned") && !st.net[1].key_state[0] &&
          !strcmp(st.net[1].reject, "policy") && !st.net[0].reject[0]);
    NEAR(st.net[1].snr_db, 8.5);
    /* another role: the assoc section empties the tables */
    CHECK(fu_model_parse(&st, reply_hotspot) == 0);
    CHECK(st.n_net == 0 && st.n_cl == 2 && st.cl[0].present &&
          !st.cl[1].present && st.cl[1].active &&
          !strcmp(st.cl[0].ipv4, "10.73.0.12/24") && !st.cl[1].key[0]);
    CHECK(fu_client_find(&st, 0x4c04) == &st.cl[1] && !fu_client_find(&st, 9));
    CHECK(st.wake_clients_present == 1 && !strcmp(st.wake_state, "awake") &&
          !strcmp(st.uplink_if, "usb0") && !strcmp(st.uplink, "up") &&
          !strcmp(st.uplink_ipv4, "routed") && st.assoc.open == 0 &&
          !st.assoc.dns[0] && st.assoc.clients == 2);
    /* the networks alone ("networks") replace the table */
    CHECK(fu_model_parse(&st, "ok\nnetwork addr=0x0001 callsign=A name=- "
                              "closed=0 uplink=0\n") == 0);
    CHECK(st.n_net == 1 && !st.net[0].name[0] && st.n_cl == 2);

    /* role.ini: a peer has only its role */
    fu_roleconf_init(&c);
    CHECK(c.role == FU_ROLE_PEER && !c.open && c.uplink == FU_UPLINK_ROUTED &&
          c.beacon == FU_BEACON_SILENT && !strcmp(c.network, "any"));
    CHECK(fu_roleconf_text(&c, "/etc/fart", "N0CALL", t, sizeof(t)) == 0);
    CHECK(!strcmp(t, "# Written by fart-field-ui (SET, Role). The UI replaces "
                     "this file.\n[station]\nrole = peer\n"));
    /* a hotspot: the include, the name of the callsign, closed, routed */
    c.role = FU_ROLE_HOTSPOT;
    CHECK(fu_roleconf_text(&c, "/etc/fart", "N0CALL", t, sizeof(t)) == 0);
    CHECK(strstr(t, "role = hotspot\ninclude = /etc/fart/role-hotspot.ini\n"
                    "[hotspot]\nnetwork_name = N0CALL\nopen = no\n"
                    "beacon_mode = silent\n[uplink]\ninterface = usb0\n"
                    "ipv4 = routed\n") != NULL);
    fu_roleconf_init(&r);
    fu_roleconf_parse(&r, t);
    CHECK(r.role == FU_ROLE_HOTSPOT && !strcmp(r.net_name, "N0CALL") &&
          !r.open && r.uplink == FU_UPLINK_ROUTED);
    c.uplink = FU_UPLINK_NAT;
    c.open = true;
    c.beacon = FU_BEACON_PERIODIC;
    snprintf(c.net_name, sizeof(c.net_name), "FIELD DAY");
    CHECK(fu_roleconf_text(&c, "/etc/fart", "N0CALL", t, sizeof(t)) == 0);
    CHECK(strstr(t, "network_name = FIELD DAY\nopen = yes\n"
                    "beacon_mode = periodic\n[uplink]\ninterface = usb0\n"
                    "ipv4 = nat\n") != NULL);
    fu_roleconf_parse(&r, t);
    CHECK(r.open && r.uplink == FU_UPLINK_NAT && r.beacon == FU_BEACON_PERIODIC &&
          !strcmp(r.net_name, "FIELD DAY"));
    c.uplink = FU_UPLINK_OFF;
    CHECK(fu_roleconf_text(&c, "/etc/fart", "N0CALL", t, sizeof(t)) == 0);
    CHECK(strstr(t, "[uplink]\ninterface = none\n") && !strstr(t, "ipv4"));
    fu_roleconf_parse(&r, t);
    CHECK(r.uplink == FU_UPLINK_OFF);
    /* a client: its include and the network */
    c.role = FU_ROLE_CLIENT;
    snprintf(c.network, sizeof(c.network), "FART-NET");
    CHECK(fu_roleconf_text(&c, "/etc/fart", "N0CALL", t, sizeof(t)) == 0);
    CHECK(strstr(t, "role = client\ninclude = /etc/fart/role-client.ini\n"
                    "[client]\nnetwork = FART-NET\n") && !strstr(t, "[hotspot]"));
    fu_roleconf_init(&r);
    fu_roleconf_parse(&r, t);
    CHECK(r.role == FU_ROLE_CLIENT && !strcmp(r.network, "FART-NET"));
    CHECK(fu_roleconf_text(&c, "/etc/fart", "N0CALL", t, 40) == -1);
    CHECK(fu_net_name_ok("FART-NET") && fu_net_name_ok("A B") &&
          !fu_net_name_ok("") &&
          !fu_net_name_ok("123456789012345678901234567890123"));
    /* the role now: fartd, else role.ini */
    fu_model_init(&st);
    CHECK(fu_station_role(&st, &r) == FU_ROLE_CLIENT);
    st.valid = true;
    snprintf(st.role, sizeof(st.role), "hotspot");
    CHECK(fu_station_role(&st, &r) == FU_ROLE_HOTSPOT);
    CHECK(fu_role_index("peer") == FU_ROLE_PEER && fu_role_index("x") == -1);
}

static void test_roles_set(void)
{
    struct fu_station st;
    struct fu_app a;
    struct fu_action act;
    char lab[16], val[24];
    int rows[SR_N], n;

    fu_model_init(&st);
    fu_model_parse(&st, "ok\nstatus.callsign=N0CALL-H\nstatus.role=peer\n"
                        "auth.mode=verify-if-known\n");
    st.valid = true;
    fu_app_init(&a);
    fu_app_refresh(&a, &st);
    /* a peer: Role, no rows of the other roles */
    n = fu_set_rows(&a, rows);
    CHECK(n == SR_N - 5 && rows[2] == SR_ROLE && rows[3] == SR_FREQ);
    fu_set_row_text(&a, &st, SR_ROLE, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(lab, "Role") && !strcmp(val, "PEER"));
    CHECK(fu_set_row_fartd(SR_ROLE) && fu_set_row_fartd(SR_UPLINK) &&
          fu_set_row_fartd(SR_CLNET));
    tab(&a, &st, FS_SET, &act);
    a.set_sel = SR_ROLE;
    /* the link on: the role stays */
    a.link.on = true;
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_SET && !strcmp(a.toast, "link off first"));
    a.link.on = false;
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_CHOOSE && a.choose_for == CH_ROLE &&
          a.choose_sel == FU_ROLE_PEER && a.choose_n == 3);
    /* the same role: nothing */
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_SET && act.type == FA_NONE);
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    /* the question, "no" first */
    CHECK(a.screen == FS_CHOOSE && a.choose_for == CH_ROLE_ASK &&
          a.choose_sel == 0 && a.role_pick == FU_ROLE_HOTSPOT &&
          !strcmp(fu_choose_title(&a), "ROLE HOTSPOT?"));
    fu_choose_item(&a, 0, val, sizeof(val));
    CHECK(!strcmp(val, "no"));
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_SET && act.type == FA_NONE);
    a.screen = FS_CHOOSE;
    a.choose_for = CH_ROLE_ASK;
    a.choose_sel = 0;
    press(&a, &st, FK_ESC, &act);
    CHECK(a.screen == FS_SET && act.type == FA_NONE);
    a.screen = FS_CHOOSE;
    a.choose_sel = 1;
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_SET_ROLE && act.value == FU_ROLE_HOTSPOT);

    /* fartd says hotspot: the rows of the hotspot */
    snprintf(st.role, sizeof(st.role), "hotspot");
    fu_app_refresh(&a, &st);
    a.screen = FS_SET;
    n = fu_set_rows(&a, rows);
    CHECK(n == SR_N - 1 && rows[3] == SR_NETNAME && rows[6] == SR_UPLINK &&
          rows[7] == SR_FREQ);
    a.set_sel = SR_ROLE;
    press(&a, &st, FK_DOWN, &act);
    CHECK(a.set_sel == SR_NETNAME);
    fu_set_row_text(&a, &st, SR_NETNAME, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(lab, "Net name") && !strcmp(val, "N0CALL-H"));
    /* the name: the text entry, up to 32 characters */
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_TEXT && a.text_net && !strcmp(a.text, "N0CALL-H"));
    for (int i = 0; i < 40; i++)
        fu_text_tap(&a, 2, 10.0 * i);
    CHECK(strlen(a.text) == FU_NAME_LEN - 1);
    a.text[0] = '\0';
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_NONE && !strcmp(a.toast, "no name"));
    snprintf(a.text, sizeof(a.text), "FIELD-1");
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_ROLECONF && !strcmp(a.rc_want.net_name, "FIELD-1") &&
          a.screen == FS_SET);
    /* the network: closed, opening asks, closing does not */
    press(&a, &st, FK_DOWN, &act);
    fu_set_row_text(&a, &st, SR_NETOPEN, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(lab, "Network") && !strcmp(val, "closed"));
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.choose_for == CH_NETOPEN && a.choose_sel == 0);
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_CHOOSE && a.choose_for == CH_OPEN_ASK &&
          a.choose_sel == 0 && act.type == FA_NONE);
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_ROLECONF && a.rc_want.open);
    a.rc.open = true;
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_UP, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_ROLECONF && !a.rc_want.open && a.screen == FS_SET);
    /* Signed links: grey "closed net" while closed */
    a.rc.open = false;
    CHECK(fu_set_row_dim(&a, SR_AUTH) && fu_set_row_dim(&a, SR_LINKNET));
    fu_set_row_text(&a, &st, SR_AUTH, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(val, "closed net"));
    fu_set_row_text(&a, &st, SR_LINKNET, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(val, "by role"));
    a.set_sel = SR_AUTH;
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_SET && act.type == FA_NONE);
    a.rc.open = true;
    CHECK(!fu_set_row_dim(&a, SR_AUTH));
    /* Beacon and Uplink */
    a.set_sel = SR_BEACON;
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.choose_for == CH_BEACON && a.choose_n == 3);
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_ROLECONF && a.rc_want.beacon == FU_BEACON_SILENT_ID);
    a.set_sel = SR_UPLINK;
    fu_set_row_text(&a, &st, SR_UPLINK, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(val, "USB routed"));
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.choose_for == CH_UPLINK && a.choose_sel == FU_UPLINK_ROUTED);
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_ROLECONF && a.rc_want.uplink == FU_UPLINK_NAT);

    /* a client: Network, from the networks heard */
    fu_model_parse(&st, reply_client);
    fu_app_refresh(&a, &st);
    a.screen = FS_SET;
    n = fu_set_rows(&a, rows);
    CHECK(n == SR_N - 4 && rows[3] == SR_CLNET);
    CHECK(!fu_set_row_shown(&a, SR_UPLINK) && !fu_set_row_dim(&a, SR_AUTH));
    a.set_sel = SR_UPLINK;
    fu_app_refresh(&a, &st);
    CHECK(a.set_sel == SR_ROLE);
    a.set_sel = SR_CLNET;
    fu_set_row_text(&a, &st, SR_CLNET, lab, sizeof(lab), val, sizeof(val));
    CHECK(!strcmp(lab, "Network") && !strcmp(val, "any"));
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.choose_for == CH_CLNET && a.choose_n == 3 && a.choose_sel == 0);
    fu_choose_item(&a, 2, val, sizeof(val));
    CHECK(!strcmp(val, "OPEN NET 2"));
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_NETWORK && !strcmp(a.net_pick, "FART-NET"));
    press(&a, &st, FK_ENTER, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_NETWORK && !strcmp(a.net_pick, "any"));
    /* the network page of STA: not for a peer */
    a.screen = FS_STATUS;
    a.sta_page = SP_STATUS;
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_DOWN, &act);
    CHECK(a.sta_page == SP_NET);
    snprintf(st.role, sizeof(st.role), "peer");
    fu_app_refresh(&a, &st);
    a.sta_page = SP_INFO;
    press(&a, &st, FK_DOWN, &act);
    CHECK(a.sta_page == SP_COUNTERS);
    press(&a, &st, FK_UP, &act);
    CHECK(a.sta_page == SP_INFO);
}

static void test_roles_link(void)
{
    struct fu_station st;
    struct fu_app a;
    struct fu_link l;

    /* a client: from its association */
    fu_model_init(&st);
    st.valid = true;
    fu_link_init(&l);
    fu_link_set(&l, true, 0);
    snprintf(st.assoc.state, sizeof(st.assoc.state), "scan");
    fu_link_update_role(&l, FU_ROLE_CLIENT, &st, NULL, 1);
    CHECK(l.state == FL_SEARCH);
    snprintf(st.assoc.state, sizeof(st.assoc.state), "joining");
    fu_link_update_role(&l, FU_ROLE_CLIENT, &st, NULL, 2);
    CHECK(l.state == FL_FOUND);
    snprintf(st.assoc.state, sizeof(st.assoc.state), "associated");
    fu_link_update_role(&l, FU_ROLE_CLIENT, &st, NULL, 3);
    CHECK(l.state == FL_FOUND && fu_link_probe_due(&l, 3));
    fu_link_answer(&l, true, 4);
    CHECK(fu_link_update_role(&l, FU_ROLE_CLIENT, &st, NULL, 4) &&
          l.state == FL_LINK);
    fu_link_busy(&l, true);
    fu_link_update_role(&l, FU_ROLE_CLIENT, &st, NULL, 5);
    CHECK(l.state == FL_BUSY);
    fu_link_busy(&l, false);
    snprintf(st.assoc.state, sizeof(st.assoc.state), "rejected");
    fu_link_update_role(&l, FU_ROLE_CLIENT, &st, NULL, 6);
    CHECK(l.state == FL_SEARCH);
    /* a hotspot: READY without a present client, ACTIVE with one */
    fu_link_set(&l, true, 10);
    st.wake_clients_present = 0;
    fu_link_update_role(&l, FU_ROLE_HOTSPOT, &st, NULL, 10);
    CHECK(l.state == FL_READY && !strcmp(fu_link_name(l.state), "READY") &&
          !fu_link_up(l.state) && !fu_link_probe_due(&l, 10));
    /* the green LED blinks slowly: 1.5 s on, 1.5 s off */
    CHECK(fu_led_green(&l, 10.1) && fu_led_green(&l, 11.4) &&
          !fu_led_green(&l, 11.6) && !fu_led_green(&l, 12.9) &&
          fu_led_green(&l, 13.1));
    NEAR(fu_led_next(&l, 10.5), 1.0);
    st.wake_clients_present = 2;
    fu_link_update_role(&l, FU_ROLE_HOTSPOT, &st, NULL, 11);
    CHECK(l.state == FL_LINK);
    fu_link_busy(&l, true);
    fu_link_update_role(&l, FU_ROLE_HOTSPOT, &st, NULL, 12);
    CHECK(l.state == FL_BUSY);
    fu_link_set(&l, false, 13);
    fu_link_update_role(&l, FU_ROLE_HOTSPOT, &st, NULL, 13);
    CHECK(l.state == FL_OFF);

    /* the link peer of a client: its hotspot, IPv4 the gateway; uc.peer
     * stays */
    fu_model_init(&st);
    fu_model_parse(&st, reply_client);
    st.valid = true;
    fu_app_init(&a);
    a.uc.peer = 0x00b1;
    fu_app_refresh(&a, &st);
    CHECK(a.role == FU_ROLE_CLIENT && a.peer.addr == 0x7d01 && a.peer_seen &&
          !strcmp(a.peer.ipv4, "10.73.0.1") && a.uc.peer == 0x00b1);
    /* not heard: the association has its callsign */
    st.n_nb = 0;
    fu_app_refresh(&a, &st);
    CHECK(a.peer.addr == 0x7d01 && !a.peer_seen &&
          !strcmp(a.peer.callsign, "N0HOST"));
    /* the link peer of a hotspot: the present client of the best SNR, else
     * the one chosen in HEAR, IPv4 from its lease */
    fu_model_init(&st);
    fu_model_parse(&st, reply_hotspot);
    st.valid = true;
    fu_app_init(&a);
    fu_app_refresh(&a, &st);
    CHECK(a.role == FU_ROLE_HOTSPOT && a.peer.addr == 0x5a1e && a.peer_auto &&
          !strcmp(a.peer.ipv4, "10.73.0.12"));
    a.uc.peer = 0x4c04;
    fu_app_refresh(&a, &st);
    CHECK(a.peer.addr == 0x4c04 && !a.peer_auto && !a.peer_seen &&
          !strcmp(a.peer.ipv4, "10.73.0.14"));
    /* a peer: the strongest partner only (the hotspot is louder) */
    fu_model_init(&st);
    fu_model_parse(&st, "ok\nstatus.role=peer\nstatus.neighbours=2\n"
        "neighbour addr=0x0001 callsign=A rssi_dbfs=-80 role=peer partner=1\n"
        "neighbour addr=0x0002 callsign=B rssi_dbfs=-40 role=hotspot "
        "partner=0\n");
    st.valid = true;
    fu_app_init(&a);
    fu_app_refresh(&a, &st);
    CHECK(a.peer.addr == 1 && a.peer_auto);
    /* the laptop network is the link mode of a peer only */
    a.link.on = true;
    a.lc.ui_link = true;
    a.role = FU_ROLE_CLIENT;
    CHECK(fu_net_step(&a, 0) == FU_NET_KEEP);
    {
        char b[32];

        CHECK(fu_net_text(&a, 0, b, sizeof(b)) == 0);
    }
    a.role = FU_ROLE_PEER;
    CHECK(fu_net_step(&a, 0) == FU_NET_START);
}

static void test_roles_hear(void)
{
    struct fu_station st;
    struct fu_app a;
    struct fu_action act;
    struct fu_hear_item it[FU_HEAR_MAX];
    int acts[PX_N], n, na;
    char b[32];

    /* a client: the networks, the clients of its network, the others */
    fu_model_init(&st);
    fu_model_parse(&st, reply_client);
    st.valid = true;
    fu_app_init(&a);
    fu_app_refresh(&a, &st);
    n = fu_hear_items(&a, &st, it, FU_HEAR_MAX);
    CHECK(n == 4 && it[0].kind == HI_NET && it[1].kind == HI_NET &&
          it[2].kind == HI_MEMBER && it[2].i == 1 && it[3].kind == HI_OTHER &&
          it[3].i == 2 && it[0].lines == 1 && it[1].section != it[2].section);
    /* the PEER view of a network: join, and ping only for its hotspot */
    tab(&a, &st, FS_HEAR, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_PEER && a.target_kind == HI_NET &&
          a.target.addr == 0x7d01 && !strcmp(a.target_net, "FART-NET") &&
          fu_nb_role(&a.target) == FU_ROLE_HOTSPOT);
    na = fu_peer_acts(&a, acts);
    CHECK(na >= 7 && acts[0] == PX_JOIN && acts[1] == PX_JOIN_ANY &&
          acts[5] == PX_PING && acts[6] == PX_PERF);
    fu_peer_act_text(&a, PX_JOIN, b, sizeof(b));
    CHECK(!strcmp(b, "Join this network"));
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_NETWORK && !strcmp(a.net_pick, "FART-NET"));
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_NETWORK && !strcmp(a.net_pick, "any"));
    /* ping goes to the gateway */
    a.peer_sel = 5;
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_PING && !strcmp(act.target.ipv4, "10.73.0.1"));
    press(&a, &st, FK_ESC, &act);
    /* another network: no ping, no perf; its BEACON follows */
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.target_kind == HI_NET && a.target.addr == 0x6c22 && a.target_seen &&
          !strcmp(a.target_net, "OPEN NET 2"));
    na = fu_peer_acts(&a, acts);
    CHECK(na == 5);
    st.net[1].snr_db = 3.0;
    fu_app_refresh(&a, &st);
    NEAR(a.target.snr_db, 3.0);
    press(&a, &st, FK_ESC, &act);
    /* a client of the network: ping and perf; another station: key only */
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.target_kind == HI_MEMBER && fu_peer_acts(&a, acts) == 2 &&
          acts[0] == PX_PING);
    press(&a, &st, FK_ESC, &act);
    press(&a, &st, FK_DOWN, &act);
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.target_kind == HI_OTHER && fu_peer_acts(&a, acts) == 0);

    /* a hotspot: its clients, the station that wants to join, others */
    fu_model_init(&st);
    fu_model_parse(&st, reply_hotspot);
    fu_model_parse_keys(&st, "ok\n"
        "stranger addr=0x0e3a callsign=N0CALL-1 why=unknown-key "
        "fp=6FQT-W2MB-9XJR-D4KE id=0e3a44556677ccdd passes=0 key_changed=0 "
        "hotspot=0 joined=1 age_s=4.0 rssi_dbfs=-77.5 snr_db=11.4 frames=5\n"
        "stranger addr=0x0b17 callsign=N0CALL-2 why=denied fp=- id=- "
        "passes=0 key_changed=0 hotspot=0 joined=0 age_s=6.0 snr_db=8.0\n");
    st.valid = true;
    fu_app_init(&a);
    fu_app_refresh(&a, &st);
    n = fu_hear_items(&a, &st, it, FU_HEAR_MAX);
    CHECK(n == 5 && it[0].kind == HI_CLIENT && it[1].kind == HI_CLIENT &&
          it[2].kind == HI_JOIN && it[2].i == 0 && it[3].kind == HI_OTHER &&
          it[3].i == 1 && it[4].kind == HI_REFUSED && it[4].lines == 1);
    tab(&a, &st, FS_HEAR, &act);
    a.sel = 1;
    press(&a, &st, FK_ENTER, &act);
    /* a client away: not heard, its lease address */
    CHECK(a.target_kind == HI_CLIENT && a.target.addr == 0x4c04 &&
          !a.target_seen && !strcmp(a.target.ipv4, "10.73.0.14"));
    na = fu_peer_acts(&a, acts);
    CHECK(acts[0] == PX_SETPEER && acts[1] == PX_AIM && acts[2] == PX_PING &&
          acts[3] == PX_PERF);
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_SET_PEER && act.target.addr == 0x4c04);
    press(&a, &st, FK_ESC, &act);
    a.sel = 2;
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.target_kind == HI_JOIN && fu_peer_acts(&a, acts) == 2 &&
          acts[0] == PX_KEY_TRUST && acts[1] == PX_KEY_DENY);
    /* Confirm key of a hotspot station gives the hotspot mark */
    {
        struct fu_neighbour h;
        char cmd[96];

        memset(&h, 0, sizeof(h));
        snprintf(h.fp, sizeof(h.fp), "AAAA-BBBB-CCCC-DDDD");
        snprintf(h.role, sizeof(h.role), "hotspot");
        fu_key_cmd(KA_TRUST, &h, cmd, sizeof(cmd));
        CHECK(!strcmp(cmd, "trust AAAA-BBBB-CCCC-DDDD hotspot"));
        snprintf(h.role, sizeof(h.role), "client");
        fu_key_cmd(KA_TRUST, &h, cmd, sizeof(cmd));
        CHECK(!strcmp(cmd, "trust AAAA-BBBB-CCCC-DDDD"));
        /* Replace key names the callsign of the screen; fartd gives
         * the new key the hotspot mark of the old one */
        snprintf(h.callsign, sizeof(h.callsign), "N0HOST");
        fu_key_cmd(KA_REPLACE, &h, cmd, sizeof(cmd));
        CHECK(!strcmp(cmd, "replace N0HOST AAAA-BBBB-CCCC-DDDD"));
        snprintf(h.role, sizeof(h.role), "hotspot");
        fu_key_cmd(KA_REPLACE, &h, cmd, sizeof(cmd));
        CHECK(!strcmp(cmd, "replace N0HOST AAAA-BBBB-CCCC-DDDD"));
        /* a station without a callsign has no Replace key, and a denied
         * key with a changed key is a denied key */
        h.key_changed = true;
        snprintf(h.auth, sizeof(h.auth), "unknown-key");
        CHECK(fu_key_state(&h) == FU_KS_CHANGED);
        snprintf(h.key_state, sizeof(h.key_state), "denied");
        CHECK(fu_key_state(&h) == FU_KS_DENIED);
    }
}

/* A backend with one radio rate (status.radio_rate_fixed): the profiles of
 * another sample rate are neither offered nor accepted. */
static void test_profile_backend(void)
{
    struct fu_station st;
    struct fu_app a;
    struct fu_action act;

    fu_model_init(&st);
    fu_model_parse(&st, "ok\nstatus.phy_profile=6\nstatus.radio_rate_fixed=125000\n"
        "status.rf_center_hz=438100000\nstatus.tx_enable=1\n");
    st.valid = true;
    fu_app_init(&a);
    fu_app_refresh(&a, &st);
    CHECK(st.radio_rate_fixed == 125000);
    CHECK(fu_app_profile_runs(&a, &st, 1) && fu_app_profile_runs(&a, &st, 6) &&
          !fu_app_profile_runs(&a, &st, 7) && !fu_app_profile_runs(&a, &st, 13));
    /* the rates of "profiles" count before the built-in table */
    a.nprof = fu_profiles_parse(a.prof, FU_PROFILES_MAX, "ok\nprofile id=1 "
        "name=x sample_rate=62500 occupied_bw_hz=21484\nprofile id=7 name=y "
        "sample_rate=125000 occupied_bw_hz=21484\n");
    CHECK(fu_app_profile_runs(&a, &st, 7));
    a.nprof = 0;
    /* the side menu goes from 6 around to 1 */
    CHECK(fu_profile_next(&a, &st) == 1);
    /* SET refuses a 110 kHz profile */
    a.screen = FS_SET;
    a.set_sel = SR_PROFILE;
    press(&a, &st, FK_ENTER, &act);
    CHECK(a.screen == FS_EDIT && a.edit_for == ED_PROFILE);
    a.edit_value = 8;
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_NONE && !strcmp(a.toast, "not on this backend"));
    a.edit_value = 2;
    press(&a, &st, FK_ENTER, &act);
    CHECK(act.type == FA_SET_PROFILE && act.value == 2);
    /* a backend that runs any rate, or a fartd without the field */
    st.radio_rate_fixed = 0;
    CHECK(fu_app_profile_runs(&a, &st, 8) && fu_profile_next(&a, &st) == 7);
}

int main(void)
{
    test_model();
    test_profile_backend();
    test_radio();
    test_app_radio();
    test_app_addr();
    test_auth_model();
    test_auth_app();
    test_link();
    test_net();
    test_txpower();
    test_side();
    test_btn_polarity();
    test_side_ping();
    test_side_menu();
    test_backlight();
    test_clock_source();
    test_info();
    test_json_field();
    test_bus_props();
    test_sta_values();
    test_rate_auto();
    test_cpu_temp();
    test_events();
    test_keys();
    test_app();
    test_ping();
    test_perf();
    test_patest();
    test_ftest();
    test_waterfall_app();
    test_busy_link();
    test_roles_model();
    test_roles_set();
    test_roles_link();
    test_roles_hear();
    if (fails) {
        fprintf(stderr, "%d check(s) failed\n", fails);
        return 1;
    }
    printf("field_ui: all checks passed\n");
    return 0;
}
