/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fart-ratesim: prototype of a rate selection over the linear profiles of
 * one group, with the real PHY in the loop.
 *
 * A sender sends MSDUs of --len bytes to one receiver, one MPDU per
 * channel access, with the MAC timing of the LinHT handheld. Each data
 * burst goes through a channel with block fading (constant in a burst)
 * and white noise, and the real receiver decodes it. The receiver sends
 * the ACK through the same channel on the first profile of the group.
 * The ACK carries the same report as the ACK of fartd: the SNR byte
 * (the data-aided EVM of the receiver) and the BER byte (the SoftRate
 * estimate before the decoder). The sender chooses the profile of the
 * next MPDU with one of these rules:
 *
 *   fixed:N   always profile N (as fartd with [mac] rate = fixed)
 *   arf       loss based (Kamerman and Monteban): up after 10 successes
 *             in a row, down after 2 failures in a row, back at once if
 *             the first frame after a step up fails
 *   snr       the SNR byte of the last ACK (RBAR / CHARM)
 *   softrate  the BER byte of the last ACK (SoftRate)
 *   snr-v, softrate-v  the same, with the spread of the estimate: the
 *             sender keeps the last 16 changes of the estimate from one
 *             report to the next and takes the mean PER over the
 *             estimate plus each of them
 *   ...h      (softrate-vh, snr-vh) a retransmission keeps the profile of
 *             the first attempt, so that a receiver with --harq can
 *             combine the two
 *   oracle    the true SNR of the coming burst (bound, not causal)
 *
 * snr, softrate and oracle share one decision: the profile with the
 * highest expected goodput 8L (1 - PER_q) / T_q, with PER_q from a
 * calibration table that the tool measures first with another seed
 * (trained thresholds, as Camp and Knightly recommend). The estimators
 * map their report to the SNR of the channel through the same table. A
 * missing ACK lowers the estimate by --loss-db per failure in a row, and
 * a success restores the report (no step down on a single loss, CARA).
 *
 * The channel: the SNR is full scale over the noise power per sample,
 * so that each profile gets its own Es/N0 from its mean level (a peak
 * limited transmitter, the 64-QAM burst is 2.8 dB weaker on average than
 * the QPSK burst). Scenarios:
 *   static S        no fading, SNR S dB
 *   walk S          Rayleigh fading (Jakes, 16 paths) with mean S dB,
 *                   Doppler --fd Hz (2 Hz: walking at 435 MHz)
 *   away A B        the mean SNR goes from A to B dB over the run,
 *                   Rician fading with --k (default 3)
 *
 * Output: one CSV line per rule: goodput, delivered and dropped MSDUs,
 * attempts, share of the airtime per profile, energy per delivered bit
 * with the power model --p-base W (station, always) and --p-tx W (more
 * while keyed), both estimates.
 *
 *   fart-ratesim [--group 25k|110k] [--len L] [--time S] [--seed N]
 *                [--cal-frames N] [--fd HZ] [--k K] [--loss-db D]
 *                [--rules LIST] [--harq] static S | walk S | away A B
 *
 * --harq turns on Chase combining in the receiver (fart_phy_set_harq),
 * and the calibration table is measured without it. --ir turns on the
 * incremental redundancy: the receiver combines bursts of any RV and
 * profile, and retransmission k of an MPDU has the redundancy version
 * k mod 4 (the sender policy of src/mac/mac_harq.h).
 *
 * --agg N: N MPDUs per channel access (aggregate), one block (1.024 ms)
 * apart, then one BLOCK_ACK of 22 bytes on the first profile of the
 * group. The sender sends the lost MPDUs again at the head of the next
 * aggregate, and the rules use the report of the last MPDU of the
 * aggregate. --agg 1 (default) is the
 * stop-and-wait exchange with the ACK of 14 bytes.
 *
 * Extra columns: rx_us_burst, the CPU time of the receiver per data
 * burst (this PC); combined, recovered, not_kept: counters of the
 * combining; harq_kib: its memory.
 */
#include <complex.h>
#include <getopt.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "phy_test_util.h"

static double cpu_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

#define MAXP     8
#define CAL_LO   -4.0
#define CAL_HI   40.0
#define CAL_STEP 1.0
#define CAL_N    45 /* (CAL_HI - CAL_LO) / CAL_STEP + 1 */
#define ACK_LEN  14u
#define BA_LEN   22u
#define AGG_MAX  32
#define T_AGG_GAP 1.024e-3   /* one block between the MPDUs of an aggregate */
#define JAKES_M  16
#define NCH      16      /* changes of the estimate that -v rules keep */

