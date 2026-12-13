/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fart-channeld configuration parser. Simple INI, no dependencies. */
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "fart/chan_proto.h"

static void errf(char *err, size_t errlen, const char *fmt, ...)
{
    va_list ap;

    if (!err || !errlen)
        return;
    va_start(ap, fmt);
    vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

static char *trim(char *s)
{
    char *e;

    while (isspace((unsigned char)*s))
        s++;
    e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1]))
        *--e = '\0';
    return s;
}

static bool valid_name(const char *s)
{
    size_t n = strlen(s);

    if (n == 0 || n >= CH_NAME_MAX)
        return false;
    for (; *s; s++)
        if (!isgraph((unsigned char)*s) || *s == '=' || *s == '<' ||
            *s == '>' || *s == '[' || *s == ']')
            return false;
    return true;
}

static void default_link(struct ch_link_params *p)
{
    memset(p, 0, sizeof(*p));
    p->gain_db = 0.0;
    p->fading = CH_FADE_NONE;
    p->ge_good_ms = 5000.0;
    p->ge_bad_ms = 500.0;
    p->ge_bad_db = -INFINITY;
    p->doppler_hz = 2.0;
    p->rice_k = 3.0;
}

void ch_config_defaults(struct ch_config *c)
{
    memset(c, 0, sizeof(*c));
    c->sample_rate = 250000;
    c->block_len = 0;
    c->block_ms = 2.0;
    c->mode = CH_MODE_REALTIME;
    c->seed = 1;
    c->noise_dbfs = -60.0;
    snprintf(c->socket_path, sizeof(c->socket_path), "fart-channel.sock");
    c->max_stations = 16;
    c->wait_stations = 0;
    c->stats_interval_s = 10.0;
    c->slow_warn_ms = 100;
    c->station_timeout_ms = 10000;
    c->resync_ms = 500;
}

void ch_config_free(struct ch_config *c)
{
    free(c->links);
    free(c->stations);
    c->links = NULL;
    c->stations = NULL;
    c->nlinks = c->links_cap = 0;
    c->nstations = c->stations_cap = 0;
}

/* ---- value parsers ---------------------------------------------------- */

static int parse_u64(const char *s, uint64_t *out)
{
    char *end;
    unsigned long long v;

    if (!*s || *s == '-')
        return -1;
    errno = 0;
    v = strtoull(s, &end, 0);
    if (errno || *end)
        return -1;
    *out = v;
    return 0;
}

static int parse_u32(const char *s, uint32_t *out)
{
    uint64_t v;

    if (parse_u64(s, &v) < 0 || v > UINT32_MAX)
        return -1;
    *out = (uint32_t)v;
    return 0;
}

static int parse_double(const char *s, double *out)
{
    char *end;
    double v;

    if (!*s)
        return -1;
    errno = 0;
    v = strtod(s, &end);
    if (errno || *end || !isfinite(v))
        return -1;
    *out = v;
    return 0;
}

int ch_parse_db(const char *s, double *out)
{
    if (!strcmp(s, "none") || !strcmp(s, "off") || !strcmp(s, "-inf")) {
        *out = -INFINITY;
        return 0;
    }
    return parse_double(s, out);
}

/* Forms: "a", "a+bj", "a-bj", "bj", "j" is not accepted. 'i' = 'j'. */
int ch_parse_complex(const char *s, fart_cf32_t *out, const char **endp)
{
    char *end;
    double re, im = 0.0;

    errno = 0;
    re = strtod(s, &end);
    if (end == s || errno)
        return -1;
    if (*end == 'j' || *end == 'i') {
        im = re;
        re = 0.0;
        end++;
    } else if (*end == '+' || *end == '-') {
        const char *p = end;
        im = strtod(p, &end);
        if (end == p || errno || (*end != 'j' && *end != 'i'))
            return -1;
        end++;
    }
    *out = (float)re + (float)im * I;
    if (endp)
        *endp = end;
    return 0;
}

