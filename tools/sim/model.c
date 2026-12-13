/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Analytic saturation model of the FART MAC.
 *
 * It is the fixed point of Bianchi (2000), written in the renewal form
 * so that a finite retry limit and a bounded contention window fit in:
 *
 *   tau = E[attempts per MSDU] / (E[attempts] + E[backoff slots])
 *       = sum_{i=0..R} p^i / sum_{i=0..R} p^i (1 + CW_i / 2)
 *   p   = 1 - (1 - tau)^(n-1)
 *
 * with CW_i = min(2^i (cw_min + 1), cw_max + 1) - 1 and R = retry limit.
 * The slot, the time of a good exchange Ts and the time of a collision
 * Tc come from the FART timing, on the block grid:
 *
 *   basic:   Ts = ceil(resp(A_data) + A_ack) + DIFS
 *            Tc = ceil(A_data + EIFS)
 *   RTS/CTS: Ts = ceil(resp(resp(resp(A_rts) + A_cts) + A_data) + A_ack)
 *                 + DIFS
 *            Tc = ceil(A_rts + EIFS)
 *
 * ceil() rounds up to the next block boundary, because a response
 * starts at a tick. resp(x) is the start of the response to a frame
 * that ends at x: the first tick after SIFS, but not before the PHY of
 * the receiver has handed the frame over (T_rx):
 *
 *   resp(x) = max(ceil(x + SIFS), ceil(x) + T_rx)
 *
 * On the virtual medium (SIFS = 0, T_rx = 0) it is ceil(x). The model holds for stations that all hear each
 * other and that send MSDUs of one length without fragmentation.
 *
 * Aggregation (N MPDUs per access, block acknowledgement): each MPDU
 * starts at a tick, so the aggregate takes
 *
 *   A_agg = (N - 1) ceil(A_data) + A_data
 *
 * and the formulas above hold with A_agg in place of A_data and the
 * BLOCK_ACK in place of the ACK. N is the frame limit, or less if the
 * airtime limit ends the aggregate earlier. A collision costs the whole
 * aggregate, Tc = ceil(A_agg + EIFS), and the access after it starts
 * with a BLOCK_ACK_REQ / BLOCK_ACK exchange:
 *
 *   T_bar = resp(resp(A_bar) + A_ba)
 *   Ts'   = Ts + p T_bar
 *
 * The goodput counts N MSDUs for each good access.
 */
#include <math.h>
#include <string.h>

#include "macsim.h"
#include "mac_frame.h"

static double ceil_b(double x, double b)
{
    return ceil(x / b - 1e-9) * b;
}

unsigned macsim_agg_frames(const struct macsim_config *c)
{
    const struct fart_mac_config *mc = &c->mac;
    unsigned max = mc->agg_max_frames;
    uint32_t burst_us = mc->max_burst_us ? mc->max_burst_us
                                         : FART_MAC_DEF_MAX_BURST_US;
    uint32_t lim_us = mc->agg_max_airtime_us ? mc->agg_max_airtime_us
                                             : FART_MAC_DEF_AGG_AIRTIME_US;
    if (lim_us > burst_us)
        lim_us = burst_us;
    uint64_t limit = fart_us_to_samples(lim_us, c->sample_rate);
    uint64_t a = macsim_airtime(c, c->msdu_len + FART_DATA_HDR_LEN +
                                   macsim_id_len(c));
    unsigned n = 1;

    if (max < 2 || (mc->flags & FART_MAC_F_NO_BLOCK_ACK))
        return 1;
    if (max > FART_MAC_BA_WINDOW)
        max = FART_MAC_BA_WINDOW;
    while (n < max && (uint64_t)(n + 1) * a + (uint64_t)n * c->block <= limit)
        n++;
    return n;
}

/* Start of the response to a frame that ends at x (see above). */
static double resp_at(double x, double b, double sifs, double rxl)
{
    double a = ceil_b(x + sifs, b), d = ceil_b(x, b) + rxl;

    return a > d ? a : d;
}

static double tau_of_p(double p, unsigned cw_min, unsigned cw_max,
                       unsigned retry)
{
    double num = 0.0, den = 0.0, pi = 1.0;
    double w = cw_min + 1.0;

    for (unsigned i = 0; i <= retry; i++) {
        double cw = (w > cw_max + 1.0 ? cw_max + 1.0 : w) - 1.0;
        num += pi;
        den += pi * (1.0 + cw / 2.0);
        pi *= p;
        w *= 2.0;
    }
    return num / den;
}

