/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fartd configuration parser. Simple INI, no dependencies. */
#include <arpa/inet.h>
#include <ctype.h>
#include <math.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "backend.h"
#include "fart/dpd.h"
#include "fart/frontend.h"
#include "fart/net.h"
#include "config.h"
#include "testmsdu.h"
#include "doc_text.h"
#include "log.h"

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

void fd_config_defaults(struct fd_config *c)
{
    memset(c, 0, sizeof(*c));
    snprintf(c->name, sizeof(c->name), "fart0");
    c->network_id = 0x4D17;
    c->seed = 0; /* from the random source of the system */
    c->log_level = FD_LOG_INFO;
    snprintf(c->backend, sizeof(c->backend), "virtual");
    c->att1_db = c->att2_db = -1.0;
    c->warm_start = true;
    c->sim_tx_ref_dbm = 30.0;
    snprintf(c->radio_active, sizeof(c->radio_active), "tx");
    c->tx_dc_every = 3;
    c->tx_dc_lo_steps = 1024;
    c->tx_dc_boot_shots = 8;
    snprintf(c->txpower_levels, sizeof(c->txpower_levels), "%s", "");
    c->pa_max_drive_db = FD_PA_MAX_DRIVE_DB;
    snprintf(c->medium, sizeof(c->medium), "fart-channel.sock");
    snprintf(c->fe_cmd, sizeof(c->fe_cmd), "fart-fe");
    snprintf(c->npu_dir, sizeof(c->npu_dir), "/opt/fart/share/m33/npu");
    c->fe_spectrum_ms = 16;
    c->cca_auto = true;
    c->cca_threshold_dbfs = -30.0;
    c->cca_margin_db = 10.0;
    c->cca_min_busy_us = -1.0;
    c->busy_share_pct = 20.0;
    c->busy_clear_pct = 10.0;
    c->busy_window_s = 10;
    c->burst_log_bytes = true;
    c->burst_log_max_mb = 64;
    c->burst_log_files = 4;
    c->busy_carrier_db = 15.0;
    c->rec_budget_mb = 200;
    c->hello = true;
    c->eifs = true;
    c->qos = true;
    c->rdg = true;
    c->ack_on_data_profile = true;
    snprintf(c->rate, sizeof(c->rate), "fixed");
    snprintf(c->rate_metric, sizeof(c->rate_metric), "goodput");
    c->rate_tx_power_ratio = 1.67;
    c->rate_outer_loop = true;
    c->tun = true;
    snprintf(c->tun_name, sizeof(c->tun_name), "radio0");
    c->configure_if = true;
    c->tun_backlog = 2;
    c->tx_enable = true;
    c->max_cpu_temp_c = 85.0;
    c->auth_mode = FART_MAC_AUTH_IF_KNOWN;
    c->auth_sign = true;
    c->auth_enroll = true;
    c->pool_ipv6_client_len = 0;
    c->join_request = FART_REQ_IPV4;
    c->beacon_mode = FART_MAC_BEACON_SILENT;
    c->assoc_hello_interval_ms = 60000; /* the BEACON keeps the lease */
    c->route_metric = 2048;
    c->ipv6_mode = FD_IPV6_ON;
    c->ula = true;
    c->nd_filter = true;
    c->lan_ra_interval_s = 30;
    c->lan_forward = true;
    c->lan_ula_subnet = FART_ULA_SUBNET_LAN;
    c->uplink_ipv4 = FD_FWD_ROUTED;
    c->uplink_ipv6 = FD_FWD_ROUTED;
    c->uplink_forward = true;
    snprintf(c->netfilter_cmd, sizeof(c->netfilter_cmd), "fart-uplink");
    c->hc = FD_HC_AUTO;
    c->harq = true;
}

/* ------------------------------------------------------------- values */

static int parse_u64(const char *s, uint64_t max, uint64_t *out)
{
    char *end;
    unsigned long long v;

    if (!*s || *s == '-')
        return -1;
    errno = 0;
    v = strtoull(s, &end, 0);
    if (errno || *end || v > max)
        return -1;
    *out = v;
    return 0;
}

static int parse_double(const char *s, double *out)
{
    char *end;
    double v;

    if (!*s)
        return -1;
    v = strtod(s, &end);
    if (*end || v != v)
        return -1;
    *out = v;
    return 0;
}

static int parse_bool(const char *s, bool *out)
{
    if (!strcmp(s, "yes") || !strcmp(s, "on") || !strcmp(s, "true") ||
        !strcmp(s, "1"))
        *out = true;
    else if (!strcmp(s, "no") || !strcmp(s, "off") || !strcmp(s, "false") ||
             !strcmp(s, "0"))
        *out = false;
    else
        return -1;
    return 0;
}

int fd_parse_addr(const char *s, uint16_t *out)
{
    uint64_t v;

    if (!strcmp(s, "auto")) {
        *out = FART_ADDR_NONE;
        return 0;
    }
    if (!strcmp(s, "broadcast")) {
        *out = FART_ADDR_BROADCAST;
        return 0;
    }
    if (parse_u64(s, 0xFFFF, &v) < 0 || v == 0)
        return -1;
    *out = (uint16_t)v;
    return 0;
}

/* "PREFIX/LEN" or an address (LEN 128) for IPv6. 0 or -1. */
static int parse_ipv6_net(const char *s, uint8_t out[16], uint8_t *len,
                          unsigned max_len)
{
    char buf[64], *slash;
    uint64_t p = 128;

    snprintf(buf, sizeof(buf), "%s", s);
    slash = strchr(buf, '/');
    if (slash)
        *slash++ = '\0';
    if (inet_pton(AF_INET6, buf, out) != 1 ||
        (slash && parse_u64(slash, max_len, &p) < 0) || (!slash && max_len < 128))
        return -1;
    *len = (uint8_t)p;
    return 0;
}

