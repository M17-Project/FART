/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The radio backend linht-m33 of the LinHT: the receiver front end and the
 * last stage of the transmitter run on the Cortex-M33 (m33/firmware), and
 * fartd gets the records of the front end through the shared region
 * (m33/radio_m33.h). The RF path stays with fart-linht-ctl, the helper of
 * [radio] ctl_cmd, as for linht-hwd, and the keying follows the same
 * rules. A burst leaves tx_cushion_us + tx_key_lead_us after its start
 * index: the time of the station after the block, as for linht-hwd, and
 * the lead of the keyer in place of the playback buffer (tx_buffer_us)
 * of linht-hwd, which the M33 does not need. That is 1.8 ms against the
 * 2.5 ms of linht-hwd with the values of the LinHT. A burst that the
 * station hands over later than that goes one key lead after the
 * hand-over (radio_m33.c). Both are inside turnaround_us of the MAC, so
 * the two backends work together.
 *
 * The networks of the NPU come from the folder of [radio] npu_dir, which
 * the backend writes into the shared region before the run starts.
 *
 * Without the module linht-m33 on SAI1 or without the firmware fartd
 * stops with the reason in the log; it never falls back to linht-hwd.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "backend.h"
#include "ctl_doc.h"
#include "fart/fe_proto.h"
#include "log.h"
#include "m33_shm.h"
#include "radio_m33.h"
#include "station.h"

static fart_radio_t *m33_open(const struct fd_config *cfg, fart_radio_ctl_t *ctl,
                              const struct fart_fe_sink *sink)
{
    const struct fart_phy_profile *prof = fart_phy_profile_get(cfg->profile);
    struct fd_profile_params pp;
    struct fart_fe_settings set;
    struct linht_m33_radio_config mc;
    uint32_t rr, bl, tb;
    char err[256] = "";
    fart_radio_t *r;

    if (!prof || !sink) {
        fd_log(FD_LOG_ERROR, "unknown PHY profile %u", cfg->profile);
        errno = EINVAL;
        return NULL;
    }
    fd_radio_stream_start(cfg, &rr, &bl, &tb);
    fd_profile_params_get(cfg, prof->id, &pp);
    fd_fe_settings(cfg, prof, &pp, false, &set);
    set.sample_rate = prof->sample_rate;
    set.block_len = bl ? bl : 64;
    memset(&mc, 0, sizeof(mc));
    mc.radio_rate = rr ? rr : prof->sample_rate;
    mc.settings = &set;
    mc.dc_corner_hz = (float)cfg->dc_corner_hz;
    mc.rx_conj = cfg->rx_conj;
    mc.tx_conj = cfg->tx_conj;
    mc.tx_level = (float)cfg->tx_level;
    mc.tx_delay_us = (cfg->tx_cushion_us ? cfg->tx_cushion_us : 1000u) +
                     (cfg->tx_key_lead_us ? cfg->tx_key_lead_us : 800u);
    mc.tx_key_lead_us = cfg->tx_key_lead_us;
    mc.tx_tail_us = cfg->tx_tail_us;
    mc.rx_guard_us = cfg->rx_guard_us;
    /* second line behind the TX watchdog of the station, as for alsa */
    mc.tx_max_ms = (cfg->tx_watchdog_ms ? cfg->tx_watchdog_ms :
                    (cfg->max_burst_ms ? cfg->max_burst_ms : 1000u) * 11u / 10u) + 300u;
    mc.rt_prio = (int)cfg->rt_prio;
    mc.npu_dir = cfg->npu_dir;
    mc.ctl = ctl;
    mc.sink = *sink;
    if (!ctl)
        fd_log(FD_LOG_WARN, "radio: no ctl_cmd, the transmitter is never keyed");
    r = linht_m33_radio_open(&mc, err, sizeof(err));
    if (!r) {
        int e = errno;

        fd_log(FD_LOG_ERROR, "linht-m33 radio: %s", err[0] ? err : strerror(e));
        errno = e;
        return NULL;
    }
    struct linht_m33_radio_stats st;
    if (linht_m33_radio_get_stats(r, &st) == 0) {
        fd_log(FD_LOG_INFO, "linht-m33 radio: %s", st.firmware);
        if (st.npu_nets < 0)
            fd_log(FD_LOG_WARN, "linht-m33 radio: no NPU networks: %s", st.npu_err);
        else if (st.npu_nets > 0)
            fd_log(FD_LOG_INFO, "linht-m33 radio: %d NPU networks from %s", st.npu_nets,
                   cfg->npu_dir);
    }
    return r;
}

