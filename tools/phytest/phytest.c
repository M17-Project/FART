/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fart-phytest: measure the PHY profiles in simulation.
 *
 *   fart-phytest profiles [--csv]          profile table, occupied bandwidth.
 *                                          The default profile is 1
 *   fart-phytest per [options]             PER vs Es/N0, CSV to stdout
 *   fart-phytest psd [--profile N]         PSD of the modulated signal (CSV)
 *   fart-phytest cfo [options]             PER vs carrier offset at
 *                                          Es/N0 = --to (CSV)
 *   fart-phytest cpu [--profile N]         receiver CPU cost, single core:
 *                                          samples per second in noise and
 *                                          in traffic, share of one core
 *                                          at the profile rate, cost of
 *                                          rx_gap()
 *   fart-phytest latency [--profile N] [--len L]
 *                                          time of receive() per block of
 *                                          1 ms while a burst comes in, and
 *                                          for the block with its end: the
 *                                          delay from the last sample to the
 *                                          frame; time of modulate() for the
 *                                          whole burst, and with mod_pull
 *                                          the time to its first 16 blocks
 *                                          (CSV)
 *   fart-phytest point [options]           Es/N0 at a PER of --target
 *                                          (default 0.01), one CSV line
 *                                          per profile
 *   fart-phytest papr [--profile N]        level of the burst: mean, peak
 *                                          to mean ratio, clipped samples
 *   fart-phytest const --profile N [options]
 *                                          linear profiles: the equaliser
 *                                          output of every symbol of the
 *                                          bursts that decode at Es/N0 =
 *                                          --to, with the channel of per
 *                                          (CSV: i, q; mean power 1)
 *   fart-phytest capture [--profile N]  two bursts that overlap: burst A
 *                                          at Es/N0 --to, burst B starts
 *                                          inside A (uniform over 10 to 90 %
 *                                          of A) with the level of A plus
 *                                          SIR (--from, --sir-to, --step).
 *                                          Each burst has its own random
 *                                          phase, CFO (+-300 Hz), fractional
 *                                          delay and, with --ppm, clock
 *                                          offset. Share of A and of B that
 *                                          decode, receiver as it is and
 *                                          with capture (margin
 *                                          --capture-db, default 3)
 *   fart-phytest aclr [--profile N]        power in the two next channels
 *                                          (--chan HZ wide and apart; the
 *                                          default is fs / 2, or 25 kHz at
 *                                          62.5 kS/s), signal x 4
 *                                          interpolated
 *   fart-phytest dpd --pa-table FILE ...   lookup table predistorter
 *                                          against a measured PA over
 *                                          the drive (dpdsim.c)
 *   fart-phytest fe-split [options]        the receiver front end and its
 *                                          back end in two processes,
 *                                          events in the wire format
 *                                          over a pipe, against one
 *                                          process: equal bit for bit
 *                                          (fesplit.c)
 *
 * per options:
 *   --profile N    profile id (default: all, one CSV block per profile)
 *   --frames N     frames per SNR point (default 300)
 *   --len L        MPDU length in bytes (default 256)
 *   --cfo HZ       constant carrier offset (default 0)
 *   --from DB --to DB --step DB   Es/N0 grid (default -2 .. 20, 1 dB)
 *   --seed S       PRNG seed (default 1)
 *   --delay D      delay each burst by D samples (a fraction is allowed)
 *   --rand-delay   random delay of 0..1 sample for each burst
 *   --ppm P        sample clock offset of the transmitter, ppm
 *   --echo D:G[:P] add a path: delay D symbols, level G dB, phase P deg
 *                  relative to the first path (up to 4 times). Es/N0 is
 *                  the value of the first path
 *   --eq FF[:FB]   linear profiles: equaliser taps (default 7:3, 1 = off)
 *   --tetra M      channel of ETSI EN 300 392-2, table 6.61 (QAM): M = tu
 *                  (typical urban, 6 taps up to 5 us) or ht (hilly terrain,
 *                  6 taps up to 17.2 us). Each burst gets new tap phases;
 *                  the tap levels are the mean levels of the table. Es/N0
 *                  is the value of all taps together
 *   --fading       with --tetra: each tap is complex Gaussian (Rayleigh),
 *                  constant in a burst, new for each burst
 *   --phase-noise L  oscillator phase noise of L dBc/Hz at 10 kHz offset
 *                  (random walk of the phase, -20 dB per decade)
 *   --evm-floor DB white noise that the transmitter adds to its burst, DB
 *                  (below 0) relative to the symbol energy: the EVM of a
 *                  link without channel noise. The Es/N0 of the grid is
 *                  the channel noise alone
 * Front end of a zero-IF transceiver (fart/frontend.h), for per, point
 * and cfo. Levels in dBc are relative to the mean level of the burst.
 * With one of the faults, each burst has a new random carrier phase:
 *   --lo-leak DBC[:DEG]  carrier of the transmitter (LO leakage) with the
 *                  burst; DEG is its phase against the burst (default: a
 *                  new random phase for each burst)
 *   --tx-iq G[:P]  I/Q imbalance of the transmitter: gain G dB, phase P deg
 *   --rx-iq G[:P]  I/Q imbalance of the receiver
 *   --rx-dc DBC[:DEG]  DC offset of the receiver, always present
 *   --pa M:B[:P]   power amplifier: M = rapp or saleh, B = back-off of the
 *                  saturation level above the mean level, dB; P = Rapp
 *                  smoothness (default 2)
 *   --capture DB   receiver: capture of a burst DB stronger than the
 *                  open one (linear profiles; all commands)
 *   --dpd N        transmitter: lookup table predistorter with N bins
 *                  (Cavers 1990), trained in 12 steps through a loop-back
 *                  of the --pa model with noise --dpd-loop DB (default
 *                  -40) against the burst
 *   --cc           receiver: estimate and remove the carrier of the
 *                  transmitter in each burst (also for cpu and latency)
 *   --tx-dc I:Q    transmitter: DC correction (added to the burst)
 *   --low-if HZ    transmitter and receiver work HZ away from the LO
 *   --rx-iq-comp M receiver: I/Q correction, M = blind or G:P (fixed)
 *   --code C       code of the payload, C = conv or ldpc
 *                  (fart_phy_set_code(); all commands). Default: the code
 *                  of the profile (ldpc on every profile).
 * cfo options: --frames, --len, --seed, --to DB (the Es/N0), and
 *   --cfo-max HZ --cfo-step HZ   sweep -max .. +max (default +-0.3 Rs)
 *
 * per output: per is 1 - ok / frames over all frames sent (end to end).
 * eq_gain (linear profiles) is the mean gain of the equaliser output over
 * the frames that decoded: the projection of the payload symbols on the
 * symbols that were sent. ber_est is the mean bit error rate estimate of
 * the bursts (the value that the rate selection gets) and ber_true the
 * true bit error rate of the same soft bits.
 * Each frame is counted once as ok, missed (no detection during it),
 * hdr_fail (detected, but no frame delivered) or pay_fail (a frame with a
 * bad CRC or wrong bytes); per_lo and per_hi are the Wilson 95 % interval
 * of per, and fer_cond = pay_fail / (ok + pay_fail) is the frame error
 * rate among the frames with a good header, which hides missed and
 * header failures and is given for comparisons only. detected and hdr_err
 * are the counters of the PHY over the point (false detections in the
 * gaps included). snr_est_db is the mean estimate of the receiver over the
 * frames that decoded, so it is biased near the threshold.
 *
 * Channel: AWGN with complex noise variance sigma^2 = k / (Es/N0) per
 * sample (unit-power signal, k samples per symbol), present also in the
 * idle gaps between bursts. Gap length is random, 100..400 symbols.
 */
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fart/dsp.h"
#include "fart/frontend.h"
#include "phy_test_util.h"
#include "dpdsim.h"
#include "fesplit.h"

/* --cc: every PHY of this run has the carrier function on (per, point,
 * cfo, cpu, latency). */
static bool opt_cc;
static float opt_capture; /* --capture DB: capture margin, 0 = off */
static double opt_sir_to = 12; /* capture command: last SIR, dB */
static unsigned opt_dpd;       /* --dpd N: LUT predistorter, N bins */
static double opt_dpd_loop_db = -40; /* loop-back noise against the burst */
static int opt_code = -1; /* FART_PHY_CODE_*, -1 = of the profile */

