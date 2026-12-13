/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "fieldlog.h"
#include "json.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int fu_cpu_update(struct fu_cpu *c, const char *t)
{
    int n = 0;

    while (*t && n < FU_CPU_MAX) {
        unsigned long long v[8] = { 0 };
        int id;

        if (!strncmp(t, "cpu", 3) && t[3] >= '0' && t[3] <= '9' &&
            sscanf(t, "cpu%d %llu %llu %llu %llu %llu %llu %llu %llu", &id,
                   &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]) >= 5 &&
            id == n) {
            /* user nice system idle iowait irq softirq steal */
            unsigned long long idle = v[3] + v[4], total = 0, busy;

            for (int i = 0; i < 8; i++)
                total += v[i];
            busy = total - idle;
            if (n < c->n && total > c->total[n])
                c->load[n] = (double)(busy - c->busy[n]) /
                             (double)(total - c->total[n]);
            else
                c->load[n] = -1;
            c->busy[n] = busy;
            c->total[n] = total;
            n++;
        }
        t = strchr(t, '\n');
        if (!t)
            break;
        t++;
    }
    c->n = n;
    return n;
}

int fu_field_parse(struct fu_field *f, const char *json)
{
    const char *p = json;
    char s[160];

    memset(f, 0, sizeof(*f));
    while (*p == ' ' || *p == '\n' || *p == '\t' || *p == '\r')
        p++;
    if (*p != '{')
        return -1;
    f->has_vbat = fu_json_number(json, "battery.vbat_v", &f->vbat_v);
    f->has_ibat = fu_json_number(json, "battery.ibat_a", &f->ibat_a);
    f->has_soc = fu_json_number(json, "battery.soc_pct", &f->soc_pct);
    if (!fu_json_string(json, "battery.charging", f->charging,
                        sizeof(f->charging))) {
        bool b;
        if (fu_json_bool(json, "battery.charging", &b))
            snprintf(f->charging, sizeof(f->charging), "%s",
                     b ? "charging" : "not charging");
    }
    f->has_cpu_temp = fu_json_number(json, "cpu_temp_c", &f->cpu_temp_c) &&
                      isfinite(f->cpu_temp_c);
    f->has_gnss_fix = fu_json_bool(json, "gnss.fix", &f->gnss_fix);
    f->has_sats = fu_json_number(json, "gnss.sats", &f->sats);
    f->has_fartd_up = fu_json_bool(json, "fartd.up", &f->fartd_up);
    if (fu_json_string(json, "session", s, sizeof(s))) {
        const char *base = strrchr(s, '/');
        snprintf(f->session, sizeof(f->session), "%.127s", base ? base + 1 : s);
    }
    f->valid = true;
    return 0;
}

static const struct fu_prop *prop(const struct fu_prop *p, int n,
                                  const char *name)
{
    for (int i = 0; i < n; i++)
        if (!strcmp(p[i].name, name))
            return &p[i];
    return NULL;
}

