/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The modulators of the bursts (stage mod of the transmitter): the
 * header and the coded bits of a burst to its samples at the profile
 * rate, in pieces. See fart/fe.h; the bursts are described in cgmsk.c
 * and lphy.c.
 */
#include <complex.h>
#include <math.h>
#include <string.h>

#include "fart/fe.h"
#include "fe_mem.h"
#include "gburst.h"
#include "geom.h"
#include "lburst.h"

struct fart_fe_mod {
    const struct fart_phy_profile *pr;
    uint8_t framing;           /* FART_PHY_FRAMING_*                     */
    size_t max_bits;           /* coded bits of the longest burst        */
    size_t n, pos;             /* samples of the burst, samples made     */
    size_t S;                  /* symbols of the burst                   */
    /* GMSK */
    struct cg_pulse gp;
    struct cg_whiten wh;
    int8_t *alpha;
    struct cg_synth_cnt cnt;
    float *acc;                /* scratch of cg_pulse_build()            */
    /* linear */
    const struct fart_phy_linear_profile *lin;
    struct lp_pulse lp;
    fart_cf32_t *sym;
};

static size_t max_coded_bits(const struct fart_phy_profile *pr)
{
    size_t a = fart_coded_bits(FART_PHY_CODE_CONV, pr, pr->max_frame_len);
    size_t b = fart_coded_bits(FART_PHY_CODE_LDPC, pr, pr->max_frame_len);
    return a > b ? a : b;
}

/* The layout of a modulator in its block, also for counting (o NULL). */
static fart_fe_mod_t *mod_layout(struct fe_mem *m,
                                 const struct fart_phy_profile *pr)
{
    fart_fe_mod_t *o = fe_mem_take(m, sizeof(*o));
    size_t bits = max_coded_bits(pr);
    if (pr->framing == FART_PHY_FRAMING_LINEAR) {
        const struct fart_phy_linear_profile *lin =
            fart_phy_linear_profile_get(pr->id);
        unsigned spsq = lin->sps16 * (LP_Q / 16u);
        size_t pn = lp_pulse_len(pr->m, spsq);
        size_t nd = (bits + lin->bits_per_symbol - 1u) / lin->bits_per_symbol;
        size_t S = LP_TRAIN_SYMS + nd +
                   (nd + lin->pilot_period - 1u) / lin->pilot_period;
        float *tab = fe_mem_take(m, pn * sizeof(float));
        fart_cf32_t *sym = fe_mem_take(m, (S + 1) * sizeof(fart_cf32_t));
        if (!o)
            return NULL;
        o->lin = lin;
        o->lp.m = pr->m;
        o->lp.spsq = spsq;
        o->lp.a = pr->bt;
        o->lp.tab = tab;
        o->lp.n = pn;
        o->sym = sym;
    } else {
        unsigned k = pr->k;
        size_t npn = CG_HDR_SYMS / 8 + bits / 8 + 1;
        float *qf = fe_mem_take(m, cg_qfine_len(k) * sizeof(float));
        fart_cf32_t *wav = fe_mem_take(m, cg_wav_len(k) * sizeof(fart_cf32_t));
        float *acc = fe_mem_take(m, cg_qfine_len(k) * sizeof(float));
        uint8_t *pnseq = fe_mem_take(m, npn);
        int8_t *alpha = fe_mem_take(m, cg_burst_syms(FART_PHY_CODE_CONV, pr,
                                                     0) + bits + 16);
        if (!o)
            return NULL;
        o->gp.k = k;
        o->gp.bt = pr->bt;
        o->gp.qfine = qf;
        o->gp.qfine_n = cg_qfine_len(k);
        o->gp.wav = wav;
        o->acc = acc;
        o->wh.pnseq = pnseq;
        o->alpha = alpha;
    }
    o->pr = pr;
    o->framing = pr->framing;
    o->max_bits = bits;
    return o;
}

static const struct fart_phy_profile *mod_profile(
    const struct fart_fe_mod_config *cfg)
{
    const struct fart_phy_profile *pr =
        cfg ? fart_phy_profile_get(cfg->profile) : NULL;
    if (!pr)
        return NULL;
    if (pr->framing == FART_PHY_FRAMING_LINEAR)
        return fart_phy_linear_profile_get(pr->id) ? pr : NULL;
    if (pr->framing == FART_PHY_FRAMING_GMSK)
        return pr->k >= 2 && pr->k <= CG_MAX_K ? pr : NULL;
    return NULL;
}

size_t fart_fe_mod_mem_size(const struct fart_fe_mod_config *cfg)
{
    const struct fart_phy_profile *pr = mod_profile(cfg);
    struct fe_mem mm;
    if (!pr)
        return 0;
    fe_mem_start(&mm, NULL, 0);
    mod_layout(&mm, pr);
    return fe_mem_size(&mm);
}

fart_fe_mod_t *fart_fe_mod_init(void *mem, size_t size,
                                const struct fart_fe_mod_config *cfg)
{
    const struct fart_phy_profile *pr = mod_profile(cfg);
    struct fe_mem mm;
    if (!pr || !mem || size < fart_fe_mod_mem_size(cfg))
        return NULL;
    fe_mem_start(&mm, mem, size);
    fart_fe_mod_t *o = mod_layout(&mm, pr);
    if (!o || mm.short_)
        return NULL;
    if (o->framing == FART_PHY_FRAMING_LINEAR) {
        lp_pulse_build(&o->lp);
    } else {
        cg_pulse_build(&o->gp, o->acc);
        cg_whiten_build(&o->wh, CG_HDR_SYMS / 8 + o->max_bits / 8 + 1);
    }
    return o;
}

long fart_fe_mod_begin(fart_fe_mod_t *o, const uint8_t *hdr,
                       const uint8_t *coded, size_t nbits)
{
    o->n = o->pos = 0;
    if (nbits > o->max_bits)
        return -1;
    if (o->framing == FART_PHY_FRAMING_LINEAR) {
        unsigned bps = o->lin->bits_per_symbol;
        unsigned pp = o->lin->pilot_period;
        size_t nd = (nbits + bps - 1u) / bps;
        o->S = lp_burst_symbols(o->sym, hdr, coded, nbits, nd, bps, pp);
        o->n = lp_burst_samples(o->lp.m, o->lp.spsq, o->S);
    } else {
        if (nbits % 8u)
            return -1;
        o->S = cg_burst_alpha(&o->wh, o->alpha, hdr, coded, nbits / 8u);
        o->n = o->S * o->gp.k;
        o->cnt.m = 0;
        o->cnt.cnt = 0;
    }
    return (long)o->n;
}

size_t fart_fe_mod_pull(fart_fe_mod_t *o, fart_cf32_t *out, size_t n)
{
    size_t m = o->n - o->pos < n ? o->n - o->pos : n;
    if (!m)
        return 0;
    if (o->framing == FART_PHY_FRAMING_LINEAR) {
        lp_synth(&o->lp, o->sym, o->S, 0, o->lin->tx_rms, o->pos, m, out);
        /* a rare peak above full scale: keep the phase, limit the level */
        for (size_t i = 0; i < m; i++) {
            float p2 = crealf(out[i]) * crealf(out[i]) +
                       cimagf(out[i]) * cimagf(out[i]);
            if (p2 > 1.0f)
                out[i] /= sqrtf(p2);
        }
    } else {
        cg_synth_c(&o->gp, o->alpha, o->S, 0, o->pos, m, out, &o->cnt);
    }
    o->pos += m;
    return m;
}
