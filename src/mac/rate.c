/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Rate selection: which PHY profile carries the next DATA frame to a
 * neighbour.
 *
 * The profiles of one group form a ladder, from the most robust to the
 * fastest (struct fart_mac_rate_table). For each profile the table has
 * three curves against the link quality x in dB: the loss probability
 * of a long MPDU, the mean SNR report and the mean BER report of the
 * receiver. They are measured with the real receiver (fart-ratesim
 * --dump-cal), so a report on any profile maps to x on one scale.
 *
 * Estimator rules ("snr-v", "softrate-v")
 * ---------------------------------------
 *   report    Each ACK, BLOCK_ACK and CTS has the SNR byte, the
 *             BLOCK_ACK and the long ACK also the BER byte, both for a
 *             frame that the sender sent on a profile it knows. The
 *             sender turns the report into x with the curve of that
 *             profile, read backwards. Where a curve is flat (the BER
 *             report at its floor) it takes the lowest x of the flat
 *             part: the report says "at least this much".
 *   spread    The sender keeps the last 16 changes of x from one report
 *             to the next. The expected loss of profile k is the mean
 *             of its loss curve at x plus each of the changes: the
 *             report is a sample of a channel that moves, and the next
 *             frame sees x plus about one such change. This is the "-v"
 *             of the rule names. With fewer than 4 changes the sender
 *             takes a Gaussian spread of 3 dB.
 *   choice    The profile with the lowest cost per delivered MPDU,
 *             (T_k + w K_k) / (1 - loss_k): T_k is the time of the MPDU
 *             with its share of the channel access, K_k the time the
 *             transmitter is keyed, w the weight of the keyed time.
 *             w = 0 gives the highest goodput, w = P_tx / P_base the
 *             lowest energy per bit.
 *   loss      An exchange without any response lowers x by loss_db for
 *             each failure in a row. The next response restores the
 *             report: one lost frame is not a reason to stay lower.
 *   age       A report older than fresh_ms is lowered, linearly up to
 *             stale_db at stale_ms, and dropped there. Without a report
 *             the sender uses the most robust profile.
 *   outer loop  The curves come from a simulation. A receiver that
 *             needs more than its curve says (distortion of the power
 *             amplifier, interference) loses frames that the rule did
 *             not expect. For each profile the sender keeps a
 *             correction in dB: it grows with every loss beyond the
 *             expected ones and shrinks with every delivery, in the
 *             ratio that keeps it still when the losses are the
 *             expected ones. It falls back to zero with a half-life of
 *             leak_ms, which is how a profile that failed gets its next
 *             try.
 *   probe     (optional, off by default) The correction of a profile
 *             moves only when the profile is used. A profile whose
 *             curve is too careful would never be tried. With
 *             probe_every = N, while the next faster profile is in the
 *             steep part of its curve (expected loss between 2 and 95
 *             percent), every Nth exchange goes on it. If it loses
 *             less than the curve says, its correction falls and the
 *             choice moves up. Not after a failure, and not with the
 *             outer loop off. In simulation, where the curves are
 *             right, the probes cost more than they find.
 *
 *   reverse   The response comes back on the profile of the DATA
 *             frame, from a station that may hear the sender much better
 *             than the sender hears it. The sender knows the reverse
 *             link from the last frame it decoded from that station (SNR
 *             and profile in the neighbour table), turns it into x with
 *             the SNR curve of that profile and leaves out each profile
 *             whose loss curve at that x is FART_RATE_RESP_PER or more:
 *             its response would not come back. The most robust profile
 *             of the mask always stays, and an unknown reverse link
 *             keeps the whole mask.
 *
 * ARF (Kamerman and Monteban) is here for comparison: one step up
 * after 10 good exchanges in a row, one step down after 2 bad ones, and
 * back at once if the first exchange after a step up fails.
 */
#include <math.h>
#include <string.h>

#include "mac_frame.h"
#include "rate.h"

