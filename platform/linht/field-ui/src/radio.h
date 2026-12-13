/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Radio settings, link aid and key guard of the field UI: parsers of the
 * fartd answers, the settings file that fartd.ini includes, the band
 * check, the crystal offset ("tune" and the search), the pitch of the
 * aiming tone and the decision to drop a key event that came with a
 * burst. No I/O here, so the host tests can call everything.
 */
#ifndef FU_RADIO_H
#define FU_RADIO_H

#include <stdbool.h>
#include <stddef.h>

/* ---- TX power levels: the answer of "txpower" */
#define FU_LEVELS_MAX 12
struct fu_level {
    int index;
    char name[16];
    bool pa;
    bool allowed;
    double dbm;
    double drive_db;           /* mixer + DAC gain; NAN = not reported */
};

struct fu_levels {
    bool valid;
    int n;
    int cur;                   /* txpower.index, -1 = unknown */
    bool pa_allow;
    double pa_max_drive_db;    /* NAN = not reported */
    struct fu_level lv[FU_LEVELS_MAX];
};

/*
 * TX carrier (LO leakage) calibration of the current level, for the CAL
 * mark of STA, from status.txdc_state of fartd (the online calibration):
 * "track" FU_CAL_OK; "none", "boot", "converge" FU_CAL_STALE; "off"
 * FU_CAL_OFF; a fartd without the key (or another word) FU_CAL_UNKNOWN.
 */
enum fu_cal { FU_CAL_UNKNOWN, FU_CAL_OFF, FU_CAL_OK, FU_CAL_STALE };
enum fu_cal fu_cal_state(const char *txdc_state);

/* 0, or -1 for an error reply. */
int fu_levels_parse(struct fu_levels *l, const char *reply);
/* Why a level cannot be chosen ("PA not allowed", "drive limit",
 * "not calibrated"), or NULL. */
const char *fu_level_refusal(const struct fu_levels *l, int i);
/* The level after the current one that fartd allows, after the last one
 * the first: with pa_ok false the levels with the PA are skipped. The
 * index of the table, or -1 when no other level can be chosen. */
int fu_level_next(const struct fu_levels *l, bool pa_ok);

/* ---- PHY profiles: the answer of "profiles" */
#define FU_PROFILES_MAX 16
struct fu_profile {
    unsigned id;
    char name[24];
    double bw_hz;
    double rate;               /* PHY sample rate, S/s; NAN = not known */
};

/* Returns the count. */
int fu_profiles_parse(struct fu_profile *p, int max, const char *reply);
/* Bandwidth of profile id, from the list or the built-in table (the
 * profiles of this source tree), Hz. */
double fu_profile_bw(const struct fu_profile *p, int n, unsigned id);
/* PHY sample rate of profile id, from the list or the built-in table,
 * S/s. A profile of another rate needs other radio keys in fartd.ini
 * (radio_rate, block_len, the --rate of the helper). */
double fu_profile_rate(const struct fu_profile *p, int n, unsigned id);

/* ---- settings file of the SET screen (/etc/fart/radio.ini) */
#define FU_CTL_CMD_MAX 400
struct fu_radio {
    double center_hz;
    double corr_hz;
    unsigned profile;          /* 0 = not set */
    int txidx;                 /* [txpower] index of an older file, -1 =
                                * not set. Read, never written: fartd
                                * keeps the level chosen last itself */
    int pa_allow;              /* [txpower] pa_allow (PA lock of SET):
                                * 1 yes, 0 no, -1 = not set */
    char backend[16];          /* [radio] backend (SET, Backend), "" =
                                * not set: the one of fartd.ini */
    /* The radio keys of the sample rate of the profile, when it is not
     * the rate of fartd.ini (fu_radio_rate_keys()). */
    bool rate_set;
    unsigned radio_rate, block_len;
    char ctl_cmd[FU_CTL_CMD_MAX];
};

void fu_radio_init(struct fu_radio *r);
/* Read the keys of the file into r (missing keys keep their value). The
 * radio keys of the rate are not read: fu_radio_rate_keys() makes them
 * again from fartd.ini at each save. */
void fu_radio_ini_parse(struct fu_radio *r, const char *text);
/* The text of the file: only keys of fartd.ini. */
void fu_radio_ini_text(const struct fu_radio *r, char *buf, size_t len);

