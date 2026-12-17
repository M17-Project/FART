/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fartd control socket: Unix SOCK_SEQPACKET, one command per datagram,
 * one answer per datagram. The answer starts with "ok\n" or "error: ".
 *
 * Data lines are machine-readable:
 *   section.key=value          one value
 *   row key=value key=value    one row of a table (neighbour, peer)
 * fartctl turns them into a table for people or into JSON.
 *
 * Every command has a row in ctl_cmds.def and every value and column a
 * row in ctl_fields.def, with its documentation. The help of fartctl, the
 * man page and the manual are made from these two files.
 */
#define _GNU_SOURCE
#include <complex.h>
#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "fart/frontend.h"
#include "fart/qos.h"
#include "backend.h"
#include "ctl_doc.h"
#include "log.h"
#include "station.h"

struct obuf {
    char *p;
    size_t len, o;
};

static void vout(struct obuf *b, const char *fmt, va_list ap)
{
    int n;

    if (b->o >= b->len - 1)
        return;
    n = vsnprintf(b->p + b->o, b->len - b->o, fmt, ap);
    if (n > 0)
        b->o += (size_t)n < b->len - b->o ? (size_t)n : b->len - b->o - 1;
}

static void out(struct obuf *b, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void out(struct obuf *b, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vout(b, fmt, ap);
    va_end(ap);
}

/* The output of the backends (backend.h). */
void fd_ctl_out(struct obuf *b, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vout(b, fmt, ap);
    va_end(ap);
}

#define U(x) ((unsigned long long)(x))

/*
 * Output of the answers, on the buffer "b" of the function. The names
 * are checked against ctl_fields.def by the compiler (ctl_doc.h).
 *   F(section, key, format, ...)       "section.key=value\n"
 *   FK(section, id, keyformat, format, ...)
 *                                      the same for a key with a number
 *                                      or a class in it; id is its row
 *   ROW(table), COL(table, column, format, ...), ENDROW()
 *                                      "table column=value ...\n"
 */
#define F(sec, key, fmt, ...) \
    ((void)CTL_F_##sec##_##key, out(b, #sec "." #key "=" fmt "\n", __VA_ARGS__))
#define FK(sec, id, keyfmt, fmt, ...) \
    ((void)CTL_F_##sec##_##id, out(b, #sec "." keyfmt "=" fmt "\n", __VA_ARGS__))
#define ROW(tab) out(b, "%s", #tab)
#define COL(tab, col, fmt, ...) \
    ((void)CTL_C_##tab##_##col, out(b, " " #col "=" fmt, __VA_ARGS__))
#define ENDROW() out(b, "\n")

/* Samples of the station clock -> seconds. */
static double secs(const struct fd_station *st, uint64_t samples)
{
    return (double)samples / st->clk_rate;
}

static const char *role_name(uint8_t role)
{
    return role == FART_MAC_ROLE_HOTSPOT ? "hotspot" :
           role == FART_MAC_ROLE_CLIENT ? "client" : "peer";
}

static const char *auth_name(uint8_t a)
{
    return a == FART_AUTH_VERIFIED ? "verified" :
           a == FART_AUTH_UNKNOWN_KEY ? "unknown-key" : "unsigned";
}

/* The node address of the station: in "status", and the answer of
 * "address". */
static void show_address(struct fd_station *st, struct obuf *b)
{
    struct fart_mac_addr_info ai;

    fart_mac_get_addr_info(st->mac, &ai);
    F(status, address, "0x%04x", ai.addr);
    F(status, address_mode, "%s", ai.automatic ? "auto" : "fixed");
    /* config, callsign (its hash), stored (address_file), random, moved
     * (after a conflict), ctl */
    F(status, address_source, "%s", st->addr_source);
    /* conflict: another station has the address and this one can not
     * move. tentative: an automatic address in its first seconds */
    F(status, address_state, "%s", ai.conflict ? "conflict" :
      ai.tentative ? "tentative" : "ok");
    if (ai.conflicts && ai.conflict_callsign[0])
        F(status, address_conflict_with, "%s", ai.conflict_callsign);
    else if (ai.conflicts && ai.conflict_uid)
        F(status, address_conflict_with, "uid:%08x", ai.conflict_uid);
    else
        F(status, address_conflict_with, "%s", "-");
    if (ai.conflicts)
        F(status, address_conflict_age_s, "%.1f",
          secs(st, st->now - ai.conflict_last));
    else
        F(status, address_conflict_age_s, "%s", "-");
    F(status, address_conflicts, "%llu", U(ai.conflicts));
    F(status, address_moved, "%llu", U(ai.moved));
}

/* "resolve CALLSIGN": the node address and the IPv4 address of a
 * callsign. A station that is heard: from the neighbour table. Else the
 * address that its callsign gives, as a guess: the station may have
 * moved, or have a fixed address. */
static void show_resolve(struct fd_station *st, struct obuf *b,
                         const char *callsign)
{
    struct fart_mac_neighbour nb[64];
    size_t n = fart_mac_get_neighbours(st->mac, nb, 64);
    fart_addr_t a;
    uint32_t ip;

    F(resolve, callsign, "%s", callsign);
    if (!strcasecmp(callsign, st->cfg.callsign)) {
        a = fart_mac_get_addr(st->mac);
        F(resolve, source, "%s", "self");
        F(resolve, address, "0x%04x", a);
        if (st->own_prefix)
            F(resolve, ipv4, "%u.%u.%u.%u",
              st->own_ip >> 24, (st->own_ip >> 16) & 255, (st->own_ip >> 8) & 255, st->own_ip & 255);
        else
            F(resolve, ipv4, "%s", "-");
        return;
    }
    for (size_t i = 0; i < n && i < 64; i++) {
        if (strcasecmp(nb[i].callsign, callsign))
            continue;
        F(resolve, source, "%s", "neighbour");
        F(resolve, address, "0x%04x", nb[i].addr);
        if (nb[i].has_ipv4)
            F(resolve, ipv4, "%u.%u.%u.%u",
              nb[i].ipv4[0], nb[i].ipv4[1], nb[i].ipv4[2], nb[i].ipv4[3]);
        else
            F(resolve, ipv4, "%s", "-");
        return;
    }
    a = fart_mac_addr_from_callsign(callsign);
    ip = fd_addr_ipv4(a);
    F(resolve, source, "%s", "guess");
    F(resolve, address, "0x%04x", a);
    F(resolve, ipv4, "%u.%u.%u.%u",
      ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
}

/* Silent hotspot: the state of the hotspot, or the probing of a client,
 * in two lines of "status". */
static void show_wake_status(struct fd_station *st, struct obuf *b)
{
    struct fart_mac_wake w;

    fart_mac_get_wake(st->mac, &w);
    if (st->cfg.role == FART_MAC_ROLE_HOTSPOT) {
        F(status, hotspot, "%s", fart_mac_hs_state_name(w.hs_state));
        F(status, hotspot_clients, "%u", w.clients_present);
    } else if (st->cfg.role == FART_MAC_ROLE_CLIENT) {
        F(status, probing, "%d", w.probing);
    }
}

/* Silent hotspot and client probing: all of it ("wake"). */
static void show_wake(struct fd_station *st, struct obuf *b)
{
    struct fart_mac_wake w;

    fart_mac_get_wake(st->mac, &w);
    if (st->cfg.role == FART_MAC_ROLE_HOTSPOT) {
        F(wake, mode, "%s", fart_mac_beacon_mode_name(w.mode));
        F(wake, state, "%s", fart_mac_hs_state_name(w.hs_state));
        F(wake, state_age_s, "%.1f",
          st->now > w.since ? secs(st, st->now - w.since) : 0.0);
        F(wake, clients_present, "%u", w.clients_present);
        F(wake, clients_active, "%u", w.clients_active);
        F(wake, wakes, "%llu", U(w.wakes));
        F(wake, sleeps, "%llu", U(w.sleeps));
        F(wake, probes_rx, "%llu", U(w.probes_rx));
        F(wake, tx_beacon_periodic, "%llu", U(w.tx_beacon_periodic));
        F(wake, tx_beacon_reply, "%llu", U(w.tx_beacon_reply));
        F(wake, tx_beacon_id, "%llu", U(w.tx_beacon_id));
        F(wake, silent_drop, "%llu", U(w.silent_drop));
    } else if (st->cfg.role == FART_MAC_ROLE_CLIENT) {
        F(wake, probing, "%d", w.probing);
        F(wake, probe_interval_ms, "%u", w.probe_interval_ms);
        F(wake, probes_tx, "%llu", U(w.probes_tx));
    }
}

static void show_status(struct fd_station *st, struct obuf *b)
{
    const struct fd_config *c = &st->cfg;
    struct fart_mac_neighbour nb[1];

    F(status, name, "%s", c->name);
    F(status, callsign, "%s", c->callsign);
    show_address(st, b);
    F(status, network_id, "0x%04x", c->network_id);
    F(status, time_s, "%.3f", secs(st, st->now));
    F(status, pid, "%ld", (long)getpid());
    F(status, medium_time_s, "%.3f", (double)fd_medium_us(st) * 1e-6);
    F(status, sample_rate, "%u", st->info.sample_rate);
    F(status, radio_rate, "%u",
      st->info.radio_rate ?
        st->info.radio_rate : st->info.sample_rate);
    F(status, radio_rate_fixed, "%u", st->info.radio_rate_fixed);
    F(status, clock_rate, "%u", st->clk_rate);
    F(status, block_len, "%u", st->info.block_len);
    F(status, phy_profile, "%u", st->phy_info.phy_id);
    F(status, phy_name, "%s", st->phy_info.name);
    F(status, tx_enable, "%d",
      st->tx_enable && !st->idle_inhibit &&
        !st->temp_inhibit);
    F(status, tx_inhibit_reason, "%s", fd_station_tx_inhibit_reason(st));
    F(status, tx_leaving, "%d", st->leave_until != 0);
    /* the radio in use (for the RF path helper: the charger of the
     * LinHT), and what the helper was told: -1 not (yet), or a helper
     * without the request */
    F(status, radio_active, "%d", fd_radio_active(st));
    F(status, radio_active_helper, "%d",
      st->active.unsupported ? -1 : st->active.sent);
    F(status, radio_link, "%d", fart_mac_linked(st->mac));
    F(status, radio_link_helper, "%d",
      st->link.unsupported ? -1 : st->link.sent);
    F(status, cpu_temp_c, "%.1f", st->cpu_temp_c);
    F(status, tx_active, "%d", st->burst_active);
    F(status, queue_len, "%zu", fart_mac_queue_len(st->mac));
    F(status, neighbours, "%zu", fart_mac_get_neighbours(st->mac, nb, 0));
    F(status, tun, "%s", st->tun_fd >= 0 ? c->tun_name : "none");
    F(status, role, "%s", role_name(c->role));
    F(status, uplink, "%s", st->uplink.on
      ? fd_uplink_state_name(st->uplink.state) : "-");
    F(status, ipv4, "%u.%u.%u.%u/%u",
      st->own_ip >> 24, (st->own_ip >> 16) & 255, (st->own_ip >> 8) & 255, st->own_ip & 255, st->own_prefix);
    F(status, mtu, "%u", st->mtu);
    F(status, txqueuelen, "%u", st->txqueuelen);
    F(status, max_msdu, "%zu", fart_mac_max_msdu(st->mac));
    F(status, traffic, "%s", st->traffic.on ? "on" : "off");
    F(status, log_level, "%s", fd_log_level_name(fd_log_level));
    /* Keys of the LinHT field tools. */
    F(status, backend, "%s", c->backend);
    {
        const struct fd_backend *bk = fd_backend_find(c->backend);
        char bs[48];

        F(status, backend_state, "%s", bk && bk->state && st->radio ?
          bk->state(st->radio, bs, sizeof(bs)) : "-");
    }
    F(status, profile_pending, "%u", st->prof_want);
    F(status, profile_changes, "%llu", U(st->c.prof_changes));
    F(status, radio_reopens, "%llu", U(st->c.radio_reopens));
    F(status, radio_recovers, "%llu", U(st->c.radio_recovers));
    F(status, rf_center_hz, "%.0f", c->center_hz);
    F(status, freq_corr_hz, "%.0f", c->freq_corr_hz);
    F(status, lo_hz, "%.0f", fd_lo_hz(c));
    F(status, occupied_bw_hz, "%.0f", st->phy_info.occupied_bw_hz);
    F(status, hello_interval_ms, "%u",
      st->mac ? fart_mac_get_hello_interval(st->mac) : 0u);
    F(status, txpower, "%s",
      st->ntxlevel ?
        st->txlevel[st->txidx].name : "-");
    F(status, txpower_pa, "%d",
      st->ntxlevel ?
        st->txlevel[st->txidx].pa : 0);
    F(status, txpower_dbm, "%.0f",
      st->ntxlevel ?
        st->txlevel[st->txidx].dbm : NAN);
    F(status, txdc_state, "%s", fd_txobs_status(st));
    show_wake_status(st, b);
    F(status, tx_dpd, "%s", fd_dpd_state(st));
    F(status, busy_state, "%s", fd_busy_state_name(st->busyd.state));
    F(status, busy_cause, "%s", fd_busy_cause(&st->busyd));
    F(status, busy_share_pct, "%.0f", st->busyd.share_pct);
    F(status, busy_carrier_db, "%.1f", st->busyd.carrier_db);
    F(status, scan, "%d", st->scan_on);
    F(status, rx_state, "%s", st->rx_asleep ? "asleep" : "awake");
    F(status, rx_state_s, "%.1f", fd_rx_state_s(st));
}

/* Rows of the spectrum: two hex digits per bin. */
static void hex_bins(struct obuf *b, const uint8_t *v)
{
    static const char hx[] = "0123456789abcdef";
    char line[2 * FD_SPEC_N + 1];

    for (unsigned i = 0; i < FD_SPEC_N; i++) {
        line[2 * i] = hx[v[i] >> 4];
        line[2 * i + 1] = hx[v[i] & 15];
    }
    line[2 * FD_SPEC_N] = '\0';
    out(b, "%s", line);
}

static void show_spectrum(struct fd_station *st, struct obuf *b,
                          uint32_t since)
{
    const struct fd_spec *s = &st->spec;
    const struct fd_spec_row *rows[FD_SPEC_ROWS];
    unsigned n = fd_spec_rows(s, since, rows);

    F(spectrum, seq, "%u", s->seq);
    F(spectrum, center_hz, "%.0f", s->center_hz);
    F(spectrum, bin_hz, "%.4f", fd_spec_bin_hz(s));
    F(spectrum, bins, "%u", FD_SPEC_N);
    F(spectrum, row_ms, "%u", FD_SPEC_ROW_MS);
    F(spectrum, scan, "%d", st->scan_on);
    F(spectrum, epoch, "%u", s->epoch);
    F(spectrum, ffts, "%llu", U(s->ffts));
    F(spectrum, fft_avg_us, "%.1f",
      s->ffts ?
        s->fft_us_sum / (double)s->ffts : 0.0);
    F(spectrum, fft_max_us, "%.1f", s->fft_us_max);
    for (unsigned i = 0; i < n; i++) {
        ROW(specrow);
        COL(specrow, seq, "%u", rows[i]->seq);
        COL(specrow, n, "%u", rows[i]->n);
        COL(specrow, clip, "%d", rows[i]->clip);
        COL(specrow, epoch, "%u", rows[i]->epoch);
        COL(specrow, center_hz, "%.0f", rows[i]->center_hz);
        COL(specrow, max, "%s", "");
        hex_bins(b, rows[i]->max);
        COL(specrow, avg, "%s", "");
        hex_bins(b, rows[i]->avg);
        ENDROW();
    }
}

static void show_scan(struct fd_station *st, struct obuf *b)
{
    double left = FD_SCAN_TIMEOUT_MS - (fd_mono_ms() - st->scan_req_ms);

    F(scan, active, "%d", st->scan_on);
    F(scan, center_hz, "%.0f",
      st->scan_on ?
        st->scan_hz : st->cfg.center_hz);
    F(scan, home_hz, "%.0f", st->cfg.center_hz);
    F(scan, timeout_s, "%.0f",
      st->scan_on ?
        (left > 0 ? ceil(left / 1000.0) : 0.0) : 0.0);
}

static void show_busy(struct fd_station *st, struct obuf *b)
{
    const struct fd_busy *d = &st->busyd;

    F(busy, state, "%s", fd_busy_state_name(d->state));
    F(busy, cause, "%s", fd_busy_cause(d));
    F(busy, share_pct, "%.1f", d->share_pct);
    F(busy, fart_pct, "%.1f", d->fart_pct);
    F(busy, window_s, "%u", d->cfg.window_s);
    F(busy, peak_dbfs, "%.1f", d->peak_db);
    F(busy, floor_dbfs, "%.1f", st->cca.floor_db);
    F(busy, carrier_db, "%.1f", d->carrier_db);
    F(busy, carrier_hz, "%.0f", d->carrier_hz);
    F(busy, carrier, "%d", d->carrier);
    F(busy, since_s, "%u", d->since_s);
    F(busy, changes, "%llu", U(d->changes));
    F(busy, snapshot, "%d", st->cfg.busy_snapshot);
    F(busy, snapshots, "%llu", U(st->rec.snapshots));
    F(busy, snapshots_skipped, "%llu", U(st->rec.snap_skipped));
    F(busy, snapshot_path, "%s",
      st->rec.snap_last[0] ?
        st->rec.snap_last : "-");
}

static void show_rec(struct fd_station *st, struct obuf *b)
{
    const struct fd_rec *r = &st->rec;
    const char *path = r->man.f ? r->man.path :
                       r->last_path[0] ? r->last_path : "-";
    uint32_t rate = r->man.meta.rate ? r->man.meta.rate : 1;

    F(rec, active, "%d", r->man.f != NULL);
    F(rec, path, "%s", path);
    F(rec, seconds, "%.1f", (double)r->man.samples / rate);
    F(rec, bytes, "%llu", U(4ull * r->man.samples));
    F(rec, dir, "%s", r->dir[0] ? r->dir : "-");
    F(rec, budget_mb, "%llu", U(r->budget >> 20));
    F(rec, used_mb, "%.1f", (double)r->used / 1048576.0);
    F(rec, left_s, "%.0f", fd_rec_left_s(r, st->info.sample_rate));
    F(rec, files, "%u", r->files);
}

static void show_rx(struct fd_station *st, struct obuf *b)
{
    double now = fd_mono_ms(), left = st->rx_listen_ms - now;
    char h[96];

    F(rx, sleep, "%d", st->cfg.rx_sleep && !st->rx_unsupported);
    F(rx, state, "%s", st->rx_asleep ? "asleep" : "awake");
    F(rx, state_s, "%.1f", fd_rx_state_s(st));
    F(rx, hold, "%s", fd_rx_hold_names(fd_rx_holds(st, now), h, sizeof(h)));
    F(rx, listen_s, "%.1f", left > 0 ? left / 1e3 : 0.0);
    F(rx, mute, "%d", st->rx_mute);
    F(rx, sleeps, "%llu", U(st->rx_sleeps));
    F(rx, asleep_total_s, "%.0f",
      (st->rx_asleep_ms + (st->rx_asleep ? now - st->rx_since_ms : 0.0)) /
        1e3);
}

/* Transmitter timing for a UI on the same board: it ignores keys while
 * the bursts are on air (they can make false key presses). */
static void show_tx(struct fd_station *st, struct obuf *b)
{
    double now = fd_mono_ms();

    F(tx, active, "%d", st->burst_active || st->tx_done_wait);
    F(tx, enable, "%d",
      st->tx_enable && !st->idle_inhibit &&
        !st->temp_inhibit);
    F(tx, since_start_ms, "%.0f",
      st->tx_start_ms > 0 ?
        now - st->tx_start_ms : -1.0);
    F(tx, since_end_ms, "%.0f",
      st->tx_end_ms > 0 &&
        !st->burst_active ? now - st->tx_end_ms : -1.0);
}

/* The PHY profiles that this fartd knows. */
static void show_profiles(struct obuf *b)
{
    unsigned n = fart_phy_profile_count();

    for (unsigned id = 1; id <= n; id++) {
        const struct fart_phy_profile *p = fart_phy_profile_get(id);

        if (p && p->id == id) {
            ROW(profile);
            COL(profile, id, "%u", p->id);
            COL(profile, name, "%s", p->name);
            COL(profile, sample_rate, "%u", p->sample_rate);
            COL(profile, occupied_bw_hz, "%.0f", p->occupied_bw_hz);
            ENDROW();
        }
    }
}

static void show_txobs(struct fd_station *st, struct obuf *b)
{
    const struct fd_txobs *o = &st->txobs;
    const struct fd_txobs_temp *t = &o->temp;

    F(txobs, on, "%d", o->on);
    F(txobs, where, "%s", !o->can ? "-" : o->fe ? "fe" : "fartd");
    F(txobs, state, "%s", fd_txobs_state_name(o->state));
    F(txobs, every, "%u", o->every);
    F(txobs, observed, "%llu", U(o->n_observed));
    F(txobs, accepted, "%llu", U(o->n_accepted));
    F(txobs, rejected, "%llu", U(o->n_rejected));
    F(txobs, boot, "%llu", U(o->n_boot));
    F(txobs, dropped, "%llu", U(o->n_dropped));
    F(txobs, store, "%s", o->store[0] ? o->store : "-");
    F(txobs, err, "%s", o->err);
    F(txobs, die_every_s, "%.0f", t->every_ms / 1000.0);
    F(txobs, die_q, "%.7f", t->q);
    F(txobs, die_q_sd, "%.7f", t->q_sd);
    F(txobs, die_code, "%.2f", t->code);
    F(txobs, die_c, "%.1f", t->celsius);
    F(txobs, die_age_s, "%.1f", t->valid ? (fd_mono_ms() - t->at_ms) / 1000.0
                                          : -1.0);
    F(txobs, die_read, "%llu", U(t->n_read));
    F(txobs, die_failed, "%llu", U(t->n_failed));
    F(txobs, die_err, "%s", t->err);
    for (unsigned i = 0; i < o->nslot; i++) {
        const struct fd_txobs_slot *s = &o->slot[i];
        const struct otx_result *r = &s->last;

        ROW(txslot);
        COL(txslot, level, "%u", s->level);
        COL(txslot, pa, "%d", s->pa);
        COL(txslot, mixer_db, "%.1f", s->mixer_db);
        COL(txslot, dac_db, "%d", s->dac_db);
        COL(txslot, lo_hz, "%.0f", s->lo_hz);
        COL(txslot, rate, "%u", s->rate);
        COL(txslot, radio_rate, "%u", s->radio_rate);
        COL(txslot, state, "%s", fd_txobs_track_name(s->trk.state));
        COL(txslot, i, "%.5f", (double)s->trk.pair.re);
        COL(txslot, q, "%.5f", (double)s->trk.pair.im);
        COL(txslot, observed, "%llu", U(s->n_obs));
        COL(txslot, accepted, "%llu", U(s->n_ok));
        COL(txslot, carrier_dbfs, "%.1f", s->has_last ?
            20.0 * log10(fmax(hypot(r->residual.re, r->residual.im), 1e-12))
            : -INFINITY);
        COL(txslot, gain_db, "%.1f", s->has_last ?
            20.0 * log10(fmax(hypot(r->gain.re, r->gain.im), 1e-12)) : NAN);
        COL(txslot, evm_db, "%.1f", s->has_last ?
            10.0 * log10(fmax((double)r->evm, 1e-30)) : NAN);
        COL(txslot, rx_peak_dbfs, "%.1f", s->has_last ?
            20.0 * log10(fmax((double)r->peak, 1e-12)) : -INFINITY);
        COL(txslot, flags, "%x", s->has_last ? s->trk.last_flags : 0u);
        ENDROW();
    }
}

static void show_txpower(struct fd_station *st, struct obuf *b)
{
    F(txpower, index, "%u", st->txidx);
    F(txpower, name, "%s",
      st->ntxlevel ?
        st->txlevel[st->txidx].name : "-");
    F(txpower, pa, "%d", st->ntxlevel ? st->txlevel[st->txidx].pa : 0);
    F(txpower, count, "%u", st->ntxlevel);
    F(txpower, dbm, "%.0f",
      st->ntxlevel ?
        st->txlevel[st->txidx].dbm : NAN);
    F(txpower, pa_allow, "%d", st->cfg.pa_allow);
    F(txpower, pa_max_drive_db, "%.1f", st->cfg.pa_max_drive_db);
    /* where the start level came from (index = last: level_file) */
    F(txpower, start, "%s",
      st->txstart_source ? st->txstart_source
                                                    : "-");
    F(txpower, txdc_ok, "%d", fd_txobs_ok(st));
    for (unsigned i = 0; i < st->ntxlevel; i++) {
        const struct fd_txlevel *l = &st->txlevel[i];

        ROW(level);
        COL(level, index, "%u", i);
        COL(level, name, "%s", l->name);
        COL(level, pa, "%d", l->pa);
        COL(level, dbm, "%.1f", l->dbm);
        COL(level, allowed, "%d", fd_txpower_allowed(l, &st->cfg));
        COL(level, calibrated, "%d", l->calibrated);
        COL(level, estimated, "%d", l->estimated);
        COL(level, drive_db, "%.1f", l->mixer_db + l->dac_db);
        ENDROW();
    }
}

static void show_neighbours(struct fd_station *st, struct obuf *b)
{
    struct fart_mac_neighbour nb[64];
    size_t n = fart_mac_get_neighbours(st->mac, nb, 64);

    if (n > 64)
        n = 64;
    for (size_t i = 0; i < n; i++) {
        const struct fd_nbstat *ns = fd_nbstat_find(st, nb[i].addr);

        ROW(neighbour);
        COL(neighbour, addr, "0x%04x", nb[i].addr);
        COL(neighbour, callsign, "%s",
          nb[i].callsign[0] ? nb[i].callsign : "-");
        if (nb[i].has_ipv4)
            COL(neighbour, ipv4, "%u.%u.%u.%u/%u",
              nb[i].ipv4[0], nb[i].ipv4[1], nb[i].ipv4[2], nb[i].ipv4[3], nb[i].ipv4_prefix);
        else
            COL(neighbour, ipv4, "%s", "-");
        COL(neighbour, last_heard_s, "%.2f",
          st->now >= nb[i].last_heard ? secs(st, st->now - nb[i].last_heard)
                                        : 0.0);
        COL(neighbour, rssi_dbfs, "%.1f", nb[i].rssi_db);
        COL(neighbour, snr_db, "%.1f", nb[i].snr_db);
        COL(neighbour, max_mpdu, "%u", nb[i].max_mpdu);
        COL(neighbour, caps, "0x%x", nb[i].caps);
        COL(neighbour, profile, "%u", nb[i].phy_id);
        /* Link numbers of the daemon: last frame with a good CRC. */
        COL(neighbour, cfo_hz, "%.0f", ns ? ns->cfo_hz : NAN);
        COL(neighbour, rssi_db, "%.1f", ns ? ns->rssi_db : NAN);
        COL(neighbour, rx_frames, "%llu",
          ns ? (unsigned long long)ns->rx_frames : 0ull);
        COL(neighbour, tx_retry, "%llu",
          ns ? (unsigned long long)ns->tx_retry : 0ull);
        /* Bit error rate before the decoder: of the last frame of the
         * neighbour here, and of our last frame there (its report). */
        COL(neighbour, ber_rx, "%.2e", nb[i].has_ber_rx ? nb[i].ber_rx : NAN);
        COL(neighbour, ber_tx, "%.2e", nb[i].has_ber_tx ? nb[i].ber_tx : NAN);
        /* Rate selection: the profiles it receives, the profile of our
         * last DATA frame to it, the SNR it reported for our last frame
         * and the link quality that the selection uses now. */
        COL(neighbour, phy_mask, "0x%x", nb[i].phy_mask);
        COL(neighbour, tx_profile, "%u", nb[i].tx_profile);
        COL(neighbour, rx_profile, "%u", nb[i].rx_profile);
        COL(neighbour, snr_tx, "%.1f", nb[i].has_snr_tx ? nb[i].snr_tx : NAN);
        COL(neighbour, rate_q_db, "%.1f", nb[i].rate_q_db);
        /* Signed control frames: the state of its last HELLO, its key,
         * and whether it asked for our public key (it does not know us). */
        char id[2 * FART_KEYID_LEN + 1] = "-", fp[FART_FP_TEXT_LEN] = "-";
        const struct fart_known_key *k = NULL;

        if (nb[i].auth != FART_AUTH_UNSIGNED) {
            fart_hex_encode(nb[i].key_id, FART_KEYID_LEN, id);
            k = fart_keydb_find_id(&st->keydb, nb[i].key_id);
            if (k)
                fart_key_fingerprint(k->pub, fp);
        }
        COL(neighbour, auth, "%s", auth_name(nb[i].auth));
        COL(neighbour, key, "%s", id);
        COL(neighbour, fp, "%s", fp);
        COL(neighbour, key_state, "%s", k ? fd_auth_key_state(k) : "-");
        COL(neighbour, auth_req, "%d", (nb[i].caps & FART_CAP_AUTH_REQ) != 0);
        COL(neighbour, asked_key_age_s, "%.1f",
          nb[i].asked_key && st->now >= nb[i].asked_key_at
                ? secs(st, st->now - nb[i].asked_key_at) : -1.0);
        COL(neighbour, role, "%s", role_name(nb[i].role));
        COL(neighbour, partner, "%d", nb[i].partner);
        ENDROW();
    }
}

static void show_mac(struct fd_station *st, struct obuf *b)
{
    struct fart_mac_stats s;
    uint8_t rate_lo, rate_hi;

    fart_mac_get_stats(st->mac, &s);
#define S(f) F(mac, f, "%llu", U(s.f))
    S(msdu_queued); S(msdu_sent); S(msdu_delivered); S(msdu_dropped);
    S(msdu_bytes_sent); S(msdu_bytes_delivered);
    S(msdu_received); S(msdu_bytes_received);
    S(tx_mpdu); S(tx_bytes); S(tx_data); S(tx_rts); S(tx_cts); S(tx_ack);
    S(tx_hello); S(tx_bcast); S(tx_retry); S(tx_fail); S(tx_error);
    S(ack_timeout); S(cts_timeout); S(resp_late);
    S(tx_resp_profile); S(resp_profile_fail);
    S(rate_select); S(rate_change); S(rate_report); S(rate_stale);
    S(rate_probe); S(rate_rev_limit);
    S(tx_bcast_profile);
    for (unsigned k = 0; k < 16; k++)
        if (s.rate_tx[k]) {
            FK(mac, rate_tx_pN, "rate_tx_p%u", "%llu", k, U(s.rate_tx[k]));
            FK(mac, rate_lost_pN, "rate_lost_p%u", "%llu", k,
               U(s.rate_lost[k]));
            FK(mac, rate_air_s_pN, "rate_air_s_p%u", "%.3f", k,
               secs(st, s.rate_air[k]));
        }
    F(mac, bcast_profile, "%u", fart_mac_bcast_profile(st->mac));
    F(mac, rate, "%s", st->cfg.rate);
    fart_mac_rate_span(st->mac, &rate_lo, &rate_hi);
    F(mac, rate_profile_lo, "%u", rate_lo);
    F(mac, rate_profile_hi, "%u", rate_hi);
    S(rx_mpdu); S(rx_bytes); S(rx_data); S(rx_rts); S(rx_cts); S(rx_ack);
    S(rx_hello); S(rx_dup); S(rx_bad); S(rx_other_net); S(rx_malformed);
    S(rx_bad_text);
    S(rx_bad_version); S(rx_unsupported); S(rx_ack_unexpected);
    S(rx_frag_drop); S(reasm_timeout);
    S(cca_busy); S(backoff_slots); S(nav_set); S(nav_reset);
    S(access_turn); S(access_backoff); S(access_xifs); S(access_n);
    F(mac, access_wait_s, "%.3f", secs(st, s.access_wait_samples));
    S(queue_full); S(msdu_expired); S(addr_conflict); S(duty_defer);
    S(addr_moved); S(addr_defend); S(addr_notice_tx); S(addr_notice_rx);
    S(airtime_tx_samples);
    S(tx_beacon); S(tx_join); S(tx_accept); S(tx_reject);
    S(rx_beacon); S(rx_join); S(rx_accept); S(rx_reject);
    S(rx_not_partner); S(tx_not_partner); S(lease_expired);
    S(leave_start); S(leave_cut);
    S(tx_agg); S(tx_agg_mpdu); S(tx_bar); S(tx_ba); S(rx_agg_mpdu);
    S(rx_bar); S(rx_ba); S(rx_ba_unexpected); S(ba_timeout); S(agg_resync);
    S(rx_reorder_held); S(rx_reorder_timeout); S(rx_reorder_skip);
    S(qos_aqm_drop); S(qos_replaced); S(qos_pushout); S(qos_preempt);
    S(rdg_tx); S(rdg_rx);
    for (unsigned k = 0; k < FART_MAC_CLASSES; k++)
        FK(mac, qos_queued_CLASS, "qos_queued_%s", "%llu",
           fart_qos_class_name(k), U(s.qos_queued[k]));
    S(relay_tx); S(relay_fwd); S(relay_rx); S(relay_drop);
    S(cope_tx); S(cope_tx_native); S(cope_ack_split);
    S(cope_rx); S(cope_rx_decoded); S(cope_rx_nokey);
    for (unsigned k = 0; k < FART_MAC_AGG_POS; k++)
        if (s.agg_pos_tx[k]) {
            FK(mac, agg_posN_tx, "agg_pos%u_tx", "%llu", k,
               U(s.agg_pos_tx[k]));
            FK(mac, agg_posN_lost, "agg_pos%u_lost", "%llu", k,
               U(s.agg_pos_lost[k]));
        }
#undef S
    F(mac, airtime_tx_s, "%.3f", secs(st, s.airtime_tx_samples));
    /* load: the time in the MAC of the acknowledged unicast MSDUs, summed
     * (mean MAC delay = its growth over that of msdu_delivered) */
    F(mac, msdu_delay_s, "%.3f", secs(st, s.msdu_delay_samples));
    F(mac, tx_duty, "%.4f",
      st->now ?
        (double)s.airtime_tx_samples / (double)st->now : 0.0);
}

static void show_phy(struct fd_station *st, struct obuf *b)
{
    struct fart_phy_stats s;
    const struct fd_counters *c = &st->c;

    fart_phy_get_stats(fart_phy_frontend_inner(st->phy), &s);
    F(phy, name, "%s", st->phy_info.name);
    F(phy, carrier_cancel, "%d", st->cfg.carrier_cancel);
    F(phy, warm_start, "%d", st->cfg.warm_start);
    F(phy, stream, "%d", st->pp.phy_stream);
    F(phy, capture_db, "%.1f", st->cfg.capture_db);
    F(phy, low_if_hz, "%.0f", st->cfg.low_if_hz);
    {
        const struct fart_rf_iqcomp *q = fart_phy_frontend_iqcomp(st->phy);

        F(phy, rx_iq, "%s", st->cfg.rx_iq[0] ? st->cfg.rx_iq : "off");
        if (q) {
            F(phy, rx_iq_w_re, "%.5f", (double)crealf(q->w));
            F(phy, rx_iq_w_im, "%.5f", (double)cimagf(q->w));
            F(phy, rx_iq_image_db, "%.1f", fart_rf_iqcomp_irr_db(q));
        }
    }
    F(phy, profile, "%u", st->phy_info.phy_id);
    F(phy, symbol_rate, "%u", st->phy_info.symbol_rate);
    F(phy, raw_bit_rate, "%.1f", st->phy_info.raw_bit_rate);
    F(phy, max_frame_len, "%zu", st->phy_info.max_frame_len);
    F(phy, occupied_bw_hz, "%.0f", st->phy_info.occupied_bw_hz);
    F(phy, detected, "%llu", U(s.detected));
    F(phy, header_errors, "%llu", U(s.header_errors));
    F(phy, crc_ok, "%llu", U(s.crc_ok));
    F(phy, crc_fail, "%llu", U(s.crc_fail));
    F(phy, too_long, "%llu", U(s.too_long));
    F(phy, gaps, "%llu", U(s.gaps));
    F(phy, captured, "%llu", U(s.captured));
    F(phy, code, "%s",
      fart_phy_get_code(st->phy) == FART_PHY_CODE_LDPC ? "ldpc" : "conv");
    struct fart_phy_harq_stats hs;
    F(phy, harq, "%d", fart_phy_get_harq_stats(st->phy, &hs) == 0);
    F(phy, harq_stored, "%llu", U(hs.stored));
    F(phy, harq_combined, "%llu", U(hs.combined));
    F(phy, harq_recovered, "%llu", U(hs.recovered));
    F(phy, harq_freed, "%llu", U(hs.freed));
    F(phy, harq_not_kept, "%llu", U(hs.not_kept));
    F(phy, harq_mismatch, "%llu", U(hs.mismatch));
    F(phy, harq_rx_rv, "%llu,%llu,%llu,%llu",
      U(hs.rx_rv[0]), U(hs.rx_rv[1]), U(hs.rx_rv[2]), U(hs.rx_rv[3]));
    {
        /* the receiver and the modulators of the other profiles */
        unsigned long long mem = hs.mem_bytes;
        struct fart_phy_harq_stats ts;
        for (unsigned i = 0; i < FD_TXPHY_MAX; i++)
            if (st->txphy[i] &&
                fart_phy_get_harq_stats(st->txphy[i], &ts) == 0)
                mem += ts.mem_bytes;
        F(phy, harq_mem_bytes, "%llu", mem);
    }
    F(phy, power_dbfs, "%.1f", st->power_db);
    F(phy, noise_floor_dbfs, "%.1f", st->cca.floor_db);
    F(phy, noise_floor_estimator, "%s",
      st->cca.cfg.floor == FD_CCA_FLOOR_MIN ? "min" : "mean");
    F(phy, cca_threshold_dbfs, "%.1f", st->cca.thr_db);
    F(phy, cca_mode, "%s", st->cfg.cca_auto ? "auto" : "fixed");
    F(phy, cca_min_busy_blocks, "%u", st->cca.cfg.min_busy_blocks);
    F(phy, cca_busy, "%d", st->busy);
    F(phy, cca_energy_busy, "%d", st->cca.energy_busy);
    F(phy, blocks_cca_above, "%llu", U(st->cca.blocks_above));
    F(phy, cca_short_runs, "%llu", U(st->cca.short_runs));
    F(phy, blocks, "%llu", U(c->blocks));
    F(phy, blocks_blanked, "%llu", U(c->blocks_blanked));
    F(phy, blocks_tx, "%llu", U(c->blocks_tx));
    F(phy, blocks_cca_busy, "%llu", U(c->blocks_cca_busy));
    F(phy, bursts_tx, "%llu", U(c->bursts_tx));
    /* bursts that the radio started late (the station needed more than
     * the cushion of the backend to make them), and the longest time */
    F(phy, bursts_late, "%llu", U(c->bursts_late));
    F(phy, burst_late_max_us, "%.0f", 1e6 * secs(st, c->burst_late_max));
    F(phy, rxq_overflow, "%llu", U(c->rxq_overflow));
    F(phy, proc_avg_us, "%.1f",
      c->blocks ? c->proc_sum_us /
        (double)c->blocks : 0.0);
    F(phy, proc_max_us, "%.1f", c->proc_max_us);
    F(phy, block_us, "%.1f",
      1e6 * st->info.block_len /
        st->info.sample_rate);
}

/* "profile": the profile now and the changes at run time. */
static void show_profile(struct fd_station *st, struct obuf *b)
{
    F(profile, id, "%u", st->phy_info.phy_id);
    F(profile, name, "%s", st->phy_info.name);
    F(profile, sample_rate, "%u", st->info.sample_rate);
    F(profile, radio_rate, "%u",
      st->info.radio_rate ?
        st->info.radio_rate : st->info.sample_rate);
    F(profile, block_len, "%u", st->info.block_len);
    F(profile, clock_rate, "%u", st->clk_rate);
    F(profile, pending, "%u", st->prof_want);
    F(profile, changes, "%llu", U(st->c.prof_changes));
    F(profile, fails, "%llu", U(st->c.prof_fails));
    F(profile, reopens, "%llu", U(st->c.radio_reopens));
    F(profile, last_error, "%s", st->prof_err[0] ? st->prof_err : "-");
}

/* The answer to "profile N" when the change is done (switch.c). */
void fd_ctl_profile_done(struct fd_station *st, unsigned id, const char *name,
                         bool reopened, double ms, char *outbuf,
                         size_t outlen)
{
    struct obuf ob = { outbuf, outlen, 0 }, *b = &ob;

    out(b, "ok\n");
    F(profile, id, "%u", id);
    F(profile, name, "%s", name);
    F(profile, sample_rate, "%u", st->info.sample_rate);
    F(profile, radio_rate, "%u", st->info.radio_rate ?
      st->info.radio_rate : st->info.sample_rate);
    F(profile, block_len, "%u", st->info.block_len);
    F(profile, reopen, "%d", reopened);
    F(profile, time_ms, "%.0f", ms);
}

static void show_timing(struct fd_station *st, struct obuf *b)
{
    struct fart_mac_timing t;
    double k = 1e6 / st->clk_rate;

    if (fart_mac_get_timing(st->mac, &t) != 0) {
        F(timing, known, "%s", "0");
        return;
    }
#define T(f) F(timing, f##_us, "%.0f", t.f * k)
    T(block); T(turnaround); T(rx_latency); T(cca); T(slot); T(sifs); T(resp_gap);
    T(pifs); T(difs); T(xifs); T(eifs); T(ack_air); T(cts_air); T(ack_timeout);
    T(cts_timeout);
#undef T
    F(timing, tx_watchdog_us, "%.0f", (double)st->wd_us);
    /* an exchange on an idle channel: a small IP packet (84 bytes, an
     * IPv4 echo with 56 data bytes) and the backoff window */
    F(timing, data_air_ping_us, "%.0f",
      (double)st->phy->ops->airtime(st->phy, 84u + 13u) * 1e6 /
        st->info.sample_rate);
    {
        struct fart_mac_params mp;

        fart_mac_get_params(st->mac, &mp);
        F(timing, cw_min, "%u", mp.cw_min);
    }
    F(timing, access, "%s",
      st->cfg.access == FART_MAC_ACCESS_RANDOM ? "random" : "order");
    F(timing, access_wait_us, "%.0f", fart_mac_access_wait(st->mac) * k);
    F(timing, data_air_mtu_us, "%.0f",
      (double)st->phy->ops->airtime(st->phy, st->mtu + 13u) * 1e6 /
        st->info.sample_rate);
}

/* Prefixes through a node: the IPv4 prefixes of the map and the routes
 * added at run time ("route add"), IPv4 and IPv6. */
static void show_routes(struct fd_station *st, struct obuf *b)
{
    char a6[INET6_ADDRSTRLEN];

    for (size_t i = 0; i < st->ipmap.n; i++) {
        const struct fart_ipmap_entry *e = &st->ipmap.e[i];

        if (e->len == 32 && !e->is_route)
            continue;
        ROW(route);
        COL(route, prefix, "%u.%u.%u.%u/%u",
          e->ipv4 >> 24, (e->ipv4 >> 16) & 255, (e->ipv4 >> 8) & 255, e->ipv4 & 255, e->len);
        COL(route, addr, "0x%04x", e->addr);
        COL(route, source, "%s",
          e->is_static ? "static" : e->is_route ? "route" : "hello");
        ENDROW();
    }
    for (size_t i = 0; i < st->ip6map.n; i++) {
        const struct fart_ip6map_entry *e = &st->ip6map.e[i];

        if (e->is_route && inet_ntop(AF_INET6, e->prefix, a6, sizeof(a6))) {
            ROW(route);
            COL(route, prefix, "%s/%u", a6, e->len);
            COL(route, addr, "0x%04x", e->addr);
            COL(route, source, "%s", "route");
            ENDROW();
        }
    }
}

/* The unique local prefix of the station and the wired network behind
 * it: what the router advertisement says now. */
static void show_lan6(struct fd_station *st, struct obuf *b)
{
    char a6[INET6_ADDRSTRLEN];
    struct fart_ra ra;

    if (st->ula_on && inet_ntop(AF_INET6, st->ula, a6, sizeof(a6)))
        F(net, ula, "%s/%u", a6, FART_ULA_LEN);
    else
        F(net, ula, "%s", "-");
    if (st->deleg_set && inet_ntop(AF_INET6, st->deleg, a6, sizeof(a6)))
        F(net, delegated, "%s/%u", a6, st->deleg_len);
    else
        F(net, delegated, "%s", "-");
    F(lan, interface, "%s", st->lan.on ? st->cfg.lan_if : "-");
    if (!st->lan.on)
        return;
    fd_lan6_ra(st, false, &ra);
    F(lan, ra_tx, "%llu", U(st->lan.ra_tx));
    F(lan, rs_rx, "%llu", U(st->lan.rs_rx));
    F(lan, default_route, "%u", ra.router_lifetime_s);
    for (unsigned i = 0; i < ra.nprefix; i++)
        if (inet_ntop(AF_INET6, ra.prefix[i].prefix, a6, sizeof(a6))) {
            ROW(lan_prefix);
            COL(lan_prefix, prefix, "%s/%u", a6, ra.prefix[i].len);
            COL(lan_prefix, valid, "%u", ra.prefix[i].valid_s);
            COL(lan_prefix, preferred, "%u", ra.prefix[i].preferred_s);
            ENDROW();
        }
    for (unsigned i = 0; i < ra.nroute; i++)
        if (inet_ntop(AF_INET6, ra.route[i].prefix, a6, sizeof(a6))) {
            ROW(lan_route);
            COL(lan_route, prefix, "%s/%u", a6, ra.route[i].len);
            COL(lan_route, lifetime, "%u", ra.route[i].lifetime_s);
            ENDROW();
        }
}

/* The uplink of a hotspot or the NAT of a client (uplink.c). */
static void show_uplink(struct fd_station *st, struct obuf *b)
{
    const struct fd_uplink *u = &st->uplink;

    F(uplink, state, "%s", fd_uplink_state_name(u->state));
    if (!u->on)
        return;
    F(uplink, state_s, "%.0f", (fd_mono_ms() - u->state_ms) / 1000.0);
    F(uplink, interface, "%s", u->out_if[0] ? u->out_if : "-");
    F(uplink, inner, "%s", u->in_if[0] ? u->in_if : "-");
    F(uplink, ipv4, "%s", fd_fwd_mode_name(u->ipv4));
    F(uplink, ipv6, "%s", fd_fwd_mode_name(u->ipv6));
    F(uplink, cmd_runs, "%llu", U(u->cmd_runs));
    F(uplink, cmd_fails, "%llu", U(u->cmd_fails));
    if (u->cmd_status < 0)
        F(uplink, cmd_status, "%s", "-");
    else
        F(uplink, cmd_status, "%d", u->cmd_status);
}

static void show_net(struct fd_station *st, struct obuf *b)
{
    const struct fd_counters *c = &st->c;

    char a6[INET6_ADDRSTRLEN];
    uint8_t a[16] = { 0 };

#define C(f) F(net, f, "%llu", U(c->f))
    C(tun_rx_pkts); C(tun_rx_bytes); C(tun_tx_pkts); C(tun_tx_bytes);
    C(tun_rx_v6); C(tun_tx_v6);
    C(drop_not_ip); C(drop_no_route); C(drop_multicast); C(drop_too_long);
    C(drop_queue_full); C(drop_tun_write); C(drop_no_tun);
    C(drop_unknown_pt); C(drop_nd); C(nd_passed); C(drop_bad_ip);
    C(via_gateway); C(claim_refused); C(claim_outside); C(drop_src);
    C(accept_overlap);
    C(hc_tx); C(hc_tx_plain); C(hc_tx_saved); C(hc_rx); C(hc_bad); C(hc_err);
#undef C
    for (unsigned k = 0; k < FART_MAC_CLASSES; k++)
        FK(net, tun_class_CLASS, "tun_class_%s", "%llu",
           fart_qos_class_name(k), U(c->tun_class[k]));
    F(net, qos_flows, "%u", fart_qos_flows_active(&st->qos_flows, fd_station_ms(st)));
    F(net, qos_flows_new, "%llu", U(st->qos_flows.created));
    F(net, qos_flows_evicted, "%llu", U(st->qos_flows.evicted));
    F(net, qos_flows_demoted, "%llu", U(st->qos_flows.demoted));
    F(net, qos_flows_promoted, "%llu", U(st->qos_flows.promoted));
    F(net, hc, "%d", st->hc_on);
    F(net, ipv6, "%d", st->ip6_on);
    memcpy(a, st->prefix6, 8);
    if (st->has_prefix6 && inet_ntop(AF_INET6, a, a6, sizeof(a6)))
        F(net, ipv6_prefix, "%s/64", a6);
    else
        F(net, ipv6_prefix, "%s", "-");
    if (st->ip6_ll_set && inet_ntop(AF_INET6, st->ip6_ll, a6, sizeof(a6)))
        F(net, ipv6_ll, "%s", a6);
    else
        F(net, ipv6_ll, "%s", "-");
    if (st->ip6_gl_set && inet_ntop(AF_INET6, st->ip6_gl, a6, sizeof(a6)))
        F(net, ipv6_addr, "%s", a6);
    else
        F(net, ipv6_addr, "%s", "-");
    F(net, ipv6_gateway, "0x%04x", st->ip6_gw);
    show_lan6(st, b);
    for (size_t i = 0; i < st->ipmap.n; i++) {
        uint32_t ip = st->ipmap.e[i].ipv4;

        if (st->ipmap.e[i].len != 32 || st->ipmap.e[i].is_route)
            continue; /* in the route rows */
        ROW(peer);
        COL(peer, ipv4, "%u.%u.%u.%u",
          ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
        COL(peer, addr, "0x%04x", st->ipmap.e[i].addr);
        COL(peer, source, "%s", st->ipmap.e[i].is_static ? "static" : "hello");
        ENDROW();
    }
    for (size_t i = 0; i < st->ip6map.n; i++)
        if (!st->ip6map.e[i].is_route &&
            inet_ntop(AF_INET6, st->ip6map.e[i].prefix, a6, sizeof(a6))) {
            ROW(peer6);
            COL(peer6, prefix, "%s/%u", a6, st->ip6map.e[i].len);
            COL(peer6, addr, "0x%04x", st->ip6map.e[i].addr);
            COL(peer6, source, "%s",
              st->ip6map.e[i].is_static ? "static" : "client");
            ENDROW();
        }
    show_routes(st, b);
    for (unsigned i = 0; i < FD_NB_MAX; i++) {
        const struct fd_nb *n = &st->nb[i];

        if (n->addr == FART_ADDR_NONE)
            continue;
        ROW(ipnb);
        COL(ipnb, addr, "0x%04x", n->addr);
        COL(ipnb, ipv4, "%u.%u.%u.%u",
          n->ipv4 >> 24, (n->ipv4 >> 16) & 255, (n->ipv4 >> 8) & 255, n->ipv4 & 255);
        COL(ipnb, hc, "%d", (n->caps & FART_CAP_HC) != 0);
        ENDROW();
    }
}

/* Signed control frames: policy, own key, results of the checks. */
static void show_auth(struct fd_station *st, struct obuf *b)
{
    static const char *const mode[] = { "off", "verify-if-known", "require" };
    struct fart_mac_stats s;
    char id[2 * FART_KEYID_LEN + 1] = "-";

    fart_mac_get_stats(st->mac, &s);
    if (st->have_key)
        fart_hex_encode(st->key.pub, FART_KEYID_LEN, id);
    F(auth, mode, "%s",
      mode[st->cfg.auth_mode <= 2 ? st->cfg.auth_mode
                                                         : 0]);
    F(auth, sign, "%d", st->sign);
    F(auth, key_id, "%s", id);
    F(auth, known_keys, "%zu", st->keydb.n);
    if (st->have_key) {
        char fp[FART_FP_TEXT_LEN], pub[2 * FART_PUBKEY_LEN + 1];

        fart_key_fingerprint(st->key.pub, fp);
        fart_hex_encode(st->key.pub, FART_PUBKEY_LEN, pub);
        F(auth, fp, "%s", fp);
        F(auth, pub, "%s", pub);
    } else {
        F(auth, fp, "%s", "-");
        F(auth, pub, "%s", "-");
    }
    size_t nv = 0, nh = 0, nd = 0;
    for (size_t i = 0; i < st->keydb.n; i++) {
        uint32_t f = st->keydb.key[i].flags;

        if (f & FART_KEY_FLAG_DENY)
            nd++;
        else if (f & FART_KEY_FLAG_HEARD)
            nh++;
        else
            nv++;
    }
    F(auth, keys_verified, "%zu", nv);
    F(auth, keys_heard, "%zu", nh);
    F(auth, keys_denied, "%zu", nd);
    F(auth, strangers, "%zu", fart_mac_get_strangers(st->mac, NULL, 0));
    F(auth, enroll, "%d", st->cfg.auth_enroll);
    F(auth, known_keys_file, "%s",
      st->cfg.known_keys[0] ? st->cfg.known_keys : "-");
#define S(f) F(auth, f, "%llu", U(s.f))
    S(auth_ok); S(auth_bad_sig); S(auth_unknown_key); S(auth_denied);
    S(auth_replay); S(auth_stale); S(auth_malformed); S(auth_drop);
    S(auth_pin_callsign); S(auth_pin_key); S(auth_pin_addr);
    S(sign_fail); S(key_req_tx); S(key_req_rx); S(pubkey_tx); S(pubkey_rx);
#undef S
    F(auth, last_fail_addr, "0x%04x", st->last_auth_fail);
    struct fart_mac_pin_alert pa;
    bool pin = fart_mac_get_pin_alert(st->mac, &pa);

    F(auth, last_pin_why, "%s", pin ? fart_mac_pin_why_name(pa.why) : "-");
    F(auth, last_pin_addr, "0x%04x", pin ? pa.addr : 0);
    F(auth, last_pin_callsign, "%s", pin && pa.callsign[0] ? pa.callsign : "-");
    F(auth, last_pin_station, "%s", pin ? pa.pinned : "-");
    F(auth, last_pin_age_s, "%.1f",
      pin && st->now >= pa.at ? secs(st, st->now - pa.at) : -1.0);
}

/* The keys of the other stations and the strangers on the channel.
 * state of a key: verified (the operator confirmed it, or it came with
 * the file), heard (it was on the air, nobody confirmed it), denied. */
static void show_keys(struct fd_station *st, struct obuf *b)
{
    struct fart_mac_stranger sx[FART_MAC_STRANGERS_MAX];
    struct fart_mac_neighbour nb[64];
    size_t ns = fart_mac_get_strangers(st->mac, sx, FART_MAC_STRANGERS_MAX);
    size_t nn = fart_mac_get_neighbours(st->mac, nb, 64);
    char fp[FART_FP_TEXT_LEN], id[2 * FART_KEYID_LEN + 1];
    char pub[2 * FART_PUBKEY_LEN + 1];

    if (nn > 64)
        nn = 64;
    for (size_t i = 0; i < st->keydb.n; i++) {
        const struct fart_known_key *k = &st->keydb.key[i];
        bool present = false;

        for (size_t j = 0; j < nn; j++)
            present |= nb[j].auth != FART_AUTH_UNSIGNED &&
                       !memcmp(nb[j].key_id, k->pub, FART_KEYID_LEN);
        for (size_t j = 0; j < ns; j++)
            present |= sx[j].has_key_id &&
                       !memcmp(sx[j].key_id, k->pub, FART_KEYID_LEN);
        fart_key_fingerprint(k->pub, fp);
        fart_hex_encode(k->pub, FART_KEYID_LEN, id);
        fart_hex_encode(k->pub, FART_PUBKEY_LEN, pub);
        ROW(key);
        COL(key, callsign, "%s", k->callsign);
        COL(key, fp, "%s", fp);
        COL(key, state, "%s", fd_auth_key_state(k));
        COL(key, hotspot, "%d", (k->flags & FART_KEY_FLAG_HOTSPOT) != 0);
        COL(key, since, "%lld", (long long)k->since);
        COL(key, present, "%d", present);
        COL(key, id, "%s", id);
        COL(key, pub, "%s", pub);
        ENDROW();
    }
    for (size_t i = 0; i < ns; i++) {
        const struct fart_mac_stranger *s = &sx[i];

        strcpy(fp, "-");
        strcpy(id, "-");
        if (s->has_key_id)
            fart_hex_encode(s->key_id, FART_KEYID_LEN, id);
        if (s->has_pub)
            fart_key_fingerprint(s->pub, fp);
        ROW(stranger);
        COL(stranger, addr, "0x%04x", s->addr);
        COL(stranger, callsign, "%s", s->callsign[0] ? s->callsign : "-");
        COL(stranger, why, "%s", fart_mac_stranger_why_name(s->why));
        COL(stranger, fp, "%s", fp);
        COL(stranger, id, "%s", id);
        COL(stranger, passes, "%d", s->passes);
        COL(stranger, key_changed, "%d", s->key_changed);
        COL(stranger, hotspot, "%d", s->is_hotspot);
        COL(stranger, joined, "%d", s->joined);
        COL(stranger, asked_key_age_s, "%.1f",
          s->asked_key && st->now >= s->asked_key_at
                ? secs(st, st->now - s->asked_key_at) : -1.0);
        COL(stranger, age_s, "%.1f",
          st->now >= s->last_heard ? secs(st, st->now - s->last_heard)
                                     : 0.0);
        COL(stranger, rssi_dbfs, "%.1f", s->rssi_db);
        COL(stranger, snr_db, "%.1f", s->snr_db);
        COL(stranger, frames, "%u", s->frames);
        ENDROW();
    }
}

/* "PREFIX/LEN", or "-" without a prefix. */
static const char *ipv6_text(char *buf, size_t len, bool has,
                             const uint8_t *p, uint8_t plen)
{
    char s[INET6_ADDRSTRLEN] = "";

    if (has && inet_ntop(AF_INET6, p, s, sizeof(s)))
        snprintf(buf, len, "%s/%u", s, plen);
    else
        snprintf(buf, len, "-");
    return buf;
}

/* DNS servers as a list separated by commas, or "-". */
static const char *dns_text(char *buf, size_t len, const uint8_t (*a4)[4],
                            unsigned n4, const uint8_t (*a6)[16], unsigned n6)
{
    size_t o = 0;

    buf[0] = '\0';
    for (unsigned i = 0; i < n4 && o < len; i++)
        o += (size_t)snprintf(buf + o, len - o, "%s%u.%u.%u.%u", o ? "," : "",
                              a4[i][0], a4[i][1], a4[i][2], a4[i][3]);
    for (unsigned i = 0; i < n6 && o < len; i++) {
        char s[INET6_ADDRSTRLEN];

        inet_ntop(AF_INET6, a6[i], s, sizeof(s));
        o += (size_t)snprintf(buf + o, len - o, "%s%s", o ? "," : "", s);
    }
    if (!buf[0])
        snprintf(buf, len, "-");
    return buf;
}

/* The networks heard: one row per hotspot whose BEACON passed. */
static void show_networks(struct fd_station *st, struct obuf *b)
{
    struct fart_mac_network nw[FART_MAC_NETS_MAX];
    size_t n = fart_mac_get_networks(st->mac, nw, FART_MAC_NETS_MAX);

    for (size_t i = 0; i < n && i < FART_MAC_NETS_MAX; i++) {
        static const char *const off[] = { "ipv4", "ipv6", "ipn", "dtn" };
        char offer[24] = "", fp[FART_FP_TEXT_LEN] = "-";
        const struct fart_known_key *k = NULL;
        size_t o = 0;

        for (unsigned j = 0; j < 4; j++)
            if (nw[i].offer & (1u << j))
                o += (size_t)snprintf(offer + o, sizeof(offer) - o, "%s%s",
                                      o ? "," : "", off[j]);
        if (nw[i].auth != FART_AUTH_UNSIGNED) {
            k = fart_keydb_find_id(&st->keydb, nw[i].key_id);
            if (k)
                fart_key_fingerprint(k->pub, fp);
        }
        ROW(network);
        COL(network, addr, "0x%04x", nw[i].addr);
        COL(network, callsign, "%s", nw[i].callsign[0] ? nw[i].callsign : "-");
        COL(network, name, "%s", nw[i].net_name[0] ? nw[i].net_name : "-");
        COL(network, closed, "%d", nw[i].closed);
        COL(network, uplink, "%d", nw[i].uplink);
        COL(network, offer, "%s", o ? offer : "-");
        COL(network, auth, "%s", auth_name(nw[i].auth));
        COL(network, key_state, "%s", k ? fd_auth_key_state(k) : "-");
        COL(network, key_hotspot, "%d", nw[i].key_hotspot);
        COL(network, fp, "%s", fp);
        COL(network, rssi_dbfs, "%.1f", nw[i].rssi_db);
        COL(network, snr_db, "%.1f", nw[i].snr_db);
        COL(network, age_s, "%.1f",
            st->now >= nw[i].last_heard ? secs(st, st->now - nw[i].last_heard)
                                         : 0.0);
        COL(network, selected, "%d", nw[i].selected);
        COL(network, reject, "%s", fart_mac_reject_name(nw[i].reject_reason));
        ENDROW();
    }
}

/* Association: what the client got, or the clients of the hotspot, and
 * the networks heard. */
static void show_assoc(struct fd_station *st, struct obuf *b)
{
    static const char *const state[] = { "off", "scan", "joining",
                                         "associated", "rejected" };
    char a6[INET6_ADDRSTRLEN + 8], dns[2 * INET6_ADDRSTRLEN + 48];
    struct fart_mac_stats s;

    fart_mac_get_stats(st->mac, &s);
    F(assoc, role, "%s", role_name(st->cfg.role));
    if (st->cfg.role == FART_MAC_ROLE_CLIENT) {
        struct fart_mac_assoc a;
        bool on;

        fart_mac_get_assoc(st->mac, &a);
        on = a.state == FART_ASSOC_ASSOCIATED;
        F(assoc, state, "%s", state[a.state <= 4 ? a.state : 0]);
        F(assoc, hotspot, "0x%04x", a.hotspot);
        F(assoc, hotspot_callsign, "%s",
          a.hotspot_callsign[0] ? a.hotspot_callsign : "-");
        F(assoc, hotspot_auth, "%s", auth_name(a.hotspot_auth));
        F(assoc, network_name, "%s", a.net_name[0] ? a.net_name : "-");
        F(assoc, network_want, "%s", a.want_any ? "any" : a.want);
        F(assoc, closed, "%d", a.closed);
        F(assoc, uplink, "%d", a.uplink);
        F(assoc, join_attempts, "%u", a.join_attempts);
        F(assoc, reject_reason, "%s", fart_mac_reject_name(a.reject_reason));
        F(assoc, lease_s, "%u", on ? a.lease_s : 0);
        F(assoc, lease_left_s, "%.1f",
          on && a.lease_until > st->now ?
            secs(st, a.lease_until - st->now) : 0.0);
        if (on && a.has_ipv4)
            F(assoc, ipv4, "%u.%u.%u.%u/%u",
              a.ipv4[0], a.ipv4[1], a.ipv4[2], a.ipv4[3], a.ipv4_prefix);
        else
            F(assoc, ipv4, "%s", "-");
        if (on && a.has_gateway)
            F(assoc, gateway, "%u.%u.%u.%u",
              a.gateway[0], a.gateway[1], a.gateway[2], a.gateway[3]);
        else
            F(assoc, gateway, "%s", "-");
        F(assoc, ipv6, "%s", ipv6_text(a6, sizeof(a6), on && a.has_ipv6,
                                       a.ipv6, a.ipv6_len));
        if (on && a.has_ipn)
            F(assoc, dtn_ipn, "ipn:%llu.0", U(a.ipn));
        else
            F(assoc, dtn_ipn, "%s", "-");
        F(assoc, dtn_eid, "%s", on && a.dtn_eid[0] ? a.dtn_eid : "-");
        F(assoc, dns, "%s", dns_text(dns, sizeof(dns), a.dns4,
                                     on ? a.dns4_n : 0, NULL, 0));
        F(assoc, dns6, "%s", dns_text(dns, sizeof(dns), NULL, 0, a.dns6,
                                      on ? a.dns6_n : 0));
        F(assoc, associated, "%llu", U(st->n_assoc));
        F(assoc, disassociated, "%llu", U(st->n_disassoc));
        F(assoc, rejected, "%llu", U(st->n_reject));
        F(assoc, accept_out_of_range, "%llu", U(s.accept_out_of_range));
        F(assoc, via_gateway, "%llu", U(st->c.via_gateway));
    }
    if (st->cfg.role == FART_MAC_ROLE_HOTSPOT) {
        struct fart_mac_client cl[FART_MAC_CLIENTS_MAX];
        size_t n = fart_mac_get_clients(st->mac, cl, FART_MAC_CLIENTS_MAX);
        size_t active = 0;

        for (size_t i = 0; i < n; i++)
            active += cl[i].active;
        F(assoc, network_name, "%s",
          st->cfg.net_name[0] ? st->cfg.net_name : "-");
        uint8_t d4[FART_MAC_DNS4_MAX][4];
        struct fart_mac_assoc a;
        static const uint8_t self[4];

        fart_mac_get_assoc(st->mac, &a);
        F(assoc, closed, "%d", st->cfg.auth_mode == FART_MAC_AUTH_REQUIRE);
        F(assoc, open, "%d", st->cfg.hotspot_open);
        F(assoc, uplink, "%d", a.uplink);
        /* what the hotspot gives, with self resolved as for the MAC */
        memcpy(d4, st->cfg.dns4, sizeof(d4));
        for (unsigned i = 0; i < st->cfg.dns4_n; i++)
            if (!memcmp(d4[i], self, 4))
                memcpy(d4[i], st->cfg.ipv4, 4);
        F(assoc, dns, "%s", dns_text(dns, sizeof(dns), d4, st->cfg.dns4_n,
                                     NULL, 0));
        F(assoc, dns6, "%s", dns_text(dns, sizeof(dns), NULL, 0,
                                      st->cfg.dns6, st->cfg.dns6_n));
        F(assoc, clients, "%zu", active);
        F(assoc, slots_used, "%zu", n);
        F(assoc, join_rate_limited, "%llu", U(s.join_rate_limited));
        for (size_t i = 0; i < n; i++) {
            char id[2 * FART_KEYID_LEN + 1] = "-";

            if (cl[i].auth == FART_AUTH_VERIFIED)
                fart_hex_encode(cl[i].key_id, FART_KEYID_LEN, id);
            ROW(client);
            COL(client, addr, "0x%04x", cl[i].addr);
            COL(client, callsign, "%s", cl[i].callsign);
            COL(client, auth, "%s", auth_name(cl[i].auth));
            COL(client, key, "%s", id);
            COL(client, active, "%d", cl[i].active);
            COL(client, present, "%d", cl[i].present);
            COL(client, lease_left_s, "%.1f",
              cl[i].active && cl[i].lease_until > st->now ?
                secs(st, cl[i].lease_until - st->now) : 0.0);
            if (cl[i].has_ipv4)
                COL(client, ipv4, "%u.%u.%u.%u/%u",
                  cl[i].ipv4[0], cl[i].ipv4[1], cl[i].ipv4[2], cl[i].ipv4[3], cl[i].ipv4_prefix);
            else
                COL(client, ipv4, "%s", "-");
            COL(client, ipv6, "%s", ipv6_text(a6, sizeof(a6), cl[i].has_ipv6,
                                              cl[i].ipv6, cl[i].ipv6_len));
            if (cl[i].has_ipn)
                COL(client, dtn_ipn, "ipn:%llu.0", U(cl[i].ipn));
            else
                COL(client, dtn_ipn, "%s", "-");
            COL(client, dtn_eid, "%s", cl[i].dtn_eid[0] ? cl[i].dtn_eid : "-");
            ENDROW();
        }
    }
    show_networks(st, b);
}

static void show_monitor(struct fd_station *st, struct obuf *b)
{
    struct fart_monitor_stats s = { 0 };

    /* The counters are the sums over all destinations. */
    F(monitor, udp, "%s", st->nmon ? st->cfg.monitor_udp : "off");
    F(monitor, destinations, "%u", st->nmon);
    for (unsigned i = 0; i < st->nmon; i++) {
        struct fart_monitor_stats x = { 0 };

        fart_monitor_get_stats(st->mon[i], &x);
        s.sent += x.sent;
        s.dropped += x.dropped;
        s.too_long += x.too_long;
    }
    F(monitor, sent, "%llu", U(s.sent));
    F(monitor, dropped, "%llu", U(s.dropped));
    F(monitor, too_long, "%llu", U(s.too_long));
}

static void show_radio(struct fd_station *st, struct obuf *b)
{
    F(radio, backend, "%s", st->cfg.backend);
    F(radio, active, "%s", st->cfg.radio_active);
    F(radio, center_hz, "%.0f", st->cfg.center_hz);
    F(radio, freq_corr_hz, "%.0f", st->cfg.freq_corr_hz);
    F(radio, att1_db, "%.1f", st->att_db[0]);
    F(radio, att2_db, "%.1f", st->att_db[1]);
    F(radio, rx_lna_db, "%d", st->rx_lna_db);
    F(radio, rx_pga_db, "%d", st->rx_pga_db);
    F(radio, pa_allow, "%d", st->cfg.pa_allow);
    /* settings that came during a burst and were done after it */
    F(radio, ctl_waits, "%llu", U(st->c.ctl_waits));
    F(radio, ctl_wait_fails, "%llu", U(st->c.ctl_wait_fails));
    F(radio, ctl_wait_max_ms, "%.0f", st->c.ctl_wait_max_ms);
    if (st->ntxlevel) {
        /* The gains that the radio has: read back by the helper, or the
         * values of the level table when the helper does not report. */
        F(radio, tx_mixer_db, "%.1f", st->tx_mixer_db);
        F(radio, tx_dac_db, "%d", st->tx_dac_db);
        F(radio, tx_gain_source, "%s",
          st->tx_gain_readback ?
            "readback" : "table");
    }
    {
        const struct fd_backend *bk = fd_backend_find(st->cfg.backend);

        if (bk && bk->show)
            bk->show(st->radio, b);
    }
}

static void show_safety(struct fd_station *st, struct obuf *b)
{
    const struct fd_counters *c = &st->c;

    F(safety, tx_enable, "%d", st->tx_enable);
    F(safety, idle_inhibit, "%d", st->idle_inhibit);
    F(safety, idle_tx_timeout_s, "%u", st->cfg.idle_tx_timeout_s);
    F(safety, tx_watchdog_ms, "%.1f", 1e3 * secs(st, st->wd_samples));
    F(safety, wd_refused, "%llu", U(c->wd_refused));
    F(safety, txdc_blocked, "%llu", U(c->txdc_blocked));
    F(safety, wd_trips, "%llu", U(c->wd_trips));
    F(safety, idle_inhibits, "%llu", U(c->idle_inhibits));
    F(safety, leave_sent, "%llu", U(c->leave_sent));
    F(safety, leave_cut, "%llu", U(c->leave_cut));
    F(safety, temp_inhibit, "%d", st->temp_inhibit);
    F(safety, cpu_temp_c, "%.1f", st->cpu_temp_c);
    F(safety, max_cpu_temp_c, "%.0f", st->cfg.max_cpu_temp_c);
    F(safety, temp_inhibits, "%llu", U(c->temp_inhibits));
}

static void show_test(struct fd_station *st, struct obuf *b)
{
    const struct fd_counters *c = &st->c;

    F(test, traffic, "%s", st->traffic.on ? "on" : "off");
    if (st->traffic.on) {
        F(test, dst, "0x%04x", st->traffic.dst);
        F(test, rate_pps, "%g", st->traffic.rate_pps);
        F(test, size, "%u", st->traffic.size);
    }
    F(test, tx, "%llu", U(c->test_tx));
    F(test, tx_bytes, "%llu", U(c->test_tx_bytes));
    F(test, tx_refused, "%llu", U(c->test_tx_refused));
    F(test, rx, "%llu", U(c->test_rx));
    F(test, rx_bytes, "%llu", U(c->test_rx_bytes));
    F(test, rx_lost, "%llu", U(c->test_rx_lost));
    F(test, rx_reorder, "%llu", U(c->test_rx_reorder));
    F(test, rx_corrupt, "%llu", U(c->test_rx_corrupt));
    F(test, latency_avg_ms, "%.2f",
      c->test_rx ?
        1e3 * c->test_lat_sum_s / (double)c->test_rx : 0.0);
    F(test, latency_max_ms, "%.2f", 1e3 * c->test_lat_max_s);
    F(test, echo_rx, "%llu", U(c->test_echo_rx));
    F(test, echo_drop, "%llu", U(c->test_echo_drop));
    F(test, rtt_min_ms, "%.2f", 1e3 * c->test_rtt_min_s);
    F(test, rtt_avg_ms, "%.2f",
      c->test_echo_rx ?
        1e3 * c->test_rtt_sum_s / (double)c->test_echo_rx : 0.0);
    F(test, rtt_max_ms, "%.2f", 1e3 * c->test_rtt_max_s);
}

/* The commands: a first word without a row here is refused. */
static const struct ctl_cmd {
    const char *word, *args, *summary;
} ctl_cmds[] = {
#define CTL_CMD(word, args, output, summary, doc) { #word, args, summary },
#include "ctl_cmds.def"
#undef CTL_CMD
};
#define CTL_NCMDS (sizeof(ctl_cmds) / sizeof(ctl_cmds[0]))

static bool ctl_known(const char *word)
{
    for (size_t i = 0; i < CTL_NCMDS; i++)
        if (!strcmp(ctl_cmds[i].word, word))
            return true;
    return false;
}

/* The arguments did not fit a form of the command. */
static void usage_error(const char *word, char *outbuf, size_t outlen)
{
    struct obuf ob = { outbuf, outlen, 0 }, *b = &ob;
    bool first = true;

    out(b, "error: usage: ");
    for (size_t i = 0; i < CTL_NCMDS; i++) {
        if (strcmp(ctl_cmds[i].word, word))
            continue;
        out(b, "%s%s%s%s", first ? "" : "; ", word,
            ctl_cmds[i].args[0] ? " " : "", ctl_cmds[i].args);
        first = false;
    }
    out(b, "\n");
}

int fd_ctl_exec(struct fd_station *st, char *cmd, char *outbuf, size_t outlen)
{
    struct obuf ob = { outbuf, outlen, 0 }, *b = &ob;
    char *w[8], *save = NULL;
    int nw = 0;

    for (char *t = strtok_r(cmd, " \t\r\n", &save); t && nw < 8;
         t = strtok_r(NULL, " \t\r\n", &save))
        w[nw++] = t;
    if (nw == 0 || !strcmp(w[0], "help")) {
        /* the texts are in fartctl, which compiles the same tables */
        snprintf(outbuf, outlen, "error: fartctl answers help itself\n");
        return 0;
    }
    if (!ctl_known(w[0])) {
        snprintf(outbuf, outlen, "error: unknown command '%s', try help\n",
                 w[0]);
        return 0;
    }
    fd_log(FD_LOG_DEBUG, "control: %s", w[0]);
    out(b, "ok\n");
    if (!strcmp(w[0], "status")) {
        show_status(st, b);
    } else if (!strcmp(w[0], "neighbours")) {
        show_neighbours(st, b);
    } else if (!strcmp(w[0], "mac")) {
        show_mac(st, b);
    } else if (!strcmp(w[0], "phy")) {
        show_phy(st, b);
    } else if (!strcmp(w[0], "timing")) {
        show_timing(st, b);
    } else if (!strcmp(w[0], "net")) {
        show_net(st, b);
    } else if (!strcmp(w[0], "uplink")) {
        show_uplink(st, b);
    } else if (!strcmp(w[0], "assoc")) {
        show_assoc(st, b);
    } else if (!strcmp(w[0], "networks") && nw == 1) {
        show_networks(st, b);
    } else if (!strcmp(w[0], "network")) {
        const char *name = nw > 1 ? w[1] : "";

        if (st->cfg.role != FART_MAC_ROLE_CLIENT) {
            snprintf(outbuf, outlen, "error: network: not a client\n");
            return 0;
        }
        /* no name of a network has a blank ("Text from the air" in
         * fart/mac.h), so a name is one word */
        if (nw > 2 ||
            (nw == 2 &&
             fart_mac_set_network(st->mac, strcmp(name, "any") ? name
                                                               : NULL) != 0)) {
            snprintf(outbuf, outlen, "error: network: a name of up to %u "
                     "printable ASCII characters without a blank, or any\n",
                     FART_NET_NAME_MAX);
            return 0;
        }
        if (nw > 1)
            fd_log(FD_LOG_INFO, "client: network %s", name);
        show_assoc(st, b);
    } else if (!strcmp(w[0], "auth")) {
        show_auth(st, b);
    } else if (!strcmp(w[0], "keys") && nw == 1) {
        show_keys(st, b);
    } else if ((!strcmp(w[0], "keys") && nw == 2 && !strcmp(w[1], "reload")) ||
               (!strcmp(w[0], "trust") && nw >= 2 && nw <= 4) ||
               (!strcmp(w[0], "replace") && nw == 3) ||
               (!strcmp(w[0], "deny") && nw == 2) ||
               (!strcmp(w[0], "forget") && nw == 2)) {
        char err[320];
        int rc;

        if (!strcmp(w[0], "keys")) {
            rc = fd_auth_reload(st, err, sizeof(err));
        } else if (!strcmp(w[0], "trust")) {
            bool hs = !strcmp(w[nw - 1], "hotspot");
            int na = nw - (hs ? 1 : 0);

            if (na == 3)   /* trust CALLSIGN PUBKEY: a key that was not heard */
                rc = fd_auth_add(st, w[1], w[2], hs, err, sizeof(err));
            else if (na == 2)
                rc = fd_auth_trust(st, w[1], hs, err, sizeof(err));
            else
                rc = -1, snprintf(err, sizeof(err), "trust WHO [hotspot]");
        } else if (!strcmp(w[0], "replace")) {
            rc = fd_auth_replace(st, w[1], w[2], err, sizeof(err));
        } else if (!strcmp(w[0], "deny")) {
            rc = fd_auth_deny(st, w[1], err, sizeof(err));
        } else {
            rc = fd_auth_forget(st, w[1], err, sizeof(err));
        }
        if (rc != 0) {
            snprintf(outbuf, outlen, "error: %s\n", err);
            return 0;
        }
        show_keys(st, b);
    } else if (!strcmp(w[0], "wake")) {
        show_wake(st, b);
    } else if (!strcmp(w[0], "monitor")) {
        show_monitor(st, b);
    } else if (!strcmp(w[0], "safety")) {
        show_safety(st, b);
    } else if (!strcmp(w[0], "radio")) {
        show_radio(st, b);
    } else if (!strcmp(w[0], "test")) {
        show_test(st, b);
    } else if (!strcmp(w[0], "all")) {
        show_status(st, b);
        show_neighbours(st, b);
        show_mac(st, b);
        show_phy(st, b);
        show_timing(st, b);
        show_net(st, b);
        show_uplink(st, b);
        show_assoc(st, b);
        show_auth(st, b);
        show_wake(st, b);
        show_monitor(st, b);
        show_safety(st, b);
        show_radio(st, b);
        show_profile(st, b);
        show_test(st, b);
        show_busy(st, b);
        show_scan(st, b);
        show_rec(st, b);
        show_rx(st, b);
    } else if (!strcmp(w[0], "txobs") && nw == 1) {
        show_txobs(st, b);
    } else if (!strcmp(w[0], "txpower") && nw <= 2) {
        char err[160];

        if (nw == 2) {
            char *end;
            unsigned long idx = strtoul(w[1], &end, 10);
            int rc;

            if (!strcmp(w[1], "next"))
                rc = fd_txpower_next(st, err, sizeof(err));
            else if (*w[1] && !*end)
                rc = fd_txpower_set(st, (unsigned)idx, err, sizeof(err));
            else {
                snprintf(err, sizeof(err), "expected a level number or "
                         "next");
                rc = -1;
            }
            if (rc == FD_BUSY)
                goto busy;
            if (rc != 0) {
                snprintf(outbuf, outlen, "error: %s\n", err);
                return 0;
            }
            fd_txlevel_store(st);
        }
        show_txpower(st, b);
    } else if (!strcmp(w[0], "dpd") && nw <= 2) {
        if (nw == 2 && !strcmp(w[1], "reload")) {
            char err[240];

            if (!st->dpd_path[0]) {
                snprintf(outbuf, outlen, "error: no [radio] tx_dpd file\n");
                return 0;
            }
            if (fd_dpd_load(st, st->dpd_path, err, sizeof(err)) < 0) {
                /* the tables of before stay */
                snprintf(outbuf, outlen, "error: %s\n", err);
                return 0;
            }
        } else if (nw == 2 && (!strcmp(w[1], "off") || !strcmp(w[1], "on"))) {
            st->dpd_enable = !strcmp(w[1], "on");
            fd_dpd_update_peak(st);
        } else if (nw == 2) {
            snprintf(outbuf, outlen, "error: expected dpd [reload|off|on]\n");
            return 0;
        }
        F(dpd, state, "%s", fd_dpd_state(st));
        F(dpd, file, "%s", st->dpd_path[0] ? st->dpd_path : "-");
        F(dpd, level, "%u", st->txidx);
        F(dpd, burst_peak, "%.3f", st->burst_peak);
    } else if (!strcmp(w[0], "txdc") && (nw == 1 || nw == 3)) {
        unsigned idx = st->txidx < FART_RF_TXDC_LEVELS ? st->txidx : 0;
        fart_cf32_t dc;

        if (nw == 3 && st->txobs.on) {
            /* tx_burst() takes the pair of the tracker, so a pair set
             * here would never reach a burst */
            snprintf(outbuf, outlen, "error: the online TX DC calibration "
                     "finds the pairs (txobs), a pair cannot be set "
                     "([radio] tx_dc_every = 0 turns it off)\n");
            return 0;
        }
        if (nw == 3) {
            char *e1, *e2;
            double vi = strtod(w[1], &e1), vq = strtod(w[2], &e2);

            if (*e1 || *e2 || !(vi >= -1.0 && vi <= 1.0) ||
                !(vq >= -1.0 && vq <= 1.0)) {
                snprintf(outbuf, outlen, "error: expected I Q, -1..1 "
                         "each\n");
                return 0;
            }
            {
                /* head room of the DAC for a burst and the correction */
                char why[160];

                if (!fd_txdc_fits(st, (fart_cf32_t)(vi + I * vq), why,
                                  sizeof(why))) {
                    snprintf(outbuf, outlen, "error: %s\n", why);
                    return 0;
                }
            }
            st->txdc.dc[idx] = (fart_cf32_t)(vi + I * vq);
            if (st->txdc.n <= idx)
                st->txdc.n = idx + 1;
        }
        dc = st->txobs.on ? fd_txobs_pair(st) : fart_rf_txdc_get(&st->txdc, idx);
        F(txdc, level, "%u", idx);
        F(txdc, i, "%.6f", (double)crealf(dc));
        F(txdc, q, "%.6f", (double)cimagf(dc));
    } else if (!strcmp(w[0], "carrier") &&
               (nw == 1 || (nw == 2 && !strcmp(w[1], "reset")))) {
        for (unsigned i = 0; i < FD_NBSTAT_MAX; i++) {
            struct fd_nbstat *n = &st->nbstat[i];

            if (!n->used)
                continue;
            if (nw == 2) {
                n->car_i = n->car_q = 0;
                n->car_n = 0;
                continue;
            }
            double ci = n->car_n ? n->car_i / n->car_n : NAN;
            double cq = n->car_n ? n->car_q / n->car_n : NAN;
            ROW(carrier);
            COL(carrier, addr, "0x%04x", n->addr);
            COL(carrier, frames, "%u", n->car_n);
            COL(carrier, i, "%.6f", ci);
            COL(carrier, q, "%.6f", cq);
            COL(carrier, level, "%.6f", sqrt(ci * ci + cq * cq));
            ENDROW();
        }
    } else if (!strcmp(w[0], "rxgain") && nw == 3) {
        char err[160];
        int rc = fd_rxgain_set(st, atoi(w[1]), atoi(w[2]), err, sizeof(err));

        if (rc == FD_BUSY)
            goto busy;
        if (rc != 0) {
            snprintf(outbuf, outlen, "error: %s\n", err);
            return 0;
        }
        F(rxgain, lna_db, "%d", st->rx_lna_db);
        F(rxgain, pga_db, "%d", st->rx_pga_db);
    } else if (!strcmp(w[0], "agg") && nw <= 3) {
        struct fart_mac_params p;

        fart_mac_get_params(st->mac, &p);
        if (nw >= 2) {
            char *end;
            unsigned long f = strtoul(w[1], &end, 10);
            unsigned long ms = p.agg_max_airtime_us / 1000u;

            if (nw == 3)
                ms = strtoul(w[2], NULL, 10);
            if (!*w[1] || *end || f < 1 || f > FART_MAC_BA_WINDOW ||
                ms < 1 || ms > 60000) {
                snprintf(outbuf, outlen, "error: agg FRAMES (1..%u) "
                         "[AIRTIME_MS 1..60000]\n", FART_MAC_BA_WINDOW);
                return 0;
            }
            p.agg_max_frames = (uint8_t)f;
            p.agg_max_airtime_us = (uint32_t)ms * 1000u;
            if (fart_mac_set_params(st->mac, &p) != 0) {
                snprintf(outbuf, outlen, "error: the MAC refused it\n");
                return 0;
            }
            fd_log(FD_LOG_INFO, "mac: aggregation %lu MPDUs, %lu ms", f, ms);
        }
        F(agg, max_frames, "%u", (unsigned)p.agg_max_frames);
        F(agg, max_airtime_ms, "%u", p.agg_max_airtime_us / 1000u);
    } else if (!strcmp(w[0], "iqtap") && nw <= 4) {
        char err[300];

        if (nw == 2 && !strcmp(w[1], "off")) {
            fd_iqtap_stop(st);
        } else if (nw >= 3) {
            char *end;
            unsigned long long max = strtoull(w[2], &end, 10);
            bool sc16 = nw == 4 && !strcmp(w[3], "sc16");

            if (!*w[2] || *end || (nw == 4 && !sc16 && strcmp(w[3], "cf32"))) {
                snprintf(outbuf, outlen, "error: iqtap PATH MAX_BYTES "
                         "[cf32|sc16] | off\n");
                return 0;
            }
            if (fd_iqtap_start(st, w[1], max, sc16, err, sizeof(err)) != 0) {
                snprintf(outbuf, outlen, "error: %s\n", err);
                return 0;
            }
        } else if (nw != 1) {
            snprintf(outbuf, outlen, "error: iqtap PATH MAX_BYTES "
                     "[cf32|sc16] | off\n");
            return 0;
        }
        F(iqtap, active, "%d", st->iq_tap ? 1 : 0);
        F(iqtap, path, "%s", st->iq_tap_path[0] ? st->iq_tap_path : "-");
        F(iqtap, format, "%s", st->iq_tap_sc16 ? "sc16" : "cf32");
        F(iqtap, bytes, "%llu", st->iq_tap_bytes);
        F(iqtap, max_bytes, "%llu", st->iq_tap_max);
        F(iqtap, sample_rate, "%u", st->info.sample_rate);
    } else if (!strcmp(w[0], "burstlog") && nw <= 3) {
        char err[300];
        bool bytes = nw < 3 ? st->cfg.burst_log_bytes : !strcmp(w[2], "bytes");

        if (nw == 2 && !strcmp(w[1], "off")) {
            fd_blog_stop(st);
        } else if (nw >= 2) {
            if (nw == 3 && !bytes && strcmp(w[2], "nobytes")) {
                snprintf(outbuf, outlen, "error: burstlog PATH "
                         "[bytes|nobytes] | off\n");
                return 0;
            }
            if (fd_blog_start(st, w[1], bytes, err, sizeof(err)) != 0) {
                snprintf(outbuf, outlen, "error: %s\n", err);
                return 0;
            }
        }
        F(burstlog, active, "%d", st->blog.f ? 1 : 0);
        F(burstlog, path, "%s", st->blog.path[0] ? st->blog.path : "-");
        F(burstlog, bytes, "%d", st->blog.bytes ? 1 : 0);
        F(burstlog, lines, "%llu", (unsigned long long)st->blog.lines);
        F(burstlog, part, "%u", st->blog.part);
    } else if (!strcmp(w[0], "atten") && nw == 3) {
        char err[160];
        int rc = fd_atten_set(st, atof(w[1]), atof(w[2]), err, sizeof(err));

        if (rc == FD_BUSY)
            goto busy;
        if (rc != 0) {
            snprintf(outbuf, outlen, "error: %s\n", err);
            return 0;
        }
        F(atten, att1_db, "%.1f", st->att_db[0]);
        F(atten, att2_db, "%.1f", st->att_db[1]);
    } else if (!strcmp(w[0], "tx") && nw == 1) {
        show_tx(st, b);
    } else if (!strcmp(w[0], "profiles") && nw == 1) {
        show_profiles(b);
    } else if (!strcmp(w[0], "profile") && nw <= 2) {
        char err[160], *end;
        unsigned long id;
        int r;

        if (nw == 2) {
            id = strtoul(w[1], &end, 10);
            if (!*w[1] || *end || id > 255) {
                snprintf(outbuf, outlen, "error: profile N\n");
                return 0;
            }
            r = fd_profile_request(st, (unsigned)id, err, sizeof(err));
            if (r < 0) {
                snprintf(outbuf, outlen, "error: %s\n", err);
                return 0;
            }
            if (r == 0) {
                /* The answer comes from fd_profile_step(). */
                outbuf[0] = '\0';
                return 0;
            }
        }
        show_profile(st, b);
    } else if (!strcmp(w[0], "freq") && nw <= 3) {
        char err[160];
        double center = st->cfg.center_hz, corr = st->cfg.freq_corr_hz;
        char *e1 = NULL, *e2 = NULL;
        bool bad = false;
        int rc;

        if (nw == 3 && !strcmp(w[1], "corr")) {
            corr = strtod(w[2], &e2);
            bad = !*w[2] || *e2;
        } else if (nw >= 2) {
            center = strtod(w[1], &e1);
            bad = !*w[1] || *e1;
            if (nw == 3) {
                corr = strtod(w[2], &e2);
                bad = bad || !*w[2] || *e2;
            }
        }
        if (bad) {
            snprintf(outbuf, outlen, "error: freq [HZ [CORR_HZ]] | freq corr "
                     "HZ\n");
            return 0;
        }
        if (nw >= 2 && (rc = fd_freq_set(st, center, corr, err,
                                          sizeof(err))) != 0) {
            if (rc == FD_BUSY)
                goto busy;
            snprintf(outbuf, outlen, "error: %s\n", err);
            return 0;
        }
        F(freq, center_hz, "%.0f", st->cfg.center_hz);
        F(freq, corr_hz, "%.0f", st->cfg.freq_corr_hz);
        F(freq, lo_hz, "%.0f", fd_lo_hz(&st->cfg));
    } else if (!strcmp(w[0], "hello") && nw <= 2) {
        if (nw == 2) {
            char *end;
            unsigned long ms = strtoul(w[1], &end, 10);

            if (!strcmp(w[1], "default"))
                ms = st->cfg.hello_interval_ms ? st->cfg.hello_interval_ms
                                               : FART_MAC_DEF_HELLO_MS;
            else if (!*w[1] || *end)
                ms = 0;
            if (fart_mac_set_hello_interval(st->mac, (uint32_t)ms) != 0) {
                snprintf(outbuf, outlen, "error: hello MS (%u..%u) or "
                         "default\n", FART_MAC_HELLO_MIN_MS,
                         FART_MAC_HELLO_MAX_MS);
                return 0;
            }
            fd_log(FD_LOG_INFO, "mac: HELLO every %lu ms", ms);
        }
        F(hello, interval_ms, "%u", fart_mac_get_hello_interval(st->mac));
        F(hello, config_ms, "%u",
          st->cfg.hello_interval_ms ? st->cfg.hello_interval_ms
                                      : FART_MAC_DEF_HELLO_MS);
    } else if (!strcmp(w[0], "tx") && nw == 2 &&
               (!strcmp(w[1], "on") || !strcmp(w[1], "off"))) {
        if (!strcmp(w[1], "on") && st->scan_on) {
            snprintf(outbuf, outlen, "error: the receiver scans: scan off "
                     "first\n");
            return 0;
        }
        fd_station_set_tx_enable(st, !strcmp(w[1], "on"));
    } else if (!strcmp(w[0], "spectrum") && nw <= 2) {
        char *end;
        unsigned long since = 0;

        if (nw == 2) {
            since = strtoul(w[1], &end, 10);
            if (!*w[1] || *end) {
                snprintf(outbuf, outlen, "error: spectrum [SINCE]\n");
                return 0;
            }
        }
        st->spec_req_ms = fd_mono_ms();
        /* a client that watches keeps the scan alive */
        if (st->scan_on)
            st->scan_req_ms = st->spec_req_ms;
        fd_spec_arm(&st->spec, true);
        show_spectrum(st, b, (uint32_t)since);
    } else if (!strcmp(w[0], "scan") && nw <= 2) {
        char err[200];
        int rc = 0;

        if (nw == 2 && !strcmp(w[1], "off")) {
            rc = fd_scan_off(st, "scan off", err, sizeof(err));
        } else if (nw == 2) {
            char *end;
            double hz = strtod(w[1], &end);

            if (!*w[1] || *end) {
                snprintf(outbuf, outlen, "error: scan [HZ | off]\n");
                return 0;
            }
            rc = fd_scan_set(st, hz, err, sizeof(err));
        }
        if (rc == FD_BUSY)
            goto busy;
        if (rc != 0) {
            snprintf(outbuf, outlen, "error: %s\n", err);
            return 0;
        }
        show_scan(st, b);
    } else if (!strcmp(w[0], "busy") && nw == 1) {
        show_busy(st, b);
    } else if (!strcmp(w[0], "rx") && nw == 1) {
        show_rx(st, b);
    } else if (!strcmp(w[0], "rx") && nw <= 3 && !strcmp(w[1], "listen")) {
        unsigned long sec = 5;
        char *end;

        if (nw == 3) {
            sec = strtoul(w[2], &end, 10);
            if (!*w[2] || *end || sec < 1 || sec > FD_RX_LISTEN_MAX_S) {
                snprintf(outbuf, outlen, "error: rx listen [S], S from 1 to "
                         "%u\n", FD_RX_LISTEN_MAX_S);
                return 0;
            }
        }
        st->rx_listen_ms = fd_mono_ms() + 1e3 * (double)sec;
        if (fd_rx_wake(st, "listen") != 0) {
            snprintf(outbuf, outlen, "error: the receiver did not wake\n");
            return 0;
        }
        show_rx(st, b);
    } else if (!strcmp(w[0], "rec") && nw <= 3) {
        char err[300];

        if (nw >= 2 && !strcmp(w[1], "start")) {
            struct fd_rec_meta m;

            fd_rec_meta_fill(st, &m);
            if (fd_rec_start(&st->rec, nw == 3 ? w[2] : "", &m, err,
                             sizeof(err)) != 0) {
                snprintf(outbuf, outlen, "error: %s\n", err);
                return 0;
            }
        } else if (nw == 2 && !strcmp(w[1], "stop")) {
            fd_rec_stop(&st->rec);
        } else if (nw != 1) {
            snprintf(outbuf, outlen, "error: rec [start [LABEL] | stop]\n");
            return 0;
        }
        show_rec(st, b);
    } else if (!strcmp(w[0], "traffic") && nw == 2) {
        struct fd_traffic t;
        if (fd_parse_traffic(w[1], &t) < 0) {
            snprintf(outbuf, outlen, "error: expected DST,RATE_PPS,SIZE"
                     "[,COUNT[,echo|udp]] or off\n");
            return 0;
        }
        fd_station_set_traffic(st, &t);
    } else if (!strcmp(w[0], "address") && nw <= 2) {
        char err[160];

        if (nw == 2 && fd_addr_cmd(st, w[1], err, sizeof(err)) != 0) {
            snprintf(outbuf, outlen, "error: %s\n", err);
            return 0;
        }
        show_address(st, b);
    } else if (!strcmp(w[0], "resolve") && nw == 2) {
        show_resolve(st, b, w[1]);
    } else if (!strcmp(w[0], "route") && nw == 1) {
        show_routes(st, b);
    } else if (!strcmp(w[0], "route") &&
               ((nw == 4 && !strcmp(w[1], "add")) ||
                (nw == 3 && !strcmp(w[1], "del")))) {
        uint16_t addr = FART_ADDR_NONE;
        char err[160];

        if (nw == 4 && fd_parse_addr(w[3], &addr) < 0) {
            snprintf(outbuf, outlen, "error: expected a node address\n");
            return 0;
        }
        if (fd_route_set(st, nw == 4, w[2], addr, err, sizeof(err)) != 0) {
            snprintf(outbuf, outlen, "error: %s\n", err);
            return 0;
        }
        show_routes(st, b);
    } else if (!strcmp(w[0], "pool6") && (nw == 2 || nw == 3)) {
        unsigned clen = 64;
        char err[160];

        if (nw == 3 && (sscanf(w[2], "%u", &clen) != 1 || clen > 128)) {
            snprintf(outbuf, outlen, "error: expected a client prefix length\n");
            return 0;
        }
        if (fd_pool6_set(st, strcmp(w[1], "off") ? w[1] : NULL, clen, err,
                         sizeof(err)) != 0) {
            snprintf(outbuf, outlen, "error: %s\n", err);
            return 0;
        }
        show_assoc(st, b);
    } else if (!strcmp(w[0], "ula") && nw == 2) {
        uint8_t ula[16], self[16], lan[16];
        char a[INET6_ADDRSTRLEN], s1[INET6_ADDRSTRLEN], l[INET6_ADDRSTRLEN];

        if (fart_ula_from_callsign(w[1], ula) != 0) {
            snprintf(outbuf, outlen, "error: expected a callsign\n");
            return 0;
        }
        fart_ula_subnet(ula, FART_ULA_SUBNET_SELF, 1, self);
        fart_ula_subnet(ula, FART_ULA_SUBNET_LAN, 0, lan);
        inet_ntop(AF_INET6, ula, a, sizeof(a));
        inet_ntop(AF_INET6, self, s1, sizeof(s1));
        inet_ntop(AF_INET6, lan, l, sizeof(l));
        F(ula, prefix, "%s/%u", a, FART_ULA_LEN);
        F(ula, station, "%s", s1);
        F(ula, lan, "%s/64", l);
    } else if (!strcmp(w[0], "peer") && nw == 3) {
        uint32_t ip;
        uint8_t len4 = 32;
        uint16_t addr;
        uint8_t a6[16];
        char *slash = strchr(w[1], '/');
        unsigned len = 128;

        if (slash)
            *slash++ = '\0';
        if (fd_parse_addr(w[2], &addr) < 0 || addr == FART_ADDR_NONE ||
            addr == FART_ADDR_BROADCAST ||
            (strchr(w[1], ':')
                 ? inet_pton(AF_INET6, w[1], a6) != 1 ||
                   (slash && (sscanf(slash, "%u", &len) != 1 || len > 128)) ||
                   fart_ip6map_set(&st->ip6map, a6, (uint8_t)len, addr, 1) < 0
                 : (slash && (sscanf(slash, "%u", &len) != 1 || len > 32)) ||
                   fd_parse_ipv4(w[1], &ip) < 0 ||
                   (len4 = slash ? (uint8_t)len : 32,
                    fart_ipmap_set_prefix(&st->ipmap, ip, len4, addr, 1, 0)) < 0)) {
            snprintf(outbuf, outlen, "error: expected A.B.C.D[/LEN] ADDR or "
                     "IPV6[/LEN] ADDR (or the map is full)\n");
            return 0;
        }
    } else if (!strcmp(w[0], "log") && nw == 2) {
        int l = fd_log_parse_level(w[1]);
        if (l < 0) {
            snprintf(outbuf, outlen, "error: unknown log level\n");
            return 0;
        }
        fd_log_level = l;
    } else if (!strcmp(w[0], "quit") && nw == 1) {
        st->quit = true;
    } else {
        usage_error(w[0], outbuf, outlen);
    }
    return 0;
busy:
    /* A radio setting while a burst is on air: fd_ctl_step() does it
     * after the burst and answers then. */
    outbuf[0] = '\0';
    return FD_BUSY;
}

/* ------------------------------------------------------------ socket */

int fd_ctl_open(struct fd_station *st)
{
    struct sockaddr_un sa;
    const char *path = st->cfg.control;
    int fd;

    if (!strcmp(path, "none"))
        return 0;
    if (strlen(path) >= sizeof(sa.sun_path)) {
        fd_log(FD_LOG_ERROR, "control socket path too long");
        return -1;
    }
    fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strcpy(sa.sun_path, path);
    unlink(path);
    if (fd < 0 || bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 ||
        listen(fd, 4) < 0) {
        fd_log(FD_LOG_ERROR, "control socket %s: %s", path, strerror(errno));
        if (fd >= 0)
            close(fd);
        return -1;
    }
    st->ctl_fd = fd;
    return 0;
}

void fd_ctl_close(struct fd_station *st)
{
    for (int i = 0; i < FD_CTL_CLIENTS; i++)
        if (st->ctl_client[i] >= 0) {
            close(st->ctl_client[i]);
            st->ctl_client[i] = -1;
        }
    if (st->ctl_fd >= 0) {
        close(st->ctl_fd);
        unlink(st->cfg.control);
        st->ctl_fd = -1;
    }
}

unsigned fd_ctl_pollfds(struct fd_station *st, struct pollfd *pfd)
{
    unsigned n = 0;

    if (st->ctl_fd < 0)
        return 0;
    pfd[n].fd = st->ctl_fd;
    pfd[n].revents = 0;
    pfd[n++].events = POLLIN;
    for (int i = 0; i < FD_CTL_CLIENTS; i++)
        if (st->ctl_client[i] >= 0 && st->ctl_client[i] != st->prof_client &&
            !st->ctl_wait[i].on) {
            pfd[n].fd = st->ctl_client[i];
            pfd[n].revents = 0;
            pfd[n++].events = POLLIN;
        }
    return n;
}

static void ctl_send(int fd, const char *text)
{
    if (send(fd, text, strlen(text), MSG_NOSIGNAL | MSG_DONTWAIT) < 0)
        fd_log(FD_LOG_DEBUG, "control: send: %s", strerror(errno));
}

void fd_ctl_step(struct fd_station *st, bool leaving)
{
    static char reply[65536];

    for (int i = 0; i < FD_CTL_CLIENTS; i++) {
        struct fd_ctl_wait *w = &st->ctl_wait[i];
        char cmd[sizeof(w->cmd)];
        double ms;

        if (!w->on)
            continue;
        if (st->ctl_client[i] < 0) {
            w->on = false;
            continue;
        }
        /* Station time, not wall time: the limit is about the time on
         * air. On the virtual medium of a loaded host the station clock
         * runs slower than the wall clock, and a burst of 0.5 s took
         * more than 1 s of wall time (a failure of the e2e test txbusy). */
        ms = (double)(st->now - w->t0) * 1e3 / st->clk_rate;
        if (leaving || st->quit) {
            ctl_send(st->ctl_client[i], "error: fartd is stopping\n");
            w->on = false;
            continue;
        }
        /* The next burst cannot start before the next block, so the
         * setting is done between two bursts. */
        if (!fd_radio_busy(st)) {
            snprintf(cmd, sizeof(cmd), "%s", w->cmd);
            if (fd_ctl_exec(st, cmd, reply, sizeof(reply)) != FD_BUSY) {
                st->c.ctl_waits++;
                if (ms > st->c.ctl_wait_max_ms)
                    st->c.ctl_wait_max_ms = ms;
                fd_log(FD_LOG_DEBUG, "control: done after the burst, "
                       "%.0f ms later", ms);
                ctl_send(st->ctl_client[i], reply);
                w->on = false;
                continue;
            }
            /* the RF path helper is still in transmit state */
        }
        if (ms > FD_CTL_WAIT_MS) {
            st->c.ctl_wait_fails++;
            fd_log(FD_LOG_WARN, "control: %.40s: transmitting for more "
                   "than %.0f ms, not applied", w->cmd, FD_CTL_WAIT_MS);
            snprintf(reply, sizeof(reply), "error: transmitting for more "
                     "than %.0f ms, not applied\n", FD_CTL_WAIT_MS);
            ctl_send(st->ctl_client[i], reply);
            w->on = false;
        }
    }
}

void fd_ctl_service(struct fd_station *st, const struct pollfd *pfd,
                    unsigned n)
{
    static char reply[65536];
    char cmd[512];

    for (unsigned k = 1; k < n; k++) {
        ssize_t r;
        int slot = -1;

        if (!pfd[k].revents)
            continue;
        for (int i = 0; i < FD_CTL_CLIENTS; i++)
            if (st->ctl_client[i] == pfd[k].fd)
                slot = i;
        if (slot < 0)
            continue;
        r = recv(pfd[k].fd, cmd, sizeof(cmd) - 1, MSG_DONTWAIT);
        if (r < 0 && (errno == EAGAIN || errno == EINTR))
            continue;
        if (r <= 0) {
            close(pfd[k].fd);
            st->ctl_client[slot] = -1;
            continue;
        }
        cmd[r] = '\0';
        /* fd_ctl_exec() cuts the command into words: a copy to ask
         * again after the burst */
        snprintf(st->ctl_wait[slot].cmd, sizeof(st->ctl_wait[slot].cmd),
                 "%s", cmd);
        if (fd_ctl_exec(st, cmd, reply, sizeof(reply)) == FD_BUSY) {
            /* this client sends nothing before its answer */
            st->ctl_wait[slot].on = true;
            st->ctl_wait[slot].t0 = st->now;
            continue;
        }
        if (!reply[0]) {
            /* "profile N": this client gets its answer when the change
             * is done, and sends nothing before it */
            st->prof_client = pfd[k].fd;
            continue;
        }
        ctl_send(pfd[k].fd, reply);
    }
    if (n > 0 && (pfd[0].revents & POLLIN)) {
        int c = accept4(st->ctl_fd, NULL, NULL, SOCK_CLOEXEC);
        if (c >= 0) {
            int slot = -1;
            for (int i = 0; i < FD_CTL_CLIENTS; i++)
                if (st->ctl_client[i] < 0)
                    slot = i;
            if (slot < 0)
                close(c);
            else
                st->ctl_client[slot] = c;
        }
    }
}