/* Taps separated by spaces or commas, e.g. "1.0, 0.3-0.1j, 0.05j". */
int ch_parse_taps(const char *s, fart_cf32_t *taps, uint32_t *ntaps)
{
    uint32_t n = 0;

    if (!strcmp(s, "none")) {
        *ntaps = 0;
        return 0;
    }
    for (;;) {
        while (isspace((unsigned char)*s) || *s == ',')
            s++;
        if (!*s)
            break;
        if (n >= CH_MAX_TAPS)
            return -1;
        if (ch_parse_complex(s, &taps[n], &s) < 0)
            return -1;
        if (*s && !isspace((unsigned char)*s) && *s != ',')
            return -1;
        n++;
    }
    if (n == 0)
        return -1;
    *ntaps = n;
    return 0;
}

/* ---- rules ------------------------------------------------------------ */

int ch_parse_link_spec(const char *s, char *src, char *dst, bool *both)
{
    const char *arrow, *a, *ae, *b, *p;
    size_t la, lb;

    arrow = strstr(s, "<->");
    if (arrow) {
        *both = true;
        p = arrow + 3;
    } else {
        arrow = strstr(s, "->");
        if (!arrow)
            return -1;
        *both = false;
        p = arrow + 2;
    }
    a = s;
    while (isspace((unsigned char)*a))
        a++;
    ae = arrow;
    while (ae > a && isspace((unsigned char)ae[-1]))
        ae--;
    la = (size_t)(ae - a);
    while (isspace((unsigned char)*p))
        p++;
    b = p;
    while (*p && !isspace((unsigned char)*p))
        p++;
    lb = (size_t)(p - b);
    if (la == 0 || lb == 0 || la >= CH_NAME_MAX || lb >= CH_NAME_MAX)
        return -1;
    memcpy(src, a, la);
    src[la] = '\0';
    memcpy(dst, b, lb);
    dst[lb] = '\0';
    if (!valid_name(src) || !valid_name(dst))
        return -1;
    return (int)(p - s);
}

int ch_link_rule_set(struct ch_link_rule *r, const char *key,
                     const char *val, char *err, size_t errlen)
{
    struct ch_link_params *p = &r->p;

    if (!strcmp(key, "gain_db")) {
        if (ch_parse_db(val, &p->gain_db) < 0)
            goto bad;
        r->set |= CH_LS_GAIN;
    } else if (!strcmp(key, "delay")) {
        if (parse_u32(val, &p->delay) < 0 || p->delay > CH_MAX_DELAY)
            goto bad;
        r->set |= CH_LS_DELAY;
    } else if (!strcmp(key, "fir") || !strcmp(key, "taps")) {
        if (ch_parse_taps(val, p->taps, &p->ntaps) < 0)
            goto bad;
        r->set |= CH_LS_TAPS;
    } else if (!strcmp(key, "fading")) {
        if (!strcmp(val, "none"))
            p->fading = CH_FADE_NONE;
        else if (!strcmp(val, "gilbert-elliott") || !strcmp(val, "ge"))
            p->fading = CH_FADE_GE;
        else if (!strcmp(val, "rayleigh"))
            p->fading = CH_FADE_RAYLEIGH;
        else if (!strcmp(val, "rice") || !strcmp(val, "rician"))
            p->fading = CH_FADE_RICE;
        else
            goto bad;
        r->set |= CH_LS_FADING;
    } else if (!strcmp(key, "ge_good_ms")) {
        if (parse_double(val, &p->ge_good_ms) < 0 || p->ge_good_ms <= 0)
            goto bad;
        r->set |= CH_LS_GEGOOD;
    } else if (!strcmp(key, "ge_bad_ms")) {
        if (parse_double(val, &p->ge_bad_ms) < 0 || p->ge_bad_ms <= 0)
            goto bad;
        r->set |= CH_LS_GEBAD;
    } else if (!strcmp(key, "ge_bad_db")) {
        if (ch_parse_db(val, &p->ge_bad_db) < 0)
            goto bad;
        r->set |= CH_LS_GEDB;
    } else if (!strcmp(key, "doppler_hz")) {
        if (parse_double(val, &p->doppler_hz) < 0 || p->doppler_hz < 0)
            goto bad;
        r->set |= CH_LS_DOPPLER;
    } else if (!strcmp(key, "rice_k")) {
        if (parse_double(val, &p->rice_k) < 0 || p->rice_k < 0)
            goto bad;
        r->set |= CH_LS_RICEK;
    } else if (!strcmp(key, "ramp_db")) {
        if (parse_double(val, &p->ramp_db) < 0)
            goto bad;
        r->set |= CH_LS_RAMPDB;
    } else if (!strcmp(key, "ramp_ms")) {
        if (parse_double(val, &p->ramp_ms) < 0 || p->ramp_ms < 0)
            goto bad;
        r->set |= CH_LS_RAMPMS;
    } else if (!strcmp(key, "ramp_start_ms")) {
        if (parse_double(val, &p->ramp_start_ms) < 0 || p->ramp_start_ms < 0)
            goto bad;
        r->set |= CH_LS_RAMPT0;
    } else {
        errf(err, errlen, "unknown link key '%s'", key);
        return -1;
    }
    return 0;
bad:
    errf(err, errlen, "bad value '%s' for link key '%s'", val, key);
    return -1;
}