int fu_field_charger_props(struct fu_field *f, const struct fu_prop *p, int n)
{
    const struct fu_prop *v;

    f->has_vbat = f->has_ibat = f->has_soc = false;
    f->bat_bus = false;
    f->bat_mode = FU_BAT_UNKNOWN;
    f->charging[0] = '\0';
    f->bat_state[0] = '\0';
    f->cap_wh = NAN;
    f->cap_reliable = -1;
    f->runtime_s = f->ttf_s = -1;
    if (n < 0 || !(v = prop(p, n, "BatteryVoltage")) || !isfinite(v->d))
        return -1;
    f->has_vbat = true;
    f->vbat_v = v->d;
    if ((v = prop(p, n, "BatteryCurrent")) && isfinite(v->d)) {
        f->has_ibat = true;
        f->ibat_a = v->d;
    }
    if ((v = prop(p, n, "StateOfChargePercent")) && isfinite(v->d) &&
        v->d >= 0) {
        f->has_soc = true;
        f->soc_pct = v->d;
    }
    if ((v = prop(p, n, "CapacityLearnedWh")) && isfinite(v->d) && v->d > 0)
        f->cap_wh = v->d;
    if ((v = prop(p, n, "CapacityReliable")))
        f->cap_reliable = v->d != 0;
    if ((v = prop(p, n, "RunTimeRemainingSec")) && v->d >= 0)
        f->runtime_s = v->d;
    if ((v = prop(p, n, "TimeToFullSec")) && v->d >= 0)
        f->ttf_s = v->d;
    if ((v = prop(p, n, "State")) && v->type == 's') {
        /* charging, full, full-hold, on-battery, quiet, charge-off,
         * fault, chip-error */
        const struct fu_prop *q = prop(p, n, "Quiet");

        snprintf(f->bat_state, sizeof(f->bat_state), "%.15s", v->s);

        snprintf(f->charging, sizeof(f->charging), "%s",
                 !strcmp(v->s, "charging") ? "charging" :
                 !strncmp(v->s, "full", 4) ? "full" : "discharging");
        f->bat_mode = !strcmp(v->s, "fault") || !strcmp(v->s, "chip-error")
                      ? FU_BAT_FAULT :
                      !strcmp(v->s, "charging") ? FU_BAT_CHARGING :
                      !strncmp(v->s, "full", 4) ? FU_BAT_FULL :
                      !strcmp(v->s, "quiet") || !strcmp(v->s, "charge-off") ||
                      (q && q->d != 0) ? FU_BAT_QUIET : FU_BAT_DISCHARGING;
    }
    f->bat_bus = true;
    f->valid = true;
    return 0;
}

int fu_field_gnss_props(struct fu_field *f, const struct fu_prop *p, int n)
{
    const struct fu_prop *v;

    f->has_gnss = f->has_gnss_fix = f->has_sats = f->has_cno = false;
    f->gnss_fixs[0] = '\0';
    f->gnss_sync[0] = f->gnss_clock[0] = '\0';
    if (n < 0 || !(v = prop(p, n, "Fix")) || v->type != 's')
        return -1;
    f->has_gnss = true;
    snprintf(f->gnss_fixs, sizeof(f->gnss_fixs), "%.7s", v->s);
    f->has_gnss_fix = true;
    f->gnss_fix = (v = prop(p, n, "Valid")) ? v->d != 0
                                            : strcmp(f->gnss_fixs, "none") != 0;
    if ((v = prop(p, n, "SatellitesUsed"))) {
        f->has_sats = true;
        f->sats = v->d;
    }
    if ((v = prop(p, n, "CnoBest")) && isfinite(v->d)) {
        f->has_cno = true;
        f->cno_best = v->d;
    }
    if ((v = prop(p, n, "LastTimeSync")) && v->type == 's')
        snprintf(f->gnss_sync, sizeof(f->gnss_sync), "%.23s", v->s);
    if ((v = prop(p, n, "SystemClockMode")) && v->type == 's')
        snprintf(f->gnss_clock, sizeof(f->gnss_clock), "%.7s", v->s);
    f->valid = true;
    return 0;
}

double fu_uptime_parse(const char *text)
{
    double s;

    return sscanf(text, "%lf", &s) == 1 && s >= 0 ? s : -1;
}

void fu_loadavg_parse(const char *text, double load[3])
{
    if (sscanf(text, "%lf %lf %lf", &load[0], &load[1], &load[2]) != 3)
        load[0] = load[1] = load[2] = -1;
}

void fu_fmt_uptime(char *buf, size_t len, double s)
{
    long m = (long)(s / 60);

    if (s < 0)
        snprintf(buf, len, "--");
    else if (m >= 24 * 60)
        snprintf(buf, len, "%ldd %02ld:%02ld", m / 1440, m / 60 % 24, m % 60);
    else
        snprintf(buf, len, "%02ld:%02ld", m / 60, m % 60);
}

