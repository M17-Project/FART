/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fart-phytest dpd: the lookup table predistorter (fart/dpd.h) against a
 * measured power amplifier (a fart-pa table), over the drive of the
 * transmitter.
 *
 * The signal path is that of the LinHT: the PHY makes the burst at its
 * sample rate, the predistorter works on these samples, the DAC limits I
 * and Q each to its full scale (|I|, |Q| <= 1 / tx_level in PHY units),
 * the transceiver interpolates (here by 4, stop band 80 dB), and the PA
 * compresses the interpolated signal. The predistorter therefore can
 * only correct inside the sample rate of the PHY.
 *
 * Feedback paths for the learning (--feedback):
 *   none      no predistorter
 *   ideal     the PA output, decimated to the PHY rate, with noise at
 *             --obs-snr (default 45 dB), no other fault
 *   observer  a second station over a cable as the observation
 *             receiver: noise at --obs-snr (default 36 dB, the measured
 *             EVM floor of two LinHT units over a cable), a carrier
 *             offset of --obs-cfo Hz, a random fraction of a sample of
 *             delay, a random gain and phase, the I/Q imbalance of its
 *             receiver (0.5 dB, 1 degree); fart_dpd_align() before the
 *             learning
 *   loopback  the RF loop-back of the transceiver: the PA is not in the
 *             loop (the SX1255 sees its own TX path only)
 *   all       each of them
 *
 * Measurements on --frames bursts of --len bytes after the learning, on
 * the steady part of each burst (5 % to 95 %), at 4 times the PHY rate:
 *   pout_dbm    mean output power, 10 log10 mean|y|^2 + drive + gain
 *   papr_db     peak to mean power ratio of the output
 *   evm_db      in-band error: the output minus its least squares fit to
 *               the burst without PA, power within the 99 % bandwidth,
 *               over the power of the burst there
 *   evm_rx_db   the EVM that the PHY receiver reports (fart_phy_rx_meta,
 *               output decimated back to the PHY rate, noise -60 dB)
 *   aclr_*_db   power in the channel below / above (channel spacing
 *               --chan, default 25 kHz for the class 25k, 125 kHz for 110k), over the
 *               power in the own channel, channels of the same width
 */
#include <complex.h>
#include <getopt.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fart/dpd.h"
#include "fart/dsp.h"
#include "fart/frontend.h"
#include "fart/phy.h"

#include "dpdsim.h"

#define UP 4u

enum { FB_NONE, FB_IDEAL, FB_OBSERVER, FB_LOOPBACK, FB_N };
static const char *fb_name[FB_N] = { "none", "ideal", "observer",
                                     "loopback" };

struct dpd_opts {
    unsigned profile;
    double from, to, step;
    unsigned bins, iter, frames;
    size_t len;
    double obs_snr, obs_cfo, tx_level, chan;
    uint64_t seed;
    int feedback;           /* FB_*, or FB_N for all */
    double obs_snr_set;     /* given on the command line: NAN if not */
};

/* ------------------------------------------------------------------ */

static uint64_t rng_next(uint64_t *s)
{
    uint64_t x = *s;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return *s = x;
}

static double rng_unit(uint64_t *s)
{
    return (double)(rng_next(s) >> 11) * (1.0 / 9007199254740992.0);
}

static fart_cf32_t rng_cgauss(uint64_t *s, double var)
{
    double u = rng_unit(s), v = rng_unit(s);
    if (u < 1e-300)
        u = 1e-300;
    double r = sqrt(-var * log(u));
    return (fart_cf32_t)(r * cexp(I * 2.0 * M_PI * v));
}

/* ------------------------------------------------------------------ */

struct sim {
    const struct dpd_opts *o;
    const struct fart_pa_table *pa;
    const struct fart_phy_profile *pr;
    fart_phy_t *phy;
    size_t a;                  /* airtime of a burst, samples            */
    size_t pad;                /* zeros before and after, PHY samples    */
    size_t nb;                 /* a + 2 pad                              */
    fart_cf32_t *x, *u, *v, *w, *ref, *y, *al;
    uint8_t *fr;
    fart_fir_interp_t *ip;
    fart_fir_decim_t *dc;
    double rms;                /* mean level of a burst                  */
    /* receiver */
    double evm_sum;
    unsigned evm_n;
};

