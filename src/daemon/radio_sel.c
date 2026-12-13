/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The radio settings of fartd through the owner of the RF path
 * (frequency, levels, attenuators, gains), and the per-neighbour link
 * numbers of the control socket. The backends are in backend.c.
 */
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "backend.h"
#include "log.h"
#include "station.h"

double fd_lo_hz(const struct fd_config *cfg)
{
    /* low IF: the LO is below the channel centre */
    return cfg->center_hz + cfg->freq_corr_hz - cfg->low_if_hz;
}

double fd_ctl_span_hz(const struct fd_config *cfg)
{
    const struct fart_phy_profile *prof =
        fart_phy_profile_get(cfg->profile);
    double bw = prof ? prof->occupied_bw_hz : 0.0;

    return bw + 2.0 * fabs(cfg->low_if_hz);
}

bool fd_radio_busy(const struct fd_station *st)
{
    return st->burst_active || st->tx_done_pending || st->tx_done_wait ||
           fd_txobs_busy(st);
}

/* The error of a request to the RF path helper: FD_BUSY when the helper
 * is still in transmit state, else -1 with its text in err. */
static int ctl_fail(const char *reply, char *err, size_t errlen)
{
    int busy = errno == EBUSY;

    snprintf(err, errlen, "radio control: %s",
             reply[0] ? reply : strerror(errno));
    return busy ? FD_BUSY : -1;
}

bool fd_radio_active(const struct fd_station *st)
{
    return !strcmp(st->cfg.radio_active, "always") || st->tx_enable ||
           st->leave_until;
}

/* One hint to the helper (struct fd_hint): the request "NAME ON WHY"
 * when the state changed. Returns 1 when the helper took a new state. */
static int hint_send(struct fd_station *st, struct fd_hint *h,
                     const char *name, bool on, const char *why,
                     char *reply, size_t cap)
{
    char req[32];
    double now;

    if (!st->radio_ctl || h->unsupported || h->sent == (int)on)
        return 0;
    if (fd_radio_busy(st))
        return 0;
    now = fd_mono_ms();
    if (now < h->retry_ms)
        return 0;
    snprintf(req, sizeof(req), "%s %d%s%s", name, on, why ? " " : "",
             why ? why : "");
    if (fart_radio_ctl_request(st->radio_ctl, req, reply, cap) != 0) {
        if (errno == EIO && strstr(reply, "unknown request")) {
            h->unsupported = true;
            fd_log(FD_LOG_WARN, "radio control: the helper has no \"%s\" "
                   "request, it is not told this state", name);
            return 0;
        }
        h->retry_ms = now + 1000.0;
        fd_log(FD_LOG_WARN, "radio control: %s %d: %s", name, on,
               reply[0] ? reply : strerror(errno));
        return 0;
    }
    h->sent = on;
    return 1;
}

void fd_radio_active_step(struct fd_station *st)
{
    bool on = fd_radio_active(st);
    char reply[128];

    /* with the reason: the helper may treat the transmitter switch and
     * a test session apart (LinHT: the charger choice of the link) */
    if (hint_send(st, &st->active, "active", on, st->cfg.radio_active,
                  reply, sizeof(reply)))
        fd_log(FD_LOG_INFO, "radio %s (%s)%s%s", on ? "in use" : "idle",
               !strcmp(st->cfg.radio_active, "always") ? "active = always" :
               on ? "transmitter on" : "transmitter off",
               reply[0] ? ": " : "", reply);
    on = fart_mac_linked(st->mac);
    if (hint_send(st, &st->link, "link", on, NULL, reply, sizeof(reply)))
        fd_log(FD_LOG_INFO, "radio: %s%s%s", on ? "a partner is associated"
               : "no partner associated", reply[0] ? ": " : "", reply);
}

int fd_ctl_cmd_expand(const struct fd_config *cfg, char *out, size_t len)
{
    size_t o = 0;

    for (const char *p = cfg->ctl_cmd; *p && o + 1 < len; p++) {
        int n;

        if (p[0] == '%' && (p[1] == 'f' || p[1] == 'b')) {
            n = snprintf(out + o, len - o, "%.0f", p[1] == 'f' ?
                         fd_lo_hz(cfg) : ceil(fd_ctl_span_hz(cfg)));
            p++;
        } else {
            n = snprintf(out + o, len - o, "%c", *p);
        }
        if (n < 0 || (size_t)n >= len - o)
            return -1;
        o += (size_t)n;
    }
    out[o] = '\0';
    /* The helper takes PA levels only with this option, and none above
     * the drive limit. */
    if (cfg->pa_allow) {
        int n = snprintf(out + o, len - o, " --pa-allow --pa-max-drive %.1f",
                         cfg->pa_max_drive_db);
        if (n < 0 || (size_t)n >= len - o)
            return -1;
    }
    return 0;
}