static fart_phy_t *open_profile(unsigned id, fart_phy_rx_cb cb, void *user)
{
    const struct fart_phy_profile *pr = fart_phy_profile_get(id);
    struct fart_phy_config cfg = { .sample_rate = pr->sample_rate,
                                   .profile = id,
                                   .rx_cb = cb,
                                   .rx_user = user };
    fart_phy_t *p = fart_phy_create(&cfg);
    if (!p) {
        fprintf(stderr, "cannot create profile %u\n", id);
        exit(1);
    }
    if (opt_cc)
        fart_phy_set_carrier_cancel(p, true);
    if (opt_capture > 0)
        fart_phy_set_capture(p, opt_capture);
    if (opt_code >= 0)
        fart_phy_set_code(p, opt_code);
    return p;
}

/* Name of the payload code that the PHY p sends: the convolutional code
 * (fart_phy_fec_name()) or the LDPC code of the same rate. */
static const char *code_label(fart_phy_t *p,
                              const struct fart_phy_profile *pr)
{
    if (fart_phy_get_code(p) != FART_PHY_CODE_LDPC)
        return fart_phy_fec_name(pr->fec);
    switch (pr->fec) {
    case FART_PHY_FEC_CONV_R12: return "ldpc12";
    case FART_PHY_FEC_CONV_R34: return "ldpc34";
    default:                    return "ldpc";
    }
}

static void cmd_profiles(FILE *out, bool csv)
{
    unsigned np = fart_phy_profile_count();
    if (csv)
        fprintf(out, "id,name,fs,k,bt,crc,fec0,fec1,max_len,symrate,"
                     "rawbps,net256_bps,net1500_bps,airtime256_ms,"
                     "airtime1500_ms,bw99_hz,bw26_hz\n");
    else
        fprintf(out, "%-2s %-14s %6s %2s %4s %-6s %-6s %8s %8s %8s %8s "
                     "%8s %8s\n", "id", "name", "fs/k", "k", "BT", "crc",
                "fec", "Rs", "net256", "net1500", "t256ms", "bw99",
                "bw-26dB");
    for (unsigned id = 1; id <= np; id++) {
        const struct fart_phy_profile *pr = fart_phy_profile_get(id);
        fart_phy_t *p = open_profile(id, NULL, NULL);
        struct fart_phy_info info;
        p->ops->get_info(p, &info);
        double fs = pr->sample_rate;
        double rs = pr->framing == FART_PHY_FRAMING_LINEAR
                        ? 16.0 * fs / fart_phy_linear_profile_get(id)->sps16
                        : fs / pr->k;
        double t256 = p->ops->airtime(p, 256) / fs;
        double t1500 = p->ops->airtime(p, 1500) / fs;
        struct bw_result bw = measure_bw(p, pr->sample_rate, 7, NULL);
        if (csv)
            fprintf(out, "%u,%s,%u,%u,%.2f,%s,%s,%s,%zu,%.1f,%.1f,%.1f,%.1f,"
                         "%.3f,%.3f,%.0f,%.0f\n",
                    id, pr->name, pr->sample_rate, pr->k, pr->bt,
                    "crc32", "none", code_label(p, pr),
                    pr->max_frame_len, rs, info.raw_bit_rate, 256 * 8 / t256,
                    1500 * 8 / t1500, t256 * 1e3, t1500 * 1e3, bw.bw99_hz,
                    bw.bw26_hz);
        else
            fprintf(out, "%-2u %-14s %6.0f %2u %4.2f %-6s %-6s %8.0f %8.0f "
                         "%8.0f %8.2f %8.0f %8.0f\n",
                    id, pr->name, fs / 1000, pr->k, pr->bt, "crc32",
                    code_label(p, pr),
                    rs, 256 * 8 / t256, 1500 * 8 / t1500,
                    t256 * 1e3, bw.bw99_hz, bw.bw26_hz);
        p->ops->destroy(p);
    }
    if (!csv)
        fprintf(out, "default profile: %u.\n",
                (unsigned)FART_PHY_DEFAULT_PROFILE);
}

/* ------------------------------------------------------------------ */
/* PER                                                                 */

struct per_ctx {
    const uint8_t *frame;
    size_t len;
    fart_sample_t start;
    int good, bad_crc, false_ok;
    double snr_sum, cfo_sum, cfo_sq;
    int est_n;
    double gain_sum;           /* linear profiles: gain of the equaliser */
    int gain_n;
    double ber_sum, tber_sum;  /* bit error rate estimate and true value */
    int ber_n;
    long start_err_max;
};

/* const: the symbols of the bursts that decode go to this file */
static FILE *const_out;
static fart_phy_t *const_phy;
/* per: the PHY whose equaliser output is measured (linear profiles) */
static fart_phy_t *gain_phy;

static void per_cb(void *user, const uint8_t *frame, size_t len,
                   const struct fart_phy_rx_meta *m)
{
    struct per_ctx *c = user;
    if (gain_phy && m->ber_valid) {
        /* the estimate that the rate selection gets, and the true bit
         * error rate of the same soft bits */
        double tb = fart_phy_true_ber(gain_phy, c->frame, c->len);
        if (tb == tb) {
            c->ber_sum += m->ber;
            c->tber_sum += tb;
            c->ber_n++;
        }
    }
    if (!m->crc_ok) {
        c->bad_crc++;
        return;
    }
    if (len == c->len && memcmp(frame, c->frame, len) == 0) {
        c->good++;
        if (const_out) {
            const fart_cf32_t *y, *a;
            size_t ns = fart_phy_linear_rx_symbols(const_phy, &y, &a);
            for (size_t i = 0; i < ns; i++)
                fprintf(const_out, "%.4f,%.4f\n", crealf(y[i]), cimagf(y[i]));
        }
        if (gain_phy) {
            /* gain of the equaliser output: projection of the payload
             * symbols on the symbols that were sent */
            const fart_cf32_t *y, *a;
            size_t ns = fart_phy_linear_rx_symbols(gain_phy, &y, &a);
            double num = 0, den = 0;
            for (size_t i = 0; i < ns; i++) {
                num += crealf(y[i] * conjf(a[i]));
                den += crealf(a[i] * conjf(a[i]));
            }
            if (den > 0) {
                c->gain_sum += num / den;
                c->gain_n++;
            }
        }
        if (m->snr_db == m->snr_db) {
            c->snr_sum += m->snr_db;
            c->cfo_sum += m->cfo_hz;
            c->cfo_sq += (double)m->cfo_hz * m->cfo_hz;
            c->est_n++;
        }
        long e = (long)m->start - (long)c->start;
        if (e < 0)
            e = -e;
        if (e > c->start_err_max)
            c->start_err_max = e;
    } else {
        c->false_ok++;
    }
}

#define MAX_ECHO 4
struct echo {
    double delay_sym, gain_db, phase_deg;
};

struct per_opts {
    struct echo echo[MAX_ECHO];
    unsigned n_echo;
    int eq_ff, eq_fb;           /* linear profiles; eq_ff 0 = default */
    int tetra;                  /* 0 = off, 1 = TU, 2 = HT */
    bool fading;
    double phase_noise;         /* dBc/Hz at 10 kHz; 0 = off */
    double evm_floor;           /* dB, below 0; 0 = off */
    /* front end; levels relative to the mean level of the burst */
    double leak_dbc, leak_deg;  /* leak_on */
    double rxdc_dbc, rxdc_deg;  /* rxdc_on */
    bool leak_on, leak_rand, rxdc_on;
    struct fart_rf_impair imp;  /* I/Q imbalance, PA */
    double txdc_i, txdc_q;
    struct fart_rf_config fe;   /* low IF, I/Q correction */
    double target;              /* point command: PER */
    unsigned frames;
    size_t len;
    double cfo;
    double from, to, step;
    double cfo_max, cfo_step;   /* cfo command: sweep -max .. max, Hz */
    double delay, ppm;          /* fractional delay (samples), clock offset */
    bool rand_delay;            /* random delay 0..1 sample per burst */
    uint64_t seed;
};

/* ETSI EN 300 392-2 V3.8.1, table 6.61: propagation models for QAM. */
#define TETRA_TAPS 6
struct tetra_tap {
    double delay_us, power_db;
};
static const struct tetra_tap tetra_taps[2][TETRA_TAPS] = {
    /* typical urban (TUx) */
    { { 0.0, -3.0 }, { 0.2, 0.0 }, { 0.6, -2.0 }, { 1.6, -6.0 },
      { 2.4, -8.0 }, { 5.0, -10.0 } },
    /* hilly terrain (HTx) */
    { { 0.0, 0.0 }, { 0.2, -2.0 }, { 0.4, -4.0 }, { 0.6, -7.0 },
      { 15.0, -6.0 }, { 17.2, -12.0 } },
};

