/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "model.h"

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum ktype { T_STR, T_DSTR /* "-" = "" */, T_HEX, T_U, T_INT, T_UL, T_ULL,
             T_DBL, T_BOOL, T_ONOFF };

struct key {
    const char *name;
    enum ktype type;
    size_t off, size;
};

#define F(k, t, m) { k, t, offsetof(struct fu_station, m), \
                     sizeof(((struct fu_station *)0)->m) }

static const struct key keys[] = {
    F("status.callsign", T_STR, callsign),
    F("status.name", T_STR, name),
    F("status.phy_name", T_STR, phy_name),
    F("status.backend", T_STR, backend),
    F("status.ipv4", T_STR, ipv4),
    F("status.tun", T_STR, tun),
    F("status.tx_inhibit_reason", T_STR, inhibit_reason),
    F("status.address", T_U, addr),
    F("status.address_mode", T_STR, addr_mode),
    F("status.address_state", T_STR, addr_state),
    F("status.address_conflict_with", T_STR, addr_with),
    F("status.address_moved", T_ULL, addr_moved),
    F("status.phy_profile", T_U, profile),
    F("mac.rate_profile_lo", T_U, rate_lo),
    F("mac.rate_profile_hi", T_U, rate_hi),
    F("status.radio_rate_fixed", T_U, radio_rate_fixed),
    F("status.rf_center_hz", T_DBL, rf_center_hz),
    F("status.freq_corr_hz", T_DBL, freq_corr_hz),
    F("status.occupied_bw_hz", T_DBL, occupied_bw_hz),
    F("status.hello_interval_ms", T_U, hello_ms),
    F("status.tx_enable", T_BOOL, tx_enable),
    F("status.tx_active", T_BOOL, tx_active),
    F("status.txpower", T_STR, txpower),
    F("status.txpower_pa", T_INT, txpower_pa),
    F("txpower.name", T_STR, txpower),
    F("txpower.pa", T_INT, txpower_pa),
    F("txpower.index", T_INT, txpower_index),
    F("status.txpower_dbm", T_DBL, txpower_dbm),
    F("txpower.dbm", T_DBL, txpower_dbm),
    F("radio.att1_db", T_DBL, att1_db),
    F("radio.att2_db", T_DBL, att2_db),
    F("radio.rx_lna_db", T_INT, rx_lna_db),
    F("radio.rx_pga_db", T_INT, rx_pga_db),
    F("status.txdc_state", T_STR, txdc_state),
    F("status.queue_len", T_UL, queue_len),
    F("status.max_msdu", T_U, max_msdu),
    F("status.time_s", T_DBL, time_s),
    F("status.pid", T_UL, pid),
    F("status.busy_state", T_STR, busy_state),
    F("status.busy_cause", T_STR, busy_cause),
    F("status.busy_share_pct", T_DBL, busy_share_pct),
    F("status.busy_carrier_db", T_DBL, busy_carrier_db),
    F("status.scan", T_BOOL, scan),
    F("status.rx_state", T_STR, rx_state),
    F("status.rx_state_s", T_DBL, rx_state_s),
    F("mac.msdu_queued", T_ULL, mac.msdu_queued),
    F("mac.msdu_sent", T_ULL, mac.msdu_sent),
    F("mac.msdu_delivered", T_ULL, mac.msdu_delivered),
    F("mac.msdu_dropped", T_ULL, mac.msdu_dropped),
    F("mac.msdu_bytes_delivered", T_ULL, mac.msdu_bytes_delivered),
    F("mac.tx_mpdu", T_ULL, mac.tx_mpdu),
    F("mac.rx_mpdu", T_ULL, mac.rx_mpdu),
    F("mac.tx_data", T_ULL, mac.tx_data),
    F("mac.rx_data", T_ULL, mac.rx_data),
    F("mac.tx_retry", T_ULL, mac.tx_retry),
    F("mac.tx_fail", T_ULL, mac.tx_fail),
    F("mac.ack_timeout", T_ULL, mac.ack_timeout),
    F("mac.rx_bad", T_ULL, mac.rx_bad),
    F("mac.rx_dup", T_ULL, mac.rx_dup),
    F("mac.queue_full", T_ULL, mac.queue_full),
    F("mac.cca_busy", T_ULL, mac.cca_busy),
    F("mac.access_n", T_ULL, mac.access_n),
    F("mac.access_wait_s", T_DBL, mac.access_wait_s),
    F("mac.rx_agg_mpdu", T_ULL, mac.rx_agg_mpdu),
    F("mac.tx_ba", T_ULL, mac.tx_ba),
    F("mac.airtime_tx_s", T_DBL, mac.airtime_tx_s),
    F("mac.tx_duty", T_DBL, mac.tx_duty),
    F("phy.detected", T_ULL, phy.detected),
    F("phy.crc_ok", T_ULL, phy.crc_ok),
    F("phy.crc_fail", T_ULL, phy.crc_fail),
    F("phy.header_errors", T_ULL, phy.header_errors),
    F("phy.bursts_tx", T_ULL, phy.bursts_tx),
    F("phy.raw_bit_rate", T_DBL, phy.raw_bit_rate),
    F("phy.noise_floor_dbfs", T_DBL, phy.noise_floor_dbfs),
    F("phy.blocks", T_DBL, load.blocks),
    F("phy.blocks_cca_busy", T_DBL, load.blocks_busy),
    F("mac.msdu_delay_s", T_DBL, load.msdu_delay_s),
    F("timing.sifs_us", T_DBL, load.sifs_us),
    F("timing.ack_air_us", T_DBL, load.ack_air_us),
    F("timing.rx_latency_us", T_DBL, load.rx_latency_us),
    F("timing.data_air_ping_us", T_DBL, load.data_air_ping_us),
    F("timing.access_wait_us", T_DBL, load.access_wait_us),
    F("test.traffic", T_ONOFF, test.traffic_on),
    F("test.tx", T_ULL, test.tx),
    F("test.tx_bytes", T_ULL, test.tx_bytes),
    F("test.tx_refused", T_ULL, test.tx_refused),
    F("auth.mode", T_STR, auth_mode),
    F("auth.sign", T_INT, auth_sign),
    F("auth.fp", T_STR, auth_fp),
    F("status.role", T_STR, role),
    F("status.uplink", T_STR, uplink),
    F("uplink.interface", T_DSTR, uplink_if),
    F("uplink.state", T_STR, uplink),
    F("uplink.ipv4", T_STR, uplink_ipv4),
    F("wake.state", T_STR, wake_state),
    F("wake.clients_present", T_INT, wake_clients_present),
    F("assoc.state", T_STR, assoc.state),
    F("assoc.hotspot", T_HEX, assoc.hotspot),
    F("assoc.hotspot_callsign", T_DSTR, assoc.hotspot_callsign),
    F("assoc.network_name", T_DSTR, assoc.network_name),
    F("assoc.network_want", T_DSTR, assoc.network_want),
    F("assoc.closed", T_INT, assoc.closed),
    F("assoc.open", T_INT, assoc.open),
    F("assoc.reject_reason", T_STR, assoc.reject_reason),
    F("assoc.lease_left_s", T_DBL, assoc.lease_left_s),
    F("assoc.ipv4", T_DSTR, assoc.ipv4),
    F("assoc.gateway", T_DSTR, assoc.gateway),
    F("assoc.dns", T_DSTR, assoc.dns),
    F("assoc.uplink", T_INT, assoc.uplink),
    F("assoc.clients", T_INT, assoc.clients),
};