#define DEF_LOSS_DDB   30u
#define DEF_FRESH_MS   2000u
#define DEF_STALE_MS   10000u
#define DEF_STALE_DDB  60u
#define DEF_GAIN_CDB   25u
#define DEF_LEAK_MS    20000u
#define PROBE_LO       0.02f  /* a probe goes on a profile whose expected */
#define PROBE_HI       0.95f  /* loss is between these two                */
#define BIAS_MIN       -3.0f
#define BIAS_MAX       12.0f
#define FEW_CHANGES    4u     /* below: Gaussian spread of FEW_SD dB */
#define FEW_SD         3.0f
#define ARF_UP         10u
#define ARF_DOWN       2u

static const struct {
    int mode;
    const char *name;
} modes[] = {
    { FART_MAC_RATE_FIXED, "fixed" },
    { FART_MAC_RATE_ARF, "arf" },
    { FART_MAC_RATE_SNR, "snr-v" },
    { FART_MAC_RATE_SOFTRATE, "softrate-v" },
};

int fart_mac_rate_mode_parse(const char *s)
{
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++)
        if (!strcmp(s, modes[i].name))
            return modes[i].mode;
    return -1;
}

const char *fart_mac_rate_mode_name(int mode)
{
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++)
        if (mode == modes[i].mode)
            return modes[i].name;
    return "?";
}

int fart_rate_init(struct fart_rate *r, const struct fart_mac_rate_config *c,
                   uint32_t sample_rate)
{
    const struct fart_mac_rate_table *t = c->table;

    memset(r, 0, sizeof(*r));
    if (!t || t->n == 0 || t->n > FART_MAC_RATE_PROFILES || t->points < 2 ||
        t->points > FART_MAC_RATE_POINTS || !(t->step_db > 0.0f) ||
        sample_rate == 0)
        return -1;
    for (unsigned k = 0; k < t->n; k++)
        if (t->c[k].profile == 0 || t->c[k].profile > 15)
            return -1;
    r->cfg = *c;
    r->tab = *t;
    r->cfg.table = &r->tab;
    r->sample_rate = sample_rate;
    if (!r->cfg.loss_ddb)
        r->cfg.loss_ddb = DEF_LOSS_DDB;
    if (!r->cfg.fresh_ms)
        r->cfg.fresh_ms = DEF_FRESH_MS;
    if (!r->cfg.stale_ms)
        r->cfg.stale_ms = DEF_STALE_MS;
    if (r->cfg.stale_ms < r->cfg.fresh_ms)
        r->cfg.stale_ms = r->cfg.fresh_ms;
    if (!r->cfg.stale_ddb)
        r->cfg.stale_ddb = DEF_STALE_DDB;
    if (!r->cfg.outer_gain_cdb)
        r->cfg.outer_gain_cdb = DEF_GAIN_CDB;
    if (!r->cfg.outer_leak_ms)
        r->cfg.outer_leak_ms = DEF_LEAK_MS;
    return 0;
}

int fart_rate_index(const struct fart_rate *r, uint8_t profile)
{
    for (unsigned k = 0; k < r->tab.n; k++)
        if (r->tab.c[k].profile == profile)
            return (int)k;
    return -1;
}

struct fart_rate_link *fart_rate_link_get(struct fart_rate *r,
                                          fart_addr_t addr, fart_sample_t now,
                                          bool create)
{
    struct fart_rate_link *victim = &r->link[0];

    for (unsigned i = 0; i < FART_RATE_LINKS; i++) {
        struct fart_rate_link *l = &r->link[i];

        if (l->used && l->addr == addr) {
            if (create)
                l->last = now; /* a lookup alone is not a use */
            return l;
        }
        if (!l->used)
            victim = l;
        else if (victim->used && l->last < victim->last)
            victim = l;
    }
    if (!create)
        return NULL;
    memset(victim, 0, sizeof(*victim));
    victim->used = true;
    victim->addr = addr;
    victim->last = now;
    victim->bias_at = now;
    victim->pred = NAN;
    return victim;
}

