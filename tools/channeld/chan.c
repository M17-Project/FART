/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Signal processing of one link and its two stations, see chan.h. */
#define _GNU_SOURCE
#include <complex.h>
#include <math.h>
#include <string.h>

#include "chan.h"

static float db_amp(double db)
{
    if (isinf(db) && db < 0)
        return 0.0f;
    return (float)pow(10.0, db / 20.0);
}

/* ---- link ------------------------------------------------------------ */

void ch_link_seed(struct ch_link_state *l, uint64_t seed, const char *src,
                  const char *dst)
{
    uint64_t h = ch_hash_str(0, "link");
    const char *a = src, *b = dst;
    struct ch_rng r;

    h = ch_hash_str(h, src);
    h = ch_hash_str(h, dst);
    ch_rng_seed(&l->rng, seed ^ h);
    l->bad = false;
    l->bad_blocks = 0;
    /* The paths of the Doppler fading: from the two names in an order
     * that does not depend on the direction, so that A -> B and B -> A
     * fade together, as a real link does. */
    if (strcmp(a, b) > 0) {
        const char *t = a;
        a = b;
        b = t;
    }
    h = ch_hash_str(0, "jakes");
    h = ch_hash_str(h, a);
    h = ch_hash_str(h, b);
    ch_rng_seed(&r, seed ^ h);
    for (unsigned k = 0; k < CH_JAKES_PATHS; k++) {
        l->jk_alpha[k] = 2.0 * M_PI * (k + ch_rng_uniform(&r)) /
                         CH_JAKES_PATHS;
        l->jk_phi[k] = 2.0 * M_PI * ch_rng_uniform(&r);
    }
    l->jk_th0 = 2.0 * M_PI * ch_rng_uniform(&r);
}

void ch_link_configure(struct ch_link_state *l,
                       const struct ch_link_params *p)
{
    l->p = *p;
    l->amp = db_amp(p->gain_db);
    l->bad_amp = db_amp(p->ge_bad_db);
}

uint32_t ch_link_history(const struct ch_link_state *l)
{
    uint32_t taps = l->p.ntaps ? l->p.ntaps : 1;

    return l->amp > 0 ? l->p.delay + taps - 1 : 0;
}

/* The gain of the link in this block: the ramp and the Doppler fading
 * at the middle of the block. The mean power of the fading is 1. */
static void gain_step(struct ch_link_state *l, uint64_t block, uint32_t L,
                      uint32_t fs)
{
    double t = ((double)block + 0.5) * L / fs;
    double amp = l->amp;
    double complex h = 1.0;

    l->cplx = false;
    if (l->p.ramp_ms > 0 && amp > 0) {
        double u = (1e3 * t - l->p.ramp_start_ms) / l->p.ramp_ms;

        u = u < 0 ? 0 : u > 1 ? 1 : u;
        amp *= pow(10.0, l->p.ramp_db * u / 20.0);
    }
    if (l->p.fading == CH_FADE_RAYLEIGH || l->p.fading == CH_FADE_RICE) {
        double k = l->p.fading == CH_FADE_RICE ? l->p.rice_k : 0.0;
        double fd = l->p.doppler_hz;
        double complex d = 0;

        for (unsigned i = 0; i < CH_JAKES_PATHS; i++)
            d += cexp(I * (2.0 * M_PI * fd * cos(l->jk_alpha[i]) * t +
                           l->jk_phi[i]));
        d /= sqrt((double)CH_JAKES_PATHS);
        /* the direct path has the Doppler shift of a station that moves
         * at 45 degrees to it */
        h = sqrt(k / (k + 1.0)) * cexp(I * (l->jk_th0 + 2.0 * M_PI * 0.7 *
                                            fd * t)) +
            sqrt(1.0 / (k + 1.0)) * d;
        l->cplx = true;
    }
    l->gain = (fart_cf32_t)(amp * h);
}

void ch_link_step(struct ch_link_state *l, uint64_t block, uint32_t L,
                  uint32_t fs)
{
    double tb_ms = 1e3 * L / fs;
    double u;

    gain_step(l, block, L, fs);
    if (l->p.fading != CH_FADE_GE)
        return;
    /* Gilbert-Elliott: one step per block */
    u = ch_rng_uniform(&l->rng);
    if (!l->bad) {
        if (u < tb_ms / l->p.ge_good_ms)
            l->bad = true;
    } else {
        if (u < tb_ms / l->p.ge_bad_ms)
            l->bad = false;
    }
    if (l->bad)
        l->bad_blocks++;
}

fart_cf32_t ch_link_block_gain(const struct ch_link_state *l)
{
    fart_cf32_t a = l->gain;

    if (l->p.fading == CH_FADE_GE && l->bad)
        a *= l->bad_amp;
    return a;
}

