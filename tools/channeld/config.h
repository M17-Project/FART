/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fart-channeld configuration: medium settings, per-station settings and
 * link rules. The same "key=value" parser serves the INI file, the
 * command line (-o, -L) and the control socket.
 */
#ifndef CH_CONFIG_H
#define CH_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fart/iq.h"

#define CH_NAME_MAX     32      /* incl. NUL, same as fart_chan_hello.name */
#define CH_PATH_MAX     108     /* sun_path */
#define CH_MAX_TAPS     16
#define CH_MAX_DELAY    65536u  /* samples */
#define CH_MAX_STATIONS 64u

enum ch_mode {
    CH_MODE_REALTIME = 0,
    CH_MODE_FREERUN  = 1,
};

/* Time-varying part of a link. Add new kinds at the end. */
enum ch_fading {
    CH_FADE_NONE = 0,
    CH_FADE_GE   = 1, /* Gilbert-Elliott two-state good/bad (outage) */
    /* Flat fading with the Doppler spectrum of a moving station (sum of
     * sinusoids, Jakes). The gain is one complex number per block and
     * the same in both directions of a link. */
    CH_FADE_RAYLEIGH = 2, /* no line of sight                          */
    CH_FADE_RICE     = 3, /* with a direct path, power ratio rice_k    */
};

/*
 * Parameters of one directed link src -> dst. The output of a link is
 *
 *   y[n] = g * f[n] * sum_t taps[t] * x[n - delay - t]
 *
 * x: TX samples of src after its CFO rotation; g = 10^(gain_db / 20);
 * f[n]: fading factor (1 for CH_FADE_NONE). With ntaps = 0 the FIR is a
 * single tap 1.0. gain_db = -INFINITY means "no path" (hidden terminal).
 */
struct ch_link_params {
    double gain_db;
    uint32_t delay;
    uint32_t ntaps;
    fart_cf32_t taps[CH_MAX_TAPS];
    enum ch_fading fading;
    double ge_good_ms;   /* mean time in good state            */
    double ge_bad_ms;    /* mean time in bad state             */
    double ge_bad_db;    /* extra gain in bad state, -INF: cut */
    double doppler_hz;   /* rayleigh, rice: largest Doppler shift     */
    double rice_k;       /* rice: direct over scattered power         */
    /* The gain moves by ramp_db, linearly in dB, from the medium time
     * ramp_start_ms over ramp_ms (a station that walks away).
     * ramp_ms 0 = no ramp. */
    double ramp_db, ramp_ms, ramp_start_ms;
};

/* Bits of ch_link_rule.set: which fields the rule sets. */
#define CH_LS_GAIN   0x01u
#define CH_LS_DELAY  0x02u
#define CH_LS_TAPS   0x04u
#define CH_LS_FADING 0x08u
#define CH_LS_GEGOOD 0x10u
#define CH_LS_GEBAD  0x20u
#define CH_LS_GEDB   0x40u
#define CH_LS_DOPPLER 0x80u
#define CH_LS_RICEK  0x100u
#define CH_LS_RAMPDB 0x200u
#define CH_LS_RAMPMS 0x400u
#define CH_LS_RAMPT0 0x800u

/* A link rule from the file or from a runtime command. "*" = any. */
struct ch_link_rule {
    char src[CH_NAME_MAX];
    char dst[CH_NAME_MAX];
    unsigned set;
    struct ch_link_params p;
    bool runtime;         /* from control socket: wins over file rules */
    uint64_t expire_block;/* runtime rule ends at this block, 0 = never */
};

/* Front end faults of a station (fart/frontend.h), in the order of
 * ch_fe_keys in config.c. */
enum ch_fe_key {
    CH_FE_LO_LEAK_I, CH_FE_LO_LEAK_Q,       /* TX LO leakage, full scale  */
    CH_FE_TX_IQ_GAIN_DB, CH_FE_TX_IQ_PHASE_DEG,
    CH_FE_RX_IQ_GAIN_DB, CH_FE_RX_IQ_PHASE_DEG,
    CH_FE_RX_DC_I, CH_FE_RX_DC_Q,           /* RX DC offset, full scale   */
    CH_FE_PHASE_NOISE_DBC,                  /* dBc/Hz at 10 kHz, 0 = none */
    CH_FE_KEYS
};

struct ch_station_params {
    double cfo_hz;       /* TX carrier offset of this station       */
    double noise_dbfs;   /* RX noise floor, NAN = medium default     */
    double fe[CH_FE_KEYS]; /* front end faults, 0 = none             */
    /* Impulsive noise in the receiver (a switching regulator, a battery
     * charger): Gaussian noise pulses of impulse_us at impulse_dbfs,
     * started by a Poisson process of impulse_rate_hz. Rate 0 = off. */
    double impulse_rate_hz;
    double impulse_us;
    double impulse_dbfs;
    /* A foreign transmitter heard by this receiver (not a FART station):
     * an unmodulated carrier at qrm_offset_hz from the centre, an FM
     * signal there (the carrier swept by seeded low-pass noise with an
     * RMS deviation of qrm_dev_hz, about 4 x qrm_dev_hz wide, like a
     * voice signal), or Gaussian noise over the whole band, at qrm_dbfs.
     * It is on for qrm_on_ms of every qrm_period_ms, with a seeded start
     * phase; qrm_on_ms 0 or not below the period = always on. qrm_dbfs
     * -inf = off. */
    double qrm_dbfs;
    double qrm_offset_hz;
    double qrm_on_ms;
    double qrm_period_ms;
    double qrm_dev_hz;
    int qrm_kind;          /* enum ch_qrm_kind */
};