void fart_rate_forget(struct fart_rate *r, fart_addr_t addr)
{
    for (unsigned i = 0; i < FART_RATE_LINKS; i++)
        if (r->link[i].used && r->link[i].addr == addr)
            r->link[i].used = false;
}

/* ------------------------------------------------------------- curves */

static float grid_x(const struct fart_rate *r, unsigned i)
{
    return r->tab.q0_db + r->tab.step_db * (float)i;
}

float fart_rate_per(const struct fart_rate *r, unsigned k, float x)
{
    const float *v = r->tab.c[k].per;
    float u = (x - r->tab.q0_db) / r->tab.step_db;

    if (!(u > 0.0f))
        return v[0];
    if (u >= (float)(r->tab.points - 1u))
        return v[r->tab.points - 1u];
    unsigned i = (unsigned)u;
    float f = u - (float)i;
    return v[i] * (1.0f - f) + v[i + 1u] * f;
}

/*
 * Read a curve backwards: the lowest x at which the curve reaches y.
 * dir = +1 for a rising curve (SNR report), -1 for a falling one (BER
 * report). Points without a value (NaN) are skipped. y beyond the end
 * of the curve gives the x of its end. NaN for a curve without values.
 */
static float curve_inv(const struct fart_rate *r, const float *v, float y,
                       int dir)
{
    int prev = -1;

    for (unsigned i = 0; i < r->tab.points; i++) {
        if (isnan(v[i]))
            continue;
        if ((float)dir * (v[i] - y) >= 0.0f) {
            if (prev < 0)
                return grid_x(r, i);
            float a = v[prev], b = v[i];
            float f = b != a ? (y - a) / (b - a) : 1.0f;
            return grid_x(r, (unsigned)prev) +
                   f * (grid_x(r, i) - grid_x(r, (unsigned)prev));
        }
        prev = (int)i;
    }
    return prev < 0 ? NAN : grid_x(r, (unsigned)prev);
}

/* The flat end of a falling curve: its lowest value. */
static float curve_min(const struct fart_rate *r, const float *v)
{
    float m = NAN;

    for (unsigned i = 0; i < r->tab.points; i++)
        if (!isnan(v[i]) && !(v[i] >= m))
            m = v[i];
    return m;
}

/* ---------------------------------------------------------- estimator */

static bool estimator(const struct fart_rate *r)
{
    return r->cfg.mode == FART_MAC_RATE_SNR ||
           r->cfg.mode == FART_MAC_RATE_SOFTRATE;
}

static uint64_t ms2s(const struct fart_rate *r, uint64_t ms)
{
    return ms * r->sample_rate / 1000u;
}

/* The outer loop corrections fall back to zero. */
static void bias_leak(const struct fart_rate *r, struct fart_rate_link *l,
                      fart_sample_t now)
{
    if (now <= l->bias_at)
        return;
    float f = powf(0.5f, (float)(now - l->bias_at) /
                             (float)ms2s(r, r->cfg.outer_leak_ms));
    for (unsigned k = 0; k < r->tab.n; k++)
        l->bias[k] *= f;
    l->bias_at = now;
}

/* The estimate with the penalties for failures and for age. False: no
 * usable estimate. */
static bool est_now(const struct fart_rate *r, const struct fart_rate_link *l,
                    fart_sample_t now, float *x)
{
    uint64_t age, fresh = ms2s(r, r->cfg.fresh_ms);
    uint64_t stale = ms2s(r, r->cfg.stale_ms);

    if (!l->has_est)
        return false;
    age = now > l->est_at ? now - l->est_at : 0;
    if (age >= stale)
        return false;
    *x = l->est - 0.1f * (float)r->cfg.loss_ddb * (float)l->fails;
    if (age > fresh)
        *x -= 0.1f * (float)r->cfg.stale_ddb * (float)(age - fresh) /
              (float)(stale - fresh);
    return true;
}

