/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Link quality of the link peer: GOOD, POOR, BUSY. See linkq.h. */
#include "linkq.h"

#include <math.h>
#include <string.h>

const char *fu_lq_name(enum fu_lq_class q)
{
    switch (q) {
    case FU_LQ_GOOD: return "GOOD";
    case FU_LQ_POOR: return "POOR";
    case FU_LQ_BUSY: return "BUSY";
    default: return "--";
    }
}

const char *fu_lq_why_name(enum fu_lq_why w)
{
    switch (w) {
    case FU_LQW_OK: return "ok";
    case FU_LQW_OK_LOAD: return "ok_load";
    case FU_LQW_SNR: return "snr";
    case FU_LQW_RETRY: return "retry";
    case FU_LQW_LATE: return "late";
    case FU_LQW_NO_ACK: return "no_ack";
    case FU_LQW_LOAD: return "load";
    default: return "none";
    }
}

void fu_lq_init(struct fu_lq *q)
{
    memset(q, 0, sizeof(*q));
    q->probe_rtt_ms = NAN;
    q->t_probe = -1e9;
    q->t_delivered = -1e9;
    q->t_shown = q->t_raw = -1e9;
    q->rtt_min_ms = NAN;
    q->wait_ms = NAN;
    q->m.snr_db = q->m.snr_min_db = NAN;
    q->m.own = q->m.chan = q->m.use = q->m.queue = NAN;
    q->m.acc = q->m.access_ms = q->m.backlog = NAN;
    q->m.delay_ms = q->m.retry = q->m.rtt_ms = NAN;
    q->m.rtt_exp_ms = q->m.t_acc_ms = NAN;
}

double fu_lq_access_ms(const struct fu_load *l)
{
    double us = l->access_wait_us + l->data_air_ping_us + l->sifs_us +
                l->ack_air_us + l->rx_latency_us;

    return isfinite(us) ? us / 1e3 : NAN;
}

double fu_lq_rtt_expected_ms(const struct fu_load *l)
{
    double t = fu_lq_access_ms(l);

    return isfinite(t) ? 2.0 * t + FU_LQ_RTT_HOST_MS : FU_LQ_RTT_DEFAULT_MS;
}

void fu_lq_probe(struct fu_lq *q, bool ok, double rtt_ms, double now)
{
    q->t_probe = now;
    /* the load of the last evaluation, with the exit thresholds */
    q->probe_loaded = q->raw == FU_LQ_BUSY || q->m.use >= FU_LQ_LOAD_LO ||
                      q->m.acc >= FU_LQ_LOAD_LO ||
                      q->m.backlog >= FU_LQ_LOAD_LO ||
                      q->m.queue >= FU_LQ_QUEUE_LO + 1;
    q->probe_rtt_ms = ok && isfinite(rtt_ms) ? rtt_ms : NAN;
    if (ok) {
        /* the peer acknowledged our request and answered */
        q->t_delivered = now;
        if (isfinite(rtt_ms) && !(q->rtt_min_ms <= rtt_ms))
            q->rtt_min_ms = rtt_ms;
    }
}

enum fu_lq_class fu_lq_classify(const struct fu_lq_metrics *m, enum fu_lq_class prev,
                          enum fu_lq_why *why)
{
    bool up = prev == FU_LQ_GOOD || prev == FU_LQ_BUSY;
    bool busy = prev == FU_LQ_BUSY;
    bool bad = prev == FU_LQ_BUSY || prev == FU_LQ_POOR;
    bool snr_ok, load, late, slow, retry_hi;
    double rtt_late, thr, lim;
    enum fu_lq_why w;
    enum fu_lq_class c;