static void set_value(struct fu_station *st, const struct key *k,
                      const char *v)
{
    char *p = (char *)st + k->off;

    switch (k->type) {
    case T_STR:
        snprintf(p, k->size, "%s", v);
        break;
    case T_DSTR:
        snprintf(p, k->size, "%s", strcmp(v, "-") ? v : "");
        break;
    case T_HEX:
        *(unsigned *)p = (unsigned)strtoul(v, NULL, 16);
        break;
    case T_U:
        *(unsigned *)p = (unsigned)strtoul(v, NULL, 0);
        break;
    case T_INT:
        *(int *)p = (int)strtol(v, NULL, 0);
        break;
    case T_UL:
        *(unsigned long *)p = strtoul(v, NULL, 0);
        break;
    case T_ULL:
        *(unsigned long long *)p = strtoull(v, NULL, 0);
        break;
    case T_DBL:
        *(double *)p = strtod(v, NULL);
        break;
    case T_BOOL:
        *(bool *)p = strtol(v, NULL, 0) != 0;
        break;
    case T_ONOFF:
        *(bool *)p = !strcmp(v, "on");
        break;
    }
}

static void parse_kv(struct fu_station *st, const char *k, const char *v)
{
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
        if (!strcmp(keys[i].name, k)) {
            set_value(st, &keys[i], v);
            return;
        }
}

