/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "radio.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* "key=value" fields of one line. Returns true with the value. */
static bool field(const char *line, const char *key, char *out, size_t len)
{
    size_t k = strlen(key);

    for (const char *p = line; (p = strstr(p, key)); p += k) {
        if ((p == line || p[-1] == ' ') && p[k] == '=') {
            size_t n = strcspn(p + k + 1, " \n");
            snprintf(out, len, "%.*s", (int)n, p + k + 1);
            return true;
        }
    }
    return false;
}

static double fnum(const char *line, const char *key, double def)
{
    char b[32];
    char *end;
    double v;

    if (!field(line, key, b, sizeof(b)))
        return def;
    v = strtod(b, &end);
    return end == b ? def : v;
}

int fu_levels_parse(struct fu_levels *l, const char *reply)
{
    const char *p = reply;

    memset(l, 0, sizeof(*l));
    l->cur = -1;
    l->pa_max_drive_db = NAN;
    if (strncmp(reply, "ok\n", 3))
        return -1;
    for (p += 3; *p; ) {
        char line[256];
        size_t n = strcspn(p, "\n");

        snprintf(line, sizeof(line), "%.*s", (int)(n < 255 ? n : 255), p);
        p += n + (p[n] == '\n');
        if (!strncmp(line, "txpower.index=", 14))
            l->cur = atoi(line + 14);
        else if (!strncmp(line, "txpower.pa_allow=", 17))
            l->pa_allow = atoi(line + 17) != 0;
        else if (!strncmp(line, "txpower.pa_max_drive_db=", 24))
            l->pa_max_drive_db = strtod(line + 24, NULL);
        else if (!strncmp(line, "level ", 6) && l->n < FU_LEVELS_MAX) {
            struct fu_level *v = &l->lv[l->n++];

            v->index = (int)fnum(line, "index", l->n - 1);
            if (!field(line, "name", v->name, sizeof(v->name)))
                snprintf(v->name, sizeof(v->name), "#%d", v->index);
            v->pa = fnum(line, "pa", 0) != 0;
            v->allowed = fnum(line, "allowed", 0) != 0;
            v->dbm = fnum(line, "dbm", NAN);
            v->drive_db = fnum(line, "drive_db", NAN);
        }
    }
    l->valid = true;
    return 0;
}

const char *fu_level_refusal(const struct fu_levels *l, int i)
{
    const struct fu_level *v;

    if (i < 0 || i >= l->n)
        return "no such level";
    v = &l->lv[i];
    if (v->allowed)
        return NULL;
    if (!v->pa)
        return "refused";
    if (!l->pa_allow)
        return "PA not allowed";
    if (!isnan(v->drive_db) && !isnan(l->pa_max_drive_db) &&
        v->drive_db > l->pa_max_drive_db + 1e-6)
        return "drive limit";
    return "not calibrated";
}

int fu_level_next(const struct fu_levels *l, bool pa_ok)
{
    int cur = l->cur < 0 ? -1 : l->cur;

    for (int k = 1; k <= l->n; k++) {
        int i = (cur + k + l->n) % l->n;

        if (i != cur && l->lv[i].allowed && (pa_ok || !l->lv[i].pa))
            return i;
    }
    return -1;
}

enum fu_cal fu_cal_state(const char *s)
{
    if (!strcmp(s, "track"))
        return FU_CAL_OK;
    if (!strcmp(s, "none") || !strcmp(s, "boot") || !strcmp(s, "converge"))
        return FU_CAL_STALE;
    if (!strcmp(s, "off"))
        return FU_CAL_OFF;
    return FU_CAL_UNKNOWN;
}

int fu_profiles_parse(struct fu_profile *p, int max, const char *reply)
{
    int n = 0;

    if (strncmp(reply, "ok\n", 3))
        return 0;
    for (const char *s = reply + 3; *s && n < max; ) {
        char line[256];
        size_t len = strcspn(s, "\n");

        snprintf(line, sizeof(line), "%.*s", (int)(len < 255 ? len : 255), s);
        s += len + (s[len] == '\n');
        if (strncmp(line, "profile ", 8))
            continue;
        p[n].id = (unsigned)fnum(line, "id", 0);
        if (!field(line, "name", p[n].name, sizeof(p[n].name)))
            p[n].name[0] = '\0';
        p[n].bw_hz = fnum(line, "occupied_bw_hz", NAN);
        p[n].rate = fnum(line, "sample_rate", NAN);
        if (p[n].id)
            n++;
    }
    return n;
}