/* MAC timing of the LinHT handheld, profiles 2 to 13
 * (the operator's manual, chapter "The LinHT hardware", section "Timing"),
 * contention window of the campaign. */
#define T_SLOT   5.12e-3
#define T_DIFS   15.36e-3
#define T_GAP    13.1e-3     /* end of the data frame -> ACK start      */
#define T_ACKTO  26.6e-3     /* end of the data frame -> timeout        */
#define CW_MIN   7u
#define CW_MAX   255u
#define RETRY_LIMIT 7u

struct grp {
    const char *name;
    unsigned id[MAXP], n;
    uint32_t fs;
};

/* ---------------------------------------------------------------- */
/* Receiver side                                                      */

struct rx_ctx {
    const uint8_t *frame;
    size_t len;
    bool ok;
    struct fart_phy_rx_meta m;
    bool any;
};

static void rx_cb(void *user, const uint8_t *frame, size_t len,
                  const struct fart_phy_rx_meta *m)
{
    struct rx_ctx *c = user;
    c->any = true;
    c->m = *m;
    if (m->crc_ok && len == c->len && memcmp(frame, c->frame, len) == 0)
        c->ok = true;
}

struct link {
    struct grp g;
    fart_phy_t *tx[MAXP];
    fart_phy_t *rx;
    struct rx_ctx rc;
    fart_sample_t t;            /* sample clock of the receiver */
    fart_cf32_t *buf;
    size_t cap;
    uint64_t rng;
    double rx_cpu;              /* CPU time of the receiver, data bursts */
    unsigned rx_bursts;
};

static fart_phy_t *mk(unsigned id, uint32_t fs, struct rx_ctx *rc)
{
    struct fart_phy_config cfg = { .sample_rate = fs, .profile = id,
                                   .rx_cb = rc ? rx_cb : NULL,
                                   .rx_user = rc };
    fart_phy_t *p = fart_phy_create(&cfg);
    if (!p) {
        fprintf(stderr, "cannot create profile %u\n", id);
        exit(1);
    }
    return p;
}

static bool opt_harq, opt_ir;
static unsigned opt_agg = 1;

static void link_open(struct link *k, const struct grp *g, uint64_t seed)
{
    memset(k, 0, sizeof(*k));
    k->g = *g;
    for (unsigned i = 0; i < g->n; i++)
        k->tx[i] = mk(g->id[i], g->fs, NULL);
    k->rx = mk(g->id[0], g->fs, &k->rc);
    k->rng = seed;
    if (opt_harq || opt_ir) {
        /* the retransmissions of this tool are the same bits */
        struct fart_phy_harq_config hc = { .entries = 8, .min_len = 100,
                                           .ir = opt_ir };
        if (fart_phy_set_harq(k->rx, &hc) != 0)
            fprintf(stderr, "--harq: no Chase combining\n");
    }
}

static void link_close(struct link *k)
{
    for (unsigned i = 0; i < k->g.n; i++)
        k->tx[i]->ops->destroy(k->tx[i]);
    k->rx->ops->destroy(k->rx);
    free(k->buf);
}

static size_t airtime(struct link *k, unsigned pi, size_t len)
{
    return k->tx[pi]->ops->airtime(k->tx[pi], len);
}

/* One burst of profile index pi through gain h and noise of the power
 * nv per sample (full scale 1). Returns true if the frame decoded; *m
 * gets the metadata of the last burst that the receiver reported. */
static bool send(struct link *k, unsigned pi, const uint8_t *fr, size_t len,
                 fart_cf32_t h, double nv, struct fart_phy_rx_meta *m,
                 bool *any)
{
    size_t a = airtime(k, pi, len);
    size_t gap = rng_range(&k->rng, 200, 800);
    size_t n = gap + a + 64;
    if (n > k->cap) {
        k->cap = n;
        k->buf = realloc(k->buf, n * sizeof(*k->buf));
    }
    memset(k->buf, 0, n * sizeof(*k->buf));
    k->tx[pi]->ops->modulate(k->tx[pi], fr, len, k->buf + gap, a);
    for (size_t i = gap; i < gap + a; i++)
        k->buf[i] *= h;
    double ph = 2 * M_PI * rng_unit(&k->rng);
    apply_cfo(k->buf, n, 0.0, k->g.fs, &ph); /* random carrier phase */
    add_awgn(&k->rng, k->buf, n, nv);
    memset(&k->rc, 0, sizeof(k->rc));
    k->rc.frame = fr;
    k->rc.len = len;
    double t0 = cpu_now();
    for (size_t off = 0; off < n; off += 4096) {
        size_t c = n - off < 4096 ? n - off : 4096;
        k->rx->ops->receive(k->rx, k->buf + off, c, k->t + off);
    }
    if (len > BA_LEN) {
        k->rx_cpu += cpu_now() - t0;
        k->rx_bursts++;
    }
    k->t += n;
    if (m)
        *m = k->rc.m;
    if (any)
        *any = k->rc.any;
    return k->rc.ok;
}

