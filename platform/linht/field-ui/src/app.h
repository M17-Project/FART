/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Field UI state: screens, key handling and the test bookkeeping (ping,
 * perf). No I/O and no drawing here: fu_app_key() returns an action that
 * main.c executes, and the test functions take parsed data and the time.
 */
#ifndef FU_APP_H
#define FU_APP_H

#include <stdbool.h>
#include <time.h>

#include "linkq.h"
#include "model.h"
#include "radio.h"
#include "role.h"
#include "keys.h"
#include "wfall_app.h"


/*
 * Tabs: STA (status), HEAR (the stations heard; ENTER opens the PEER view
 * of one station inside HEAR), SET (settings), TEST (field test, PA test,
 * the waterfall, the mark in the log, the last ping or perf test).
 */
enum fu_screen {
    FS_STATUS, FS_HEAR, FS_SET, FS_TEST,
    FS_NTABS,
    FS_PEER = FS_NTABS,        /* HEAR: one station, big values, actions */
    FS_EDIT,                   /* number entry */
    FS_CHOOSE,                 /* SET: one value from a list */
    FS_CONFIRM,
    FS_PA_MENU,                /* PA test: dry run or real test */
    FS_PA_ASK,                 /* PA test: the questions before the start */
    FS_PA_RUN,                 /* PA test: progress and the big stop */
    FS_FT_MENU,                /* field test: quick or full */
    FS_FT_ROLE,                /* field test: listener or caller */
    FS_FT_ASK,                 /* field test: antenna question, PA state */
    FS_FT_RUN,                 /* field test: progress, results, summary */
    FS_PA_HOLD,                /* SET: hold ENTER to unlock the PA */
    FS_RUN,                    /* a ping or perf test: live, then the
                                * result, until ESC */
    FS_TEXT,                   /* SET: text entry (the callsign, the
                                * network name) */
    FS_KEY,                    /* SET: the own fingerprint, "New key" */
    FS_WATERFALL,              /* TEST: the waterfall module (wfall_app.h)
                                * has the screen and its keys */
};

/* The pages of STA, DOWN goes to the next one, UP back: the status, the
 * operating information of the unit, the network of a client or a hotspot
 * (not for a peer), the counters of fartd. */
enum fu_sta_page { SP_STATUS, SP_INFO, SP_NET, SP_COUNTERS, SP_N };

/* Items of the TEST menu. Ping and perf of a station are in its PEER
 * view and in the side menu (the link peer). */
enum fu_test_item { TI_FIELD, TI_PATEST, TI_WATERFALL, TI_MARK, TI_LAST,
                     TI_N };

enum fu_edit_for { ED_PERF_MINUTES, ED_MARK, ED_FREQ_KHZ, ED_CORR_HZ,
                   ED_PROFILE, ED_VOLUME, ED_AIM_MS,
                   ED_ADDR /* the node address by hand, decimal */ };
enum fu_choose_for { CH_POWER, CH_TONE, CH_LINKNET, CH_CHARGE,
                      CH_BACKLIGHT /* off after: fu_bl_minutes */,
                      CH_LINK /* "Link on?" or "Link off?": no, yes */,
                      CH_ADDR /* node address: keep, auto, new, manual */,
                      CH_AUTH /* signed links: off, open, known only */,
                      CH_BUSY /* link on, the channel is busy: cancel,
                               * waterfall, link on anyway */,
                      CH_ROLE /* peer, client, hotspot */,
                      CH_ROLE_ASK /* "ROLE HOTSPOT?": no, yes */,
                      CH_NETOPEN /* hotspot: closed, open */,
                      CH_OPEN_ASK /* "OPEN NETWORK?": no, yes */,
                      CH_BEACON /* hotspot: silent, silent-id, periodic */,
                      CH_UPLINK /* hotspot: off, USB routed, USB NAT */,
                      CH_CLNET /* client: any, the networks heard */,
                      CH_BACKEND /* radio backend: linht-hwd, linht-m33 */ };
/* Items of the channel busy question. */
enum fu_busy_item { BQ_CANCEL, BQ_WATERFALL, BQ_ANYWAY, BQ_N };
/* Items of the address choice. */
enum fu_addr_item { AI_KEEP, AI_AUTO, AI_NEW, AI_MANUAL, AI_N };
/* value of FA_SET_ADDR that is not an address */
#define FU_ADDR_AUTO 0         /* the address of the callsign */
#define FU_ADDR_NEW  (-1)      /* a new random address */
enum fu_confirm_for { CF_PERF_START, CF_TEST_STOP, CF_PA_LEVEL, CF_TUNE,
                      CF_PA_UNLOCK,
                      CF_KEY_TRUST /* the key of the PEER view: verified */,
                      CF_KEY_REPLACE /* the same for a station with a new
                                        key: its old key is denied */,
                      CF_NEW_KEY /* a new key of this station */,
                      CF_EXIT /* ESC on a tab: end the UI */ };

/* Rows of the SET screen. The rows after SR_ROLE belong to a role: Net
 * name, Network, Beacon and Uplink of a hotspot, Network of a client. */
enum fu_set_row { SR_CALLSIGN, SR_ADDR, SR_ROLE, SR_NETNAME, SR_NETOPEN,
                  SR_BEACON, SR_UPLINK, SR_CLNET,
                  SR_FREQ, SR_CORR, SR_PROFILE, SR_BACKEND, SR_POWER,
                  SR_PA,
                  SR_LINK, SR_VOLUME, SR_TONE, SR_AIM_MS, SR_BACKLIGHT,
                  SR_LINKNET, SR_CHARGE,
                  SR_SEARCH, SR_AUTH, SR_KEY, SR_N };
/* A row that needs fartd and restarts it (or changes the radio): it
 * waits while fartd restarts and while a test runs. */
bool fu_set_row_fartd(int row);
struct fu_app;
/* The row is on SET in the role of the station now (a->role). */
bool fu_set_row_shown(const struct fu_app *a, int row);
/* The row is grey: the role sets it (Signed links of a closed hotspot,
 * Laptop net of a client or a hotspot). */
