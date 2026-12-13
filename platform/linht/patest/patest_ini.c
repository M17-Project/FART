/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fartd configuration of one run of the PA test (see patest.h). */
#include "patest.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

/* Length of the line that starts at p, without the newline. */
static size_t line_len(const char *p)
{
    const char *e = strchr(p, '\n');

    return e ? (size_t)(e - p) : strlen(p);
}

/* "[name]" line: copy the name. */
static bool section_line(const char *p, size_t n, char *name, size_t len)
{
    size_t i = 0, k = 0;

    while (i < n && isspace((unsigned char)p[i]))
        i++;
    if (i >= n || p[i] != '[')
        return false;
    for (i++; i < n && p[i] != ']' && k + 1 < len; i++)
        name[k++] = p[i];
    name[k] = '\0';
    return i < n && p[i] == ']';
}

/* "key = ..." line (not a comment). */
static bool key_line(const char *p, size_t n, const char *key)
{
    size_t i = 0, kl = strlen(key);

    while (i < n && (p[i] == ' ' || p[i] == '\t'))
        i++;
    if (n - i < kl || strncmp(p + i, key, kl))
        return false;
    i += kl;
    while (i < n && (p[i] == ' ' || p[i] == '\t'))
        i++;
    return i < n && p[i] == '=';
}

/* Replace [at, at + n) with s. */
static int splice(char *buf, size_t len, size_t at, size_t n, const char *s)
{
    size_t total = strlen(buf), sl = strlen(s);

    if (total - n + sl + 1 > len)
        return -1;
    memmove(buf + at + sl, buf + at + n, total - at - n + 1);
    memcpy(buf + at, s, sl);
    return 0;
}

int pt_ini_set(char *buf, size_t len, const char *section, const char *key,
               const char *value)
{
    char sec[64] = "", line[600];
    size_t pos = 0, sec_end = (size_t)-1;
    bool in_sec = false;

    snprintf(line, sizeof(line), "%s = %s", key, value);
    while (buf[pos]) {
        size_t n = line_len(buf + pos);
        char name[64];

        if (section_line(buf + pos, n, name, sizeof(name))) {
            snprintf(sec, sizeof(sec), "%s", name);
            in_sec = !strcmp(sec, section);
            if (in_sec)
                sec_end = pos + n + (buf[pos + n] == '\n');
        } else if (in_sec && key_line(buf + pos, n, key)) {
            return splice(buf, len, pos, n, line);
        }
        pos += n + (buf[pos + n] == '\n');
    }
    if (sec_end != (size_t)-1) {
        char ins[610];

        snprintf(ins, sizeof(ins), "%s\n", line);
        return splice(buf, len, sec_end, 0, ins);
    }
    {
        char app[700];
        size_t total = strlen(buf);

        snprintf(app, sizeof(app), "%s[%s]\n%s\n",
                 total && buf[total - 1] != '\n' ? "\n" : "", section, line);
        return splice(buf, len, total, 0, app);
    }
}

void pt_ini_get(const char *text, const char *section, const char *key,
                char *out, size_t len)
{
    const char *p = text;
    bool in_sec = false;

    out[0] = '\0';
    while (*p) {
        size_t n = line_len(p);
        char name[64];

        if (section_line(p, n, name, sizeof(name))) {
            in_sec = !strcmp(name, section);
        } else if (in_sec && key_line(p, n, key)) {
            const char *v = memchr(p, '=', n) + 1;
            size_t k = (size_t)(p + n - v);
            const char *hash = memchr(v, '#', k);

            if (hash)
                k = (size_t)(hash - v);
            while (k && isspace((unsigned char)*v)) {
                v++;
                k--;
            }
            while (k && isspace((unsigned char)v[k - 1]))
                k--;
            snprintf(out, len, "%.*s", (int)k, v);
            return;
        }
        p += n + (p[n] == '\n');
    }
}