/* Symbols per second of a profile. */
static double sym_rate(const struct fart_phy_profile *pr)
{
    const struct fart_phy_linear_profile *lin =
        fart_phy_linear_profile_get(pr->id);
    if (pr->framing == FART_PHY_FRAMING_LINEAR && lin)
        return 16.0 * pr->sample_rate / lin->sps16;
    return (double)pr->sample_rate / pr->k;
}

/* Front end options of the receiver and the transmitter: returns the
 * PHY to use (the wrapper of fart/frontend.h, or p). */
static fart_phy_t *set_fe(fart_phy_t *p, const struct per_opts *o,
                          const struct fart_phy_profile *pr)
{
    if (o->fe.low_if_hz == 0 && o->fe.rx_iq == 0)
        return p;
    fart_phy_t *w = fart_phy_frontend_wrap(p, pr->sample_rate, &o->fe);
    if (!w) {
        fprintf(stderr, "--low-if %.0f: profile %u does not fit in %u S/s\n",
                o->fe.low_if_hz, pr->id, pr->sample_rate);
        exit(1);
    }
    return w;
}

/* Equaliser option of the linear profiles. */
static void set_eq(fart_phy_t *p, const struct per_opts *o)
{
    if (o->eq_ff > 0 &&
        fart_phy_linear_set_equaliser(p, (unsigned)o->eq_ff,
                                      (unsigned)o->eq_fb) != 0)
        fprintf(stderr, "--eq: not a linear profile, or bad values\n");
}

struct per_point {
    double per;
    int ok, crc_fail, false_ok, est_n;
    double eq_gain;            /* mean gain of the equaliser output */
    double ber_est, ber_true;  /* mean over the bursts with an estimate */
    /* every frame in one class: ok, missed (no detection in its time),
     * hdr_fail (detected, nothing delivered), pay_fail (a frame came
     * out with a bad CRC or with wrong bytes) */
    int missed, hdr_fail, pay_fail;
    double snr_est, cfo_est, cfo_rms;
    long start_err_max;
};

/* Wilson score interval (95 %) of k failures in n trials. */
static void wilson95(unsigned k, unsigned n, double *lo, double *hi)
{
    const double z = 1.959964, z2 = z * z;
    double p, c, h;

    if (!n) {
        *lo = *hi = NAN;
        return;
    }
    p = (double)k / n;
    c = (p + z2 / (2.0 * n)) / (1.0 + z2 / n);
    h = z * sqrt(p * (1.0 - p) / n + z2 / (4.0 * n * n)) / (1.0 + z2 / n);
    *lo = c - h < 0 ? 0 : c - h;
    *hi = c + h > 1 ? 1 : c + h;
}

/* Send o->frames bursts at Es/N0 es (dB) and carrier offset cfo (Hz). */
static struct per_point per_point(fart_phy_t *p, struct per_ctx *c,
                                  const struct fart_phy_profile *pr,
                                  const struct per_opts *o, double es,
                                  double cfo, uint64_t s)
{
    double fs = pr->sample_rate;
    size_t a = p->ops->airtime(p, o->len);
    size_t gap_max = 400 * pr->k;
    const size_t tail = 64;     /* room for the echoes after the burst */
    fart_cf32_t *buf = malloc((a + tail + gap_max) * sizeof(*buf));
    bool warp = o->delay != 0 || o->ppm != 0 || o->rand_delay ||
                o->n_echo != 0 || o->tetra != 0;
    fart_cf32_t *tmp = warp ? malloc(a * sizeof(*tmp)) : NULL;
    fart_cf32_t *tmp2 = o->n_echo || o->tetra ? malloc((a + tail) * sizeof(*tmp2))
                                              : NULL;
    /* phase noise: random walk with the variance pn_var per sample */
    double pn_var = o->phase_noise != 0
                        ? 4.0 * M_PI * M_PI * 1e8 *
                              pow(10.0, o->phase_noise / 10.0) / fs
                        : 0.0;
    double pn_ph = 0;
    /* front end faults */
    double rms = sqrt(fart_phy_profile_symbol_energy(pr->id) /
                      (fs / sym_rate(pr)));
    struct fart_rf_impair imp = o->imp;
    struct fart_rf_impair_state fes;
    imp.sample_rate = pr->sample_rate;
    imp.pa_ref_rms = (float)rms;
    if (o->leak_on) {
        /* leak_rand: the phase is set for each burst below */
        double a0 = rms * pow(10.0, o->leak_dbc / 20.0);
        imp.lo_leak_i = (float)(a0 * cos(o->leak_deg * M_PI / 180.0));
        imp.lo_leak_q = (float)(a0 * sin(o->leak_deg * M_PI / 180.0));
    }
    if (o->rxdc_on) {
        double a0 = rms * pow(10.0, o->rxdc_dbc / 20.0);
        imp.rx_dc_i = (float)(a0 * cos(o->rxdc_deg * M_PI / 180.0));
        imp.rx_dc_q = (float)(a0 * sin(o->rxdc_deg * M_PI / 180.0));
    }
    bool fe_on = fart_rf_impair_active(&imp);
    fart_cf32_t txdc = (fart_cf32_t)(o->txdc_i + I * o->txdc_q);
    fart_rf_impair_init(&fes, &imp);
    uint8_t *fr = malloc(o->len);
    /* --dpd: train the predistorter through a loop-back of the PA (the
     * same model, its own noise), then use it on every burst */
    struct fart_rf_dpd dpd;
    bool dpd_on = opt_dpd > 0 && imp.pa_model != FART_RF_PA_NONE;
    if (dpd_on) {
        float lim = imp.pa_model == FART_RF_PA_RAPP ? 2.0f * fes.pa_sat
                                                    : fes.pa_sat;
        fart_rf_dpd_init(&dpd, opt_dpd, (float)(3.0 * rms), lim);
        fart_cf32_t *x = malloc(a * sizeof(*x)), *u = malloc(a * sizeof(*u));
        uint64_t ts = s ^ 0xD9D0ull;
        double lv = rms * rms * pow(10.0, opt_dpd_loop_db / 10.0);
        for (unsigned it = 0; it < 12; it++) {
            rng_bytes(&ts, fr, o->len);
            p->ops->modulate(p, fr, o->len, x, a);
            fart_rf_txdc_apply(x, a, txdc);
            memcpy(u, x, a * sizeof(*u));
            fart_rf_dpd_apply(&dpd, u, a);
            struct fart_rf_impair_state f2 = fes;
            fart_rf_impair_tx(&f2, u, a);
            add_awgn(&ts, u, a, lv);
            double nm = fart_rf_dpd_learn(&dpd, x, u, a);
            if (getenv("FART_DPD_TRACE"))
                fprintf(stderr, "dpd %u: nmse %.1f dB\n", it, nm);
        }
        free(x);
        free(u);
    }
    double var = fart_phy_profile_symbol_energy(pr->id) / pow(10.0, es / 10.0);
    double sps = fs / sym_rate(pr);
    double ph = 0, snr_sum = 0, cfo_sum = 0, cfo_sq = 0, gain_sum = 0;
    double ber_sum = 0, tber_sum = 0;
    int gain_n = 0, ber_n = 0;
    fart_sample_t t = 0;
    struct per_point r;
    memset(&r, 0, sizeof(r));
    p->ops->rx_gap(p);
    for (unsigned f = 0; f < o->frames; f++) {
        size_t gap = rng_range(&s, 100, 400) * pr->k;
        rng_bytes(&s, fr, o->len);
        if (o->leak_on && o->leak_rand) {
            double a0 = rms * pow(10.0, o->leak_dbc / 20.0);
            double lp = 2.0 * M_PI * rng_unit(&s);
            fes.cfg.lo_leak_i = (float)(a0 * cos(lp));
            fes.cfg.lo_leak_q = (float)(a0 * sin(lp));
        }
        memset(buf, 0, gap * sizeof(*buf));
        if (warp) {
            /* the burst moves by less than 2 samples; the gap covers it */
            double dl = o->rand_delay ? rng_unit(&s) : o->delay;
            p->ops->modulate(p, fr, o->len, tmp, a);
            fart_rf_txdc_apply(tmp, a, txdc);
            if (dpd_on)
                fart_rf_dpd_apply(&dpd, tmp, a);
            if (fe_on)
                fart_rf_impair_tx(&fes, tmp, a);
            memset(buf + gap + a, 0, tail * sizeof(*buf));
            frac_resample(tmp, a, dl, o->ppm, buf + gap, a + tail);
            if (o->tetra) {
                const struct tetra_tap *tp = tetra_taps[o->tetra - 1];
                double tot = 0;
                for (unsigned e = 0; e < TETRA_TAPS; e++)
                    tot += pow(10.0, tp[e].power_db / 10.0);
                for (unsigned e = 0; e < TETRA_TAPS; e++) {
                    double pw = pow(10.0, tp[e].power_db / 10.0) / tot;
                    fart_cf32_t ge = o->fading
                        ? rng_cgauss(&s, pw)
                        : (fart_cf32_t)(sqrt(pw) *
                                        cexp(I * 2.0 * M_PI * rng_unit(&s)));
                    if (e == 0) {
                        for (size_t i = 0; i < a + tail; i++)
                            buf[gap + i] *= ge;
                        continue;
                    }
                    frac_resample(tmp, a, dl + tp[e].delay_us * 1e-6 * fs,
                                  o->ppm, tmp2, a + tail);
                    for (size_t i = 0; i < a + tail; i++)
                        buf[gap + i] += ge * tmp2[i];
                }
            }
            for (unsigned e = 0; e < o->n_echo; e++) {
                fart_cf32_t ge = (fart_cf32_t)(
                    pow(10.0, o->echo[e].gain_db / 20.0) *
                    cexp(I * M_PI * o->echo[e].phase_deg / 180.0));
                frac_resample(tmp, a, dl + o->echo[e].delay_sym * sps, o->ppm,
                              tmp2, a + tail);
                for (size_t i = 0; i < a + tail; i++)
                    buf[gap + i] += ge * tmp2[i];
            }
        } else {
            p->ops->modulate(p, fr, o->len, buf + gap, a);
            fart_rf_txdc_apply(buf + gap, a, txdc);
            if (dpd_on)
                fart_rf_dpd_apply(&dpd, buf + gap, a);
            if (fe_on)
                fart_rf_impair_tx(&fes, buf + gap, a);
            memset(buf + gap + a, 0, tail * sizeof(*buf));
        }
        size_t n = gap + a + tail;
        if (fe_on)
            ph = 2.0 * M_PI * rng_unit(&s) - M_PI; /* new carrier phase */
        apply_cfo(buf, n, cfo, fs, &ph);
        if (pn_var > 0)
            for (size_t i = 0; i < n; i++) {
                pn_ph += crealf(rng_cgauss(&s, 2.0 * pn_var));
                buf[i] *= (fart_cf32_t)cexp(I * pn_ph);
            }
        /* --evm-floor: white noise of the transmitter, with the burst */
        if (o->evm_floor < 0)
            add_awgn(&s, buf + gap, a,
                     fart_phy_profile_symbol_energy(pr->id) *
                         pow(10.0, o->evm_floor / 10.0));
        add_awgn(&s, buf, n, var);
        if (fe_on)
            fart_rf_impair_rx(&fes, buf, n);
        memset(c, 0, sizeof(*c));
        c->frame = fr;
        c->len = o->len;
        c->start = t + gap;
        struct fart_phy_stats st0, st1;
        fart_phy_get_stats(fart_phy_frontend_inner(p), &st0);
        for (size_t off = 0; off < n; off += 4096) {
            size_t m = n - off < 4096 ? n - off : 4096;
            p->ops->receive(p, buf + off, m, t + off);
        }
        fart_phy_get_stats(fart_phy_frontend_inner(p), &st1);
        t += n;
        if (c->good == 0 && (c->bad_crc > 0 || c->false_ok > 0))
            r.pay_fail++;
        else if (c->good == 0 && st1.detected > st0.detected)
            r.hdr_fail++;
        else if (c->good == 0)
            r.missed++;
        r.ok += c->good > 0;
        r.crc_fail += c->bad_crc;
        r.false_ok += c->false_ok;
        snr_sum += c->snr_sum;
        gain_sum += c->gain_sum;
        gain_n += c->gain_n;
        ber_sum += c->ber_sum;
        tber_sum += c->tber_sum;
        ber_n += c->ber_n;
        cfo_sum += c->cfo_sum;
        cfo_sq += c->cfo_sq;
        r.est_n += c->est_n;
        if (c->start_err_max > r.start_err_max)
            r.start_err_max = c->start_err_max;
    }
    r.per = 1.0 - (double)r.ok / o->frames;
    r.snr_est = r.est_n ? snr_sum / r.est_n : NAN;
    r.eq_gain = gain_n ? gain_sum / gain_n : NAN;
    r.ber_est = ber_n ? ber_sum / ber_n : NAN;
    r.ber_true = ber_n ? tber_sum / ber_n : NAN;
    r.cfo_est = r.est_n ? cfo_sum / r.est_n : NAN;
    r.cfo_rms = r.est_n ? sqrt(fmax(0, cfo_sq / r.est_n -
                                           r.cfo_est * r.cfo_est))
                        : NAN;
    free(buf);
    free(tmp);
    free(tmp2);
    free(fr);
    return r;
}

