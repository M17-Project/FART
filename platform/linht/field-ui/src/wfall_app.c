/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The waterfall of the TEST page: state, keys, requests. See wfall_app.h. */
#include "wfall_app.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* ---------------------------------------------------------- the host */

static bool cmd(struct fu_wfa *w, const char *c)
{
    if (!w->host || !w->host->cmd) {
        w->reply[0] = '\0';
        return false;
    }
    return w->host->cmd(w->host->user, c, w->reply, sizeof(w->reply));
}

static void toast(struct fu_wfa *w, const char *t)
{
    if (w->host && w->host->toast)
        w->host->toast(w->host->user, t);
}

static void event(struct fu_wfa *w, const char *type, double hz, bool ok,
                  const char *text)
{
    if (w->host && w->host->event)
        w->host->event(w->host->user, type, hz, w->home_hz, ok,
                       text ? text : "");
}

/* "error: radio control: ..." -> the text after the last ": ", short
 * enough for a toast. */
static void err_text(const char *reply, char *out, size_t len)
{
    const char *p = reply, *q;
    size_t n;

    if (!reply[0]) {
        snprintf(out, len, "no fartd");
        return;
    }
    while ((q = strstr(p, ": ")) != NULL)
        p = q + 2;
    n = strcspn(p, "\n");
    snprintf(out, len, "%.*s", (int)n, p);
}

/* ------------------------------------------------------------- state */

void fu_wfa_init(struct fu_wfa *w, const struct fu_wf_host *host)
{
    memset(w, 0, sizeof(*w));
    w->host = host;
    fu_wf_reset(&w->pic);
}

bool fu_wfa_tuned(const struct fu_wfa *w)
{
    return w->open && fabs(w->hz - w->home_hz) >= 0.5;
}

void fu_wfa_open(struct fu_wfa *w, double home_hz, bool link_on, double now)
{
    fu_wf_reset(&w->pic);
    w->open = true;
    w->asking = false;
    w->home_hz = w->hz = home_hz;
    w->rec.valid = false;
    w->next_poll = w->next_rec = now;
    event(w, "waterfall_open", home_hz, true, link_on ? "link on" : "");
}

void fu_wfa_close(struct fu_wfa *w)
{
    if (!w->open)
        return;
    if (w->rec.valid && w->rec.active && cmd(w, "rec stop"))
        fu_rec_parse(&w->rec, w->reply);
    cmd(w, "scan off");
    event(w, "waterfall_close", w->hz, true, "");
    w->open = false;
    w->asking = false;
    w->hz = w->home_hz;
}

/* "scan HZ": the receiver only, the setting stays. */
static void scan(struct fu_wfa *w, double hz)
{
    char c[40], err[40] = "";
    bool ok;

    snprintf(c, sizeof(c), "scan %.0f", hz);
    ok = cmd(w, c);
    if (ok) {
        w->hz = hz;
        w->next_poll = 0;        /* the new rows at once */
    } else {
        err_text(w->reply, err, sizeof(err));
        toast(w, err);
    }
    event(w, "scan", hz, ok, err);
}

void fu_wfa_profile_changed(struct fu_wfa *w)
{
    char c[40];

    if (!fu_wfa_tuned(w))
        return;
    snprintf(c, sizeof(c), "scan %.0f", w->hz);
    if (!cmd(w, c)) {
        w->hz = w->home_hz;
        toast(w, "receiver back home");
    }
}

/* -------------------------------------------------------------- keys */

static enum fu_wf_res ask_key(struct fu_wfa *w, enum fu_key k)
{
    double hz = w->hz;

    switch (k) {
    case FK_UP:
    case FK_DOWN:
        w->ask_sel = !w->ask_sel;
        return FU_WF_STAY;
    case FK_ENTER:
        fu_wfa_close(w);
        if (w->ask_sel == 1 && w->host && w->host->use_freq)
            w->host->use_freq(w->host->user, hz);
        return FU_WF_LEFT;
    case FK_ESC:
        /* "no": the receiver goes home */
        fu_wfa_close(w);
        return FU_WF_LEFT;
    default:
        return FU_WF_STAY;
    }
}

enum fu_wf_res fu_wfa_key(struct fu_wfa *w, enum fu_key k, bool can_tune,
                          double now)
{
    double step, f;

    (void)now;
    if (!w->open)
        return FU_WF_LEFT;
    if (w->asking)
        return ask_key(w, k);
    switch (k) {
    case FK_ESC:
        if (fu_wfa_tuned(w)) {
            /* "no" first, as on the Link row of SET */
            w->asking = true;
            w->ask_sel = 0;
            return FU_WF_STAY;
        }
        fu_wfa_close(w);
        return FU_WF_LEFT;
    case FK_UP: step = FU_WF_STEP_HZ; break;
    case FK_DOWN: step = -FU_WF_STEP_HZ; break;
    case FK_RIGHT: step = fu_wf_half_span(&w->pic); break;
    case FK_LEFT: step = -fu_wf_half_span(&w->pic); break;
    default:
        return FU_WF_STAY;
    }
    if (!can_tune) {
        toast(w, "link on, no tuning");
        return FU_WF_STAY;
    }
    if (step == 0) {
        toast(w, "no spectrum yet");
        return FU_WF_STAY;
    }
    f = round(w->hz + step);
    if (w->host && w->host->band_ok && !w->host->band_ok(w->host->user, f)) {
        toast(w, "signal outside band");
        return FU_WF_STAY;
    }
    scan(w, f);
    return FU_WF_STAY;
}