int pt_run_ini(const struct pt_params *p, const struct pt_run *r,
               const char *base,
               const char *helper, const char *ctl_socket, char *out,
               size_t len, char *err, size_t errlen)
{
    char v[600], lv[400];
    bool pa_run = false;
    /* the 25 kHz profiles (src/phy/fe/profiles.c) */
    int rate = r->profile <= 6 ? 125 : 250;
    size_t n = 0;
    int rc = 0;

    if (strlen(base) + 1 > len) {
        snprintf(err, errlen, "base configuration too long");
        return -1;
    }
    memcpy(out, base, strlen(base) + 1);
    lv[0] = '\0';
    for (int i = 0; i < r->nlevels; i++) {
        const struct pt_level *l = &r->lv[i];
        int pa = p->mode == PT_REAL ? l->pa : 0;   /* dry run: never */

        pa_run = pa_run || pa;
        if (pa)
            n += (size_t)snprintf(lv + n, sizeof(lv) - n, "%s%.0f:1:%.1f:%d:yes",
                                  i ? ", " : "", isnan(l->est_dbm) ? 20.0 :
                                  fmin(37.0, l->est_dbm), l->mix, l->dac);
        else
            n += (size_t)snprintf(lv + n, sizeof(lv) - n, "%sest:0:%.1f:%d:no",
                                  i ? ", " : "", l->mix, l->dac);
        if (n >= sizeof(lv)) {
            snprintf(err, errlen, "level table too long");
            return -1;
        }
    }
    snprintf(v, sizeof(v),
             "%s --freq %%f --rate %d --lna 48 --pga 24 --att1 31.5 --att2 "
             "31.5 --tx-allow --tx-min-hz %.0f --tx-max-hz %.0f --max-tx-ms "
             "1200 --rt-prio 60 --charger-quiet on%s", helper, rate,
             p->freq_hz - 60000, p->freq_hz + 60000,
             pa_run ? " --pa-allow" : "");
    rc |= pt_ini_set(out, len, "radio", "ctl_cmd", v);
    /* A test session: the radio is in use for the whole run, also
     * between the bursts (the helper keeps the charger quiet). */
    rc |= pt_ini_set(out, len, "radio", "active", "always");
    if (p->callsign[0])
        rc |= pt_ini_set(out, len, "station", "callsign", p->callsign);
    snprintf(v, sizeof(v), "%.0f", p->freq_hz);
    rc |= pt_ini_set(out, len, "radio", "center_hz", v);
    snprintf(v, sizeof(v), "%d", rate * 1000);
    rc |= pt_ini_set(out, len, "radio", "radio_rate", v);
    rc |= pt_ini_set(out, len, "radio", "att1_db", "31.5");
    rc |= pt_ini_set(out, len, "radio", "att2_db", "31.5");
    snprintf(v, sizeof(v), "%g", r->tl);
    rc |= pt_ini_set(out, len, "radio", "tx_level", v);
    rc |= pt_ini_set(out, len, "txpower", "levels", lv);
    rc |= pt_ini_set(out, len, "txpower", "index", "0");
    rc |= pt_ini_set(out, len, "txpower", "pa_allow", pa_run ? "yes" : "no");
    snprintf(v, sizeof(v), "%d", r->profile);
    rc |= pt_ini_set(out, len, "phy", "profile", v);
    rc |= pt_ini_set(out, len, "phy", "carrier_cancel", "no");
    /* Callsign in every frame; no HELLO, so that every burst on air is
     * one of the schedule. */
    rc |= pt_ini_set(out, len, "mac", "callsign_all", "yes");
    rc |= pt_ini_set(out, len, "mac", "hello", "no");
    rc |= pt_ini_set(out, len, "mac", "agg_max_frames", "1");
    rc |= pt_ini_set(out, len, "mac", "max_burst_ms", "1000");
    rc |= pt_ini_set(out, len, "mac", "duty_cycle_pct", "30");
    rc |= pt_ini_set(out, len, "mac", "duty_window_ms", "10000");
    rc |= pt_ini_set(out, len, "safety", "tx_enable", "yes");
    rc |= pt_ini_set(out, len, "safety", "tx_watchdog_ms", "1100");
    snprintf(v, sizeof(v), "%g", p->lim.cpu_max_c);
    rc |= pt_ini_set(out, len, "safety", "max_cpu_temp_c", v);
    rc |= pt_ini_set(out, len, "safety", "idle_tx_timeout_s", "0");
    rc |= pt_ini_set(out, len, "net", "tun", "no");
    rc |= pt_ini_set(out, len, "control", "socket", ctl_socket);
    rc |= pt_ini_set(out, len, "test", "traffic", "off");
    if (rc) {
        snprintf(err, errlen, "configuration too long");
        return -1;
    }
    return 0;
}