void fu_fmt_dur(char *buf, size_t len, double s)
{
    long m = (long)(s / 60 + 0.5);

    if (s < 0 || isnan(s))
        snprintf(buf, len, "--");
    else if (s < 60)
        snprintf(buf, len, "%.0f s", s);
    else if (m < 60)
        snprintf(buf, len, "%ld min", m);
    else if (m < 48 * 60)
        snprintf(buf, len, "%ld:%02ld h", m / 60, m % 60);
    else
        snprintf(buf, len, "%ld d", m / 1440);
}

int fu_kv_value(const char *text, const char *key, char *out, size_t len)
{
    size_t k = strlen(key);

    for (const char *l = text; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1
                                                            : NULL)
        if (!strncmp(l, key, k) && l[k] == '=') {
            size_t n = strcspn(l + k + 1, "\n");

            snprintf(out, len, "%.*s", (int)n, l + k + 1);
            return 0;
        }
    return -1;
}

long long fu_utc_parse(const char *s)
{
    struct tm tm;
    char z = 0;

    memset(&tm, 0, sizeof(tm));
    if (sscanf(s, "%4d-%2d-%2dT%2d:%2d:%2d%c", &tm.tm_year, &tm.tm_mon,
               &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec, &z) != 7 ||
        z != 'Z')
        return 0;
    tm.tm_year -= 1900;
    tm.tm_mon -= 1;
    return (long long)timegm(&tm);
}

enum fu_clk fu_clock_source(const struct fu_field *f, long long now,
                            double *age_s)
{
    long long g = fu_utc_parse(f->gnss_sync);

    *age_s = NAN;
    if (now < FU_CLOCK_VALID_FROM)
        return FU_CLK_NONE;
    if (g > 0 && strcmp(f->gnss_clock, "off")) {
        *age_s = (double)(now - g);
        return FU_CLK_GNSS;
    }
    if (f->ntp_synced)
        return FU_CLK_NTP;
    if (f->rtc_set > 0) {
        *age_s = (double)(now - f->rtc_set);
        return FU_CLK_RTC;
    }
    return FU_CLK_NONE;
}

char fu_clock_letter(enum fu_clk c)
{
    return c == FU_CLK_GNSS ? 'G' : c == FU_CLK_NTP ? 'N' :
           c == FU_CLK_RTC ? 'R' : '-';
}

const char *fu_clock_name(enum fu_clk c)
{
    return c == FU_CLK_GNSS ? "GNSS" : c == FU_CLK_NTP ? "NTP" :
           c == FU_CLK_RTC ? "RTC" : "none";
}

int fu_field_read(struct fu_field *f, const char *path)
{
    char buf[4096];
    ssize_t n;
    int fd = open(path, O_RDONLY | O_CLOEXEC);

    if (fd < 0) {
        memset(f, 0, sizeof(*f));
        return -1;
    }
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        memset(f, 0, sizeof(*f));
        return -1;
    }
    buf[n] = '\0';
    return fu_field_parse(f, buf);
}

enum fu_temp_level fu_temp_level(const struct fu_field *f)
{
    if (!f->valid || !f->has_cpu_temp)
        return FU_TEMP_UNKNOWN;
    if (f->cpu_temp_c > FU_TEMP_HOT_C)
        return FU_TEMP_HOT;
    if (f->cpu_temp_c > FU_TEMP_WARN_C)
        return FU_TEMP_WARN;
    return FU_TEMP_NORMAL;
}

void fu_fmt_temp(char *buf, size_t len, const struct fu_field *f)
{
    if (fu_temp_level(f) == FU_TEMP_UNKNOWN)
        snprintf(buf, len, "--");
    else
        snprintf(buf, len, "%.0fC", f->cpu_temp_c);
}

