/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fart-fectest: measurements of the payload coding and of the link
 * quality functions of the burst PHY.
 *
 *   code     the codes alone on BPSK with white noise: frame error rate
 *            of the LDPC code and of the convolutional code (K = 7) for
 *            one frame length, the Es/N0 at the target error rate, the
 *            normal approximation of the finite length bound, and the
 *            time of the decoders
 *   softber  the bit error rate estimate of the receiver against the
 *            true bit error rate, burst by burst (calibration).
 *            --part 1: only the table for each Es/N0; --part 2: only
 *            the calibration curve
 *   harq     frames that decode after 1, 2 and 3 transmissions, with
 *            and without Chase combining in the receiver. With --ir the
 *            sender cycles the redundancy version and the second
 *            receiver combines with incremental redundancy
 *   hdr      bursts that the detector finds, and bursts whose PHY header
 *            decodes, of all bursts sent
 *
 * softber, harq and hdr take --code conv|ldpc: the code of the payload
 * (fart_phy_set_code()); the default is the code of the profile. All random processes come from --seed. The
 * channel of softber, harq and hdr is the one of fart-phytest: white
 * noise, Es/N0 per symbol.
 */
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "crc.h"
#include "fart/mac.h"
#include "ldpc.h"
#include "payload.h"
#include "phy_test_util.h"

struct opts {
    unsigned profile, frames, tx, part;
    bool ir;                    /* harq: incremental redundancy */
    int code;                   /* FART_PHY_CODE_*, -1 = of the profile */
    size_t len;
    double from, to, step, target;
    uint64_t seed;
};

static double cpu_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static double rng_gauss(uint64_t *s)
{
    return sqrt(-2.0 * log(rng_unit(s))) * cos(2.0 * M_PI * rng_unit(s));
}

/* ------------------------------------------------------------------ */
/* code: BPSK, white noise                                             */

static double qfunc_inv(double p)
{
    double lo = -10, hi = 10;
    for (int i = 0; i < 80; i++) {
        double mid = 0.5 * (lo + hi);
        if (0.5 * erfc(mid / M_SQRT2) > p)
            lo = mid;
        else
            hi = mid;
    }
    return 0.5 * (lo + hi);
}

/* Capacity and dispersion (bits) of BPSK with white noise at Es/N0
 * (linear): the mean and the variance of 1 - log2(1 + e^-L), L the LLR
 * of a bit, which is Gaussian with the mean 4 Es/N0 and the variance
 * 8 Es/N0. */
static void biawgn(double esn0, double *cap, double *disp)
{
    double mu = 4.0 * esn0, sd = sqrt(8.0 * esn0), m1 = 0, m2 = 0;
    const int n = 4000;
    for (int i = 0; i < n; i++) {
        double x = -10.0 + 20.0 * (i + 0.5) / n;
        double w = exp(-0.5 * x * x) / sqrt(2.0 * M_PI) * 20.0 / n;
        double l = mu + sd * x;
        double v = 1.0 - (l > -30 ? log1p(exp(-l)) : -l) / M_LN2;
        m1 += w * v;
        m2 += w * v * v;
    }
    *cap = m1;
    *disp = m2 - m1 * m1;
}

/* Es/N0 (dB) at which the normal approximation gives the frame error
 * rate eps for k information bits in n channel bits. */
static double bound_esn0_db(double k, double n, double eps)
{
    double lo = -10, hi = 15, qi = qfunc_inv(eps);
    for (int i = 0; i < 60; i++) {
        double mid = 0.5 * (lo + hi), c, v;
        biawgn(pow(10.0, mid / 10.0), &c, &v);
        double r = c - sqrt(v / n) * qi + log2(n) / (2.0 * n);
        if (r < k / n)
            lo = mid;
        else
            hi = mid;
    }
    return 0.5 * (lo + hi);
}