float fart_rate_estimate(const struct fart_rate *r,
                         const struct fart_rate_link *l, fart_sample_t now)
{
    float x;

    return estimator(r) && est_now(r, l, now, &x) ? x : NAN;
}

/* Expected loss of ladder index k at the estimate x over the spread. */
static float per_spread(const struct fart_rate *r,
                        const struct fart_rate_link *l, unsigned k, float x)
{
    /* Gauss-Hermite rule with 7 points, for a normal deviation of 1 */
    static const float z[7] = { -3.7504397f, -2.3667594f, -1.1544054f, 0.0f,
                                1.1544054f, 2.3667594f, 3.7504397f };
    static const float w[7] = { 5.48268e-4f, 3.07571e-2f, 2.40123e-1f,
                                4.57143e-1f, 2.40123e-1f, 3.07571e-2f,
                                5.48268e-4f };
    unsigned n = l->nch < FART_RATE_CHANGES ? l->nch : FART_RATE_CHANGES;
    float p = 0.0f;

    x -= l->bias[k];
    if (n < FEW_CHANGES) {
        for (int i = 0; i < 7; i++)
            p += w[i] * fart_rate_per(r, k, x + FEW_SD * z[i]);
        return p;
    }
    for (unsigned i = 0; i < n; i++)
        p += fart_rate_per(r, k, x + l->dch[i]);
    return p / (float)n;
}

static unsigned lowest(uint32_t mask)
{
    unsigned k = 0;

    while (!(mask & (1u << k)))
        k++;
    return k;
}

/* The allowed index nearest to k: k, the next lower one, else the next
 * higher one. */
static unsigned nearest(uint32_t mask, unsigned k)
{
    for (int i = (int)k; i >= 0; i--)
        if (mask & (1u << i))
            return (unsigned)i;
    return lowest(mask);
}

unsigned fart_rate_select(struct fart_rate *r, struct fart_rate_link *l,
                          fart_sample_t now, const struct fart_rate_cost *c,
                          uint32_t mask)
{
    float x, best = INFINITY;
    unsigned bk;

    mask &= (1u << r->tab.n) - 1u;
    for (unsigned k = 0; k < r->tab.n; k++) {
        uint8_t id = r->tab.c[k].profile;

        if ((r->cfg.min_profile && id < r->cfg.min_profile) ||
            (r->cfg.max_profile && id > r->cfg.max_profile) ||
            c->total[k] == 0)
            mask &= ~(1u << k);
    }
    if (!mask)
        return l->cur < r->tab.n ? l->cur : 0;
    l->pred = NAN;
    if (r->cfg.mode == FART_MAC_RATE_ARF) {
        l->cur = (uint8_t)nearest(mask, l->cur);
        return l->cur;
    }
    bias_leak(r, l, now);
    bk = lowest(mask);
    if (!estimator(r) || !est_now(r, l, now, &x)) {
        l->cur = (uint8_t)bk;
        return bk;
    }
    for (unsigned k = 0; k < r->tab.n; k++) {
        if (!(mask & (1u << k)))
            continue;
        float p = per_spread(r, l, k, x);
        float cost = (float)c->total[k] +
                     0.01f * (float)r->cfg.tx_weight_pct * (float)c->keyed[k];
        float m = p < 0.999f ? cost / (1.0f - p) : INFINITY;

        if (m < best) {
            best = m;
            bk = k;
            l->pred = p;
        }
    }
    /* Probe the next faster profile while its curve is uncertain. */
    l->probing = false;
    if (r->cfg.probe_every && !r->cfg.no_outer_loop && l->fails == 0) {
        unsigned up = bk + 1u;

        while (up < r->tab.n && !(mask & (1u << up)))
            up++;
        if (up < r->tab.n) {
            float p = per_spread(r, l, up, x);

            if (p > PROBE_LO && p < PROBE_HI &&
                ++l->since_probe >= r->cfg.probe_every) {
                l->since_probe = 0;
                l->probing = true;
                l->pred = p;
                bk = up;
            }
        }
    }
    l->cur = (uint8_t)bk;
    return bk;
}

