/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Schedule of the standalone PA test (see patest.h). No I/O. */
#include "patest.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Default drive steps at tx_level 0.5, 2 dB apart, up to -18.5 dB: the
 * RF helper refuses a PA level with a higher drive (MIXER_DB + DAC_DB). A
 * step above it needs --steps, and a helper and a fartd.ini
 * (pa_max_drive_db) that allow it. There are no extra QAM steps by
 * default (--extra). */
static const struct pt_drive default_steps[] = {
    { -15.5, -9, 0.5 },        /* -24.5 dB */
    { -13.5, -9, 0.5 },        /* -22.5 */
    { -11.5, -9, 0.5 },        /* -20.5 */
    { -9.5, -9, 0.5 },         /* -18.5 */
};

/* The sync and identification level: PA off, highest gain. */
static const struct pt_drive sync_drive = { -7.5, 0, 0.5 };

void pt_params_default(struct pt_params *p)
{
    memset(p, 0, sizeof(*p));
    p->mode = PT_DRY;
    p->freq_hz = 438100000.0;
    p->nsteps = (int)(sizeof(default_steps) / sizeof(default_steps[0]));
    memcpy(p->steps, default_steps, sizeof(default_steps));
    p->nextra = 0;
    p->do_gmsk = p->do_qam = true;
    p->gmsk_profile = 1;
    p->qam_profile = 4;
    p->train_bursts = 6;
    p->train_rate = 4.0;
    p->gmsk_size = 60;         /* about 46 ms on profile 1             */
    p->qam_size = 200;         /* about 40 ms on profile 4             */
    p->power_bursts = 2;
    p->power_size = 1400;      /* about 0.75 s on profile 1            */
    p->power_lead_s = 0.55;
    p->qam_power_bursts = 2;
    p->qam_power_frames = 3;
    p->pause_s = 8.0;
    p->sync_s = 20.0;
    p->sync_rate = 2.0;
    p->sync_size = 60;
    p->gap_s = 15.0;
    p->id_bursts = 5;
    p->restart_s = 6.0;
    p->pa_gain_db = 36.0;
    p->drive_limit_db = PT_DRIVE_LIMIT_DB;
    p->lim.vbat_min_v = 6.8;
    p->lim.vbat_start_min_v = 7.4;
    p->lim.sag_max_v = 0.4;
    p->lim.ibat_max_a = 2.5;
    p->lim.tdie_max_c = 70.0;
    p->lim.cpu_max_c = 70.0;
    p->lim.cpu_rise_max_c = 15.0;
    p->lim.time_margin_s = 60.0;
    p->lim.tele_stale_s = 5.0;
    p->lim.need_battery = false;
}

double pt_drive_db(const struct pt_drive *d)
{
    return d->mix + d->dac + 20.0 * log10(d->tl / 0.5);
}

/* Linear estimate drive + 6.5 dBm (SX1255 typical output at tx_level 0.5)
 * + PA gain, with a soft limit (Rapp, p = 2) at +35.5 dBm, near the
 * saturated power of the PA (about +35 dBm). A model, not data. */
double pt_est_out_dbm(double drive_db, double pa_gain_db)
{
    const double psat_mw = pow(10.0, 35.5 / 10.0);
    double lin = pow(10.0, (drive_db + 6.5 + pa_gain_db) / 10.0);
    double out = lin / sqrt(1.0 + (lin / psat_mw) * (lin / psat_mw));

    return 10.0 * log10(out);
}

/* Extra battery power in a long GMSK burst against idle, measured on a
 * LinHT Rev C on the bench (drive dB, W). Linear between
 * the points, flat above the last (saturation), linear below the first. */