bool fu_set_row_dim(const struct fu_app *a, int row);
/* The rows shown, in order, into rows (SR_N entries). Returns the count. */
int fu_set_rows(const struct fu_app *a, int *rows);

struct fu_app;

/* Actions of the PEER view (one station). The key actions are shown only
 * when they fit the key of the station (fu_peer_acts()). */
enum fu_peer_act { PX_AIM, PX_TUNE, PX_SEARCH, PX_PING, PX_PERF,
                   PX_SETPEER, PX_KEY_TRUST, PX_KEY_REPLACE, PX_KEY_DENY,
                   PX_KEY_FORGET,
                   PX_JOIN /* client: join this network */,
                   PX_JOIN_ANY /* client: join the best network */,
                   PX_N };

/*
 * The rows of HEAR, by sections that depend on the role. Peer: the
 * partners (two lines each), the stations refused by signed links, the
 * other stations, the link peer while it is not heard. Client: the
 * networks heard, the clients of its network, the refused stations, the
 * others. Hotspot: its clients, the stations that want to join, the
 * others (also the refused ones).
 */
enum fu_hear_kind { HI_STATION, HI_REFUSED, HI_PEER, HI_NET, HI_MEMBER,
                    HI_CLIENT, HI_JOIN, HI_OTHER };
struct fu_hear_item {
    enum fu_hear_kind kind;
    int i;                     /* index of st->nb, st->sx, st->net or
                                * st->cl; -1 for HI_PEER */
    int section;               /* a new section starts where it changes */
    int lines;                 /* on the screen: 2 for a partner and a
                                * refused station of a peer or a client
                                * and for the link peer not heard, else 1 */
};
#define FU_HEAR_MAX (FU_MAX_NB + FU_MAX_SX + FU_MAX_NET + FU_MAX_CL + 1)
int fu_hear_items(const struct fu_app *a, const struct fu_station *st,
                  struct fu_hear_item *items, int max);
/* The station of an item as the PEER view shows it: the neighbour row,
 * else what the network, the client slot or the stranger row knows. */
void fu_hear_target(const struct fu_app *a, const struct fu_station *st,
                    const struct fu_hear_item *it, struct fu_neighbour *n);


/*
 * Key of a station, one state for the screen (HEAR mark, PEER line):
 * NONE: fartd reports nothing (an older fartd). UNSIGNED: its frames are
 * not signed. HEARD: signed with a key that nobody confirmed here.
 * VERIFIED: the key is confirmed. DENIED: the key has the deny mark.
 * CHANGED: another verified key has its callsign. BAD: a wrong signature,
 * a counter far from our clock, or a BEACON of a key without the hotspot
 * mark.
 */
enum fu_keyst { FU_KS_NONE, FU_KS_UNSIGNED, FU_KS_HEARD, FU_KS_VERIFIED,
                FU_KS_DENIED, FU_KS_CHANGED, FU_KS_BAD };
enum fu_keyst fu_key_state(const struct fu_neighbour *n);
/* The mark of HEAR: '+' verified, '?' heard, 'X' denied, '!' changed or
 * bad, '-' unsigned, ' ' none. */
char fu_key_mark(enum fu_keyst k);
/* The key line of the PEER view ("key verified", "refused: unknown key"),
 * at most 26 characters. */
void fu_key_text(const struct fu_neighbour *n, char *buf, size_t len);
/* The station asked for our public key within FU_ASKED_KEY_S: it does
 * not know our key. */
#define FU_ASKED_KEY_S 120.0
bool fu_key_asked(const struct fu_neighbour *n);
/* The actions of the PEER view of the target, in order. Returns the
 * count. A refused station has only its key actions. */
int fu_peer_acts(const struct fu_app *a, int *acts);
/* Key actions (FA_KEY value) and the command of fartd for them.
 * KA_REPLACE is for a station with a new key (FU_KS_CHANGED): fartd
 * refuses to confirm a second key of a callsign, and "replace CALLSIGN
 * FINGERPRINT" denies the old key and confirms the new one, with the
 * hotspot mark of the old key, in one step. */
enum fu_key_act { KA_TRUST, KA_DENY, KA_FORGET, KA_REPLACE };
void fu_key_cmd(enum fu_key_act k, const struct fu_neighbour *n, char *buf,
                size_t len);
/* Signed links of SET: the mode names of fartd and of the screen
 * (index = the choice). -1 when the name is not known. */
#define FU_AUTH_MODES 3
extern const char *const fu_auth_mode[FU_AUTH_MODES];
extern const char *const fu_auth_mode_text[FU_AUTH_MODES];
int fu_auth_mode_index(const char *name);
/* "7K3M-Q9TX-B2HD-0VNC" -> group g (0..3) into buf ("7K3M"). */
void fu_fp_group(const char *fp, int g, char *buf, size_t len);