struct code {
    const char *name;
    int ldpc;           /* enum fart_ldpc_rate, or 0 */
    int fec;            /* FART_PHY_FEC_* of the convolutional code */
};

struct code_run {
    fart_ldpc_t *ldpc;
    struct fart_ldpc_plan pl;
    fart_payload_t *pay;
    size_t len, nbits;
    uint8_t *msg, *dec, *enc, *soft;
    int8_t *llr;
};

/* Frame error rate at Es/N0 es (dB). The frame is len bytes + CRC-32. */
static double code_fer(struct code_run *r, const struct code *c, double es,
                       unsigned frames, uint64_t *s, double *t_dec)
{
    double sigma = sqrt(0.5 / pow(10.0, es / 10.0));
    unsigned bad = 0;
    double t = 0;
    for (unsigned f = 0; f < frames; f++) {
        rng_bytes(s, r->msg, r->len);
        if (c->ldpc) {
            uint32_t key = fart_crc32(r->msg, r->len);
            for (int i = 0; i < 4; i++)
                r->msg[r->len + i] = (uint8_t)(key >> (24 - 8 * i));
            fart_ldpc_encode(r->ldpc, &r->pl, r->msg, r->enc);
        } else {
            fart_payload_encode(r->pay, c->fec, r->msg, r->len, r->enc);
        }
        for (size_t i = 0; i < r->nbits; i++) {
            unsigned b = (r->enc[i >> 3] >> (7u - (i & 7u))) & 1u;
            double y = (b ? 1.0 : -1.0) + sigma * rng_gauss(s);
            /* soft bit of the receivers: 6 steps for one unit of LLR */
            double v = 127.5 + 6.0 * 2.0 * y / (sigma * sigma);
            r->soft[i] = v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v;
            int l = 127 - (int)r->soft[i];
            r->llr[i] = (int8_t)(l < -127 ? -127 : l);
        }
        double t0 = cpu_now();
        bool ok;
        if (c->ldpc) {
            fart_ldpc_decode(r->ldpc, &r->pl, r->llr, r->dec, NULL, NULL);
            ok = memcmp(r->dec, r->msg, r->len + 4) == 0;
        } else {
            ok = fart_payload_decode(r->pay, c->fec, r->soft, r->len,
                                     r->dec) == 1 &&
                 memcmp(r->dec, r->msg, r->len) == 0;
        }
        t += cpu_now() - t0;
        bad += !ok;
    }
    if (t_dec)
        *t_dec = t / frames;
    return (double)bad / frames;
}