/* ------------------------------------------------------------ polling */

double fu_wfa_next(const struct fu_wfa *w)
{
    if (!w->open)
        return 1e300;
    return w->next_poll < w->next_rec ? w->next_poll : w->next_rec;
}

bool fu_wfa_tick(struct fu_wfa *w, double now)
{
    bool changed = false;
    char c[40];

    if (!w->open)
        return false;
    if (now >= w->next_poll) {
        /* each request also keeps the receiver of fartd where it looks:
         * its watchdog brings it home 10 s after the last one */
        /* on the grid of 250 ms, so that a late tick does not slow the
         * rows down; after a stall (a long command) start again from now */
        w->next_poll += FU_WF_POLL_S;
        if (w->next_poll <= now)
            w->next_poll = now + FU_WF_POLL_S;
        snprintf(c, sizeof(c), "spectrum %lu", w->pic.seq);
        if (cmd(w, c) && fu_spec_parse(&w->spec, w->reply) == 0) {
            if (fu_wf_take(&w->pic, &w->spec) > 0)
                changed = true;
            if (!w->spec.scan && fu_wfa_tuned(w)) {
                /* fartd went home by itself (its watchdog, a restart):
                 * the screen shows what the radio does */
                w->hz = w->home_hz;
                w->asking = false;
                toast(w, "receiver back home");
                changed = true;
            }
        }
    }
    if (now >= w->next_rec) {
        struct fu_rec old = w->rec;

        w->next_rec += FU_WF_REC_S;
        if (w->next_rec <= now)
            w->next_rec = now + FU_WF_REC_S;
        if (!cmd(w, "rec") || fu_rec_parse(&w->rec, w->reply) != 0)
            w->rec.valid = false;
        changed = changed || w->rec.valid != old.valid ||
                  w->rec.active != old.active ||
                  (int)w->rec.seconds != (int)old.seconds;
    }
    return changed;
}

/* ------------------------------------------------------ the side menu */

void fu_wfa_rec_cell(const struct fu_wfa *w, char *val, size_t len)
{
    int t;

    if (!w->rec.valid || !w->rec.has_dir) {
        snprintf(val, len, "--");
    } else if (w->rec.active) {
        t = isnan(w->rec.seconds) ? 0 : (int)w->rec.seconds;
        snprintf(val, len, "REC %d:%02d", t / 60 % 100, t % 60);
    } else if (isnan(w->rec.left_s) || w->rec.left_s < 1) {
        snprintf(val, len, "full");
    } else {
        t = (int)(w->rec.left_s / 60);
        snprintf(val, len, "%dm left", t > 999 ? 999 : t);
    }
}

void fu_wfa_rec_press(struct fu_wfa *w, bool fartd_ok)
{
    bool on = !w->rec.active, ok;
    char err[40] = "";

    if (!fartd_ok) {
        toast(w, "no fartd");
        return;
    }
    if (!w->rec.valid || !w->rec.has_dir) {
        toast(w, "no recording here");
        return;
    }
    if (on && (isnan(w->rec.left_s) || w->rec.left_s < 1)) {
        toast(w, "recording space full");
        return;
    }
    ok = cmd(w, on ? "rec start waterfall" : "rec stop");
    if (ok)
        fu_rec_parse(&w->rec, w->reply);
    else
        err_text(w->reply, err, sizeof(err));
    toast(w, !ok ? err : on ? "recording" : "recording saved");
    event(w, on ? "rec_start" : "rec_stop", w->hz, ok,
          !ok ? err : w->rec.path);
}

/* ------------------------------------------------------------ footer */

const char *fu_wfa_hint(const struct fu_wfa *w, bool can_tune)
{
    static char b[32];

    if (w->asking)
        return "ENT select  ESC no";
    if (w->rec.valid && w->rec.active) {
        int t = isnan(w->rec.seconds) ? 0 : (int)w->rec.seconds,
            l = isnan(w->rec.left_s) ? 0 : (int)w->rec.left_s;

        snprintf(b, sizeof(b), "REC %d:%02d  left %d:%02d", t / 60 % 100,
                 t % 60, l / 60 % 1000, l % 60);
        return b;
    }
    return can_tune ? "UP/DN 25k P1/P2 span ESC" : "link on: view  ESC back";
}