void fart_rate_report(struct fart_rate *r, struct fart_rate_link *l,
                      fart_sample_t now, unsigned k, int8_t snr, uint8_t ber)
{
    const struct fart_mac_rate_curve *c;
    float x = NAN;

    if (!estimator(r) || k >= r->tab.n)
        return;
    c = &r->tab.c[k];
    if (r->cfg.mode == FART_MAC_RATE_SOFTRATE && ber != FART_BER_UNKNOWN) {
        /* the byte goes below the floor of the curve (the estimate of
         * the PHY that the curve was measured with) */
        float lb = -(float)ber / 40.0f, lo = curve_min(r, c->lber);

        if (lb < lo)
            lb = lo;
        x = curve_inv(r, c->lber, lb, -1);
    }
    if (isnan(x) && snr != FART_SNR_UNKNOWN)
        x = curve_inv(r, c->snr, fart_snr_decode(snr), +1);
    if (isnan(x))
        return;
    if (l->has_est)
        l->dch[l->nch++ % FART_RATE_CHANGES] = x - l->est;
    if (l->nch >= 2u * FART_RATE_CHANGES)
        l->nch -= FART_RATE_CHANGES; /* no overflow, same position */
    l->has_est = true;
    l->est = x;
    l->est_at = now;
}

void fart_rate_result(struct fart_rate *r, struct fart_rate_link *l,
                      fart_sample_t now, unsigned k, unsigned sent,
                      unsigned lost, bool answered)
{
    if (k >= r->tab.n)
        return;
    if (r->cfg.mode == FART_MAC_RATE_ARF) {
        /* an exchange is good if at least half of its MPDUs arrived */
        bool good = answered && 2u * lost <= sent;

        if (k != l->cur)
            return; /* of a profile that the limits forced */
        if (good) {
            l->afail = 0;
            l->probe = false;
            if (++l->succ >= ARF_UP && l->cur + 1u < r->tab.n) {
                l->cur++;
                l->succ = 0;
                l->probe = true;
            }
        } else {
            l->succ = 0;
            l->afail++;
            if ((l->probe || l->afail >= ARF_DOWN) && l->cur > 0) {
                l->cur--;
                l->afail = 0;
            }
            l->probe = false;
        }
        return;
    }
    if (!estimator(r))
        return;
    if (answered)
        l->fails = 0;
    else
        l->fails++;
    if (r->cfg.no_outer_loop || isnan(l->pred) || sent == 0)
        return;
    bias_leak(r, l, now);
    l->bias[k] += 0.01f * (float)r->cfg.outer_gain_cdb *
                  ((float)lost - (float)sent * l->pred);
    if (l->bias[k] > BIAS_MAX)
        l->bias[k] = BIAS_MAX;
    if (l->bias[k] < BIAS_MIN)
        l->bias[k] = BIAS_MIN;
}

float fart_rate_quality(const struct fart_rate *r, unsigned k, float snr_db)
{
    if (k >= r->tab.n || isnan(snr_db))
        return NAN;
    return curve_inv(r, r->tab.c[k].snr, snr_db, +1);
}

uint32_t fart_rate_resp_mask(const struct fart_rate *r, uint32_t mask,
                             float x_rev)
{
    uint32_t out = 0;
    bool first = true;

    if (!estimator(r) || isnan(x_rev))
        return mask;
    for (unsigned k = 0; k < r->tab.n; k++) {
        if (!(mask & (1u << k)))
            continue;
        if (first || fart_rate_per(r, k, x_rev) < FART_RATE_RESP_PER)
            out |= 1u << k;
        first = false;
    }
    return out ? out : mask;
}