/* ------------------------------------------- per-neighbour link numbers */

static struct fd_nbstat *nb_get(struct fd_station *st, uint16_t addr,
                                bool create)
{
    struct fd_nbstat *oldest = NULL;

    for (unsigned i = 0; i < FD_NBSTAT_MAX; i++)
        if (st->nbstat[i].used && st->nbstat[i].addr == addr)
            return &st->nbstat[i];
    if (!create)
        return NULL;
    /* A free entry, or the one not heard for the longest time. */
    for (unsigned i = 0; i < FD_NBSTAT_MAX; i++) {
        struct fd_nbstat *n = &st->nbstat[i];

        if (!n->used) {
            oldest = n;
            break;
        }
        if (!oldest || n->last < oldest->last)
            oldest = n;
    }
    memset(oldest, 0, sizeof(*oldest));
    oldest->used = true;
    oldest->addr = addr;
    oldest->cfo_hz = oldest->rssi_db = oldest->snr_db = NAN;
    return oldest;
}

void fd_nbstat_rx(struct fd_station *st, const struct fd_rxframe *f)
{
    struct fd_nbstat *n;
    uint16_t src;

    /* Common MAC header: source address at offset 6, little-endian. */
    if (!f->meta.crc_ok || f->len < 10)
        return;
    src = (uint16_t)(f->data[6] | f->data[7] << 8);
    if (src == 0 || src == 0xFFFF)
        return;
    n = nb_get(st, src, true);
    n->last = st->now;
    n->rx_frames++;
    n->cfo_hz = f->meta.cfo_hz;
    n->rssi_db = f->meta.rssi_db;
    n->snr_db = f->meta.snr_db;
    if (f->meta.carrier_valid) {
        n->car_i += f->meta.carrier_i;
        n->car_q += f->meta.carrier_q;
        n->car_n++;
    }
}

void fd_nbstat_tx(struct fd_station *st, const uint8_t *mpdu, size_t len)
{
    struct fd_nbstat *n;
    uint16_t dst;

    /* Flag bit 0 of the common header: this MPDU is a retransmission. */
    if (len < 10 || !(mpdu[1] & 0x01))
        return;
    dst = (uint16_t)(mpdu[4] | mpdu[5] << 8);
    n = nb_get(st, dst, false);
    if (n)
        n->tx_retry++;
}

const struct fd_nbstat *fd_nbstat_find(struct fd_station *st, uint16_t addr)
{
    return nb_get(st, addr, false);
}

/* --------------------------------------- TX power levels, attenuators */

/* Front end model of the virtual backend ([radio] sim_frontend): the TX
 * level in dB against sim_tx_ref_dbm, the RX gain as on LinHT (the
 * attenuators and the LNA and PGA below 48 dB and 24 dB). */
static int sim_fe_apply(struct fd_station *st)
{
    const struct fd_txlevel *l;
    double tx_db = 0, rx_db;
    int lna = st->rx_lna_db < 0 ? 48 : st->rx_lna_db;
    int pga = st->rx_pga_db < 0 ? 24 : st->rx_pga_db;

    if (!st->cfg.sim_frontend || !st->radio)
        return -1;
    if (st->ntxlevel) {
        l = &st->txlevel[st->txidx < st->ntxlevel ? st->txidx : 0];
        tx_db = l->dbm - st->cfg.sim_tx_ref_dbm;
    }
    rx_db = -(st->att_db[0] > 0 ? st->att_db[0] : 0) -
            (st->att_db[1] > 0 ? st->att_db[1] : 0) - (48 - lna) - (24 - pga);
    return fart_radio_virtual_set_gain(st->radio, tx_db, rx_db,
                                       (uint32_t)st->cfg.seed * 2654435761u + 1u);
}

