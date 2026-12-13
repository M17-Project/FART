/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Engine of the standalone PA test (see patest.h). All I/O goes through
 * struct pt_ops. Every way out of pt_run() passes safe_exit(): traffic
 * off, level 0 (PA off), fartd stopped (its helper drives the PA enable
 * line low and exits), fart-pa-safe drives the line low again, and the
 * line is read back.
 */
#include "patest.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char pt_step_csv_header[] =
    "step,phase,profile,mix_db,dac_db,tx_level,drive_db,table_est_dbm,repeat,"
    "pa,t_start_s,bursts_sent,burst_ms,power_bursts_sent,power_ms,"
    "adc_in_burst,vbat_idle_v,ibat_idle_a,vbat_burst_v,ibat_burst_a,sag_v,"
    "p_idle_w,p_burst_w,e_burst_j,train_ibat_mean_a,cpu_c,tdie_c,xruns,"
    "tx_late,wd_trips,note";
const char pt_tele_csv_header[] =
    "t_s,phase,step,pa_selected,tag,adc_new,vbat_v,ibat_a,tdie_c,cpu_c,"
    "pa_line,usb,state";

#define TELE_DT 0.2            /* telemetry period, s                  */
#define READY_S 25.0           /* fartd start to its first answer      */
#define IDLE_N 5               /* idle ADC readings for the reference  */

enum tag { TG_IDLE, TG_TRAIN, TG_POWER, TG_SYNC, TG_START };
static const char *const tag_name[] = { "idle", "train", "power", "sync",
                                        "start" };

struct acc {
    double v, i;
    int n;
};

struct eng {
    const struct pt_params *p;
    const struct pt_schedule *s;
    const struct pt_ops *o;
    const char *base, *helper, *sock;
    struct pt_result *res;
    struct pt_watch w;
    struct pt_tele last;
    double t0, total;
    const char *phase;
    const struct pt_step *cur;
    int step_no;
    bool stop, fartd_up, pa_sel;
    int runs_started;
    char warn_last[160];
    double warn_t;
    int safe_rc;
    char why[160];
    /* charger ADC: time of the last new reading and the poll period */
    bool adc_known;
    double adc_t, adc_period, prev_v, prev_i;
    /* in-burst window of the current long burst */
    double win_a, win_b;
    struct acc burst, train;
    double idle_v[IDLE_N], idle_i[IDLE_N];
    int idle_n, idle_pos;
};

/* ------------------------------------------------------------ output */

static void ev(struct eng *e, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void ev(struct eng *e, const char *fmt, ...)
{
    char body[640], line[720];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);
    snprintf(line, sizeof(line), "{\"t\":%.2f,%s}",
             e->o->now(e->o->u) - e->t0, body);
    if (e->o->event)
        e->o->event(e->o->u, line);
}

static void status(struct eng *e, const char *state)
{
    struct pt_status st;

    if (!e->o->status)
        return;
    memset(&st, 0, sizeof(st));
    st.state = state;
    st.phase = e->phase;
    st.step = e->step_no;
    st.nsteps = e->s->nsteps;
    st.cur = e->cur;
    st.pa_selected = e->pa_sel;
    st.elapsed_s = e->o->now(e->o->u) - e->t0;
    st.total_s = e->total;
    st.tele = e->last;
    st.reason = e->why;
    e->o->status(e->o->u, &st);
}

static void stop_with(struct eng *e, const char *why)
{
    if (e->stop)
        return;
    e->stop = true;
    snprintf(e->why, sizeof(e->why), "%s", why);
    ev(e, "\"type\":\"stop\",\"reason\":\"%s\"", why);
}

/* ------------------------------------------------------------ fartd */

static double key_num(const char *rep, const char *key)
{
    size_t kl = strlen(key);

    for (const char *p = rep; p && *p; p = strchr(p, '\n')) {
        if (*p == '\n')
            p++;
        if (!strncmp(p, key, kl) && p[kl] == '=')
            return strtod(p + kl + 1, NULL);
    }
    return NAN;
}

