/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Lengths of the payload codes (the LDPC code of ldpc.h and the
 * convolutional code of payload.h): the front end needs them to know how
 * many symbols a burst has once its header is decoded. The coders
 * themselves are in the back end. Also the CRC and the whitening of the
 * PHY header, which both burst framings share.
 */
#ifndef FART_FE_GEOM_H
#define FART_FE_GEOM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fart/phy.h"

enum fart_ldpc_rate {
    FART_LDPC_NONE = 0,
    FART_LDPC_R12  = 1,
    FART_LDPC_R34  = 3,
    FART_LDPC_R56  = 4,
};

#define FART_LDPC_K_MAX     3840u /* information bits of one code word */
#define FART_LDPC_ROWS      42u

struct fart_ldpc_plan {
    size_t   info_bits;  /* B */
    unsigned ncw;        /* C */
    unsigned k;          /* K */
    unsigned kb, z, set; /* base graph columns in use, lifting size, set */
    unsigned rows;       /* rows of the base graph in use */
    unsigned e;          /* E */
    size_t   tx_bits;    /* C E */
};

/* Parameters for a message of info_bits bits. Returns 0, or -1 for a
 * bad rate or no bits. */
int fart_ldpc_plan(size_t info_bits, int rate, struct fart_ldpc_plan *pl);

/* CRC of a frame in the payload of a burst, bytes */
#define FART_PAYLOAD_CRC_LEN 4u

/* Coded bytes of a frame of len bytes with the code fec (FART_PHY_FEC_*).
 * 0 for an unknown code. */
size_t fart_payload_bytes(int fec, size_t len);

/* Rate of the LDPC code that stands in for the convolutional code of a
 * profile (enum fart_ldpc_rate: 1/2 for rate 1/2, 3/4 for the punctured
 * code of rate 3/4), or 0 for a profile without such a code. */
int fart_pfec_ldpc_rate(const struct fart_phy_profile *pr);

/* True if the profile has a convolutional code: false for the rates of
 * the LDPC code alone (FART_PHY_FEC_LDPC_*). */
static inline bool fart_pfec_has_conv(const struct fart_phy_profile *pr)
{
    return pr->fec >= FART_PHY_FEC_CONV_R12 && pr->fec <= FART_PHY_FEC_CONV_R34;
}

/* True if a burst of the profile with the code `code` (FART_PHY_CODE_*)
 * has the LDPC code. A profile without an LDPC rate keeps its own
 * coding, and a profile without a convolutional code has the LDPC code
 * in every burst. */
static inline bool fart_pfec_is_ldpc(int code,
                                     const struct fart_phy_profile *pr)
{
    if (fart_pfec_ldpc_rate(pr) == 0)
        return false;
    return code == FART_PHY_CODE_LDPC || !fart_pfec_has_conv(pr);
}

/* Coded bits of a frame of len bytes with the LDPC code of the profile,
 * a multiple of 8. */
size_t fart_pfec_ldpc_bits(const struct fart_phy_profile *pr, size_t len);

/* CRC-8 (polynomial 0x07) of the PHY header of the burst framings, from
 * crc on. */
uint8_t fart_hdr_crc8(const uint8_t *d, size_t n, uint8_t crc);

/* PN9 (x^9 + x^5 + 1), one bit per call: the whitening of the header
 * and the payload. */
static inline unsigned pn9(uint16_t *s)
{
    unsigned b = *s & 1u;
    unsigned fb = ((*s >> 0) ^ (*s >> 5)) & 1u;
    *s = (uint16_t)((*s >> 1) | (fb << 8));
    return b;
}
/* Two steps of pn9() at once, the first bit is the higher one. */
static inline unsigned pn9_2(uint16_t *s)
{
    unsigned v = *s;
    *s = (uint16_t)((v >> 2) | (((v ^ (v >> 5)) & 3u) << 7));
    return (v & 1u) << 1 | ((v >> 1) & 1u);
}

/* Coded bits of the payload of a burst: LDPC or convolutional. */
size_t fart_coded_bits(int code, const struct fart_phy_profile *pr,
                       size_t len);

#endif