static void cmd_code(const struct opts *o)
{
    static const struct code codes[] = {
        { "conv-k7-r12", 0, FART_PHY_FEC_CONV_R12 },
        { "conv-k7-r34", 0, FART_PHY_FEC_CONV_R34 },
        { "ldpc-r12", FART_LDPC_R12, 0 },
        { "ldpc-r34", FART_LDPC_R34, 0 },
    };
    printf("# fart-fectest code: frame %zu B + CRC-32, BPSK, %u frames/point, "
           "target %.3g, seed %llu, vector kernel %d\n", o->len, o->frames,
           o->target, (unsigned long long)o->seed,
           fart_ldpc_kern_have_vector());
    printf("code,len,info_bits,coded_bits,rate,esn0_db,ebn0_db,bound_esn0_db,"
           "gap_db,dec_us,dec_portable_us,dec_mbit_s\n");
    for (size_t ci = 0; ci < sizeof(codes) / sizeof(codes[0]); ci++) {
        const struct code *c = &codes[ci];
        struct code_run r;
        memset(&r, 0, sizeof(r));
        r.len = o->len;
        size_t k = 8u * (o->len + 4u);
        if (c->ldpc) {
            r.ldpc = fart_ldpc_create();
            fart_ldpc_plan(k, c->ldpc, &r.pl);
            r.nbits = r.pl.tx_bits;
        } else {
            r.pay = fart_payload_create(o->len);
            r.nbits = 8u * fart_payload_bytes(c->fec, o->len);
        }
        r.msg = malloc(o->len + 8);
        r.dec = malloc(o->len + 8);
        r.enc = malloc(r.nbits / 8 + 8);
        r.soft = malloc(r.nbits + 8);
        r.llr = malloc(r.nbits + 8);
        /* walk up in steps of 0.25 dB, interpolate log(FER) */
        double prev_es = NAN, prev = 1.0, res = NAN, t_dec = NAN;
        for (double es = o->from; es <= o->to + 1e-9; es += 0.25) {
            uint64_t s = o->seed * 7919u + ci * 131u +
                         (uint64_t)((es + 100) * 100);
            double td, fer = code_fer(&r, c, es, o->frames, &s, &td);
            if (fer <= o->target) {
                double fl = 0.3 / o->frames, p1 = fer > fl ? fer : fl;
                res = prev_es == prev_es && prev > o->target
                          ? prev_es + (es - prev_es) *
                                (log(prev) - log(o->target)) /
                                (log(prev) - log(p1))
                          : es;
                t_dec = td;
                break;
            }
            prev = fer;
            prev_es = es;
        }
        double t_port = NAN;
        if (c->ldpc && res == res) {
            uint64_t s = o->seed + 5;
            fart_ldpc_set_portable(r.ldpc, true);
            code_fer(&r, c, ceil(res * 4) / 4,
                     o->frames > 200 ? 200 : o->frames, &s, &t_port);
        }
        double rate = (double)k / r.nbits;
        double bnd = bound_esn0_db((double)k, (double)r.nbits, o->target);
        printf("%s,%zu,%zu,%zu,%.3f,%.2f,%.2f,%.2f,%.2f,%.1f,%.1f,%.1f\n",
               c->name, o->len, k, r.nbits, rate, res,
               res - 10 * log10(rate), bnd, res - bnd, t_dec * 1e6,
               t_port * 1e6, k / t_dec / 1e6);
        fflush(stdout);
        fart_payload_destroy(r.pay);
        fart_ldpc_destroy(r.ldpc);
        free(r.msg);
        free(r.dec);
        free(r.enc);
        free(r.soft);
        free(r.llr);
    }
}

/* ------------------------------------------------------------------ */
/* A link: one transmitter, one or two receivers, white noise          */

struct rx_state {
    fart_phy_t *phy;
    const uint8_t *sent;        /* frame on air, for the true error rate */
    size_t sent_len;
    int events;
    bool crc_ok, match, harq;
    float ber, ber_post;
    double true_ber;
    double rx_time;             /* CPU time of receive() for the burst, s */
};

static void rx_cb(void *user, const uint8_t *frame, size_t len,
                  const struct fart_phy_rx_meta *m)
{
    struct rx_state *r = user;
    r->events++;
    r->crc_ok = m->crc_ok;
    r->match = m->crc_ok && len == r->sent_len &&
               memcmp(frame, r->sent, len) == 0;
    r->harq = m->harq;
    r->ber = m->ber_valid ? m->ber : NAN;
    r->ber_post = m->ber_valid ? m->ber_post : NAN;
    r->true_ber = fart_phy_true_ber(r->phy, r->sent, r->sent_len);
}

struct link {
    const struct fart_phy_profile *pr;
    struct rx_state rx[2];
    unsigned nrx;
    fart_cf32_t *buf;
    size_t cap;
    fart_sample_t t;
};

static const char *code_name(int code)
{
    return code == FART_PHY_CODE_LDPC ? "ldpc" : "conv";
}