void macsim_model(const struct macsim_config *c, struct macsim_model *out)
{
    struct fart_mac_config mc = c->mac;
    struct fart_mac_timing t;
    unsigned cw_min = mc.cw_min ? mc.cw_min : FART_MAC_DEF_CW_MIN;
    unsigned cw_max = mc.cw_max ? mc.cw_max : FART_MAC_DEF_CW_MAX;
    unsigned retry = mc.retry_limit ? mc.retry_limit : FART_MAC_DEF_RETRY_LIMIT;
    size_t mpdu = c->msdu_len + (FART_DATA_HDR_LEN + macsim_id_len(c));
    size_t thr = mc.frag_threshold ? mc.frag_threshold : c->max_mpdu;

    memset(out, 0, sizeof(*out));
    if (cw_max < cw_min)
        cw_max = cw_min;
    if (mpdu > thr || mpdu > c->max_mpdu) {
        out->goodput_bps = NAN; /* fragmentation is not in the model */
        return;
    }
    mc.sample_rate = c->sample_rate;
    fart_mac_derive_timing(&mc, c->block, macsim_airtime(c, FART_ACK_LEN + macsim_id_len(c)),
                           macsim_airtime(c, FART_CTS_LEN + macsim_id_len(c)), &t);
    fart_mac_timing_block_ack(&t, macsim_airtime(c, FART_BA_LEN +
                                                    macsim_id_len(c)));
    /* senders: with the traffic "sink" station 1 only receives */
    int ns = c->traffic == MACSIM_TRAFFIC_SINK ? c->n - 1 : c->n;
    unsigned agg = macsim_agg_frames(c);

    /* fixed point by bisection: f(p) = 1 - (1 - tau(p))^(n-1) - p */
    double lo = 0.0, hi = 1.0, p = 0.0, tau = 0.0;
    for (int i = 0; i < 100; i++) {
        p = 0.5 * (lo + hi);
        tau = tau_of_p(p, cw_min, cw_max, retry);
        if (1.0 - pow(1.0 - tau, ns - 1) > p)
            lo = p;
        else
            hi = p;
    }
    if (ns == 1) {
        p = 0.0;
        tau = tau_of_p(0.0, cw_min, cw_max, retry);
    }

    double b = c->block;
    double a_one = (double)macsim_airtime(c, mpdu);
    /* the aggregate in place of the DATA frame, the BLOCK_ACK in place
     * of the ACK */
    double a_data = (agg - 1) * ceil_b(a_one, b) + a_one;
    double a_rts = (double)macsim_airtime(c, FART_RTS_LEN + macsim_id_len(c));
    bool rts = mc.rts_threshold && agg * mpdu >= mc.rts_threshold;
    if (agg > 1)
        t.ack_air = t.ba_air;
    double eifs = (c->no_rx_bad || (mc.flags & FART_MAC_F_NO_EIFS)) ? -1.0
                                                                    : t.eifs;
    double ts, tc;

    double sifs = t.sifs, rxl = (double)c->rx_latency_blocks * b;

    if (!rts) {
        ts = ceil_b(resp_at(a_data, b, sifs, rxl) + t.ack_air, b) + t.difs;
        tc = eifs >= 0.0 ? ceil_b(a_data + eifs, b)
                         : ceil_b(a_data, b) + t.difs;
    } else {
        ts = resp_at(a_rts, b, sifs, rxl) + t.cts_air;
        ts = resp_at(ts, b, sifs, rxl) + a_data;
        ts = resp_at(ts, b, sifs, rxl) + t.ack_air;
        ts = ceil_b(ts, b) + t.difs;
        tc = eifs >= 0.0 ? ceil_b(a_rts + eifs, b)
                         : ceil_b(a_rts, b) + t.difs;
    }

    if (agg > 1) {
        /* after a failed access: BLOCK_ACK_REQ and BLOCK_ACK first */
        double a_bar = (double)macsim_airtime(c, FART_BAR_LEN +
                                                 macsim_id_len(c));
        ts += p * resp_at(resp_at(a_bar, b, sifs, rxl) + t.ba_air, b, sifs,
                          rxl);
    }

    double ptr = 1.0 - pow(1.0 - tau, ns);
    double ps = ptr > 0.0 ? ns * tau * pow(1.0 - tau, ns - 1) / ptr : 0.0;
    double denom = (1.0 - ptr) * t.slot + ptr * ps * ts + ptr * (1.0 - ps) * tc;

    out->tau = tau;
    out->p = p;
    out->slot_s = (double)t.slot / c->sample_rate;
    out->a = (double)t.slot / a_data;
    out->agg = agg;
    out->train_s = a_data / c->sample_rate;
    out->ts_s = ts / c->sample_rate;
    out->tc_s = tc / c->sample_rate;
    out->goodput_bps = ptr * ps * 8.0 * (double)c->msdu_len * agg /
                       (denom / c->sample_rate);
}

void macsim_burst_estimate(const struct macsim_config *c,
                           struct macsim_burst_estimate *out)
{
    struct fart_mac_config mc = c->mac;
    struct fart_mac_timing t;
    size_t thr = mc.frag_threshold && mc.frag_threshold < c->max_mpdu
                     ? mc.frag_threshold : c->max_mpdu;
    size_t pl = thr - (FART_DATA_HDR_LEN + macsim_id_len(c));
    double b = c->block, sum = 0.0;

    mc.sample_rate = c->sample_rate;
    fart_mac_derive_timing(&mc, c->block, macsim_airtime(c, FART_ACK_LEN + macsim_id_len(c)),
                           macsim_airtime(c, FART_CTS_LEN + macsim_id_len(c)), &t);
    memset(out, 0, sizeof(*out));
    for (size_t off = 0, n; off < c->msdu_len; off += n) {
        n = fart_mac_frag_len(c->msdu_len, pl, off);
        sum += ceil_b((double)macsim_airtime(c, n + (FART_DATA_HDR_LEN + macsim_id_len(c))) +
                      t.sifs, b);
        out->fragments++;
    }
    double ack = ceil_b((double)t.ack_air + t.sifs, b);
    out->ack_each_s = (sum + out->fragments * ack + t.difs) / c->sample_rate;
    out->block_ack_s = (sum + ack + t.difs) / c->sample_rate;
}