int fd_txpower_set(struct fd_station *st, unsigned idx, char *err,
                   size_t errlen)
{
    struct fd_txlevel *l;
    char req[64], reply[96];
    double mix;
    int dac, pa;
    bool readback = false;

    if (idx >= st->ntxlevel) {
        snprintf(err, errlen, "no level %u (0..%u)", idx,
                 st->ntxlevel ? st->ntxlevel - 1 : 0);
        return -1;
    }
    l = &st->txlevel[idx];
    if (!fd_txpower_allowed(l, &st->cfg)) {
        snprintf(err, errlen, "level %s uses the PA: not allowed (%s)",
                 l->name, fd_txpower_refusal(l, &st->cfg));
        return -1;
    }
    if (fd_radio_busy(st)) {
        snprintf(err, errlen, "transmitting");
        return FD_BUSY;
    }
    if (st->radio_ctl) {
        snprintf(req, sizeof(req), "level %d %.1f %d", l->pa ? 1 : 0,
                 l->mixer_db, l->dac_db);
        if (fart_radio_ctl_request(st->radio_ctl, req, reply,
                                   sizeof(reply)) != 0)
            return ctl_fail(reply, err, errlen);
        /* The helper answers with the gains that the transceiver holds
         * now. They must be the gains of the level: the level name on
         * the display then always belongs to the applied setting. */
        if (sscanf(reply, "pa=%d mix=%lf dac=%d", &pa, &mix, &dac) == 3) {
            readback = true;
            if (fabs(mix - l->mixer_db) > 0.05 || dac != l->dac_db ||
                (pa != 0) != l->pa) {
                snprintf(err, errlen, "the radio has PA %d, mixer %.1f dB, "
                         "DAC %d dB after the request for level %s (PA %d, "
                         "%.1f dB, %d dB)", pa, mix, dac, l->name, l->pa,
                         l->mixer_db, l->dac_db);
                return -1;
            }
        }
    }
    st->tx_gain_readback = readback;
    st->tx_mixer_db = l->mixer_db;
    st->tx_dac_db = l->dac_db;
    if (l->estimated) {
        /* The estimate comes from the applied gains. */
        l->dbm = fd_txpower_estimate_dbm(st->tx_mixer_db, st->tx_dac_db,
                                         st->cfg.tx_level,
                                         st->cfg.pa_off_loss_db);
        fd_txlevel_name(l);
    }
    st->txidx = idx;
    if (st->cfg.sim_frontend)
        sim_fe_apply(st);
    fd_log(FD_LOG_INFO, "txpower: level %u %s (%.0f dBm%s, PA %s, mixer "
           "%.1f dB, DAC %d dB)", idx, l->name, l->dbm,
           l->estimated ? " estimated" : l->calibrated ? "" : " nominal",
           l->pa ? "on" : "off", l->mixer_db, l->dac_db);
    return 0;
}

int fd_txpower_next(struct fd_station *st, char *err, size_t errlen)
{
    /* The next level that is allowed; with one level it stays. */
    for (unsigned k = 1; k <= st->ntxlevel; k++) {
        unsigned idx = (st->txidx + k) % st->ntxlevel;

        if (fd_txpower_allowed(&st->txlevel[idx], &st->cfg))
            return fd_txpower_set(st, idx, err, errlen);
    }
    snprintf(err, errlen, "no level is allowed");
    return -1;
}

int fd_atten_set(struct fd_station *st, double a1, double a2, char *err,
                 size_t errlen)
{
    char req[64], reply[96];

    if (a1 < 0 || a1 > 31.5 || a2 < 0 || a2 > 31.5) {
        snprintf(err, errlen, "attenuation: 0..31.5 dB each");
        return -1;
    }
    if (!st->radio_ctl && st->cfg.sim_frontend) {
        st->att_db[0] = a1;
        st->att_db[1] = a2;
        sim_fe_apply(st);
        fd_log(FD_LOG_INFO, "RX attenuators (model): %.1f dB, %.1f dB", a1, a2);
        fd_rx_changed(st);
        return 0;
    }
    if (!st->radio_ctl) {
        snprintf(err, errlen, "this radio has no attenuator control");
        return -1;
    }
    snprintf(req, sizeof(req), "atten %.1f %.1f", a1, a2);
    if (fart_radio_ctl_request(st->radio_ctl, req, reply,
                               sizeof(reply)) != 0)
        return ctl_fail(reply, err, errlen);
    st->att_db[0] = a1;
    st->att_db[1] = a2;
    fd_log(FD_LOG_INFO, "RX attenuators: %.1f dB, %.1f dB", a1, a2);
    fd_rx_changed(st);
    return 0;
}

