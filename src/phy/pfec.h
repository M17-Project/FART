/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Shared parts of the burst receivers (cgmsk.c, lphy.c) for the payload
 * of a burst:
 *   - the two codes of the payload, the LDPC code (the default of every
 *     profile) and the convolutional code (FART_PHY_CODE_* in
 *     fart/phy.h; one bit of the PHY header of a burst names the code of
 *     that burst);
 *   - the payload decoder for both codes, with the bit error rate
 *     estimate (softber.h) and the combining of a failed burst with its
 *     retransmission (harq.h).
 */
#ifndef FART_PHY_PFEC_H
#define FART_PHY_PFEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fart/phy.h"

typedef struct fart_pfec fart_pfec_t;

/* max_frame: longest frame, bytes. max_bits: most coded bits of a burst
 * of the receiver family. */
fart_pfec_t *fart_pfec_create(uint32_t sample_rate, size_t max_frame,
                              size_t max_bits);
void fart_pfec_destroy(fart_pfec_t *pf);

/* fart_pfec_ldpc_rate(), fart_pfec_has_conv(), fart_pfec_is_ldpc(),
 * fart_pfec_ldpc_bits() and fart_coded_bits(), the lengths of the codes,
 * are in the front end library. */
#include "fe/geom.h"

/* Encode a frame with the LDPC code of the profile: frame + CRC-32,
 * LDPC, the part of the circular buffer of the redundancy version rv
 * (0 to 3; ldpc.h). out: packed bits, fart_pfec_ldpc_bits() / 8 bytes. */
void fart_pfec_ldpc_encode(fart_pfec_t *pf,
                           const struct fart_phy_profile *pr,
                           const uint8_t *frame, size_t len, unsigned rv,
                           uint8_t *out);

/* Redundancy version of the LDPC bursts that the PHY sends
 * (fart_phy_set_tx_rv()). */
unsigned fart_pfec_tx_rv(const fart_pfec_t *pf);

struct fart_pfec_result {
    float ber;        /* estimate before the decoder                    */
    float ber_post;   /* LDPC: estimate after the decoder; else NaN     */
    bool  harq;       /* decoded from the sum with an earlier burst     */
};

/*
 * Decode the payload of a burst of any profile with the code of the
 * burst (FART_PHY_CODE_*) and its redundancy version rv (from the PHY
 * header; 0 for the convolutional code). soft: the coded bits (0
 * to 255, 255 = 1), as many as the encoder made. llr_scale: LLR of one
 * step of the soft bits, or 0 if the receiver does not know it. now:
 * time of the burst, samples. msg: len bytes. Returns 1 if the CRC of
 * the frame is good.
 */
int fart_pfec_decode(fart_pfec_t *pf, int code, unsigned rv,
                     const struct fart_phy_profile *pr, size_t len,
                     const uint8_t *soft, float llr_scale, fart_sample_t now,
                     uint8_t *msg, struct fart_pfec_result *res);

/* Prepare the decoder for a burst of the code `code` and len bytes (the
 * tables of the interleaver), before its payload is in. Optional; changes
 * no result. */
void fart_pfec_prepare(fart_pfec_t *pf, int code,
                       const struct fart_phy_profile *pr, size_t len);

/* Access for the public functions in pfec.c: the decoder of a PHY and
 * its code switch. */
fart_pfec_t *fart_phy_cgmsk_pfec(fart_phy_t *p);
fart_pfec_t *fart_phy_lphy_pfec(fart_phy_t *p);
int *fart_phy_cgmsk_code(fart_phy_t *p);
int *fart_phy_lphy_code(fart_phy_t *p);

#endif
