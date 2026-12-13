/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The linear burst of FART (profiles with the framing
 * FART_PHY_FRAMING_LINEAR): its format, its pulse and its symbols, as the
 * front end (lfe.c) and the transmitter and back end (lphy.c) both need
 * them. lphy.c describes the burst on air.
 */
#ifndef FART_FE_LBURST_H
#define FART_FE_LBURST_H

#include <complex.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fart/phy.h"
#include "geom.h"

#define LP_SYNC_SYMS   64u
#define LP_HDR_BYTES   4u
#define LP_HDR_SYMS    80u    /* (32 + 8) * 2 */
#define LP_TRAIN_SYMS  (LP_SYNC_SYMS + LP_HDR_SYMS)
#define LP_Q           32u    /* timing steps per sample */
#define LP_MAX_SPS     4u     /* samples per symbol, largest */
#define LP_MAX_M       12u    /* pulse half length, symbols, largest */
#define LP_HDR_CRC_INIT 0xa7u /* version 1 of the burst format */
#define LP_LLR_GAIN    6.0f   /* soft bit steps per unit of LLR */
#define LP_PILOT_SEED  0x2545f491u

/* Sync word (scripts/phy/lphy_sync_search.py --seed 1 --tries 1500):
 * side lobes of the detector -18.9 dB, of the symbols -18.1 dB. */
extern const char lp_sync_bits[LP_SYNC_SYMS + 1];
/* j^n */
extern const fart_cf32_t lp_jpow[4];

/* Level of a Gray coded group of nb bits (PAM with 2^nb levels). */
static inline float pam_level(unsigned g, unsigned nb)
{
    unsigned i = g;
    for (unsigned s = 1; s < nb; s++)
        i ^= g >> s;
    return (float)(2 * (int)i - (int)((1u << nb) - 1u));
}

static inline float pam_scale(unsigned bps)
{
    return bps == 2 ? (float)M_SQRT1_2
         : bps == 4 ? 0.31622776f
         : bps == 6 ? 0.15430335f : 0.07669650f;
}

static inline fart_cf32_t map_sym(unsigned v, unsigned bps)
{
    unsigned nb = bps / 2u;
    float sc = pam_scale(bps);
    return sc * pam_level(v >> nb, nb) +
           I * (sc * pam_level(v & ((1u << nb) - 1u), nb));
}

/* Pilot k of a burst: one of the four QPSK points. */
static inline fart_cf32_t pilot_sym(unsigned *st)
{
    *st = *st * 1103515245u + 12345u;
    unsigned v = (*st >> 16) & 3u;
    return ((v & 1u) ? (float)M_SQRT1_2 : -(float)M_SQRT1_2) +
           I * ((v & 2u) ? (float)M_SQRT1_2 : -(float)M_SQRT1_2);
}

/* Root raised cosine pulse of a profile: p(t), unit energy, in steps of
 * 1/LP_Q sample from the pulse start, cut at +- m symbols. */
struct lp_pulse {
    unsigned m;          /* half length, symbols */
    unsigned spsq;       /* one symbol in 1/LP_Q sample */
    float a;             /* roll-off */
    float *tab;
    size_t n;            /* lp_pulse_len() */
};
static inline size_t lp_pulse_len(unsigned m, unsigned spsq)
{
    return 2u * m * spsq + 1u;
}
/* Fill pu->tab (n points). */
void lp_pulse_build(struct lp_pulse *pu);
/* p at the time u / LP_Q samples from the pulse start; 0 outside. */
static inline float lp_p_at(const struct lp_pulse *pu, long u)
{
    return u < 0 || (size_t)u >= pu->n ? 0.0f : pu->tab[u];
}
/* Waveform of S symbols a[] with the level `amp`: samples i0 .. i0 + n -
 * 1 of a burst that starts at the sample position sub / LP_Q. */
void lp_synth(const struct lp_pulse *pu, const fart_cf32_t *a, size_t S,
              unsigned sub, float amp, size_t i0, size_t n, fart_cf32_t *out);
/* Samples of a burst of S symbols; the last sample is zero. */
static inline size_t lp_burst_samples(unsigned m, unsigned spsq, size_t S)
{
    return ((S + 2u * m) * spsq + LP_Q - 1u) / LP_Q + 1u;
}

/* Data symbols of the payload of a burst. */
size_t lp_data_syms(int code, const struct fart_phy_profile *pr,
                    const struct fart_phy_linear_profile *lin, size_t len);
/* All symbols of a burst with pp data symbols per pilot. */
size_t lp_burst_syms(int code, const struct fart_phy_profile *pr,
                     const struct fart_phy_linear_profile *lin, size_t len,
                     unsigned pp);

/* Header: profile id; code bit (1 = LDPC), the redundancy version (2
 * bits, LDPC only, fart_phy_set_tx_rv()) and the top 5 bits of the
 * length; the low 8 bits of the length; CRC-8. The RV bits are 0 for
 * the convolutional code and for a burst without incremental
 * redundancy. */
void lp_make_header(const struct fart_phy_profile *pr, size_t len,
                    int code, unsigned rv, uint8_t *h);
/* Symbols of the sync word (LP_SYNC_SYMS) and of the header
 * (LP_HDR_SYMS) of the header bytes hdr. */
void lp_sync_syms(fart_cf32_t *a);
void lp_hdr_syms(const uint8_t *hdr, fart_cf32_t *a);

/* All symbols of a burst into a: sync word, the header hdr, then nd
 * data symbols of bps bits from the nbits coded bits (MSB first,
 * whitened here, zeros after the last bit) with a pilot after every pp
 * data symbols and after the last one. coded NULL: sync and header only.
 * Returns the count. */
size_t lp_burst_symbols(fart_cf32_t *a, const uint8_t *hdr,
                        const uint8_t *coded, size_t nbits, size_t nd,
                        unsigned bps, unsigned pp);

/* The profile id of a header, if it is a linear profile that a receiver
 * of the profile ref decodes (same sample rate, symbol rate, pulse);
 * NULL else. */
const struct fart_phy_profile *lp_family_profile(
    const struct fart_phy_profile *ref, unsigned id);

#endif
