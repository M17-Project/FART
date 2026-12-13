/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Abort rules of the standalone PA test (see patest.h). No I/O. */
#include "patest.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

void pt_watch_init(struct pt_watch *w, enum pt_mode mode, double t_start,
                   double planned_s, const struct pt_limits *lim)
{
    memset(w, 0, sizeof(*w));
    w->mode = mode;
    w->cpu_start = NAN;
    w->vbat_idle = NAN;
    w->last_chg_t = t_start;
    w->t_start = t_start;
    w->t_limit = t_start + planned_s + lim->time_margin_s;
}

static bool chg_fault(const struct pt_tele *t)
{
    return t->faults[0] || !strcmp(t->state, "fault") ||
           !strcmp(t->state, "chip-error");
}

enum pt_verdict pt_check(const struct pt_limits *lim, struct pt_watch *w,
                         const struct pt_tele *t, bool in_burst,
                         char *why, size_t len)
{
    enum pt_verdict v = PT_V_OK;

    why[0] = '\0';
    /* The PA enable line. Dry run: never high. Real run: high only while
     * a PA level is selected; two readings in a row without one stop. */
    if (t->pa_line == 1) {
        if (w->mode == PT_DRY) {
            snprintf(why, len, "PA enable line high in the dry run");
            return PT_V_STOP;
        }
        if (!w->pa_window && ++w->pa_hi_idle >= 2) {
            snprintf(why, len, "PA enable line high without a PA level");
            return PT_V_STOP;
        }
    } else {
        w->pa_hi_idle = 0;
    }
    if (t->t > w->t_limit) {
        snprintf(why, len, "time limit (%.0f s)", w->t_limit - w->t_start);
        return PT_V_STOP;
    }
    if (!isnan(t->cpu_c)) {
        if (isnan(w->cpu_start))
            w->cpu_start = t->cpu_c;
        if (t->cpu_c > lim->cpu_max_c) {
            snprintf(why, len, "CPU %.1f C above %.0f C", t->cpu_c,
                     lim->cpu_max_c);
            return PT_V_STOP;
        }
        if (t->cpu_c > w->cpu_start + lim->cpu_rise_max_c) {
            snprintf(why, len, "CPU rose %.1f C since the start",
                     t->cpu_c - w->cpu_start);
            return PT_V_STOP;
        }
    }
    if (!t->chg_ok || isnan(t->vbat)) {
        if (t->t - w->last_chg_t > lim->tele_stale_s) {
            snprintf(why, len, "no battery reading for %.0f s",
                     t->t - w->last_chg_t);
            return w->mode == PT_REAL ? PT_V_STOP : PT_V_WARN;
        }
        return PT_V_OK;
    }
    w->last_chg_t = t->t;
    if (chg_fault(t)) {
        snprintf(why, len, "charger %s %s", t->state, t->faults);
        return PT_V_STOP;
    }
    if (lim->need_battery && t->usb) {
        snprintf(why, len, "USB power connected");
        return PT_V_STOP;
    }
    if (t->vbat < lim->vbat_min_v) {
        snprintf(why, len, "battery %.2f V below %.2f V", t->vbat,
                 lim->vbat_min_v);
        return PT_V_STOP;
    }
    if (!isnan(t->ibat) && fabs(t->ibat) > lim->ibat_max_a) {
        snprintf(why, len, "battery current %.2f A above %.2f A",
                 fabs(t->ibat), lim->ibat_max_a);
        return PT_V_STOP;
    }
    if (!isnan(t->tdie) && t->tdie > lim->tdie_max_c) {
        snprintf(why, len, "charger die %.1f C above %.0f C", t->tdie,
                 lim->tdie_max_c);
        return PT_V_STOP;
    }
    if (in_burst) {
        if (!isnan(w->vbat_idle) && w->vbat_idle - t->vbat > lim->sag_max_v) {
            snprintf(why, len, "battery sag %.2f V in a burst (limit %.2f)",
                     w->vbat_idle - t->vbat, lim->sag_max_v);
            return PT_V_STOP;
        }
    } else if (!w->pa_window) {
        w->vbat_idle = t->vbat;
    }
    return v;
}

enum pt_verdict pt_check_start(const struct pt_limits *lim,
                               const struct pt_tele *t, char *why,
                               size_t len)
{
    why[0] = '\0';
    if (t->pa_line == 1) {
        snprintf(why, len, "PA enable line reads high before the start");
        return PT_V_STOP;
    }
    if (!t->chg_ok || isnan(t->vbat)) {
        snprintf(why, len, "no battery reading (linht-chargerd)");
        return lim->need_battery ? PT_V_STOP : PT_V_WARN;
    }
    if (chg_fault(t)) {
        snprintf(why, len, "charger %s %s", t->state, t->faults);
        return PT_V_STOP;
    }
    if (lim->need_battery && t->usb) {
        snprintf(why, len, "unplug USB: the test runs on the battery");
        return PT_V_STOP;
    }
    if (t->vbat < lim->vbat_start_min_v) {
        snprintf(why, len, "battery %.2f V, at least %.2f V needed", t->vbat,
                 lim->vbat_start_min_v);
        return PT_V_STOP;
    }
    if (!isnan(t->cpu_c) && t->cpu_c > lim->cpu_max_c - 15.0) {
        snprintf(why, len, "CPU already at %.1f C", t->cpu_c);
        return PT_V_STOP;
    }
    if (!isnan(t->tdie) && t->tdie > lim->tdie_max_c - 15.0) {
        snprintf(why, len, "charger die already at %.1f C", t->tdie);
        return PT_V_STOP;
    }
    return PT_V_OK;
}

int pt_classify_line(const char *line)
{
    static const char *const stop_words[] = {
        "] error: ",                     /* fartd error                  */
        "transmit state longer",         /* helper TX timeout            */
        "does not lock",
        "does not enter",
        "SX1255 setup failed",
        "cannot open the SX1255",
        "radio control:",
    };
    static const char *const warn_words[] = {
        "] warn: ", "xrun", "underrun", "overrun", "late",
    };

    for (size_t i = 0; i < sizeof(stop_words) / sizeof(stop_words[0]); i++)
        if (strstr(line, stop_words[i]))
            return 2;
    for (size_t i = 0; i < sizeof(warn_words) / sizeof(warn_words[0]); i++)
        if (strstr(line, warn_words[i]))
            return 1;
    return 0;
}