/* ---------------------------------------------------------------- */
/* Channel                                                            */

struct chan {
    int kind;                   /* 0 static, 1 walk, 2 away */
    double s0, s1, dur, fd, kf;
    double alpha[JAKES_M], phi[JAKES_M], th0;
};

static void chan_init(struct chan *c, uint64_t seed)
{
    for (int m = 0; m < JAKES_M; m++) {
        c->alpha[m] = (2 * M_PI * (m + rng_unit(&seed))) / JAKES_M;
        c->phi[m] = 2 * M_PI * rng_unit(&seed);
    }
    c->th0 = 2 * M_PI * rng_unit(&seed);
}

/* mean SNR (dB) and complex gain at time t (s) */
static fart_cf32_t chan_at(const struct chan *c, double t, double *snr)
{
    double s = c->s0;
    if (c->kind == 2) {
        double u = t / c->dur;
        if (u > 1)
            u = 1;
        s = c->s0 + (c->s1 - c->s0) * u;
    }
    *snr = s;
    if (c->kind == 0)
        return 1.0f;
    double kf = c->kind == 1 ? 0.0 : c->kf;
    double complex d = 0;
    for (int m = 0; m < JAKES_M; m++)
        d += cexp(I * (2 * M_PI * c->fd * cos(c->alpha[m]) * t + c->phi[m]));
    d /= sqrt((double)JAKES_M);
    double complex h = sqrt(kf / (kf + 1)) * cexp(I * (c->th0 + 2 * M_PI *
                                                       0.7 * c->fd * t)) +
                       sqrt(1 / (kf + 1)) * d;
    return (fart_cf32_t)h;
}

/* ---------------------------------------------------------------- */
/* Calibration: PER, mean BER estimate and mean SNR estimate per profile
 * against the SNR of the channel (full scale over noise per sample).   */

struct cal {
    double per[MAXP][CAL_N];
    double lber[MAXP][CAL_N];   /* mean log10 of the BER estimate */
    double snr[MAXP][CAL_N];    /* mean SNR estimate, dB */
    double t_data[MAXP], t_ack;
};

static double cal_x(int i) { return CAL_LO + CAL_STEP * i; }

static void calibrate(struct cal *cb, struct link *k, size_t len,
                      unsigned frames, uint64_t seed)
{
    uint8_t *fr = malloc(len);
    for (unsigned pi = 0; pi < k->g.n; pi++) {
        for (int i = 0; i < CAL_N; i++) {
            double nv = pow(10.0, -cal_x(i) / 10.0);
            unsigned ok = 0, nb = 0, ns = 0;
            double lb = 0, sn = 0;
            for (unsigned f = 0; f < frames; f++) {
                rng_bytes(&seed, fr, len);
                struct fart_phy_rx_meta m;
                bool any;
                if (send(k, pi, fr, len, 1.0f, nv, &m, &any))
                    ok++;
                if (any && m.ber_valid && m.phy_id == k->g.id[pi]) {
                    lb += log10(fmax(m.ber, 1e-6));
                    nb++;
                }
                if (any && m.crc_ok && m.snr_db == m.snr_db) {
                    sn += m.snr_db;
                    ns++;
                }
            }
            cb->per[pi][i] = 1.0 - (double)ok / frames;
            cb->lber[pi][i] = nb ? lb / nb : NAN;
            cb->snr[pi][i] = ns ? sn / ns : NAN;
        }
    }
    free(fr);
}

/* PER of profile pi at channel SNR x (linear interpolation, clamped) */
static double cal_per(const struct cal *cb, unsigned pi, double x)
{
    double u = (x - CAL_LO) / CAL_STEP;
    if (u <= 0)
        return cb->per[pi][0];
    if (u >= CAL_N - 1)
        return cb->per[pi][CAL_N - 1];
    int i = (int)u;
    double f = u - i;
    return cb->per[pi][i] * (1 - f) + cb->per[pi][i + 1] * f;
}