/* A text field of a row: "-" is empty. */
static void row_str(char *out, size_t len, const char *v)
{
    snprintf(out, len, "%s", strcmp(v, "-") ? v : "");
}

/* The fields of a neighbour or stranger row that both have. */
static bool row_auth(struct fu_neighbour *n, const char *t, const char *v)
{
    if (!strcmp(t, "auth"))
        row_str(n->auth, sizeof(n->auth), v);
    else if (!strcmp(t, "key") || !strcmp(t, "id"))
        row_str(n->key_id, sizeof(n->key_id), v);
    else if (!strcmp(t, "fp"))
        row_str(n->fp, sizeof(n->fp), v);
    else if (!strcmp(t, "key_state"))
        row_str(n->key_state, sizeof(n->key_state), v);
    else if (!strcmp(t, "auth_req"))
        n->auth_req = strtol(v, NULL, 0) != 0;
    else if (!strcmp(t, "asked_key_age_s"))
        n->asked_key_age_s = strtod(v, NULL);
    else
        return false;
    return true;
}

static void row_init(struct fu_neighbour *n)
{
    memset(n, 0, sizeof(*n));
    n->rx_frames = -1;
    n->tx_retry = -1;
    n->asked_key_age_s = -1;
    snprintf(n->callsign, sizeof(n->callsign), "-");
    snprintf(n->role, sizeof(n->role), "peer");
}

/*
 * The "key=value" fields of a table row, one call of fn for each. A word
 * without "=" belongs to the value before it: a network name may have
 * spaces.
 */
static void row_fields(char *fields, void (*fn)(void *, const char *, char *),
                       void *arg)
{
    char *k = NULL, *v = NULL, *p = fields;

    while (*p) {
        char *w = p, *eq;

        p += strcspn(p, " ");
        if (*p)
            *p++ = '\0';
        eq = strchr(w, '=');
        if (eq) {
            if (k)
                fn(arg, k, v);
            *eq = '\0';
            k = w;
            v = eq + 1;
        } else if (k && w[0]) {
            /* join it to the value: the space was there */
            w[-1] = ' ';
        }
    }
    if (k)
        fn(arg, k, v);
}

static void parse_neighbour(struct fu_station *st, char *fields)
{
    struct fu_neighbour n;
    char *save = NULL;

    if (st->n_nb >= FU_MAX_NB)
        return;
    row_init(&n);
    for (char *t = strtok_r(fields, " ", &save); t;
         t = strtok_r(NULL, " ", &save)) {
        char *v = strchr(t, '=');
        if (!v)
            continue;
        *v++ = '\0';
        if (row_auth(&n, t, v)) {
            continue;
        } else if (!strcmp(t, "addr")) {
            n.addr = (unsigned)strtoul(v, NULL, 0);
        } else if (!strcmp(t, "callsign")) {
            snprintf(n.callsign, sizeof(n.callsign), "%s", v);
        } else if (!strcmp(t, "ipv4")) {
            if (strcmp(v, "-"))
                snprintf(n.ipv4, sizeof(n.ipv4), "%.*s",
                         (int)strcspn(v, "/"), v);
        } else if (!strcmp(t, "last_heard_s")) {
            n.last_heard_s = strtod(v, NULL);
        } else if (!strcmp(t, "rssi_dbfs") || !strcmp(t, "rssi_db")) {
            /* rssi_db (the last frame, fartd) after rssi_dbfs (MAC);
             * "nan" when fartd has no frame of its own */
            double x = strtod(v, NULL);
            if (isfinite(x))
                n.rssi_db = x;
        } else if (!strcmp(t, "snr_db")) {
            n.snr_db = strtod(v, NULL);
        } else if (!strcmp(t, "cfo_hz")) {
            char *end;
            n.cfo_hz = strtod(v, &end);
            n.has_cfo = end != v && isfinite(n.cfo_hz);
        } else if (!strcmp(t, "rx_frames")) {
            n.rx_frames = strtoll(v, NULL, 0);
        } else if (!strcmp(t, "tx_retry")) {
            n.tx_retry = strtoll(v, NULL, 0);
        } else if (!strcmp(t, "tx_profile")) {
            n.tx_profile = (unsigned)strtoul(v, NULL, 0);
        } else if (!strcmp(t, "rx_profile")) {
            n.rx_profile = (unsigned)strtoul(v, NULL, 0);
        } else if (!strcmp(t, "role")) {
            snprintf(n.role, sizeof(n.role), "%s", v);
        } else if (!strcmp(t, "partner")) {
            n.partner = strtol(v, NULL, 0) != 0;
        }
    }
    st->nb[st->n_nb++] = n;
}