double fu_profile_bw(const struct fu_profile *p, int n, unsigned id)
{
    for (int i = 0; i < n; i++)
        if (p[i].id == id && isfinite(p[i].bw_hz))
            return p[i].bw_hz;
    /* the table of src/phy/fe/profiles.c */
    return id == 1 ? 21484.0
         : fu_profile_rate(NULL, 0, id) == 62500.0 ? 22330.0 : 110290.0;
}

double fu_profile_rate(const struct fu_profile *p, int n, unsigned id)
{
    for (int i = 0; i < n; i++)
        if (p[i].id == id && isfinite(p[i].rate) && p[i].rate > 0)
            return p[i].rate;
    /* the table of src/phy/fe/profiles.c */
    return id >= 1 && id <= 6 ? 62500.0 : 250000.0;
}

void fu_radio_init(struct fu_radio *r)
{
    memset(r, 0, sizeof(*r));
    r->txidx = -1;
    r->pa_allow = -1;
}

void fu_radio_ini_parse(struct fu_radio *r, const char *text)
{
    char sec[32] = "";

    while (*text) {
        char line[256], key[48], val[64];
        size_t n = strcspn(text, "\n");

        snprintf(line, sizeof(line), "%.*s", (int)(n < 255 ? n : 255), text);
        text += n + (text[n] == '\n');
        line[strcspn(line, "#;")] = '\0';
        if (sscanf(line, " [%31[^]]]", sec) == 1)
            continue;
        if (sscanf(line, " %47[a-z_] = %63s", key, val) != 2)
            continue;
        if (!strcmp(sec, "radio") && !strcmp(key, "center_hz"))
            r->center_hz = strtod(val, NULL);
        else if (!strcmp(sec, "radio") && !strcmp(key, "freq_corr_hz"))
            r->corr_hz = strtod(val, NULL);
        else if (!strcmp(sec, "phy") && !strcmp(key, "profile"))
            r->profile = (unsigned)strtoul(val, NULL, 10);
        else if (!strcmp(sec, "txpower") && !strcmp(key, "index"))
            r->txidx = atoi(val);
        else if (!strcmp(sec, "txpower") && !strcmp(key, "pa_allow"))
            r->pa_allow = !strcmp(val, "yes");
        else if (!strcmp(sec, "radio") && !strcmp(key, "backend"))
            snprintf(r->backend, sizeof(r->backend), "%.15s", val);
    }
}

void fu_radio_ini_text(const struct fu_radio *r, char *buf, size_t len)
{
    size_t o = 0;

#define ADD(...) do { if (o < len) \
        o += (size_t)snprintf(buf + o, len - o, __VA_ARGS__); } while (0)
    ADD("# Radio settings of the field UI (fart-field-ui, SET screen).\n"
        "# /etc/fart/fartd.ini loads this file with \"include\" at its end:\n"
        "# the values here replace the ones of fartd.ini. Delete the file\n"
        "# to go back to fartd.ini.\n"
        "[radio]\ncenter_hz = %.0f\nfreq_corr_hz = %.0f\n",
        r->center_hz, r->corr_hz);
    if (r->backend[0])
        ADD("backend = %s\n", r->backend);
    if (r->rate_set) {
        ADD("# The sample rate of the profile is not the one of fartd.ini:\n"
            "# the radio keys of that rate, made from fartd.ini by the UI.\n"
            "radio_rate = %u\nblock_len = %u\nctl_cmd = %s\n",
            r->radio_rate, r->block_len, r->ctl_cmd);
    }
    if (r->profile)
        ADD("[phy]\nprofile = %u\n", r->profile);
    /* no TX level: fartd keeps the level chosen last ([txpower] index =
     * last); an index here would replace it */
    if (r->pa_allow >= 0)
        ADD("[txpower]\n");
    if (r->pa_allow >= 0)
        ADD("pa_allow = %s\n", r->pa_allow ? "yes" : "no");
#undef ADD
}