static void on_rx(void *user, const uint8_t *frame, size_t len,
                  const struct fart_phy_rx_meta *m)
{
    struct sim *s = user;
    (void)frame;
    (void)len;
    if (m->crc_ok) {
        s->evm_sum += pow(10.0, m->evm_db / 10.0);
        s->evm_n++;
    }
}

/* DAC: I and Q each at most lim */
static void dac_clip(fart_cf32_t *x, size_t n, float lim)
{
    for (size_t i = 0; i < n; i++) {
        float re = crealf(x[i]), im = cimagf(x[i]);
        if (re > lim) re = lim;
        if (re < -lim) re = -lim;
        if (im > lim) im = lim;
        if (im < -lim) im = -lim;
        x[i] = re + I * im;
    }
}

/* A new random burst in s->x (with the zeros around it). */
static void new_burst(struct sim *s, uint64_t *rs)
{
    for (size_t i = 0; i < s->o->len; i++)
        s->fr[i] = (uint8_t)rng_next(rs);
    memset(s->x, 0, s->nb * sizeof(*s->x));
    s->phy->ops->modulate(s->phy, s->fr, s->o->len, s->x + s->pad, s->a);
}

/* u (nb PHY samples) through the DAC, the interpolator and the PA at the
 * drive: w (UP nb samples). pa = false: without the PA (loop-back). */
static void tx_chain(struct sim *s, const fart_cf32_t *u, fart_cf32_t *w,
                     double drive, bool pa)
{
    memcpy(s->v, u, s->nb * sizeof(*s->v));
    dac_clip(s->v, s->nb, (float)(1.0 / s->o->tx_level));
    fart_fir_interp_reset(s->ip);
    fart_fir_interp_execute_block(s->ip, s->v, s->nb, w);
    if (pa)
        fart_pa_table_apply(s->pa, drive, w, s->nb * UP);
}

/* Learn the predistorter at one drive through the feedback path. */
static double train(struct sim *s, struct fart_rf_dpd *d, int fb,
                    double drive, uint64_t *rs)
{
    const struct dpd_opts *o = s->o;
    double nm = NAN;
    double snr = !isnan(o->obs_snr_set) ? o->obs_snr_set
               : fb == FB_OBSERVER ? 36.0 : 45.0;
    double fs = s->pr->sample_rate;
    /* the PHY full scale to the input level of the PA: where the PA gives
     * no more output, the predistorter must not drive further */
    double in_last = s->pa->in_db[s->pa->n - 1];
    float a_sat = (float)pow(10.0, (in_last - drive) / 20.0);
    float lim = (float)(0.95 / o->tx_level);
    if (a_sat < lim)
        lim = a_sat;
    fart_rf_dpd_init(d, o->bins, 1.0f, lim);
    for (unsigned it = 0; it < o->iter; it++) {
        new_burst(s, rs);
        memcpy(s->u, s->x, s->nb * sizeof(*s->u));
        fart_rf_dpd_apply(d, s->u, s->nb);
        tx_chain(s, s->u, s->w, drive, fb != FB_LOOPBACK);
        fart_fir_decim_reset(s->dc);
        fart_fir_decim_execute_block(s->dc, s->w, s->nb, s->y);
        /* the observation receiver */
        double var = s->rms * s->rms * pow(10.0, -snr / 10.0);
        fart_cf32_t g = 1.0f;
        double cfo = 0;
        if (fb == FB_OBSERVER) {
            g = (fart_cf32_t)(0.3 * cexp(I * 2.0 * M_PI * rng_unit(rs)));
            cfo = o->obs_cfo / fs;
        }
        double ph0 = 2.0 * M_PI * rng_unit(rs);
        for (size_t i = 0; i < s->nb; i++) {
            fart_cf32_t z = s->y[i] * g *
                (fart_cf32_t)cexp(I * (ph0 + 2.0 * M_PI * cfo * (double)i));
            s->y[i] = z + rng_cgauss(rs, var * crealf(g * conjf(g)));
        }
        if (fb == FB_OBSERVER) {
            /* I/Q imbalance of the receiver, 0.5 dB and 1 degree */
            struct fart_rf_impair im;
            struct fart_rf_impair_state st;
            memset(&im, 0, sizeof(im));
            im.rx_iq_gain_db = 0.5f;
            im.rx_iq_phase_deg = 1.0f;
            fart_rf_impair_init(&st, &im);
            fart_rf_impair_rx(&st, s->y, s->nb);
        }
        /* the recording starts before the burst: align it to x */
        struct fart_dpd_align_info ai;
        size_t lead = s->pad / 2;
        if (fart_dpd_align(s->x + s->pad, s->a, s->y + lead, s->nb - lead,
                           (unsigned)(s->pad), s->al, &ai) != 0)
            continue;
        nm = fart_rf_dpd_learn(d, s->x + s->pad, s->al, s->a);
        if (getenv("FART_DPD_TRACE"))
            fprintf(stderr, "%s drive %.1f it %u: nmse %.1f dB, delay %.2f, "
                    "cfo %.1f Hz\n", fb_name[fb], drive, it, nm, ai.delay,
                    ai.cfo * fs);
    }
    return nm;
}