/*
 * "key = value" of [section] in the text of an ini file of fartd: the
 * comment rule of fartd ('#' or ';' at the line start or after a space),
 * the last value wins, include lines are not followed. False when the
 * key is not there.
 */
bool fu_ini_get(const char *text, const char *section, const char *key,
                char *out, size_t len);

/*
 * The radio keys for r->profile, from the text of fartd.ini (without its
 * include): the alsa backend runs the SX1255 at 125 kS/s for the 25 kHz
 * profiles (62.5 kS/s, decimated by 2) and at 250 kS/s for the 110 kHz ones,
 * with blocks of 1.024 ms (radio_rate, block_len and the --rate of the
 * helper in ctl_cmd), as the field test makes them
 * (field-test.py make_ini). When fartd.ini already has the rate of the
 * profile, or another backend, nothing is set (r->rate_set false), so
 * fartd.ini stays the only place of these keys. The backend is
 * r->backend, else the one of fartd.ini. rate is the PHY sample
 * rate of the profile (fu_profile_rate()). Returns 0, or -1 when the
 * keys are needed but ctl_cmd has no --rate.
 */
int fu_radio_rate_keys(struct fu_radio *r, double rate, const char *fartd_ini);

/*
 * Set "key = value" in [section] of an ini text of fartd: the first line
 * of the key there gets the new value, its comment stays. -1 when the
 * key is not in the section (nothing is added) or out is too small.
 */
int fu_ini_set(const char *text, const char *section, const char *key,
               const char *value, char *out, size_t len);

/*
 * An amateur radio callsign, upper case: a prefix of 1 to 3 letters and
 * digits with at least one letter, a digit, a suffix of 1 to 4 letters,
 * then optionally "-" and an SSID of 1 or 2 letters or digits
 * ("N5CALL", "N5CALL-C", "2N0CALL", "N0CALL-12").
 */
bool fu_callsign_ok(const char *s);

/* ---- link mode configuration (/etc/fart/link.conf) */
struct fu_linkconf {
    bool ui_link;              /* the field UI starts the link mode with
                                * the link (key ui_link) */
    bool charge;               /* charge during the link (key charge) */
};
void fu_linkconf_init(struct fu_linkconf *c);
void fu_linkconf_parse(struct fu_linkconf *c, const char *text);
/*
 * Set "key = value" in a "key = value" file: the first line of the key
 * gets the new value (its comment stays), or a line is added at the end.
 * Returns 0, or -1 when out is too small.
 */
int fu_conf_set(const char *text, const char *key, const char *value,
                char *out, size_t len);

/* The whole signal (centre +- bw/2) is inside lo .. hi. */
bool fu_band_ok(double center_hz, double bw_hz, double lo_hz, double hi_hz);

/* ---- crystal offset */
/* The correction that puts this unit on the frequency of the peer: the
 * peer is cfo_hz above our receiver (fartd neighbour cfo_hz), so our LO
 * (and our transmitter) goes up by that much. */
double fu_tune_corr(double corr_hz, double cfo_hz);
/* Only one unit of a link tunes: the one with the higher MAC address. */
bool fu_tune_here(unsigned own_addr, unsigned peer_addr);

/* Mean CFO of the last frames of one neighbour (a new frame = rx_frames
 * changed). */
#define FU_CFO_N 8
struct fu_cfo_avg {
    unsigned addr;
    long long last_frames;
    int n, pos;
    double v[FU_CFO_N];
};
void fu_cfo_reset(struct fu_cfo_avg *c, unsigned addr);
/* Add the value of a poll; counts only when rx_frames changed. */
void fu_cfo_add(struct fu_cfo_avg *c, long long rx_frames, double cfo_hz);
double fu_cfo_mean(const struct fu_cfo_avg *c);   /* NAN without frames */

/*
 * Search for the peer when nothing is heard: the correction steps through
 * base + offsets[i], dwell_s each, until a frame of the peer comes.
 */
#define FU_SEARCH_MAX 16
struct fu_search {
    bool on;
    bool found;
    int n, i;
    double off[FU_SEARCH_MAX];
    double base_corr;
    double dwell_s;
    double t_step;             /* start of the current step */
    long long frames0;         /* rx_frames of the peer at the step start */
    int rounds;
};