enum fu_act {
    FA_NONE,
    FA_PING,                   /* value = count, target = station */
    FA_PERF,                   /* value = minutes, target = station */
    FA_STOP,
    FA_MARK,                   /* value = mark number */
    FA_TXPOWER_NEXT,           /* side menu: the next level that may be
                                * used (fu_level_next()) */
    FA_RX_ATT,                 /* side menu: value = RX gain reduction of
                                * the attenuators, dB */
    FA_KEYLOCK,                /* side menu: value 1 = keys locked, 0 =
                                * unlocked (for the log) */
    FA_PA_START,               /* value = 0 dry run, 1 real test */
    FA_PA_STOP,                /* stop the PA test at once */
    FA_PA_KEY,                 /* a key during the real PA test: logged,
                                * no stop (value = key) */
    FA_FT_START,               /* value = schedule (0 quick, 1 full, 2 all)
                                * + FU_FT_ANTENNA when the antenna is
                                * attached (confirmed by the operator)
                                * + FU_FT_LISTENER for the listener role */
    FA_FT_STOP,                /* stop the field test at once */
    FA_FT_KEY,                 /* a key during the field test: logged */
    FA_SET_FREQ,               /* value = carrier in kHz */
    FA_SET_CORR,               /* value = correction in Hz */
    FA_SET_PROFILE,            /* value = profile */
    FA_POWER_LIST,             /* read the levels into app.levels */
    FA_SET_POWER,              /* value = level index */
    FA_UICONF,                 /* volume, tone, aim interval: store, apply */
    FA_LINKCONF,               /* a key of link.conf changed: store */
    FA_AIM,                    /* value 1 = aiming on (fast HELLO, tone),
                                * target = station */
    FA_TUNE,                   /* correction from the CFO of the target */
    FA_SEARCH,                 /* value 1 = start the search, 0 = stop */
    FA_SET_PEER,               /* target = the link peer (addr 0 = none) */
    FA_LINK,                   /* value 1 = link on, 0 = link off,
                                * FU_LINK_ANYWAY = on after the channel
                                * busy question (no second question) */
    FA_PA_LOCK,                /* value 0 = lock the PA, 1 = unlock it
                                * (held ENTER and the antenna answered) */
    FA_CALLSIGN,               /* app.text: the new callsign */
    FA_SET_ADDR,               /* value = the node address 1..65534,
                                * FU_ADDR_AUTO or FU_ADDR_NEW */
    FA_KEY,                    /* value = enum fu_key_act, target = the
                                * station (fu_key_cmd()) */
    FA_SET_AUTH,               /* value = index of fu_auth_mode */
    FA_NEW_KEY,                /* a new key pair of this station */
    FA_EXIT,                   /* link off, the exit command, end */
    FA_SET_ROLE,               /* value = enum fu_role: role.ini, then the
                                * role command restarts fartd */
    FA_ROLECONF,               /* app.rc_want: role.ini, the restart */
    FA_NETWORK,                /* app.net_pick: client network ("any" or
                                * a name), role.ini and "network NAME" */
    FA_SET_BACKEND,            /* value = enum fu_backend: radio.ini, with
                                * the profile of fu_backend_profile(), then
                                * the guarded restart of fartd */
};
#define FU_LINK_ANYWAY 2

struct fu_action {
    enum fu_act type;
    int value;
    struct fu_neighbour target;
    bool side;                 /* started by the side button */
};

enum fu_test_kind { FT_NONE, FT_PING, FT_PERF };
enum fu_test_state { TS_IDLE, TS_RUNNING, TS_DONE, TS_FAILED };

struct fu_ping {
    int count;                 /* requested */
    int sent;                  /* requests known to be sent */
    int recv;
    double min_ms, max_ms, sum_ms, last_ms;
};

#define FU_PERF_HIST 60

struct fu_perf_snap {
    double t;
    unsigned long long bytes_dlv, msdu_dlv, test_tx, test_refused;
    unsigned long long retry, fail, dropped, bursts;
    double airtime_s;
};

struct fu_perf {
    int minutes;
    unsigned size;             /* MSDU size in bytes */
    unsigned long long cap;    /* COUNT given to fartd (safety cap) */
    double t_end;              /* planned end, monotonic seconds */
    struct fu_perf_snap base, last;
    double rate_bps;           /* goodput over the last interval */
    double avg_bps;            /* goodput since the start */
    double peak_bps;
    double hist[FU_PERF_HIST]; /* goodput history, one sample per poll */
    int nhist;
};

struct fu_test {
    enum fu_test_kind kind;
    enum fu_test_state state;
    struct fu_neighbour target;
    double t_start;            /* monotonic seconds */
    char note[32];             /* failure reason or stop reason */
    bool side;                 /* started by the side button */
    struct fu_ping ping;
    struct fu_perf perf;
};

/*
 * Side button (KEY_O) and PTT (KEY_P): value 1 = pressed, 0 = released
 * (fu_input_read() turns the values of the old inverted keypad driver
 * around). A hold of long_s fires FU_SIDE_LONG while the button is still
 * down, and the release after it reports FU_SIDE_UP; a shorter press does
 * nothing. The PTT acts only on a hold of FU_PTT_LONG_S, so a touch
 * cannot switch the link. The side button opens the side menu at once
 * (fu_app_side()), and held FU_PA_HOLD_S it stops a field or PA test.
 */
#define FU_PTT_LONG_S 1.5
/* Link on after a wake of the receiver of fartd: the wait for the first
 * verdict of the busy detector (about 3 s after the wake, FD_BUSY_START_S
 * of fartd), its time limit and the poll of "busy". */
#define FU_LISTEN_VERDICT_S 3.0
#define FU_LISTEN_MAX_S 6.0
#define FU_LISTEN_POLL_S 0.25

enum fu_side_ev { FU_SIDE_NONE, FU_SIDE_LONG, FU_SIDE_UP };

struct fu_side {
    bool down;
    bool long_done;
    double t_down;
    double long_s;
};

/* A button that fires after a hold of long_s seconds. */
void fu_btn_init(struct fu_side *s, double long_s);
/* One evdev value (0 = pressed, 1 = released, 2 = repeat). */
enum fu_side_ev fu_side_input(struct fu_side *s, int value, double now);
/* Call from the timer: reports the long press while the button is held. */
enum fu_side_ev fu_side_tick(struct fu_side *s, double now);
/* Seconds until fu_side_tick() can fire, or -1. */
double fu_side_wait(const struct fu_side *s, double now);

/*
 * Link state of the field UI, shown in the header and by the green LED.
 * OFF: the link is off. SEARCHING: on, the peer is not heard. CONNECTING:
 * the peer is heard, but the link is not proven both ways yet. ACTIVE:
 * heard within FU_LINK_HEARD_S, SNR at least fu_link_snr_min() of the
 * profile, and the peer answered us (an echo of the probe ping or of a
 * ping of the operator) within FU_LINK_REV_S. BUSY: heard and the SNR
 * as for ACTIVE, and the link quality (linkq.h) is BUSY: the channel or
 * the MAC is saturated, so the probe comes late or not at all, but the
 * radio link is fine. It counts as up (fu_link_up()) for the LED, the
 * probe and the HELLO interval.
 */