static void client_field(void *arg, const char *k, char *v)
{
    struct fu_client *c = arg;

    if (!strcmp(k, "addr"))
        c->addr = (unsigned)strtoul(v, NULL, 16);
    else if (!strcmp(k, "callsign"))
        row_str(c->callsign, sizeof(c->callsign), v);
    else if (!strcmp(k, "active"))
        c->active = strtol(v, NULL, 0) != 0;
    else if (!strcmp(k, "present"))
        c->present = strtol(v, NULL, 0) != 0;
    else if (!strcmp(k, "lease_left_s"))
        c->lease_left_s = strtod(v, NULL);
    else if (!strcmp(k, "ipv4"))
        row_str(c->ipv4, sizeof(c->ipv4), v);
    else if (!strcmp(k, "auth"))
        row_str(c->auth, sizeof(c->auth), v);
    else if (!strcmp(k, "key"))
        row_str(c->key, sizeof(c->key), v);
}

/* "client addr=.. callsign=.. active=.. present=.. lease_left_s=.. ..." of
 * a hotspot. */
static void parse_client(struct fu_station *st, char *fields)
{
    struct fu_client c;

    if (st->n_cl >= FU_MAX_CL)
        return;
    memset(&c, 0, sizeof(c));
    row_fields(fields, client_field, &c);
    st->cl[st->n_cl++] = c;
}

static void network_field(void *arg, const char *k, char *v)
{
    struct fu_network *n = arg;

    if (!strcmp(k, "addr"))
        n->addr = (unsigned)strtoul(v, NULL, 16);
    else if (!strcmp(k, "callsign"))
        row_str(n->callsign, sizeof(n->callsign), v);
    else if (!strcmp(k, "name"))
        row_str(n->name, sizeof(n->name), v);
    else if (!strcmp(k, "closed"))
        n->closed = strtol(v, NULL, 0) != 0;
    else if (!strcmp(k, "uplink"))
        n->uplink = strtol(v, NULL, 0) != 0;
    else if (!strcmp(k, "offer"))
        row_str(n->offer, sizeof(n->offer), v);
    else if (!strcmp(k, "auth"))
        row_str(n->auth, sizeof(n->auth), v);
    else if (!strcmp(k, "key_state"))
        row_str(n->key_state, sizeof(n->key_state), v);
    else if (!strcmp(k, "key_hotspot"))
        n->key_hotspot = strtol(v, NULL, 0) != 0;
    else if (!strcmp(k, "fp"))
        row_str(n->fp, sizeof(n->fp), v);
    else if (!strcmp(k, "rssi_dbfs"))
        n->rssi_db = strtod(v, NULL);
    else if (!strcmp(k, "snr_db"))
        n->snr_db = strtod(v, NULL);
    else if (!strcmp(k, "age_s"))
        n->age_s = strtod(v, NULL);
    else if (!strcmp(k, "selected"))
        n->selected = strtol(v, NULL, 0) != 0;
    else if (!strcmp(k, "reject"))
        row_str(n->reject, sizeof(n->reject), strcmp(v, "none") ? v : "-");
}