struct meas {
    double pout_dbm, papr_db, evm_db, evm_rx_db, aclr_lo, aclr_hi;
    double nmse_db;
};

static void measure(struct sim *s, const struct fart_rf_dpd *d,
                    double drive, uint64_t *rs, struct meas *m)
{
    const struct dpd_opts *o = s->o;
    const unsigned nfft = 4096;
    double fsu = (double)s->pr->sample_rate * UP;
    double ch = o->chan > 0 ? o->chan
              : s->pr->sample_rate == 62500 ? 25000.0 : 125000.0;
    double bw = s->pr->occupied_bw_hz;
    fart_psd_t *qy = fart_psd_create(nfft, FART_PSD_BLACKMANHARRIS, nfft / 4);
    fart_psd_t *qe = fart_psd_create(nfft, FART_PSD_BLACKMANHARRIS, nfft / 4);
    fart_psd_t *qr = fart_psd_create(nfft, FART_PSD_BLACKMANHARRIS, nfft / 4);
    float *py = malloc(nfft * sizeof(float)), *pe = malloc(nfft * sizeof(float)),
          *pr = malloc(nfft * sizeof(float));
    fart_cf32_t *e = malloc(s->nb * UP * sizeof(*e));
    double psum = 0, pk = 0;
    size_t pn = 0;
    fart_sample_t t = 0;

    s->evm_sum = 0;
    s->evm_n = 0;
    s->phy->ops->rx_gap(s->phy);
    for (unsigned f = 0; f < o->frames; f++) {
        new_burst(s, rs);
        memcpy(s->u, s->x, s->nb * sizeof(*s->u));
        if (d)
            fart_rf_dpd_apply(d, s->u, s->nb);
        tx_chain(s, s->u, s->w, drive, true);
        /* the burst without PA and predistorter */
        fart_fir_interp_reset(s->ip);
        fart_fir_interp_execute_block(s->ip, s->x, s->nb, s->ref);
        size_t i0 = (s->pad + s->a / 20) * UP, i1 = (s->pad + s->a * 19 / 20) * UP;
        double complex num = 0;
        double den = 0;
        for (size_t i = i0; i < i1; i++) {
            num += (double complex)s->w[i] * conj((double complex)s->ref[i]);
            den += crealf(s->ref[i] * conjf(s->ref[i]));
        }
        fart_cf32_t g = (fart_cf32_t)(num / den);
        for (size_t i = i0; i < i1; i++) {
            double p = crealf(s->w[i] * conjf(s->w[i]));
            e[i] = s->w[i] - g * s->ref[i];
            psum += p;
            pn++;
            if (p > pk)
                pk = p;
        }
        fart_psd_write(qy, s->w + i0, (unsigned)(i1 - i0));
        fart_psd_write(qe, e + i0, (unsigned)(i1 - i0));
        for (size_t i = i0; i < i1; i++)
            e[i] = g * s->ref[i];
        fart_psd_write(qr, e + i0, (unsigned)(i1 - i0));
        /* the PHY receiver: back to its rate, gain 1, little noise */
        fart_fir_decim_reset(s->dc);
        fart_fir_decim_execute_block(s->dc, s->w, s->nb, s->y);
        double var = s->rms * s->rms * 1e-6 * crealf(g * conjf(g));
        for (size_t i = 0; i < s->nb; i++)
            s->y[i] = s->y[i] / g + rng_cgauss(rs, var);
        s->phy->ops->receive(s->phy, s->y, s->nb, t);
        t += s->nb;
    }
    fart_psd_get(qy, py);
    fart_psd_get(qe, pe);
    fart_psd_get(qr, pr);
    double df = fsu / nfft, band[3] = { 0, 0, 0 }, ein = 0, rin = 0;
    for (unsigned i = 0; i < nfft; i++) {
        double fq = ((double)i - nfft / 2.0) * df;
        int b = (int)floor(fq / ch + 0.5) + 1;
        if (b >= 0 && b < 3)
            band[b] += py[i];
        if (fabs(fq) <= bw / 2) {
            ein += pe[i];
            rin += pr[i];
        }
    }
    m->pout_dbm = 10.0 * log10(psum / (double)pn) + drive + s->pa->gain_db;
    m->papr_db = 10.0 * log10(pk / (psum / (double)pn));
    m->evm_db = 10.0 * log10(ein / rin);
    m->evm_rx_db = s->evm_n ? 10.0 * log10(s->evm_sum / s->evm_n) : NAN;
    m->aclr_lo = 10.0 * log10(band[0] / band[1]);
    m->aclr_hi = 10.0 * log10(band[2] / band[1]);
    fart_psd_destroy(qy);
    fart_psd_destroy(qe);
    fart_psd_destroy(qr);
    free(py);
    free(pe);
    free(pr);
    free(e);
}

