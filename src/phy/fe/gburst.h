/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The GMSK burst of FART (profiles with the framing
 * FART_PHY_FRAMING_GMSK): its format, its pulse and its waveform, as the
 * front end (gfe.c) and the transmitter and back end (cgmsk.c) both need
 * them. cgmsk.c describes the burst on air.
 */
#ifndef FART_FE_GBURST_H
#define FART_FE_GBURST_H

#include <complex.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fart/phy.h"

#define CG_PRE_SYMS   2u
#define CG_SYNC_SYMS  48u
#define CG_HDR_BYTES  4u
#define CG_HDR_SYMS   80u    /* (32 + 8) * 2 */
#define CG_TAIL_SYMS  4u
#define CG_RAMP_SYMS  2u
#define CG_GL         3u     /* length of the Gaussian pulse, symbols */
#define CG_QSUB       16u    /* timing steps per sample */
#define CG_QFINE      32u    /* points per sample of the pulse tables */
#define CG_MAX_K      8u
#define CG_HDR_CRC_INIT 0x5au /* version 1 of the burst format */

/* Sync word, as frequency symbols (1 = +1). Found by a random search
 * for low side lobes of the detector and of the verify correlation
 * (scripts/phy/sync_search.py --seed 3 --tries 15000). */
extern const char cg_sync_bits[CG_SYNC_SYMS + 1];

/* Pulse tables of a profile with k samples per symbol. */
struct cg_pulse {
    unsigned k;
    float bt;              /* Gaussian filter bandwidth-time */
    float *qfine;          /* q(t), CG_QFINE points per sample */
    size_t qfine_n;        /* cg_qfine_len() */
    fart_cf32_t *wav;      /* waveform table: [sub][3 symbols][k],
                            * cg_wav_len() */
};
static inline size_t cg_qfine_len(unsigned k)
{
    return CG_GL * k * CG_QFINE + 1;
}
static inline size_t cg_wav_len(unsigned k)
{
    return (size_t)CG_QSUB * 8u * k;
}
/* Fill qfine and wav; acc: qfine_n floats of scratch, zero, and zero
 * again at the end. */
void cg_pulse_build(struct cg_pulse *g, float *acc);
/* Phase pulse q(t), t in samples: 0 for t <= 0, 1/2 for t >= GL k. */
float cg_q_at(const struct cg_pulse *g, float t);
/* Main Laurent pulse C0(t), t in samples, support 0 .. (GL + 1) k. */
float cg_c0_at(const struct cg_pulse *g, float t);

/* Sum of the symbols for cg_synth_c(). */
struct cg_synth_cnt {
    size_t m;      /* the sum holds alpha[0 .. m - 1] */
    long cnt;
};
/*
 * Waveform of a burst of S symbols alpha[]: samples i0 .. i0 + n - 1 of a
 * burst that starts at the sample position sub / CG_QSUB. Outside the
 * ramps a sample depends only on the last three symbols and on the sum of
 * the symbols before them, so it comes from the table wav and a rotation
 * by a multiple of 90 deg. A piece of a burst gives the same samples as
 * the whole burst. cc, if not NULL, keeps the sum of the symbols between
 * calls, so that a burst made in many short pieces in increasing order
 * does not sum them again from the start for each piece. It starts as
 * { 0, 0 }.
 */
void cg_synth_c(const struct cg_pulse *g, const int8_t *alpha, size_t S,
                unsigned sub, size_t i0, size_t n, fart_cf32_t *out,
                struct cg_synth_cnt *cc);
void cg_synth(const struct cg_pulse *g, const int8_t *alpha, size_t S,
              unsigned sub, size_t i0, size_t n, fart_cf32_t *out);

/* All symbols of a burst with the code `code`. */
size_t cg_burst_syms(int code, const struct fart_phy_profile *pr,
                     size_t len);
/* Header: profile id; code bit (1 = LDPC), the redundancy version (2
 * bits, LDPC only, fart_phy_set_tx_rv()) and the top 5 bits of the
 * length; the low 8 bits of the length; CRC-8. The RV bits are 0 for
 * the convolutional code and for a burst without incremental
 * redundancy. */
void cg_make_header(const struct fart_phy_profile *pr, size_t len,
                    int code, unsigned rv, uint8_t *h);
/* Lead and sync symbols. Returns the count. */
size_t cg_lead_sync(int8_t *alpha);
/* Whitening of header and payload: the whitening bytes (pn9) and the
 * frequency symbols of each byte. */
struct cg_whiten {
    uint8_t *pnseq;        /* CG_HDR_SYMS / 8 + coded bytes + 1          */
    int8_t sym8[256][8];   /* 8 symbols: -1 for a bit 1, MSB first       */
};
/* Fill pnseq (npn bytes, zero before) and sym8. */
void cg_whiten_build(struct cg_whiten *w, size_t npn);
/* Lead, sync and header symbols of the header hdr to a. *b gets the last
 * bit value (+-1) and *pn the whitening state for the payload. Returns
 * the count. */
size_t cg_put_head(const struct cg_whiten *w, int8_t *a, const uint8_t *hdr,
                   size_t *pn, int *b);
/* All symbols of a burst to a: lead, sync, header, the nbytes coded
 * bytes of the payload and the tail. coded NULL: lead, sync and header
 * only. Returns the count. */
size_t cg_burst_alpha(const struct cg_whiten *w, int8_t *a,
                      const uint8_t *hdr, const uint8_t *coded,
                      size_t nbytes);

/* The profile id of a header, if it is a burst profile that a receiver
 * of the profile ref decodes (same sample rate and samples per symbol);
 * NULL else. */
const struct fart_phy_profile *cg_family_profile(
    const struct fart_phy_profile *ref, unsigned id);

#endif
