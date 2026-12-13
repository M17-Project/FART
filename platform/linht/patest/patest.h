/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Standalone PA test of the LinHT (fart-pa-test): schedule, abort rules,
 * fartd configuration and the test engine. No I/O in this part except
 * through struct pt_ops, so the host tests run the whole engine with
 * fakes (platform/linht/patest/test_patest.c).
 *
 * The test (the operator's manual, chapter "The LinHT hardware", section
 * "Standalone PA test in detail"):
 *   1. SYNC  GMSK bursts with the PA off at the highest drive: the
 *            receiving unit finds the signal and sets its attenuators.
 *            The first bursts are the identification (callsign in every
 *            frame);
 *   2. GAP   no transmission: the receiver changes its attenuators;
 *   3. GMSK  PA steps, lowest drive first: a train of short bursts, then
 *            long bursts timed on the charger ADC (battery current in the
 *            burst), then a pause;
 *   4. QAM   the same with the 16QAM profile (EVM, spectral regrowth);
 *   5. ID    GMSK bursts with the PA off: the identification at the end.
 * The PA levels of one fartd run are at most 7 (the table holds 8, level 0
 * is the PA-off level). A new run repeats the last step of the run before,
 * so the receiver sees a drift between runs.
 *
 * Dry run (PT_DRY): every level has PA = 0, pa_allow = no and the helper
 * has no --pa-allow. The PA enable line must read low at every sample;
 * a high reading stops the test.
 */
#ifndef FART_PATEST_H
#define FART_PATEST_H

#include <stdbool.h>
#include <stddef.h>

#define PT_MAX_STEPS 48
#define PT_MAX_RUNS 24
#define PT_LEVELS_MAX 8            /* fartd [txpower] table               */
/* Limit of the peak drive: drive + 20 log10(burst peak), burst peak 1.0
 * for GMSK and PT_QAM_PEAK for 16QAM. -4.5 dB is an estimated +2 dBm
 * peak at the SX1255 output, with margin below the input drive limit
 * of the PA (the operator's manual, chapter "The LinHT hardware", section
 * "Power levels in detail"). GMSK steps stop
 * at -7.5 dB anyway: the highest gain of the SX1255 at tx_level 0.5. */
#define PT_DRIVE_LIMIT_DB (-4.5)
#define PT_QAM_PEAK 0.77

enum pt_mode { PT_DRY, PT_REAL };
enum pt_run_kind { PT_RUN_SYNC, PT_RUN_PA, PT_RUN_ID };
enum pt_phase { PT_PH_GMSK, PT_PH_QAM };

/* One drive setting of the SX1255. drive = mix + dac + 20 log10(tl / 0.5). */
struct pt_drive {
    double mix;                /* mixer gain, -37.5 .. -7.5 in 2 dB steps */
    int dac;                   /* -9, -6, -3, 0                         */
    double tl;                 /* tx_level (digital peak), 0.5 or 1.0   */
};

struct pt_limits {
    double vbat_min_v;         /* any reading below: stop               */
    double vbat_start_min_v;   /* idle battery at the start, at least   */
    double sag_max_v;          /* idle minus in-burst reading           */
    double ibat_max_a;         /* |battery current|                     */
    double tdie_max_c;         /* charger die                           */
    double cpu_max_c;
    double cpu_rise_max_c;     /* above the CPU temperature at the start */
    double time_margin_s;      /* stop at the planned length plus this  */
    double tele_stale_s;       /* no charger reading for this long: stop
                                * (real mode), warning (dry run)        */
    bool need_battery;         /* refuse USB power (real mode)          */
};