/* Integer value of a key, -999 when absent. */
static int key_int(const char *rep, const char *key)
{
    double v = key_num(rep, key);

    return isnan(v) ? -999 : (int)lround(v);
}

static int ctl(struct eng *e, const char *cmd, char *rep, size_t len)
{
    int rc = e->o->ctl(e->o->u, cmd, rep, len);

    if (rc != 0)
        ev(e, "\"type\":\"ctl_error\",\"cmd\":\"%s\",\"reply\":\"%.60s\"",
           cmd, rep);
    return rc;
}

static void drain_lines(struct eng *e)
{
    char line[512];

    while (e->o->fartd_line(e->o->u, line, sizeof(line)) == 1) {
        int c = pt_classify_line(line);
        char esc[300];
        size_t k = 0;

        if (!c)
            continue;
        for (const char *p = line; *p && k + 2 < sizeof(esc); p++)
            if (*p != '"' && *p != '\\' && (unsigned char)*p >= 0x20)
                esc[k++] = *p;
        esc[k] = '\0';
        ev(e, "\"type\":\"%s\",\"line\":\"%s\"", c == 2 ? "fault" :
           "anomaly", esc);
        if (c == 2)
            stop_with(e, "fartd or helper error (see the log)");
    }
}

/* ------------------------------------------------------------ telemetry */

static void idle_add(struct eng *e, double v, double i)
{
    e->idle_v[e->idle_pos] = v;
    e->idle_i[e->idle_pos] = i;
    e->idle_pos = (e->idle_pos + 1) % IDLE_N;
    if (e->idle_n < IDLE_N)
        e->idle_n++;
}

static void idle_mean(const struct eng *e, double *v, double *i)
{
    double sv = 0, si = 0;

    for (int k = 0; k < e->idle_n; k++) {
        sv += e->idle_v[k];
        si += e->idle_i[k];
    }
    *v = e->idle_n ? sv / e->idle_n : NAN;
    *i = e->idle_n ? si / e->idle_n : NAN;
}

static void sample(struct eng *e, enum tag tag)
{
    struct pt_tele t;
    bool adc_new = false, in_burst = false;
    char why[160], row[256];
    enum pt_verdict v;

    memset(&t, 0, sizeof(t));
    t.vbat = t.ibat = t.tdie = t.cpu_c = NAN;
    t.pa_line = -1;
    e->o->telemetry(e->o->u, &t);
    t.t = e->o->now(e->o->u);
    if (t.chg_ok && !isnan(t.vbat) &&
        (t.vbat != e->prev_v || t.ibat != e->prev_i)) {
        adc_new = true;
        if (e->adc_known) {
            double d = t.t - e->adc_t;

            /* the daemon polls once per second: learn the period */
            if (d > 0.6 && d < 1.6)
                e->adc_period = 0.8 * e->adc_period + 0.2 * d;
        }
        e->adc_t = t.t;
        e->adc_known = true;
        e->prev_v = t.vbat;
        e->prev_i = t.ibat;
        if (tag == TG_POWER && t.t >= e->win_a && t.t <= e->win_b) {
            in_burst = true;
            e->burst.v += t.vbat;
            e->burst.i += t.ibat;
            e->burst.n++;
            e->win_a = e->win_b = 0;       /* one reading per burst */
        } else if (tag == TG_TRAIN) {
            e->train.i += t.ibat;
            e->train.n++;
        } else if ((tag == TG_IDLE || tag == TG_START) && !e->pa_sel) {
            idle_add(e, t.vbat, t.ibat);
        }
    }
    e->last = t;
    snprintf(row, sizeof(row), "%.3f,%s,%d,%d,%s,%d,%.3f,%.3f,%.1f,%.1f,%d,%d,%s",
             t.t - e->t0, e->phase, e->step_no, e->pa_sel, tag_name[tag],
             adc_new, t.vbat, t.ibat, t.tdie, t.cpu_c, t.pa_line, t.usb,
             t.state[0] ? t.state : "-");
    if (e->o->tele_row)
        e->o->tele_row(e->o->u, row);
    e->w.pa_window = e->pa_sel;
    v = pt_check(&e->p->lim, &e->w, &t, in_burst, why, sizeof(why));
    if (v == PT_V_STOP)
        stop_with(e, why);
    else if (v == PT_V_WARN) {
        /* the same warning once per 30 s; the reason text carries a
         * number of seconds, so compare the start of it */
        if (strncmp(why, e->warn_last, 20) || t.t - e->warn_t > 30.0) {
            ev(e, "\"type\":\"warning\",\"reason\":\"%s\"", why);
            snprintf(e->warn_last, sizeof(e->warn_last), "%s", why);
            e->warn_t = t.t;
        }
    }
    if (e->fartd_up) {
        drain_lines(e);
        if (!e->o->fartd_alive(e->o->u)) {
            e->fartd_up = false;
            stop_with(e, "fartd exited");
        }
    }
    if (e->o->stop_requested(e->o->u))
        stop_with(e, "stopped by the operator");
    status(e, "running");
}