/* "network addr=.. callsign=.. name=.. closed=.. uplink=.. ..." of the
 * networks heard. */
static void parse_network(struct fu_station *st, char *fields)
{
    struct fu_network n;

    if (st->n_net >= FU_MAX_NET)
        return;
    memset(&n, 0, sizeof(n));
    row_fields(fields, network_field, &n);
    st->net[st->n_net++] = n;
}

/* "key callsign=.. fp=.. state=.. hotspot=.. since=.. present=.. id=.."
 * of "keys". */
static void parse_key(struct fu_station *st, char *fields)
{
    struct fu_known_key k;
    char *save = NULL;

    if (st->n_keys >= FU_MAX_KEYS)
        return;
    memset(&k, 0, sizeof(k));
    for (char *t = strtok_r(fields, " ", &save); t;
         t = strtok_r(NULL, " ", &save)) {
        char *v = strchr(t, '=');
        if (!v)
            continue;
        *v++ = '\0';
        if (!strcmp(t, "callsign"))
            row_str(k.callsign, sizeof(k.callsign), v);
        else if (!strcmp(t, "fp"))
            row_str(k.fp, sizeof(k.fp), v);
        else if (!strcmp(t, "id"))
            row_str(k.id, sizeof(k.id), v);
        else if (!strcmp(t, "state"))
            row_str(k.state, sizeof(k.state), v);
        else if (!strcmp(t, "hotspot"))
            k.hotspot = strtol(v, NULL, 0) != 0;
        else if (!strcmp(t, "present"))
            k.present = strtol(v, NULL, 0) != 0;
        else if (!strcmp(t, "since"))
            k.since = strtoll(v, NULL, 0);
    }
    st->keys[st->n_keys++] = k;
}

/* "stranger addr=.. callsign=.. why=.. fp=.. id=.. passes=.. ..." of
 * "keys": a station whose signed frames did not pass the check. */
static void parse_stranger(struct fu_station *st, char *fields)
{
    struct fu_neighbour n;
    char *save = NULL;

    if (st->n_sx >= FU_MAX_SX)
        return;
    row_init(&n);
    for (char *t = strtok_r(fields, " ", &save); t;
         t = strtok_r(NULL, " ", &save)) {
        char *v = strchr(t, '=');
        if (!v)
            continue;
        *v++ = '\0';
        if (row_auth(&n, t, v))
            continue;
        if (!strcmp(t, "addr"))
            n.addr = (unsigned)strtoul(v, NULL, 0);
        else if (!strcmp(t, "callsign"))
            snprintf(n.callsign, sizeof(n.callsign), "%s", v);
        else if (!strcmp(t, "why"))
            row_str(n.why, sizeof(n.why), v);
        else if (!strcmp(t, "passes"))
            n.refused = strtol(v, NULL, 0) == 0;
        else if (!strcmp(t, "key_changed"))
            n.key_changed = strtol(v, NULL, 0) != 0;
        else if (!strcmp(t, "hotspot") && strtol(v, NULL, 0) != 0)
            snprintf(n.role, sizeof(n.role), "hotspot");
        else if (!strcmp(t, "joined"))
            n.joined = strtol(v, NULL, 0) != 0;
        else if (!strcmp(t, "age_s"))
            n.last_heard_s = strtod(v, NULL);
        else if (!strcmp(t, "rssi_dbfs"))
            n.rssi_db = strtod(v, NULL);
        else if (!strcmp(t, "snr_db"))
            n.snr_db = strtod(v, NULL);
        else if (!strcmp(t, "frames"))
            n.rx_frames = strtoll(v, NULL, 0);
    }
    snprintf(n.auth, sizeof(n.auth), "%s",
             !strcmp(n.why, "unsigned") ? "unsigned" : "unknown-key");
    st->sx[st->n_sx++] = n;
}

static const struct fu_known_key *key_by_id(const struct fu_station *st,
                                      const char *id)
{
    for (size_t i = 0; id[0] && i < st->n_keys; i++)
        if (!strcmp(st->keys[i].id, id))
            return &st->keys[i];
    return NULL;
}

/* A row with the stranger row of its address and the known key of its
 * key id. */
