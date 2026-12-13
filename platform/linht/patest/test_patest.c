/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Host tests of the standalone PA test: schedule, fartd configuration,
 * abort rules and the engine with a fake fartd, a fake charger ADC and a
 * fake PA enable line in simulated time. The safe exit is checked on every
 * way out: the last commands to fartd are "traffic off" and level 0, fartd
 * is stopped, fart-pa-safe runs after it and the line reads low.
 */
#include "patest.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails, checks;

#define CHECK(c) do { checks++; if (!(c)) { fails++; \
    fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); \
    } } while (0)

static double air(int profile, int size)
{
    double bits = (size + 32) * 8.0 / 0.75;

    return profile == 1 ? 1000.0 * bits / 20833.0 + 10.0
                        : 1000.0 * bits / (20833.0 * 4.0) + 8.0;
}

/* ------------------------------------------------------------ fake world */

#define MAXB 4096

struct burst {
    double a, b;
    bool pa;
};

struct fake {
    double now;
    /* injections */
    double stop_at, die_at, sag_from, pa_hi_at, line_at, cpu_hot_at;
    bool usb, refuse_status, bad_readback;
    const char *line;
    bool line_sent;
    /* fartd */
    bool up;
    int starts, stops, safe_calls;
    int nlev, idx, pa_allow, lv_pa[8];
    double lv_mix[8];
    int lv_dac[8];
    char ini_last[65536];
    bool any_pa_allow_ini;     /* an ini had pa_allow = yes            */
    bool any_pa_flag;          /* an ini had --pa-allow                */
    int max_pa_selected;
    struct burst bursts[MAXB];
    int nb;
    /* order of the last operations */
    char last_cmds[8][48];
    int ncmd;
    bool safe_after_stop;      /* pa_safe came after the last stop     */
    bool traffic_off;          /* the last traffic command was "off"   */
    bool stop_traffic_off;     /* ... at the last stop of fartd        */
    int events, step_rows;
    char last_reason[200];
    double max_ibat_in_burst;
    double slow;               /* fartd slower than real time: its bursts
                                  start and last this many times longer
                                  (0 = 1, real time)                   */
    int level_in_burst;        /* "txpower N" while a burst was on air */
};

static struct fake F;

static bool burst_at(double t, bool *pa)
{
    for (int i = 0; i < F.nb; i++)
        if (t >= F.bursts[i].a && t < F.bursts[i].b) {
            if (pa)
                *pa = F.bursts[i].pa;
            return true;
        }
    return false;
}

static double f_now(void *u)
{
    (void)u;
    return F.now;
}

static bool f_sleep(void *u, double t)
{
    (void)u;
    if (F.stop_at > 0 && F.now < F.stop_at && t >= F.stop_at) {
        F.now = F.stop_at;
        return true;
    }
    if (t > F.now)
        F.now = t;
    return false;
}

static bool f_stopreq(void *u)
{
    (void)u;
    return F.stop_at > 0 && F.now >= F.stop_at;
}

static void parse_levels(const char *ini)
{
    char lv[512], *save = NULL, v[64];

    pt_ini_get(ini, "txpower", "levels", lv, sizeof(lv));
    F.nlev = 0;
    for (char *t = strtok_r(lv, ",", &save); t && F.nlev < 8;
         t = strtok_r(NULL, ",", &save)) {
        char dbm[16];
        int pa, dac;
        double mix;

        while (*t == ' ')
            t++;
        if (sscanf(t, "%15[^:]:%d:%lf:%d", dbm, &pa, &mix, &dac) == 4) {
            F.lv_pa[F.nlev] = pa;
            F.lv_mix[F.nlev] = mix;
            F.lv_dac[F.nlev] = dac;
            F.nlev++;
        }
    }
    pt_ini_get(ini, "txpower", "pa_allow", v, sizeof(v));
    F.pa_allow = !strcmp(v, "yes");
}

static int f_start(void *u, int run, const char *ini, char *err, size_t len)
{
    char cmd[600];

    (void)u;
    (void)run;
    (void)err;
    (void)len;
    snprintf(F.ini_last, sizeof(F.ini_last), "%s", ini);
    parse_levels(ini);
    pt_ini_get(ini, "radio", "ctl_cmd", cmd, sizeof(cmd));
    if (F.pa_allow)
        F.any_pa_allow_ini = true;
    if (strstr(cmd, "--pa-allow"))
        F.any_pa_flag = true;
    F.up = true;
    F.idx = 0;
    F.starts++;
    F.safe_after_stop = false;
    return 0;
}