double pt_est_pdc_w(double drive_db)
{
    static const double t[][2] = {
        { -24.5, 4.63 }, { -22.5, 5.71 }, { -20.5, 6.95 }, { -18.5, 8.36 },
        { -16.5, 9.65 }, { -15.5, 10.99 }, { -13.5, 11.81 }, { -12.5, 12.13 },
    };
    const int n = (int)(sizeof(t) / sizeof(t[0]));

    if (drive_db >= t[n - 1][0])
        return t[n - 1][1];
    for (int i = 1; i < n; i++)
        if (drive_db <= t[i][0])
            return t[i - 1][1] + (drive_db - t[i - 1][0]) *
                   (t[i][1] - t[i - 1][1]) / (t[i][0] - t[i - 1][0]);
    return t[0][1];
}

int pt_parse_steps(const char *s, struct pt_drive *out, int max)
{
    char buf[1024], *save = NULL;
    int n = 0;

    snprintf(buf, sizeof(buf), "%s", s);
    for (char *t = strtok_r(buf, ", ", &save); t;
         t = strtok_r(NULL, ", ", &save)) {
        struct pt_drive d = { 0, -9, 0.5 };
        char *e;

        if (n >= max)
            return -1;
        d.mix = strtod(t, &e);
        if (*e == ':') {
            d.dac = (int)strtol(e + 1, &e, 10);
            if (*e == ':')
                d.tl = strtod(e + 1, &e);
        }
        if (*e)
            return -1;
        out[n++] = d;
    }
    return n;
}