/* Invert a monotone table v[] (NaN = no value) at the value y. dir = +1
 * for a rising table, -1 for a falling one. Returns the lowest channel
 * SNR that is consistent with y: on a plateau (the BER estimate at its
 * floor) the start of the plateau, not its end. */
static double cal_inv(const double *v, double y, int dir)
{
    int prev = -1;
    for (int i = 0; i < CAL_N; i++) {
        if (v[i] != v[i])
            continue;
        if (dir * (v[i] - y) >= 0) {
            if (prev < 0)
                return cal_x(i);
            double a = v[prev], b = v[i];
            double f = b != a ? (y - a) / (b - a) : 1.0;
            return cal_x(prev) + f * (cal_x(i) - cal_x(prev));
        }
        prev = i;
    }
    return prev < 0 ? NAN : cal_x(prev);
}

/* ---------------------------------------------------------------- */
/* Rules                                                              */

/* the SNR byte of the ACK: steps of 0.5 dB (fart_snr_encode) */
static float fart_snr_decode_local(float snr_db)
{
    return roundf(snr_db * 2.0f) * 0.5f;
}

enum rule_kind { R_FIXED, R_ARF, R_SNR, R_SOFT, R_ORACLE };
struct rule {
    enum rule_kind kind;
    unsigned fixed;             /* profile index */
    bool spread;                /* "-v": decide over the spread of the
                                   estimate, not the estimate alone */
    bool hold;                  /* "h": a retransmission keeps the
                                   profile, so that the receiver can
                                   combine it (--harq) */
    char name[16];
};

struct sender {
    const struct rule *r;
    unsigned cur;
    /* arf */
    unsigned succ, fail;
    bool probe;
    /* estimators */
    double est;                 /* channel SNR, dB; NaN = none yet */
    unsigned fails;
    double var;                 /* -v rules: mean square change of the
                                   estimate from one report to the next */
    double dch[NCH];            /* -v rules: the last changes */
    unsigned nch;
};

/* PER of profile q when the channel SNR is x plus a Gaussian error of
 * the deviation sd (dB): Gauss-Hermite rule with 7 points. */
static double per_spread(const struct cal *cb, unsigned q, double x,
                         double sd)
{
    static const double z[7] = { -3.7504397, -2.3667594, -1.1544054, 0.0,
                                 1.1544054, 2.3667594, 3.7504397 };
    static const double w[7] = { 5.48268e-4, 3.07571e-2, 2.40123e-1,
                                 4.57143e-1, 2.40123e-1, 3.07571e-2,
                                 5.48268e-4 };
    if (sd <= 0.05)
        return cal_per(cb, q, x);
    double p = 0;
    for (int i = 0; i < 7; i++)
        p += w[i] * cal_per(cb, q, x + sd * z[i]);
    return p;
}

/* PER of profile q over the empirical spread: x plus each of the n
 * changes d[] of the estimate seen so far (fewer than 4: Gaussian, 3 dB) */
static double per_emp(const struct cal *cb, unsigned q, double x,
                      const double *d, unsigned n)
{
    if (n < 4)
        return per_spread(cb, q, x, 3.0);
    double p = 0;
    for (unsigned i = 0; i < n; i++)
        p += cal_per(cb, q, x + d[i]);
    return p / n;
}

static unsigned best_profile(const struct cal *cb, unsigned np, double x,
                             size_t len, double sd, const double *d,
                             unsigned nd)
{
    double best = -1;
    unsigned bi = 0;
    for (unsigned q = 0; q < np; q++) {
        double t = cb->t_data[q] + T_DIFS + T_GAP + cb->t_ack +
                   T_SLOT * CW_MIN / 2.0;
        double per = d ? per_emp(cb, q, x, d, nd) : per_spread(cb, q, x, sd);
        double g = 8.0 * len * (1.0 - per) / t;
        if (g > best + 1e-9) {
            best = g;
            bi = q;
        }
    }
    return bi;
}

