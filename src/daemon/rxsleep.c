/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * RX sleep of fartd ([radio] rx_sleep).
 *
 * A station with the transmitter switch off still received every block:
 * on the LinHT with the link off the I/O thread read a period every
 * 0.5 ms and the station ran the burst detector, the busy detector and
 * the PHY on samples that nobody used. With rx_sleep = yes the receiver
 * sleeps while nothing holds it (fd_rx_holds()): the station stops the
 * stream of the radio (fart_radio_sleep()), the RF path helper switches
 * the receiver off ("mute"), and the station loop waits only for the
 * control socket. The control socket answers as before.
 *
 * A hold wakes the receiver at once: "unmute", the stream starts again
 * with sample index 0 (a new PHY, the station clock goes on), and the
 * busy detector starts again, so its first verdict comes
 * FD_BUSY_START_S after the wake and the MAC keeps the channel busy
 * until the carrier test has one (the listen before talk of a start or
 * a retune). The receiver goes to sleep FD_RX_SLEEP_AFTER_MS after the
 * last hold ended, when no burst of its own is on its way out.
 *
 * While the radio sleeps the station clock follows the monotonic clock
 * of the system, so that the timers of the MAC, the time limit of a stop
 * and the times of the control socket go on.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "log.h"
#include "station.h"

/* Idle TX blocks before a sleep: the end of the last burst has left the
 * playback buffer of a hardware backend (as for a reopen, switch.c). */
#define RX_IDLE_BLOCKS 4u

static const char *const hold_name[] = {
    "tx", "always", "spectrum", "scan", "rec", "iqtap", "listen", "profile",
    "leave",
};

unsigned fd_rx_holds(const struct fd_station *st, double now_ms)
{
    unsigned h = 0;

    if (!strcmp(st->cfg.radio_active, "always"))
        h |= FD_RXH_ALWAYS;
    if (st->tx_enable)
        h |= FD_RXH_TX;
    if (st->spec.armed)
        h |= FD_RXH_SPECTRUM;
    if (st->scan_on)
        h |= FD_RXH_SCAN;
    if (st->rec.man.f)
        h |= FD_RXH_REC;
    if (st->iq_tap)
        h |= FD_RXH_IQTAP;
    if (now_ms < st->rx_listen_ms)
        h |= FD_RXH_LISTEN;
    if (st->prof_want)
        h |= FD_RXH_PROFILE;
    if (st->leave_until)
        h |= FD_RXH_LEAVE;
    return h;
}

const char *fd_rx_hold_names(unsigned holds, char *buf, size_t len)
{
    size_t o = 0;

    if (!len)
        return buf;
    buf[0] = '\0';
    for (unsigned i = 0; i < sizeof(hold_name) / sizeof(hold_name[0]); i++) {
        int n;

        if (!(holds & (1u << i)))
            continue;
        n = snprintf(buf + o, len - o, "%s%s", o ? "+" : "", hold_name[i]);
        if (n < 0 || (size_t)n >= len - o)
            break;
        o += (size_t)n;
    }
    if (!o)
        snprintf(buf, len, "-");
    return buf;
}

double fd_rx_state_s(const struct fd_station *st)
{
    return (fd_mono_ms() - st->rx_since_ms) / 1000.0;
}

/* "mute" or "unmute" to the RF path helper. A helper without the
 * request is asked once. */
static void helper_mute(struct fd_station *st, bool mute)
{
    char reply[128] = "";

    if (!st->radio_ctl || st->rx_mute_unsupported)
        return;
    if (fart_radio_ctl_request(st->radio_ctl, mute ? "mute" : "unmute",
                               reply, sizeof(reply)) == 0) {
        st->rx_mute = mute;
        return;
    }
    if (errno == EIO && strstr(reply, "unknown request")) {
        st->rx_mute_unsupported = true;
        st->rx_mute = -1;
        fd_log(FD_LOG_WARN, "radio control: the helper has no \"mute\" "
               "request (an older helper), the receiver stays on while the "
               "stream sleeps");
        return;
    }
    fd_log(FD_LOG_WARN, "radio control: %s: %s", mute ? "mute" : "unmute",
           reply[0] ? reply : strerror(errno));
}

static void rx_sleep(struct fd_station *st, double now)
{
    if (fart_radio_sleep(st->radio, true) != 0) {
        if (errno == ENOTSUP) {
            st->rx_unsupported = true;
            fd_log(FD_LOG_WARN, "rx_sleep: the %s backend cannot stop its "
                   "stream, the receiver stays on", st->cfg.backend);
        } else if (errno != EINPROGRESS) {
            /* try again after the delay */
            st->rx_free_ms = now;
            fd_log(FD_LOG_WARN, "rx_sleep: the stream did not stop: %s",
                   strerror(errno));
        }
        return;
    }
    st->rx_asleep = true;
    st->rx_clk0 = st->now;
    st->rx_since_ms = now;
    st->rx_sleeps++;
    /* the window of the detector ends here: no verdict while asleep */
    fd_busy_reset(&st->busyd);
    helper_mute(st, true);
    fd_radio_active_step(st);
    fd_log(FD_LOG_INFO, "receiver asleep: nothing needs samples");
}

int fd_rx_wake(struct fd_station *st, const char *why)
{
    double now = fd_mono_ms(), slept;

    if (!st->rx_asleep)
        return 0;
    st->now = st->rx_clk0 +
              (fart_sample_t)((now - st->rx_since_ms) * st->clk_rate / 1e3);
    if (st->rx_mute == 1)
        helper_mute(st, false);
    if (fart_radio_sleep(st->radio, false) != 0) {
        fd_log(FD_LOG_ERROR, "radio: the stream did not start again after "
               "the RX sleep: %s", strerror(errno));
        return -1;
    }
    slept = now - st->rx_since_ms;
    st->rx_asleep = false;
    st->rx_asleep_ms += slept;
    st->rx_since_ms = fd_mono_ms();
    st->rx_free_ms = 0;
    fd_stream_restarted(st, false);
    if (fd_phy_restart(st) != 0) {
        fd_log(FD_LOG_ERROR, "radio: out of memory after the RX sleep");
        return -1;
    }
    fart_fe_energy_reset(st->energy);
    st->prev_blanked = false;
    st->power_db = -150.0f;
    fd_rx_changed(st);
    fd_log(FD_LOG_INFO, "receiver awake (%s) after %.1f s asleep", why,
           slept / 1e3);
    return 0;
}

int fd_rx_step(struct fd_station *st, bool leaving)
{
    double now;
    unsigned h;
    char why[64];

    if (!st->cfg.rx_sleep || st->rx_unsupported)
        return 0;
    now = fd_mono_ms();
    if (st->rx_asleep) {
        st->now = st->rx_clk0 +
                  (fart_sample_t)((now - st->rx_since_ms) * st->clk_rate /
                                  1e3);
        if (leaving)
            return 0;
        h = fd_rx_holds(st, now);
        if (h)
            return fd_rx_wake(st, fd_rx_hold_names(h, why, sizeof(why)));
        fd_radio_active_step(st);
        return 0;
    }
    if (leaving || fd_rx_holds(st, now)) {
        st->rx_free_ms = 0;
        return 0;
    }
    if (st->rx_free_ms <= 0) {
        st->rx_free_ms = now;
        return 0;
    }
    if (now - st->rx_free_ms < FD_RX_SLEEP_AFTER_MS ||
        fd_radio_busy(st) || st->idle_blocks < RX_IDLE_BLOCKS)
        return 0;
    rx_sleep(st, now);
    return 0;
}