static const char *const ch_fe_keys[CH_FE_KEYS] = {
    "lo_leak_i", "lo_leak_q", "tx_iq_gain_db", "tx_iq_phase_deg",
    "rx_iq_gain_db", "rx_iq_phase_deg", "rx_dc_i", "rx_dc_q",
    "phase_noise_dbc",
};

int ch_station_rule_set(struct ch_station_rule *r, const char *key,
                        const char *val, char *err, size_t errlen)
{
    for (unsigned k = 0; k < CH_FE_KEYS; k++) {
        if (strcmp(key, ch_fe_keys[k]))
            continue;
        if (parse_double(val, &r->p.fe[k]) < 0)
            goto bad;
        r->set |= CH_SS_FE(k);
        return 0;
    }
    if (!strcmp(key, "cfo_hz")) {
        if (parse_double(val, &r->p.cfo_hz) < 0)
            goto bad;
        r->set |= CH_SS_CFO;
    } else if (!strcmp(key, "noise_dbfs")) {
        if (ch_parse_db(val, &r->p.noise_dbfs) < 0)
            goto bad;
        r->set |= CH_SS_NOISE;
    } else if (!strcmp(key, "impulse_rate_hz")) {
        if (parse_double(val, &r->p.impulse_rate_hz) < 0 ||
            r->p.impulse_rate_hz < 0.0)
            goto bad;
        r->set |= CH_SS_IMP_RATE;
    } else if (!strcmp(key, "impulse_us")) {
        if (parse_double(val, &r->p.impulse_us) < 0 || r->p.impulse_us < 0.0)
            goto bad;
        r->set |= CH_SS_IMP_US;
    } else if (!strcmp(key, "impulse_dbfs")) {
        if (ch_parse_db(val, &r->p.impulse_dbfs) < 0)
            goto bad;
        r->set |= CH_SS_IMP_DB;
    } else if (!strcmp(key, "qrm_dbfs")) {
        if (ch_parse_db(val, &r->p.qrm_dbfs) < 0)
            goto bad;
        r->set |= CH_SS_QRM_DB;
    } else if (!strcmp(key, "qrm_offset_hz")) {
        if (parse_double(val, &r->p.qrm_offset_hz) < 0)
            goto bad;
        r->set |= CH_SS_QRM_OFF;
    } else if (!strcmp(key, "qrm_on_ms")) {
        if (parse_double(val, &r->p.qrm_on_ms) < 0 || r->p.qrm_on_ms < 0.0)
            goto bad;
        r->set |= CH_SS_QRM_ON;
    } else if (!strcmp(key, "qrm_period_ms")) {
        if (parse_double(val, &r->p.qrm_period_ms) < 0 ||
            r->p.qrm_period_ms < 0.0)
            goto bad;
        r->set |= CH_SS_QRM_PER;
    } else if (!strcmp(key, "qrm_kind")) {
        if (!strcmp(val, "carrier"))
            r->p.qrm_kind = CH_QRM_CARRIER;
        else if (!strcmp(val, "fm"))
            r->p.qrm_kind = CH_QRM_FM;
        else if (!strcmp(val, "noise"))
            r->p.qrm_kind = CH_QRM_NOISE;
        else
            goto bad;
        r->set |= CH_SS_QRM_KIND;
    } else if (!strcmp(key, "qrm_dev_hz")) {
        if (parse_double(val, &r->p.qrm_dev_hz) < 0 || r->p.qrm_dev_hz < 0.0)
            goto bad;
        r->set |= CH_SS_QRM_DEV;
    } else {
        errf(err, errlen, "unknown station key '%s'", key);
        return -1;
    }
    return 0;
bad:
    errf(err, errlen, "bad value '%s' for station key '%s'", val, key);
    return -1;
}