/* Sample until time t. Returns false when the test must stop. */
static bool wait_until(struct eng *e, double t, enum tag tag)
{
    for (;;) {
        double now;

        sample(e, tag);
        if (e->stop)
            return false;
        now = e->o->now(e->o->u);
        if (now >= t)
            return true;
        if (e->o->sleep_until(e->o->u, now + TELE_DT < t ? now + TELE_DT
                                                         : t)) {
            stop_with(e, "stopped by the operator");
            return false;
        }
    }
}

/* ------------------------------------------------------------ levels */

static bool select_level(struct eng *e, const struct pt_run *r, int k)
{
    char cmd[32], rep[4096];
    int want_pa = e->p->mode == PT_REAL ? r->lv[k].pa : 0;

    /* fartd does a level change that meets a burst after that burst */
    snprintf(cmd, sizeof(cmd), "txpower %d", k);
    if (e->o->ctl(e->o->u, cmd, rep, sizeof(rep)) != 0) {
        ev(e, "\"type\":\"ctl_error\",\"cmd\":\"%s\",\"reply\":\"%.60s\"",
           cmd, rep);
        stop_with(e, "fartd refused the level");
        return false;
    }
    if (key_int(rep, "txpower.index") != k ||
        key_int(rep, "txpower.pa") != want_pa) {
        stop_with(e, "level readback differs");
        return false;
    }
    if (ctl(e, "radio", rep, sizeof(rep)) != 0 ||
        fabs(key_num(rep, "radio.tx_mixer_db") - r->lv[k].mix) > 0.05 ||
        key_int(rep, "radio.tx_dac_db") != r->lv[k].dac) {
        stop_with(e, "SX1255 gain readback differs");
        return false;
    }
    e->pa_sel = want_pa != 0;
    return true;
}

/* Level 0 (PA off) without the stop checks: also for the safe exit. */
static bool level0_quiet(struct eng *e)
{
    char rep[2048];

    e->o->ctl(e->o->u, "traffic off", rep, sizeof(rep));
    if (e->o->ctl(e->o->u, "txpower 0", rep, sizeof(rep)) == 0 &&
        key_int(rep, "txpower.index") == 0 &&
        key_int(rep, "txpower.pa") == 0) {
        e->pa_sel = false;
        return true;
    }
    return false;
}