static void run_per(FILE *out, unsigned id, const struct per_opts *o)
{
    const struct fart_phy_profile *pr = fart_phy_profile_get(id);
    struct per_ctx c;
    fart_phy_t *p = open_profile(id, per_cb, &c);
    double fs = pr->sample_rate, rs = sym_rate(pr);
    size_t a = p->ops->airtime(p, o->len);
    set_eq(p, o);
    p = set_fe(p, o, pr);
    double rate = o->len * 8.0 / (a / fs) / rs; /* net bits per symbol */
    fprintf(out, "# fart-phytest per: profile %u %s, MPDU %zu B, %u "
                 "frames/point, cfo %.0f Hz, seed %llu\n",
            id, pr->name, o->len, o->frames, o->cfo,
            (unsigned long long)o->seed);
    fprintf(out, "esn0_db,ebn0_db,snr_obw_db,per,frames,ok,crc_fail,false_ok,"
                 "snr_est_db,cfo_est_hz,cfo_rms_hz,start_err_max,detected,"
                 "hdr_err,missed,hdr_fail,pay_fail,per_lo,per_hi,fer_cond,"
                 "eq_gain,ber_est,ber_true\n");
    gain_phy = fart_phy_frontend_inner(p);
    int zero_run = 0;
    for (double es = o->from; es <= o->to + 1e-9; es += o->step) {
        uint64_t s = rng_point_seed(o->seed, es);
        struct fart_phy_stats s0, s1;
        fart_phy_get_stats(fart_phy_frontend_inner(p), &s0);
        struct per_point r = per_point(p, &c, pr, o, es, o->cfo, s);
        fart_phy_get_stats(fart_phy_frontend_inner(p), &s1);
        /* Eb/N0 per net MPDU bit, overhead included */
        double ebn0 = es - 10 * log10(rate);
        double snr_obw = es + 10 * log10(rs / pr->occupied_bw_hz);
        double lo, hi;
        wilson95(o->frames - r.ok, o->frames, &lo, &hi);
        fprintf(out, "%.1f,%.2f,%.2f,%.4f,%u,%d,%d,%d,%.2f,%.1f,%.1f,%ld,"
                     "%llu,%llu,%d,%d,%d,%.4f,%.4f,%.4f,%.4f,%.3g,%.3g\n",
                es, ebn0, snr_obw, r.per, o->frames, r.ok, r.crc_fail,
                r.false_ok, r.snr_est, r.cfo_est, r.cfo_rms,
                r.start_err_max,
                (unsigned long long)(s1.detected - s0.detected),
                (unsigned long long)(s1.header_errors - s0.header_errors),
                r.missed, r.hdr_fail, r.pay_fail, lo, hi,
                r.ok + r.pay_fail ? (double)r.pay_fail / (r.ok + r.pay_fail)
                                  : NAN,
                r.eq_gain, r.ber_est, r.ber_true);
        fflush(out);
        zero_run = r.per == 0.0 ? zero_run + 1 : 0;
        if (zero_run >= 3)
            break;
    }
    gain_phy = NULL;
    p->ops->destroy(p);
}

