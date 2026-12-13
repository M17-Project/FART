/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The radio backend alsa: the PCM devices of an I/Q transceiver in full
 * duplex (fart/radio.h), with the helper of [radio] ctl_cmd as the owner
 * of the RF path.
 */
#include <errno.h>
#include <string.h>

#include "backend.h"
#include "ctl_doc.h"
#include "log.h"
#include "station.h"

static fart_radio_t *alsa_open(const struct fd_config *cfg,
                               fart_radio_ctl_t *ctl,
                               const struct fart_fe_sink *sink)
{
    const struct fart_phy_profile *prof =
        fart_phy_profile_get(cfg->profile);
    struct fart_radio_alsa_config ac;
    uint32_t rr, bl, tb;
    fart_radio_t *r;

    (void)sink;

    if (!prof) {
        fd_log(FD_LOG_ERROR, "unknown PHY profile %u", cfg->profile);
        errno = EINVAL;
        return NULL;
    }
    memset(&ac, 0, sizeof(ac));
    ac.rx_device = cfg->rx_device[0] ? cfg->rx_device : NULL;
    ac.tx_device = cfg->tx_device[0] ? cfg->tx_device : NULL;
    fd_radio_stream_start(cfg, &rr, &bl, &tb);
    ac.radio_rate = rr ? rr : prof->sample_rate;
    ac.sample_rate = prof->sample_rate;
    ac.block_len = bl;
    ac.tx_buffer_us = tb;
    ac.tx_cushion_us = cfg->tx_cushion_us;
    ac.tx_key_lead_us = cfg->tx_key_lead_us;
    ac.tx_tail_us = cfg->tx_tail_us;
    ac.rx_guard_us = cfg->rx_guard_us;
    ac.tx_level = (float)cfg->tx_level;
    ac.dc_corner_hz = (float)cfg->dc_corner_hz;
    ac.rx_conj = cfg->rx_conj;
    ac.tx_conj = cfg->tx_conj;
    ac.rt_prio = (int)cfg->rt_prio;
    /* Second line behind the TX watchdog of the station. */
    ac.tx_max_ms = (cfg->tx_watchdog_ms ? cfg->tx_watchdog_ms :
                    (cfg->max_burst_ms ? cfg->max_burst_ms : 1000u) *
                    11u / 10u) + 300u;
    ac.ctl = ctl;
    if (!ctl) {
        /* Nobody switches the RF path: receive only. */
        ac.tx_inhibit = true;
        fd_log(FD_LOG_WARN, "radio: no ctl_cmd, the transmitter is never "
               "keyed");
    }
    r = fart_radio_alsa_open(&ac);
    if (!r) {
        int err = errno;

        fd_log(FD_LOG_ERROR, "alsa radio: %s%s", strerror(err),
               err == EBUSY ? " (another program has the PCM devices; on "
               "LinHT: stop linht-zmq-proxy)" :
               err == ETIMEDOUT ? " (no samples: is the transceiver set "
               "up?)" : "");
        errno = err;
    }
    return r;
}

static void alsa_show(fart_radio_t *r, struct obuf *b)
{
    struct fart_radio_alsa_stats a;

    if (fart_radio_alsa_get_stats(r, &a) != 0)
        return;
#define R(f) FD_RADIO_F(b, f, "%llu", (unsigned long long)a.f)
    R(periods); R(rx_samples); R(blocks); R(blocks_blanked);
    R(overruns); R(xruns); R(tx_bursts); R(tx_samples); R(tx_late);
    R(tx_dropped); R(tx_wd_trips); R(rt); R(period_frames);
    R(tx_buffer_frames);
    R(ctl_tx_us); R(ctl_tx_max_us); R(ctl_rx_us); R(ctl_rx_max_us);
    R(key_us); R(key_max_us); R(unkey_us); R(unkey_max_us);
    R(blank_us); R(blank_max_us); R(station_us); R(station_max_us);
    R(station_first_us); R(station_first_max_us); R(tx_late_pos);
    R(loop_max_us); R(tx_fill_min); R(tx_fill_max);
    R(rx_backlog_max); R(stream_retries); R(stream_broken);
#undef R
    FD_RADIO_F(b, measured_rate, "%.1f", a.measured_rate);
    FD_RADIO_F(b, dc_i, "%.6f", a.dc_i);
    FD_RADIO_F(b, dc_q, "%.6f", a.dc_q);
}

/* Blocks lost because the station was slow, ALSA overruns and underruns,
 * periods of a burst without samples, dropped TX blocks. */
static unsigned alsa_faults(fart_radio_t *r, struct fd_fault *f, unsigned max)
{
    struct fart_radio_alsa_stats a;

    if (max < 4 || fart_radio_alsa_get_stats(r, &a) != 0)
        return 0;
    f[0] = (struct fd_fault){ "overrun", a.overruns };
    f[1] = (struct fd_fault){ "xrun", a.xruns };
    f[2] = (struct fd_fault){ "txlate", a.tx_late };
    f[3] = (struct fd_fault){ "txdrop", a.tx_dropped };
    return 4;
}

const struct fd_backend fd_backend_alsa = {
    .name = "alsa",
    .flags = FD_BACKEND_RECOVER,
    .ctl_open = fd_ctl_helper_open,
    .open = alsa_open,
    .show = alsa_show,
    .faults = alsa_faults,
};
