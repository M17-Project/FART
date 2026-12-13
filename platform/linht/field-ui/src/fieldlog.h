/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Adapter to the field logger (fart-field-log.service):
 * - reads its status file (battery, CPU temperature, GNSS, session),
 *   written atomically;
 * - appends UI events as JSON lines to <session>/events.jsonl with one
 *   write() on an O_APPEND descriptor per line.
 */
#ifndef FU_FIELDLOG_H
#define FU_FIELDLOG_H

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

struct fu_field {
    bool valid;                /* status file read and parsed */
    double time_age_s;         /* not used by the parser, set by the reader */
    bool has_vbat, has_ibat, has_soc;
    double vbat_v, ibat_a, soc_pct;
    char charging[16];         /* "" = unknown */
    bool has_cpu_temp;         /* false: null or not in the file */
    double cpu_temp_c;
    bool has_gnss_fix, gnss_fix;
    bool has_sats;
    double sats;
    char session[128];         /* session directory name, "" = none */
    bool has_fartd_up, fartd_up;
    /* GNSS of linht-gnssd (Gnss1): has_gnss false = no service */
    bool has_gnss;
    char gnss_fixs[8];         /* "none", "2D", "3D" */
    bool has_cno;
    double cno_best;           /* dB-Hz */
    bool bat_bus;              /* the battery came from Charger1 */
    int bat_mode;              /* enum fu_bat_mode, from Charger1 */
    /* bytes through the radio interface since fartd made it (sysfs);
     * -1 = unknown */
    double net_rx, net_tx;
    /* the clock of the unit (fu_clock_source()): LastTimeSync and
     * SystemClockMode of Gnss1 ("" = none), the kernel says that NTP
     * keeps the clock (adjtimex), and when rtc1-hctosys set it at boot
     * (the time of its mark file, 0 = not this boot) */
    char gnss_sync[24];
    char gnss_clock[8];
    bool ntp_synced;
    long long rtc_set;
    /* the battery of Charger1 for the info page: State as it is, the
     * learned capacity (Wh, NAN = none) and whether it is reliable
     * (1, 0, -1 = not reported), the run time to the critical SoC and the
     * time to full (s, -1 = not on battery, not charging, unknown) */
    char bat_state[16];
    double cap_wh;
    int cap_reliable;
    double runtime_s, ttf_s;
    /* /proc/uptime and /proc/loadavg (-1 = unknown) */
    double uptime_s;
    double load[3];
};

/* The first number of /proc/uptime, -1 when there is none. */
double fu_uptime_parse(const char *text);
/* The three load averages of /proc/loadavg; -1 for each when there are
 * none. */
void fu_loadavg_parse(const char *text, double load[3]);
/* Uptime: "3d 04:12", "04:12" (hours and minutes), "--" when unknown. */
void fu_fmt_uptime(char *buf, size_t len, double s);
/* A duration: "45 s", "12 min", "3:05 h", "2 d", "--" when below 0. */
void fu_fmt_dur(char *buf, size_t len, double s);
/* The value of KEY in a "key=value" file text ("version" of
 * /opt/fart/VERSION). Returns 0, or -1 when the key is missing. */
int fu_kv_value(const char *text, const char *key, char *out, size_t len);

/*
 * Where the clock of the unit comes from, for the letter at the right of
 * the date on STA and the info page: GNSS when linht-gnssd stepped the
 * clock or wrote the RTC from a stable fix (LastTimeSync, with
 * system_clock not off), else NTP when the kernel says that an NTP client
 * keeps the clock (adjtimex: no STA_UNSYNC, maximum error below 16 s,
 * the test of timedatectl), else RTC when rtc1-hctosys set it at boot,
 * else none. A clock before FU_CLOCK_VALID_FROM was never set: none.
 * GNSS comes first because the older Rev B images run an ntpd that
 * reports a sync from the local clock alone.
 */
enum fu_clk { FU_CLK_NONE, FU_CLK_GNSS, FU_CLK_NTP, FU_CLK_RTC };
#define FU_CLOCK_VALID_FROM 1767225600LL   /* 2026-01-01T00:00:00Z */
/* The source at now (UTC seconds); *age_s: seconds since the source set
 * the clock, NAN when it is not known (NTP, none). */