static void merge_auth(const struct fu_station *st, struct fu_neighbour *n,
                       bool stranger)
{
    const struct fu_known_key *k = key_by_id(st, n->key_id);

    if (k && !n->fp[0])
        snprintf(n->fp, sizeof(n->fp), "%s", k->fp);
    if (k && !n->key_state[0])
        snprintf(n->key_state, sizeof(n->key_state), "%s", k->state);
    if (stranger)
        return;
    n->why[0] = '\0';
    n->key_changed = false;
    for (size_t i = 0; i < st->n_sx; i++)
        if (st->sx[i].addr == n->addr && !st->sx[i].refused) {
            snprintf(n->why, sizeof(n->why), "%s", st->sx[i].why);
            n->key_changed = st->sx[i].key_changed;
            if (!n->fp[0])
                snprintf(n->fp, sizeof(n->fp), "%s", st->sx[i].fp);
        }
}

static void merge_all(struct fu_station *st)
{
    for (size_t i = 0; i < st->n_sx; i++)
        merge_auth(st, &st->sx[i], true);
    for (size_t i = 0; i < st->n_nb; i++)
        merge_auth(st, &st->nb[i], false);
}

int fu_model_parse_keys(struct fu_station *st, const char *reply)
{
    char line[512];
    const char *p = reply;

    if (strncmp(reply, "ok\n", 3) != 0)
        return -1;
    p += 3;
    st->n_keys = 0;
    st->n_sx = 0;
    st->keys_valid = true;
    while (*p) {
        size_t n = strcspn(p, "\n");
        size_t c = n < sizeof(line) - 1 ? n : sizeof(line) - 1;

        memcpy(line, p, c);
        line[c] = '\0';
        p += n;
        if (*p == '\n')
            p++;
        if (!strncmp(line, "key ", 4))
            parse_key(st, line + 4);
        else if (!strncmp(line, "stranger ", 9))
            parse_stranger(st, line + 9);
    }
    merge_all(st);
    return 0;
}

const struct fu_neighbour *fu_station_find(const struct fu_station *st,
                                           unsigned addr)
{
    if (!addr)
        return NULL;
    for (size_t i = 0; i < st->n_nb; i++)
        if (st->nb[i].addr == addr)
            return &st->nb[i];
    for (size_t i = 0; i < st->n_sx; i++)
        if (st->sx[i].refused && st->sx[i].addr == addr)
            return &st->sx[i];
    return NULL;
}

const struct fu_client *fu_client_find(const struct fu_station *st,
                                       unsigned addr)
{
    for (size_t i = 0; addr && i < st->n_cl; i++)
        if (st->cl[i].addr == addr)
            return &st->cl[i];
    return NULL;
}

int fu_model_parse(struct fu_station *st, const char *reply)
{
    char line[512];
    bool nb_reset = false, cl_reset = false, net_reset = false;
    const char *p = reply;

    if (strncmp(reply, "ok\n", 3) != 0)
        return -1;
    p += 3;
    while (*p) {
        size_t n = strcspn(p, "\n");
        size_t c = n < sizeof(line) - 1 ? n : sizeof(line) - 1;

        memcpy(line, p, c);
        line[c] = '\0';
        p += n;
        if (*p == '\n')
            p++;
        if (!strncmp(line, "neighbour ", 10)) {
            if (!nb_reset) {
                st->n_nb = 0;
                nb_reset = true;
            }
            parse_neighbour(st, line + 10);
            continue;
        }
        if (!strncmp(line, "client ", 7)) {
            if (!cl_reset) {
                st->n_cl = 0;
                cl_reset = true;
            }
            parse_client(st, line + 7);
            continue;
        }
        if (!strncmp(line, "network ", 8)) {
            if (!net_reset) {
                st->n_net = 0;
                net_reset = true;
            }
            parse_network(st, line + 8);
            continue;
        }
        char *eq = strchr(line, '=');
        if (!eq || (strchr(line, ' ') && strchr(line, ' ') < eq))
            continue;
        *eq = '\0';
        if (!strcmp(line, "status.neighbours") && !nb_reset) {
            /* Status without rows: the table is empty or comes later. */
            st->n_nb = 0;
            nb_reset = true;
        }
        if (!strncmp(line, "assoc.", 6)) {
            /* the section comes before its rows: no rows, no clients and
             * no networks (another role) */
            if (!cl_reset) {
                st->n_cl = 0;
                cl_reset = true;
            }
            if (!net_reset) {
                st->n_net = 0;
                net_reset = true;
            }
        }
        parse_kv(st, line, eq + 1);
    }
    if (nb_reset)
        merge_all(st);
    return 0;
}