static int run_profile(const struct dpd_opts *o,
                       const struct fart_pa_table *pa, unsigned id)
{
    struct sim s;
    memset(&s, 0, sizeof(s));
    s.o = o;
    s.pa = pa;
    s.pr = fart_phy_profile_get(id);
    if (!s.pr) {
        fprintf(stderr, "no profile %u\n", id);
        return 1;
    }
    struct fart_phy_config cfg = { .sample_rate = s.pr->sample_rate,
                                   .profile = id, .rx_cb = on_rx,
                                   .rx_user = &s };
    s.phy = fart_phy_create(&cfg);
    if (!s.phy)
        return 1;
    s.a = s.phy->ops->airtime(s.phy, o->len);
    s.pad = 256;
    s.nb = s.a + 2 * s.pad;
    s.x = calloc(s.nb, sizeof(*s.x));
    s.u = calloc(s.nb, sizeof(*s.u));
    s.v = calloc(s.nb, sizeof(*s.v));
    s.y = calloc(s.nb, sizeof(*s.y));
    s.al = calloc(s.nb, sizeof(*s.al));
    s.w = calloc(s.nb * UP, sizeof(*s.w));
    s.ref = calloc(s.nb * UP, sizeof(*s.ref));
    s.fr = calloc(o->len, 1);
    s.ip = fart_fir_interp_create(UP, 24, 80.0f);
    s.dc = fart_fir_decim_create(UP, 24, 80.0f);
    fart_fir_decim_set_scale(s.dc, 1.0f / (float)UP);
    /* mean level of a burst, PHY full scale */
    {
        uint64_t rs = o->seed ^ 0x5157ull;
        double p = 0;
        new_burst(&s, &rs);
        for (size_t i = s.pad + s.a / 20; i < s.pad + s.a * 19 / 20; i++)
            p += crealf(s.x[i] * conjf(s.x[i]));
        s.rms = sqrt(p / (double)(s.a * 9 / 10));
    }
    int f0 = o->feedback == FB_N ? 0 : o->feedback;
    int f1 = o->feedback == FB_N ? FB_N - 1 : o->feedback;
    unsigned nd = (unsigned)floor((o->to - o->from) / o->step + 1e-6) + 1;
    for (unsigned k = 0; k < nd; k++) {
        double drive = o->from + k * o->step;
        for (int fb = f0; fb <= f1; fb++) {
            struct fart_rf_dpd d;
            struct meas m;
            uint64_t rs = o->seed * 0x9E3779B97F4A7C15ull + 1 + k;
            uint64_t ms = o->seed ^ 0xE7A1ull;   /* same bursts for all */
            m.nmse_db = NAN;
            if (fb != FB_NONE)
                m.nmse_db = train(&s, &d, fb, drive, &rs);
            measure(&s, fb == FB_NONE ? NULL : &d, drive, &ms, &m);
            printf("%u,%s,%s,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.1f\n", id,
                   s.pr->name, fb_name[fb], drive, m.pout_dbm, m.papr_db,
                   m.evm_db, m.evm_rx_db, m.aclr_lo, m.aclr_hi, m.nmse_db);
            fflush(stdout);
        }
    }
    fart_fir_interp_destroy(s.ip);
    fart_fir_decim_destroy(s.dc);
    s.phy->ops->destroy(s.phy);
    free(s.x); free(s.u); free(s.v); free(s.y); free(s.al); free(s.w);
    free(s.ref); free(s.fr);
    return 0;
}