static unsigned choose(struct sender *s, const struct cal *cb, unsigned np,
                       size_t len, double loss_db, double true_snr,
                       unsigned retry, unsigned last)
{
    if (s->r->hold && retry > 0)
        return last;
    switch (s->r->kind) {
    case R_FIXED:
        return s->r->fixed;
    case R_ARF:
        return s->cur;
    case R_ORACLE:
        return best_profile(cb, np, true_snr, len, 0.0, NULL, 0);
    case R_SNR:
    case R_SOFT:
        if (s->est != s->est)
            return 0;
        return best_profile(cb, np, s->est - loss_db * s->fails, len, 0.0,
                            s->r->spread ? s->dch : NULL,
                            s->nch < NCH ? s->nch : NCH);
    }
    return 0;
}

static void feedback(struct sender *s, const struct cal *cb, unsigned np,
                     unsigned pi, bool acked,
                     const struct fart_phy_rx_meta *m)
{
    if (s->r->kind == R_ARF) {
        if (acked) {
            s->fail = 0;
            s->probe = false;
            if (++s->succ >= 10 && s->cur + 1 < np) {
                s->cur++;
                s->succ = 0;
                s->probe = true;
            }
        } else {
            s->succ = 0;
            s->fail++;
            if ((s->probe || s->fail >= 2) && s->cur > 0) {
                s->cur--;
                s->fail = 0;
            }
            s->probe = false;
        }
        return;
    }
    if (!acked) {
        s->fails++;
        return;
    }
    s->fails = 0;
    double prev = s->est;
    if (s->r->kind == R_SNR && m->snr_db == m->snr_db) {
        /* the SNR byte: steps of 0.5 dB */
        float v = fart_snr_decode_local(m->snr_db);
        s->est = cal_inv(cb->snr[pi], v, +1);
    } else if (s->r->kind == R_SOFT && m->ber_valid) {
        /* the BER byte: v = round(-40 log10 BER), 0 .. 254 */
        double b = fmax(m->ber, 1e-6);
        long v = lround(-40.0 * log10(b));
        if (v > 254)
            v = 254;
        double lb = -(double)v / 40.0;
        s->est = cal_inv(cb->lber[pi], lb, -1);
    }
    /* how far the next report may be from this one: the last NCH
     * changes from one report to the next (the empirical spread, which
     * keeps the deep fades that a Gaussian would miss) */
    if (prev == prev && s->est == s->est) {
        double d = s->est - prev;
        s->var = 0.9 * s->var + 0.1 * d * d;
        s->dch[s->nch++ % NCH] = d;
    }
}

/* ---------------------------------------------------------------- */
/* One run of a rule                                                  */

struct result {
    double goodput, epb;        /* kbit/s, uJ per delivered bit */
    unsigned delivered, dropped, attempts, acked;
    double air[MAXP];           /* data airtime per profile, s */
    double mean_est_err;
    double rx_us;               /* receiver CPU per data burst */
    struct fart_phy_harq_stats hs;
};

struct run_cfg {
    size_t len;
    double time;
    double loss_db;
    double p_base, p_tx;
    uint64_t seed;
};