static void link_open(struct link *l, unsigned id, unsigned nrx, size_t len,
                      int code)
{
    memset(l, 0, sizeof(*l));
    l->pr = fart_phy_profile_get(id);
    if (!l->pr) {
        fprintf(stderr, "profile %u: not a burst profile\n", id);
        exit(2);
    }
    l->nrx = nrx;
    for (unsigned i = 0; i < nrx; i++) {
        struct fart_phy_config cfg = { .sample_rate = 0, .profile = id,
                                       .rx_cb = rx_cb, .rx_user = &l->rx[i] };
        l->rx[i].phy = fart_phy_create(&cfg);
        if (!l->rx[i].phy)
            exit(1);
        if (code >= 0 && fart_phy_set_code(l->rx[i].phy, code) != 0) {
            fprintf(stderr, "profile %u: no code %s\n", id, code_name(code));
            exit(2);
        }
    }
    fart_phy_t *p = l->rx[0].phy;
    l->cap = p->ops->airtime(p, len) + 500u * l->pr->k + 64u;
    l->buf = malloc(l->cap * sizeof(*l->buf));
}

static void link_close(struct link *l)
{
    for (unsigned i = 0; i < l->nrx; i++)
        l->rx[i].phy->ops->destroy(l->rx[i].phy);
    free(l->buf);
}

/* One burst with the frame at Es/N0 es (dB) to all receivers. */
static void link_send(struct link *l, const uint8_t *frame, size_t len,
                      double es, uint64_t *s)
{
    fart_phy_t *p = l->rx[0].phy;
    size_t a = p->ops->airtime(p, len);
    size_t gap = rng_range(s, 100, 400) * l->pr->k, n = gap + a + 64u;
    double var = fart_phy_profile_symbol_energy(l->pr->id) /
                 pow(10.0, es / 10.0);
    memset(l->buf, 0, n * sizeof(*l->buf));
    p->ops->modulate(p, frame, len, l->buf + gap, a);
    add_awgn(s, l->buf, n, var);
    for (unsigned i = 0; i < l->nrx; i++) {
        struct rx_state *r = &l->rx[i];
        r->sent = frame;
        r->sent_len = len;
        r->events = 0;
        r->crc_ok = r->match = r->harq = false;
        double t0 = cpu_now();
        for (size_t off = 0; off < n; off += 4096)
            r->phy->ops->receive(r->phy, l->buf + off,
                                 n - off < 4096 ? n - off : 4096, l->t + off);
        r->rx_time = cpu_now() - t0;
    }
    l->t += n;
}

/* ------------------------------------------------------------------ */
/* softber                                                             */

struct sb_pt {
    double tr, est;
    bool ok;
};