int fart_phytest_dpd(int argc, char **argv)
{
    struct dpd_opts o = { .profile = 10, .from = -24, .to = -10, .step = 1,
                          .bins = 32, .iter = 8, .frames = 8, .len = 1500,
                          .obs_cfo = 300, .tx_level = 0.5, .seed = 1,
                          .feedback = FB_N, .obs_snr_set = NAN };
    const char *pa_path = NULL;
    static const struct option lo[] = {
        { "profile", 1, 0, 'p' }, { "pa-table", 1, 0, 'a' },
        { "from", 1, 0, 'f' },    { "to", 1, 0, 't' },
        { "step", 1, 0, 's' },    { "bins", 1, 0, 'b' },
        { "iter", 1, 0, 'i' },    { "frames", 1, 0, 'n' },
        { "len", 1, 0, 'l' },     { "feedback", 1, 0, 'F' },
        { "obs-snr", 1, 0, 'N' }, { "obs-cfo", 1, 0, 'c' },
        { "tx-level", 1, 0, 'L' }, { "chan", 1, 0, 'H' },
        { "seed", 1, 0, 'S' },    { 0, 0, 0, 0 } };
    int ch;
    optind = 1;
    while ((ch = getopt_long(argc, argv, "", lo, NULL)) != -1) {
        switch (ch) {
        case 'p': o.profile = (unsigned)atoi(optarg); break;
        case 'a': pa_path = optarg; break;
        case 'f': o.from = atof(optarg); break;
        case 't': o.to = atof(optarg); break;
        case 's': o.step = atof(optarg); break;
        case 'b': o.bins = (unsigned)atoi(optarg); break;
        case 'i': o.iter = (unsigned)atoi(optarg); break;
        case 'n': o.frames = (unsigned)atoi(optarg); break;
        case 'l': o.len = (size_t)atoi(optarg); break;
        case 'N': o.obs_snr_set = atof(optarg); break;
        case 'c': o.obs_cfo = atof(optarg); break;
        case 'L': o.tx_level = atof(optarg); break;
        case 'H': o.chan = atof(optarg); break;
        case 'S': o.seed = strtoull(optarg, NULL, 0); break;
        case 'F':
            o.feedback = -1;
            for (int i = 0; i < FB_N; i++)
                if (!strcmp(optarg, fb_name[i]))
                    o.feedback = i;
            if (!strcmp(optarg, "all"))
                o.feedback = FB_N;
            if (o.feedback < 0) {
                fprintf(stderr, "--feedback none|ideal|observer|loopback|all\n");
                return 2;
            }
            break;
        default:
            return 2;
        }
    }
    if (!pa_path || !(o.step > 0) || o.to < o.from || o.bins < 2 ||
        !(o.tx_level > 0) || o.frames == 0 || o.len == 0) {
        fprintf(stderr, "usage: fart-phytest dpd --pa-table FILE [--profile N, "
                "0 = all linear] [--from D --to D --step S] [--feedback F] "
                "[--bins N] [--iter N] [--frames N] [--len B] [--obs-snr DB] "
                "[--obs-cfo HZ] [--tx-level L] [--chan HZ] [--seed S]\n");
        return 2;
    }
    struct fart_pa_table pa;
    char err[200];
    if (fart_pa_table_load(&pa, pa_path, err, sizeof(err)) < 0) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    printf("id,name,feedback,drive_db,pout_dbm,papr_db,evm_db,evm_rx_db,"
           "aclr_low_db,aclr_high_db,train_nmse_db\n");
    unsigned np = fart_phy_profile_count();
    for (unsigned id = 1; id <= np; id++) {
        const struct fart_phy_profile *pr = fart_phy_profile_get(id);
        if (o.profile ? id != o.profile
                      : pr->framing != FART_PHY_FRAMING_LINEAR)
            continue;
        if (run_profile(&o, &pa, id))
            return 1;
    }
    return 0;
}