enum fu_link_state { FL_OFF, FL_SEARCH, FL_FOUND, FL_LINK, FL_BUSY,
                     FL_READY };

#define FU_LINK_HEARD_S 15.0   /* ACTIVE: a frame of the peer this recent */
#define FU_LINK_LOST_S 30.0    /* SEARCHING: no frame for this long */
#define FU_LINK_REV_S 35.0     /* ACTIVE: the peer answered this recently */
#define FU_LINK_PROBE_FOUND_S 4.0   /* probe ping interval, CONNECTING */
#define FU_LINK_PROBE_LINK_S 10.0   /* probe ping interval, ACTIVE */
#define FU_LINK_SNR_HYST 2.0   /* ACTIVE ends this far below the limit */

struct fu_link {
    bool on;
    enum fu_link_state state;
    double t_state;            /* monotonic time of the last change */
    double t_rev;              /* the peer answered us (probe or ping) */
    int probe_fail;            /* probes without an echo in a row */
    double t_probe;            /* start of the last probe */
    long long frames;          /* rx_frames of the peer at the last poll */
    double t_frame;            /* a new frame of the peer was seen */
    bool busy;                 /* the link quality is BUSY (fu_link_busy) */
};

/*
 * The link of a client and of a hotspot (fu_link_update_role()). Client:
 * SEARCHING while it scans or was refused, CONNECTING while it joins or
 * the hotspot has not answered the probe yet, ACTIVE when associated and
 * the hotspot answered, BUSY as for a peer. Hotspot: READY while no client
 * is present, ACTIVE with a present client, BUSY as for a peer with the
 * link peer. The green LED blinks slowly while READY (FU_LED_READY_S on,
 * as long off).
 */
#define FU_LED_READY_S 1.5

/* "OFF", "SEARCHING", "CONNECTING", "ACTIVE", "BUSY", "READY". */
const char *fu_link_name(enum fu_link_state s);
/* SNR (dB) that the profile needs for ACTIVE: about 3 dB above its 1 %
 * PER point (the "low SNR" limit of the field test). */
double fu_link_snr_min(unsigned profile);
void fu_link_init(struct fu_link *l);
/* Link on or off at now. */
void fu_link_set(struct fu_link *l, bool on, double now);
/*
 * After a poll: peer is the row of the link peer in the table, or NULL.
 * Returns true when the state changed.
 */
bool fu_link_update(struct fu_link *l, const struct fu_neighbour *peer,
                    unsigned profile, double now);
/* After a poll, in the role of the station: a peer as fu_link_update(),
 * a client from its association, a hotspot from its present clients. peer
 * is the row of the link peer. */
bool fu_link_update_role(struct fu_link *l, enum fu_role role,
                         const struct fu_station *st,
                         const struct fu_neighbour *peer, double now);
/* A probe or ping to the peer ended: ok = an echo came back. */
void fu_link_answer(struct fu_link *l, bool ok, double now);
/* A probe ping is due now (CONNECTING, ACTIVE, BUSY). */
bool fu_link_probe_due(const struct fu_link *l, double now);
/*
 * After a poll, before fu_link_update(): the link quality of the link
 * peer (a->lq) while the link is on, and its BUSY into the link state.
 * With the link off or without fartd it is reset. Returns true when the
 * shown quality changed (main.c logs it).
 */
struct fu_app;
bool fu_app_link_quality(struct fu_app *a, const struct fu_station *st,
                         bool fartd_ok, double now);
/* ACTIVE or BUSY: the link works both ways. */
bool fu_link_up(enum fu_link_state s);
/* The link quality says BUSY (call before fu_link_update()). */
void fu_link_busy(struct fu_link *l, bool busy);

/*
 * Green LED of the link: off for OFF; a fast blink (4 Hz) while
 * SEARCHING; a short flash for every new frame of the peer while
 * CONNECTING; on while ACTIVE, with a short off-blink every 3 s (the UI
 * is alive). fu_led_next(): seconds until the LED can change, -1 = not
 * before the next poll.
 */
#define FU_LED_FAST_S 0.125
#define FU_LED_FLASH_S 0.08
#define FU_LED_ALIVE_S 3.0
#define FU_LED_BLINK_S 0.15
bool fu_led_green(const struct fu_link *l, double now);
double fu_led_next(const struct fu_link *l, double now);

/*
 * Standalone PA test (fart-pa-test@dry|real.service). The UI only starts
 * and stops the unit and shows its status file; it never touches the
 * radio. Status file /run/fart-patest/status.json, one JSON object.
 */
struct fu_patest {
    bool valid;                /* the file was read and parsed */
    char state[16];            /* starting, running, done, stopped, failed */
    char mode[8];              /* dry, real */
    char phase[12];            /* cal, sync, gap, gmsk, qam, id, safe */
    char reason[64];
    int step, steps;
    bool pa;                   /* a PA level is selected now */
    int pa_line;               /* 0 low, 1 high, -1 unknown */
    double elapsed_s, total_s;
    double vbat, ibat, tdie, cpu;
    bool has_drive;
    double drive_db, est_dbm;
};

/* Parse the status file text. 0, or -1 when it is not the PA test's. */
int fu_patest_parse(struct fu_patest *t, const char *json);
/* The test has ended (done, stopped, failed). */
bool fu_patest_final(const struct fu_patest *t);

/*
 * Stop of the real PA test: only the side button held this long. Longer
 * than any burst (0.74 s), so a false press made by the RF of a burst,
 * which the LinHT Rev C shows with the PA on, cannot stop it. The dry run stops on any key.
 */
#define FU_PA_HOLD_S 1.5
/* True while the side button has been held for FU_PA_HOLD_S. */
bool fu_pa_hold(const struct fu_side *s, double now);
struct fu_app;
/* The PA test of this UI runs in real mode (the stop needs the hold). */
bool fu_pa_real_running(const struct fu_app *a);