static void fartd_down(struct eng *e)
{
    if (e->fartd_up) {
        if (!level0_quiet(e))
            ev(e, "\"type\":\"warning\",\"reason\":\"level 0 not read "
                  "back before the stop\"");
        e->o->fartd_stop(e->o->u);
        drain_lines(e);
        e->fartd_up = false;
    }
    e->pa_sel = false;
    e->safe_rc = e->o->pa_safe(e->o->u);
    if (e->safe_rc != 0)
        ev(e, "\"type\":\"warning\",\"reason\":\"fart-pa-safe failed\"");
}

/* ------------------------------------------------------------ runs */

static bool run_start(struct eng *e, int ri)
{
    const struct pt_run *r = &e->s->runs[ri];
    static char ini[65536];
    char err[160], rep[4096];
    double t_end;

    if (pt_run_ini(e->p, r, e->base, e->helper, e->sock, ini,
                   sizeof(ini), err, sizeof(err)) != 0) {
        stop_with(e, err);
        return false;
    }
    ev(e, "\"type\":\"run_start\",\"run\":%d,\"kind\":\"%s\",\"profile\":%d,"
          "\"tx_level\":%.2f,\"levels\":%d", ri,
       r->kind == PT_RUN_SYNC ? "sync" : r->kind == PT_RUN_PA ? "pa" : "id",
       r->profile, r->tl, r->nlevels);
    if (e->o->fartd_start(e->o->u, ri, ini, err, sizeof(err)) != 0) {
        stop_with(e, err);
        return false;
    }
    e->fartd_up = true;
    e->runs_started++;
    t_end = e->o->now(e->o->u) + READY_S;
    for (;;) {
        if (!wait_until(e, e->o->now(e->o->u) + 0.5, TG_START))
            return false;
        if (e->o->ctl(e->o->u, "status", rep, sizeof(rep)) == 0 &&
            strstr(rep, "status.callsign="))
            break;
        if (e->o->now(e->o->u) > t_end) {
            stop_with(e, "fartd does not answer");
            return false;
        }
    }
    if (ctl(e, "txpower", rep, sizeof(rep)) != 0) {
        stop_with(e, "no txpower answer");
        return false;
    }
    {
        int pa_allow = key_int(rep, "txpower.pa_allow");
        bool want = false;

        for (int k = 0; e->p->mode == PT_REAL && k < r->nlevels; k++)
            want = want || r->lv[k].pa;
        if (pa_allow != (want ? 1 : 0) ||
            key_int(rep, "txpower.count") != r->nlevels ||
            key_int(rep, "txpower.index") != 0 ||
            key_int(rep, "txpower.pa") != 0) {
            stop_with(e, "fartd level table differs from the plan");
            return false;
        }
    }
    return true;
}

static bool send_traffic(struct eng *e, double rate, int size, int count)
{
    char cmd[64], rep[1024];

    snprintf(cmd, sizeof(cmd), "traffic 0xffff,%g,%d,%d", rate, size, count);
    if (ctl(e, cmd, rep, sizeof(rep)) != 0) {
        stop_with(e, "fartd refused the traffic");
        return false;
    }
    return true;
}

struct counters {
    double bursts, airtime, xruns, late, wd, test_tx;
};

static void counters(struct eng *e, struct counters *c)
{
    static char rep[65536];

    memset(c, 0, sizeof(*c));
    if (e->o->ctl(e->o->u, "all", rep, sizeof(rep)) != 0) {
        c->bursts = c->airtime = NAN;
        return;
    }
    c->bursts = key_num(rep, "phy.bursts_tx");
    c->airtime = key_num(rep, "mac.airtime_tx_s");
    c->xruns = key_num(rep, "radio.xruns");
    c->late = key_num(rep, "radio.tx_late");
    c->wd = key_num(rep, "safety.wd_trips") + key_num(rep, "radio.tx_wd_trips");
    c->test_tx = key_num(rep, "test.tx");
}