void fu_model_init(struct fu_station *st)
{
    memset(st, 0, sizeof(*st));
    st->txpower_pa = -1;
    st->txpower_index = -1;
    st->txpower_dbm = NAN;
    st->att1_db = st->att2_db = NAN;
    st->rx_lna_db = st->rx_pga_db = -2;
    st->auth_sign = -1;
    st->busy_share_pct = st->busy_carrier_db = NAN;
    st->rx_state_s = NAN;
    st->wake_clients_present = -1;
    st->assoc.closed = st->assoc.open = -1;
    st->assoc.uplink = st->assoc.clients = -1;
    fu_load_init(&st->load);
}

bool fu_rate_auto(const struct fu_station *st)
{
    return st->rate_lo != 0 && st->rate_hi != 0;
}

void fu_load_init(struct fu_load *l)
{
    l->blocks = l->blocks_busy = l->msdu_delay_s = NAN;
    l->access_wait_us = l->sifs_us = l->ack_air_us = NAN;
    l->rx_latency_us = l->data_air_ping_us = NAN;
}

double fu_rx_reduction(const struct fu_station *st)
{
    double r;

    if (isnan(st->att1_db) || isnan(st->att2_db))
        return NAN;
    r = st->att1_db + st->att2_db;
    if (st->rx_lna_db >= 0)
        r += FU_RX_LNA_BASE - st->rx_lna_db;
    if (st->rx_pga_db >= 0)
        r += FU_RX_PGA_BASE - st->rx_pga_db;
    return r;
}

void fu_txpower_parse(struct fu_txpower *t, const char *reply)
{
    struct fu_station st;

    memset(t, 0, sizeof(*t));
    t->index = -1;
    t->pa = -1;
    if (strncmp(reply, "ok\n", 3) != 0) {
        const char *e = reply;
        if (!strncmp(e, "error: ", 7))
            e += 7;
        snprintf(t->error, sizeof(t->error), "%.*s", (int)strcspn(e, "\n"),
                 e);
        if (!t->error[0])
            snprintf(t->error, sizeof(t->error), "no answer");
        t->unsupported = strstr(reply, "unknown command") != NULL;
        return;
    }
    fu_model_init(&st);
    fu_model_parse(&st, reply);
    snprintf(t->name, sizeof(t->name), "%s", st.txpower);
    t->index = st.txpower_index;
    t->pa = st.txpower_pa;
    t->ok = t->name[0] != '\0';
    if (!t->ok)
        snprintf(t->error, sizeof(t->error), "no level in the answer");
}

void fu_fmt_freq(char *buf, size_t len, double hz)
{
    if (hz <= 0)
        snprintf(buf, len, "freq ?");
    else
        snprintf(buf, len, "%.4f MHz", hz / 1e6);
}

void fu_fmt_rate(char *buf, size_t len, double bit_s)
{
    if (bit_s >= 1e6)
        snprintf(buf, len, "%.2f Mb/s", bit_s / 1e6);
    else if (bit_s >= 1e3)
        snprintf(buf, len, "%.1f kb/s", bit_s / 1e3);
    else
        snprintf(buf, len, "%.0f b/s", bit_s);
}

void fu_fmt_age(char *buf, size_t len, double s)
{
    if (s < 0)
        snprintf(buf, len, "-");
    else if (s < 100)
        snprintf(buf, len, "%.0fs", s);
    else if (s < 6000)
        snprintf(buf, len, "%.0fm", s / 60);
    else
        snprintf(buf, len, "%.0fh", s / 3600);
}

void fu_fmt_tx_state(char *buf, size_t len, const struct fu_station *st)
{
    if (st->tx_enable)
        snprintf(buf, len, "TX ON");
    else
        snprintf(buf, len, "TX INH %.8s", st->inhibit_reason);
}