static struct result run_rule(const struct rule *r, const struct cal *cb,
                              const struct grp *g, const struct chan *ch,
                              const struct run_cfg *rc)
{
    struct link k;
    link_open(&k, g, rc->seed * 7919u + 11u); /* same noise seed per rule */
    struct sender s;
    memset(&s, 0, sizeof(s));
    s.r = r;
    s.est = NAN;
    s.var = 9.0; /* 3 dB until the reports say more */
    struct result res;
    memset(&res, 0, sizeof(res));
    uint64_t brng = rc->seed * 104729u + 3u;   /* backoff */
    uint64_t frng = rc->seed * 1299709u + 5u;  /* frame content */
    unsigned na = opt_agg < 1 ? 1 : opt_agg > AGG_MAX ? AGG_MAX : opt_agg;
    /* the MPDUs in service: content, transmissions, received */
    struct mpdu {
        uint8_t *fr;
        unsigned tries;
        bool got;
    } q[AGG_MAX];
    for (unsigned i = 0; i < na; i++) {
        q[i].fr = malloc(rc->len);
        rng_bytes(&frng, q[i].fr, rc->len);
        q[i].tries = 0;
        q[i].got = false;
    }
    uint8_t ack[BA_LEN];
    double t = 0, t_tx = 0;
    unsigned cw = CW_MIN, retry = 0, last = 0;
    double fs = g->fs;
    size_t rlen = na > 1 ? BA_LEN : ACK_LEN;
    while (t < rc->time) {
        /* access: DIFS and backoff */
        t += T_DIFS + T_SLOT * (double)rng_range(&brng, 0, cw);
        double x;
        fart_cf32_t h0 = chan_at(ch, t, &x);
        double snr_true = x + 10 * log10(crealf(h0 * conjf(h0)) + 1e-12);
        unsigned pi = choose(&s, cb, g->n, rc->len, rc->loss_db, snr_true,
                             retry, last);
        last = pi;
        double td = airtime(&k, pi, rc->len) / fs;
        struct fart_phy_rx_meta m;
        memset(&m, 0, sizeof(m));
        bool any_ok = false;
        for (unsigned i = 0; i < na; i++) {
            if (i)
                t += T_AGG_GAP;
            /* gain at the middle of the burst */
            fart_cf32_t h = chan_at(ch, t + td / 2, &x);
            double nv = pow(10.0, -x / 10.0);
            /* --ir: retransmission k has RV k mod 4 */
            fart_phy_set_tx_rv(k.tx[pi], opt_ir ? q[i].tries % 4u : 0u);
            bool ok = send(&k, pi, q[i].fr, rc->len, h, nv, &m, NULL);
            q[i].tries++;
            res.attempts++;
            res.air[pi] += td;
            t += td;
            t_tx += td;
            if (ok && !q[i].got) {
                q[i].got = true;
                res.delivered++;
            }
            any_ok |= ok;
        }
        bool acked = false;
        if (any_ok || na > 1) {
            /* the receiver answers when it got a frame (stop and wait)
             * or always (BLOCK_ACK after the aggregate) */
            rng_bytes(&frng, ack, sizeof(ack));
            t += T_GAP;
            double tk = airtime(&k, 0, rlen) / fs;
            fart_cf32_t ha = chan_at(ch, t + tk / 2, &x);
            acked = send(&k, 0, ack, rlen, ha, pow(10.0, -x / 10.0), NULL,
                         NULL);
            t += tk;
            if (!acked)
                t += T_ACKTO - T_GAP - tk;
        } else {
            t += T_ACKTO;
        }
        /* rule feedback: the report of the last MPDU; for an aggregate
         * "acked" means that the last MPDU came */
        bool fb_ok = acked && q[na - 1].got && any_ok;
        feedback(&s, cb, g->n, pi, na > 1 ? fb_ok : acked, &m);
        if (acked)
            res.acked++;
        bool all = true;
        for (unsigned i = 0; i < na; i++) {
            bool done = acked && q[i].got;
            if (!done && q[i].tries > RETRY_LIMIT) {
                if (!q[i].got)
                    res.dropped++;
                done = true;
            }
            if (done) {
                rng_bytes(&frng, q[i].fr, rc->len);
                q[i].tries = 0;
                q[i].got = false;
            } else {
                all = false;
            }
        }
        /* the lost MPDUs go first in the next aggregate */
        struct mpdu tmp[AGG_MAX];
        unsigned o = 0;
        for (unsigned i = 0; i < na; i++)
            if (q[i].tries)
                tmp[o++] = q[i];
        for (unsigned i = 0; i < na; i++)
            if (!q[i].tries)
                tmp[o++] = q[i];
        memcpy(q, tmp, sizeof(q[0]) * na);
        if (acked && (na > 1 || all)) {
            cw = CW_MIN;
            retry = q[0].tries;   /* 0 unless an MPDU is still missing */
        } else {
            cw = cw * 2 + 1 > CW_MAX ? CW_MAX : cw * 2 + 1;
            retry = q[0].tries;
            if (!q[0].tries)
                cw = CW_MIN;
        }
    }
    for (unsigned i = 0; i < na; i++)
        free(q[i].fr);
    res.rx_us = k.rx_bursts ? 1e6 * k.rx_cpu / k.rx_bursts : NAN;
    fart_phy_get_harq_stats(k.rx, &res.hs);
    res.goodput = 8.0 * rc->len * res.delivered / t / 1000.0;
    double e = rc->p_base * t + rc->p_tx * t_tx;
    res.epb = res.delivered ? e / (8.0 * rc->len * res.delivered) * 1e6 : NAN;
    link_close(&k);
    return res;
}

/* ---------------------------------------------------------------- */