/*
 * Wait until fartd has sent what the step gave it: no MSDU queued and no
 * burst on air. On a unit fartd keeps real time and this holds at once.
 * On a slow host (a loaded test runner, fartd under the sanitizers) the
 * station clock of fartd runs slower than the wall clock of this
 * schedule, so the last burst can still be on air when the schedule
 * ends; a level change then waits in fartd for the end of that burst,
 * longer than the client waits for the answer (seen in CI), and the
 * counters of the step would miss the burst. A fartd that has sent
 * nothing after SENT_MAX_S is stuck: the test stops.
 */
#define SENT_MAX_S 10.0
static bool wait_sent(struct eng *e, enum tag tag)
{
    char rep[4096];
    double t_end = e->o->now(e->o->u) + SENT_MAX_S;

    for (;;) {
        double q = NAN, a = NAN;

        if (e->o->ctl(e->o->u, "status", rep, sizeof(rep)) == 0) {
            q = key_num(rep, "status.queue_len");
            a = key_num(rep, "status.tx_active");
        }
        /* an older fartd without these keys: nothing to wait for */
        if (!(q > 0) && !(a > 0))
            return true;
        if (e->o->now(e->o->u) >= t_end) {
            stop_with(e, "fartd did not send the step");
            return false;
        }
        if (!wait_until(e, e->o->now(e->o->u) + TELE_DT, tag))
            return false;
    }
}

static double zn(double v)
{
    return isnan(v) ? 0.0 : v;
}

static bool run_step(struct eng *e, const struct pt_run *r,
                     const struct pt_step *st)
{
    struct counters c0, c1, c2;
    double t_start, vi, ii, pi, pb = NAN, eb = NAN, vb = NAN, ib = NAN;
    double train_ms, power_ms = NAN;
    char row[600], note[64] = "";
    int pw_sent = 0;

    e->cur = st;
    e->step_no = st->id;
    e->phase = st->phase == PT_PH_GMSK ? "gmsk" : "qam";
    idle_mean(e, &vi, &ii);
    memset(&e->burst, 0, sizeof(e->burst));
    memset(&e->train, 0, sizeof(e->train));
    t_start = e->o->now(e->o->u) - e->t0;
    ev(e, "\"type\":\"step\",\"step\":%d,\"phase\":\"%s\",\"drive_db\":%.1f,"
          "\"mix\":%.1f,\"dac\":%d,\"tl\":%.2f,\"pa\":%d", st->id, e->phase,
       st->drive_db, st->d.mix, st->d.dac, st->d.tl, e->p->mode == PT_REAL);
    counters(e, &c0);
    if (!select_level(e, r, st->level))
        return false;
    if (!send_traffic(e, st->rate, st->size, st->bursts) ||
        !wait_until(e, e->o->now(e->o->u) + st->bursts / st->rate + 0.4,
                    TG_TRAIN) ||
        !wait_sent(e, TG_TRAIN))
        return false;
    counters(e, &c1);
    for (int k = 0; k < st->power_bursts; k++) {
        double now = e->o->now(e->o->u), t_next;
        /* the burst starts `lead` before the poll; a shorter burst
         * (16QAM frames) starts later, so that the poll falls in it */
        double lead = fmin(e->p->power_lead_s, 0.75 * st->power_ms / 1000.0);

        if (e->adc_known) {
            double per = e->adc_period;
            double n = ceil((now + lead + 0.15 - e->adc_t) / per);

            t_next = e->adc_t + n * per;
        } else {
            t_next = now + lead + 0.2;
            snprintf(note, sizeof(note), "charger ADC phase unknown");
        }
        if (!wait_until(e, t_next - lead, TG_TRAIN))
            return false;
        /* one frame, or frames back to back (rate 0 = saturated) */
        if (!send_traffic(e, st->power_frames > 1 ? 0 : 1, st->power_size,
                          st->power_frames))
            return false;
        pw_sent++;
        e->win_a = t_next - 0.15;
        e->win_b = t_next + 0.45;
        if (!wait_until(e, t_next + fmax(0.6, st->power_ms / 1000.0 - lead +
                                         0.1), TG_POWER))
            return false;
    }
    if (!wait_sent(e, TG_POWER))
        return false;
    counters(e, &c2);
    if (!select_level(e, r, 0))
        return false;
    if (!wait_until(e, e->o->now(e->o->u) + st->pause_s, TG_IDLE))
        return false;

    train_ms = 1000.0 * (c1.airtime - c0.airtime) / fmax(1, c1.bursts - c0.bursts);
    if (pw_sent)                     /* airtime of one long burst */
        power_ms = 1000.0 * (c2.airtime - c1.airtime) / pw_sent;
    pi = vi * fabs(ii);
    if (e->burst.n) {
        vb = e->burst.v / e->burst.n;
        ib = e->burst.i / e->burst.n;
        pb = vb * fabs(ib);
        if (!isnan(power_ms))
            eb = (pb - pi) * power_ms / 1000.0;
    }
    snprintf(row, sizeof(row),
             "%d,%s,%d,%.1f,%d,%.2f,%.2f,%.1f,%d,%d,%.1f,%.0f,%.1f,%d,%.1f,"
             "%d,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.1f,%.1f,%.0f,"
             "%.0f,%.0f,%s",
             st->id, e->phase, st->profile, st->d.mix, st->d.dac, st->d.tl,
             st->drive_db, e->p->mode == PT_REAL ? st->table_est_dbm : NAN,
             st->repeat, e->p->mode == PT_REAL, t_start,
             c1.bursts - c0.bursts, train_ms, pw_sent, power_ms,
             e->burst.n, vi, ii, vb, ib, vi - vb, pi, pb, eb,
             e->train.n ? e->train.i / e->train.n : NAN, e->last.cpu_c,
             e->last.tdie, zn(c2.xruns - c0.xruns), zn(c2.late - c0.late),
             zn(c2.wd - c0.wd), note);
    if (e->o->step_row)
        e->o->step_row(e->o->u, row);
    if (c2.wd - c0.wd > 0) {
        stop_with(e, "TX watchdog trip");
        return false;
    }
    e->cur = NULL;
    e->res->steps_done++;
    return true;
}

