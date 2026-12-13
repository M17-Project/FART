/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * "profile N": a new PHY profile at run time, without a restart of fartd.
 *
 * The MAC state, the neighbour table, the IP adapter (TUN, maps, routes),
 * the control socket and the monitor stay. What changes:
 *
 *   PHY        a new modulator and receiver of the profile (code, HARQ,
 *              streaming, front end as at the start)
 *   radio      only for another sample rate (or other [profile N] radio
 *              keys): fart_radio_reopen() stops the stream, the RF path
 *              helper sets the transceiver to the new rate ("rate HZ"),
 *              and the stream starts again with the new rate and block
 *   MAC        fart_mac_set_phy(): largest MPDU, block, receive latency,
 *              the timing derived again from the airtime of the new PHY
 *              (slots, SIFS, DIFS, ACK and BLOCK_ACK timeouts), then the
 *              parameter set of the profile (fart_mac_set_params(): CW,
 *              retries, fragments, RTS, aggregation, MSDU lifetime) and
 *              its Chase combining for the capability in the HELLO
 *   station    burst buffer, energy detector, carrier sense, TX watchdog,
 *              burst peak; the TX DC pair of each level belongs to the
 *              stream rate (txobs.h), so a new stream takes its own
 *
 * The change waits for a safe point between two blocks: no burst of this
 * station on air or in the playback buffer, and the MAC quiet (no answer
 * awaited or owed, fart_mac_quiet()). The frame that waits for the
 * channel goes back to its queue; the queued MSDUs stay and go out with
 * the new profile (nothing is dropped). The MAC keeps its time base: the
 * station clock (clk_rate in station.h) maps the sample index of the new
 * stream to it.
 *
 * One station alone breaks its link: the PHY of the other profile does
 * not decode its bursts. Both ends must change, at about the same time
 * (the UI of each unit, or a test script, sends "profile N" to both).
 */
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>

#include "log.h"
#include "station.h"

/* Longest wait for a safe point. Under traffic the MAC is quiet between
 * two exchanges (DIFS and the backoff), at the latest after its longest
 * burst and the answer to it. */
#define PROF_WAIT_MS     2000.0
/* Idle TX blocks before a reopen: the end of the last burst has left the
 * playback buffer of a hardware backend (tx_buffer_us + tx_cushion_us,
 * 2.5 ms with the LinHT values, blocks of about 1 ms). */
#define PROF_IDLE_BLOCKS 4u

void fd_profile_stream(const struct fd_station *st,
                       const struct fart_phy_profile *prof,
                       const struct fd_profile_params *pp,
                       struct fart_radio_stream *s)
{
    const struct fd_config *c = &st->cfg;
    bool start = prof->sample_rate == st->clk_rate;

    memset(s, 0, sizeof(*s));
    s->sample_rate = prof->sample_rate;
    s->radio_rate = (pp->set & FD_PP_RADIO_RATE) ? pp->radio_rate :
                    !start ? 0 : c->radio_rate ? c->radio_rate
                                               : prof->sample_rate;
    s->block_len = (pp->set & FD_PP_BLOCK_LEN) ? pp->block_len :
                   start ? c->block_len : 0;
    s->tx_buffer_us = (pp->set & FD_PP_TX_BUFFER) ? pp->tx_buffer_us :
                      c->tx_buffer_us;
}

/* The stream must change: another rate, or [profile N] radio keys that
 * differ from the stream that runs. */
static bool need_reopen(const struct fd_station *st,
                        const struct fd_profile_params *pp,
                        const struct fart_radio_stream *s)
{
    uint32_t rr = st->info.radio_rate ? st->info.radio_rate
                                      : st->info.sample_rate;

    return s->sample_rate != st->info.sample_rate ||
           ((pp->set & FD_PP_RADIO_RATE) && pp->radio_rate != rr) ||
           ((pp->set & FD_PP_BLOCK_LEN) && pp->block_len != st->info.block_len);
}

void fd_ctl_answer(struct fd_station *st, const char *text)
{
    if (st->prof_client < 0)
        return;
    if (send(st->prof_client, text, strlen(text),
             MSG_NOSIGNAL | MSG_DONTWAIT) < 0)
        fd_log(FD_LOG_DEBUG, "control: send: %s", strerror(errno));
    st->prof_client = -1;
}

static void prof_fail(struct fd_station *st, const char *why)
{
    char out[300];

    snprintf(st->prof_err, sizeof(st->prof_err), "%s", why);
    st->c.prof_fails++;
    fd_log(FD_LOG_WARN, "profile %u: not changed: %s", st->prof_want, why);
    snprintf(out, sizeof(out), "error: %s\n", why);
    fd_ctl_answer(st, out);
    st->prof_want = 0;
}