void ch_link_add(const struct ch_link_state *l, fart_cf32_t a,
                 const fart_cf32_t *x, fart_cf32_t *y, uint32_t L)
{
    uint32_t nt = l->p.ntaps ? l->p.ntaps : 1;
    const fart_cf32_t *h = x - l->p.delay;

    if (l->p.ntaps == 0 && !l->cplx) {
        float ar = crealf(a); /* the usual case: a real gain */

        for (uint32_t n = 0; n < L; n++)
            y[n] += ar * h[n];
    } else if (l->p.ntaps == 0) {
        for (uint32_t n = 0; n < L; n++)
            y[n] += a * h[n];
    } else {
        for (uint32_t t = 0; t < nt; t++) {
            fart_cf32_t c = a * l->p.taps[t];
            const fart_cf32_t *ht = h - t;
            for (uint32_t n = 0; n < L; n++)
                y[n] += c * ht[n];
        }
    }
}

/* ---- station --------------------------------------------------------- */

void ch_station_seed(struct ch_station_state *s, uint64_t seed,
                     const char *name)
{
    memset(s, 0, sizeof(*s));
    ch_rng_seed(&s->noise_rng,
                seed ^ ch_hash_str(ch_hash_str(0, "noise"), name));
    ch_rng_seed(&s->imp_rng,
                seed ^ ch_hash_str(ch_hash_str(0, "impulse"), name));
    ch_rng_seed(&s->qrm_rng,
                seed ^ ch_hash_str(ch_hash_str(0, "qrm"), name));
    s->qrm_phase = (uint64_t)(ch_rng_uniform(&s->qrm_rng) * 1e9);
}

void ch_station_configure(struct ch_station_state *s,
                          const struct ch_station_params *p, uint32_t fs,
                          uint64_t seed, const char *name)
{
    const double *v = p->fe;
    struct fart_rf_impair c = {
        .sample_rate = fs,
        .seed = seed ^ ch_hash_str(ch_hash_str(0, "fe"), name),
        .lo_leak_i = (float)v[CH_FE_LO_LEAK_I],
        .lo_leak_q = (float)v[CH_FE_LO_LEAK_Q],
        .tx_iq_gain_db = (float)v[CH_FE_TX_IQ_GAIN_DB],
        .tx_iq_phase_deg = (float)v[CH_FE_TX_IQ_PHASE_DEG],
        .rx_iq_gain_db = (float)v[CH_FE_RX_IQ_GAIN_DB],
        .rx_iq_phase_deg = (float)v[CH_FE_RX_IQ_PHASE_DEG],
        .rx_dc_i = (float)v[CH_FE_RX_DC_I],
        .rx_dc_q = (float)v[CH_FE_RX_DC_Q],
        .pn_dbc_hz = v[CH_FE_PHASE_NOISE_DBC],
    };
    double ph = s->fe.pn_phase;
    uint64_t rng = s->fe.rng;

    s->sp = *p;
    if (s->fe_on && memcmp(&c, &s->fe.cfg, sizeof(c)) == 0)
        return;
    fart_rf_impair_init(&s->fe, &c);
    if (s->fe_on) {
        s->fe.pn_phase = ph;
        s->fe.rng = rng;
    }
    s->fe_on = fart_rf_impair_active(&c);
}

void ch_station_tx(struct ch_station_state *s, fart_cf32_t *x, uint32_t L,
                   uint32_t fs)
{
    double w = 2.0 * M_PI * s->sp.cfo_hz / fs;

    /* the faults of the transmitter are before its oscillator: the LO
     * leakage is a carrier at the carrier of the station */
    if (s->fe_on)
        fart_rf_impair_tx(&s->fe, x, L);
    if (s->sp.cfo_hz != 0.0) {
        double complex r = cexp(I * s->cfo_phase);
        double complex step = cexp(I * w);
        for (uint32_t n = 0; n < L; n++) {
            x[n] *= (fart_cf32_t)r;
            r *= step;
        }
    }
}

void ch_station_tick(struct ch_station_state *s, uint32_t L, uint32_t fs)
{
    s->cfo_phase = fmod(s->cfo_phase + 2.0 * M_PI * s->sp.cfo_hz *
                        (double)L / fs, 2.0 * M_PI);
}

/*
 * Impulsive noise: Gaussian pulses of impulse_us at impulse_dbfs. The
 * pulse starts are a Poisson process of impulse_rate_hz (exponential gaps
 * from start to start; a gap shorter than a pulse joins the two pulses).
 * Own generator, so that the other random streams do not change when the
 * pulses are switched on.
 */