/* Sync or identification bursts: on level 0 (PA off), or on level 1
 * (the lowest PA step) when the run has one (--sync-pa). */
static bool run_bursts(struct eng *e, const struct pt_run *r, double seconds,
                       int count, int size)
{
    double rate = count / seconds;

    if (r->nlevels > 1 && !select_level(e, r, 1))
        return false;
    if (!send_traffic(e, rate, size, count) ||
        !wait_until(e, e->o->now(e->o->u) + seconds + 0.5, TG_SYNC))
        return false;
    return r->nlevels > 1 ? select_level(e, r, 0) : true;
}

static void safe_exit(struct eng *e)
{
    struct pt_tele t;

    e->phase = "safe";
    e->cur = NULL;
    fartd_down(e);
    memset(&t, 0, sizeof(t));
    t.pa_line = -1;
    t.vbat = t.ibat = t.tdie = t.cpu_c = NAN;
    e->o->telemetry(e->o->u, &t);
    /* debugfs lists the line only while it is requested: after
     * fart-pa-safe released it, "not listed" and a good exit of
     * fart-pa-safe count as low. */
    e->res->pa_line_low_at_end = t.pa_line == 0 ||
                                 (t.pa_line == -1 && e->safe_rc == 0);
    e->res->safe_exit_done = true;
    ev(e, "\"type\":\"safe_exit\",\"pa_line\":%d,\"reason\":\"%s\"",
       t.pa_line, e->stop ? e->why : "done");
}