/* PER vs carrier offset at a fixed Es/N0 (o->to). */
static void run_cfo(FILE *out, unsigned id, const struct per_opts *o)
{
    const struct fart_phy_profile *pr = fart_phy_profile_get(id);
    struct per_ctx c;
    fart_phy_t *p = open_profile(id, per_cb, &c);
    double fs = pr->sample_rate;
    set_eq(p, o);
    p = set_fe(p, o, pr);
    fprintf(out, "# fart-phytest cfo: profile %u %s, MPDU %zu B, %u "
                 "frames/point, Es/N0 %.1f dB, seed %llu\n",
            id, pr->name, o->len, o->frames, o->to,
            (unsigned long long)o->seed);
    fprintf(out, "cfo_hz,cfo_rel_fs,cfo_rel_rs,per,cfo_est_hz\n");
    /* -0.3 .. 0.3 Rs */
    int i0 = -30, i1 = 30;
    double step = 0.01 * sym_rate(pr);
    if (o->cfo_step > 0) {
        step = o->cfo_step;
        i1 = (int)(o->cfo_max / step + 0.5);
        i0 = -i1;
    }
    for (int i = i0; i <= i1; i++) {
        double cfo = step * i;
        uint64_t s = o->seed * 1000003ull + (uint64_t)(i + 1000);
        struct per_point r = per_point(p, &c, pr, o, o->to, cfo, s);
        fprintf(out, "%.0f,%.5f,%.4f,%.4f,%.1f\n", cfo, cfo / fs,
                cfo / sym_rate(pr), r.per, r.cfo_est);
        fflush(out);
    }
    p->ops->destroy(p);
}

/* ------------------------------------------------------------------ */
/* CPU                                                                 */

static double cpu_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void null_cb(void *u, const uint8_t *f, size_t l,
                    const struct fart_phy_rx_meta *m)
{
    (*(int *)u)++;
}

static void cmd_cpu(FILE *out, unsigned only)
{
    fprintf(out, "id,name,fs,rx_noise_sps,rx_traffic_sps,rx_realtime_x,"
                 "tx_sps,frames,rx_noise_core_pct,rx_traffic_core_pct,"
                 "rx_gap_us\n");
    unsigned np = fart_phy_profile_count();
    for (unsigned id = 1; id <= np; id++) {
        if (only && id != only)
            continue;
        const struct fart_phy_profile *pr = fart_phy_profile_get(id);
        int frames = 0;
        fart_phy_t *p = open_profile(id, null_cb, &frames);
        uint64_t s = 99;
        /* Es/N0 12 dB; 30 dB for the linear profiles (all must decode) */
        double var = fart_phy_profile_symbol_energy(id) /
                     pow(10.0, (pr->framing == FART_PHY_FRAMING_LINEAR
                                    ? 30.0 : 12.0) / 10.0);
        /* noise only: 2 s of air time */
        size_t n = 2 * (size_t)pr->sample_rate;
        fart_cf32_t *buf = calloc(n, sizeof(*buf));
        add_awgn(&s, buf, n, var);
        double t0 = cpu_now();
        for (size_t off = 0; off < n; off += 4096)
            p->ops->receive(p, buf + off, n - off < 4096 ? n - off : 4096, off);
        double t_noise = cpu_now() - t0;
        /* traffic: 256 B bursts with 20 % idle, 2 s */
        size_t a = p->ops->airtime(p, 256), gap = a / 4;
        uint8_t fr[256];
        memset(buf, 0, n * sizeof(*buf));
        size_t pos = 0;
        double tx_t = 0;
        size_t tx_n = 0;
        while (pos + gap + a <= n) {
            rng_bytes(&s, fr, sizeof(fr));
            double t1 = cpu_now();
            p->ops->modulate(p, fr, sizeof(fr), buf + pos + gap, a);
            tx_t += cpu_now() - t1;
            tx_n += a;
            pos += gap + a;
        }
        add_awgn(&s, buf, n, var);
        p->ops->rx_gap(p);
        t0 = cpu_now();
        for (size_t off = 0; off < n; off += 4096)
            p->ops->receive(p, buf + off, n - off < 4096 ? n - off : 4096,
                            n + off);
        double t_traf = cpu_now() - t0;
        double sps_n = n / t_noise, sps_t = n / t_traf;
        double worst = sps_n < sps_t ? sps_n : sps_t;
        /* rx_gap(): the cost of a blanked block (own transmission) */
        const int ngap = 20;
        t0 = cpu_now();
        for (int i = 0; i < ngap; i++)
            p->ops->rx_gap(p);
        double t_gap = (cpu_now() - t0) / ngap;
        fprintf(out, "%u,%s,%u,%.0f,%.0f,%.1f,%.0f,%d,%.2f,%.2f,%.2f\n", id,
                pr->name, pr->sample_rate, sps_n, sps_t,
                worst / pr->sample_rate, tx_n / tx_t, frames,
                100.0 * pr->sample_rate / sps_n,
                100.0 * pr->sample_rate / sps_t,
                t_gap * 1e6);
        free(buf);
        p->ops->destroy(p);
    }
}

static double wall_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

/* Time of receive() for each block of 1 ms of a burst stream. The block
 * in which a frame comes out holds the work at the end of a burst. */
static void cmd_latency(FILE *out, unsigned only, size_t len)
{
    fprintf(out, "id,name,len,block_samples,airtime_ms,block_mean_us,"
                 "block_max_us,end_block_mean_us,end_block_max_us,frames,"
                 "tx_whole_us,tx_first_us\n");
    unsigned np = fart_phy_profile_count();
    for (unsigned id = 1; id <= np; id++) {
        if (only && id != only)
            continue;
        const struct fart_phy_profile *pr = fart_phy_profile_get(id);
        int frames = 0;
        fart_phy_t *p = open_profile(id, null_cb, &frames);
        uint64_t s = 77;
        size_t blk = pr->sample_rate / 1000u;
        size_t a = p->ops->airtime(p, len), gap = 4 * blk;
        const int nb = 20;
        size_t n = (size_t)nb * (a + gap) + gap;
        n -= n % blk;
        fart_cf32_t *buf = calloc(n, sizeof(*buf));
        uint8_t *fr = malloc(len);
        for (int b = 0; b < nb; b++) {
            rng_bytes(&s, fr, len);
            p->ops->modulate(p, fr, len, buf + gap + (size_t)b * (a + gap), a);
        }
        add_awgn(&s, buf, n, fart_phy_profile_symbol_energy(id) /
                                 pow(10.0, 30.0 / 10.0));
        double sum = 0, mx = 0, esum = 0, emx = 0;
        size_t cnt = 0;
        int ends = 0;
        for (size_t off = 0; off < n; off += blk) {
            int before = frames;
            double t0 = wall_now();
            p->ops->receive(p, buf + off, blk, off);
            double dt = wall_now() - t0;
            sum += dt;
            cnt++;
            if (dt > mx)
                mx = dt;
            if (frames != before) {
                esum += dt;
                ends++;
                if (dt > emx)
                    emx = dt;
            }
        }
        /* transmitter: the whole burst, and the first 16 blocks of it
         * (what a radio backend queues before the burst starts), best of
         * 20 */
        double tw = INFINITY, tf = INFINITY;
        for (int r = 0; r < 20; r++) {
            double t0 = wall_now();
            p->ops->modulate(p, fr, len, buf, a);
            double dt = wall_now() - t0;
            if (dt < tw)
                tw = dt;
            if (p->ops->mod_begin && p->ops->mod_pull) {
                t0 = wall_now();
                if (p->ops->mod_begin(p, fr, len) > 0)
                    p->ops->mod_pull(p, buf, 16 * blk);
                dt = wall_now() - t0;
                if (dt < tf)
                    tf = dt;
            }
        }
        fprintf(out, "%u,%s,%zu,%zu,%.3f,%.1f,%.1f,%.1f,%.1f,%d,%.1f,%.1f\n",
                id, pr->name, len, blk, 1e3 * a / pr->sample_rate,
                1e6 * sum / cnt, 1e6 * mx, ends ? 1e6 * esum / ends : NAN,
                1e6 * emx, frames, 1e6 * tw, isinf(tf) ? NAN : 1e6 * tf);
        free(buf);
        free(fr);
        p->ops->destroy(p);
    }
}

/* ------------------------------------------------------------------ */
/* Es/N0 at a given PER                                                */

/* Walk up in steps of 1 dB from o->from until the PER is at or below
 * the target; then interpolate log(PER) between the last two points. */