struct ch_link_rule *ch_config_add_link(struct ch_config *c, const char *src,
                                        const char *dst, bool runtime)
{
    struct ch_link_rule *r;

    if (c->nlinks == c->links_cap) {
        size_t cap = c->links_cap ? c->links_cap * 2 : 16;
        void *n = realloc(c->links, cap * sizeof(*c->links));
        if (!n)
            return NULL;
        c->links = n;
        c->links_cap = cap;
    }
    r = &c->links[c->nlinks++];
    memset(r, 0, sizeof(*r));
    snprintf(r->src, sizeof(r->src), "%s", src);
    snprintf(r->dst, sizeof(r->dst), "%s", dst);
    default_link(&r->p);
    r->runtime = runtime;
    return r;
}

struct ch_station_rule *ch_config_add_station(struct ch_config *c,
                                              const char *name, bool runtime)
{
    struct ch_station_rule *r;

    if (c->nstations == c->stations_cap) {
        size_t cap = c->stations_cap ? c->stations_cap * 2 : 16;
        void *n = realloc(c->stations, cap * sizeof(*c->stations));
        if (!n)
            return NULL;
        c->stations = n;
        c->stations_cap = cap;
    }
    r = &c->stations[c->nstations++];
    memset(r, 0, sizeof(*r));
    snprintf(r->name, sizeof(r->name), "%s", name);
    r->runtime = runtime;
    return r;
}

void ch_config_drop_runtime(struct ch_config *c, const char *src,
                            const char *dst)
{
    size_t i, o = 0;

    for (i = 0; i < c->nlinks; i++) {
        struct ch_link_rule *r = &c->links[i];
        bool drop = r->runtime &&
                    (!src || (!strcmp(r->src, src) && !strcmp(r->dst, dst)));
        if (!drop)
            c->links[o++] = *r;
    }
    c->nlinks = o;
    if (src)
        return;
    for (i = 0, o = 0; i < c->nstations; i++)
        if (!c->stations[i].runtime)
            c->stations[o++] = c->stations[i];
    c->nstations = o;
}

static void apply_link(struct ch_link_params *o, const struct ch_link_rule *r)
{
    const struct ch_link_params *p = &r->p;

    if (r->set & CH_LS_GAIN)
        o->gain_db = p->gain_db;
    if (r->set & CH_LS_DELAY)
        o->delay = p->delay;
    if (r->set & CH_LS_TAPS) {
        o->ntaps = p->ntaps;
        memcpy(o->taps, p->taps, sizeof(o->taps));
    }
    if (r->set & CH_LS_FADING)
        o->fading = p->fading;
    if (r->set & CH_LS_GEGOOD)
        o->ge_good_ms = p->ge_good_ms;
    if (r->set & CH_LS_GEBAD)
        o->ge_bad_ms = p->ge_bad_ms;
    if (r->set & CH_LS_DOPPLER)
        o->doppler_hz = p->doppler_hz;
    if (r->set & CH_LS_RICEK)
        o->rice_k = p->rice_k;
    if (r->set & CH_LS_RAMPDB)
        o->ramp_db = p->ramp_db;
    if (r->set & CH_LS_RAMPMS)
        o->ramp_ms = p->ramp_ms;
    if (r->set & CH_LS_RAMPT0)
        o->ramp_start_ms = p->ramp_start_ms;
    if (r->set & CH_LS_GEDB)
        o->ge_bad_db = p->ge_bad_db;
}