int fd_profile_request(struct fd_station *st, unsigned profile, char *err,
                       size_t errlen)
{
    const struct fart_phy_profile *prof =
        profile ? fart_phy_profile_get(profile) : NULL;

    if (!prof || prof->id != profile) {
        snprintf(err, errlen, "unknown profile %u (1..%u)", profile,
                 fart_phy_profile_count());
        return -1;
    }
    if (st->prof_want) {
        snprintf(err, errlen, "a change to profile %u is in progress",
                 st->prof_want);
        return -1;
    }
    if (st->quit || fd_stop) {
        snprintf(err, errlen, "fartd is stopping");
        return -1;
    }
    if (prof->id == st->phy_info.phy_id)
        return 1;
    st->prof_want = prof->id;
    st->prof_t0_ms = fd_mono_ms();
    st->prof_deadline_ms = st->prof_t0_ms + PROF_WAIT_MS;
    st->prof_err[0] = '\0';
    fd_log(FD_LOG_INFO, "profile %u (%s) requested, sample rate %u S/s "
           "now and %u S/s after the change", prof->id, prof->name,
           st->info.sample_rate, prof->sample_rate);
    return 0;
}

/* The hook of fart_radio_reopen(): the RF path helper sets the
 * transceiver rate. "err TEXT": the helper does not take this rate
 * (EINVAL: the backend tries the next one), or it has no such request
 * (ENOTSUP: an older helper). */
static int rate_hook(void *user, uint32_t rate)
{
    struct fd_station *st = user;
    char req[48], reply[160] = "";
    int e;

    snprintf(req, sizeof(req), "rate %u", rate);
    if (fart_radio_ctl_request(st->radio_ctl, req, reply,
                               sizeof(reply)) == 0) {
        fd_log(FD_LOG_INFO, "radio control: transceiver at %u S/s%s%s",
               rate, reply[0] ? ": " : "", reply);
        return 0;
    }
    e = errno;
    snprintf(st->prof_err, sizeof(st->prof_err), "radio control: rate %u: "
             "%s", rate, reply[0] ? reply : strerror(e));
    fd_log(FD_LOG_DEBUG, "%s", st->prof_err);
    errno = e != EIO ? e : strstr(reply, "unknown") ? ENOTSUP : EINVAL;
    return -1;
}

/* The helper checks the transmit range for the width of the new signal.
 * 0, or -1 with a text in err. */
static int span_set(struct fd_station *st, double span, char *err,
                    size_t errlen)
{
    char req[48], reply[160] = "";

    if (!st->radio_ctl || fabs(span - st->span_hz) < 0.5)
        return 0;
    snprintf(req, sizeof(req), "span %.0f", ceil(span));
    if (fart_radio_ctl_request(st->radio_ctl, req, reply,
                               sizeof(reply)) == 0) {
        st->span_hz = span;
        return 0;
    }
    if (errno == EIO && strstr(reply, "unknown") && span <= st->span_hz)
        return 0;   /* an older helper checked a wider signal at its start */
    if (errno == EIO && strstr(reply, "unknown"))
        snprintf(err, errlen, "the RF path helper cannot check the transmit "
                 "range of the wider signal (%.0f Hz, it has no \"span\" "
                 "request): restart fartd with the profile", span);
    else
        snprintf(err, errlen, "radio control: span %.0f: %s", span,
                 reply[0] ? reply : strerror(errno));
    return -1;
}

void fd_stream_restarted(struct fd_station *st, bool changed)
{
    /* the new stream counts from 0: the station clock goes on */
    fart_radio_get_info(st->radio, &st->info);
    st->clk_base = st->now;
    st->idx_base = 0;
    st->idx_end = 0;
    st->medium0_us = (double)st->info.start_index * 1e6 /
                     st->info.sample_rate -
                     (double)st->now * 1e6 / st->clk_rate;
    st->wd_samples = fart_us_to_samples(st->wd_us, st->info.sample_rate);
    st->tx_run = 0;
    st->idle_blocks = 0;
    if (changed && st->iq_tap) {
        fd_log(FD_LOG_INFO, "iqtap: stopped, the stream changes");
        fd_iqtap_stop(st);
    }
}

/* Returns 0 (changed), -1 (not changed, prof_err has why), -2 (the
 * radio is gone). */