/* Questions before the start, per mode. */
#define FU_PA_ASK_MAX 4
int fu_patest_questions(int mode, const char *const **lines);

/*
 * Two-unit field test (fart-field-test@quick|full.service). The UI starts
 * and stops the unit and shows /run/fart-ftest/status.json and the step
 * list results.txt. It never touches the radio.
 */
struct fu_ftest {
    bool valid;
    char state[16];            /* starting, waiting, listening, answering,
                                * calling, running, done, stopped, failed */
    char ft_role[10];          /* listener, caller, "" (old runner) */
    char sched[8];             /* quick, full */
    char role[4];              /* A (first started), B, "" while waiting */
    char run[24];
    char peer[16];
    char step_name[16];
    char test[20];
    char link[12];             /* searching, up, none, search */
    char reason[64];
    char warn[32];
    char pa_why[40];
    char last_outcome[32];
    char last_run[32];
    int run_no;                /* number of the run in this session, 0 = none */
    int runs_ok, runs_failed;
    char plan[20];             /* levels and expected time of the run,
                                * "b+9-PA2 4.6m", "" = none */
    char txl[8];               /* TX level now: bench, +10, +20, PA1, PA2 */
    int step, steps, n_ok, n_fail, n_skip;
    bool pa_both, pa_local, pa_conf;
    bool scan;                 /* searching the peer (TX level, RX gain) */
    double rx;                 /* RX gain reduction now, dB; NAN = unknown */
    double elapsed_s, wait_s;
    double vbat, pbat, soc, snr, rssi;   /* NAN = unknown */
    /* LISTENER: callers heard since the last run that led to no run, the
     * caller and its SNR in dB when it was heard (NAN = unknown) */
    int heard_n;
    char heard_call[16];
    double heard_snr;
    /* CALLER: seconds of this call, its TX levels ("b+9-2W") and whether
     * any station answered (decoded) */
    double call_s;
    char call_lv[16];
    bool call_heard;
    /* the busy channel detector of the runner's fartd: "busy", "clear",
     * "unknown", "" = not reported; the share of foreign signals, NAN */
    char busy[10];
    double busy_pct;
};

/* The caller shows "no reply" after this many seconds without a decoded
 * answer. */
#define FU_FT_NOREPLY_S 30

#define FU_FT_RES_MAX 80
struct fu_ftres {
    char v[6];                 /* ok, fail, skip, .. (not run yet) */
    char name[12];
    char why[40];
    char rx[8];                /* RX gain reduction of A/B in dB, "35/37" */
};

int fu_ftest_parse(struct fu_ftest *t, const char *json);
/* results.txt: one "V<TAB>NAME<TAB>WHY[<TAB>RX]" line per step. Returns
 * the count. */
int fu_ftest_results(struct fu_ftres *r, int max, const char *text);
/* Text of a result line after the step name (at most FU_FT_LINE_W - 9
 * characters): the RX gain reductions of A/B, then the reason. */
#define FU_FT_LINE_W 24
void fu_ftres_text(const struct fu_ftres *r, char *out, size_t len);
/* The list for the screen, readable at a glance: the steps that passed
 * first ("30dB 141k 2%": SNR, goodput, PER; "30dB 118/163k 2%" with
 * the goodput with aggregation after the slash), then the failed ones with
 * their reason, then the steps not run yet, and the skipped steps as one
 * line per reason ("18 skip  too weak"). *first_pending: index of the
 * first step not run yet, or the count. Returns the number of lines. */
int fu_ftres_view(const struct fu_ftres *in, int n, struct fu_ftres *out, int max,
                  int *first_pending);
/* Text of one item of the TEST menu. */
void fu_test_item_text(const struct fu_app *a, int i, char *buf, size_t len);
/* Schedules of the field test (index = ft_sched) and the value of the
 * start action: schedule + FU_FT_ANTENNA when the antenna is confirmed
 * + FU_FT_LISTENER when the operator chose the listener role (else the
 * caller). */
#define FU_FT_SCHEDS 3
#define FU_FT_ANTENNA 4
#define FU_FT_LISTENER 8
extern const char *const fu_ft_sched_name[FU_FT_SCHEDS];   /* quick ... */
/* The runner has ended (done, stopped, failed). */
bool fu_ftest_final(const struct fu_ftest *t);
/* The field test of this UI runs: keys are ignored, the side button held
 * for FU_PA_HOLD_S stops it. */
bool fu_ft_running(const struct fu_app *a);
/* A field or PA test started from this UI still owns the radio: it runs,
 * and not only its result screen is open. */
bool fu_test_owns_radio(const struct fu_app *a);