static bool f_alive(void *u)
{
    (void)u;
    if (F.die_at > 0 && F.now >= F.die_at)
        F.up = false;
    return F.up;
}

static int f_stop(void *u)
{
    (void)u;
    F.up = false;
    F.stops++;
    F.stop_traffic_off = F.traffic_off;
    F.safe_after_stop = false;
    /* bursts in the future never happen */
    for (int i = 0; i < F.nb; i++)
        if (F.bursts[i].a > F.now)
            F.bursts[i].a = F.bursts[i].b = 0;
    return 0;
}

static void remember(const char *cmd)
{
    if (F.ncmd == 8) {
        memmove(F.last_cmds, F.last_cmds[1], sizeof(F.last_cmds[0]) * 7);
        F.ncmd = 7;
    }
    snprintf(F.last_cmds[F.ncmd++], sizeof(F.last_cmds[0]), "%s", cmd);
}

static int out(char *rep, size_t len, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static int out(char *rep, size_t len, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(rep, len, fmt, ap);
    va_end(ap);
    return strncmp(rep, "ok", 2) ? -1 : 0;
}

static int f_ctl(void *u, const char *cmd, char *rep, size_t len)
{
    (void)u;
    if (!F.up || (F.die_at > 0 && F.now >= F.die_at))
        return out(rep, len, "error: no fartd");
    remember(cmd);
    if (!strcmp(cmd, "status")) {
        int queued = 0;

        for (int i = 0; i < F.nb; i++)
            queued += F.bursts[i].a > F.now;
        return F.refuse_status ? out(rep, len, "error: busy")
               : out(rep, len, "ok\nstatus.callsign=N5CALL\n"
                     "status.queue_len=%d\nstatus.tx_active=%d\n", queued,
                     burst_at(F.now, NULL));
    }
    if (!strncmp(cmd, "txpower", 7)) {
        if (cmd[7] == ' ') {
            int k = atoi(cmd + 8);

            /* fartd does the change after the burst on air */
            F.level_in_burst += burst_at(F.now, NULL);
            for (int i = 0; i < F.nb; i++)
                if (F.bursts[i].a <= F.now && F.now < F.bursts[i].b)
                    F.now = F.bursts[i].b;
            if (k < 0 || k >= F.nlev)
                return out(rep, len, "error: no level");
            if (F.lv_pa[k] && !F.pa_allow)
                return out(rep, len, "error: level uses the PA");
            F.idx = k;
            if (F.lv_pa[k] > F.max_pa_selected)
                F.max_pa_selected = F.lv_pa[k];
        }
        return out(rep, len, "ok\ntxpower.index=%d\ntxpower.name=x\n"
                   "txpower.pa=%d\ntxpower.count=%d\ntxpower.pa_allow=%d\n",
                   F.idx, F.bad_readback ? 1 : F.lv_pa[F.idx], F.nlev,
                   F.pa_allow);
    }
    if (!strcmp(cmd, "radio"))
        return out(rep, len, "ok\nradio.tx_mixer_db=%.1f\nradio.tx_dac_db=%d\n",
                   F.lv_mix[F.idx], F.lv_dac[F.idx]);
    if (!strncmp(cmd, "traffic", 7))
        F.traffic_off = !strcmp(cmd, "traffic off");
    if (!strcmp(cmd, "traffic off")) {
        for (int i = 0; i < F.nb; i++)
            if (F.bursts[i].a > F.now)
                F.bursts[i].a = F.bursts[i].b = 0;
        return out(rep, len, "ok\n");
    }
    if (!strncmp(cmd, "traffic ", 8)) {
        double rate;
        int size, count;
        char prof[16];

        if (sscanf(cmd + 8, "0xffff,%lf,%d,%d", &rate, &size, &count) != 3)
            return out(rep, len, "error: bad traffic");
        pt_ini_get(F.ini_last, "phy", "profile", prof, sizeof(prof));
        for (int i = 0; i < count && F.nb < MAXB; i++) {
            /* rate 0: saturated, frames back to back, 10 ms apart */
            double k = F.slow > 0 ? F.slow : 1.0;
            double a = F.now + k * (0.05 + (rate > 0 ? i / rate :
                       i * (air(atoi(prof), size) / 1000.0 + 0.01)));
            struct burst *b = &F.bursts[F.nb++];

            b->a = a;
            b->b = a + k * air(atoi(prof), size) / 1000.0;
            b->pa = F.lv_pa[F.idx] != 0;
        }
        return out(rep, len, "ok\n");
    }
    if (!strcmp(cmd, "all")) {
        int n = 0;
        double at = 0;

        for (int i = 0; i < F.nb; i++)
            if (F.bursts[i].b > 0 && F.bursts[i].a <= F.now) {
                n++;
                at += F.bursts[i].b - F.bursts[i].a;
            }
        return out(rep, len, "ok\nphy.bursts_tx=%d\nmac.airtime_tx_s=%.3f\n"
                   "radio.xruns=0\nradio.tx_late=0\nsafety.wd_trips=0\n"
                   "radio.tx_wd_trips=0\ntest.tx=%d\n", n, at, n);
    }
    return out(rep, len, "error: unknown command");
}

static int f_line(void *u, char *line, size_t len)
{
    (void)u;
    if (F.line && !F.line_sent && F.now >= F.line_at && F.up) {
        snprintf(line, len, "%s", F.line);
        F.line_sent = true;
        return 1;
    }
    return 0;
}

/* Charger ADC: the daemon polls at k + 0.37 s; the reading is the current
 * 0.15 s before the poll. */
static int f_tele(void *u, struct pt_tele *t)
{
    double tp = floor(F.now - 0.37) + 0.37, ib = -0.16;
    bool pa = false;

    (void)u;
    if (burst_at(tp - 0.15, &pa))
        ib -= pa ? 0.9 : 0.01;
    t->chg_ok = true;
    t->ibat = ib + 0.0001 * fmod(tp, 7.0);   /* every poll differs */
    t->vbat = 8.2 - 0.0002 * tp + 0.15 * ib;
    if (F.sag_from > 0 && tp >= F.sag_from && pa)
        t->vbat -= 0.6;
    if (pa && -ib > F.max_ibat_in_burst)
        F.max_ibat_in_burst = -ib;
    t->tdie = 37.0;
    t->cpu_c = F.cpu_hot_at > 0 && F.now >= F.cpu_hot_at ? 75.0 : 45.0;
    t->usb = F.usb;
    snprintf(t->state, sizeof(t->state), "%s", F.usb ? "charging" :
                                                       "on-battery");
    t->pa_line = (F.pa_hi_at > 0 && F.now >= F.pa_hi_at) ? 1 :
                 (burst_at(F.now, &pa) && pa) ? 1 : 0;
    return 0;
}

static int f_safe(void *u)
{
    (void)u;
    F.safe_calls++;
    F.safe_after_stop = !F.up;
    return 0;
}

static void f_event(void *u, const char *json)
{
    const char *r = strstr(json, "\"reason\":\"");

    (void)u;
    F.events++;
    if (r && strstr(json, "\"type\":\"stop\""))
        snprintf(F.last_reason, sizeof(F.last_reason), "%s", r + 10);
    if (getenv("PATEST_VERBOSE"))
        printf("%s\n", json);
}

static void f_step(void *u, const char *csv)
{
    (void)u;
    F.step_rows++;
    if (getenv("PATEST_VERBOSE"))
        printf("STEP %s\n", csv);
}

static void f_tele_row(void *u, const char *csv)
{
    (void)u;
    (void)csv;
}

static const struct pt_ops ops = {
    .u = NULL, .now = f_now, .sleep_until = f_sleep,
    .stop_requested = f_stopreq, .fartd_start = f_start,
    .fartd_alive = f_alive, .fartd_stop = f_stop, .ctl = f_ctl,
    .fartd_line = f_line, .telemetry = f_tele, .pa_safe = f_safe,
    .event = f_event, .step_row = f_step, .tele_row = f_tele_row,
    .status = NULL,
};

static const char base_ini[] =
    "[station]\ncallsign = N0CALL   # yours\n[radio]\nbackend = linht-hwd\n"
    "ctl_cmd = /opt/fart/bin/fart-linht-ctl --freq %f --tx-allow\n"
    "tx_dc = 0.1:0.1\n[txpower]\nlevels = est:0:-7.5:-9:no\n"
    "pa_allow = no\n# pa_allow = yes\n[phy]\nprofile = 1\n";

static void reset_fake(void)
{
    memset(&F, 0, sizeof(F));
    F.now = 1000.0;
}

static void run_engine(struct pt_params *p, struct pt_result *res)
{
    struct pt_schedule s;
    char err[160];

    CHECK(pt_schedule_build(p, air, &s, err, sizeof(err)) == 0);
    pt_run(p, &s, base_ini, "/opt/fart/bin/fart-linht-ctl",
           "/run/fart-patest/fartd.ctl", &ops, res);
}

/* Every way out: fartd stopped, fart-pa-safe after it, line low, and the
 * last commands put fartd on level 0 with the traffic off. */
static void check_safe_exit(const struct pt_result *res)
{
    CHECK(res->safe_exit_done);
    CHECK(!F.up);
    CHECK(F.safe_after_stop);
    CHECK(res->pa_line_low_at_end || F.pa_hi_at > 0);
    if (F.starts > 0 && F.ncmd >= 2 && F.die_at == 0) {
        CHECK(F.stop_traffic_off);
        CHECK(!strcmp(F.last_cmds[F.ncmd - 1], "txpower 0"));
    }
}

/* ------------------------------------------------------------ tests */

static void test_schedule(void)
{
    struct pt_params p;
    struct pt_schedule s;
    char err[160];
    static char ini[65536], json[65536], v[600];

    pt_params_default(&p);
    snprintf(p.callsign, sizeof(p.callsign), "N5CALL");
    CHECK(pt_schedule_build(&p, air, &s, err, sizeof(err)) == 0);
    CHECK(s.nsteps == 4 + 4);             /* GMSK 4, QAM 4, one run each */
    for (int i = 0; i < s.nruns; i++) {
        const struct pt_run *r = &s.runs[i];

        CHECK(r->nlevels >= 1 && r->nlevels <= PT_LEVELS_MAX);
        CHECK(r->lv[0].pa == 0);
        for (int k = 0; k < r->nlevels; k++)
            CHECK(r->lv[k].pa == 0);      /* dry run: never the PA */
        CHECK(pt_run_ini(&p, r, base_ini, "H", "/run/x.ctl", ini,
                         sizeof(ini), err, sizeof(err)) == 0);
        pt_ini_get(ini, "txpower", "pa_allow", v, sizeof(v));
        CHECK(!strcmp(v, "no"));
        pt_ini_get(ini, "radio", "ctl_cmd", v, sizeof(v));
        CHECK(!strstr(v, "--pa-allow"));
        CHECK(strstr(v, "--tx-min-hz 438040000 --tx-max-hz 438160000"));
        pt_ini_get(ini, "txpower", "levels", v, sizeof(v));
        CHECK(!strstr(v, ":1:"));
        pt_ini_get(ini, "mac", "callsign_all", v, sizeof(v));
        CHECK(!strcmp(v, "yes"));
        pt_ini_get(ini, "station", "callsign", v, sizeof(v));
        CHECK(!strcmp(v, "N5CALL"));
        /* a test session: the radio in use, the helper keeps HIZ */
        pt_ini_get(ini, "radio", "active", v, sizeof(v));
        CHECK(!strcmp(v, "always"));
    }
    CHECK(s.runs[0].kind == PT_RUN_SYNC);
    CHECK(s.runs[s.nruns - 1].kind == PT_RUN_ID);
    for (int i = 0; i < s.nsteps; i++) {
        CHECK(s.steps[i].drive_db <= (s.steps[i].phase == PT_PH_GMSK ?
                                      -7.5 : -4.4));
        if (i && !s.steps[i].repeat && s.steps[i].phase == s.steps[i - 1].phase)
            CHECK(s.steps[i].drive_db >= s.steps[i - 1].drive_db - 1e-6);
        if (s.steps[i].repeat)
            CHECK(fabs(s.steps[i].drive_db - s.steps[i - 1].drive_db) < 1e-6);
    }
    CHECK(s.est_total_s > 100 && s.est_total_s < 300);
    CHECK(s.max_step_duty > 0.05 && s.max_step_duty < 0.25);
    CHECK(s.est_energy_j == 0.0);
    CHECK(pt_schedule_json(&p, &s, json, sizeof(json)) == 0);
    CHECK(json[0] == '{' && strstr(json, "\"steps\":[") &&
          strstr(json, "\"mode\":\"dry\""));

    /* real mode: PA levels only in the PA runs */
    p.mode = PT_REAL;
    CHECK(pt_schedule_build(&p, air, &s, err, sizeof(err)) == 0);
    for (int i = 0; i < s.nruns; i++) {
        const struct pt_run *r = &s.runs[i];
        bool pa = false;

        for (int k = 1; k < r->nlevels; k++)
            pa = pa || r->lv[k].pa;
        CHECK(pa == (r->kind == PT_RUN_PA));
        CHECK(r->lv[0].pa == 0);
        CHECK(pt_run_ini(&p, r, base_ini, "H", "/run/x.ctl", ini,
                         sizeof(ini), err, sizeof(err)) == 0);
        pt_ini_get(ini, "radio", "ctl_cmd", v, sizeof(v));
        CHECK(!!strstr(v, "--pa-allow") == pa);
        pt_ini_get(ini, "txpower", "pa_allow", v, sizeof(v));
        CHECK(!strcmp(v, pa ? "yes" : "no"));
    }
    CHECK(s.est_energy_j > 40 && s.est_energy_j < 200);
    CHECK(fabs(s.steps[0].est_pdc_w - 4.63) < 0.01);
    CHECK(fabs(pt_est_pdc_w(-14.5) - 11.40) < 0.01);
    CHECK(fabs(pt_est_pdc_w(-7.5) - 12.13) < 0.01);
    for (int i = 0; i < s.nsteps; i++)   /* 16QAM long bursts too */
        CHECK(s.steps[i].power_bursts == 2 &&
              s.steps[i].power_frames == (s.steps[i].phase == PT_PH_QAM ? 3 : 1));

    /* sync with the PA (outdoors): a PA level in the sync and ID runs */
    p.sync_pa = true;
    CHECK(pt_schedule_build(&p, air, &s, err, sizeof(err)) == 0);
    for (int i = 0; i < s.nruns; i++)
        if (s.runs[i].kind == PT_RUN_SYNC || s.runs[i].kind == PT_RUN_ID)
            CHECK(s.runs[i].nlevels == 2 && s.runs[i].lv[1].pa == 1 &&
                  s.runs[i].lv[0].pa == 0);
    p.mode = PT_DRY;
    CHECK(pt_schedule_build(&p, air, &s, err, sizeof(err)) != 0);
    p.mode = PT_REAL;
    p.sync_pa = false;

    /* refusals */
    snprintf(p.callsign, sizeof(p.callsign), "N0CALL");
    CHECK(pt_schedule_build(&p, air, &s, err, sizeof(err)) != 0);
    snprintf(p.callsign, sizeof(p.callsign), "N5CALL");
    p.steps[2].dac = 0;            /* -11.5 dB, then -18.5 dB: falls */
    CHECK(pt_schedule_build(&p, air, &s, err, sizeof(err)) != 0);
    pt_params_default(&p);
    p.nsteps = pt_parse_steps("-15.5:-9,-7.5:0:1.0", p.steps, PT_MAX_STEPS);
    CHECK(p.nsteps == 2);
    CHECK(pt_schedule_build(&p, air, &s, err, sizeof(err)) != 0); /* limit */
    p.nsteps = pt_parse_steps("-15.5:-9,-9.5:-9", p.steps, PT_MAX_STEPS);
    p.nextra = 0;
    CHECK(pt_schedule_build(&p, air, &s, err, sizeof(err)) == 0);
    CHECK(pt_parse_steps("-15.5:x", p.steps, PT_MAX_STEPS) < 0);
    p.nsteps = pt_parse_steps("-15.4:-9", p.steps, PT_MAX_STEPS);
    CHECK(pt_schedule_build(&p, air, &s, err, sizeof(err)) != 0); /* grid */
}

static void test_ini(void)
{
    char b[512], v[64];

    snprintf(b, sizeof(b), "[a]\nx = 1   # c\n# y = 2\n[b]\ny = 3\n");
    CHECK(pt_ini_set(b, sizeof(b), "a", "x", "5") == 0);
    pt_ini_get(b, "a", "x", v, sizeof(v));
    CHECK(!strcmp(v, "5"));
    CHECK(pt_ini_set(b, sizeof(b), "a", "y", "7") == 0);
    pt_ini_get(b, "a", "y", v, sizeof(v));
    CHECK(!strcmp(v, "7"));
    CHECK(strstr(b, "# y = 2"));                   /* comment untouched */
    pt_ini_get(b, "b", "y", v, sizeof(v));
    CHECK(!strcmp(v, "3"));
    CHECK(pt_ini_set(b, sizeof(b), "c", "z", "9") == 0);
    pt_ini_get(b, "c", "z", v, sizeof(v));
    CHECK(!strcmp(v, "9"));
    CHECK(pt_ini_set(b, 40, "d", "w", "1") != 0);  /* no room */
}

static void tele0(struct pt_tele *t, double time)
{
    memset(t, 0, sizeof(*t));
    t->t = time;
    t->chg_ok = true;
    t->vbat = 8.1;
    t->ibat = -0.2;
    t->tdie = 37;
    t->cpu_c = 45;
    t->pa_line = 0;
    snprintf(t->state, sizeof(t->state), "on-battery");
}

static void test_abort(void)
{
    struct pt_params p;
    struct pt_watch w;
    struct pt_tele t;
    char why[160];

    pt_params_default(&p);
    p.lim.need_battery = true;
#define FRESH(mode) pt_watch_init(&w, mode, 0, 300, &p.lim)
    FRESH(PT_REAL);
    tele0(&t, 1);
    CHECK(pt_check(&p.lim, &w, &t, false, why, sizeof(why)) == PT_V_OK);
    t.vbat = 6.7;
    CHECK(pt_check(&p.lim, &w, &t, false, why, sizeof(why)) == PT_V_STOP);
    FRESH(PT_REAL);
    tele0(&t, 1);
    pt_check(&p.lim, &w, &t, false, why, sizeof(why));   /* idle 8.1 V */
    w.pa_window = true;
    t.vbat = 7.65;
    CHECK(pt_check(&p.lim, &w, &t, true, why, sizeof(why)) == PT_V_STOP);
    CHECK(strstr(why, "sag"));
    t.vbat = 7.8;
    CHECK(pt_check(&p.lim, &w, &t, true, why, sizeof(why)) == PT_V_OK);
    tele0(&t, 2);
    t.ibat = -2.6;
    CHECK(pt_check(&p.lim, &w, &t, false, why, sizeof(why)) == PT_V_STOP);
    tele0(&t, 2);
    t.tdie = 71;
    CHECK(pt_check(&p.lim, &w, &t, false, why, sizeof(why)) == PT_V_STOP);
    FRESH(PT_REAL);
    tele0(&t, 1);
    pt_check(&p.lim, &w, &t, false, why, sizeof(why));
    t.cpu_c = 61;                                     /* +16 C */
    CHECK(pt_check(&p.lim, &w, &t, false, why, sizeof(why)) == PT_V_STOP);
    tele0(&t, 1);
    t.cpu_c = 71;
    CHECK(pt_check(&p.lim, &w, &t, false, why, sizeof(why)) == PT_V_STOP);
    tele0(&t, 361);                                   /* 300 + 60 */
    CHECK(pt_check(&p.lim, &w, &t, false, why, sizeof(why)) == PT_V_STOP);
    FRESH(PT_REAL);
    tele0(&t, 1);
    t.usb = true;
    CHECK(pt_check(&p.lim, &w, &t, false, why, sizeof(why)) == PT_V_STOP);
    tele0(&t, 1);
    snprintf(t.faults, sizeof(t.faults), "VBAT_OVP");
    CHECK(pt_check(&p.lim, &w, &t, false, why, sizeof(why)) == PT_V_STOP);
    /* stale charger readings: stop in the real test, warning in the dry */
    FRESH(PT_REAL);
    tele0(&t, 6);
    t.chg_ok = false;
    CHECK(pt_check(&p.lim, &w, &t, false, why, sizeof(why)) == PT_V_STOP);
    FRESH(PT_DRY);
    CHECK(pt_check(&p.lim, &w, &t, false, why, sizeof(why)) == PT_V_WARN);
    tele0(&t, 4);
    t.chg_ok = false;
    FRESH(PT_REAL);
    CHECK(pt_check(&p.lim, &w, &t, false, why, sizeof(why)) == PT_V_OK);
    /* PA enable line */
    FRESH(PT_DRY);
    tele0(&t, 1);
    t.pa_line = 1;
    CHECK(pt_check(&p.lim, &w, &t, false, why, sizeof(why)) == PT_V_STOP);
    FRESH(PT_REAL);
    w.pa_window = true;
    CHECK(pt_check(&p.lim, &w, &t, false, why, sizeof(why)) == PT_V_OK);
    w.pa_window = false;
    CHECK(pt_check(&p.lim, &w, &t, false, why, sizeof(why)) == PT_V_OK);
    CHECK(pt_check(&p.lim, &w, &t, false, why, sizeof(why)) == PT_V_STOP);
    /* start conditions */
    tele0(&t, 0);
    CHECK(pt_check_start(&p.lim, &t, why, sizeof(why)) == PT_V_OK);
    t.vbat = 7.3;
    CHECK(pt_check_start(&p.lim, &t, why, sizeof(why)) == PT_V_STOP);
    tele0(&t, 0);
    t.usb = true;
    CHECK(pt_check_start(&p.lim, &t, why, sizeof(why)) == PT_V_STOP);
    tele0(&t, 0);
    t.pa_line = 1;
    CHECK(pt_check_start(&p.lim, &t, why, sizeof(why)) == PT_V_STOP);
    tele0(&t, 0);
    t.chg_ok = false;
    CHECK(pt_check_start(&p.lim, &t, why, sizeof(why)) == PT_V_STOP);
    p.lim.need_battery = false;
    CHECK(pt_check_start(&p.lim, &t, why, sizeof(why)) == PT_V_WARN);
    /* fartd lines */
    CHECK(pt_classify_line("12:00:00.000 fartd[linht] error: TX watchdog") == 2);
    CHECK(pt_classify_line("fart-linht-ctl: transmit state longer than 1200 ms, receive state forced") == 2);
    CHECK(pt_classify_line("12:00:00.000 fartd[linht] warn: alsa: xrun") == 1);
    CHECK(pt_classify_line("12:00:00.000 fartd[linht] info: started") == 0);
}

/* The engine tests run a long table: 13 GMSK steps over the whole gain
 * range of the SX1255 and two QAM steps at tx_level 1, so that the stops
 * below come in the middle of a run. */
static void dry_params(struct pt_params *p)
{
    pt_params_default(p);
    snprintf(p->callsign, sizeof(p->callsign), "N5CALL");
    p->nsteps = pt_parse_steps("-15.5:-9,-13.5:-9,-11.5:-9,-9.5:-9,-11.5:-6,"
                               "-7.5:-9,-9.5:-6,-11.5:-3,-7.5:-6,-9.5:-3,"
                               "-7.5:-3,-9.5:0,-7.5:0", p->steps, PT_MAX_STEPS);
    p->nextra = pt_parse_steps("-7.5:-6:1,-7.5:-3:1", p->extra, 8);
}

static void test_engine_dry(void)
{
    struct pt_params p;
    struct pt_result res;
    struct pt_schedule s;
    char err[160];

    reset_fake();
    dry_params(&p);
    pt_schedule_build(&p, air, &s, err, sizeof(err));
    run_engine(&p, &res);
    CHECK(res.rc == 0);
    CHECK(!strcmp(res.reason, "done"));
    CHECK(res.steps_done == s.nsteps);
    CHECK(F.step_rows == s.nsteps);
    CHECK(F.starts == s.nruns && F.stops == s.nruns);
    CHECK(F.safe_calls >= s.nruns + 2);
    CHECK(F.max_pa_selected == 0);
    CHECK(!F.any_pa_allow_ini && !F.any_pa_flag);
    CHECK(F.now - 1000.0 < s.est_total_s + 60);
    check_safe_exit(&res);
}

/* fartd at 0.4 times real time (CI under load): the runner
 * waits for the bursts of each step before it reads the counters and
 * changes the level, so no level change meets a burst on air. */
static void test_engine_slow(void)
{
    struct pt_params p;
    struct pt_result res;
    struct pt_schedule s;
    char err[160];

    reset_fake();
    F.slow = 2.5;
    dry_params(&p);
    /* the plan is in real time, a slow fartd takes longer */
    p.lim.time_margin_s = 1e4;
    pt_schedule_build(&p, air, &s, err, sizeof(err));
    run_engine(&p, &res);
    if (res.rc)
        fprintf(stderr, "slow run stopped: %s\n", res.reason);
    CHECK(res.rc == 0 && res.steps_done == s.nsteps);
    CHECK(F.level_in_burst == 0);
    check_safe_exit(&res);
    /* real time: none either, and nothing waits */
    reset_fake();
    run_engine(&p, &res);
    CHECK(res.rc == 0 && F.level_in_burst == 0);
}

static void test_engine_real(void)
{
    struct pt_params p;
    struct pt_result res;
    struct pt_schedule s;
    char err[160];

    reset_fake();
    dry_params(&p);
    p.mode = PT_REAL;
    p.lim.need_battery = true;
    pt_schedule_build(&p, air, &s, err, sizeof(err));
    run_engine(&p, &res);
    if (res.rc)
        fprintf(stderr, "real run stopped: %s\n", res.reason);
    CHECK(res.rc == 0);
    CHECK(res.steps_done == s.nsteps);
    CHECK(F.max_pa_selected == 1);
    CHECK(F.any_pa_allow_ini && F.any_pa_flag);
    CHECK(F.max_ibat_in_burst > 0.9);  /* ADC-timed bursts were seen */
    check_safe_exit(&res);

    /* the same with the sync on the lowest PA step */
    reset_fake();
    p.sync_pa = true;
    run_engine(&p, &res);
    CHECK(res.rc == 0 && res.steps_done == s.nsteps);
    check_safe_exit(&res);
}

static void test_engine_stops(void)
{
    struct pt_params p;
    struct pt_result res;

    /* battery sag in a long burst */
    reset_fake();
    dry_params(&p);
    p.mode = PT_REAL;
    F.sag_from = 1000.0 + 150.0;
    run_engine(&p, &res);
    CHECK(res.rc == 1);
    CHECK(strstr(res.reason, "sag"));
    check_safe_exit(&res);

    /* operator stop */
    reset_fake();
    dry_params(&p);
    F.stop_at = 1000.0 + 100.0;
    run_engine(&p, &res);
    CHECK(res.rc == 1 && strstr(res.reason, "operator"));
    CHECK(F.now < 1000.0 + 110.0);
    check_safe_exit(&res);

    /* fartd dies */
    reset_fake();
    dry_params(&p);
    F.die_at = 1000.0 + 150.0;
    run_engine(&p, &res);
    CHECK(res.rc == 1 && strstr(res.reason, "fartd"));
    check_safe_exit(&res);

    /* helper error line */
    reset_fake();
    dry_params(&p);
    F.line = "fart-linht-ctl: transmit state longer than 1200 ms, receive "
             "state forced";
    F.line_at = 1000.0 + 120.0;
    run_engine(&p, &res);
    CHECK(res.rc == 1 && strstr(res.reason, "error"));
    check_safe_exit(&res);

    /* PA line high in the dry run */
    reset_fake();
    dry_params(&p);
    F.pa_hi_at = 1000.0 + 90.0;
    run_engine(&p, &res);
    CHECK(res.rc == 1 && strstr(res.reason, "PA enable line"));
    check_safe_exit(&res);

    /* CPU hot */
    reset_fake();
    dry_params(&p);
    F.cpu_hot_at = 1000.0 + 200.0;
    run_engine(&p, &res);
    CHECK(res.rc == 1 && strstr(res.reason, "CPU"));
    check_safe_exit(&res);

    /* USB in the real test: no start, no fartd */
    reset_fake();
    dry_params(&p);
    p.mode = PT_REAL;
    p.lim.need_battery = true;
    F.usb = true;
    run_engine(&p, &res);
    CHECK(res.rc == 2 && F.starts == 0);
    CHECK(res.safe_exit_done && F.safe_calls >= 1);

    /* the level readback says PA on in the dry run */
    reset_fake();
    dry_params(&p);
    F.bad_readback = true;
    run_engine(&p, &res);
    CHECK(res.rc == 1 && (strstr(res.reason, "readback") ||
                          strstr(res.reason, "differs")));
    check_safe_exit(&res);

    /* fartd never answers */
    reset_fake();
    dry_params(&p);
    F.refuse_status = true;
    run_engine(&p, &res);
    CHECK(res.rc == 1 && strstr(res.reason, "answer"));
    check_safe_exit(&res);
}

int main(void)
{
    test_schedule();
    test_ini();
    test_abort();
    test_engine_dry();
    test_engine_slow();
    test_engine_real();
    test_engine_stops();
    printf("patest: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