    if (!m->heard) {
        c = FU_LQ_NONE;
        w = FU_LQW_NONE;
        goto out;
    }
    snr_ok = m->snr_db >= m->snr_min_db - (up ? FU_LQ_SNR_HYST : 0);
    /* load (NAN compares false: unknown is no load) */
    lim = busy ? FU_LQ_LOAD_LO : FU_LQ_LOAD_HI;
    load = m->use >= lim || m->acc >= lim || m->backlog >= lim ||
           m->queue >= (busy ? FU_LQ_QUEUE_LO + 1 : FU_LQ_QUEUE_HI);
    /* delay: the last probe late or lost, or the MAC delay high */
    rtt_late = fmax(FU_LQ_RTT_K * m->rtt_exp_ms,
                    m->rtt_exp_ms + FU_LQ_RTT_ADD_MS);
    late = m->probe_fresh && (m->probe_lost || m->rtt_ms > rtt_late);
    thr = fmax(FU_LQ_DELAY_K * m->t_acc_ms, FU_LQ_DELAY_MIN_MS);
    if (bad)
        thr *= 0.5;
    slow = m->delay_ms >= thr;
    retry_hi = m->data >= FU_LQ_RETRY_N &&
               m->retry >= (prev == FU_LQ_POOR ? FU_LQ_RETRY_LO
                                               : FU_LQ_RETRY_HI);

    if (!snr_ok) {
        c = FU_LQ_POOR;
        w = FU_LQW_SNR;
    } else if (retry_hi) {
        c = FU_LQ_POOR;
        w = FU_LQW_RETRY;
    } else if (load && (late || slow)) {
        c = m->delivered ? FU_LQ_BUSY : FU_LQ_POOR;
        w = m->delivered ? FU_LQW_LOAD : FU_LQW_NO_ACK;
    } else if (late && !m->probe_loaded) {
        c = FU_LQ_POOR;
        w = FU_LQW_LATE;
    } else {
        c = FU_LQ_GOOD;
        w = load ? FU_LQW_OK_LOAD : FU_LQW_OK;
    }
out:
    if (why)
        *why = w;
    return c;
}

/* The oldest snapshot inside the window, at least 0.5 s before the
 * newest one; NULL while there is none. */
static const struct fu_lq_snap *window_start(const struct fu_lq *q,
                                             const struct fu_lq_snap *last)
{
    const struct fu_lq_snap *best = NULL;

    for (int i = 1; i < q->n; i++) {
        const struct fu_lq_snap *s =
            &q->ring[(q->head - 1 - i + FU_LQ_RING) % FU_LQ_RING];

        if (last->t - s->t > FU_LQ_WIN_S)
            break;
        if (last->t - s->t >= 0.5)
            best = s;
    }
    return best;
}

static double ratio(double num, double den)
{
    return isfinite(num) && isfinite(den) && den > 0 ? num / den : NAN;
}

/* acc and access_ms of the window a..b (linkq.h). */
static void access_time(struct fu_lq *q, const struct fu_lq_snap *a,
                        const struct fu_lq_snap *b, const struct fu_load *l,
                        double dt)
{
    struct fu_lq_metrics *m = &q->m;
    double n_own = b->access_n - a->access_n;
    double wait_s = b->access_wait_s - a->access_wait_s;
    double n_rx = (b->rx_data - a->rx_data) - (b->rx_agg_mpdu - a->rx_agg_mpdu) +
                  (b->tx_ba - a->tx_ba);
    double w_ms, t_s;

    if (n_own >= 1 && wait_s >= 0)
        q->wait_ms = 1e3 * wait_s / n_own;
    w_ms = isfinite(q->wait_ms) ? q->wait_ms : l->access_wait_us / 1e3;
    if (n_rx < 0)
        n_rx = 0;
    t_s = (isfinite(m->use) ? m->use * dt : 0) + wait_s + n_own * l->sifs_us / 1e6 +
          n_rx * (l->sifs_us / 1e6 + w_ms / 1e3);
    m->acc = ratio(t_s, dt);
    m->access_ms = 1e3 * ratio(t_s, n_own + n_rx);
}

