/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Link quality of the link peer: GOOD, POOR or BUSY, from measured
 * quantities only. No I/O, so the host tests feed recorded or synthetic
 * status sequences.
 *
 * The problem it solves: on a saturated channel (many small packets, a
 * game at 20 packets/s each way) the probe ping comes late or not at all,
 * and without this the UI took that for a bad link. Each channel access
 * costs the idle time, the backoff, the frame and the ACK, so the packet rate
 * saturates the channel, not the bytes.
 *
 * Quantities over the last FU_LQ_WIN_S (differences of the fartd
 * counters between two polls):
 *
 *   own     = d(mac.airtime_tx_s) / d(status.time_s)
 *             the fraction of the time this station transmits
 *   chan    = d(phy.blocks_cca_busy) / d(phy.blocks)
 *             the fraction of the time the carrier sense is busy (frames
 *             of the others, energy); our own TX blocks never count
 *   use     = own + chan, the airtime use of the channel seen here
 *   acc     = (d(airtime) + d(mac.access_wait_s) + n_own * SIFS
 *              + n_rx * (SIFS + wait)) / d(status.time_s)
 *             the MAC time use, measured: the airtime of both stations
 *             (use), the measured wait of our n_own = d(mac.access_n)
 *             DATA accesses for the channel (idle time, slots,
 *             deferral), and for each of the n_rx accesses of the
 *             stations we answer (one BLOCK_ACK per aggregate, or a
 *             single DATA frame) the wait per access that our own
 *             accesses had (`wait`, the last window with an access of
 *             ours; before the first one timing.access_wait_us of fartd,
 *             the mean wait of its channel access), plus one SIFS per
 *             access for the response gap. For small packets the wait
 *             is most of an access, so acc reaches 1 long before use
 *             does. On an idle channel a frame goes out after the idle
 *             time without a backoff, which the earlier model of
 *             cw_min / 2 slots for every access did not know: it put the
 *             link probes of an idle link of profile 8 at up to 0.23
 *             (measured on two LinHT units)
 *   access  = the measured MAC time per access (the numerator of acc
 *             over n_own + n_rx), for the log
 *   t_acc   = timing.access_wait_us + a small DATA frame + SIFS + ACK +
 *             RX latency (fu_lq_access_ms()), one access under
 *             contention after the model of fartd, for the delay
 *             thresholds
 *   backlog = d(mac.msdu_delay_s) / d(status.time_s), the mean number of
 *             MSDUs in the MAC (Little's law)
 *   queue   = status.queue_len, MSDUs in the MAC now
 *   delay   = d(mac.msdu_delay_s) / d(mac.msdu_delivered), the mean
 *             MAC delay of the acknowledged unicast MSDUs (queue, access,
 *             retries)
 *   retry   = d(mac.tx_retry) / d(mac.tx_data)
 *   rtt     = RTT of the last probe ping, or lost
 *   rtt_exp = the RTT on an idle channel, two accesses with the mean
 *             backoff (fu_lq_rtt_expected_ms())
 *
 * and the SNR of the link peer (its last frame) against the limit of the
 * profile (fu_link_snr_min()).
 *
 * load  = use, acc or backlog at least FU_LQ_LOAD_HI, or the queue at
 *         least FU_LQ_QUEUE_HI
 * delay = the last probe late (above max(3 rtt_exp, rtt_exp + 300 ms)) or
 *         lost, or the MAC delay above max(2 t_acc, 200 ms)
 *
 * Classes, in this order:
 *
 *   POOR  SNR below the limit, or the retry fraction at least
 *         FU_LQ_RETRY_HI (collisions of a saturated channel of two
 *         stations stay far below it), or the last probe late or lost while
 *         there was no load, or load and delay but nothing of ours
 *         acknowledged for FU_LQ_DLV_S
 *   BUSY  SNR at least the limit, load and delay, and our frames are
 *         acknowledged (msdu_delivered grew, or a probe came back, within
 *         FU_LQ_DLV_S)
 *   GOOD  everything else: SNR fine and the delay normal (also under load)
 *
 * The MAC delay is evidence for BUSY only: without load it comes from
 * retries, and the retry fraction says that directly. A probe that was
 * lost under load is no evidence for POOR after the load ended.
 *
 * Hysteresis: each threshold has an enter and a lower exit value, and a
 * new class is shown only after it held FU_LQ_HOLD_S (FU_LQ_HOLD_GOOD_S
 * back to GOOD), so one late ping or a short burst does not flicker.
 *
 * The aiming tone does not use this: it follows the RSSI or SNR of the
 * station (fu_tone_pitch()), never a delay.
 */
#ifndef FU_LINKQ_H
#define FU_LINKQ_H

#include <stdbool.h>

#include "model.h"

enum fu_lq_class { FU_LQ_NONE, FU_LQ_GOOD, FU_LQ_POOR, FU_LQ_BUSY };

/* Why the class (for the log and the tests). */
enum fu_lq_why {
    FU_LQW_NONE,
    FU_LQW_OK,          /* GOOD */
    FU_LQW_OK_LOAD,     /* GOOD, under load, the delay normal */
    FU_LQW_SNR,         /* POOR: SNR below the limit */
    FU_LQW_RETRY,       /* POOR: many retries */
    FU_LQW_LATE,        /* POOR: late or lost probe without load */
    FU_LQW_NO_ACK,      /* POOR: load, but nothing of ours acknowledged */
    FU_LQW_LOAD,        /* BUSY */
};

#define FU_LQ_WIN_S 6.0        /* window of the counter differences */
#define FU_LQ_RING 32          /* snapshots kept (polls at 0.3 to 1 s) */
#define FU_LQ_HOLD_S 3.0       /* a new class holds this long, then shown */
#define FU_LQ_HOLD_GOOD_S 6.0  /* ... back to GOOD */
#define FU_LQ_PROBE_S 25.0     /* the last probe counts this long */
#define FU_LQ_DLV_S 20.0       /* BUSY: our frames acknowledged this recently */
#define FU_LQ_SNR_HYST 2.0     /* as FU_LINK_SNR_HYST */

/* Load: enter at the first value, stay down to the second. */
#define FU_LQ_LOAD_HI 0.50
#define FU_LQ_LOAD_LO 0.35
#define FU_LQ_QUEUE_HI 4
#define FU_LQ_QUEUE_LO 1
/* Delay: a probe is late above max(K * rtt_exp, rtt_exp + ADD). */
#define FU_LQ_RTT_K 3.0
#define FU_LQ_RTT_ADD_MS 300.0
/* MAC delay: high above max(K * t_acc, MIN), exit at half of it. */
#define FU_LQ_DELAY_K 2.0
#define FU_LQ_DELAY_MIN_MS 200.0
/* Retries: POOR above this fraction (at least FU_LQ_RETRY_N frames). */
#define FU_LQ_RETRY_HI 0.5
#define FU_LQ_RETRY_LO 0.3
#define FU_LQ_RETRY_N 4

/* The quantities of one evaluation. NAN = not known. */
struct fu_lq_metrics {
    bool heard;                /* the link peer is in the table */
    double snr_db, snr_min_db;
    double own, chan, use;     /* fractions of the time, 0..1 */
    double acc;                /* MAC time use of the DATA accesses */
    double access_ms;          /* measured MAC time per access */
    double backlog;            /* mean MSDUs in the MAC */
    double queue;
    double delay_ms;           /* mean MAC delay in the window */
    double retry;              /* retry fraction in the window */
    double data;               /* DATA frames sent in the window */
    double rtt_ms;             /* last probe, NAN = none or lost */
    bool probe_lost;           /* the last probe got no echo */
    bool probe_fresh;          /* the last probe is recent */
    bool probe_loaded;         /* there was load when it ended */
    double rtt_exp_ms;         /* RTT on an idle channel */
    double t_acc_ms;           /* one access under contention */
    bool delivered;            /* our frames acknowledged within FU_LQ_DLV_S */
};

struct fu_lq_snap {
    double t;                  /* monotonic seconds of the poll */
    double time_s, air_s;      /* station time, TX airtime */
    double blocks, blocks_busy;
    double tx_data, tx_retry, delivered, delay_s, rx_data;
    double access_n, access_wait_s, rx_agg_mpdu, tx_ba;
};

struct fu_lq {
    enum fu_lq_class shown;          /* the class on the screen */
    enum fu_lq_class raw;            /* the class of the last evaluation */
    enum fu_lq_why why, raw_why;
    double t_shown;            /* when shown changed */
    double t_raw;              /* when raw changed */
    struct fu_lq_snap ring[FU_LQ_RING];
    int n, head;
    double probe_rtt_ms;       /* NAN = lost */
    double t_probe;            /* end of the last probe, -1e9 = none */
    double t_delivered;        /* msdu_delivered grew */
    double rtt_min_ms;         /* the smallest RTT seen (log only) */
    bool probe_loaded;         /* load when the last probe ended */
    double wait_ms;            /* our wait for the medium per access, NAN =
                                * no access of ours yet */
    struct fu_lq_metrics m;    /* of the last evaluation */
};

const char *fu_lq_name(enum fu_lq_class q);       /* "--", GOOD, POOR, BUSY */
const char *fu_lq_why_name(enum fu_lq_why w);
void fu_lq_init(struct fu_lq *q);

/*
 * fu_lq_access_ms(): the time of one access under contention, in ms:
 * the mean wait for the medium that fartd reports, a small DATA frame,
 * SIFS, the ACK and the RX latency (NAN when fartd does not report its
 * timing).
 * fu_lq_rtt_expected_ms(): the RTT of a ping on an idle channel, two such
 * accesses and FU_LQ_RTT_HOST_MS for the hosts, or FU_LQ_RTT_DEFAULT_MS
 * without the timing. A frame that finds the medium idle goes without
 * the wait, so most idle pings are faster; the wait in each direction is
 * the spread that the late threshold must cover.
 */
#define FU_LQ_RTT_HOST_MS 10.0
#define FU_LQ_RTT_DEFAULT_MS 300.0
double fu_lq_access_ms(const struct fu_load *l);
double fu_lq_rtt_expected_ms(const struct fu_load *l);

/* A probe (or a ping of the operator) ended: ok, with its RTT in ms. */
void fu_lq_probe(struct fu_lq *q, bool ok, double rtt_ms, double now);

/*
 * The class from the quantities, without the time hysteresis. prev is
 * the class shown now: it selects the exit thresholds.
 */
enum fu_lq_class fu_lq_classify(const struct fu_lq_metrics *m, enum fu_lq_class prev,
                          enum fu_lq_why *why);

/*
 * After a poll: st the station, peer the row of the link peer (NULL =
 * not heard), snr_min the limit of the profile. Returns true when the
 * shown class changed.
 */
bool fu_lq_update(struct fu_lq *q, const struct fu_station *st,
                  const struct fu_neighbour *peer, double snr_min,
                  double now);

#endif