struct pt_params {
    enum pt_mode mode;
    double freq_hz;
    char callsign[17];
    int nsteps;
    struct pt_drive steps[PT_MAX_STEPS];   /* GMSK and QAM steps at 0.5 */
    int nextra;
    struct pt_drive extra[8];  /* QAM only, after the steps (tx_level 1) */
    bool do_gmsk, do_qam;
    bool sync_pa;              /* sync and identification at the lowest PA
                                * step (long distance, outdoors), not
                                * with the PA off; real mode only       */
    int gmsk_profile, qam_profile;
    int train_bursts;          /* short bursts per step                 */
    double train_rate;         /* per second                            */
    int gmsk_size, qam_size;   /* MSDU bytes of a short burst           */
    int power_bursts;          /* long bursts per GMSK step (ADC timed) */
    int power_size;            /* MSDU bytes of a long burst            */
    int qam_power_bursts;      /* the same for the 16QAM steps          */
    int qam_power_frames;      /* 16QAM: frames sent back to back as one
                                * long burst (one frame is ~0.2 s)      */
    double power_lead_s;       /* burst start before the next ADC poll  */
    double pause_s;            /* after each step, PA off               */
    double sync_s, sync_rate;  /* sync phase: length, bursts per second */
    int sync_size;
    double gap_s;              /* quiet time after sync                 */
    int id_bursts;             /* identification at the end            */
    double restart_s;          /* estimate of a fartd restart           */
    double pa_gain_db;         /* for the estimates only                */
    double drive_limit_db;     /* refuse a step above                   */
    struct pt_limits lim;
};

struct pt_level {
    int pa;
    double mix;
    int dac;
    double est_dbm;            /* label only                            */
};

struct pt_run {
    enum pt_run_kind kind;
    enum pt_phase phase;
    int profile;
    double tl;
    int nlevels;
    struct pt_level lv[PT_LEVELS_MAX];
    int first_step, nsteps;    /* steps of this run (PA runs)           */
};

struct pt_step {
    int id;                    /* 1.. in the order of the test          */
    int run;
    int level;                 /* index in the run's table              */
    enum pt_phase phase;
    int profile;
    struct pt_drive d;
    double drive_db;
    double table_est_dbm;      /* label of the provisional drive table
                                * of the first keyed tests, an estimate
                                * that was found 6 to 8 dB low later.
                                * Not an output measurement.            */
    bool repeat;               /* repeats the last step of the run before */
    int bursts;
    double rate;
    int size;
    int power_bursts;
    int power_size;
    int power_frames;          /* frames per long burst                 */
    double pause_s;
    double burst_ms;           /* estimate of one short burst           */
    double power_ms;           /* estimate of one long burst            */
    double est_pdc_w;          /* extra battery power in a burst, from
                                * a bench measurement (GMSK)            */
};

struct pt_schedule {
    int nruns;
    struct pt_run runs[PT_MAX_RUNS];
    int nsteps;
    struct pt_step steps[PT_MAX_STEPS + 16];
    double est_total_s;
    double est_pa_airtime_s;
    double est_energy_j;       /* extra energy of the PA bursts         */
    double max_step_duty;      /* airtime / (step time + pause)         */
};

/* Airtime of one burst in ms for MSDU bytes on a profile; the engine
 * gives fart_phy, the tests a formula. */
typedef double (*pt_airtime_fn)(int profile, int msdu_bytes);

void pt_params_default(struct pt_params *p);
double pt_drive_db(const struct pt_drive *d);
/* Output estimate: drive + 42.5 dBm, soft limit at the saturated
 * power. */
double pt_est_out_dbm(double drive_db, double pa_gain_db);
/* Extra battery power of a GMSK burst with the PA at that drive,
 * interpolated from a bench measurement of a LinHT Rev C. */
double pt_est_pdc_w(double drive_db);
int pt_parse_steps(const char *s, struct pt_drive *out, int max);

/* Build the schedule. Returns 0, or -1 with the reason. */
int pt_schedule_build(const struct pt_params *p, pt_airtime_fn air,
                      struct pt_schedule *s, char *err, size_t errlen);
/* The schedule as one JSON document (for the receiver script). */
int pt_schedule_json(const struct pt_params *p, const struct pt_schedule *s,
                     char *buf, size_t len);

/* ---- fartd configuration of one run */
/* Set key = value in [section] of an ini text (in place, buf of len). */
int pt_ini_set(char *buf, size_t len, const char *section, const char *key,
               const char *value);
/* Get the value of key in [section]; "" if absent. */
void pt_ini_get(const char *text, const char *section, const char *key,
                char *out, size_t len);