int fd_rxgain_set(struct fd_station *st, int lna, int pga, char *err,
                  size_t errlen)
{
    char req[64], reply[96];

    if (lna < 0 || lna > 48 || pga < 0 || pga > 30) {
        snprintf(err, errlen, "rxgain: LNA 0..48 dB, PGA 0..30 dB");
        return -1;
    }
    if (!st->radio_ctl && st->cfg.sim_frontend) {
        st->rx_lna_db = lna;
        st->rx_pga_db = pga;
        sim_fe_apply(st);
        fd_log(FD_LOG_INFO, "RX gain (model): LNA %d dB, PGA %d dB", lna, pga);
        fd_rx_changed(st);
        return 0;
    }
    if (!st->radio_ctl) {
        snprintf(err, errlen, "this radio has no gain control");
        return -1;
    }
    snprintf(req, sizeof(req), "rxgain %d %d", lna, pga);
    if (fart_radio_ctl_request(st->radio_ctl, req, reply,
                               sizeof(reply)) != 0)
        return ctl_fail(reply, err, errlen);
    st->rx_lna_db = lna;
    st->rx_pga_db = pga;
    fd_log(FD_LOG_INFO, "RX gain: LNA %d dB, PGA %d dB", lna, pga);
    fd_rx_changed(st);
    return 0;
}

int fd_txpower_init(struct fd_station *st, char *err, size_t errlen)
{
    int n = fd_txpower_parse(st->cfg.txpower_levels, st->cfg.tx_level,
                             st->cfg.pa_off_loss_db, st->txlevel);

    st->att_db[0] = st->att_db[1] = -1.0;
    st->rx_lna_db = st->rx_pga_db = -1;
    if (n < 0) {
        snprintf(err, errlen, "bad level table");
        return -1;
    }
    st->ntxlevel = (unsigned)n;
    if (n > 0 && st->radio_ctl && (strstr(st->cfg.ctl_cmd, "--mix") ||
                                   strstr(st->cfg.ctl_cmd, "--dac")))
        fd_log(FD_LOG_WARN, "ctl_cmd has --mix or --dac: they have no "
               "effect, the level of [txpower] sets the TX gain");
    if (n == 0 && st->radio_ctl) {
        /* No level table: one level made from the gains that the helper
         * has set (its start options), so the display still shows the
         * applied setting. */
        char reply[160];
        const char *p;
        struct fd_txlevel *l = &st->txlevel[0];
        double mix;
        int dac, pa;

        if (fart_radio_ctl_request(st->radio_ctl, "status", reply,
                                   sizeof(reply)) == 0 &&
            (p = strstr(reply, "pa=")) != NULL &&
            sscanf(p, "pa=%d mix=%lf dac=%d", &pa, &mix, &dac) == 3 && !pa) {
            memset(l, 0, sizeof(*l));
            l->estimated = true;
            l->mixer_db = mix;
            l->dac_db = dac;
            l->dbm = fd_txpower_estimate_dbm(mix, dac, st->cfg.tx_level,
                                             st->cfg.pa_off_loss_db);
            fd_txlevel_name(l);
            st->ntxlevel = 1;
            st->txidx = 0;
            st->tx_gain_readback = true;
            st->tx_mixer_db = mix;
            st->tx_dac_db = dac;
            fd_log(FD_LOG_INFO, "txpower: no level table; the radio has "
                   "mixer %.1f dB, DAC %d dB: %s", mix, dac, l->name);
        }
    }
    /* The level of the table is applied at start, whatever the helper
     * set before. */
    if (n > 0 && fd_txpower_set(st, fd_txlevel_start(st), err, errlen) != 0)
        return -1;
    if ((st->radio_ctl || st->cfg.sim_frontend) && st->cfg.att1_db >= 0 &&
        st->cfg.att2_db >= 0 &&
        fd_atten_set(st, st->cfg.att1_db, st->cfg.att2_db, err, errlen) != 0)
        return -1;
    if (st->cfg.sim_frontend && sim_fe_apply(st) != 0) {
        snprintf(err, errlen, "sim_frontend: not a virtual radio");
        return -1;
    }
    return 0;
}