/*
 * Precedence: file rules first, then runtime rules. Inside each group:
 * "* -> *", then rules with one name, then rules with two names; equal
 * rules in the order they were given (the last one wins).
 */
void ch_config_link(const struct ch_config *c, const char *src,
                    const char *dst, struct ch_link_params *out)
{
    default_link(out);
    for (int rt = 0; rt < 2; rt++) {
        for (int spec = 0; spec < 3; spec++) {
            for (size_t i = 0; i < c->nlinks; i++) {
                const struct ch_link_rule *r = &c->links[i];
                bool ws = !strcmp(r->src, "*"), wd = !strcmp(r->dst, "*");
                if (r->runtime != (rt == 1))
                    continue;
                if ((int)(!ws) + (int)(!wd) != spec)
                    continue;
                if ((!ws && strcmp(r->src, src)) || (!wd && strcmp(r->dst, dst)))
                    continue;
                apply_link(out, r);
            }
        }
    }
}

void ch_config_station(const struct ch_config *c, const char *name,
                       struct ch_station_params *out)
{
    out->cfo_hz = 0.0;
    out->noise_dbfs = NAN;
    memset(out->fe, 0, sizeof(out->fe));
    out->impulse_rate_hz = 0.0;
    out->impulse_us = 250.0;
    out->impulse_dbfs = -INFINITY;
    out->qrm_dbfs = -INFINITY;
    out->qrm_offset_hz = 0.0;
    out->qrm_on_ms = 0.0;
    out->qrm_period_ms = 0.0;
    out->qrm_dev_hz = 2500.0;
    out->qrm_kind = CH_QRM_CARRIER;
    for (int rt = 0; rt < 2; rt++) {
        for (int spec = 0; spec < 2; spec++) {
            for (size_t i = 0; i < c->nstations; i++) {
                const struct ch_station_rule *r = &c->stations[i];
                bool w = !strcmp(r->name, "*");
                if (r->runtime != (rt == 1) || (int)(!w) != spec)
                    continue;
                if (!w && strcmp(r->name, name))
                    continue;
                if (r->set & CH_SS_CFO)
                    out->cfo_hz = r->p.cfo_hz;
                if (r->set & CH_SS_NOISE)
                    out->noise_dbfs = r->p.noise_dbfs;
                if (r->set & CH_SS_IMP_RATE)
                    out->impulse_rate_hz = r->p.impulse_rate_hz;
                if (r->set & CH_SS_IMP_US)
                    out->impulse_us = r->p.impulse_us;
                if (r->set & CH_SS_IMP_DB)
                    out->impulse_dbfs = r->p.impulse_dbfs;
                if (r->set & CH_SS_QRM_DB)
                    out->qrm_dbfs = r->p.qrm_dbfs;
                if (r->set & CH_SS_QRM_OFF)
                    out->qrm_offset_hz = r->p.qrm_offset_hz;
                if (r->set & CH_SS_QRM_ON)
                    out->qrm_on_ms = r->p.qrm_on_ms;
                if (r->set & CH_SS_QRM_PER)
                    out->qrm_period_ms = r->p.qrm_period_ms;
                if (r->set & CH_SS_QRM_KIND)
                    out->qrm_kind = r->p.qrm_kind;
                if (r->set & CH_SS_QRM_DEV)
                    out->qrm_dev_hz = r->p.qrm_dev_hz;
                for (unsigned k = 0; k < CH_FE_KEYS; k++)
                    if (r->set & CH_SS_FE(k))
                        out->fe[k] = r->p.fe[k];
            }
        }
    }
}

/* ---- [medium] --------------------------------------------------------- */

static int set_str(char *dst, size_t len, const char *val)
{
    if (strlen(val) >= len)
        return -1;
    memcpy(dst, val, strlen(val) + 1);
    return 0;
}

