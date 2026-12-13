/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Analogue front end of a zero-IF transceiver: fault model and digital
 * corrections. See fart/frontend.h.
 */
#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fart/frontend.h"
#include "fe/fsum.h"

/* ------------------------------------------------------------------ */
/* Fault model                                                         */

/* Saleh 1981, TWT amplifier: A(r) = aa r / (1 + ba r^2),
 * Phi(r) = ap r^2 / (1 + bp r^2); the largest output is at
 * r = 1 / sqrt(ba). */
#define SALEH_AA 2.1587f
#define SALEH_BA 1.1517f
#define SALEH_AP 4.0033f
#define SALEH_BP 9.1040f

static uint64_t fe_rng(uint64_t *s) /* splitmix64 */
{
    uint64_t z = (*s += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0xbf58476d1ce4e5b9ull;
    return z ^ (z >> 31);
}

/* exp(j a) */
static fart_cf32_t fe_cis(float a)
{
    return cosf(a) + I * sinf(a);
}

static float fe_gauss(uint64_t *s) /* variance 1 */
{
    /* 24 bits per uniform value: the tail reaches 5.8 deviations */
    float u1 = ((float)(fe_rng(s) >> 40) + 0.5f) * (1.0f / 16777216.0f);
    float u2 = ((float)(fe_rng(s) >> 40) + 0.5f) * (1.0f / 16777216.0f);
    return sqrtf(-2.0f * logf(u1)) * cosf(2.0f * (float)M_PI * u2);
}

float fart_rf_image_rejection_db(float gain_db, float phase_deg)
{
    fart_cf32_t mu, nu;
    fart_rf_iq_coeff(gain_db, phase_deg, false, &mu, &nu);
    float n = crealf(nu * conjf(nu));
    if (n < 1e-20f)
        return 200.0f;
    return 10.0f * log10f(crealf(mu * conjf(mu)) / n);
}

bool fart_rf_impair_active(const struct fart_rf_impair *c)
{
    return c->tx_iq_gain_db != 0 || c->tx_iq_phase_deg != 0 ||
           c->lo_leak_i != 0 || c->lo_leak_q != 0 ||
           c->pa_model != FART_RF_PA_NONE || c->pn_dbc_hz != 0 ||
           c->rx_iq_gain_db != 0 || c->rx_iq_phase_deg != 0 ||
           c->rx_dc_i != 0 || c->rx_dc_q != 0;
}

void fart_rf_impair_init(struct fart_rf_impair_state *s,
                         const struct fart_rf_impair *cfg)
{
    memset(s, 0, sizeof(*s));
    s->cfg = *cfg;
    s->tx_iq = cfg->tx_iq_gain_db != 0 || cfg->tx_iq_phase_deg != 0;
    s->rx_iq = cfg->rx_iq_gain_db != 0 || cfg->rx_iq_phase_deg != 0;
    fart_rf_iq_coeff(cfg->tx_iq_gain_db, cfg->tx_iq_phase_deg, false, &s->tx_mu,
             &s->tx_nu);
    fart_rf_iq_coeff(cfg->rx_iq_gain_db, cfg->rx_iq_phase_deg, true, &s->rx_mu,
             &s->rx_nu);
    if (cfg->pn_dbc_hz != 0 && cfg->sample_rate) {
        /* Wiener phase noise: L(f) = D / (4 pi^2 f^2) with the variance
         * D of the phase step per second */
        float fo = cfg->pn_offset_hz > 0 ? cfg->pn_offset_hz : 1e4f;
        float var = 4.0f * (float)(M_PI * M_PI) * fo * fo *
                    powf(10.0f, cfg->pn_dbc_hz / 10.0f) /
                    (float)cfg->sample_rate;
        s->pn_sigma = sqrtf(var);
    }
    s->rng = cfg->seed ? cfg->seed : 1;
    s->pa_sat = (cfg->pa_ref_rms > 0 ? cfg->pa_ref_rms : 1.0f) *
                powf(10.0f, cfg->pa_backoff_db / 20.0f);
}

void fart_rf_impair_tx(struct fart_rf_impair_state *s, fart_cf32_t *x,
                       size_t n)
{
    const struct fart_rf_impair *c = &s->cfg;
    fart_cf32_t leak = c->lo_leak_i + I * c->lo_leak_q;
    if (s->tx_iq)
        for (size_t i = 0; i < n; i++)
            x[i] = s->tx_mu * x[i] + s->tx_nu * conjf(x[i]);
    if (leak != 0)
        for (size_t i = 0; i < n; i++)
            x[i] += leak;
    if (c->pa_model == FART_RF_PA_RAPP) {
        float p2 = 2.0f * (c->pa_smooth > 0 ? c->pa_smooth : 2.0f);
        for (size_t i = 0; i < n; i++) {
            float r = cabsf(x[i]) / s->pa_sat;
            x[i] /= powf(1.0f + powf(r, p2), 1.0f / p2);
        }
    } else if (c->pa_model == FART_RF_PA_SALEH) {
        /* input level 1 / sqrt(ba) of the model = saturation; the small
         * signal gain is set to 1 */
        float sc = 1.0f / (sqrtf(SALEH_BA) * s->pa_sat);
        for (size_t i = 0; i < n; i++) {
            float r = cabsf(x[i]) * sc, r2 = r * r;
            float am = 1.0f / (1.0f + SALEH_BA * r2);
            float pm = SALEH_AP * r2 / (1.0f + SALEH_BP * r2);
            x[i] *= am * fe_cis(pm);
        }
    }
}

void fart_rf_impair_rx(struct fart_rf_impair_state *s, fart_cf32_t *x,
                       size_t n)
{
    const struct fart_rf_impair *c = &s->cfg;
    fart_cf32_t dc = c->rx_dc_i + I * c->rx_dc_q;
    if (s->pn_sigma > 0)
        for (size_t i = 0; i < n; i++) {
            s->pn_phase += s->pn_sigma * fe_gauss(&s->rng);
            if (s->pn_phase > (float)M_PI)
                s->pn_phase -= 2.0f * (float)M_PI;
            else if (s->pn_phase < -(float)M_PI)
                s->pn_phase += 2.0f * (float)M_PI;
            x[i] *= fe_cis(s->pn_phase);
        }
    if (s->rx_iq)
        for (size_t i = 0; i < n; i++)
            x[i] = s->rx_mu * x[i] + s->rx_nu * conjf(x[i]);
    if (dc != 0)
        for (size_t i = 0; i < n; i++)
            x[i] += dc;
}

/* ------------------------------------------------------------------ */
/* Lookup table predistorter                                           */

/* The sums of fart_rf_dpd_learn() run over all samples of a recording,
 * up to millions: compensated sums (fsum.h). */
struct dpd_bin {
    struct fart_fsum re, im, d;
};

float fart_rf_dpd_learn(struct fart_rf_dpd *d, const fart_cf32_t *x,
                        const fart_cf32_t *y, size_t n)
{
    struct fart_fsum ps = { 0.0f, 0.0f };
    for (size_t i = 0; i < n; i++)
        fart_fsum_add(&ps, crealf(x[i]) * crealf(x[i]) +
                           cimagf(x[i]) * cimagf(x[i]));
    float p = fart_fsum_get(&ps);
    if (n == 0 || p <= 0)
        return NAN;
    float rms = sqrtf(p / (float)n);
    /* loop gain from the small samples, where the PA is linear */
    struct fart_fsum nre = { 0.0f, 0.0f }, nim = { 0.0f, 0.0f },
                     dn = { 0.0f, 0.0f };
    for (size_t i = 0; i < n; i++)
        if (cabsf(x[i]) < rms / 3.0f) {
            fart_cf32_t c = y[i] * conjf(x[i]);
            fart_fsum_add(&nre, crealf(c));
            fart_fsum_add(&nim, cimagf(c));
            fart_fsum_add(&dn, crealf(x[i]) * crealf(x[i]) +
                               cimagf(x[i]) * cimagf(x[i]));
        }
    float den = fart_fsum_get(&dn);
    if (den <= 0)
        return NAN;
    fart_cf32_t g0 = (fart_fsum_get(&nre) + I * fart_fsum_get(&nim)) / den;
    /* per bin: the ratio of the output to the wanted output */
    unsigned nb = d->nbins;
    struct dpd_bin bin[FART_RF_DPD_MAX_BINS + 1];
    memset(bin, 0, (nb + 1) * sizeof(bin[0]));
    struct fart_fsum e = { 0.0f, 0.0f };
    for (size_t i = 0; i < n; i++) {
        fart_cf32_t yy = y[i] / g0;
        fart_cf32_t xx = x[i];
        fart_cf32_t df = yy - xx;
        fart_fsum_add(&e, crealf(df) * crealf(df) + cimagf(df) * cimagf(df));
        float u = cabsf(x[i]) / d->max_in * (float)nb;
        if (u > (float)nb)
            u = (float)nb;
        unsigned k = (unsigned)u;
        float f = u - (float)k;
        float x2 = crealf(xx) * crealf(xx) + cimagf(xx) * cimagf(xx);
        fart_cf32_t c = yy * conjf(xx);
        fart_fsum_add(&bin[k].re, (1.0f - f) * crealf(c));
        fart_fsum_add(&bin[k].im, (1.0f - f) * cimagf(c));
        fart_fsum_add(&bin[k].d, (1.0f - f) * x2);
        if (k < nb) {
            fart_fsum_add(&bin[k + 1].re, f * crealf(c));
            fart_fsum_add(&bin[k + 1].im, f * cimagf(c));
            fart_fsum_add(&bin[k + 1].d, f * x2);
        }
    }
    for (unsigned k = 0; k <= nb; k++) {
        float rd = fart_fsum_get(&bin[k].d);
        if (rd <= 0)
            continue;
        fart_cf32_t r = (fart_fsum_get(&bin[k].re) +
                         I * fart_fsum_get(&bin[k].im)) / rd;
        if (cabsf(r) < 1e-3f)
            continue;
        fart_cf32_t g = d->g[k] / r;
        /* no gain beyond the limit of the input */
        float a = (float)k / (float)nb * d->max_in;
        if (a > 0 && cabsf(g) * a > d->lim_in)
            g *= d->lim_in / (cabsf(g) * a);
        d->g[k] = g;
    }
    return 10.0f * log10f(fart_fsum_get(&e) / p);
}

/* ------------------------------------------------------------------ */
/* TX DC offset table                                                  */

int fart_rf_txdc_parse(struct fart_rf_txdc *t, const char *s)
{
    memset(t, 0, sizeof(*t));
    while (*s) {
        while (*s == ' ' || *s == '\t' || *s == ',')
            s++;
        if (!*s)
            break;
        if (t->n >= FART_RF_TXDC_LEVELS)
            return -1;
        char *e;
        float a = strtof(s, &e), b;
        if (e == s || *e != ':')
            return -1;
        s = e + 1;
        b = strtof(s, &e);
        if (e == s)
            return -1;
        s = e;
        if (!(a >= -1.0f && a <= 1.0f) || !(b >= -1.0f && b <= 1.0f))
            return -1;
        while (*s == ' ' || *s == '\t')
            s++;
        if (*s && *s != ',')
            return -1;
        t->dc[t->n++] = a + I * b;
    }
    return (int)t->n;
}

/* ------------------------------------------------------------------ */
/* PHY wrapper                                                         */

struct fe_phy {
    struct fart_phy base;
    fart_phy_t *inner;
    float f;                   /* low IF, cycles per sample */
    float rx_phase;
    struct fart_rf_shift_stream tx;   /* low-IF shift of a burst in pieces */
    bool have_next;
    fart_sample_t next;
    int rx_iq;
    struct fart_rf_iqcomp iq;
    fart_cf32_t *buf;
    size_t buf_cap;
};

static const struct fart_phy_ops fe_ops, fe_ops_pull;

static struct fe_phy *to_fe(fart_phy_t *p)
{
    return (struct fe_phy *)p;
}

static int fe_get_info(fart_phy_t *p, struct fart_phy_info *info)
{
    struct fe_phy *w = to_fe(p);
    return w->inner->ops->get_info(w->inner, info);
}

static size_t fe_airtime(fart_phy_t *p, size_t len)
{
    struct fe_phy *w = to_fe(p);
    return w->inner->ops->airtime(w->inner, len);
}

static long fe_modulate(fart_phy_t *p, const uint8_t *frame, size_t len,
                        fart_cf32_t *out, size_t out_cap)
{
    struct fe_phy *w = to_fe(p);
    long n = w->inner->ops->modulate(w->inner, frame, len, out, out_cap);
    if (n > 0 && w->f != 0) {
        /* the phase of the shift at the burst start has no meaning: the
         * receiver finds the carrier phase of every burst */
        float ph = 0;
        fart_rf_shift(out, (size_t)n, w->f, &ph);
    }
    return n;
}

/*
 * modulate() in pieces. The shift of fart_rf_shift() over the whole
 * burst sets its phasor again every 256 samples from the burst start;
 * the pieces do the same at the same samples, so that they give the
 * same bits as fe_modulate().
 */
static long fe_mod_begin(fart_phy_t *p, const uint8_t *frame, size_t len)
{
    struct fe_phy *w = to_fe(p);
    fart_rf_shift_begin(&w->tx, w->f);
    return w->inner->ops->mod_begin(w->inner, frame, len);
}

static size_t fe_mod_pull(fart_phy_t *p, fart_cf32_t *out, size_t n)
{
    struct fe_phy *w = to_fe(p);
    size_t m = w->inner->ops->mod_pull(w->inner, out, n);
    fart_rf_shift_pull(&w->tx, out, m);
    return m;
}

static int fe_receive(fart_phy_t *p, const fart_cf32_t *iq, size_t n,
                      fart_sample_t first)
{
    struct fe_phy *w = to_fe(p);
    if (w->f == 0 && w->rx_iq == 0)
        return w->inner->ops->receive(w->inner, iq, n, first);
    if (n > w->buf_cap) {
        fart_cf32_t *nb = realloc(w->buf, n * sizeof(*nb));
        if (!nb)
            return -1;
        w->buf = nb;
        w->buf_cap = n;
    }
    if (w->rx_iq) {
        /* learn from the idle channel only: a burst with a carrier is
         * not circular */
        if (w->rx_iq == 1 && !w->inner->ops->rx_busy(w->inner))
            fart_rf_iqcomp_learn(&w->iq, iq, n);
    }
    memcpy(w->buf, iq, n * sizeof(*iq));
    if (w->rx_iq)
        fart_rf_iqcomp_apply(&w->iq, w->buf, n);
    if (w->f != 0) {
        if (!w->have_next || first != w->next)
            w->rx_phase = 0;
        fart_rf_shift(w->buf, n, -w->f, &w->rx_phase);
    }
    w->have_next = true;
    w->next = first + n;
    return w->inner->ops->receive(w->inner, w->buf, n, first);
}

static void fe_rx_gap(fart_phy_t *p)
{
    struct fe_phy *w = to_fe(p);
    w->have_next = false;
    w->inner->ops->rx_gap(w->inner);
}

static bool fe_rx_busy(fart_phy_t *p)
{
    struct fe_phy *w = to_fe(p);
    return w->inner->ops->rx_busy(w->inner);
}

static void fe_destroy(fart_phy_t *p)
{
    struct fe_phy *w = to_fe(p);
    w->inner->ops->destroy(w->inner);
    free(w->buf);
    free(w);
}

static const struct fart_phy_ops fe_ops = {
    .get_info = fe_get_info,
    .airtime = fe_airtime,
    .modulate = fe_modulate,
    .receive = fe_receive,
    .rx_gap = fe_rx_gap,
    .rx_busy = fe_rx_busy,
    .destroy = fe_destroy,
};

/* The same with the burst in pieces, for an inner PHY that has them. */
static const struct fart_phy_ops fe_ops_pull = {
    .get_info = fe_get_info,
    .airtime = fe_airtime,
    .modulate = fe_modulate,
    .receive = fe_receive,
    .rx_gap = fe_rx_gap,
    .rx_busy = fe_rx_busy,
    .destroy = fe_destroy,
    .mod_begin = fe_mod_begin,
    .mod_pull = fe_mod_pull,
};

fart_phy_t *fart_phy_frontend_wrap(fart_phy_t *inner, uint32_t sample_rate,
                                   const struct fart_rf_config *cfg)
{
    struct fart_phy_info info;
    if (!inner || !sample_rate || inner->ops->get_info(inner, &info) != 0)
        return NULL;
    if (cfg->rx_iq < 0 || cfg->rx_iq > 2)
        return NULL;
    if (fabsf(cfg->low_if_hz) + info.occupied_bw_hz / 2.0f >=
        (float)sample_rate / 2.0f)
        return NULL;
    struct fe_phy *w = calloc(1, sizeof(*w));
    if (!w)
        return NULL;
    w->base.ops = inner->ops->mod_begin && inner->ops->mod_pull
                ? &fe_ops_pull : &fe_ops;
    w->inner = inner;
    w->f = cfg->low_if_hz / (float)sample_rate;
    w->rx_iq = cfg->rx_iq;
    fart_rf_iqcomp_init(&w->iq, (cfg->rx_iq_tau_s > 0 ? cfg->rx_iq_tau_s
                                                      : 2.0f) *
                                    (float)sample_rate);
    if (cfg->rx_iq == 2)
        fart_rf_iqcomp_set(&w->iq, cfg->rx_iq_gain_db, cfg->rx_iq_phase_deg);
    return &w->base;
}

fart_phy_t *fart_phy_frontend_inner(fart_phy_t *p)
{
    return p && (p->ops == &fe_ops || p->ops == &fe_ops_pull)
           ? to_fe(p)->inner : p;
}

const struct fart_rf_iqcomp *fart_phy_frontend_iqcomp(fart_phy_t *p)
{
    return p && (p->ops == &fe_ops || p->ops == &fe_ops_pull)
           ? &to_fe(p)->iq : NULL;
}
