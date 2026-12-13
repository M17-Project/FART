/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The waterfall of the TEST page as a module of its own: its state, its
 * keys, its question on leaving, its requests to fartd and its part of
 * the side menu. The rest of the UI only calls the functions below:
 *
 *   fu_wfa_open()     ENTER on the row of TEST, or "waterfall" of the
 *                     channel busy question
 *   fu_wfa_key()      every key while the screen is open; FU_WF_LEFT when
 *                     the module closed itself (the UI goes back to TEST)
 *   fu_wfa_tick()     from the main loop, also while the backlight is off:
 *                     it asks fartd for the new rows every 250 ms and for
 *                     the recording every second; fu_wfa_next() is the
 *                     time of the next request
 *   fu_wfa_draw()     the screen (wfall_ui.c), fu_wfa_hint() its footer
 *   fu_wfa_rec_cell(), fu_wfa_rec_press()
 *                     the "rec" cell that the waterfall adds to the side
 *                     menu
 *   fu_wfa_close()    leave from outside (the receiver home)
 *
 * There is no idle timeout: the operator may watch the band for hours,
 * also with the backlight off, and the rows measured meanwhile are on the
 * screen when it lights up again. What brings the receiver home when the
 * UI dies is the watchdog of fartd (10 s after the last "spectrum" or
 * "scan"), which fu_wfa_tick() feeds as long as the screen is open.
 *
 * The module does its I/O through struct fu_wf_host, which main.c fills
 * with the control socket, the toasts and the event log, and the tests
 * with a fake. The picture itself (rows, colours, pixels) is wfall.h.
 */
#ifndef FU_WFALL_APP_H
#define FU_WFALL_APP_H

#include <stdbool.h>
#include <stddef.h>

#include "keys.h"
#include "model.h"
#include "wfall.h"

/* UP/DOWN tune by the channel grid of the band, P1/P2 (LEFT/RIGHT) by
 * half of the shown span. */
#define FU_WF_STEP_HZ 25000.0
#define FU_WF_POLL_S 0.25      /* "spectrum": one row of fartd */
#define FU_WF_REC_S 1.0        /* "rec": the recording and the space */
#define FU_WF_REPLY 16384      /* 8 rows of 2 x 512 hex digits and more */

/* What the module needs from the rest of the UI. */
struct fu_wf_host {
    void *user;
    /* One command to fartd. Returns true for an "ok" answer, which is
     * then in reply; false with the error text in reply ("" when fartd
     * did not answer). */
    bool (*cmd)(void *user, const char *cmd, char *reply, size_t len);
    void (*toast)(void *user, const char *text);
    /* An event of the session log: waterfall_open, waterfall_close,
     * scan, rec_start, rec_stop. text: an error or the path, "" = none. */
    void (*event)(void *user, const char *type, double freq_hz,
                  double home_hz, bool ok, const char *text);
    /* The signal of the profile at this channel centre fits the band
     * (the check of the Freq row of SET). */
    bool (*band_ok)(void *user, double center_hz);
    /* "yes" to "USE ... MHz?": the setting takes the frequency, by the
     * path of the Freq row of SET. */
    void (*use_freq)(void *user, double hz);
};

enum fu_wf_res { FU_WF_STAY, FU_WF_LEFT };

struct fu_wfa {
    const struct fu_wf_host *host;    /* NULL: no I/O (tests of the app) */
    bool open;
    bool asking;               /* the question "USE ... MHz?" on leaving */
    int ask_sel;               /* 0 no, 1 yes */
    double home_hz;            /* the carrier of the settings */
    double hz;                 /* the frequency the receiver looks at */
    struct fu_wfall pic;
    struct fu_rec rec;         /* the answer of "rec"; valid = read */
    double next_poll, next_rec;
    struct fu_spec_reply spec; /* the last answer of "spectrum" */
    char reply[FU_WF_REPLY];
};

void fu_wfa_init(struct fu_wfa *w, const struct fu_wf_host *host);
/* Open on the carrier of the settings: the picture starts empty and the
 * first request goes at the next tick. */
void fu_wfa_open(struct fu_wfa *w, double home_hz, bool link_on, double now);
/* Close: a recording stops, the receiver goes home ("scan off", also when
 * the module thinks it is home: fartd may still scan). */
void fu_wfa_close(struct fu_wfa *w);
/* One key. can_tune: the link is off (with the link on the waterfall
 * only looks). Returns FU_WF_LEFT when the module closed. */
enum fu_wf_res fu_wfa_key(struct fu_wfa *w, enum fu_key k, bool can_tune,
                          double now);
/* The requests that are due now. Returns true when the picture or the
 * recording changed (the screen needs a frame). */
bool fu_wfa_tick(struct fu_wfa *w, double now);
/* Monotonic time of the next request; a huge value when closed. */
double fu_wfa_next(const struct fu_wfa *w);
/* The profile changed (a new bin width): the receiver stays where the
 * waterfall looks. */
void fu_wfa_profile_changed(struct fu_wfa *w);
/* The receiver looks away from the carrier of the settings. */
bool fu_wfa_tuned(const struct fu_wfa *w);
/* The footer: the keys, the recording, or the view of a link that is on. */
const char *fu_wfa_hint(const struct fu_wfa *w, bool can_tune);
/* The "rec" cell of the side menu: its value ("12m left", "REC 1:05",
 * "full", "--"), and its press (start or stop). fartd_ok: the control
 * socket answers. */
void fu_wfa_rec_cell(const struct fu_wfa *w, char *val, size_t len);
void fu_wfa_rec_press(struct fu_wfa *w, bool fartd_ok);
/* The screen (wfall_ui.c): the picture, or the question when leaving.
 * bw_hz: occupied bandwidth of the profile, for the channel marks. */
void fu_wfa_draw(const struct fu_wfa *w, double bw_hz);

#endif