/* One line of an ini text without its comment and the spaces around. */
static const char *ini_line(const char *text, char *line, size_t len)
{
    size_t n = strcspn(text, "\n");
    char *s, *e;

    snprintf(line, len, "%.*s", (int)(n < len - 1 ? n : len - 1), text);
    for (s = line; *s; s++)
        if ((*s == '#' || *s == ';') && (s == line || s[-1] == ' ' ||
                                          s[-1] == '\t')) {
            *s = '\0';
            break;
        }
    e = line + strlen(line);
    while (e > line && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r'))
        *--e = '\0';
    return text + n + (text[n] == '\n');
}

bool fu_ini_get(const char *text, const char *section, const char *key,
                char *out, size_t len)
{
    char sec[32] = "", line[600];
    bool found = false;

    while (*text) {
        char *s, *eq, *k, *v;

        text = ini_line(text, line, sizeof(line));
        for (s = line; *s == ' ' || *s == '\t'; s++)
            ;
        if (*s == '[') {
            char *e = strchr(s, ']');
            if (e)
                snprintf(sec, sizeof(sec), "%.*s", (int)(e - s - 1), s + 1);
            continue;
        }
        if (!(eq = strchr(s, '=')))
            continue;
        *eq = '\0';
        k = s;
        for (char *e = eq; e > k && (e[-1] == ' ' || e[-1] == '\t'); )
            *--e = '\0';
        for (v = eq + 1; *v == ' ' || *v == '\t'; v++)
            ;
        if (!strcmp(sec, section) && !strcmp(k, key)) {
            snprintf(out, len, "%s", v);
            found = true;
        }
    }
    return found;
}

int fu_radio_rate_keys(struct fu_radio *r, double rate, const char *ini)
{
    char backend[32] = "", base[16] = "", cmd[FU_CTL_CMD_MAX] = "";
    unsigned want = rate > 250000 ? 500000 : rate > 125000 ? 250000 : 125000;
    unsigned have;
    char *p;

    r->rate_set = false;
    /* the backends with the SX1255: alsa and the two of the LinHT */
    if (r->backend[0])
        snprintf(backend, sizeof(backend), "%s", r->backend);
    if ((r->backend[0] || fu_ini_get(ini, "radio", "backend", backend, sizeof(backend))) &&
        strcmp(backend, "alsa") && strcmp(backend, "linht-hwd") &&
        strcmp(backend, "linht-m33"))
        return 0;
    have = fu_ini_get(ini, "radio", "radio_rate", base, sizeof(base))
           ? (unsigned)strtoul(base, NULL, 10) : 125000;
    if (have == want)
        return 0;
    fu_ini_get(ini, "radio", "ctl_cmd", cmd, sizeof(cmd));
    r->radio_rate = want;
    r->block_len = want > 125000 ? 256 : 64;
    p = strstr(cmd, "--rate ");
    if (!cmd[0]) {
        r->ctl_cmd[0] = '\0';     /* no helper: only the rate keys */
    } else if (!p) {
        return -1;
    } else {
        char *q = p + 7, *e;

        while (*q == ' ')
            q++;
        e = q + strspn(q, "0123456789");
        snprintf(r->ctl_cmd, sizeof(r->ctl_cmd), "%.*s%u%s",
                 (int)(q - cmd), cmd, want / 1000, e);
    }
    r->rate_set = true;
    return 0;
}

int fu_ini_set(const char *text, const char *section, const char *key,
               const char *value, char *out, size_t len)
{
    char sec[32] = "";
    size_t o = 0, klen = strlen(key);
    bool done = false;

    while (*text) {
        size_t n = strcspn(text, "\n");
        const char *s = text, *c = NULL;
        int w;

        while (s < text + n && (*s == ' ' || *s == '\t'))
            s++;
        if (*s == '[') {
            const char *e = memchr(s, ']', n - (size_t)(s - text));
            if (e)
                snprintf(sec, sizeof(sec), "%.*s", (int)(e - s - 1), s + 1);
        }
        if (!done && !strcmp(sec, section) && !strncmp(s, key, klen) &&
            (s[klen] == ' ' || s[klen] == '=' || s[klen] == '\t')) {
            /* the comment of the line: '#' or ';' after a space */
            for (const char *q = s; q < text + n; q++)
                if ((*q == '#' || *q == ';') && (q[-1] == ' ' || q[-1] == '\t')) {
                    c = q;
                    break;
                }
            if (c) {
                int pad = (int)(c - s) - (int)(klen + 3 + strlen(value));
                w = snprintf(out + o, len - o, "%s = %s%*s%.*s\n", key, value,
                             pad > 1 ? pad : 1, "", (int)(n - (size_t)(c - text)),
                             c);
            } else {
                w = snprintf(out + o, len - o, "%s = %s\n", key, value);
            }
            done = true;
        } else {
            w = snprintf(out + o, len - o, "%.*s\n", (int)n, text);
        }
        if (w < 0 || (size_t)w >= len - o)
            return -1;
        o += (size_t)w;
        text += n + (text[n] == '\n');
    }
    return done ? 0 : -1;
}

bool fu_callsign_ok(const char *s)
{
    const char *dash = strchr(s, '-');
    size_t n = dash ? (size_t)(dash - s) : strlen(s);
    int last_digit = -1, letters_pre = 0;

    if (n < 3 || n > 7)
        return false;
    for (size_t i = 0; i < n; i++) {
        if (s[i] >= '0' && s[i] <= '9')
            last_digit = (int)i;
        else if (!(s[i] >= 'A' && s[i] <= 'Z'))
            return false;
    }
    /* prefix: 1 to 3 before the last digit, with a letter; suffix: 1 to
     * 4 letters after it */
    if (last_digit < 1 || last_digit > 3 || n - (size_t)last_digit - 1 < 1 ||
        n - (size_t)last_digit - 1 > 4)
        return false;
    for (int i = 0; i < last_digit; i++)
        letters_pre += s[i] >= 'A' && s[i] <= 'Z';
    if (!letters_pre)
        return false;
    if (dash) {
        size_t m = strlen(dash + 1);

        if (m < 1 || m > 2)
            return false;
        for (size_t i = 1; i <= m; i++)
            if (!((dash[i] >= 'A' && dash[i] <= 'Z') ||
                  (dash[i] >= '0' && dash[i] <= '9')))
                return false;
    }
    return true;
}

static bool yes_word(const char *v)
{
    return !strcmp(v, "yes") || !strcmp(v, "on") || !strcmp(v, "1") ||
           !strcmp(v, "true");
}

void fu_linkconf_init(struct fu_linkconf *c)
{
    c->ui_link = false;
    c->charge = false;
}

void fu_linkconf_parse(struct fu_linkconf *c, const char *text)
{
    while (*text) {
        char line[200], key[32], val[32];
        size_t n = strcspn(text, "\n");

        snprintf(line, sizeof(line), "%.*s", (int)(n < 199 ? n : 199), text);
        text += n + (text[n] == '\n');
        line[strcspn(line, "#")] = '\0';
        if (sscanf(line, " %31[a-z_0-9] = %31s", key, val) != 2)
            continue;
        if (!strcmp(key, "ui_link"))
            c->ui_link = yes_word(val);
        else if (!strcmp(key, "charge"))
            c->charge = yes_word(val);
    }
}

int fu_conf_set(const char *text, const char *key, const char *value,
                char *out, size_t len)
{
    size_t o = 0, klen = strlen(key);
    bool done = false;

    out[0] = '\0';
    while (*text) {
        size_t n = strcspn(text, "\n");
        const char *s = text;
        int w;

        while (*s == ' ' || *s == '\t')
            s++;
        if (!done && !strncmp(s, key, klen) &&
            (s[klen] == ' ' || s[klen] == '=' || s[klen] == '\t')) {
            const char *eq = memchr(s, '=', n - (size_t)(s - text));
            const char *c = memchr(text, '#', n);

            if (eq && (!c || c > eq)) {
                w = snprintf(out + o, len - o, "%s = %s%s%.*s\n", key, value,
                             c ? "   " : "", c ? (int)(n - (size_t)(c - text)) : 0,
                             c ? c : "");
                done = true;
                goto next;
            }
        }
        w = snprintf(out + o, len - o, "%.*s\n", (int)n, text);
next:
        if (w < 0 || (size_t)w >= len - o)
            return -1;
        o += (size_t)w;
        text += n + (text[n] == '\n');
    }
    if (!done) {
        int w = snprintf(out + o, len - o, "%s = %s\n", key, value);

        if (w < 0 || (size_t)w >= len - o)
            return -1;
    }
    return 0;
}

bool fu_band_ok(double center_hz, double bw_hz, double lo_hz, double hi_hz)
{
    return center_hz - bw_hz / 2 >= lo_hz - 1e-3 &&
           center_hz + bw_hz / 2 <= hi_hz + 1e-3;
}

double fu_tune_corr(double corr_hz, double cfo_hz)
{
    return round(corr_hz + cfo_hz);
}

bool fu_tune_here(unsigned own_addr, unsigned peer_addr)
{
    return own_addr > peer_addr;
}

void fu_cfo_reset(struct fu_cfo_avg *c, unsigned addr)
{
    memset(c, 0, sizeof(*c));
    c->addr = addr;
    c->last_frames = -1;
}

void fu_cfo_add(struct fu_cfo_avg *c, long long rx_frames, double cfo_hz)
{
    if (!isfinite(cfo_hz) || rx_frames == c->last_frames)
        return;
    c->last_frames = rx_frames;
    c->v[c->pos] = cfo_hz;
    c->pos = (c->pos + 1) % FU_CFO_N;
    if (c->n < FU_CFO_N)
        c->n++;
}

double fu_cfo_mean(const struct fu_cfo_avg *c)
{
    double s = 0;

    if (!c->n)
        return NAN;
    for (int i = 0; i < c->n; i++)
        s += c->v[i];
    return s / c->n;
}

void fu_search_text(const char *text, char *buf, size_t len)
{
    double off[FU_SEARCH_MAX], big = 0;
    int n = fu_search_offsets(off, FU_SEARCH_MAX, text);
    char b[256] = "";
    size_t k = 0;

    for (int i = 0; i < n; i++) {
        k += (size_t)snprintf(b + k, sizeof(b) - k, "%s%g", i ? "," : "",
                              off[i] / 1e3);
        if (fabs(off[i]) > big)
            big = fabs(off[i]);
    }
    if (n <= 0)
        snprintf(buf, len, "--");
    else if (k + 3 < len)
        snprintf(buf, len, "%skHz", b);
    else
        snprintf(buf, len, "%dx up to %gkHz", n, big / 1e3);
}

int fu_search_offsets(double *off, int max, const char *text)
{
    int n = 0;
    const char *p = text;

    while (*p) {
        char *end;
        double v;

        while (*p == ' ' || *p == ',' || *p == '\t')
            p++;
        if (!*p)
            break;
        v = strtod(p, &end);
        if (end == p || n >= max || fabs(v) > 50e3)
            return -1;
        off[n++] = v;
        p = end;
    }
    return n ? n : -1;
}

void fu_search_start(struct fu_search *s, const double *off, int n,
                     double base_corr, double dwell_s, double now,
                     long long frames)
{
    memset(s, 0, sizeof(*s));
    s->n = n > FU_SEARCH_MAX ? FU_SEARCH_MAX : n;
    memcpy(s->off, off, (size_t)s->n * sizeof(*off));
    s->base_corr = base_corr;
    s->dwell_s = dwell_s > 0.5 ? dwell_s : 0.5;
    s->t_step = now;
    s->frames0 = frames;
    s->on = s->n > 0;
}

double fu_search_corr(const struct fu_search *s)
{
    return s->base_corr + (s->n ? s->off[s->i] : 0.0);
}

bool fu_search_tick(struct fu_search *s, double now, long long frames,
                    double *corr)
{
    if (!s->on)
        return false;
    if (frames >= 0 && (s->frames0 < 0 || frames > s->frames0)) {
        /* a frame of the peer at this correction */
        s->found = true;
        s->on = false;
        return false;
    }
    if (now - s->t_step < s->dwell_s)
        return false;
    s->i = (s->i + 1) % s->n;
    if (s->i == 0)
        s->rounds++;
    s->t_step = now;
    s->frames0 = frames;
    *corr = fu_search_corr(s);
    return true;
}

double fu_tone_pitch(double value, bool snr)
{
    double lo = snr ? 0.0 : -110.0, hi = snr ? 40.0 : -10.0, t;

    if (!isfinite(value))
        return 0;
    t = (value - lo) / (hi - lo);
    if (t < 0)
        t = 0;
    if (t > 1)
        t = 1;
    return 300.0 * pow(2400.0 / 300.0, t);
}

double fu_sound_amp(int volume)
{
    if (volume <= 0)
        return 0;
    if (volume > 100)
        volume = 100;
    return FU_SOUND_PEAK * volume / 100.0;
}

void fu_speaker_path_cmds(char *buf, size_t len)
{
    snprintf(buf, len,
             "sset 'DAC Left Input' 'Left Data'\n"
             "sset 'DAC' 127\n"
             "sset 'Output Left From Left DAC' on\n"
             "sset 'Speaker' on\n"
             "sset 'Speaker Driver' %d on\n"
             "sset 'Speaker Analog' %d\n", FU_SPEAKER_DRIVER, FU_SPEAKER_ANALOG);
}

bool fu_guard_drop(double ev_t, double q_t, bool active, double since_start_ms,
                   double since_end_ms, double guard_ms)
{
    double start, end;

    if (since_start_ms < 0)
        return false;                      /* no burst yet */
    start = q_t - since_start_ms / 1e3 - 0.005;
    if (active)
        return ev_t >= start;
    if (since_end_ms < 0)
        return false;
    end = q_t - since_end_ms / 1e3;
    return ev_t >= start && ev_t <= end + guard_ms / 1e3;
}

const int fu_bl_minutes[FU_BL_CHOICES] = { 0, 1, 5, 10, 30, 60 };

void fu_uiconf_init(struct fu_uiconf *c)
{
    c->volume = FU_VOLUME_DEFAULT;
    c->backlight_min = 0;
    c->tone_snr = false;
    snprintf(c->offsets, sizeof(c->offsets), "0, 2000, -2000, 4000, -4000");
    c->dwell_s = 4.0;
    c->aim_hello_ms = 500;
    c->peer = 0;
    c->link_hello_ms = 2000;
}

void fu_uiconf_parse(struct fu_uiconf *c, const char *text)
{
    while (*text) {
        char line[200], key[32], val[100];
        size_t n = strcspn(text, "\n");

        snprintf(line, sizeof(line), "%.*s", (int)(n < 199 ? n : 199), text);
        text += n + (text[n] == '\n');
        line[strcspn(line, "#")] = '\0';
        if (sscanf(line, " %31[a-z_] = %99[^\n]", key, val) != 2)
            continue;
        for (char *e = val + strlen(val); e > val && e[-1] == ' '; )
            *--e = '\0';
        if (!strcmp(key, "volume")) {
            int v = atoi(val);
            c->volume = v < 0 ? 0 : v > 100 ? 100 : v;
        } else if (!strcmp(key, "backlight_off_min")) {
            int v = !strcmp(val, "never") ? 0 : atoi(val);

            for (int i = 0; i < FU_BL_CHOICES; i++)
                if (fu_bl_minutes[i] == v)
                    c->backlight_min = v;
        } else if (!strcmp(key, "tone")) {
            c->tone_snr = !strcmp(val, "snr");
        } else if (!strcmp(key, "search_offsets_hz")) {
            double off[FU_SEARCH_MAX];
            if (fu_search_offsets(off, FU_SEARCH_MAX, val) > 0)
                snprintf(c->offsets, sizeof(c->offsets), "%.95s", val);
        } else if (!strcmp(key, "search_dwell_s")) {
            double v = atof(val);
            if (v >= 0.5 && v <= 120)
                c->dwell_s = v;
        } else if (!strcmp(key, "aim_hello_ms")) {
            int v = atoi(val);
            if (v >= 200 && v <= 5000)
                c->aim_hello_ms = v;
        } else if (!strcmp(key, "peer")) {
            unsigned long v = strtoul(val, NULL, 0);
            c->peer = v < 0xffff ? (unsigned)v : 0;
        } else if (!strcmp(key, "link_hello_ms")) {
            int v = atoi(val);
            if (v >= 200 && v <= 10000)
                c->link_hello_ms = v;
        }
    }
}

void fu_uiconf_text(const struct fu_uiconf *c, char *buf, size_t len)
{
    snprintf(buf, len,
             "# Settings of fart-field-ui (written by the UI).\n"
             "volume = %d\n"
             "backlight_off_min = %d\n"
             "tone = %s\n"
             "search_offsets_hz = %s\n"
             "search_dwell_s = %.1f\n"
             "aim_hello_ms = %d\n"
             "peer = 0x%04x\n"
             "link_hello_ms = %d\n",
             c->volume, c->backlight_min, c->tone_snr ? "snr" : "rssi", c->offsets, c->dwell_s,
             c->aim_hello_ms, c->peer, c->link_hello_ms);
}
