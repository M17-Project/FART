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

/* Any samples of the burst, also those at its ends. */
static void syn_any(const struct lp_pulse *pu, const fart_cf32_t *a, size_t S,
                    unsigned sub, float amp, size_t i0, size_t n,
                    fart_cf32_t *out)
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

/* The samples where every symbol of the pulse is in the burst, 4 at a
 * time. The time of a sample in its symbol repeats after SYN_PHASES
 * samples at most, so the pulse is put in order once per phase: T points
 * for the symbols from the oldest to the newest. Each sample adds the same
 * products in the same order as syn_any(), so the result is the same. This
 * needs -ffp-contract=off, which every build of the library sets. */
#define SYN_PHASES 8
#define SYN_TAPS (2u * LP_MAX_M + 1u)
typedef float v2f __attribute__((vector_size(8))); /* re, im */

static inline v2f v2_load(const fart_cf32_t *a)
{
    v2f v;
    memcpy(&v, a, sizeof(v));
    return v;
}

static void syn_4(const float *const c[4], const fart_cf32_t *const a[4],
                  unsigned T, float amp, fart_cf32_t *out)
{
    v2f x0 = { 0, 0 }, x1 = x0, x2 = x0, x3 = x0;
    for (unsigned k = 0; k < T; k++) {
        x0 += v2_load(a[0] + k) * c[0][k];
        x1 += v2_load(a[1] + k) * c[1][k];
        x2 += v2_load(a[2] + k) * c[2][k];
        x3 += v2_load(a[3] + k) * c[3][k];
    }
    out[0] = amp * x0[0] + I * (amp * x0[1]);
    out[1] = amp * x1[0] + I * (amp * x1[1]);
    out[2] = amp * x2[0] + I * (amp * x2[1]);
    out[3] = amp * x3[0] + I * (amp * x3[1]);
}

void lp_synth(const struct lp_pulse *pu, const fart_cf32_t *a, size_t S,
              unsigned sub, float amp, size_t i0, size_t n, fart_cf32_t *out)
{
    unsigned g = pu->spsq, r = LP_Q, T = 2u * pu->m + 1u;
    while (r) {
        unsigned x = g % r;
        g = r;
        r = x;
    }
    unsigned P = pu->spsq / g; /* samples until the phase repeats */
    if (P > SYN_PHASES || T > SYN_TAPS || n < 64u) {
        syn_any(pu, a, S, sub, amp, i0, n, out);
        return;
    }
    /* the first sample with T symbols behind it, the last with all of them */
    size_t lo = ((size_t)T * pu->spsq + sub) / LP_Q + 1u;
    size_t hi = (S * pu->spsq + sub) / LP_Q;
    lo = lo < i0 ? i0 : lo;
    hi = hi > i0 + n ? i0 + n : hi;
    if (hi < lo + 4u) {
        syn_any(pu, a, S, sub, amp, i0, n, out);
        return;
    }
    float tab[SYN_PHASES][SYN_TAPS];
    for (unsigned p = 0; p < P; p++) {
        size_t ph = ((lo + p) * LP_Q - sub) % pu->spsq;
        for (unsigned k = 0; k < T; k++)
            tab[p][k] = lp_p_at(pu, (long)(ph + (size_t)(T - 1u - k) * pu->spsq));
    }
    syn_any(pu, a, S, sub, amp, i0, lo - i0, out);
    size_t i = lo;
    unsigned p = 0;
    for (; i + 4u <= hi; i += 4u) {
        const float *c[4];
        const fart_cf32_t *as[4];
        for (unsigned j = 0; j < 4u; j++) {
            c[j] = tab[p];
            as[j] = a + ((i + j) * LP_Q - sub) / pu->spsq - (T - 1u);
            p = p + 1u == P ? 0 : p + 1u;
        }
        syn_4(c, as, T, amp, out + (i - i0));
    }
    syn_any(pu, a, S, sub, amp, i, i0 + n - i, out + (i - i0));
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
    fart_cf32_t map[64];
    bool tab = bps <= 6u;
    for (unsigned v = 0; tab && v < 1u << bps; v++)
        map[v] = map_sym(v, bps);
    for (size_t d = 0; d < nd; d++) {
        unsigned v = 0;
        if (bps % 2u == 0 && bit + bps <= nbits) {
            /* two bits at a time: bit is even here */
            for (unsigned j = 0; j < bps; j += 2u, bit += 2u)
                v = (v << 2) | (((coded[bit / 8] >> (6 - bit % 8)) & 3u) ^
                                pn9_2(&pn));
        } else {
            for (unsigned j = 0; j < bps; j++, bit++) {
                unsigned b = bit < nbits
                                 ? (coded[bit / 8] >> (7 - bit % 8)) & 1u
                                 : 0u;
                v = (v << 1) | (b ^ pn9(&pn));
            }
        }
        a[n++] = tab ? map[v] : map_sym(v, bps);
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