int ch_config_set_medium(struct ch_config *c, const char *key,
                         const char *val, char *err, size_t errlen)
{
    uint64_t u;
    int rc = 0;

    if (!strcmp(key, "sample_rate")) {
        rc = parse_u32(val, &c->sample_rate);
    } else if (!strcmp(key, "block_len")) {
        rc = parse_u32(val, &c->block_len);
    } else if (!strcmp(key, "block_ms")) {
        rc = parse_double(val, &c->block_ms);
        if (!rc)
            c->block_len = 0;
    } else if (!strcmp(key, "mode")) {
        if (!strcmp(val, "realtime") || !strcmp(val, "real-time"))
            c->mode = CH_MODE_REALTIME;
        else if (!strcmp(val, "freerun") || !strcmp(val, "free-run"))
            c->mode = CH_MODE_FREERUN;
        else
            rc = -1;
    } else if (!strcmp(key, "seed")) {
        rc = parse_u64(val, &c->seed);
    } else if (!strcmp(key, "noise_dbfs")) {
        rc = ch_parse_db(val, &c->noise_dbfs);
    } else if (!strcmp(key, "socket")) {
        rc = set_str(c->socket_path, sizeof(c->socket_path), val);
    } else if (!strcmp(key, "control")) {
        rc = set_str(c->control_path, sizeof(c->control_path), val);
    } else if (!strcmp(key, "socket_mode")) {
        char *end;
        unsigned long m = strtoul(val, &end, 8);
        if (*end || m > 0777)
            rc = -1;
        else
            c->socket_mode = (unsigned)m;
    } else if (!strcmp(key, "max_stations")) {
        rc = parse_u64(val, &u);
        if (!rc && (u < 1 || u > CH_MAX_STATIONS))
            rc = -1;
        c->max_stations = (unsigned)u;
    } else if (!strcmp(key, "wait_stations")) {
        rc = parse_u64(val, &u);
        c->wait_stations = (unsigned)u;
    } else if (!strcmp(key, "stats_interval_s")) {
        rc = parse_double(val, &c->stats_interval_s);
    } else if (!strcmp(key, "slow_warn_ms")) {
        rc = parse_u32(val, &c->slow_warn_ms);
    } else if (!strcmp(key, "station_timeout_ms")) {
        rc = parse_u32(val, &c->station_timeout_ms);
    } else if (!strcmp(key, "resync_ms")) {
        rc = parse_u32(val, &c->resync_ms);
    } else if (!strcmp(key, "stop_after_blocks")) {
        rc = parse_u64(val, &c->stop_after_blocks);
    } else if (!strcmp(key, "tap_file")) {
        rc = set_str(c->tap_path, sizeof(c->tap_path), val);
    } else if (!strcmp(key, "tap_station")) {
        rc = set_str(c->tap_station, sizeof(c->tap_station), val);
    } else {
        errf(err, errlen, "unknown medium key '%s'", key);
        return -1;
    }
    if (rc < 0)
        errf(err, errlen, "bad value '%s' for medium key '%s'", val, key);
    return rc;
}

int ch_config_finish(struct ch_config *c, char *err, size_t errlen)
{
    if (c->sample_rate < 1000 || c->sample_rate > 20000000) {
        errf(err, errlen, "sample_rate %u out of range", c->sample_rate);
        return -1;
    }
    if (c->block_len == 0) {
        double n = c->block_ms * 1e-3 * c->sample_rate;
        if (!(n >= 1.0)) {
            errf(err, errlen, "block_ms %.3f too small", c->block_ms);
            return -1;
        }
        c->block_len = (uint32_t)llround(n);
    }
    if (c->block_len < 1 || c->block_len > FART_CHAN_MAX_BLOCK_LEN) {
        errf(err, errlen, "block_len %u out of range 1..%u", c->block_len,
             FART_CHAN_MAX_BLOCK_LEN);
        return -1;
    }
    if (c->control_path[0] == '\0') {
        int n = snprintf(c->control_path, sizeof(c->control_path), "%s.ctl",
                         c->socket_path);
        if (n < 0 || (size_t)n >= sizeof(c->control_path)) {
            c->control_path[0] = '\0';
            errf(err, errlen, "socket path too long for control path");
            return -1;
        }
    }
    if (c->wait_stations > c->max_stations) {
        errf(err, errlen, "wait_stations > max_stations");
        return -1;
    }
    return 0;
}