static void run_point(FILE *out, unsigned id, const struct per_opts *o)
{
    const struct fart_phy_profile *pr = fart_phy_profile_get(id);
    struct per_ctx c;
    fart_phy_t *p = open_profile(id, per_cb, &c);
    set_eq(p, o);
    p = set_fe(p, o, pr);
    double prev_per = 1.0, prev_es = NAN, res = NAN, evm = NAN;
    for (double es = o->from; es <= o->to + 1e-9; es += 1.0) {
        uint64_t s = rng_point_seed(o->seed, es);
        struct per_point r = per_point(p, &c, pr, o, es, o->cfo, s);
        if (r.per <= o->target) {
            double floor_per = 0.3 / o->frames;
            double p1 = r.per > floor_per ? r.per : floor_per;
            if (prev_es == prev_es && prev_per > o->target)
                res = prev_es + (es - prev_es) * (log(prev_per) - log(o->target)) /
                                    (log(prev_per) - log(p1));
            else
                res = es;
            evm = r.snr_est;
            break;
        }
        prev_per = r.per;
        prev_es = es;
    }
    size_t a = p->ops->airtime(p, o->len);
    double rate = o->len * 8.0 / (a / (double)pr->sample_rate) / sym_rate(pr);
    fprintf(out, "%u,%s,%zu,%u,%.2f,%.2f,%.1f\n", id, pr->name, o->len,
            o->frames, res, res - 10 * log10(rate), evm);
    fflush(out);
    p->ops->destroy(p);
}

/* ------------------------------------------------------------------ */
/* Level of the burst and adjacent channel power                       */

static void cmd_papr(FILE *out, unsigned only)
{
    fprintf(out, "id,name,mean_dbfs,papr_99_9_db,papr_99_99_db,papr_max_db,"
                 "peak_dbfs,clipped_ppm,sync_hdr_papr_max_db\n");
    unsigned np = fart_phy_profile_count();
    for (unsigned id = 1; id <= np; id++) {
        if (only && id != only)
            continue;
        const struct fart_phy_profile *pr = fart_phy_profile_get(id);
        fart_phy_t *p = open_profile(id, NULL, NULL);
        const size_t len = 1500;
        const int frames = 200;
        size_t a = p->ops->airtime(p, len);
        fart_cf32_t *buf = malloc(a * sizeof(*buf));
        uint8_t *fr = malloc(len);
        uint64_t s = 5;
        /* power histogram, 0.01 dB steps from -60 to +3 dBFS */
        enum { NB = 6300 };
        static uint64_t hist[NB];
        memset(hist, 0, sizeof(hist));
        double sum = 0, pk = 0, pk_head = 0, sum_head = 0;
        uint64_t cnt = 0, clipped = 0, cnt_head = 0;
        /* the ramps are not part of the mean: skip 5 % at both ends */
        size_t skip = a / 20;
        /* sync and header: about 128 symbols after the ramp */
        size_t head = (size_t)(140.0 * pr->sample_rate / sym_rate(pr));
        for (int f = 0; f < frames; f++) {
            rng_bytes(&s, fr, len);
            p->ops->modulate(p, fr, len, buf, a);
            for (size_t i = 0; i < a; i++) {
                double pw = crealf(buf[i]) * crealf(buf[i]) +
                            cimagf(buf[i]) * cimagf(buf[i]);
                if (pw > pk)
                    pk = pw;
                if (pw >= 0.99999)
                    clipped++;
                if (i >= head / 8 && i < head) {
                    sum_head += pw;
                    cnt_head++;
                    if (pw > pk_head)
                        pk_head = pw;
                }
                if (i < skip || i >= a - skip)
                    continue;
                sum += pw;
                cnt++;
                double db = pw > 1e-6 ? 10 * log10(pw) : -60.0;
                int b = (int)((db + 60.0) * 100.0);
                hist[b < 0 ? 0 : b >= NB ? NB - 1 : b]++;
            }
        }
        double mean = sum / cnt, q[2] = { 0, 0 };
        static const double lv[2] = { 0.999, 0.9999 };
        uint64_t acc = 0;
        for (int b = 0, k = 0; b < NB && k < 2; b++) {
            acc += hist[b];
            while (k < 2 && (double)acc >= lv[k] * (double)cnt)
                q[k++] = b / 100.0 - 60.0 - 10 * log10(mean);
        }
        fprintf(out, "%u,%s,%.2f,%.2f,%.2f,%.2f,%.2f,%.1f,%.2f\n", id,
                pr->name, 10 * log10(mean), q[0], q[1],
                10 * log10(pk / mean), 10 * log10(pk),
                1e6 * (double)clipped / ((double)a * frames),
                10 * log10(pk_head / (sum_head / cnt_head)));
        free(buf);
        free(fr);
        p->ops->destroy(p);
    }
}

/* Power in the channels next to the signal. The bursts are interpolated
 * by 4 (stop band 80 dB), so that the whole next channel is in the band. */
static void cmd_aclr(FILE *out, unsigned only, double chan)
{
    fprintf(out, "id,name,chan_hz,bw99_hz,aclr_low_db,aclr_high_db,"
                 "alt_low_db,alt_high_db\n");
    unsigned np = fart_phy_profile_count();
    for (unsigned id = 1; id <= np; id++) {
        if (only && id != only)
            continue;
        const struct fart_phy_profile *pr = fart_phy_profile_get(id);
        fart_phy_t *p = open_profile(id, NULL, NULL);
        double fs = pr->sample_rate, ch = chan;
        if (ch <= 0)
            ch = pr->sample_rate == 62500 ? 25000.0 : fs / 2;
        const unsigned up = 4, nfft = 8192;
        const size_t len = 1500;
        size_t a = p->ops->airtime(p, len);
        fart_cf32_t *buf = malloc(a * sizeof(*buf));
        fart_cf32_t *big = malloc(a * up * sizeof(*big));
        uint8_t *fr = malloc(len);
        uint64_t s = 7;
        fart_fir_interp_t *ip = fart_fir_interp_create(up, 24, 80.0f);
        fart_psd_t *q = fart_psd_create(nfft, FART_PSD_BLACKMANHARRIS,
                                        nfft / 4);
        for (int f = 0; f < 16; f++) {
            rng_bytes(&s, fr, len);
            p->ops->modulate(p, fr, len, buf, a);
            fart_fir_interp_reset(ip);
            for (size_t i = 0; i < a; i++)
                fart_fir_interp_execute(ip, buf[i], big + i * up);
            /* the steady part of the burst only */
            fart_psd_write(q, big + a * up / 20, (unsigned)(a * up * 9 / 10));
        }
        float *psd = malloc(nfft * sizeof(float));
        fart_psd_get(q, psd);
        double df = fs * up / nfft, band[5] = { 0, 0, 0, 0, 0 }, tot = 0;
        for (unsigned i = 0; i < nfft; i++) {
            double f = ((double)i - nfft / 2.0) * df;
            int b = (int)floor(f / ch + 0.5) + 2;
            if (b >= 0 && b < 5)
                band[b] += psd[i];
            tot += psd[i];
        }
        double acc = 0, lo = 0, hi = 0;
        for (unsigned i = 0; i < nfft; i++) {
            acc += psd[i];
            if (acc >= 0.005 * tot) {
                lo = ((double)i - nfft / 2.0) * df;
                break;
            }
        }
        acc = 0;
        for (unsigned i = nfft; i-- > 0;) {
            acc += psd[i];
            if (acc >= 0.005 * tot) {
                hi = ((double)i - nfft / 2.0) * df;
                break;
            }
        }
        fprintf(out, "%u,%s,%.0f,%.0f,%.1f,%.1f,%.1f,%.1f\n", id, pr->name,
                ch, hi - lo + df, 10 * log10(band[1] / band[2]),
                10 * log10(band[3] / band[2]), 10 * log10(band[0] / band[2]),
                10 * log10(band[4] / band[2]));
        free(psd);
        free(buf);
        free(big);
        free(fr);
        fart_psd_destroy(q);
        fart_fir_interp_destroy(ip);
        p->ops->destroy(p);
    }
}

/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* capture: two overlapping bursts                                    */

struct cap_ctx {
    const uint8_t *a, *b;
    size_t len;
    bool a_ok, b_ok;
    fart_sample_t b_start;     /* meta.start of B, if B decoded */
    double b_cfo;              /* meta.cfo_hz of B */
};

static void cap_cb(void *user, const uint8_t *frame, size_t len,
                   const struct fart_phy_rx_meta *m)
{
    struct cap_ctx *c = user;
    if (!m->crc_ok || len != c->len)
        return;
    if (!memcmp(frame, c->a, len))
        c->a_ok = true;
    if (!memcmp(frame, c->b, len)) {
        c->b_ok = true;
        c->b_start = m->start;
        c->b_cfo = m->cfo_hz;
    }
}

/*
 * One pair of bursts for capture. Burst A at Es/N0 o->to, burst B with
 * the level of A plus sir dB, starting at 10 to 90 % of A. Each burst has
 * its own random carrier phase, CFO (uniform +-300 Hz), fractional delay
 * (0 to 1 sample) and, with --ppm, sample clock offset (+-ppm, random
 * sign). buf gets A + B + noise.
 */