enum ch_qrm_kind { CH_QRM_CARRIER, CH_QRM_FM, CH_QRM_NOISE };

#define CH_SS_CFO   0x01u
#define CH_SS_NOISE 0x02u
#define CH_SS_IMP_RATE 0x04u
#define CH_SS_IMP_US   0x08u
#define CH_SS_IMP_DB   0x10u
#define CH_SS_QRM_DB   0x20u
#define CH_SS_QRM_OFF  0x40u
#define CH_SS_QRM_ON   0x80u
#define CH_SS_QRM_PER  0x10000000u
#define CH_SS_QRM_KIND 0x20000000u
#define CH_SS_QRM_DEV  0x40000000u
#define CH_SS_FE(k) (0x100u << (k))  /* enum ch_fe_key */

struct ch_station_rule {
    char name[CH_NAME_MAX];
    unsigned set;
    struct ch_station_params p;
    bool runtime;
};

struct ch_config {
    /* [medium] */
    uint32_t sample_rate;
    uint32_t block_len;        /* 0 = derive from block_ms */
    double block_ms;           /* block length in ms when block_len = 0 */
    enum ch_mode mode;
    uint64_t seed;
    double noise_dbfs;         /* AWGN floor per complex sample, -INF off */
    char socket_path[CH_PATH_MAX];
    char control_path[CH_PATH_MAX]; /* "" = socket_path + ".ctl", "none" */
    unsigned socket_mode;      /* chmod of the sockets, 0 = keep umask   */
    unsigned max_stations;
    unsigned wait_stations;    /* start after N stations (both modes)    */
    double stats_interval_s;   /* 0 = off */
    unsigned slow_warn_ms;     /* log a station slower than this         */
    unsigned station_timeout_ms; /* drop a silent station, 0 = never     */
    unsigned resync_ms;        /* real-time: lag above this -> resync     */
    uint64_t stop_after_blocks;/* 0 = run forever */
    char tap_path[256];
    char tap_station[CH_NAME_MAX]; /* station name or "sum" */

    struct ch_link_rule *links;
    size_t nlinks, links_cap;
    struct ch_station_rule *stations;
    size_t nstations, stations_cap;
};

void ch_config_defaults(struct ch_config *c);
void ch_config_free(struct ch_config *c);

/* Load an INI file on top of the current values. On error writes a message
 * "file:line: ..." to err and returns -1. */
int ch_config_load(struct ch_config *c, const char *path, char *err,
                   size_t errlen);

/* Set one [medium] key. Returns 0 or -1 (message in err). */
int ch_config_set_medium(struct ch_config *c, const char *key,
                         const char *val, char *err, size_t errlen);

/* Finish: derive block_len, control_path; check ranges. */
int ch_config_finish(struct ch_config *c, char *err, size_t errlen);

/*
 * Parse "SRC -> DST" or "SRC <-> DST" (spaces optional). Writes the names
 * and sets *both for "<->". Returns the number of chars used or -1.
 */
int ch_parse_link_spec(const char *s, char *src, char *dst, bool *both);

/* Apply "key=value" to a link rule or a station rule (marks the field). */
int ch_link_rule_set(struct ch_link_rule *r, const char *key,
                     const char *val, char *err, size_t errlen);
int ch_station_rule_set(struct ch_station_rule *r, const char *key,
                        const char *val, char *err, size_t errlen);

/* Add rules. Returns the new rule or NULL (out of memory). */
struct ch_link_rule *ch_config_add_link(struct ch_config *c, const char *src,
                                        const char *dst, bool runtime);
struct ch_station_rule *ch_config_add_station(struct ch_config *c,
                                              const char *name, bool runtime);

/* Remove runtime rules (all, or those with this exact src/dst). */
void ch_config_drop_runtime(struct ch_config *c, const char *src,
                            const char *dst);

/* Effective parameters for a directed pair / a station. */
void ch_config_link(const struct ch_config *c, const char *src,
                    const char *dst, struct ch_link_params *out);
void ch_config_station(const struct ch_config *c, const char *name,
                       struct ch_station_params *out);

/* Value helpers (also used by the tests). */
int ch_parse_db(const char *s, double *out);       /* number or "none" */
int ch_parse_complex(const char *s, fart_cf32_t *out, const char **end);
int ch_parse_taps(const char *s, fart_cf32_t *taps, uint32_t *ntaps);

#endif /* CH_CONFIG_H */