/* ---- INI file --------------------------------------------------------- */

enum section { SEC_NONE, SEC_MEDIUM, SEC_STATION, SEC_LINK };

int ch_config_load(struct ch_config *c, const char *path, char *err,
                   size_t errlen)
{
    FILE *f = fopen(path, "r");
    char line[1024], msg[256];
    enum section sec = SEC_NONE;
    struct ch_station_rule *st = NULL;
    size_t link_a = 0, link_b = 0; /* rule indices of the current [link] */
    bool link_both = false;
    unsigned lineno = 0;

    if (!f) {
        errf(err, errlen, "%s: %s", path, strerror(errno));
        return -1;
    }
    while (fgets(line, sizeof(line), f)) {
        char *s, *eq, *key, *val;

        lineno++;
        /* Comments: '#' or ';' at line start or after whitespace. */
        for (s = line; *s; s++) {
            if ((*s == '#' || *s == ';') &&
                (s == line || isspace((unsigned char)s[-1]))) {
                *s = '\0';
                break;
            }
        }
        s = trim(line);
        if (!*s)
            continue;
        if (*s == '[') {
            char *e = strchr(s, ']');
            if (!e || e[1] != '\0') {
                errf(err, errlen, "%s:%u: bad section header", path, lineno);
                goto fail;
            }
            *e = '\0';
            s = trim(s + 1);
            if (!strcmp(s, "medium")) {
                sec = SEC_MEDIUM;
            } else if (!strncmp(s, "station", 7) &&
                       isspace((unsigned char)s[7])) {
                char *name = trim(s + 7);
                if (!valid_name(name)) {
                    errf(err, errlen, "%s:%u: bad station name", path, lineno);
                    goto fail;
                }
                st = ch_config_add_station(c, name, false);
                if (!st)
                    goto nomem;
                sec = SEC_STATION;
            } else if (!strncmp(s, "link", 4) &&
                       isspace((unsigned char)s[4])) {
                char a[CH_NAME_MAX], b[CH_NAME_MAX];
                int n = ch_parse_link_spec(s + 4, a, b, &link_both);
                if (n < 0 || s[4 + n] != '\0') {
                    errf(err, errlen,
                         "%s:%u: bad link section, use [link A -> B] or "
                         "[link A <-> B]", path, lineno);
                    goto fail;
                }
                if (!ch_config_add_link(c, a, b, false))
                    goto nomem;
                link_a = c->nlinks - 1;
                if (link_both) {
                    if (!ch_config_add_link(c, b, a, false))
                        goto nomem;
                    link_b = c->nlinks - 1;
                }
                sec = SEC_LINK;
            } else {
                errf(err, errlen, "%s:%u: unknown section [%s]", path,
                     lineno, s);
                goto fail;
            }
            continue;
        }
        eq = strchr(s, '=');
        if (!eq) {
            errf(err, errlen, "%s:%u: expected key = value", path, lineno);
            goto fail;
        }
        *eq = '\0';
        key = trim(s);
        val = trim(eq + 1);
        msg[0] = '\0';
        switch (sec) {
        case SEC_NONE:
            errf(err, errlen, "%s:%u: key outside a section", path, lineno);
            goto fail;
        case SEC_MEDIUM:
            if (ch_config_set_medium(c, key, val, msg, sizeof(msg)) < 0)
                goto badkey;
            break;
        case SEC_STATION:
            if (ch_station_rule_set(st, key, val, msg, sizeof(msg)) < 0)
                goto badkey;
            break;
        case SEC_LINK:
            if (ch_link_rule_set(&c->links[link_a], key, val, msg,
                                 sizeof(msg)) < 0)
                goto badkey;
            if (link_both &&
                ch_link_rule_set(&c->links[link_b], key, val, msg,
                                 sizeof(msg)) < 0)
                goto badkey;
            break;
        }
    }
    fclose(f);
    return 0;

badkey:
    errf(err, errlen, "%s:%u: %s", path, lineno, msg);
    goto fail;
nomem:
    errf(err, errlen, "%s:%u: out of memory", path, lineno);
fail:
    fclose(f);
    return -1;
}