struct fu_app {
    enum fu_screen screen;
    enum fu_screen tab;        /* last main screen, for ESC */
    int sel;                   /* HEAR: selected station */
    bool hear_peer;            /* HEAR shows the PEER view of target */
    int peer_sel;              /* PEER view: selected action */
    int sta_page;              /* STA: enum fu_sta_page */
    struct fu_neighbour target;   /* station of the PEER view */
    enum fu_hear_kind target_kind;  /* its section of HEAR */
    char target_net[FU_NAME_LEN];   /* HI_NET: the name of the network */
    struct fu_neighbour test_target;  /* of the next perf test */
    int test_sel;              /* TEST menu */
    enum fu_screen run_back;   /* ESC of the run screen goes here */
    bool target_seen;          /* in the table at the last poll */
    struct fu_cfo_avg cfo;     /* CFO of the target */
    enum fu_edit_for edit_for;
    int edit_value, edit_min, edit_max;
    bool edit_fresh;           /* the next digit replaces the value */
    enum fu_screen edit_back;  /* ESC of the number entry goes here */
    int edit_step;             /* UP/DOWN step of the number entry */
    bool edit_signed;          /* '#' changes the sign */
    enum fu_confirm_for confirm_for;
    enum fu_screen confirm_back;
    bool can_exit;             /* ESC on a tab ends the UI (--exit-cmd) */
    int ping_count;            /* pings of the PEER view */
    int perf_minutes;
    int mark_no;
    int side_ping_count;       /* echoes of the ping of the side menu */
    struct fu_test test;
    /* Large overlay (the ping of the side menu, link on or off), shown until
     * overlay_until. */
    char overlay_title[16];
    char overlay[16];
    /* node address watch (fu_app_addr_watch()) */
    bool addr_seen, addr_conf, addr_by_ui;
    unsigned addr_last;
    unsigned long long addr_moved_last;
    double addr_conf_t;
    char addr_text[12];
    char overlay_sub[32];
    bool overlay_bad;
    double overlay_until;
    char toast[32];
    double toast_until;
    /* side menu: open while the side button is held; the keys locked by
     * its cell 1 (only the side menu works then) */
    bool menu;
    bool keylock;
    /* backlight: off after uc.backlight_min without a press (fu_bl_*) */
    bool bl_off;
    double bl_t;               /* the last press, monotonic */
    /* PA test */
    int pa_mode;               /* 0 dry run, 1 real test */
    int pa_ask;                /* index of the question on screen */
    bool pa_active;            /* started from this UI, not ended yet */
    struct fu_patest pa;
    /* field test */
    int ft_sched;              /* 0 quick, 1 full, 2 all */
    int ft_ask_sel;            /* antenna question: 0 attached, 1 not */
    int ft_role_sel;           /* role screen: 0 listener, 1 caller */
    bool ft_listener;          /* role chosen last (initially caller) */
    int ft_pa_conf;            /* pa_allow of the config: 1, 0, -1 unknown */
    bool ft_active;            /* started (or found running), not ended */
    int ft_scroll;             /* first result line shown */
    struct fu_ftest ft;
    struct fu_ftres ftres[FU_FT_RES_MAX];
    int ft_nres;
    /* SET */
    int set_sel;
    /* text entry: multi-tap on the digit keys like a phone keypad (2 =
     * A B C 2, ..., 1 = 1 -), UP/DOWN pick the character, P1 deletes,
     * P2 ends the character */
    char text[FU_NAME_LEN];
    bool text_net;             /* the network name, else the callsign */
    int text_key;              /* digit of the last tap, -1 = none */
    double text_t;             /* time of the last tap */
    int text_tap;              /* taps on that key */
    enum fu_choose_for choose_for;
    int choose_sel, choose_n;
    bool link_want;            /* CH_LINK: the question is "Link on?" */
    struct fu_levels levels;   /* filled by main.c on FA_POWER_LIST */
    int fartd_pa;              /* pa_allow of fartd: 1, 0, -1 unknown */
    int pa_pending;            /* PA level that waits for the antenna */
    bool pa_confirmed;         /* antenna confirmed in this UI session */
    char m33_why[32];          /* why the unit cannot run linht-m33 (set
                                * by main.c), "" = it can */
    double band_lo_hz, band_hi_hz;
    struct fu_profile prof[FU_PROFILES_MAX];
    int nprof;
    struct fu_uiconf uc;
    struct fu_linkconf lc;
    /* the role: role.ini as the UI wrote or read it, the change that
     * FA_SET_ROLE and FA_ROLECONF write, the role now (fu_app_refresh()),
     * the role and the network chosen on SET or in the PEER view, the
     * names of the networks when the choice opened, the pool of a hotspot
     * ([hotspot] ipv4_pool of the include, "" = unknown) */
    struct fu_roleconf rc, rc_want;
    enum fu_role role;
    int role_pick;
    char net_pick[FU_NAME_LEN];
    char clnet[FU_MAX_NET][FU_NAME_LEN];
    char pool[40];
    /*
     * The link peer: the station chosen in HEAR ("Link with this
     * station", uc.peer, kept), else the strongest station heard
     * (peer_auto). peer.addr 0 = none.
     */
    struct fu_neighbour peer;  /* last row of the peer in the table */
    bool peer_seen;            /* the peer is in the table now */
    bool peer_auto;            /* the strongest heard, not chosen */
    /* quiet lease of linht-chargerd while the link is on with Charger
     * = quiet: 0 not wanted, 1 held, -1 refused (quiet_why) */
    int quiet;
    char quiet_why[16];
    struct fu_link link;
    struct fu_lq lq;           /* quality of the link peer (linkq.h) */
    char link_line[32];        /* fart-link status line, "" = none */
    /* the laptop network (fart-link.target): on while the link is on
     * and Laptop net is on (fu_net_step) */
    bool net_on;               /* this UI asked for it */
    double net_t0;             /* when it asked (mono) */
    double net_t;              /* the last start request (mono) */
    /* aiming and search: the station of focus */
    bool aim;                  /* fast HELLOs and the tone */
    struct fu_neighbour focus;
    bool focus_seen;
    struct fu_search search;
    char busy[24];             /* "fartd restarts" etc., "" = none */
    double busy_until;
    /* the waterfall (FS_WATERFALL): a module of its own with its state,
     * keys and requests to fartd (wfall_app.h); main.c gives it its host */
    struct fu_wfa wf;
    /* the channel busy question and the QRM of the link: shown from the
     * first busy state while the link is on, until the link is off */
    struct fu_busy busyq;
    double busyq_hz;           /* the carrier and the profile of it */
    unsigned busyq_profile;
    bool qrm;
    enum fu_screen choose_back;   /* ESC of the choice screen goes here */
};

/* The tab a screen belongs to (for the footer and the tab keys). */
enum fu_screen fu_screen_tab(const struct fu_app *a, enum fu_screen s);

/*
 * The two radio backends of the LinHT (SET, Backend): linht-hwd, the
 * samples of the SX1255 through ALSA to fartd, and linht-m33, the front
 * end on the Cortex-M33, which runs the SX1255 at FU_M33_RATE only (the
 * profiles 1 to 6).
 */