enum fu_clk fu_clock_source(const struct fu_field *f, long long now,
                            double *age_s);
/* 'G', 'N', 'R' or '-'; "GNSS", "NTP", "RTC", "none". */
char fu_clock_letter(enum fu_clk c);
const char *fu_clock_name(enum fu_clk c);
/* "2026-11-21T08:56:01Z" -> UTC seconds, 0 when it is not such a text. */
long long fu_utc_parse(const char *s);

/* What the charger does (the colour of the battery in the header). */
enum fu_bat_mode {
    FU_BAT_UNKNOWN,
    FU_BAT_DISCHARGING,        /* on battery */
    FU_BAT_CHARGING,
    FU_BAT_FULL,               /* full, full-hold */
    FU_BAT_QUIET,              /* USB there, charging held off: a quiet
                                * lease (HIZ) or charging switched off */
    FU_BAT_FAULT,              /* fault, chip error */
};

/* One D-Bus property (a{sv} of GetAll): numbers and booleans in d,
 * strings in s. */
struct fu_prop {
    char name[32];
    char type;                 /* the D-Bus type letter */
    double d;
    char s[32];
};
#define FU_PROPS_MAX 80

/*
 * The battery from linht-chargerd (org.m17project.linht.Charger1:
 * BatteryVoltage, BatteryCurrent, StateOfChargePercent, State). n < 0:
 * the service is not there, the battery is unknown. Returns 0 or -1.
 */
int fu_field_charger_props(struct fu_field *f, const struct fu_prop *p, int n);
/*
 * GNSS from linht-gnssd (org.m17project.linht.Gnss1: Fix, Valid,
 * SatellitesUsed, CnoBest). n < 0: no service. Returns 0 or -1.
 */
int fu_field_gnss_props(struct fu_field *f, const struct fu_prop *p, int n);

/* CPU load per core from /proc/stat: the busy share since the last
 * call (0 .. 1), -1 before the second call. */
#define FU_CPU_MAX 8
struct fu_cpu {
    int n;                     /* cores */
    unsigned long long busy[FU_CPU_MAX], total[FU_CPU_MAX];
    double load[FU_CPU_MAX];
};
/* Feed the text of /proc/stat. Returns the core count. */
int fu_cpu_update(struct fu_cpu *c, const char *proc_stat);

/* Parse the status JSON text. Returns 0 on success, -1 if not JSON. */
int fu_field_parse(struct fu_field *f, const char *json);

/* Read and parse the status file. Returns 0 or -1 (f->valid = false). */
int fu_field_read(struct fu_field *f, const char *path);



/*
 * CPU temperature: warning above 75 C, hot above 85 C. The i.MX93 on the
 * LinHT throttles at 95 C and switches off at 100 C (kernel trip points).
 */
#define FU_TEMP_WARN_C 75.0
#define FU_TEMP_HOT_C 85.0

enum fu_temp_level {
    FU_TEMP_UNKNOWN,           /* no value */
    FU_TEMP_NORMAL,            /* up to 75 C */
    FU_TEMP_WARN,              /* above 75 C */
    FU_TEMP_HOT,               /* above 85 C */
};

enum fu_temp_level fu_temp_level(const struct fu_field *f);

/* "48C" (rounded to a whole degree), or "--" when there is no value. */
void fu_fmt_temp(char *buf, size_t len, const struct fu_field *f);

/* One event line under construction. */
struct fu_event {
    char buf[1024];
    size_t len;
};

/* Start a line: {"time":"...","src":"SRC","type":"TYPE" */
void fu_event_begin(struct fu_event *e, const char *src, const char *type,
                    time_t t, long ms);
void fu_event_str(struct fu_event *e, const char *key, const char *val);
void fu_event_num(struct fu_event *e, const char *key, double val, int prec);
void fu_event_int(struct fu_event *e, const char *key, long long val);
void fu_event_bool(struct fu_event *e, const char *key, bool val);
/* Close the object and add the newline. */
void fu_event_end(struct fu_event *e);

/*
 * Append the event to <session_link>/events.jsonl. If the session link
 * does not exist (the logger does not run), append to fallback_path.
 * Returns 0 on success, -1 on error. *where gets the file used.
 */
int fu_event_write(const struct fu_event *e, const char *session_link,
                   const char *fallback_path, const char **where);

#endif
