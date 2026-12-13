/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The linear burst of FART: see lburst.h. */
#include <string.h>

#include "conv.h"
#include "geom.h"
#include "lburst.h"

const char lp_sync_bits[LP_SYNC_SYMS + 1] =
    "1000100100110100010100001000011110110001101011000110110011010100";

const fart_cf32_t lp_jpow[4] = { 1, I, -1, -I };

/* Root raised cosine, t in symbols, unit energy. The table points t are
 * multiples of 1 / spsq, so a point is either on one of the removable
 * singularities (t = 0, |t| = 1 / (4 a)) up to rounding, or at least
 * 1 / spsq away from it, where the quotient keeps its digits in float. */
static float rrc(float t, float a)
{
    const float pi = (float)M_PI;
    if (fabsf(t) < 1e-4f)
        return 1.0f - a + 4.0f * a / pi;
    if (fabsf(fabsf(t) - 1.0f / (4.0f * a)) < 1e-4f)
        return a / (float)M_SQRT2 * ((1.0f + 2.0f / pi) * sinf(pi / (4.0f * a)) +
                                     (1.0f - 2.0f / pi) * cosf(pi / (4.0f * a)));
    float x = 4.0f * a * t;
    return (sinf(pi * t * (1.0f - a)) + x * cosf(pi * t * (1.0f + a))) /
           (pi * t * (1.0f - x * x));
}

void lp_pulse_build(struct lp_pulse *pu)
{
    unsigned spsq = pu->spsq;
    for (size_t i = 0; i < pu->n; i++)
        pu->tab[i] = rrc((float)((long)i - (long)(pu->m * spsq)) / (float)spsq,
                         pu->a);
}

void lp_synth(const struct lp_pulse *pu, const fart_cf32_t *a, size_t S,
              unsigned sub, float amp, size_t i0, size_t n, fart_cf32_t *out)
{
    long spsq = (long)pu->spsq, span = 2 * (long)pu->m * spsq;
    for (size_t i = i0; i < i0 + n; i++) {
        /* u = time since the start of the pulse of symbol s, 1/LP_Q sample */
        long t = (long)i * (long)LP_Q - (long)sub;
        long s_hi = t >= 0 ? t / spsq : -1;
        long s_lo = t - span > 0 ? (t - span + spsq - 1) / spsq : 0;
        if (s_hi >= (long)S)
            s_hi = (long)S - 1;
        float re = 0, im = 0;
        for (long s = s_lo; s <= s_hi; s++) {
            float p = pu->tab[t - s * spsq];
            re += crealf(a[s]) * p;
            im += cimagf(a[s]) * p;
        }
        out[i - i0] = amp * re + I * (amp * im);
    }
}

size_t lp_data_syms(int code, const struct fart_phy_profile *pr,
                    const struct fart_phy_linear_profile *lin, size_t len)
{
    return (fart_coded_bits(code, pr, len) + lin->bits_per_symbol - 1u) /
           lin->bits_per_symbol;
}

size_t lp_burst_syms(int code, const struct fart_phy_profile *pr,
                     const struct fart_phy_linear_profile *lin, size_t len,
                     unsigned pp)
{
    size_t nd = lp_data_syms(code, pr, lin, len);
    return LP_TRAIN_SYMS + nd + (nd + pp - 1u) / pp;
}

void lp_make_header(const struct fart_phy_profile *pr, size_t len,
                    int code, unsigned rv, uint8_t *h)
{
    bool ldpc = fart_pfec_is_ldpc(code, pr);
    h[0] = pr->id;
    h[1] = (uint8_t)((ldpc ? 0x80u : 0u) | (ldpc ? (rv & 3u) << 5 : 0u) |
                     ((len >> 8) & 0x1fu));
    h[2] = (uint8_t)(len & 0xff);
    h[3] = fart_hdr_crc8(h, 3, LP_HDR_CRC_INIT);
}

void lp_sync_syms(fart_cf32_t *a)
{
    for (unsigned i = 0; i < LP_SYNC_SYMS; i++)
        a[i] = (lp_sync_bits[i] == '1' ? 1.0f : -1.0f) * lp_jpow[i & 3u];
}

void lp_hdr_syms(const uint8_t *hdr, fart_cf32_t *a)
{
    uint8_t he[LP_HDR_SYMS / 8];
    fart_conv_encode(FART_CONV_K9_R12, hdr, LP_HDR_BYTES, he);
    uint16_t pn = 0x1ff;
    for (unsigned i = 0; i < LP_HDR_SYMS; i++) {
        unsigned v = ((he[i / 8] >> (7 - i % 8)) & 1u) ^ pn9(&pn);
        a[i] = (v ? 1.0f : -1.0f) * lp_jpow[(LP_SYNC_SYMS + i) & 3u];
    }
}

size_t lp_burst_symbols(fart_cf32_t *a, const uint8_t *hdr,
                        const uint8_t *coded, size_t nbits, size_t nd,
                        unsigned bps, unsigned pp)
{
    lp_sync_syms(a);
    lp_hdr_syms(hdr, a + LP_SYNC_SYMS);
    size_t n = LP_TRAIN_SYMS;
    if (!coded)
        return n;
    unsigned pst = LP_PILOT_SEED;
    uint16_t pn = 0x1ff;
    size_t bit = 0;
    for (size_t d = 0; d < nd; d++) {
        unsigned v = 0;
        for (unsigned j = 0; j < bps; j++, bit++) {
            unsigned b = bit < nbits ? (coded[bit / 8] >> (7 - bit % 8)) & 1u
                                     : 0u;
            v = (v << 1) | (b ^ pn9(&pn));
        }
        a[n++] = map_sym(v, bps);
        if ((d + 1) % pp == 0 || d + 1 == nd)
            a[n++] = pilot_sym(&pst);
    }
    return n;
}

const struct fart_phy_profile *lp_family_profile(
    const struct fart_phy_profile *ref, unsigned id)
{
    const struct fart_phy_profile *pr = id ? fart_phy_profile_get(id)
                                                : NULL;
    const struct fart_phy_linear_profile *lin =
        pr ? fart_phy_linear_profile_get(pr->id) : NULL;
    const struct fart_phy_linear_profile *rl =
        fart_phy_linear_profile_get(ref->id);
    if (!pr || !lin || !rl || pr->framing != FART_PHY_FRAMING_LINEAR)
        return NULL;
    if (lin->sps16 != rl->sps16 || pr->sample_rate != ref->sample_rate ||
        pr->m != ref->m || pr->bt != ref->bt)
        return NULL;
    return pr;
}