struct pair_buf {
    fart_phy_t *tx;
    size_t a, gap, n;            /* burst samples, gap, buffer samples */
    fart_cf32_t *buf, *x, *y;
    uint8_t *fa, *fb;
};

static void pair_make(struct pair_buf *pb, uint64_t *s, double sir,
                      double var, const struct per_opts *o, double fs)
{
    size_t a = pb->a, n = pb->n;
    rng_bytes(s, pb->fa, o->len);
    rng_bytes(s, pb->fb, o->len);
    memset(pb->buf, 0, n * sizeof(*pb->buf));
    size_t off = (size_t)((0.1 + 0.8 * rng_unit(s)) * a);
    size_t oa = pb->gap;
    size_t ob = pb->gap + off;
    for (int which = 0; which < 2; which++) {
        double g = which ? pow(10.0, sir / 20.0) : 1.0;
        double ph = 2 * M_PI * rng_unit(s);
        double cfo = 300.0 * (2 * rng_unit(s) - 1);
        double dl = rng_unit(s);
        double ppm = o->ppm * (rng_unit(s) < 0.5 ? -1.0 : 1.0);
        pb->tx->ops->modulate(pb->tx, which ? pb->fb : pb->fa, o->len, pb->x,
                              a);
        memset(pb->x + a, 0, 16 * sizeof(*pb->x));
        frac_resample(pb->x, a, dl, ppm, pb->y, a + 16);
        apply_cfo(pb->y, a + 16, cfo, fs, &ph);
        size_t o0 = which ? ob : oa;
        for (size_t i = 0; i < a + 16 && o0 + i < n; i++)
            pb->buf[o0 + i] += (float)g * pb->y[i];
    }
    add_awgn(s, pb->buf, n, var);
}

static int pair_open(struct pair_buf *pb, unsigned id,
                     const struct per_opts *o)
{
    const struct fart_phy_profile *pr = fart_phy_profile_get(id);
    memset(pb, 0, sizeof(*pb));
    pb->tx = open_profile(id, NULL, NULL);
    pb->a = pb->tx->ops->airtime(pb->tx, o->len);
    pb->gap = 400 * pr->k;
    pb->n = 2 * pb->gap + 2 * pb->a + 32;
    pb->buf = malloc(pb->n * sizeof(*pb->buf));
    pb->x = malloc((pb->a + 16) * sizeof(*pb->x));
    pb->y = malloc((pb->a + 16) * sizeof(*pb->y));
    pb->fa = malloc(o->len);
    pb->fb = malloc(o->len);
    return pb->buf && pb->x && pb->y && pb->fa && pb->fb ? 0 : -1;
}

static void pair_close(struct pair_buf *pb)
{
    pb->tx->ops->destroy(pb->tx);
    free(pb->buf);
    free(pb->x);
    free(pb->y);
    free(pb->fa);
    free(pb->fb);
}

static void feed(fart_phy_t *r, const fart_cf32_t *buf, size_t n,
                 fart_sample_t t)
{
    for (size_t k = 0; k < n; k += 4096) {
        size_t m = n - k < 4096 ? n - k : 4096;
        r->ops->receive(r, buf + k, m, t + k);
    }
}

static uint64_t phy_captured(fart_phy_t *p)
{
    struct fart_phy_stats st;
    fart_phy_get_stats(p, &st);
    return st.captured;
}