void pt_run(const struct pt_params *p, const struct pt_schedule *s,
            const char *base_ini, const char *helper, const char *ctl_socket,
            const struct pt_ops *ops, struct pt_result *res)
{
    static struct eng e;
    char why[160];
    double t_gap_end = 0;

    memset(&e, 0, sizeof(e));
    memset(res, 0, sizeof(*res));
    e.p = p;
    e.s = s;
    e.o = ops;
    e.base = base_ini;
    e.helper = helper;
    e.sock = ctl_socket;
    e.res = res;
    e.phase = "start";
    e.adc_period = 1.0;
    e.prev_v = e.prev_i = NAN;
    e.t0 = ops->now(ops->u);
    e.total = s->est_total_s;
    pt_watch_init(&e.w, p->mode, e.t0, s->est_total_s, &p->lim);
    ev(&e, "\"type\":\"test_start\",\"mode\":\"%s\",\"steps\":%d,"
           "\"runs\":%d,\"planned_s\":%.0f",
       p->mode == PT_REAL ? "real" : "dry", s->nsteps, s->nruns,
       s->est_total_s);

    /* The line low before anything else, then the start conditions. */
    if (ops->pa_safe(ops->u) != 0)
        ev(&e, "\"type\":\"warning\",\"reason\":\"fart-pa-safe failed\"");
    sample(&e, TG_START);
    if (!e.stop) {
        enum pt_verdict v = pt_check_start(&p->lim, &e.last, why,
                                           sizeof(why));
        if (v == PT_V_STOP) {
            stop_with(&e, why);
            res->rc = 2;
        } else if (v == PT_V_WARN) {
            ev(&e, "\"type\":\"warning\",\"reason\":\"%s\"", why);
        }
    }
    for (int ri = 0; ri < s->nruns && !e.stop; ri++) {
        const struct pt_run *r = &s->runs[ri];

        e.phase = r->kind == PT_RUN_SYNC ? "sync" :
                  r->kind == PT_RUN_ID ? "id" :
                  r->phase == PT_PH_GMSK ? "gmsk" : "qam";
        if (!run_start(&e, ri))
            break;
        if (t_gap_end > 0) {
            /* the receiver changes its attenuators in the gap */
            e.phase = "gap";
            if (!wait_until(&e, t_gap_end, TG_IDLE))
                break;
            t_gap_end = 0;
            e.phase = r->phase == PT_PH_GMSK ? "gmsk" : "qam";
        }
        switch (r->kind) {
        case PT_RUN_SYNC:
            ev(&e, "\"type\":\"sync_start\",\"seconds\":%.1f,\"rate\":%.2f",
               p->sync_s, p->sync_rate);
            if (run_bursts(&e, r, p->sync_s, (int)lround(p->sync_s *
                                                       p->sync_rate),
                           p->sync_size))
                t_gap_end = e.o->now(e.o->u) + p->gap_s;
            ev(&e, "\"type\":\"sync_end\"");
            break;
        case PT_RUN_PA:
            for (int k = 0; k < r->nsteps && !e.stop; k++)
                if (!run_step(&e, r, &s->steps[r->first_step + k]))
                    break;
            break;
        case PT_RUN_ID:
            ev(&e, "\"type\":\"id_start\",\"bursts\":%d", p->id_bursts);
            run_bursts(&e, r, p->id_bursts / p->sync_rate, p->id_bursts,
                       p->sync_size);
            break;
        }
        if (e.stop)
            break;
        fartd_down(&e);
        sample(&e, TG_IDLE);
        if (e.last.pa_line == 1)
            ev(&e, "\"type\":\"warning\",\"reason\":\"PA line after the "
                   "run: %d\"", e.last.pa_line);
    }
    safe_exit(&e);
    if (e.stop) {
        if (res->rc == 0)
            res->rc = e.runs_started ? 1 : 2;
        snprintf(res->reason, sizeof(res->reason), "%s", e.why);
    } else {
        snprintf(res->reason, sizeof(res->reason), "done");
    }
    status(&e, res->rc == 0 ? "done" : res->rc == 2 ? "failed" : "stopped");
}