enum fu_backend { FU_BACKEND_HWD, FU_BACKEND_M33, FU_BACKEND_N };
extern const char *const fu_backend_name[FU_BACKEND_N];
#define FU_M33_RATE 125000
/* The backend of the name, -1 for another one (virtual, alsa, ""). */
int fu_backend_index(const char *name);
/* The short name for STA ("hwd", "m33"), "" for another backend. */
const char *fu_backend_short(const char *name);
/* The profile for fartd on backend b: the one now when b runs it, else
 * the highest profile that b runs and whose signal fits in the band; 0
 * when there is none. */
unsigned fu_backend_profile(const struct fu_app *a, const struct fu_station *st,
                            enum fu_backend b);

/* Profile and frequency checks of the SET screen. */
double fu_app_bw(const struct fu_app *a, unsigned profile);
/* The backend of fartd runs the profile: its sample rate divides
 * status.radio_rate_fixed, or the backend has no fixed rate (or fartd did
 * not report one). */
bool fu_app_profile_runs(const struct fu_app *a, const struct fu_station *st,
                         unsigned profile);

void fu_app_init(struct fu_app *a);

/* Handle one key. Returns true if the screen must be redrawn. */
bool fu_app_key(struct fu_app *a, const struct fu_station *st,
                enum fu_key k, double now, struct fu_action *act);

void fu_app_toast(struct fu_app *a, const char *msg, double now);

/*
 * Key 5 of the side menu: ping the link peer, else the station of the
 * PEER view. Returns true with act filled, or false with a toast. It
 * never changes the screen.
 */
bool fu_app_side_ping(struct fu_app *a, const struct fu_station *st,
                      double now, struct fu_action *act);

/*
 * Backlight off after uc.backlight_min minutes without a press of a key,
 * the side button or the PTT, on every screen and in the tests. The press
 * that turns it on again does nothing else.
 * fu_bl_press(): a press at now; true when it only turned the backlight
 * on (the caller drops it). fu_bl_tick(): true when the backlight goes
 * off now. fu_bl_wait(): seconds until then, -1 = never.
 */
bool fu_bl_press(struct fu_app *a, double now);
bool fu_bl_tick(struct fu_app *a, double now);
double fu_bl_wait(const struct fu_app *a, double now);

/*
 * The side menu, laid out like the keypad (as the macro menu of OpenRTX):
 * the side button opens it over any screen as soon as it goes down, a
 * digit runs the hot action of its cell while the button is held, and the
 * release closes it. fu_hot_keys is the one table of the actions: entry
 * d - 1 is the action of the key d.
 */
enum fu_hot { HK_LOCK, HK_PROFILE, HK_TXPOWER, HK_RXATT, HK_PING, HK_PERF,
              HK_LINK, HK_MARK, HK_VOLUME, HK_REC, HK_N };
#define FU_HOT_KEYS 9
/* The side menu depends on the screen: fu_hot_keys on STA, HEAR and SET,
 * fu_hot_keys_wf in the waterfall (HK_N = an empty cell), whose cell
 * HK_REC is the module's (fu_wfa_rec_cell(), fu_wfa_rec_press()). TEST
 * and the field test have no side menu. */
extern const enum fu_hot fu_hot_keys[FU_HOT_KEYS];
extern const enum fu_hot fu_hot_keys_wf[FU_HOT_KEYS];
/* The action of key d (1..9) of the side menu on the screen now, HK_N for
 * an empty cell. */
enum fu_hot fu_hot_at(const struct fu_app *a, int d);
/* The side menu opens on this screen. */
bool fu_side_menu_here(const struct fu_app *a);
/* Name of a hot action for the log ("keylock", "profile", ...). */
const char *fu_hot_name(enum fu_hot h);
/* The RX gain reductions of HK_RXATT, by the two attenuators (dB). */
#define FU_RXATT_N 5
extern const double fu_rxatt_db[FU_RXATT_N];
/* The next of them after the reduction r (dB) now, the first after the
 * last one. */
double fu_rxatt_next(double r);
/* The side button went down (true) or up: the menu opens or closes.
 * While a field or PA test owns the radio it does not open, because the
 * side button held FU_PA_HOLD_S stops the test. */
void fu_app_side(struct fu_app *a, bool down);
/* The tone volumes of key 9, after 0 (muted); after the last one it is
 * muted again. */
#define FU_VOLUME_STEPS 4
extern const int fu_volume_steps[FU_VOLUME_STEPS];
/* The volume after v in that rotation. */
int fu_volume_next(int v);
/* The cell of key d (1..9): its label ("prof", the digit is drawn
 * before it) and its state now ("P8"), and whether it acts now (locked
 * keys: only the lock). */
void fu_hot_text(const struct fu_app *a, const struct fu_station *st, int d,
                 char *label, size_t llen, char *val, size_t vlen);
bool fu_hot_enabled(const struct fu_app *a, int d);
/* Key d of the side menu: the action, or a toast. Returns true when the
 * screen changes. */
bool fu_app_hot(struct fu_app *a, const struct fu_station *st, int d,
                double now, struct fu_action *act);
/* Profile after the one now in the rotation of the side menu (1..13, then
 * 1 again), skipping a profile whose signal does not fit in the band and
 * one that the backend cannot run (fu_app_profile_runs()). */
unsigned fu_profile_next(const struct fu_app *a, const struct fu_station *st);

/*
 * PTT held FU_PTT_LONG_S: link on (needs a link peer) or off. Returns
 * true with act filled (FA_LINK), or false with a toast.
 */
bool fu_app_ptt(struct fu_app *a, double now, struct fu_action *act);

/*
 * The channel busy question: fartd reported a busy channel when the link
 * was to go on (main.c reads "busy" for every FA_LINK on). The choice
 * screen asks: cancel (the link stays off), waterfall (it opens), link on
 * anyway (FA_LINK with FU_LINK_ANYWAY; FART still transmits only while it
 * detects no foreign signal).
 */
void fu_app_busy_question(struct fu_app *a, const struct fu_station *st,
                          const struct fu_busy *b);