static int errf(char *err, size_t len, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static int errf(char *err, size_t len, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(err, len, fmt, ap);
    va_end(ap);
    return -1;
}

static bool drive_valid(const struct pt_drive *d)
{
    double k = (d->mix + 37.5) / 2.0;

    return d->mix >= -37.5 && d->mix <= -7.5 && fabs(k - floor(k + 0.5)) < 1e-6
           && (d->dac == 0 || d->dac == -3 || d->dac == -6 || d->dac == -9)
           && d->tl > 0.0 && d->tl <= 1.0;
}

static struct pt_run *new_run(struct pt_schedule *s, enum pt_run_kind k,
                              enum pt_phase ph, int profile, double tl)
{
    struct pt_run *r;

    if (s->nruns >= PT_MAX_RUNS)
        return NULL;
    r = &s->runs[s->nruns++];
    memset(r, 0, sizeof(*r));
    r->kind = k;
    r->phase = ph;
    r->profile = profile;
    r->tl = tl;
    r->first_step = -1;
    return r;
}

static void add_level(struct pt_run *r, int pa, const struct pt_drive *d,
                      double est)
{
    struct pt_level *l = &r->lv[r->nlevels++];

    l->pa = pa;
    l->mix = d->mix;
    l->dac = d->dac;
    l->est_dbm = est;
}

static int build_phase(const struct pt_params *p, struct pt_schedule *s,
                       enum pt_phase ph, pt_airtime_fn air, char *err,
                       size_t errlen)
{
    struct pt_drive list[PT_MAX_STEPS + 8];
    int n = 0;
    int profile = ph == PT_PH_GMSK ? p->gmsk_profile : p->qam_profile;
    struct pt_run *r = NULL;
    const struct pt_drive *prev = NULL;

    for (int i = 0; i < p->nsteps; i++)
        list[n++] = p->steps[i];
    if (ph == PT_PH_QAM)
        for (int i = 0; i < p->nextra; i++)
            list[n++] = p->extra[i];
    for (int i = 0; i < n; i++) {
        const struct pt_drive *d = &list[i];
        bool need_new = !r || r->nlevels == PT_LEVELS_MAX ||
                        fabs(r->tl - d->tl) > 1e-6;

        if (need_new) {
            struct pt_drive lv0 = sync_drive;

            r = new_run(s, PT_RUN_PA, ph, profile, d->tl);
            if (!r)
                return errf(err, errlen, "too many runs");
            /* Level 0: PA off. At tx_level 1 the sync gains would put
             * GMSK above full scale; DAC -6 keeps the same output. */
            if (d->tl > 0.75)
                lv0.dac = -6;
            add_level(r, 0, &lv0, NAN);
            r->first_step = s->nsteps;
            /* Repeat the last step of the run before (drift between
             * runs), if it fits this run's tx_level. */
            if (prev && fabs(prev->tl - d->tl) < 1e-6) {
                i--;
                d = prev;
            }
        }
        struct pt_step *st = &s->steps[s->nsteps];
        double drive = pt_drive_db(d);

        if (s->nsteps >= (int)(sizeof(s->steps) / sizeof(s->steps[0])))
            return errf(err, errlen, "too many steps");
        memset(st, 0, sizeof(*st));
        st->id = s->nsteps + 1;
        st->run = s->nruns - 1;
        st->level = r->nlevels;
        st->phase = ph;
        st->profile = profile;
        st->d = *d;
        st->drive_db = drive;
        st->table_est_dbm = pt_est_out_dbm(drive, p->pa_gain_db);
        st->repeat = d == prev && r->nsteps == 0;
        st->bursts = p->train_bursts;
        st->rate = p->train_rate;
        st->size = ph == PT_PH_GMSK ? p->gmsk_size : p->qam_size;
        st->power_bursts = ph == PT_PH_GMSK ? p->power_bursts
                                            : p->qam_power_bursts;
        st->power_size = p->power_size;
        st->power_frames = ph == PT_PH_GMSK ? 1 : p->qam_power_frames;
        st->pause_s = p->pause_s;
        st->burst_ms = air(profile, st->size);
        /* frames back to back: about 10 ms between them */
        st->power_ms = st->power_bursts ?
                       st->power_frames * (air(profile, st->power_size) +
                                           10.0) - 10.0 : 0;
        st->est_pdc_w = p->mode == PT_REAL ? pt_est_pdc_w(drive) : 0.0;
        add_level(r, p->mode == PT_REAL ? 1 : 0, d,
                  p->mode == PT_REAL ? st->table_est_dbm : NAN);
        r->nsteps++;
        s->nsteps++;
        prev = d == prev ? prev : &list[i];
    }
    return 0;
}

int pt_schedule_build(const struct pt_params *p, pt_airtime_fn air,
                      struct pt_schedule *s, char *err, size_t errlen)
{
    struct pt_run *r;

    memset(s, 0, sizeof(*s));
    if (p->nsteps < 1 || p->nsteps > PT_MAX_STEPS)
        return errf(err, errlen, "no steps or too many");
    if (!p->do_gmsk && !p->do_qam)
        return errf(err, errlen, "neither GMSK nor QAM steps");
    if (p->freq_hz < 430e6 || p->freq_hz > 440e6)
        return errf(err, errlen, "frequency outside 430..440 MHz");
    if (p->mode == PT_REAL && (!p->callsign[0] ||
                               !strcmp(p->callsign, "N0CALL")))
        return errf(err, errlen, "the PA test needs a callsign");
    for (int i = 0; i < p->nsteps + p->nextra; i++) {
        const struct pt_drive *d = i < p->nsteps ? &p->steps[i]
                                                 : &p->extra[i - p->nsteps];
        if (!drive_valid(d))
            return errf(err, errlen, "step %d: invalid mixer, DAC or "
                        "tx_level", i + 1);
        /* common steps are also GMSK steps: burst peak 1.0 */
        double peak = pt_drive_db(d) + (i < p->nsteps ? 0.0 :
                                        20.0 * log10(PT_QAM_PEAK));

        if (peak > p->drive_limit_db + 1e-6)
            return errf(err, errlen, "step %d: peak drive %.1f dB above the "
                        "limit %.1f dB", i + 1, peak, p->drive_limit_db);
        if (i < p->nsteps && fabs(d->tl - 0.5) > 1e-6)
            return errf(err, errlen, "step %d: the common steps run at "
                        "tx_level 0.5 (GMSK has no head room above)", i + 1);
        if (i > 0 && i < p->nsteps &&
            pt_drive_db(d) < pt_drive_db(&p->steps[i - 1]) - 1e-6)
            return errf(err, errlen, "steps must rise: step %d", i + 1);
    }
    if (p->train_bursts < 1 || p->train_bursts > 50 || p->train_rate <= 0 ||
        p->train_rate > 10 || p->power_bursts < 0 || p->power_bursts > 5 ||
        p->qam_power_bursts < 0 || p->qam_power_bursts > 5 ||
        p->qam_power_frames < 1 || p->qam_power_frames > 5 ||
        p->pause_s < 1 || p->sync_s < 2 || p->sync_rate <= 0 ||
        p->gap_s < p->restart_s || p->id_bursts < 1)
        return errf(err, errlen, "burst or timing parameter out of range");
    if (p->gmsk_size < 16 || p->qam_size < 16 || p->power_size < 16 ||
        p->power_size > 1500 || p->gmsk_size > 1500 || p->qam_size > 1500)
        return errf(err, errlen, "burst size outside 16..1500 bytes");

    if (p->sync_pa && p->mode != PT_REAL)
        return errf(err, errlen, "sync with the PA needs the real mode");
    r = new_run(s, PT_RUN_SYNC, PT_PH_GMSK, p->gmsk_profile, 0.5);
    add_level(r, 0, &sync_drive, NAN);
    if (p->sync_pa)
        add_level(r, 1, &p->steps[0], pt_est_out_dbm(pt_drive_db(&p->steps[0]),
                                                     p->pa_gain_db));
    if (p->do_gmsk && build_phase(p, s, PT_PH_GMSK, air, err, errlen) != 0)
        return -1;
    if (p->do_qam && build_phase(p, s, PT_PH_QAM, air, err, errlen) != 0)
        return -1;
    r = new_run(s, PT_RUN_ID, PT_PH_GMSK, p->gmsk_profile, 0.5);
    if (!r)
        return errf(err, errlen, "too many runs");
    add_level(r, 0, &sync_drive, NAN);
    if (p->sync_pa)
        add_level(r, 1, &p->steps[0], pt_est_out_dbm(pt_drive_db(&p->steps[0]),
                                                     p->pa_gain_db));

    /* Estimates. */
    for (int i = 0; i < s->nruns; i++) {
        const struct pt_run *ri = &s->runs[i];

        switch (ri->kind) {
        case PT_RUN_SYNC:
            s->est_total_s += p->restart_s + p->sync_s;
            break;
        case PT_RUN_PA:
            /* the first PA run starts inside the gap */
            s->est_total_s += (i > 0 && s->runs[i - 1].kind == PT_RUN_SYNC)
                              ? p->gap_s : p->restart_s;
            break;
        case PT_RUN_ID:
            s->est_total_s += p->restart_s + p->id_bursts / p->sync_rate +
                              1.0;
            break;
        }
    }
    for (int i = 0; i < s->nsteps; i++) {
        struct pt_step *st = &s->steps[i];
        double t_train = st->bursts / st->rate;
        double t_power = st->power_bursts ? 1.0 + st->power_bursts : 0;
        double air_s = (st->bursts * st->burst_ms +
                        st->power_bursts * st->power_ms) / 1000.0;
        double duty = air_s / (0.3 + t_train + t_power + st->pause_s);

        s->est_total_s += 0.3 + t_train + t_power + st->pause_s;
        if (p->mode == PT_REAL) {
            s->est_pa_airtime_s += air_s;
            s->est_energy_j += air_s * st->est_pdc_w;
        }
        if (duty > s->max_step_duty)
            s->max_step_duty = duty;
    }
    return 0;
}

static const char *phase_name(enum pt_phase ph)
{
    return ph == PT_PH_GMSK ? "gmsk" : "qam";
}

static const char *run_name(enum pt_run_kind k)
{
    return k == PT_RUN_SYNC ? "sync" : k == PT_RUN_PA ? "pa" : "id";
}

struct jb {
    char *b;
    size_t len, n;
};

static void jp(struct jb *j, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void jp(struct jb *j, const char *fmt, ...)
{
    va_list ap;
    int r;

    if (j->n >= j->len)
        return;
    va_start(ap, fmt);
    r = vsnprintf(j->b + j->n, j->len - j->n, fmt, ap);
    va_end(ap);
    if (r > 0)
        j->n += (size_t)r;
}

static void jnum(struct jb *j, double v)
{
    if (isnan(v))
        jp(j, "null");
    else
        jp(j, "%.3f", v);
}

int pt_schedule_json(const struct pt_params *p, const struct pt_schedule *s,
                     char *buf, size_t len)
{
    struct jb j = { buf, len, 0 };

    jp(&j, "{\"mode\":\"%s\",\"freq_hz\":%.0f,\"callsign\":\"%s\",",
       p->mode == PT_REAL ? "real" : "dry", p->freq_hz, p->callsign);
    jp(&j, "\"sync\":{\"profile\":%d,\"seconds\":%.1f,\"rate\":%.2f,"
           "\"size\":%d,\"drive_db\":%.1f,\"pa\":%s,\"burst_ms\":null},",
       p->gmsk_profile, p->sync_s, p->sync_rate, p->sync_size,
       pt_drive_db(p->sync_pa ? &p->steps[0] : &sync_drive),
       p->sync_pa ? "true" : "false");
    jp(&j, "\"gap_s\":%.1f,\"id_bursts\":%d,\"est_total_s\":%.0f,"
           "\"est_energy_j\":%.1f,\"est_pa_airtime_s\":%.2f,"
           "\"max_step_duty\":%.3f,\"runs\":[",
       p->gap_s, p->id_bursts, s->est_total_s, s->est_energy_j,
       s->est_pa_airtime_s, s->max_step_duty);
    for (int i = 0; i < s->nruns; i++) {
        const struct pt_run *r = &s->runs[i];

        jp(&j, "%s{\"kind\":\"%s\",\"phase\":\"%s\",\"profile\":%d,"
               "\"tx_level\":%.2f,\"levels\":[", i ? "," : "",
           run_name(r->kind), phase_name(r->phase), r->profile, r->tl);
        for (int k = 0; k < r->nlevels; k++)
            jp(&j, "%s[%d,%.1f,%d]", k ? "," : "", r->lv[k].pa, r->lv[k].mix,
               r->lv[k].dac);
        jp(&j, "]}");
    }
    jp(&j, "],\"steps\":[");
    for (int i = 0; i < s->nsteps; i++) {
        const struct pt_step *st = &s->steps[i];

        jp(&j, "%s{\"id\":%d,\"run\":%d,\"phase\":\"%s\",\"profile\":%d,"
               "\"mix\":%.1f,\"dac\":%d,\"tl\":%.2f,\"drive_db\":%.2f,"
               "\"table_est_dbm\":", i ? "," : "", st->id, st->run,
           phase_name(st->phase), st->profile, st->d.mix, st->d.dac,
           st->d.tl, st->drive_db);
        jnum(&j, st->table_est_dbm);
        jp(&j, ",\"repeat\":%s,\"bursts\":%d,\"rate\":%.2f,\"size\":%d,"
               "\"power_bursts\":%d,\"power_size\":%d,\"power_frames\":%d,"
               "\"pause_s\":%.1f,"
               "\"burst_ms\":", st->repeat ? "true" : "false", st->bursts,
           st->rate, st->size, st->power_bursts, st->power_size,
           st->power_frames,
           st->pause_s);
        jnum(&j, st->burst_ms);
        jp(&j, ",\"power_ms\":");
        jnum(&j, st->power_ms);
        jp(&j, ",\"est_pdc_w\":");
        jnum(&j, st->est_pdc_w);
        jp(&j, "}");
    }
    jp(&j, "]}\n");
    return j.n < j.len ? 0 : -1;
}