bool fu_tx_auto_inhibit(const struct fu_station *st)
{
    return !st->tx_enable && (!strcmp(st->inhibit_reason, "idle") ||
                              !strcmp(st->inhibit_reason, "temp"));
}

void fu_fmt_bytes(char *buf, size_t len, double b)
{
    if (!(b >= 0))
        snprintf(buf, len, "--");
    else if (b < 1000)
        snprintf(buf, len, "%.0fB", b);
    else if (b < 1e6)
        snprintf(buf, len, "%.1fk", b / 1e3);
    else if (b < 1e9)
        snprintf(buf, len, "%.1fM", b / 1e6);
    else
        snprintf(buf, len, "%.1fG", b / 1e9);
}

void fu_fmt_clock(char *buf, size_t len, long t, bool utc_only)
{
    time_t tt = (time_t)t;
    struct tm tm;
    char zone[8] = "";

    if (!utc_only && localtime_r(&tt, &tm)) {
        strftime(zone, sizeof(zone), "%Z", &tm);
        if (zone[0] && strcmp(zone, "UTC") && strcmp(zone, "GMT")) {
            char d[24];

            strftime(d, sizeof(d), "%Y-%m-%d %H:%M", &tm);
            snprintf(buf, len, "%s %s", d, zone);
            return;
        }
    }
    gmtime_r(&tt, &tm);
    strftime(buf, len, "%Y-%m-%d %H:%MZ", &tm);
}

/* The value of "PREFIX.key=" in an answer into out, or false. */
static bool reply_value(const char *reply, const char *key, char *out,
                        size_t len)
{
    size_t k = strlen(key);

    for (const char *p = reply; p && *p;
         p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL) {
        if (!strncmp(p, key, k) && p[k] == '=') {
            size_t n = strcspn(p + k + 1, "\n");

            if (n >= len)
                n = len - 1;
            memcpy(out, p + k + 1, n);
            out[n] = '\0';
            return true;
        }
    }
    return false;
}

static double reply_num(const char *reply, const char *key)
{
    char b[32];

    return reply_value(reply, key, b, sizeof(b)) ? strtod(b, NULL) : NAN;
}

int fu_busy_parse(struct fu_busy *b, const char *reply)
{
    memset(b, 0, sizeof(*b));
    if (strncmp(reply, "ok\n", 3) ||
        !reply_value(reply, "busy.state", b->state, sizeof(b->state)))
        return -1;
    if (!reply_value(reply, "busy.cause", b->cause, sizeof(b->cause)))
        snprintf(b->cause, sizeof(b->cause), "-");
    b->share_pct = reply_num(reply, "busy.share_pct");
    b->fart_pct = reply_num(reply, "busy.fart_pct");
    b->window_s = reply_num(reply, "busy.window_s");
    b->peak_dbfs = reply_num(reply, "busy.peak_dbfs");
    b->floor_dbfs = reply_num(reply, "busy.floor_dbfs");
    b->carrier_db = reply_num(reply, "busy.carrier_db");
    b->carrier_hz = reply_num(reply, "busy.carrier_hz");
    b->valid = true;
    return 0;
}

int fu_rec_parse(struct fu_rec *r, const char *reply)
{
    char v[200];

    memset(r, 0, sizeof(*r));
    if (strncmp(reply, "ok\n", 3) ||
        !reply_value(reply, "rec.active", v, sizeof(v)))
        return -1;
    r->active = atoi(v) != 0;
    r->has_dir = reply_value(reply, "rec.dir", v, sizeof(v)) &&
                 v[0] && strcmp(v, "-");
    if (reply_value(reply, "rec.path", v, sizeof(v)) && strcmp(v, "-"))
        snprintf(r->path, sizeof(r->path), "%s", v);
    r->seconds = reply_num(reply, "rec.seconds");
    r->left_s = reply_num(reply, "rec.left_s");
    r->used_mb = reply_num(reply, "rec.used_mb");
    r->budget_mb = reply_num(reply, "rec.budget_mb");
    r->valid = true;
    return 0;
}