static int parse_rules(const char *s, const struct grp *g, struct rule *r)
{
    int n = 0;
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", s);
    for (char *tok = strtok(buf, ","); tok && n < 16; tok = strtok(NULL, ",")) {
        struct rule *x = &r[n];
        memset(x, 0, sizeof(*x));
        snprintf(x->name, sizeof(x->name), "%s", tok);
        if (strncmp(tok, "fixed:", 6) == 0) {
            unsigned id = (unsigned)atoi(tok + 6);
            bool f = false;
            for (unsigned i = 0; i < g->n; i++)
                if (g->id[i] == id) {
                    x->fixed = i;
                    f = true;
                }
            if (!f)
                return -1;
            x->kind = R_FIXED;
        } else if (!strcmp(tok, "arf")) {
            x->kind = R_ARF;
        } else if (!strncmp(tok, "snr", 3) && strspn(tok + 3, "-vh") ==
                       strlen(tok + 3)) {
            x->kind = R_SNR;
            x->spread = strchr(tok + 3, 'v') != NULL;
            x->hold = strchr(tok + 3, 'h') != NULL;
        } else if (!strncmp(tok, "softrate", 8) &&
                   strspn(tok + 8, "-vh") == strlen(tok + 8)) {
            x->kind = R_SOFT;
            x->spread = strchr(tok + 8, 'v') != NULL;
            x->hold = strchr(tok + 8, 'h') != NULL;
        } else if (!strcmp(tok, "oracle")) {
            x->kind = R_ORACLE;
        } else {
            return -1;
        }
        n++;
    }
    return n;
}