static void ev_put(struct fu_event *e, const char *fmt, const char *a)
{
    int n = snprintf(e->buf + e->len, sizeof(e->buf) - e->len, fmt, a);
    if (n > 0)
        e->len = e->len + (size_t)n < sizeof(e->buf) ? e->len + (size_t)n
                                                     : sizeof(e->buf) - 1;
}

static void ev_key(struct fu_event *e, const char *key)
{
    e->buf[e->len] = '\0';
    ev_put(e, ",", "");
    fu_json_escape(e->buf, sizeof(e->buf) - 4, key);
    e->len = strlen(e->buf);
    ev_put(e, ":", "");
}

void fu_event_begin(struct fu_event *e, const char *src, const char *type,
                    time_t t, long ms)
{
    struct tm tm;
    char ts[64];

    gmtime_r(&t, &tm);
    snprintf(ts, sizeof(ts), "%04d-%02d-%02dT%02d:%02d:%02d.%03ldZ",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
             tm.tm_min, tm.tm_sec, ms % 1000);
    e->len = 0;
    e->buf[0] = '\0';
    ev_put(e, "{\"time\":\"%s\",\"src\":", ts);
    fu_json_escape(e->buf, sizeof(e->buf) - 4, src);
    e->len = strlen(e->buf);
    ev_put(e, ",\"type\":", "");
    fu_json_escape(e->buf, sizeof(e->buf) - 4, type);
    e->len = strlen(e->buf);
}

void fu_event_str(struct fu_event *e, const char *key, const char *val)
{
    ev_key(e, key);
    fu_json_escape(e->buf, sizeof(e->buf) - 4, val);
    e->len = strlen(e->buf);
}

void fu_event_num(struct fu_event *e, const char *key, double val, int prec)
{
    char v[48];

    ev_key(e, key);
    if (isfinite(val))
        snprintf(v, sizeof(v), "%.*f", prec, val);
    else
        snprintf(v, sizeof(v), "null");
    ev_put(e, "%s", v);
}

void fu_event_int(struct fu_event *e, const char *key, long long val)
{
    char v[32];

    ev_key(e, key);
    snprintf(v, sizeof(v), "%lld", val);
    ev_put(e, "%s", v);
}

void fu_event_bool(struct fu_event *e, const char *key, bool val)
{
    ev_key(e, key);
    ev_put(e, "%s", val ? "true" : "false");
}

void fu_event_end(struct fu_event *e)
{
    if (e->len + 3 > sizeof(e->buf))
        e->len = sizeof(e->buf) - 3;
    e->buf[e->len++] = '}';
    e->buf[e->len++] = '\n';
    e->buf[e->len] = '\0';
}

static int append(const char *path, const struct fu_event *e)
{
    int fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
    ssize_t n;

    if (fd < 0)
        return -1;
    n = write(fd, e->buf, e->len); /* one write: atomic with O_APPEND */
    if (n == (ssize_t)e->len)
        fdatasync(fd);
    close(fd);
    return n == (ssize_t)e->len ? 0 : -1;
}

int fu_event_write(const struct fu_event *e, const char *session_link,
                   const char *fallback_path, const char **where)
{
    char path[512];
    struct stat sb;

    if (session_link && stat(session_link, &sb) == 0 && S_ISDIR(sb.st_mode)) {
        snprintf(path, sizeof(path), "%s/events.jsonl", session_link);
        if (append(path, e) == 0) {
            if (where)
                *where = "session";
            return 0;
        }
    }
    if (where)
        *where = "fallback";
    if (!fallback_path)
        return -1;
    if (append(fallback_path, e) == 0)
        return 0;
    if (errno == ENOENT) {
        /* Create the parent directory once, then try again. */
        char dir[512];
        char *slash;
        snprintf(dir, sizeof(dir), "%s", fallback_path);
        slash = strrchr(dir, '/');
        if (slash && slash != dir) {
            *slash = '\0';
            mkdir(dir, 0755);
            return append(fallback_path, e);
        }
    }
    return -1;
}