static int cmp_d(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static void cmd_softber(const struct opts *o)
{
    struct link l;
    link_open(&l, o->profile, 1, o->len, o->code);
    uint8_t *fr = malloc(o->len);
    size_t cap = (size_t)((o->to - o->from) / o->step + 2) * o->frames, np = 0;
    struct sb_pt *pt = malloc(cap * sizeof(*pt));
    printf("# fart-fectest softber: profile %u %s, code %s, MPDU %zu B, %u "
           "frames/point, seed %llu\n", o->profile, l.pr->name,
           code_name(fart_phy_get_code(l.rx[0].phy)), o->len, o->frames,
           (unsigned long long)o->seed);
    bool p1 = o->part != 2, p2 = o->part != 1;
    if (p1) {
        printf("# part 1: for each Es/N0. ber_true and ber_est: means over "
               "the bursts whose header decoded;\n# rms_log10: RMS of "
               "log10(estimate / true) of the bursts with a true value above "
               "0\n");
        printf("esn0_db,bursts,crc_ok,ber_true,ber_est,ratio,rms_log10,"
               "ber_post_ok,ber_post_fail\n");
    }
    for (double es = o->from; es <= o->to + 1e-9; es += o->step) {
        uint64_t s = rng_point_seed(o->seed, es);
        double st = 0, se = 0, sl = 0, pok = 0, pfail = 0;
        unsigned n = 0, nok = 0, nl = 0, npok = 0, npfail = 0;
        for (unsigned f = 0; f < o->frames; f++) {
            rng_bytes(&s, fr, o->len);
            link_send(&l, fr, o->len, es, &s);
            const struct rx_state *r = &l.rx[0];
            if (!r->events || !(r->ber == r->ber) ||
                !(r->true_ber == r->true_ber))
                continue;
            n++;
            nok += r->match;
            st += r->true_ber;
            se += r->ber;
            if (r->true_ber > 0 && r->ber > 0) {
                double d = log10(r->ber / r->true_ber);
                sl += d * d;
                nl++;
            }
            if (r->ber_post == r->ber_post) {
                if (r->match) {
                    pok += r->ber_post;
                    npok++;
                } else {
                    pfail += r->ber_post;
                    npfail++;
                }
            }
            if (np < cap)
                pt[np++] = (struct sb_pt){ r->true_ber, r->ber, r->match };
        }
        if (p1)
            printf("%.1f,%u,%u,%.5f,%.5f,%.3f,%.3f,%.2e,%.2e\n", es, n, nok,
                   n ? st / n : NAN, n ? se / n : NAN, st > 0 ? se / st : NAN,
                   nl ? sqrt(sl / nl) : NAN, npok ? pok / npok : NAN,
                   npfail ? pfail / npfail : NAN);
        fflush(stdout);
    }
    if (!p2)
        np = 0;
    /* calibration curve: bursts in classes of the true value */
    if (p2) {
        printf("# part 2: bursts in classes of the true bit error rate (8 "
               "classes per decade)\n");
        printf("ber_true,bursts,crc_ok,ber_est_median,ber_est_p10,"
               "ber_est_p90\n");
    }
    double *v = malloc((np + 1) * sizeof(*v));
    for (int b = -32; b < 0; b++) {
        double lo = pow(10.0, b / 8.0), hi = pow(10.0, (b + 1) / 8.0);
        size_t n = 0, nok = 0;
        double st = 0;
        for (size_t i = 0; i < np; i++)
            if (pt[i].tr >= lo && pt[i].tr < hi) {
                v[n++] = pt[i].est;
                st += pt[i].tr;
                nok += pt[i].ok;
            }
        if (n < 20)
            continue;
        qsort(v, n, sizeof(*v), cmp_d);
        printf("%.5f,%zu,%zu,%.5f,%.5f,%.5f\n", st / n, n, nok, v[n / 2],
               v[n / 10], v[n - 1 - n / 10]);
    }
    free(v);
    free(pt);
    free(fr);
    link_close(&l);
}

/* ------------------------------------------------------------------ */
/* harq                                                                */

static void cmd_harq(const struct opts *o)
{
    struct link l;
    link_open(&l, o->profile, 2, o->len, o->code);
    uint8_t mask[16];
    size_t mlen = fart_mac_harq_mask(mask, sizeof(mask));
    struct fart_phy_harq_config hc = { .entries = 8, .timeout_ms = 0,
                                       .min_len = 0, .mask = mask,
                                       .mask_len = mlen, .ir = o->ir };
    if (fart_phy_set_harq(l.rx[1].phy, &hc) != 0)
        exit(1);
    struct fart_phy_harq_stats hm;
    fart_phy_get_harq_stats(l.rx[1].phy, &hm);
    uint8_t *fr = malloc(o->len);
    unsigned ntx = o->tx < 1 ? 1 : o->tx > 8 ? 8 : o->tx;
    printf("# fart-fectest harq: profile %u %s, code %s, MPDU %zu B, %u "
           "frames/point, up to %u transmissions, seed %llu\n", o->profile,
           l.pr->name, code_name(fart_phy_get_code(l.rx[0].phy)), o->len,
           o->frames, ntx,
           (unsigned long long)o->seed);
    printf("# harq memory %llu bytes (8 entries for the longest frame of "
           "the profile)\n", (unsigned long long)hm.mem_bytes);
    printf("# %s: transmission n has the redundancy version %s\n",
           o->ir ? "incremental redundancy" : "Chase combining",
           o->ir ? "n mod 4 (cc columns: IR receiver)" : "0");
    printf("# okN: share of the frames that decoded in at most N "
           "transmissions. Columns plain (no combining) and cc (Chase "
           "combining).\n"
           "# A retransmission has the retry flag and another duration "
           "field, as in an aggregate.\n");
    printf("esn0_db,frames");
    for (unsigned k = 1; k <= ntx; k++)
        printf(",ok%u_plain,ok%u_cc", k, k);
    printf(",tx_mean_plain,tx_mean_cc,combined,recovered,rx_us_plain,"
           "rx_us_combined\n");
    for (double es = o->from; es <= o->to + 1e-9; es += o->step) {
        uint64_t s = rng_point_seed(o->seed, es);
        unsigned ok[2][8];
        double txs[2] = { 0, 0 };
        memset(ok, 0, sizeof(ok));
        struct fart_phy_harq_stats h0, h1, hb;
        /* CPU time of receive() for one burst: the receiver without
         * combining, and the other one for the bursts that it combined */
        double t_plain = 0, t_comb = 0;
        unsigned n_plain = 0, n_comb = 0;
        fart_phy_get_harq_stats(l.rx[1].phy, &h0);
        for (unsigned f = 0; f < o->frames; f++) {
            rng_bytes(&s, fr, o->len);
            fr[0] = 0x00;       /* DATA */
            bool done[2] = { false, false };
            for (unsigned k = 0; k < ntx && !(done[0] && done[1]); k++) {
                /* the fields of a frame of an aggregate that change */
                fr[1] = (uint8_t)(0x40u | (k ? 0x01u : 0u) |
                                  (rng_next(&s) & 1u ? 0x80u : 0u));
                if (o->len > 9) {
                    fr[8] = (uint8_t)rng_next(&s);
                    fr[9] = (uint8_t)rng_next(&s);
                }
                fart_phy_get_harq_stats(l.rx[1].phy, &hb);
                if (o->ir)
                    fart_phy_set_tx_rv(l.rx[0].phy, k % 4u);
                link_send(&l, fr, o->len, es, &s);
                fart_phy_get_harq_stats(l.rx[1].phy, &h1);
                t_plain += l.rx[0].rx_time;
                n_plain++;
                if (h1.combined != hb.combined) {
                    t_comb += l.rx[1].rx_time;
                    n_comb++;
                }
                for (unsigned i = 0; i < 2; i++) {
                    if (done[i])
                        continue;
                    txs[i] += 1;
                    if (l.rx[i].match) {
                        done[i] = true;
                        for (unsigned j = k; j < ntx; j++)
                            ok[i][j]++;
                    }
                }
            }
        }
        fart_phy_get_harq_stats(l.rx[1].phy, &h1);
        printf("%.1f,%u", es, o->frames);
        for (unsigned k = 0; k < ntx; k++)
            printf(",%.4f,%.4f", (double)ok[0][k] / o->frames,
                   (double)ok[1][k] / o->frames);
        printf(",%.3f,%.3f,%llu,%llu,%.0f,%.0f\n", txs[0] / o->frames,
               txs[1] / o->frames,
               (unsigned long long)(h1.combined - h0.combined),
               (unsigned long long)(h1.recovered - h0.recovered),
               n_plain ? 1e6 * t_plain / n_plain : NAN,
               n_comb ? 1e6 * t_comb / n_comb : NAN);
        fflush(stdout);
    }
    free(fr);
    link_close(&l);
}

/* ------------------------------------------------------------------ */
/* hdr                                                                 */

static void cmd_hdr(const struct opts *o)
{
    struct link l;
    link_open(&l, o->profile, 1, o->len, o->code);
    uint8_t *fr = malloc(o->len);
    printf("# fart-fectest hdr: profile %u %s, code %s, MPDU %zu B, %u "
           "frames/point, seed %llu\n", o->profile, l.pr->name,
           code_name(fart_phy_get_code(l.rx[0].phy)), o->len, o->frames,
           (unsigned long long)o->seed);
    printf("esn0_db,frames,detected,header_ok,header_miss,crc_ok\n");
    for (double es = o->from; es <= o->to + 1e-9; es += o->step) {
        uint64_t s = rng_point_seed(o->seed, es);
        struct fart_phy_stats a, b;
        fart_phy_get_stats(l.rx[0].phy, &a);
        unsigned hdr = 0, ok = 0;
        for (unsigned f = 0; f < o->frames; f++) {
            rng_bytes(&s, fr, o->len);
            link_send(&l, fr, o->len, es, &s);
            hdr += l.rx[0].events > 0;
            ok += l.rx[0].match;
        }
        fart_phy_get_stats(l.rx[0].phy, &b);
        printf("%.1f,%u,%llu,%u,%.4f,%u\n", es, o->frames,
               (unsigned long long)(b.detected - a.detected), hdr,
               1.0 - (double)hdr / o->frames, ok);
        fflush(stdout);
    }
    free(fr);
    link_close(&l);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s code|softber|harq|hdr [--profile N] "
                        "[--len B] [--frames N] [--from DB] [--to DB] "
                        "[--step DB] [--target P] [--tx N] [--part N] "
                        "[--code conv|ldpc] "
                        "[--seed N]\n",
                argv[0]);
        return 2;
    }
    struct opts o = { .profile = 1, .code = -1, .frames = 300, .tx = 3, .len = 256,
                      .from = -4, .to = 12, .step = 0.5, .target = 0.01,
                      .seed = 1 };
    static const struct option lo[] = {
        { "profile", 1, 0, 'p' }, { "frames", 1, 0, 'n' },
        { "len", 1, 0, 'l' },     { "from", 1, 0, 'f' },
        { "to", 1, 0, 't' },      { "step", 1, 0, 's' },
        { "seed", 1, 0, 'S' },    { "target", 1, 0, 'G' },
        { "tx", 1, 0, 'x' },      { "part", 1, 0, 'P' },
        { "code", 1, 0, 'c' },    { "ir", 0, 0, 'I' },
        { 0, 0, 0, 0 } };
    int ch;
    optind = 2;
    while ((ch = getopt_long(argc, argv, "", lo, NULL)) != -1) {
        switch (ch) {
        case 'p': o.profile = (unsigned)atoi(optarg); break;
        case 'n': o.frames = (unsigned)atoi(optarg); break;
        case 'l': o.len = (size_t)atoi(optarg); break;
        case 'f': o.from = atof(optarg); break;
        case 't': o.to = atof(optarg); break;
        case 's': o.step = atof(optarg); break;
        case 'S': o.seed = strtoull(optarg, NULL, 0); break;
        case 'G': o.target = atof(optarg); break;
        case 'x': o.tx = (unsigned)atoi(optarg); break;
        case 'P': o.part = (unsigned)atoi(optarg); break;
        case 'I': o.ir = true; break;
        case 'c':
            if (!strcmp(optarg, "ldpc"))
                o.code = FART_PHY_CODE_LDPC;
            else if (!strcmp(optarg, "conv"))
                o.code = FART_PHY_CODE_CONV;
            else
                return 2;
            break;
        default: return 2;
        }
    }
    if (o.len < 1 || o.len > 1600 || o.frames < 1 || o.step <= 0)
        return 2;
    if (!strcmp(argv[1], "code"))
        cmd_code(&o);
    else if (!strcmp(argv[1], "softber"))
        cmd_softber(&o);
    else if (!strcmp(argv[1], "harq"))
        cmd_harq(&o);
    else if (!strcmp(argv[1], "hdr"))
        cmd_hdr(&o);
    else
        return 2;
    return 0;
}