static void m33_show(fart_radio_t *r, struct obuf *b)
{
    struct linht_m33_radio_stats s;

    if (linht_m33_radio_get_stats(r, &s) != 0)
        return;
    FD_RADIO_F(b, fe_blocks, "%llu", (unsigned long long)s.blocks);
    FD_RADIO_F(b, fe_events, "%llu", (unsigned long long)s.events);
    FD_RADIO_F(b, fe_event_bytes, "%llu", (unsigned long long)s.event_bytes);
    FD_RADIO_F(b, fe_rows, "%llu", (unsigned long long)s.rows);
    FD_RADIO_F(b, fe_sample_blocks, "%llu", (unsigned long long)s.sample_blocks);
    FD_RADIO_F(b, fe_tx_bursts, "%llu", (unsigned long long)s.tx_bursts);
    FD_RADIO_F(b, fe_tx_done, "%llu", (unsigned long long)s.tx_done);
    FD_RADIO_F(b, fe_tx_cut, "%llu", (unsigned long long)s.tx_cut);
    FD_RADIO_F(b, fe_tx_late, "%llu", (unsigned long long)s.tx_late);
    FD_RADIO_F(b, fe_tx_late_max, "%llu", (unsigned long long)s.tx_late_max);
    FD_RADIO_F(b, fe_tx_late_a55, "%llu", (unsigned long long)s.tx_late_a55);
    FD_RADIO_F(b, fe_tx_late_a55_max, "%llu", (unsigned long long)s.tx_late_a55_max);
    FD_RADIO_F(b, fe_tx_head_lost, "%llu", (unsigned long long)s.tx_head_lost);
    FD_RADIO_F(b, fe_tx_handover_us, "%llu", (unsigned long long)s.handover_us);
    FD_RADIO_F(b, fe_tx_handover_max_us, "%llu", (unsigned long long)s.handover_max_us);
    FD_RADIO_F(b, fe_doorbells, "%llu", (unsigned long long)s.doorbells);
    FD_RADIO_F(b, fe_lag_blocks, "%llu", (unsigned long long)s.lag_blocks);
    FD_RADIO_F(b, fe_busy_pm, "%llu", (unsigned long long)s.busy_pm);
    FD_RADIO_F(b, fe_wait_max_us, "%llu", (unsigned long long)s.wait_max_us);
    FD_RADIO_F(b, fe_block_age_us, "%llu", (unsigned long long)s.block_age_us);
    FD_RADIO_F(b, fe_block_age_max_us, "%llu", (unsigned long long)s.block_age_max_us);
    FD_RADIO_F(b, ctl_tx_us, "%llu", (unsigned long long)s.ctl_tx_us);
    FD_RADIO_F(b, ctl_tx_max_us, "%llu", (unsigned long long)s.ctl_tx_max_us);
    FD_RADIO_F(b, ctl_rx_us, "%llu", (unsigned long long)s.ctl_rx_us);
    FD_RADIO_F(b, ctl_rx_max_us, "%llu", (unsigned long long)s.ctl_rx_max_us);
    FD_RADIO_F(b, key_us, "%llu", (unsigned long long)s.key_us);
    FD_RADIO_F(b, key_max_us, "%llu", (unsigned long long)s.key_max_us);
    FD_RADIO_F(b, unkey_us, "%llu", (unsigned long long)s.unkey_us);
    FD_RADIO_F(b, unkey_max_us, "%llu", (unsigned long long)s.unkey_max_us);
    FD_RADIO_F(b, blank_us, "%llu", (unsigned long long)s.blank_us);
    FD_RADIO_F(b, blank_max_us, "%llu", (unsigned long long)s.blank_max_us);
}

/* The run of the M33 (status.backend_state) */
static const char *m33_state(fart_radio_t *r, char *buf, size_t len)
{
    static const char *const state[] = { "idle", "live", "replay", "done" };
    static const char *const err[] = { "ok", "config", "clock", "memory", "fe", "sai",
                                       "overrun", "events", "dma", "record" };
    struct linht_m33_radio_stats s;

    if (linht_m33_radio_get_stats(r, &s) != 0)
        return "-";
    if (s.state < sizeof(state) / sizeof(state[0]))
        snprintf(buf, len, "%s", state[s.state]);
    else if (s.state == LINHT_M33_ERROR && s.err < sizeof(err) / sizeof(err[0]))
        snprintf(buf, len, "error:%s", err[s.err]);
    else
        snprintf(buf, len, "state%u:err%u", s.state, s.err);
    return buf;
}

/* Bursts that the M33 cut short and bursts whose first frame the eDMA had
 * read before the M33 wrote it; a lost receive block shows as a gap of
 * the sample index. A burst that the M33 started later than fartd asked
 * (tx_late) is whole, so it is no fault: in a cable measurement that
 * was 773 of 1877 bursts, by at most 336 samples of the radio. */
static unsigned m33_faults(fart_radio_t *r, struct fd_fault *f, unsigned max)
{
    struct linht_m33_radio_stats s;

    if (max < 2 || linht_m33_radio_get_stats(r, &s) != 0)
        return 0;
    f[0] = (struct fd_fault){ "txcut", s.tx_cut };
    f[1] = (struct fd_fault){ "txhead", s.tx_head_lost };
    return 2;
}

const struct fd_backend fd_backend_linht_m33 = {
    .name = "linht-m33",
    .flags = FD_BACKEND_SPLIT,
    .ctl_open = fd_ctl_helper_open,
    .open = m33_open,
    .show = m33_show,
    .state = m33_state,
    .faults = m33_faults,
    /* the M33 may start a burst later than fartd asked (a record read
     * late, the burst before still on air): the start of the tx line */
    .tx_moved = linht_m33_radio_tx_moved,
};