int fd_parse_ipv4(const char *s, uint32_t *out)
{
    unsigned a, b, c, d;
    char tail;

    if (sscanf(s, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4 || a > 255 ||
        b > 255 || c > 255 || d > 255)
        return -1;
    *out = (uint32_t)a << 24 | b << 16 | c << 8 | d;
    return 0;
}

int fd_parse_ipv4_net(const char *s, uint32_t *net, uint8_t *len)
{
    char buf[32], *slash;
    uint64_t p = 32;

    snprintf(buf, sizeof(buf), "%s", s);
    slash = strchr(buf, '/');
    if (slash)
        *slash++ = '\0';
    if (fd_parse_ipv4(buf, net) < 0 || (slash && parse_u64(slash, 32, &p) < 0))
        return -1;
    *len = (uint8_t)p;
    if (p < 32)
        *net &= p ? ~0u << (32 - p) : 0;
    return 0;
}

int fd_parse_ipv6_net(const char *s, uint8_t net[16], uint8_t *len)
{
    return parse_ipv6_net(s, net, len, 128);
}

int fd_parse_traffic(const char *s, struct fd_traffic *t)
{
    char buf[128], *f[5] = { 0 }, *save = NULL;
    struct fd_traffic n;
    uint64_t v;
    int nf = 0;

    memset(&n, 0, sizeof(n));
    if (!strcmp(s, "off") || !strcmp(s, "none")) {
        *t = n;
        return 0;
    }
    snprintf(buf, sizeof(buf), "%s", s);
    for (char *w = strtok_r(buf, ",", &save); w && nf < 5;
         w = strtok_r(NULL, ",", &save))
        f[nf++] = trim(w);
    if (nf < 3 || fd_parse_addr(f[0], &n.dst) < 0 ||
        n.dst == FART_ADDR_NONE || parse_double(f[1], &n.rate_pps) < 0 ||
        n.rate_pps < 0 || parse_u64(f[2], FART_MAC_MSDU_MAX, &v) < 0 ||
        v < FD_TEST_HDR_LEN)
        return -1;
    n.size = (uint32_t)v;
    if (nf >= 4 && parse_u64(f[3], UINT64_MAX, &n.count) < 0)
        return -1;
    if (nf == 5) {
        if (!strcmp(f[4], "echo"))
            n.echo = true;
        else if (!strcmp(f[4], "udp") && n.size >= 28 + FD_TEST_HDR_LEN)
            n.udp = true;
        else
            return -1;
    }
    n.on = true;
    *t = n;
    return 0;
}

/* SX1255 peak output power at full scale, DAC gain 0 dB and the highest
 * mixer gain: the typical 1 dB compression point of the datasheet. */
#define SX1255_P_FULL_DBM   5.0
#define SX1255_MIX_MAX_DB  (-7.5)

double fd_txpower_estimate_dbm(double mixer_db, int dac_db, double tx_level,
                               double pa_off_loss_db)
{
    if (tx_level <= 0)
        tx_level = 0.5;
    return SX1255_P_FULL_DBM + (mixer_db - SX1255_MIX_MAX_DB) + dac_db +
           20.0 * log10(tx_level) - pa_off_loss_db;
}

void fd_txlevel_name(struct fd_txlevel *l)
{
    double mw = pow(10.0, l->dbm / 10.0);
    const char *mark = l->calibrated ? "" : "*";

    if (l->dbm < 10.0) {
        snprintf(l->name, sizeof(l->name), "%.0fdBm%s", l->dbm, mark);
    } else {
        /* two significant digits: 24 dBm = 251 mW -> 250mW */
        double mag = pow(10.0, floor(log10(mw)) - 1.0);

        mw = round(mw / mag) * mag;
        if (mw >= 1000.0)
            snprintf(l->name, sizeof(l->name), "%gW%s", mw / 1000.0, mark);
        else
            snprintf(l->name, sizeof(l->name), "%gmW%s", mw, mark);
    }
}

const char *fd_txpower_refusal(const struct fd_txlevel *l,
                               const struct fd_config *c)
{
    if (!l->pa)
        return NULL;
    if (!c->pa_allow)
        return "txpower pa_allow = no";
    if (!l->calibrated)
        return "level not calibrated";
    if (l->mixer_db + l->dac_db > c->pa_max_drive_db + 1e-9)
        return "drive above txpower pa_max_drive_db";
    return NULL;
}

bool fd_txpower_allowed(const struct fd_txlevel *l, const struct fd_config *c)
{
    return fd_txpower_refusal(l, c) == NULL;
}

int fd_txpower_pick_start(const struct fd_txlevel *lv, int n,
                          const struct fd_config *c, int sidx,
                          const char *sname, double sdbm, char *why,
                          size_t whylen, bool *limited)
{
    int t = -1, best = -1, low = -1;
    double tdbm = sdbm;

    if (limited)
        *limited = false;
    if (why && whylen)
        why[0] = '\0';
    for (int i = 0; i < n; i++)
        if (fd_txpower_allowed(&lv[i], c) &&
            (low < 0 || lv[i].dbm < lv[low].dbm))
            low = i;
    if (low < 0)
        return -1;
    if (sidx >= 0 && sidx < n && sname && !strcmp(lv[sidx].name, sname))
        t = sidx;
    for (int i = 0; t < 0 && sname && sname[0] && i < n; i++)
        if (!strcmp(lv[i].name, sname))
            t = i;
    if (t >= 0)
        tdbm = lv[t].dbm;
    if (t < 0 && !isfinite(tdbm)) {
        /* nothing stored (or not usable): level 0, as index = 0 */
        if (fd_txpower_allowed(&lv[0], c))
            return 0;
        if (why)
            snprintf(why, whylen, "level 0 %s is not allowed (%s), the "
                     "lowest allowed level %s instead", lv[0].name,
                     fd_txpower_refusal(&lv[0], c), lv[low].name);
        return low;
    }
    if (t >= 0 && fd_txpower_allowed(&lv[t], c)) {
        if (why)
            snprintf(why, whylen, "stored level %s", lv[t].name);
        return t;
    }
    for (int i = 0; i < n; i++)
        if (fd_txpower_allowed(&lv[i], c) && lv[i].dbm <= tdbm + 1e-6 &&
            (best < 0 || lv[i].dbm > lv[best].dbm))
            best = i;
    if (best < 0)
        best = low;
    if (limited)
        *limited = true;
    if (why) {
        if (t >= 0)
            snprintf(why, whylen, "stored level %s is not allowed now (%s), "
                     "%s instead", lv[t].name, fd_txpower_refusal(&lv[t], c),
                     lv[best].name);
        else
            snprintf(why, whylen, "stored level %s (%.1f dBm) is not in the "
                     "level table, %s instead", sname && sname[0] ? sname :
                     "?", sdbm, lv[best].name);
    }
    return best;
}

int fd_txpower_parse(const char *s, double tx_level, double pa_off_loss_db,
                     struct fd_txlevel *out)
{
    char buf[512], *save = NULL;
    int n = 0;

    if (strlen(s) >= sizeof(buf))
        return -1;
    strcpy(buf, s);
    if (tx_level <= 0)
        tx_level = 0.5;
    for (char *t = strtok_r(buf, ", \t", &save); t;
         t = strtok_r(NULL, ", \t", &save)) {
        struct fd_txlevel l;
        char pw[16], cal[8], tail;
        int pa, dac;
        double mix;

        if (n == FD_TXLEVELS_MAX ||
            sscanf(t, "%15[^:]:%d:%lf:%d:%7[a-z]%c", pw, &pa, &mix, &dac,
                   cal, &tail) != 5 ||
            (pa != 0 && pa != 1) || mix < -37.5 || mix > -7.5 ||
            (dac != 0 && dac != -3 && dac != -6 && dac != -9) ||
            (strcmp(cal, "yes") && strcmp(cal, "no")))
            return -1;
        memset(&l, 0, sizeof(l));
        l.pa = pa != 0;
        l.mixer_db = mix;
        l.dac_db = dac;
        l.calibrated = !strcmp(cal, "yes");
        if (!strcmp(pw, "est")) {
            /* Estimate of the SX1255 output; only without the PA, and
             * never "calibrated". */
            if (l.pa || l.calibrated)
                return -1;
            l.estimated = true;
            l.dbm = fd_txpower_estimate_dbm(mix, dac, tx_level, pa_off_loss_db);
        } else {
            char *end;

            l.dbm = strtod(pw, &end);
            if (*end || end == pw || l.dbm < -80.0 || l.dbm > 37.0)
                return -1;
        }
        fd_txlevel_name(&l);
        out[n++] = l;
    }
    return n;
}

/* ---------------------------------------------------------------- keys */

/*
 * The keys, with their documentation: config_keys.def. The parser, the
 * text of "fartd --help-config", the man page fartd.ini(5) and the manual
 * are made from its rows.
 */
enum ktype { K_STR, K_U8, K_U16, K_U32, K_U64, K_BOOL, K_DBL, K_SPECIAL };

struct key {
    const char *section, *name;
    enum ktype type;
    size_t off, size;
    const char *def, *values, *unit, *doc;
};

#define SECTION(sec, doc)
#define DIRECTIVE(name, values, doc)
#define KEY(sec, nm, ty, field, def, values, unit, doc) \
    { sec, nm, ty, offsetof(struct fd_config, field), \
      sizeof(((struct fd_config *)0)->field), def, values, unit, doc },
#define KEYS(sec, nm, def, values, unit, doc) \
    { sec, nm, K_SPECIAL, 0, 0, def, values, unit, doc },
static const struct key keys[] = {
#include "config_keys.def"
};
#undef SECTION
#undef DIRECTIVE
#undef KEY
#undef KEYS
#define NKEYS (sizeof(keys) / sizeof(keys[0]))

static const char *type_name(enum ktype t)
{
    return t == K_STR ? "text" : t == K_BOOL ? "yes or no" :
           t == K_DBL ? "number" : t == K_SPECIAL ? "" : "integer";
}

/* One key of the help: its name with what it takes, then its text. */
static void help_key(FILE *f, const char *name, const char *type,
                     const char *values, const char *unit, const char *def,
                     const char *doc)
{
    /* "yes or no", "integer: 0..255", or the values alone for a text */
    bool yn = !strcmp(values, "yes | no"), text = !strcmp(type, "text");

    fprintf(f, "\n  %s", name);
    if (yn || text || !type[0])
        fprintf(f, "  (%s)", yn ? type : values);
    else
        fprintf(f, "  (%s: %s)", type, values);
    if (unit[0])
        fprintf(f, "  unit %s", unit);
    if (def)
        fprintf(f, "  default %s", def[0] ? def : "empty");
    fputc('\n', f);
    doc_wrap(f, doc, 6, 78, 1);
}

void fd_config_help(FILE *f)
{
    static const struct {
        const char *name, *doc;
    } sections[] = {
#define SECTION(sec, doc) { sec, doc },
#define DIRECTIVE(name, values, doc)
#define KEY(sec, nm, ty, field, def, values, unit, doc)
#define KEYS(sec, nm, def, values, unit, doc)
#include "config_keys.def"
#undef SECTION
#undef DIRECTIVE
    };

    fprintf(f, "Keys of the configuration file of fartd. A line is "
               "\"key = value\" in a\n[section]. On the command line: "
               "-o SECTION.KEY=VALUE.\n");
#define SECTION(sec, doc)
#define DIRECTIVE(name, values, doc) \
    help_key(f, name, "", values, "", NULL, doc);
#include "config_keys.def"
#undef SECTION
#undef DIRECTIVE
#undef KEY
#undef KEYS
    for (size_t s = 0; s < sizeof(sections) / sizeof(sections[0]); s++) {
        fprintf(f, "\n[%s]\n", sections[s].name);
        doc_wrap(f, sections[s].doc, 2, 78, 1);
        for (size_t i = 0; i < NKEYS; i++)
            if (!strcmp(keys[i].section, sections[s].name))
                help_key(f, keys[i].name, type_name(keys[i].type),
                         keys[i].values, keys[i].unit, keys[i].def,
                         keys[i].doc);
    }
    fprintf(f, "\n[profile N]\n");
    fd_profile_help(f);
}

/* [uplink], [lan] interface and [lan] ipv4. */
static int set_uplink(struct fd_config *c, const char *section,
                      const char *name, const char *val, char *err,
                      size_t errlen)
{
    if (!strcmp(section, "lan") && !strcmp(name, "interface")) {
        if (!strcmp(val, "none")) {
            c->lan_if[0] = 0;
            return 0;
        }
        if (!val[0] || strlen(val) >= sizeof(c->lan_if) ||
            strchr(val, '/') || strchr(val, ' ')) {
            errf(err, errlen, "lan.interface: expected none or an "
                              "interface name of up to 15 characters");
            return -1;
        }
        snprintf(c->lan_if, sizeof(c->lan_if), "%s", val);
        return 0;
    }
    if (!strcmp(section, "lan")) {        /* ipv4 */
        if (!strcmp(val, "off") || !strcmp(val, "nat")) {
            c->lan_ipv4 = val[0] == 'n' ? FD_FWD_NAT : FD_FWD_OFF;
            return 0;
        }
        errf(err, errlen, "lan.ipv4: expected off or nat");
        return -1;
    }
    if (!strcmp(name, "interface")) {
        c->uplink_auto = !strcmp(val, "auto");
        if (!strcmp(val, "none") || c->uplink_auto) {
            c->uplink_if[0] = 0;
            return 0;
        }
        if (!val[0] || strlen(val) >= sizeof(c->uplink_if) ||
            strchr(val, '/') || strchr(val, ' ')) {
            errf(err, errlen, "uplink.interface: expected none, auto or an "
                              "interface name of up to 15 characters");
            return -1;
        }
        snprintf(c->uplink_if, sizeof(c->uplink_if), "%s", val);
        return 0;
    }
    if (!strcmp(name, "ipv4")) {
        if (!strcmp(val, "routed"))
            c->uplink_ipv4 = FD_FWD_ROUTED;
        else if (!strcmp(val, "nat"))
            c->uplink_ipv4 = FD_FWD_NAT;
        else if (!strcmp(val, "off"))
            c->uplink_ipv4 = FD_FWD_OFF;
        else {
            errf(err, errlen, "uplink.ipv4: expected routed, nat or off");
            return -1;
        }
        return 0;
    }
    /* ipv6 */
    if (!strcmp(val, "routed") || !strcmp(val, "off")) {
        c->uplink_ipv6 = val[0] == 'r' ? FD_FWD_ROUTED : FD_FWD_OFF;
        return 0;
    }
    errf(err, errlen, "uplink.ipv6: expected routed or off");
    return -1;
}

static int set_special(struct fd_config *c, const char *name, const char *val,
                       char *err, size_t errlen)
{
    if (!strcmp(name, "eq_taps")) {
        struct fd_profile_params p = { 0 };

        if (fd_profile_params_set(&p, name, val, err, errlen) != 0)
            return -1;
        c->eq_ff = p.eq_ff;
        c->eq_fb = p.eq_fb;
    } else if (!strcmp(name, "index")) {
        uint64_t u;

        if (!strcmp(val, "last")) {
            c->txpower_last = true;
            c->txpower_index = 0;
        } else if (parse_u64(val, 0xFFFFFFFFull, &u) == 0) {
            c->txpower_last = false;
            c->txpower_index = (uint32_t)u;
        } else {
            errf(err, errlen, "index: expected a level number or last");
            return -1;
        }
    } else if (!strcmp(name, "address")) {
        if (fd_parse_addr(val, &c->address) < 0 ||
            c->address == FART_ADDR_BROADCAST) {
            errf(err, errlen, "address: expected 1..0xFFFE or 'auto'");
            return -1;
        }
    } else if (!strcmp(name, "role")) {
        if (!strcmp(val, "peer")) {
            c->role = FART_MAC_ROLE_PEER;
        } else if (!strcmp(val, "client")) {
            c->role = FART_MAC_ROLE_CLIENT;
        } else if (!strcmp(val, "hotspot")) {
            c->role = FART_MAC_ROLE_HOTSPOT;
        } else {
            errf(err, errlen, "role: expected peer, client or hotspot");
            return -1;
        }
    } else if (!strcmp(name, "access")) {
        if (!strcmp(val, "order")) {
            c->access = FART_MAC_ACCESS_ORDER;
        } else if (!strcmp(val, "random")) {
            c->access = FART_MAC_ACCESS_RANDOM;
        } else {
            errf(err, errlen, "access: expected order or random");
            return -1;
        }
    } else if (!strcmp(name, "beacon_mode")) {
        if (!strcmp(val, "periodic")) {
            c->beacon_mode = FART_MAC_BEACON_PERIODIC;
        } else if (!strcmp(val, "silent")) {
            c->beacon_mode = FART_MAC_BEACON_SILENT;
        } else if (!strcmp(val, "silent-id")) {
            c->beacon_mode = FART_MAC_BEACON_SILENT_ID;
        } else {
            errf(err, errlen, "beacon_mode: expected periodic, silent or "
                              "silent-id");
            return -1;
        }
    } else if (!strcmp(name, "mode")) {
        if (!strcmp(val, "off")) {
            c->auth_mode = FART_MAC_AUTH_OFF;
        } else if (!strcmp(val, "verify-if-known")) {
            c->auth_mode = FART_MAC_AUTH_IF_KNOWN;
        } else if (!strcmp(val, "require")) {
            c->auth_mode = FART_MAC_AUTH_REQUIRE;
        } else {
            errf(err, errlen, "mode: expected off, verify-if-known or "
                              "require");
            return -1;
        }
    } else if (!strcmp(name, "ipv4_pool")) {
        char buf[64], *dash;
        uint32_t a, b;

        snprintf(buf, sizeof(buf), "%s", val);
        if (!strcmp(buf, "none")) {
            c->pool_ipv4_count = 0;
            return 0;
        }
        dash = strchr(buf, '-');
        if (dash)
            *dash++ = '\0';
        if (!dash || fd_parse_ipv4(trim(buf), &a) < 0 ||
            fd_parse_ipv4(trim(dash), &b) < 0 || b < a) {
            errf(err, errlen, "ipv4_pool: expected FIRST-LAST, for example "
                              "10.73.0.10-10.73.0.99, or 'none'");
            return -1;
        }
        c->pool_ipv4_first = a;
        c->pool_ipv4_count = b - a + 1;
    } else if (!strcmp(name, "gateway")) {
        c->gateway_set = true;
        if (!strcmp(val, "none")) {
            c->gateway = 0;
        } else if (!strcmp(val, "self")) {
            c->gateway_set = false;
        } else if (fd_parse_ipv4(val, &c->gateway) < 0) {
            errf(err, errlen, "gateway: expected A.B.C.D, 'self' or 'none'");
            return -1;
        }
    } else if (!strcmp(name, "ipv6_pool")) {
        char buf[80], *slash;
        uint64_t p;

        snprintf(buf, sizeof(buf), "%s", val);
        if (!strcmp(buf, "none")) {
            c->pool_ipv6_client_len = 0;
            return 0;
        }
        slash = strchr(buf, '/');
        if (slash)
            *slash++ = '\0';
        if (!slash || inet_pton(AF_INET6, buf, c->pool_ipv6) != 1 ||
            parse_u64(slash, 127, &p) < 0) {
            errf(err, errlen, "ipv6_pool: expected PREFIX/LENGTH, for "
                              "example fd00:73::/48, or 'none'");
            return -1;
        }
        c->pool_ipv6_len = (uint8_t)p;
        if (c->pool_ipv6_client_len == 0)
            c->pool_ipv6_client_len = 64;
    } else if (!strcmp(name, "dtn_ipn")) {
        char buf[64], *dash;
        uint64_t a, b;

        snprintf(buf, sizeof(buf), "%s", val);
        if (!strcmp(buf, "none")) {
            c->pool_ipn_count = 0;
            return 0;
        }
        dash = strchr(buf, '-');
        if (dash)
            *dash++ = '\0';
        if (!dash || parse_u64(trim(buf), UINT64_MAX - 1, &a) < 0 ||
            parse_u64(trim(dash), UINT64_MAX - 1, &b) < 0 || b < a ||
            a == 0) {
            errf(err, errlen, "dtn_ipn: expected FIRST-LAST node numbers "
                              "(from 1), or 'none'");
            return -1;
        }
        c->pool_ipn_first = a;
        c->pool_ipn_count = b - a + 1;
    } else if (!strcmp(name, "dns")) {
        char buf[256], *save = NULL;
        uint8_t a4[FART_MAC_DNS4_MAX][4] = { { 0 } };
        uint8_t a6[FART_MAC_DNS6_MAX][16] = { { 0 } };
        unsigned n4 = 0, n6 = 0;

        snprintf(buf, sizeof(buf), "%s", val);
        if (strcmp(buf, "none")) {
            for (char *w = strtok_r(buf, ", ", &save); w;
                 w = strtok_r(NULL, ", ", &save)) {
                uint32_t ip = 0;
                bool v6 = strchr(w, ':') != NULL;

                if (v6 ? n6 >= FART_MAC_DNS6_MAX : n4 >= FART_MAC_DNS4_MAX) {
                    errf(err, errlen, "dns: at most %u IPv4 and %u IPv6 "
                         "addresses", FART_MAC_DNS4_MAX, FART_MAC_DNS6_MAX);
                    return -1;
                }
                if (v6 ? inet_pton(AF_INET6, w, a6[n6]) != 1
                       : strcmp(w, "self") && (fd_parse_ipv4(w, &ip) < 0 ||
                                               ip == 0)) {
                    errf(err, errlen, "dns: expected none, or a list of "
                                      "self and IPv4 and IPv6 addresses");
                    return -1;
                }
                if (v6) {
                    n6++;
                } else {
                    a4[n4][0] = (uint8_t)(ip >> 24);
                    a4[n4][1] = (uint8_t)(ip >> 16);
                    a4[n4][2] = (uint8_t)(ip >> 8);
                    a4[n4][3] = (uint8_t)ip;
                    n4++;
                }
            }
        }
        memcpy(c->dns4, a4, sizeof(a4));
        memcpy(c->dns6, a6, sizeof(a6));
        c->dns4_n = (uint8_t)n4;
        c->dns6_n = (uint8_t)n6;
    } else if (!strcmp(name, "network")) {
        size_t n = strlen(val);

        if (n > FART_NET_NAME_MAX) {
            errf(err, errlen, "network: at most %u characters",
                 FART_NET_NAME_MAX);
            return -1;
        }
        if (!fart_mac_text_ok(val, n)) {
            errf(err, errlen, "network: printable ASCII without a blank");
            return -1;
        }
        snprintf(c->net_want, sizeof(c->net_want), "%s",
                 strcmp(val, "any") ? val : "");
    } else if (!strcmp(name, "request")) {
        char buf[64], *save = NULL;
        uint16_t r = 0;

        snprintf(buf, sizeof(buf), "%s", val);
        for (char *w = strtok_r(buf, ", ", &save); w;
             w = strtok_r(NULL, ", ", &save)) {
            if (!strcmp(w, "ipv4")) {
                r |= FART_REQ_IPV4;
            } else if (!strcmp(w, "ipv6")) {
                r |= FART_REQ_IPV6;
            } else if (!strcmp(w, "ipn")) {
                r |= FART_REQ_DTN_IPN;
            } else if (!strcmp(w, "dtn")) {
                r |= FART_REQ_DTN_EID;
            } else {
                errf(err, errlen, "request: a list of ipv4, ipv6, ipn, dtn");
                return -1;
            }
        }
        if (r == 0) {
            errf(err, errlen, "request: a list of ipv4, ipv6, ipn, dtn");
            return -1;
        }
        c->join_request = r;
    } else if (!strcmp(name, "route")) {
        char buf[64], *slash;
        struct fd_route r;
        uint64_t p = 0;

        memset(&r, 0, sizeof(r));
        snprintf(buf, sizeof(buf), "%s", val);
        if (!strcmp(buf, "none")) {
            c->nroutes = 0;
            return 0;
        }
        if (c->nroutes >= FD_ROUTES_MAX) {
            errf(err, errlen, "route: more than %d entries", FD_ROUTES_MAX);
            return -1;
        }
        if (strchr(buf, ':')) {
            r.v6 = true;
            if (parse_ipv6_net(buf, r.net6, &r.prefix, 128) < 0) {
                errf(err, errlen, "route: expected an IPv6 PREFIX/LENGTH");
                return -1;
            }
        } else if (strcmp(buf, "default")) {
            slash = strchr(buf, '/');
            if (slash)
                *slash++ = '\0';
            if (!slash || fd_parse_ipv4(buf, &r.net) < 0 ||
                parse_u64(slash, 32, &p) < 0 || p < 1) {
                errf(err, errlen, "route: expected A.B.C.D/PREFIX, an "
                                  "IPv6 PREFIX/LENGTH, 'default' or 'none'");
                return -1;
            }
            r.prefix = (uint8_t)p;
        }
        c->route[c->nroutes++] = r;
    } else if (!strcmp(name, "log_level")) {
        int l = fd_log_parse_level(val);
        if (l < 0) {
            errf(err, errlen, "log_level: expected error, warn, info, "
                              "debug or trace");
            return -1;
        }
        c->log_level = l;
    } else if (!strcmp(name, "cca_threshold_dbfs")) {
        if (!strcmp(val, "auto")) {
            c->cca_auto = true;
        } else if (parse_double(val, &c->cca_threshold_dbfs) < 0) {
            errf(err, errlen, "cca_threshold_dbfs: expected a number or "
                              "'auto'");
            return -1;
        } else {
            c->cca_auto = false;
        }
    } else if (!strcmp(name, "cca_min_busy_us")) {
        if (!strcmp(val, "auto")) {
            c->cca_min_busy_us = -1.0;
        } else if (parse_double(val, &c->cca_min_busy_us) < 0 ||
                   c->cca_min_busy_us < 0.0 || c->cca_min_busy_us > 1e6) {
            errf(err, errlen, "cca_min_busy_us: expected 0..1000000 or "
                              "'auto'");
            return -1;
        }
    } else if (!strcmp(name, "cca_noise_floor")) {
        if (!strcmp(val, "mean")) {
            c->cca_floor_min = false;
        } else if (!strcmp(val, "min")) {
            c->cca_floor_min = true;
        } else {
            errf(err, errlen, "cca_noise_floor: expected mean or min");
            return -1;
        }
    } else if (!strcmp(name, "ipv4")) {
        char buf[64], *slash;
        uint32_t ip;
        uint64_t p = 24;

        snprintf(buf, sizeof(buf), "%s", val);
        c->ipv4_auto = false;
        if (!strcmp(buf, "none")) {
            c->ipv4_prefix = 0;
            return 0;
        }
        if (!strcmp(buf, "auto")) {
            /* 10.73.H.L/16 from the node address; the station fills in
             * the last two bytes when it knows the address */
            c->ipv4_auto = true;
            c->ipv4[0] = (uint8_t)(FD_IPV4_AUTO_NET >> 24);
            c->ipv4[1] = (uint8_t)(FD_IPV4_AUTO_NET >> 16);
            c->ipv4[2] = c->ipv4[3] = 0;
            c->ipv4_prefix = FD_IPV4_AUTO_PREFIX;
            return 0;
        }
        slash = strchr(buf, '/');
        if (slash)
            *slash++ = '\0';
        if (fd_parse_ipv4(buf, &ip) < 0 ||
            (slash && (parse_u64(slash, 30, &p) < 0 || p < 1))) {
            errf(err, errlen, "ipv4: expected A.B.C.D/PREFIX (1..30), "
                              "'auto' or 'none'");
            return -1;
        }
        c->ipv4[0] = (uint8_t)(ip >> 24);
        c->ipv4[1] = (uint8_t)(ip >> 16);
        c->ipv4[2] = (uint8_t)(ip >> 8);
        c->ipv4[3] = (uint8_t)ip;
        c->ipv4_prefix = (uint8_t)p;
    } else if (!strcmp(name, "peer")) {
        char ip[64], addr[32];
        struct fd_peer p;

        if (c->npeers >= FD_PEERS_MAX) {
            errf(err, errlen, "peer: more than %d entries", FD_PEERS_MAX);
            return -1;
        }
        memset(&p, 0, sizeof(p));
        if (sscanf(val, "%63s %31s", ip, addr) != 2 ||
            (strchr(ip, ':') ? (p.v6 = true,
                                parse_ipv6_net(ip, p.ipv6, &p.len6, 128))
                             : fd_parse_ipv4_net(ip, &p.ipv4, &p.len4)) < 0 ||
            fd_parse_addr(addr, &p.addr) < 0 || p.addr == FART_ADDR_NONE ||
            p.addr == FART_ADDR_BROADCAST) {
            errf(err, errlen, "peer: expected 'A.B.C.D[/LENGTH] NODE_ADDRESS' "
                              "or 'IPV6[/LENGTH] NODE_ADDRESS'");
            return -1;
        }
        c->peer[c->npeers++] = p;
    } else if (!strcmp(name, "ipv6")) {
        uint8_t a[16], len;

        if (!strcmp(val, "off")) {
            c->ipv6_mode = FD_IPV6_OFF;
            c->ipv6_has_prefix = false;
        } else if (!strcmp(val, "auto") || !strcmp(val, "link-local")) {
            c->ipv6_mode = FD_IPV6_ON;
            c->ipv6_has_prefix = false;
        } else if (parse_ipv6_net(val, a, &len, 128) == 0 && len == 64 &&
                   !(a[0] == 0xff) && !(a[0] == 0xfe && (a[1] & 0xc0) == 0x80)) {
            c->ipv6_mode = FD_IPV6_ON;
            c->ipv6_has_prefix = true;
            memcpy(c->ipv6_prefix, a, 8);
        } else {
            errf(err, errlen, "ipv6: expected auto, off or a PREFIX/64 (the "
                              "interface identifier comes from the node "
                              "address)");
            return -1;
        }
    } else if (!strcmp(name, "prefix")) {
        uint8_t a[16], len;

        if (!strcmp(val, "auto")) {
            c->lan_has_prefix = false;
        } else if (parse_ipv6_net(val, a, &len, 128) == 0 && len == 64 &&
                   !(a[0] == 0xff) && !(a[0] == 0xfe && (a[1] & 0xc0) == 0x80)) {
            c->lan_has_prefix = true;
            memcpy(c->lan_prefix, a, 8);
        } else {
            errf(err, errlen, "prefix: expected auto or a PREFIX/64");
            return -1;
        }
    } else if (!strcmp(name, "default_route")) {
        bool on;

        if (!strcmp(val, "auto")) {
            c->lan_default = FD_LAN_DEFAULT_AUTO;
        } else if (parse_bool(val, &on) == 0) {
            c->lan_default = on ? FD_LAN_DEFAULT_YES : FD_LAN_DEFAULT_NO;
        } else {
            errf(err, errlen, "default_route: expected auto, yes or no");
            return -1;
        }
    } else if (!strcmp(name, "ipv6_gateway")) {
        if (!strcmp(val, "none")) {
            c->ipv6_gateway = FART_ADDR_NONE;
        } else if (fd_parse_addr(val, &c->ipv6_gateway) < 0 ||
                   c->ipv6_gateway == FART_ADDR_NONE ||
                   c->ipv6_gateway == FART_ADDR_BROADCAST) {
            errf(err, errlen, "ipv6_gateway: expected a node address or none");
            return -1;
        }
    } else if (!strcmp(name, "relay")) {
        bool on;
        if (!strcmp(val, "auto")) {
            c->relay = FD_RELAY_AUTO;
        } else if (!strcmp(val, "all")) {
            c->relay = FD_RELAY_ALL;
        } else if (parse_bool(val, &on) == 0 && !on) {
            c->relay = FD_RELAY_OFF;
        } else {
            errf(err, errlen, "relay: expected off, auto or all");
            return -1;
        }
    } else if (!strcmp(name, "hc")) {
        if (!strcmp(val, "auto")) {
            c->hc = FD_HC_AUTO;
        } else {
            bool on;
            if (parse_bool(val, &on) < 0) {
                errf(err, errlen, "hc: expected auto, on or off");
                return -1;
            }
            c->hc = on ? FD_HC_ON : FD_HC_OFF;
        }
    } else if (!strcmp(name, "traffic")) {
        if (fd_parse_traffic(val, &c->traffic) < 0) {
            errf(err, errlen, "traffic: expected DST,RATE_PPS,SIZE[,COUNT[,echo|udp]] "
                              "(size %u..%u) or 'off'", FD_TEST_HDR_LEN,
                 FART_MAC_MSDU_MAX);
            return -1;
        }
    }
    return 0;
}

int fd_config_set(struct fd_config *c, const char *section, const char *key,
                  const char *val, char *err, size_t errlen)
{
    char sec[32];
    const char *dot = strchr(key, '.');
    const struct key *k = NULL;
    uint64_t u, max;
    void *p;

    if (dot && (size_t)(dot - key) < sizeof(sec)) {
        memcpy(sec, key, (size_t)(dot - key));
        sec[dot - key] = '\0';
        section = sec;
        key = dot + 1;
    }
    /* [profile N]: the parameter set of one PHY profile (profile.h) */
    if (section && !strncmp(section, "profile", 7)) {
        int id = fd_profile_section(section);

        if (id <= 0) {
            errf(err, errlen, "[%s]: expected [profile N] with the number "
                 "of a PHY profile", section);
            return -1;
        }
        struct fd_profile_params *pp = &c->profile_params[id];

        if (fd_profile_params_set(pp, key, val, err, errlen) != 0)
            return -1;
        /* Only the burst PHY (profile 1) makes a burst in parts
         * (mod_begin, mod_pull); the linear PHYs do not. */
        if (!strcmp(key, "phy_stream") && pp->phy_stream &&
            fart_phy_profile_get((uint32_t)id)->framing !=
                FART_PHY_FRAMING_GMSK) {
            pp->phy_stream = false;
            pp->set &= ~FD_PP_STREAM;
            errf(err, errlen, "phy_stream: profile %d has no transmitter "
                 "in parts (only the burst profiles have one)", id);
            return -1;
        }
        return 0;
    }
    for (size_t i = 0; i < NKEYS; i++) {
        if (strcmp(keys[i].name, key) ||
            (section && strcmp(keys[i].section, section)))
            continue;
        if (k) {
            errf(err, errlen, "key '%s' is in more than one section, use "
                              "SECTION.%s", key, key);
            return -1;
        }
        k = &keys[i];
    }
    if (!k) {
        if (section)
            errf(err, errlen, "unknown key '%s' in [%s]", key, section);
        else
            errf(err, errlen, "unknown key '%s'", key);
        return -1;
    }
    p = (char *)c + k->off;
    switch (k->type) {
    case K_STR:
        if (strlen(val) >= k->size) {
            errf(err, errlen, "%s: longer than %zu characters", key,
                 k->size - 1);
            return -1;
        }
        memset(p, 0, k->size);
        memcpy(p, val, strlen(val));
        return 0;
    case K_U8: case K_U16: case K_U32: case K_U64:
        max = k->type == K_U8 ? 0xFF : k->type == K_U16 ? 0xFFFF :
              k->type == K_U32 ? 0xFFFFFFFFull : UINT64_MAX;
        if (parse_u64(val, max, &u) < 0) {
            errf(err, errlen, "%s: expected an integer 0..%llu", key,
                 (unsigned long long)max);
            return -1;
        }
        if (k->type == K_U8)
            *(uint8_t *)p = (uint8_t)u;
        else if (k->type == K_U16)
            *(uint16_t *)p = (uint16_t)u;
        else if (k->type == K_U32)
            *(uint32_t *)p = (uint32_t)u;
        else
            *(uint64_t *)p = u;
        return 0;
    case K_BOOL:
        if (parse_bool(val, p) < 0) {
            errf(err, errlen, "%s: expected yes or no", key);
            return -1;
        }
        return 0;
    case K_DBL:
        if (parse_double(val, p) < 0) {
            errf(err, errlen, "%s: expected a number", key);
            return -1;
        }
        return 0;
    case K_SPECIAL:
        if (!strcmp(k->section, "uplink") ||
            (!strcmp(k->section, "lan") &&
             (!strcmp(k->name, "ipv4") || !strcmp(k->name, "interface"))))
            return set_uplink(c, k->section, k->name, val, err, errlen);
        return set_special(c, k->name, val, err, errlen);
    }
    return -1;
}

/* Deepest nesting of "include" lines. */
#define INCLUDE_DEPTH_MAX 4

static int load_file(struct fd_config *c, const char *path, int depth,
                     char *err, size_t errlen);

/*
 * "include = PATH": load PATH at this point, so that its values replace
 * the values before the line and later lines replace its values. A
 * relative PATH is relative to the directory of the including file.
 * "-PATH" is optional: a missing file is no error (a file that a
 * program writes, for example the radio settings of a UI). The section
 * of the including file stays as it was after the line.
 */
static int load_include(struct fd_config *c, const char *from,
                        const char *val, int depth, int ln, char *err,
                        size_t errlen)
{
    char path[FD_PATH_MAX + 64];
    bool optional = val[0] == '-';
    const char *p = optional ? val + 1 : val;
    const char *slash = strrchr(from, '/');
    FILE *f;

    if (!*p) {
        errf(err, errlen, "%s:%d: include needs a path", from, ln);
        return -1;
    }
    if (depth >= INCLUDE_DEPTH_MAX) {
        errf(err, errlen, "%s:%d: include nested deeper than %d", from, ln,
             INCLUDE_DEPTH_MAX);
        return -1;
    }
    if (p[0] != '/' && slash)
        snprintf(path, sizeof(path), "%.*s/%s", (int)(slash - from), from, p);
    else
        snprintf(path, sizeof(path), "%s", p);
    if (optional) {
        f = fopen(path, "r");
        if (!f && errno == ENOENT)
            return 0;
        if (f)
            fclose(f);
    }
    return load_file(c, path, depth + 1, err, errlen);
}

static int load_file(struct fd_config *c, const char *path, int depth,
                     char *err, size_t errlen)
{
    char line[512], section[32] = "", msg[256];
    FILE *f = fopen(path, "r");
    int ln = 0;

    if (!f) {
        errf(err, errlen, "%s: %s", path, strerror(errno));
        return -1;
    }
    while (fgets(line, sizeof(line), f)) {
        char *s, *eq, *key, *val;

        ln++;
        /* Comments: '#' or ';' at line start or after whitespace. */
        for (s = line; *s; s++)
            if ((*s == '#' || *s == ';') &&
                (s == line || isspace((unsigned char)s[-1]))) {
                *s = '\0';
                break;
            }
        s = trim(line);
        if (!*s)
            continue;
        if (*s == '[') {
            char *e = strchr(s, ']');
            if (!e || e[1] || (size_t)(e - s - 1) >= sizeof(section)) {
                errf(err, errlen, "%s:%d: bad section header", path, ln);
                goto fail;
            }
            *e = '\0';
            snprintf(section, sizeof(section), "%s", trim(s + 1));
            continue;
        }
        eq = strchr(s, '=');
        if (eq) {
            *eq = '\0';
            key = trim(s);
            val = trim(eq + 1);
            if (!strcmp(key, "include")) {
                /* a line of its own, in any section or before the first */
                if (load_include(c, path, val, depth, ln, err, errlen) < 0)
                    goto fail;
                continue;
            }
        }
        if (!eq || !section[0]) {
            errf(err, errlen, "%s:%d: expected [section] or key = value",
                 path, ln);
            goto fail;
        }
        if (strchr(key, '.')) {
            errf(err, errlen, "%s:%d: unknown key '%s'", path, ln, key);
            goto fail;
        }
        if (fd_config_set(c, section, key, val, msg, sizeof(msg)) < 0) {
            errf(err, errlen, "%s:%d: %s", path, ln, msg);
            goto fail;
        }
    }
    fclose(f);
    return 0;
fail:
    fclose(f);
    return -1;
}

int fd_config_load(struct fd_config *c, const char *path, char *err,
                   size_t errlen)
{
    return load_file(c, path, 0, err, errlen);
}

/* A host name in lower case (RFC 1123): labels of a-z, 0-9 and '-'
 * between dots, none empty and none with a '-' at its start or end.
 * The empty text means no name. */
static bool host_name_ok(const char *s)
{
    size_t len = 0;
    char prev = '.';

    if (!*s)
        return true;
    for (; *s; prev = *s++) {
        if (*s == '.') {
            if (len == 0 || prev == '-')
                return false;
            len = 0;
        } else if ((*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9') ||
                   (*s == '-' && len > 0)) {
            len++;
        } else {
            return false;
        }
    }
    return len > 0 && prev != '-';
}

int fd_config_finish(struct fd_config *c, char *err, size_t errlen)
{
    size_t n = strlen(c->name);

    if (n == 0) {
        errf(err, errlen, "station name is empty");
        return -1;
    }
    for (size_t i = 0; i < n; i++)
        if (!isgraph((unsigned char)c->name[i]) || c->name[i] == '/') {
            errf(err, errlen, "station name: printable characters without "
                              "'/' only");
            return -1;
        }
    if (c->route_metric > FD_ROUTE_METRIC_MAX) {
        errf(err, errlen, "client.route_metric: 0..%d", FD_ROUTE_METRIC_MAX);
        return -1;
    }
    if (!(c->busy_share_pct > 0.0 && c->busy_share_pct <= 100.0) ||
        !(c->busy_clear_pct >= 0.0 && c->busy_clear_pct < c->busy_share_pct)) {
        errf(err, errlen, "busy.share_pct must be above 0 and at most 100, "
                          "busy.clear_pct from 0 to below share_pct");
        return -1;
    }
    if (!(c->burst_log_max_mb >= 0.01 && c->burst_log_max_mb <= 4096.0)) {
        errf(err, errlen, "test.burst_log_max_mb must be 0.01 to 4096");
        return -1;
    }
    if (c->burst_log_files > 99) {
        errf(err, errlen, "test.burst_log_files must be 0 to 99");
        return -1;
    }
    if (c->busy_window_s < 3 || c->busy_window_s > 60) {
        errf(err, errlen, "busy.window_s must be 3 to 60");
        return -1;
    }
    if (!(c->busy_carrier_db >= 3.0 && c->busy_carrier_db <= 60.0)) {
        errf(err, errlen, "busy.carrier_db must be 3 to 60");
        return -1;
    }
    if (c->rec_budget_mb < 1) {
        errf(err, errlen, "rec.budget_mb must be at least 1");
        return -1;
    }
    if (c->lan_if[0] && (c->lan_ra_interval_s < 4 || c->lan_ra_interval_s > 1800)) {
        errf(err, errlen, "lan.ra_interval_s must be 4 to 1800");
        return -1;
    }
    if (c->lan_if[0] && !strcmp(c->lan_if, c->tun_name)) {
        errf(err, errlen, "lan.interface is the wired network behind the "
                          "station, not %s", c->tun_name);
        return -1;
    }
    if (c->lan_ula_subnet == FART_ULA_SUBNET_SELF) {
        errf(err, errlen, "lan.ula_subnet: 1..0xFFFF (subnet 0 holds the "
                          "station itself)");
        return -1;
    }
    if ((c->uplink_if[0] || c->uplink_auto) &&
        c->role != FART_MAC_ROLE_HOTSPOT) {
        errf(err, errlen, "uplink.interface needs the role hotspot");
        return -1;
    }
    if (c->uplink_if[0] && !strcmp(c->uplink_if, c->tun_name)) {
        errf(err, errlen, "uplink.interface must not be the radio link %s",
             c->tun_name);
        return -1;
    }
    if (c->uplink_if[0] && !strcmp(c->uplink_if, c->lan_if) &&
        c->uplink_ipv6 != FD_FWD_OFF) {
        errf(err, errlen, "uplink.ipv6 must be off when the uplink is also "
                          "lan.interface");
        return -1;
    }
    if (c->lan_ipv4 == FD_FWD_NAT &&
        (c->role != FART_MAC_ROLE_CLIENT || !c->lan_if[0])) {
        errf(err, errlen, "lan.ipv4 = nat needs the role client and "
                          "lan.interface");
        return -1;
    }
    if (!c->netfilter_cmd[0] && (c->lan_ipv4 == FD_FWD_NAT ||
        ((c->uplink_if[0] || c->uplink_auto) &&
         c->uplink_ipv4 == FD_FWD_NAT))) {
        errf(err, errlen, "NAT needs net.netfilter_cmd");
        return -1;
    }
    if (c->callsign_all && !c->callsign[0]) {
        errf(err, errlen, "callsign_all needs a callsign");
        return -1;
    }
    {
        struct fart_rf_txdc t;
        double g, ph;
        char tail;

        if (fart_rf_txdc_parse(&t, c->tx_dc) < 0) {
            errf(err, errlen, "tx_dc: expected I:Q[, I:Q ...], each value "
                              "in -1..1, at most %d levels",
                 FART_RF_TXDC_LEVELS);
            return -1;
        }
        if (c->tx_dpd[0]) {
            struct fart_dpd_set *ds = malloc(sizeof(*ds));
            char e2[200];

            if (!ds || fart_dpd_set_load(ds, c->tx_dpd, e2, sizeof(e2)) < 0) {
                errf(err, errlen, "tx_dpd: %s", ds ? e2 : "out of memory");
                free(ds);
                return -1;
            }
            free(ds);
        }
        if (c->tx_dc_lo_steps < 128 ||
            c->tx_dc_lo_steps > 8192 || c->tx_dc_boot_shots < 1 ||
            c->tx_dc_boot_shots > 32) {
            errf(err, errlen, "tx_dc_lo_steps: 128..8192, "
                 "tx_dc_boot_shots: 1..32");
            return -1;
        }
        if (c->rx_iq[0] && strcmp(c->rx_iq, "off") &&
            strcmp(c->rx_iq, "blind") &&
            sscanf(c->rx_iq, "%lf:%lf%c", &g, &ph, &tail) != 2) {
            errf(err, errlen, "rx_iq: expected off, blind or "
                              "GAIN_DB:PHASE_DEG");
            return -1;
        }
    }
    if (c->agg_max_frames > FART_MAC_BA_WINDOW) {
        errf(err, errlen, "agg_max_frames: 1..%u", FART_MAC_BA_WINDOW);
        return -1;
    }
    {
        /* The radio has one digital level: the one of the profile in
         * use, if its parameter set has one. */
        struct fd_profile_params pp;

        fd_profile_params_get(c, c->profile, &pp);
        if (pp.set & FD_PP_TX_LEVEL)
            c->tx_level = pp.tx_level;
    }
    if (c->duty_cycle_pct > 100) {
        errf(err, errlen, "duty_cycle_pct: 0..100");
        return -1;
    }
    if (c->mtu && (c->mtu < 68 || c->mtu > FART_MAC_MSDU_MAX)) {
        errf(err, errlen, "mtu: 68..%u", FART_MAC_MSDU_MAX);
        return -1;
    }
    if (!fd_backend_find(c->backend)) {
        char names[128];

        fd_backend_names(names, sizeof(names));
        errf(err, errlen, "radio backend \"%s\": not built into this fartd "
             "(%s)", c->backend, names);
        return -1;
    }
    if (strcmp(c->radio_active, "tx") && strcmp(c->radio_active, "always")) {
        errf(err, errlen, "radio active: expected tx or always");
        return -1;
    }
    if (c->sim_helper &&
        !(fd_backend_flags(c->backend) & FD_BACKEND_MEDIUM)) {
        errf(err, errlen, "sim_helper: only with the virtual backend");
        return -1;
    }
    if (c->sim_frontend &&
        (!(fd_backend_flags(c->backend) & FD_BACKEND_MEDIUM) ||
         (fd_backend_flags(c->backend) & FD_BACKEND_SPLIT))) {
        errf(err, errlen, "sim_frontend: only with the virtual backend");
        return -1;
    }
    if (fd_backend_flags(c->backend) & FD_BACKEND_SPLIT) {
        /* the corrections of the receiver run in the PHY of fartd, which
         * gets no samples here */
        if (c->low_if_hz != 0.0 ||
            (c->rx_iq[0] && strcmp(c->rx_iq, "off"))) {
            errf(err, errlen, "backend %s: low_if_hz and rx_iq need the "
                 "front end in fartd", c->backend);
            return -1;
        }
        if (c->fe_spectrum_ms > 1000) {
            errf(err, errlen, "fe_spectrum_ms: 0..1000");
            return -1;
        }
    }
    if (c->att1_db > 31.5 || c->att2_db > 31.5) {
        errf(err, errlen, "att1_db, att2_db: 0..31.5");
        return -1;
    }
    {
        struct fd_txlevel lv[FD_TXLEVELS_MAX];
        int nl = fd_txpower_parse(c->txpower_levels, c->tx_level,
                                  c->pa_off_loss_db, lv);

        if (nl < 0) {
            errf(err, errlen, "txpower levels: DBM:PA:MIXER_DB:DAC_DB:CAL, "
                 "... (DBM a number up to 37 or est, PA 0|1, mixer "
                 "-37.5..-7.5, DAC -9|-6|-3|0, CAL yes|no, at most %d)",
                 FD_TXLEVELS_MAX);
            return -1;
        }
        if (c->txpower_last) {
            /* the start level is chosen at the start (stored level,
             * fd_txpower_pick_start()); one level must be allowed */
            if (!c->level_file[0]) {
                errf(err, errlen, "txpower index = last needs level_file");
                return -1;
            }
            if (nl > 0 && fd_txpower_pick_start(lv, nl, c, -1, "", NAN,
                                                NULL, 0, NULL) < 0) {
                errf(err, errlen, "txpower: no level is allowed");
                return -1;
            }
        } else if (nl > 0 && c->txpower_index >= (uint32_t)nl) {
            errf(err, errlen, "txpower index: 0..%d", nl - 1);
            return -1;
        }
        if (nl > 0 && !c->txpower_last &&
            !fd_txpower_allowed(&lv[c->txpower_index], c)) {
            errf(err, errlen, "txpower level %s uses the PA: it needs "
                 "pa_allow = yes, a calibrated level and a drive up to "
                 "pa_max_drive_db (%s)", lv[c->txpower_index].name,
                 fd_txpower_refusal(&lv[c->txpower_index], c));
            return -1;
        }
    }
    if (c->tx_level < 0 || c->tx_level > 1) {
        errf(err, errlen, "tx_level: 0..1");
        return -1;
    }
    if (!fart_mac_text_ok(c->net_name, strlen(c->net_name))) {
        errf(err, errlen, "hotspot.network_name: printable ASCII without a "
                          "blank");
        return -1;
    }
    if (!host_name_ok(c->dtn_domain)) {
        errf(err, errlen, "hotspot.dtn_domain '%s': a host name, labels of "
             "a-z, 0-9 and '-' between dots, no label empty or with '-' "
             "at its start or end", c->dtn_domain);
        return -1;
    }
    if (c->role != FART_MAC_ROLE_PEER && !c->callsign[0]) {
        errf(err, errlen, "role %s needs a callsign",
             c->role == FART_MAC_ROLE_HOTSPOT ? "hotspot" : "client");
        return -1;
    }
    /* A hotspot is a closed network by default: only verified keys join. */
    if (c->role == FART_MAC_ROLE_HOTSPOT && c->hotspot_open &&
        c->auth_mode == FART_MAC_AUTH_REQUIRE) {
        errf(err, errlen, "hotspot.open = yes and auth.mode = require: an "
                          "open hotspot takes stations without a verified "
                          "key (open = no closes it)");
        return -1;
    }
    if (c->role == FART_MAC_ROLE_HOTSPOT && !c->hotspot_open)
        c->auth_mode = FART_MAC_AUTH_REQUIRE;
    if (c->role == FART_MAC_ROLE_CLIENT && c->ipv4_prefix &&
        (c->join_request & FART_REQ_IPV4)) {
        errf(err, errlen, "a client that asks the hotspot for an IPv4 "
                          "address must not set net.ipv4 (use ipv4 = none)");
        return -1;
    }
    if (c->auth_sign && !c->callsign[0]) {
        errf(err, errlen, "auth.sign = yes needs station.callsign, because "
                          "the key is bound to it (sign = no for a station "
                          "without a callsign)");
        return -1;
    }
    /* The files of the keys: fartd-NAME.key and fartd-NAME.known_keys in
     * the working directory, as the control socket. fartd makes the key
     * at its first start (station.c). */
    if (c->auth_sign && !c->auth_key[0] &&
        snprintf(c->auth_key, sizeof(c->auth_key), "fartd-%s.key",
                 c->name) >= (int)sizeof(c->auth_key)) {
        errf(err, errlen, "auth.key: path too long");
        return -1;
    }
    if (c->auth_mode != FART_MAC_AUTH_OFF && !c->known_keys[0] &&
        snprintf(c->known_keys, sizeof(c->known_keys), "fartd-%s.known_keys",
                 c->name) >= (int)sizeof(c->known_keys)) {
        errf(err, errlen, "auth.known_keys: path too long");
        return -1;
    }
    if (c->role == FART_MAC_ROLE_HOTSPOT) {
        if (c->dns4_n && !c->pool_ipv4_count) {
            errf(err, errlen, "hotspot.dns: IPv4 servers need ipv4_pool");
            return -1;
        }
        if (c->dns6_n && !c->pool_ipv6_client_len) {
            errf(err, errlen, "hotspot.dns: IPv6 servers need ipv6_pool");
            return -1;
        }
        if (c->pool_ipv4_count && !c->ipv4_prefix) {
            errf(err, errlen, "hotspot.ipv4_pool needs net.ipv4: the "
                              "clients get the prefix length of the hotspot");
            return -1;
        }
        if (c->pool_ipv4_count &&
            c->ipv4_prefix < FART_MAC_POOL_IPV4_PREFIX_MIN) {
            errf(err, errlen, "hotspot.ipv4_pool: the subnet of net.ipv4 "
                              "must be /%u or longer, the clients take no "
                              "shorter prefix", FART_MAC_POOL_IPV4_PREFIX_MIN);
            return -1;
        }
        if (c->pool_ipv4_count) {
            uint32_t own = (uint32_t)c->ipv4[0] << 24 | c->ipv4[1] << 16 |
                           c->ipv4[2] << 8 | c->ipv4[3];
            uint32_t mask = ~0u << (32 - c->ipv4_prefix);
            uint32_t last = c->pool_ipv4_first + c->pool_ipv4_count - 1;
            if ((c->pool_ipv4_first & mask) != (own & mask) ||
                (last & mask) != (own & mask)) {
                errf(err, errlen, "hotspot.ipv4_pool is not inside the "
                                  "subnet of net.ipv4");
                return -1;
            }
        }
        if (c->pool_ipv6_client_len &&
            (c->pool_ipv6_client_len > 128 ||
             c->pool_ipv6_client_len <= c->pool_ipv6_len)) {
            errf(err, errlen, "hotspot.ipv6_client_len must be longer than "
                              "the prefix of ipv6_pool, at most 128");
            return -1;
        }
        if (c->pool_ipv6_client_len &&
            (c->pool_ipv6_len < FART_MAC_POOL_IPV6_LEN_MIN ||
             c->pool_ipv6_client_len < FART_MAC_POOL_IPV6_CLIENT_MIN)) {
            errf(err, errlen, "hotspot.ipv6_pool must be /%u or longer and "
                              "ipv6_client_len %u or more, the clients take "
                              "no shorter prefix", FART_MAC_POOL_IPV6_LEN_MIN,
                 FART_MAC_POOL_IPV6_CLIENT_MIN);
            return -1;
        }
        if (c->pool_ipv6_client_len && c->ipv6_mode != FD_IPV6_OFF) {
            /* The radio link is the sub-prefix 0 of the pool, as a /64
             * (the clients get the sub-prefixes 1, 2, ...). */
            uint8_t radio[8] = { 0 };

            if (c->pool_ipv6_len > 64) {
                errf(err, errlen, "hotspot.ipv6_pool: the prefix must be /64 "
                                  "or shorter for IPv6 on the radio link "
                                  "(or net.ipv6 = off)");
                return -1;
            }
            for (unsigned b = 0; b < c->pool_ipv6_len; b++)
                radio[b / 8] |= c->pool_ipv6[b / 8] & (0x80u >> (b % 8));
            if (c->ipv6_has_prefix && memcmp(radio, c->ipv6_prefix, 8)) {
                errf(err, errlen, "net.ipv6: a hotspot with an ipv6_pool "
                                  "uses the sub-prefix 0 of the pool as the "
                                  "radio prefix; leave net.ipv6 = auto");
                return -1;
            }
        }
    }
    if (c->tun_backlog == 0)
        c->tun_backlog = 1;
    if (!c->control[0] &&
        snprintf(c->control, sizeof(c->control), "fartd-%s.ctl", c->name) >=
            (int)sizeof(c->control)) {
        errf(err, errlen, "control socket path too long");
        return -1;
    }
    return 0;
}