int fd_freq_set(struct fd_station *st, double center_hz, double corr_hz,
                char *err, size_t errlen)
{
    struct fd_config c = st->cfg;
    double lo_old = fd_lo_hz(&st->cfg), lo;
    char req[64], reply[96];

    if (!(center_hz > 0) || !isfinite(corr_hz) || fabs(corr_hz) > 100e3) {
        snprintf(err, errlen, "frequency: centre above 0 Hz, correction "
                 "-100000..100000 Hz");
        return -1;
    }
    c.center_hz = center_hz;
    c.freq_corr_hz = corr_hz;
    lo = fd_lo_hz(&c);
    if (st->scan_on) {
        snprintf(err, errlen, "the receiver scans: scan off first");
        return -1;
    }
    if (fd_radio_busy(st)) {
        snprintf(err, errlen, "transmitting");
        return FD_BUSY;
    }
    if (st->radio_ctl) {
        /* The helper checks the transmit range of the new frequency. */
        snprintf(req, sizeof(req), "freq %.0f", lo);
        if (fart_radio_ctl_request(st->radio_ctl, req, reply,
                                   sizeof(reply)) != 0)
            return ctl_fail(reply, err, errlen);
    } else if (!(fd_backend_flags(st->cfg.backend) & FD_BACKEND_MEDIUM)) {
        snprintf(err, errlen, "this radio has no frequency control");
        return -1;
    }
    st->cfg.center_hz = center_hz;
    st->cfg.freq_corr_hz = corr_hz;
    fd_log(FD_LOG_INFO, "radio: carrier %.0f Hz, correction %+.0f Hz, LO "
           "%.0f Hz", center_hz, corr_hz, lo);
    if (lo != lo_old)
        fd_rx_changed(st);
    return 0;
}

/* The LO for the centre hz: the helper request, or only the store of the
 * virtual radio. 0, FD_BUSY, or -1 with err. */
static int lo_request(struct fd_station *st, double hz, char *err,
                      size_t errlen)
{
    struct fd_config c = st->cfg;
    char req[64], reply[96];

    c.center_hz = hz;
    if (fd_radio_busy(st)) {
        snprintf(err, errlen, "transmitting");
        return FD_BUSY;
    }
    if (st->radio_ctl) {
        snprintf(req, sizeof(req), "freq %.0f", fd_lo_hz(&c));
        if (fart_radio_ctl_request(st->radio_ctl, req, reply,
                                   sizeof(reply)) != 0)
            return ctl_fail(reply, err, errlen);
    } else if (!(fd_backend_flags(st->cfg.backend) & FD_BACKEND_MEDIUM)) {
        snprintf(err, errlen, "this radio has no frequency control");
        return -1;
    }
    return 0;
}

int fd_scan_set(struct fd_station *st, double hz, char *err, size_t errlen)
{
    int rc;

    if (!(hz > 0.0) || !isfinite(hz)) {
        snprintf(err, errlen, "scan: frequency above 0 Hz");
        return -1;
    }
    if (st->tx_enable) {
        snprintf(err, errlen, "the transmitter is on: scan only with tx off");
        return -1;
    }
    if (st->fe_remote) {
        /* the receiver of the front end elsewhere would go on */
        snprintf(err, errlen, "scan needs the front end in fartd (backend "
                 "%s)", st->cfg.backend);
        return -1;
    }
    st->scan_req_ms = fd_mono_ms();
    if (st->scan_on && hz == st->scan_hz)
        return 0;
    if ((rc = lo_request(st, hz, err, errlen)) != 0)
        return rc;
    if (!st->scan_on)
        fd_log(FD_LOG_INFO, "scan: receiver at %.0f Hz, transmitter "
               "inhibited", hz);
    else
        fd_log(FD_LOG_DEBUG, "scan: receiver at %.0f Hz", hz);
    st->scan_on = true;
    st->scan_hz = hz;
    fd_station_tx_gate(st);
    fd_rx_changed(st);
    return 0;
}

int fd_scan_off(struct fd_station *st, const char *why, char *err,
                size_t errlen)
{
    int rc;

    if (!st->scan_on)
        return 0;
    if ((rc = lo_request(st, st->cfg.center_hz, err, errlen)) != 0)
        return rc;
    st->scan_on = false;
    fd_station_tx_gate(st);
    fd_rx_changed(st);
    fd_log(FD_LOG_INFO, "scan: receiver back at %.0f Hz (%s)",
           st->cfg.center_hz, why);
    return 0;
}

void fd_scan_step(struct fd_station *st)
{
    char err[160];

    if (!st->scan_on || fd_mono_ms() - st->scan_req_ms < FD_SCAN_TIMEOUT_MS)
        return;
    /* FD_BUSY cannot happen (no burst during a scan); after an error of
     * the helper the next try is a second later */
    if (fd_scan_off(st, "watchdog", err, sizeof(err)) != 0) {
        fd_log(FD_LOG_WARN, "scan: watchdog: %s", err);
        st->scan_req_ms = fd_mono_ms() - FD_SCAN_TIMEOUT_MS + 1000.0;
    }
}