/* capture: receiver with and without capture */
static void cmd_capture(FILE *out, unsigned id, const struct per_opts *o,
                        float margin)
{
    const struct fart_phy_profile *pr = fart_phy_profile_get(id);
    struct cap_ctx c0, c1;
    float keep = opt_capture;
    opt_capture = 0;
    fart_phy_t *r0 = open_profile(id, cap_cb, &c0);
    opt_capture = margin;
    fart_phy_t *r1 = open_profile(id, cap_cb, &c1);
    opt_capture = keep;
    struct pair_buf pb;
    if (fart_phy_set_capture(r1, margin) != 0 ||
        pair_open(&pb, id, o) != 0) {
        fprintf(stderr, "capture: profile %u has no capture\n", id);
        exit(1);
    }
    double fs = pr->sample_rate;
    double var = fart_phy_profile_symbol_energy(id) / pow(10.0, o->to / 10.0);
    fprintf(out, "# fart-phytest capture: profile %u %s, MPDU %zu B, Es/N0 of "
                 "A %.1f dB, %u pairs/point, margin %.1f dB, ppm %.1f, "
                 "seed %llu\n",
            id, pr->name, o->len, o->to, o->frames, margin, o->ppm,
            (unsigned long long)o->seed);
    fprintf(out, "sir_db,pairs,a_ok,b_ok,a_ok_cap,b_ok_cap,captured\n");
    fart_sample_t t = 0;
    for (double sir = o->from; sir <= opt_sir_to + 1e-9; sir += o->step) {
        uint64_t s = rng_point_seed(o->seed, sir);
        unsigned na = 0, nb = 0, na1 = 0, nb1 = 0;
        uint64_t cap0 = phy_captured(r1);
        for (unsigned f = 0; f < o->frames; f++) {
            pair_make(&pb, &s, sir, var, o, fs);
            memset(&c0, 0, sizeof(c0));
            memset(&c1, 0, sizeof(c1));
            c0.a = c1.a = pb.fa;
            c0.b = c1.b = pb.fb;
            c0.len = c1.len = o->len;
            feed(r0, pb.buf, pb.n, t);
            feed(r1, pb.buf, pb.n, t);
            t += pb.n;
            na += c0.a_ok;
            nb += c0.b_ok;
            na1 += c1.a_ok;
            nb1 += c1.b_ok;
        }
        fprintf(out, "%.1f,%u,%.4f,%.4f,%.4f,%.4f,%llu\n", sir, o->frames,
                (double)na / o->frames, (double)nb / o->frames,
                (double)na1 / o->frames, (double)nb1 / o->frames,
                (unsigned long long)(phy_captured(r1) - cap0));
        fflush(out);
    }
    pair_close(&pb);
    r0->ops->destroy(r0);
    r1->ops->destroy(r1);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s profiles|psd|per|cfo|cpu|point|papr|const|"
                        "capture|aclr|latency|dpd|fe-split [options]\n",
                argv[0]);
        return 2;
    }
    const char *cmd = argv[1];
    if (!strcmp(cmd, "dpd"))
        return fart_phytest_dpd(argc - 1, argv + 1);
    if (!strcmp(cmd, "fe-split"))
        return fart_phytest_fesplit(argc - 1, argv + 1);
    struct per_opts o = { .frames = 300, .len = 256, .cfo = 0, .from = -2,
                          .to = 20, .step = 1, .seed = 1, .target = 0.01 };
    double chan = 0;
    unsigned profile = 0;
    bool csv = false;
    float cap_margin = 3.0f;
    static const struct option lo[] = {
        { "profile", 1, 0, 'p' }, { "frames", 1, 0, 'n' },
        { "len", 1, 0, 'l' },     { "cfo", 1, 0, 'c' },
        { "from", 1, 0, 'f' },    { "to", 1, 0, 't' },
        { "step", 1, 0, 's' },    { "seed", 1, 0, 'S' },
        { "csv", 0, 0, 'C' },
        { "cfo-max", 1, 0, 'M' }, { "cfo-step", 1, 0, 'T' },
        { "delay", 1, 0, 'D' },   { "ppm", 1, 0, 'P' },
        { "rand-delay", 0, 0, 'R' },
        { "echo", 1, 0, 'E' },    { "eq", 1, 0, 'Q' },
        { "target", 1, 0, 'G' },  { "chan", 1, 0, 'H' },
        { "tetra", 1, 0, 'J' },
        { "fading", 0, 0, 'K' },  { "phase-noise", 1, 0, 'L' },
        { "lo-leak", 1, 0, 1001 }, { "tx-iq", 1, 0, 1002 },
        { "rx-iq", 1, 0, 1003 },   { "rx-dc", 1, 0, 1004 },
        { "pa", 1, 0, 1005 },      { "cc", 0, 0, 1006 }   ,
        { "tx-dc", 1, 0, 1007 },   { "low-if", 1, 0, 1008 },
        { "rx-iq-comp", 1, 0, 1009 }, { "code", 1, 0, 1010 },
        { "evm-floor", 1, 0, 1020 },
        { "capture", 1, 0, 1011 }, { "capture-db", 1, 0, 1012 },
        { "sir-to", 1, 0, 1013 }, { "dpd", 1, 0, 1014 },
        { "dpd-loop", 1, 0, 1015 },
        { 0, 0, 0, 0 } };
    int ch;
    optind = 2;
    while ((ch = getopt_long(argc, argv, "", lo, NULL)) != -1) {
        switch (ch) {
        case 'p': profile = (unsigned)atoi(optarg); break;
        case 'n': o.frames = (unsigned)atoi(optarg); break;
        case 'l': o.len = (size_t)atoi(optarg); break;
        case 'c': o.cfo = atof(optarg); break;
        case 'f': o.from = atof(optarg); break;
        case 't': o.to = atof(optarg); break;
        case 's': o.step = atof(optarg); break;
        case 'S': o.seed = strtoull(optarg, NULL, 0); break;
        case 'C': csv = true; break;
        case 'M': o.cfo_max = atof(optarg); break;
        case 'D': o.delay = atof(optarg); break;
        case 'P': o.ppm = atof(optarg); break;
        case 'R': o.rand_delay = true; break;
        case 'T': o.cfo_step = atof(optarg); break;
        case 'E':
            if (o.n_echo < MAX_ECHO) {
                struct echo *e = &o.echo[o.n_echo++];
                e->phase_deg = 0;
                if (sscanf(optarg, "%lf:%lf:%lf", &e->delay_sym, &e->gain_db,
                           &e->phase_deg) < 2) {
                    fprintf(stderr, "--echo DELAY_SYM:GAIN_DB[:PHASE_DEG]\n");
                    return 2;
                }
            }
            break;
        case 'Q':
            o.eq_fb = 0;
            if (sscanf(optarg, "%d:%d", &o.eq_ff, &o.eq_fb) < 1)
                return 2;
            break;
        case 'G': o.target = atof(optarg); break;
        case 'H': chan = atof(optarg); break;
        case 'J':
            o.tetra = !strcmp(optarg, "tu") ? 1 : !strcmp(optarg, "ht") ? 2 : 0;
            if (!o.tetra) {
                fprintf(stderr, "--tetra tu|ht\n");
                return 2;
            }
            break;
        case 'K': o.fading = true; break;
        case 'L': o.phase_noise = atof(optarg); break;
        case 1020: o.evm_floor = atof(optarg); break;
        case 1001:
            switch (sscanf(optarg, "%lf:%lf", &o.leak_dbc, &o.leak_deg)) {
            case 1: o.leak_rand = true; break;
            case 2: o.leak_rand = false; break;
            default: return 2;
            }
            o.leak_on = true;
            break;
        case 1002:
            if (sscanf(optarg, "%f:%f", &o.imp.tx_iq_gain_db,
                       &o.imp.tx_iq_phase_deg) < 1)
                return 2;
            break;
        case 1003:
            if (sscanf(optarg, "%f:%f", &o.imp.rx_iq_gain_db,
                       &o.imp.rx_iq_phase_deg) < 1)
                return 2;
            break;
        case 1004:
            o.rxdc_deg = 45;
            if (sscanf(optarg, "%lf:%lf", &o.rxdc_dbc, &o.rxdc_deg) < 1)
                return 2;
            o.rxdc_on = true;
            break;
        case 1005: {
            char m[8];
            if (sscanf(optarg, "%7[a-z]:%f:%f", m, &o.imp.pa_backoff_db,
                       &o.imp.pa_smooth) < 2)
                return 2;
            o.imp.pa_model = !strcmp(m, "rapp") ? FART_RF_PA_RAPP
                           : !strcmp(m, "saleh") ? FART_RF_PA_SALEH : -1;
            if (o.imp.pa_model < 0) {
                fprintf(stderr, "--pa rapp|saleh:BACKOFF_DB[:P]\n");
                return 2;
            }
            break;
        }
        case 1006: opt_cc = true; break;
        case 1007:
            if (sscanf(optarg, "%lf:%lf", &o.txdc_i, &o.txdc_q) != 2)
                return 2;
            break;
        case 1008: o.fe.low_if_hz = atof(optarg); break;
        case 1009:
            if (!strcmp(optarg, "blind")) {
                o.fe.rx_iq = 1;
            } else if (sscanf(optarg, "%f:%f", &o.fe.rx_iq_gain_db,
                              &o.fe.rx_iq_phase_deg) >= 1) {
                o.fe.rx_iq = 2;
            } else {
                return 2;
            }
            break;
        case 1010:
            if (!strcmp(optarg, "ldpc")) {
                opt_code = FART_PHY_CODE_LDPC;
            } else if (!strcmp(optarg, "conv")) {
                opt_code = FART_PHY_CODE_CONV;
            } else {
                fprintf(stderr, "--code conv|ldpc\n");
                return 2;
            }
            break;
        case 1011: opt_capture = (float)atof(optarg); break;
        case 1012: cap_margin = (float)atof(optarg); break;
        case 1013: opt_sir_to = atof(optarg); break;
        case 1014: opt_dpd = (unsigned)atoi(optarg); break;
        case 1015: opt_dpd_loop_db = atof(optarg); break;
        default: return 2;
        }
    }
    unsigned np = fart_phy_profile_count();
    if (profile && !fart_phy_profile_get(profile)) {
        fprintf(stderr, "profile %u: unknown (1 to %u)\n", profile, np);
        return 2;
    }
    for (unsigned id = 1; id <= np; id++) {
        const struct fart_phy_profile *pr = fart_phy_profile_get(id);
        if ((!profile || id == profile) &&
            (o.len < 1 || o.len > pr->max_frame_len)) {
            fprintf(stderr, "--len: 1 to %zu bytes on profile %u\n",
                    pr->max_frame_len, id);
            return 2;
        }
    }
    if (o.frames < 1 || !(o.step > 0)) {
        fprintf(stderr, "--frames and --step must be above 0\n");
        return 2;
    }
    if (!strcmp(cmd, "profiles")) {
        cmd_profiles(stdout, csv);
    } else if (!strcmp(cmd, "per")) {
        for (unsigned id = 1; id <= np; id++)
            if (!profile || id == profile)
                run_per(stdout, id, &o);
    } else if (!strcmp(cmd, "psd")) {
        fart_phy_t *p = open_profile(profile ? profile : 0, NULL, NULL);
        const struct fart_phy_profile *pr =
            fart_phy_profile_get(profile);
        printf("# fart-phytest psd: profile %u %s\n", pr->id, pr->name);
        measure_bw(p, pr->sample_rate, 7, stdout);
        p->ops->destroy(p);
    } else if (!strcmp(cmd, "cfo")) {
        for (unsigned id = 1; id <= np; id++)
            if (!profile || id == profile)
                run_cfo(stdout, id, &o);
    } else if (!strcmp(cmd, "cpu")) {
        cmd_cpu(stdout, profile);
    } else if (!strcmp(cmd, "point")) {
        printf("id,name,len,frames,esn0_db,ebn0_db,snr_est_db\n");
        for (unsigned id = 1; id <= np; id++)
            if (!profile || id == profile)
                run_point(stdout, id, &o);
    } else if (!strcmp(cmd, "const")) {
        /* the equaliser output of the bursts of one profile at --to */
        const struct fart_phy_profile *pr =
            fart_phy_profile_get(profile);
        struct per_ctx c;
        fart_phy_t *p;

        if (!profile || !pr || !fart_phy_linear_profile_get(profile)) {
            fprintf(stderr, "const needs --profile N, a linear profile\n");
            return 2;
        }
        p = open_profile(profile, per_cb, &c);
        set_eq(p, &o);
        p = set_fe(p, &o, pr);
        const_phy = fart_phy_frontend_inner(p);
        const_out = stdout;
        printf("# fart-phytest const: profile %u %s, Es/N0 %.1f dB, MPDU "
               "%zu B, %u frames\ni,q\n", pr->id, pr->name, o.to, o.len,
               o.frames);
        per_point(p, &c, pr, &o, o.to, o.cfo, o.seed);
        p->ops->destroy(p);
    } else if (!strcmp(cmd, "latency")) {
        cmd_latency(stdout, profile, o.len);
    } else if (!strcmp(cmd, "papr")) {
        cmd_papr(stdout, profile);
    } else if (!strcmp(cmd, "capture")) {
        /* SIR grid: --from .. --sir-to, step --step */
        for (unsigned id = 1; id <= np; id++)
            if (!profile || id == profile)
                cmd_capture(stdout, id, &o, cap_margin);
    } else if (!strcmp(cmd, "aclr")) {
        cmd_aclr(stdout, profile, chan);
    } else {
        fprintf(stderr, "unknown command %s\n", cmd);
        return 2;
    }
    return 0;
}