static void add_impulses(struct ch_station_state *r, fart_cf32_t *y,
                         uint32_t L, uint32_t fs_)
{
    const struct ch_station_params *p = &r->sp;
    const double fs = fs_;
    uint64_t plen;
    float sigma;
    uint32_t n = 0;

    if (!(p->impulse_rate_hz > 0.0) || !(p->impulse_us > 0.0) ||
        !isfinite(p->impulse_dbfs)) {
        r->imp_armed = false;
        r->imp_left = 0;
        return;
    }
    plen = (uint64_t)llround(p->impulse_us * 1e-6 * fs);
    if (plen < 1)
        plen = 1;
    sigma = (float)sqrt(pow(10.0, p->impulse_dbfs / 10.0) / 2.0);
    if (!r->imp_armed) {
        r->imp_wait = (uint64_t)(-log(1.0 - ch_rng_uniform(&r->imp_rng)) *
                                 fs / p->impulse_rate_hz);
        r->imp_armed = true;
    }
    while (n < L) {
        if (r->imp_left == 0) {
            uint64_t gap;

            if (r->imp_wait >= L - n) {
                r->imp_wait -= L - n;
                return;
            }
            n += (uint32_t)r->imp_wait;
            gap = (uint64_t)(-log(1.0 - ch_rng_uniform(&r->imp_rng)) * fs /
                             p->impulse_rate_hz);
            r->imp_left = plen;
            r->imp_wait = gap > plen ? gap - plen : 0;
            r->imp_pulses++;
        }
        for (; n < L && r->imp_left; n++, r->imp_left--) {
            float a, b;
            ch_rng_gauss2(&r->imp_rng, sigma, &a, &b);
            y[n] += a + b * I;
        }
    }
}

/*
 * Foreign transmitter (qrm_*): on for qrm_on_ms of each qrm_period_ms of
 * medium time, shifted by the seeded qrm_phase of the receiver; a carrier
 * with a continuous phase, an FM signal or Gaussian noise of qrm_dbfs.
 * Own generator, as the impulses.
 */
static void add_qrm(struct ch_station_state *r, fart_cf32_t *y, uint32_t L,
                    uint32_t fs_, uint64_t t_rx)
{
    const struct ch_station_params *p = &r->sp;
    const double fs = fs_;
    uint64_t per, on, t0 = t_rx + r->qrm_phase;
    double amp;
    /* FM: one-pole low-pass of 1.5 kHz on white noise, scaled to an RMS
     * of 1, so the deviation has the RMS qrm_dev_hz */
    double a = 1.0 - exp(-2.0 * M_PI * 1500.0 / fs);
    float sig = (float)sqrt((2.0 - a) / a);

    if (!isfinite(p->qrm_dbfs))
        return;
    amp = sqrt(pow(10.0, p->qrm_dbfs / 10.0));
    per = (uint64_t)llround(p->qrm_period_ms * 1e-3 * fs);
    on = (uint64_t)llround(p->qrm_on_ms * 1e-3 * fs);
    for (uint32_t n = 0; n < L; n++) {
        bool keyed = !per || !on || on >= per || (t0 + n) % per < on;
        double f = p->qrm_offset_hz;

        if (p->qrm_kind == CH_QRM_FM) {
            float g, unused;

            ch_rng_gauss2(&r->qrm_rng, sig, &g, &unused);
            r->qrm_mod += a * (g - r->qrm_mod);
            f += p->qrm_dev_hz * r->qrm_mod;
        }
        if (keyed && p->qrm_kind == CH_QRM_NOISE) {
            float x, z;

            ch_rng_gauss2(&r->qrm_rng, (float)(amp / sqrt(2.0)), &x, &z);
            y[n] += x + z * I;
        } else if (keyed) {
            y[n] += (float)amp * cexpf(2.0f * (float)M_PI * I *
                                       (float)r->qrm_osc);
        }
        if (keyed)
            r->qrm_samples++;
        r->qrm_osc += f / fs;
        r->qrm_osc -= floor(r->qrm_osc);
    }
}

void ch_station_rx(struct ch_station_state *s, fart_cf32_t *y, uint32_t L,
                   uint32_t fs, uint64_t t0, double noise_dbfs)
{
    if (isfinite(noise_dbfs)) {
        float sigma = (float)sqrt(pow(10.0, noise_dbfs / 10.0) / 2.0);
        for (uint32_t n = 0; n < L; n++) {
            float a, b;
            ch_rng_gauss2(&s->noise_rng, sigma, &a, &b);
            y[n] += a + b * I;
        }
    }
    add_impulses(s, y, L, fs);
    add_qrm(s, y, L, fs, t0);
    if (s->fe_on)
        fart_rf_impair_rx(&s->fe, y, L);
}