/* "0, 2000, -2000, 4000, -4000" -> offsets in Hz. Returns the count, or
 * -1 for a bad list. */
int fu_search_offsets(double *off, int max, const char *text);
/* The offsets for the row of SET in at most len - 1 characters: the list
 * in kHz ("0,2,-2,4,-4kHz"), or when it is too long the count and the
 * largest offset ("8x up to 10kHz"). */
void fu_search_text(const char *text, char *buf, size_t len);
void fu_search_start(struct fu_search *s, const double *off, int n,
                     double base_corr, double dwell_s, double now,
                     long long frames);
/* Call after each poll: heard = rx_frames of the peer now (-1 = not in
 * the table). Returns true when the correction must change to *corr (a
 * new step). s->found is set when the peer was heard: the search ends
 * at that correction. */
bool fu_search_tick(struct fu_search *s, double now, long long frames,
                    double *corr);
double fu_search_corr(const struct fu_search *s);

/* ---- aiming tone */
/* Pitch in Hz for RSSI in dBFS (-110 .. -10) or SNR in dB (0 .. 40):
 * 300 Hz at the low end, 2400 Hz at the high end, on a log scale, so a
 * step of 1 dB is always the same musical step. */
double fu_tone_pitch(double value, bool snr);

/* ---- speaker level */
/*
 * Every sound of the UI and of the field test (field-test.py has the same
 * numbers, platform/linht/tests/test_field_test.py compares them) plays
 * with the speaker path at a fixed level and its samples scaled by the
 * volume of SET: the peak is FU_SOUND_PEAK of full scale at 100 % and
 * goes down in proportion to the volume, so 50 % is 6 dB below 100 %.
 * At 0 % nothing plays at all, the player is not even started.
 */
#define FU_SPEAKER_DRIVER 1        /* 'Speaker Driver' gain step, 0 .. 3 */
#define FU_SPEAKER_ANALOG 127      /* 'Speaker Analog', 127 = 0 dB */
#define FU_SOUND_PEAK 0.6          /* sample peak at 100 %, of full scale */
/* The sample peak (0 .. FU_SOUND_PEAK) for a volume in % (clamped). */
double fu_sound_amp(int volume);
/* The amixer batch (amixer -s) that sets the whole speaker path of the
 * tlv320aic31xx: the left DAC gets the left data at 0 dB, the left DAC
 * goes to the speaker output, the speaker is on with its driver step and
 * analog level. */
void fu_speaker_path_cmds(char *buf, size_t len);

/* ---- key guard: ghost key presses caused by the RF of a burst */
/*
 * Drop a key event at monotonic time ev_t (s)? The answer of "tx" came at
 * q_t (s): active, the ms since the start and the end of the last burst
 * (-1 = none). An event from shortly before the start (5 ms) to guard_ms
 * after the end is dropped; while a burst is on air every event since its
 * start is.
 */
bool fu_guard_drop(double ev_t, double q_t, bool active, double since_start_ms,
                   double since_end_ms, double guard_ms);

/* ---- UI settings file (/var/lib/fart-field/ui.conf) */
/* volume of a new ui.conf */
#define FU_VOLUME_DEFAULT 60

/* The choices of the backlight time, minutes (0 = never off). */
#define FU_BL_CHOICES 6
extern const int fu_bl_minutes[FU_BL_CHOICES];

struct fu_uiconf {
    int volume;                /* 0 .. 100 % */
    int backlight_min;         /* backlight off after this many minutes
                                * without a key, 0 = never
                                * (fu_bl_minutes) */
    bool tone_snr;             /* pitch from SNR, else from RSSI */
    char offsets[96];          /* search offsets, Hz */
    double dwell_s;            /* search: time per offset */
    int aim_hello_ms;          /* HELLO interval while aiming */
    unsigned peer;             /* link peer (MAC address), 0 = none */
    int link_hello_ms;         /* HELLO interval while the link searches */
};
void fu_uiconf_init(struct fu_uiconf *c);
void fu_uiconf_parse(struct fu_uiconf *c, const char *text);
void fu_uiconf_text(const struct fu_uiconf *c, char *buf, size_t len);

#endif