static int do_switch(struct fd_station *st)
{
    const struct fart_phy_profile *prof =
        fart_phy_profile_get(st->prof_want);
    struct fd_profile_params pp;
    struct fart_radio_stream s;
    struct fart_phy_info npi;
    struct fart_mac_params mp;
    struct fart_mac_phy mphy;
    fart_phy_t *np, *old;
    double span, old_span = st->span_hz;
    bool reopen;
    char err[200];

    fd_profile_params_get(&st->cfg, prof->id, &pp);
    fd_profile_stream(st, prof, &pp, &s);
    reopen = need_reopen(st, &pp, &s);
    np = fd_phy_make(st, prof, &pp, err, sizeof(err));
    if (!np) {
        snprintf(st->prof_err, sizeof(st->prof_err), "%s", err);
        return -1;
    }
    np->ops->get_info(np, &npi);
    span = prof->occupied_bw_hz + 2.0 * fabs(st->cfg.low_if_hz);
    if (span_set(st, span, err, sizeof(err)) != 0) {
        np->ops->destroy(np);
        snprintf(st->prof_err, sizeof(st->prof_err), "%s", err);
        return -1;
    }
    if (reopen) {
        st->prof_err[0] = '\0';
        if (fart_radio_reopen(&st->radio, &s,
                              st->radio_ctl ? rate_hook : NULL, st) != 0) {
            int e = errno;

            np->ops->destroy(np);
            if (!st->radio) {
                fd_log(FD_LOG_ERROR, "profile %u: the radio did not start "
                       "again (%s): stop", prof->id, strerror(e));
                return -2;
            }
            if (st->radio_ctl && old_span != st->span_hz) {
                char e2[160];

                span_set(st, old_span, e2, sizeof(e2));
            }
            if (e == ENOTSUP && st->prof_err[0])
                snprintf(err, sizeof(err), "the RF path helper cannot change "
                         "the sample rate (no \"rate\" request): restart "
                         "fartd with the profile");
            else if (e == ENOTSUP)
                snprintf(err, sizeof(err), "the %s backend cannot change "
                         "its sample rate at run time: restart fartd with "
                         "the profile", st->cfg.backend);
            else
                snprintf(err, sizeof(err), "radio stream at %u S/s: %s%s%.120s",
                         s.sample_rate, strerror(e),
                         st->prof_err[0] ? "; " : "", st->prof_err);
            snprintf(st->prof_err, sizeof(st->prof_err), "%s", err);
            return -1;
        }
        st->c.radio_reopens++;
        fd_stream_restarted(st, true);
    }

    /* the PHY of the new profile */
    fd_blog_phy_gone(st);
    old = st->phy;
    st->phy = np;
    st->phy_info = npi;
    old->ops->destroy(old);
    st->pp = pp;
    st->cfg.profile = prof->id;
    fd_fe_sync(st);
    st->hc_on = pp.hc;
    if (st->cfg.tun_backlog < pp.agg_max_frames)
        st->cfg.tun_backlog = pp.agg_max_frames;
    if (fd_phy_buffers(st) != 0) {
        fd_log(FD_LOG_ERROR, "profile %u: out of memory: stop", prof->id);
        return -2;
    }

    /* the MAC: its timing from the new airtime, then the parameters */
    memset(&mphy, 0, sizeof(mphy));
    mphy.max_mpdu = npi.max_frame_len;
    mphy.block_samples = (uint32_t)(((uint64_t)st->info.block_len *
                                     st->clk_rate + st->info.sample_rate / 2) /
                                    st->info.sample_rate);
    mphy.phy_rx_latency_us = pp.phy_rx_latency_us;
    mphy.harq_rx_latency_us = pp.harq_rx_latency_us;
    mphy.harq_rx_combines = pp.harq_rx_combines;
    mphy.harq = pp.harq || st->cfg.harq_ir;
    mphy.phy_profile = prof->id;
    if (fart_mac_set_phy(st->mac, &mphy) != 0)
        fd_log(FD_LOG_ERROR, "profile %u: the MAC refused the PHY (%s); "
               "it keeps its old timing", prof->id, strerror(errno));
    {
        /* the group can be another one: its list and its rate table */
        static struct fart_mac_rate_table tab;
        struct fart_mac_rate_config rc;
        uint8_t list[FART_MAC_RATE_PROFILES];
        unsigned n = fd_rate_config(st, list, &rc, &tab);

        if (fart_mac_set_rate(st->mac, &rc, list, n) != 0)
            fd_log(FD_LOG_ERROR, "profile %u: the MAC refused the rate "
                   "selection (%s)", prof->id, strerror(errno));
    }
    fd_profile_mac_params(&pp, &mp);
    if (fart_mac_set_params(st->mac, &mp) != 0)
        fd_log(FD_LOG_WARN, "profile %u: the MAC refused the fragment size "
               "of the profile; it keeps the old one", prof->id);
    return reopen ? 1 : 0;
}