int main(int argc, char **argv)
{
    struct grp g = { "110k", { 7, 8, 9, 10, 11, 12, 13 }, 7, 250000 };
    struct run_cfg rc = { .len = 1500, .time = 120, .loss_db = 3.0,
                          .p_base = 1.8, .p_tx = 3.0, .seed = 1 };
    unsigned cal_frames = 150;
    double fd = 2.0, kf = 3.0;
    const char *rules_s = NULL;
    bool dump_cal = false;
    const char *cal_file = NULL;
    static const struct option lo[] = {
        { "group", 1, 0, 'g' }, { "len", 1, 0, 'l' }, { "time", 1, 0, 't' },
        { "seed", 1, 0, 's' }, { "cal-frames", 1, 0, 'c' },
        { "fd", 1, 0, 'f' }, { "k", 1, 0, 'k' }, { "loss-db", 1, 0, 'd' },
        { "rules", 1, 0, 'r' }, { "p-base", 1, 0, 'b' }, { "p-tx", 1, 0, 'x' },
        { "dump-cal", 0, 0, 'D' }, { "cal", 1, 0, 'C' },
        { "harq", 0, 0, 'H' }, { "ir", 0, 0, 'I' }, { "agg", 1, 0, 'A' },
        { 0, 0, 0, 0 }
    };
    int o;
    while ((o = getopt_long(argc, argv, "", lo, NULL)) != -1) {
        switch (o) {
        case 'g':
            if (!strcmp(optarg, "25k")) {
                g = (struct grp){ "25k", { 2, 3, 4, 5, 6 }, 5, 62500 };
            } else if (strcmp(optarg, "110k")) {
                fprintf(stderr, "--group 25k|110k\n");
                return 2;
            }
            break;
        case 'l': rc.len = (size_t)atoi(optarg); break;
        case 't': rc.time = atof(optarg); break;
        case 's': rc.seed = strtoull(optarg, NULL, 0); break;
        case 'c': cal_frames = (unsigned)atoi(optarg); break;
        case 'f': fd = atof(optarg); break;
        case 'k': kf = atof(optarg); break;
        case 'd': rc.loss_db = atof(optarg); break;
        case 'r': rules_s = optarg; break;
        case 'b': rc.p_base = atof(optarg); break;
        case 'x': rc.p_tx = atof(optarg); break;
        case 'D': dump_cal = true; break;
        case 'C': cal_file = optarg; break;
        case 'H': opt_harq = true; break;
        case 'I': opt_ir = true; break;
        case 'A': opt_agg = (unsigned)atoi(optarg); break;
        default: return 2;
        }
    }
    struct chan ch;
    memset(&ch, 0, sizeof(ch));
    ch.fd = fd;
    ch.kf = kf;
    ch.dur = rc.time;
    if (optind < argc && !strcmp(argv[optind], "static") && optind + 1 < argc) {
        ch.kind = 0;
        ch.s0 = atof(argv[optind + 1]);
    } else if (optind < argc && !strcmp(argv[optind], "walk") &&
               optind + 1 < argc) {
        ch.kind = 1;
        ch.s0 = atof(argv[optind + 1]);
    } else if (optind < argc && !strcmp(argv[optind], "away") &&
               optind + 2 < argc) {
        ch.kind = 2;
        ch.s0 = atof(argv[optind + 1]);
        ch.s1 = atof(argv[optind + 2]);
    } else {
        fprintf(stderr, "scenario: static S | walk S | away A B\n");
        return 2;
    }
    chan_init(&ch, rc.seed * 31337u + 1u);
    char defr[160];
    int dl = 0;
    for (unsigned i = 0; i < g.n; i++)
        dl += snprintf(defr + dl, sizeof(defr) - (size_t)dl, "fixed:%u,",
                       g.id[i]);
    snprintf(defr + dl, sizeof(defr) - (size_t)dl,
             "arf,snr,softrate,snr-v,softrate-v,oracle");
    struct rule rules[16];
    int nr = parse_rules(rules_s ? rules_s : defr, &g, rules);
    if (nr <= 0) {
        fprintf(stderr, "bad --rules\n");
        return 2;
    }

    /* calibration with its own seed */
    static struct cal cb;
    {
        struct link k;
        link_open(&k, &g, 0xCA1Bull + rc.len);
        /* --cal FILE: the table of an earlier run with the same group,
         * length and calibration frames (binary, this build only) */
        FILE *cf = cal_file ? fopen(cal_file, "rb") : NULL;
        if (!cf || fread(&cb, sizeof(cb), 1, cf) != 1) {
            calibrate(&cb, &k, rc.len, cal_frames, 0xCA1B0000ull + rc.len);
            if (cal_file) {
                FILE *w = fopen(cal_file, "wb");
                if (w) {
                    fwrite(&cb, sizeof(cb), 1, w);
                    fclose(w);
                }
            }
        }
        if (cf)
            fclose(cf);
        for (unsigned i = 0; i < g.n; i++)
            cb.t_data[i] = airtime(&k, i, rc.len) / (double)g.fs;
        cb.t_ack = airtime(&k, 0, ACK_LEN) / (double)g.fs;
        link_close(&k);
    }
    if (dump_cal) {
        printf("# calibration: channel SNR (full scale over noise per "
               "sample), per profile: PER, mean log10 BER estimate, mean "
               "SNR estimate\nsnr");
        for (unsigned i = 0; i < g.n; i++)
            printf(",per%u,lber%u,snr%u", g.id[i], g.id[i], g.id[i]);
        printf("\n");
        for (int j = 0; j < CAL_N; j++) {
            printf("%.1f", cal_x(j));
            for (unsigned i = 0; i < g.n; i++)
                printf(",%.4f,%.3f,%.2f", cb.per[i][j], cb.lber[i][j],
                       cb.snr[i][j]);
            printf("\n");
        }
    }
    printf("# fart-ratesim: group %s, MPDU %zu B, %.0f s, seed %llu, "
           "scenario %s %.1f %.1f, fd %.1f Hz, K %.1f, loss %.1f dB, "
           "power %.1f W + %.1f W keyed, harq %s, aggregate %u\n",
           g.name, rc.len, rc.time,
           (unsigned long long)rc.seed,
           ch.kind == 0 ? "static" : ch.kind == 1 ? "walk" : "away", ch.s0,
           ch.s1, fd, kf, rc.loss_db, rc.p_base, rc.p_tx,
           opt_ir ? "ir" : opt_harq ? "chase" : "off", opt_agg);
    printf("rule,goodput_kbps,delivered,dropped,attempts,acked,uj_per_bit");
    for (unsigned i = 0; i < g.n; i++)
        printf(",air_p%u", g.id[i]);
    printf(",rx_us_burst,combined,recovered,not_kept,harq_kib\n");
    for (int i = 0; i < nr; i++) {
        struct result r = run_rule(&rules[i], &cb, &g, &ch, &rc);
        double at = 0;
        for (unsigned q = 0; q < g.n; q++)
            at += r.air[q];
        printf("%s,%.1f,%u,%u,%u,%u,%.2f", rules[i].name, r.goodput,
               r.delivered, r.dropped, r.attempts, r.acked, r.epb);
        for (unsigned q = 0; q < g.n; q++)
            printf(",%.2f", at > 0 ? r.air[q] / at : 0.0);
        printf(",%.0f,%llu,%llu,%llu,%.0f\n", r.rx_us,
               (unsigned long long)r.hs.combined,
               (unsigned long long)r.hs.recovered,
               (unsigned long long)r.hs.not_kept, r.hs.mem_bytes / 1024.0);
        fflush(stdout);
    }
    return 0;
}