/* The text of the busy values for the question and STA: "busy 45 % of
 * 10 s" or "carrier +22 dB". */
void fu_busy_text(const char *cause, double share_pct, double window_s,
                  double carrier_db, char *buf, size_t len);
/* After each poll: the QRM mark of the link. It comes with the first busy
 * state while the link is on and stays until the link is off. Returns
 * true when it changed. */
bool fu_app_qrm_update(struct fu_app *a, const struct fu_station *st);

/* The link cannot be switched now: the field test or the PA test runs
 * (the PTT does nothing, the Link row of SET says so). */
bool fu_app_link_locked(const struct fu_app *a);

/*
 * The laptop network (fart-link.target) follows the link AND Laptop net
 * (lc.ui_link), in any order of the two: call after a change of either,
 * at the start of the UI and after each read of the fart-link status.
 * Returns FU_NET_START (run "fart-link on"), FU_NET_STOP ("fart-link
 * off") or FU_NET_KEEP. A start is asked again every FU_NET_RETRY_S while
 * the status file has no "up" line. Only a link mode this UI started is
 * stopped (a "fart-link enable" at boot stays).
 */
#define FU_NET_RETRY_S 20.0
enum fu_net_cmd { FU_NET_KEEP, FU_NET_START, FU_NET_STOP };
enum fu_net_cmd fu_net_step(struct fu_app *a, double now);
/*
 * The NET line of STA: "up 1>2 PC", "starting", "down", "off". Returns
 * 0 no line (link off and no link mode), 1 up, 2 starting, 3 down (wanted,
 * not up), 4 off (link on, Laptop net off).
 */
int fu_net_text(const struct fu_app *a, double now, char *buf, size_t len);

/* After each poll of fartd: an overlay when a conflict of the node
 * address starts (again every FU_ADDR_REMIND_S while it lasts) and when
 * fartd moved to a new address by itself. */
#define FU_ADDR_REMIND_S 30.0
void fu_app_addr_watch(struct fu_app *a, const struct fu_station *st,
                       double now);
void fu_app_overlay(struct fu_app *a, const char *title, const char *text,
                    const char *sub, bool bad, double now);

/* After a poll: follow the shown stations, the peer and the CFO mean in
 * the new table. */
void fu_app_refresh(struct fu_app *a, const struct fu_station *st);

/* Rows of HEAR (fu_hear_items()); the link peer is the last row of a
 * peer while it is not heard (so that it can be aimed at before it is
 * heard: with the link off nobody transmits). */
int fu_hear_count(const struct fu_app *a, const struct fu_station *st);
/* The link peer row of HEAR (not heard). */
bool fu_hear_peer_row(const struct fu_app *a, const struct fu_station *st,
                      int i);

/*
 * PA lock, one state for the operator: pa_allow of the field test
 * (field-test.conf) and of fartd (radio.ini), which SET always changes
 * together. FU_PA_OPEN only when both are yes (fartd as it reports it);
 * anything else is FU_PA_LOCKED. Locking is immediate; unlocking needs
 * ENTER held FU_PA_UNLOCK_S on the PA row and the antenna question.
 */
enum fu_pa_lock { FU_PA_LOCKED, FU_PA_OPEN };
#define FU_PA_UNLOCK_S 2.0
enum fu_pa_lock fu_pa_lock_state(const struct fu_app *a);
const char *fu_pa_lock_name(enum fu_pa_lock l);
/* ENTER has been held FU_PA_UNLOCK_S: on the hold screen this asks for
 * the antenna. Returns true when the screen changed. */
bool fu_app_enter_held(struct fu_app *a, double now);

/* Text of one row of the SET screen. */
/* fartd says that another station has the node address of this one and
 * that it can not move by itself (a fixed address). */
bool fu_addr_conflict(const struct fu_station *st);
void fu_set_row_text(const struct fu_app *a, const struct fu_station *st,
                     int row, char *label, size_t llen, char *val,
                     size_t vlen);
/* Text of one item of the choice list, and its title. */
void fu_choose_item(const struct fu_app *a, int i, char *buf, size_t len);
const char *fu_choose_title(const struct fu_app *a);
/* Multi-tap: a tap of key 0..9 at now on the text. Within
 * FU_TEXT_TAP_S on the same key the last character steps on. At most
 * FU_TEXT_MAX characters for a callsign, FU_NAME_LEN - 1 for a network
 * name. */
#define FU_TEXT_TAP_S 1.0
#define FU_TEXT_MAX 10
void fu_text_tap(struct fu_app *a, int digit, double now);
/* UP/DOWN: the last character steps through A..Z, 0..9, "-". */
void fu_text_step(struct fu_app *a, int dir);

/* Text of one action of the PEER view. */
void fu_peer_act_text(const struct fu_app *a, int i, char *buf, size_t len);

/* ---- ping: lines of iputils ping output */
void fu_ping_begin(struct fu_test *t, const struct fu_neighbour *nb,
                   int count, double now);
/* Returns true if the line changed the stats. */
bool fu_ping_line(struct fu_ping *p, const char *line);
double fu_ping_loss_pct(const struct fu_ping *p);
void fu_ping_end(struct fu_test *t, bool ok, const char *note);

/* ---- perf: fartd traffic generator, goodput from MAC counters */
/* MSDU cap for "minutes" at the raw bit rate (upper bound of what the
 * saturated generator can send), so the test ends even without the UI. */
unsigned long long fu_perf_cap(int minutes, double raw_bit_rate,
                               unsigned size);
void fu_perf_snap(struct fu_perf_snap *s, const struct fu_station *st,
                  double now);
void fu_perf_begin(struct fu_test *t, const struct fu_neighbour *nb,
                   int minutes, unsigned size, unsigned long long cap,
                   const struct fu_station *st, double now);
/* Add one poll. Returns true when the planned time is over. */
bool fu_perf_sample(struct fu_test *t, const struct fu_station *st,
                    double now);
void fu_perf_end(struct fu_test *t, bool ok, const char *note);

#endif