int fd_profile_step(struct fd_station *st, bool leaving)
{
    const struct fart_phy_profile *prof;
    bool safe;
    int r;
    char out[400];
    double ms;

    if (!st->prof_want)
        return 0;
    if (leaving || st->quit) {
        prof_fail(st, "fartd is stopping");
        return 0;
    }
    prof = fart_phy_profile_get(st->prof_want);
    safe = !st->burst_active && !st->tx_done_pending && !st->tx_done_wait &&
           !st->rx_asleep && fart_mac_quiet(st->mac);
    if (safe && prof->sample_rate != st->info.sample_rate &&
        st->idle_blocks < PROF_IDLE_BLOCKS)
        safe = false;
    if (!safe) {
        if (fd_mono_ms() > st->prof_deadline_ms)
            prof_fail(st, "the station did not get a pause in its traffic: "
                      "try again");
        return 0;
    }
    r = do_switch(st);
    if (r == -2) {
        prof_fail(st, "the radio stopped");
        return -1;
    }
    if (r == -1) {
        char why[sizeof(st->prof_err)];

        snprintf(why, sizeof(why), "%s", st->prof_err);
        prof_fail(st, why);
        return 0;
    }
    ms = fd_mono_ms() - st->prof_t0_ms;
    st->c.prof_changes++;
    fd_log(FD_LOG_INFO, "profile %u (%s): %u S/s, %u samples per block, "
           "radio %u S/s, %s, in %.0f ms", prof->id, prof->name,
           st->info.sample_rate, st->info.block_len,
           st->info.radio_rate ? st->info.radio_rate : st->info.sample_rate,
           r ? "stream reopened" : "same stream", ms);
    fd_ctl_profile_done(st, prof->id, prof->name, r != 0, ms, out,
                        sizeof(out));
    fd_ctl_answer(st, out);
    st->prof_want = 0;
    return 0;
}

int fd_phy_restart(struct fd_station *st)
{
    const struct fart_phy_profile *prof =
        fart_phy_profile_get(st->cfg.profile);
    char err[200];
    fart_phy_t *np = prof ? fd_phy_make(st, prof, &st->pp, err,
                                        sizeof(err)) : NULL;

    if (np) {
        fd_blog_phy_gone(st);
        st->phy->ops->destroy(st->phy);
        st->phy = np;
        st->phy->ops->get_info(st->phy, &st->phy_info);
        fd_fe_sync(st);
    }
    return fd_phy_buffers(st);
}

/* fart_radio_recv() gave EPROTO: the stream has no valid samples (the
 * I2S frame of the transceiver does not line up). A new set-up of the
 * transceiver and a new stream with the same parameters; a burst in
 * progress is lost. 0, or -1 when it fails or comes too often (the
 * station stops, and systemd starts it again). */
int fd_radio_recover(struct fd_station *st)
{
    struct fart_radio_stream s;
    double now = fd_mono_ms();

    if (now - st->recover_t0_ms > 60000.0) {
        st->recover_t0_ms = now;
        st->recover_n = 0;
    }
    if (++st->recover_n > 5) {
        fd_log(FD_LOG_ERROR, "radio: the stream broke more than 5 times in "
               "a minute");
        return -1;
    }
    memset(&s, 0, sizeof(s));
    s.sample_rate = st->info.sample_rate;
    s.radio_rate = st->info.radio_rate;
    s.block_len = st->info.block_len;
    fd_log(FD_LOG_WARN, "radio: the stream carries no valid samples (RX DC "
           "near full scale): the transceiver is set up again");
    if (fart_radio_reopen(&st->radio, &s, st->radio_ctl ? rate_hook : NULL,
                          st) != 0) {
        fd_log(FD_LOG_ERROR, "radio: the stream did not start again: %s",
               strerror(errno));
        return -1;
    }
    st->c.radio_recovers++;
    fd_stream_restarted(st, true);
    if (fd_phy_restart(st) != 0)
        return -1;
    if (st->burst_active || st->tx_done_wait) {
        /* the end of the burst is gone; the MAC waits for its answer */
        st->burst_active = false;
        st->tx_done_wait = 0;
        st->tx_done_pending = true;
        st->tx_end_ms = fd_mono_ms();
    }
    return 0;
}