/* fartd.ini of run r from the base file. */
int pt_run_ini(const struct pt_params *p, const struct pt_run *r,
               const char *base,
               const char *helper, const char *ctl_socket, char *out,
               size_t len, char *err, size_t errlen);

/* ---- telemetry and abort rules */
struct pt_tele {
    double t;                  /* monotonic seconds                     */
    bool chg_ok;               /* charger daemon answered               */
    double vbat, ibat, tdie;   /* NAN = unknown; ibat < 0 = discharging */
    bool usb;
    char state[24];
    char faults[96];
    double cpu_c;              /* NAN = unknown                         */
    int pa_line;               /* 0 low, 1 high, -1 unknown             */
};

struct pt_watch {
    enum pt_mode mode;
    double cpu_start;          /* NAN until the first reading           */
    double last_chg_t;         /* time of the last good charger reading */
    double vbat_idle;          /* last reading with the PA off, NAN     */
    bool pa_window;            /* a PA level is selected                */
    int pa_hi_idle;            /* consecutive high readings without one */
    double t_start;
    double t_limit;            /* stop at this time                     */
};

enum pt_verdict { PT_V_OK, PT_V_WARN, PT_V_STOP };

void pt_watch_init(struct pt_watch *w, enum pt_mode mode, double t_start,
                   double planned_s, const struct pt_limits *lim);
/* Check one telemetry sample. in_burst: the sample was taken in a burst
 * (long burst on the ADC poll); then the sag is checked. */
enum pt_verdict pt_check(const struct pt_limits *lim, struct pt_watch *w,
                         const struct pt_tele *t, bool in_burst,
                         char *why, size_t len);
/* Start conditions (battery, USB, temperatures). */
enum pt_verdict pt_check_start(const struct pt_limits *lim,
                               const struct pt_tele *t, char *why,
                               size_t len);
/* A line of fartd or its helper: 0 nothing, 1 anomaly (log), 2 stop. */
int pt_classify_line(const char *line);

/* ---- engine */
struct pt_status {
    const char *state;         /* starting, running, done, stopped, failed */
    const char *phase;         /* sync, gap, gmsk, qam, id, safe        */
    int step, nsteps;
    const struct pt_step *cur; /* NULL outside a step                   */
    bool pa_selected;
    double elapsed_s, total_s;
    struct pt_tele tele;
    const char *reason;
};

struct pt_ops {
    void *u;
    double (*now)(void *u);
    /* Sleep until t or until a stop request; true = stop requested. */
    bool (*sleep_until)(void *u, double t);
    bool (*stop_requested)(void *u);
    int (*fartd_start)(void *u, int run, const char *ini, char *err,
                       size_t errlen);
    bool (*fartd_alive)(void *u);
    int (*fartd_stop)(void *u);
    /* One control command; reply text in rep. 0 = "ok" reply. */
    int (*ctl)(void *u, const char *cmd, char *rep, size_t len);
    /* Next line of fartd's output, 1 if one was there, 0 if none. */
    int (*fartd_line)(void *u, char *line, size_t len);
    int (*telemetry)(void *u, struct pt_tele *t);
    /* Drive the PA enable line low (fart-pa-safe). 0 = done. */
    int (*pa_safe)(void *u);
    void (*event)(void *u, const char *json);    /* one JSON object */
    void (*step_row)(void *u, const char *csv);  /* one CSV line   */
    void (*tele_row)(void *u, const char *csv);
    void (*status)(void *u, const struct pt_status *s);
};

struct pt_result {
    int rc;                    /* 0 done, 1 stopped by a rule or the user,
                                * 2 failed to start                     */
    char reason[160];
    int steps_done;
    bool pa_line_low_at_end;   /* read back after the safe exit         */
    bool safe_exit_done;
};

/* Run the test. Always ends with the safe exit (traffic off, level 0,
 * fartd stopped, PA line low, read back). */
void pt_run(const struct pt_params *p, const struct pt_schedule *s,
            const char *base_ini, const char *helper, const char *ctl_socket,
            const struct pt_ops *ops, struct pt_result *res);

/* CSV header of the step rows and the telemetry rows. */
extern const char pt_step_csv_header[];
extern const char pt_tele_csv_header[];

#endif