bool fu_lq_update(struct fu_lq *q, const struct fu_station *st,
                  const struct fu_neighbour *peer, double snr_min,
                  double now)
{
    struct fu_lq_snap s = {
        .t = now, .time_s = st->time_s, .air_s = st->mac.airtime_tx_s,
        .blocks = st->load.blocks, .blocks_busy = st->load.blocks_busy,
        .tx_data = (double)st->mac.tx_data,
        .tx_retry = (double)st->mac.tx_retry,
        .delivered = (double)st->mac.msdu_delivered,
        .delay_s = st->load.msdu_delay_s,
        .rx_data = (double)st->mac.rx_data,
        .access_n = (double)st->mac.access_n,
        .access_wait_s = st->mac.access_wait_s,
        .rx_agg_mpdu = (double)st->mac.rx_agg_mpdu,
        .tx_ba = (double)st->mac.tx_ba,
    };
    struct fu_lq_metrics *m = &q->m;
    const struct fu_lq_snap *a, *b;
    enum fu_lq_class old = q->shown, raw;
    enum fu_lq_why why;

    if (q->n > 0) {
        const struct fu_lq_snap *p =
            &q->ring[(q->head - 1 + FU_LQ_RING) % FU_LQ_RING];

        /* fartd started again: its counters begin at 0 */
        if (s.time_s < p->time_s || s.delivered < p->delivered ||
            s.tx_data < p->tx_data || s.rx_data < p->rx_data) {
            q->n = 0;
            q->wait_ms = NAN;
        }
        else if (s.delivered > p->delivered)
            q->t_delivered = now;
    }
    q->ring[q->head] = s;
    q->head = (q->head + 1) % FU_LQ_RING;
    if (q->n < FU_LQ_RING)
        q->n++;
    b = &q->ring[(q->head - 1 + FU_LQ_RING) % FU_LQ_RING];
    a = window_start(q, b);

    m->heard = peer != NULL;
    m->snr_db = peer ? peer->snr_db : NAN;
    m->snr_min_db = snr_min;
    m->queue = (double)st->queue_len;
    m->t_acc_ms = fu_lq_access_ms(&st->load);
    m->rtt_exp_ms = fu_lq_rtt_expected_ms(&st->load);
    m->probe_fresh = now - q->t_probe <= FU_LQ_PROBE_S;
    m->probe_lost = m->probe_fresh && isnan(q->probe_rtt_ms);
    m->probe_loaded = q->probe_loaded;
    m->rtt_ms = m->probe_fresh ? q->probe_rtt_ms : NAN;
    m->delivered = now - q->t_delivered <= FU_LQ_DLV_S;
    if (a) {
        double dt = b->time_s - a->time_s;

        m->own = ratio(b->air_s - a->air_s, dt);
        m->chan = ratio(b->blocks_busy - a->blocks_busy, b->blocks - a->blocks);
        m->use = isfinite(m->chan) ? m->own + m->chan : m->own;
        m->data = b->tx_data - a->tx_data;
        m->retry = ratio(b->tx_retry - a->tx_retry, m->data);
        m->delay_ms = 1e3 * ratio(b->delay_s - a->delay_s,
                                  b->delivered - a->delivered);
        access_time(q, a, b, &st->load, dt);
        m->backlog = ratio(b->delay_s - a->delay_s, dt);
    } else {
        m->own = m->chan = m->use = m->retry = m->delay_ms = NAN;
        m->acc = m->access_ms = m->backlog = NAN;
        m->data = 0;
    }

    raw = fu_lq_classify(m, q->shown, &why);
    if (raw != q->raw) {
        q->raw = raw;
        q->t_raw = now;
    }
    q->raw_why = why;
    if (raw == FU_LQ_NONE || q->shown == FU_LQ_NONE) {
        /* not heard: at once; heard again: start from the measurement */
        q->shown = raw;
    } else if (raw != q->shown &&
               now - q->t_raw >= (raw == FU_LQ_GOOD ? FU_LQ_HOLD_GOOD_S
                                                    : FU_LQ_HOLD_S)) {
        q->shown = raw;
    }
    if (q->shown == raw)
        q->why = why;
    if (q->shown != old)
        q->t_shown = now;
    return q->shown != old;
}
