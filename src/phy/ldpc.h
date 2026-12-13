/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * LDPC code for the payload of a burst: the quasi-cyclic code of 5G NR
 * with base graph 2 (3GPP TS 38.212, clause 5.3.2), with FART's own
 * segmentation and rate matching.
 *
 * Message of B bits -> C code words:
 *   C     = ceil(B / 3840)
 *   K     = ceil(B / C)            information bits of each code word; the
 *                                  message is filled with zeros to C K bits
 *   Kb    = 10, 9, 8 or 6          for K > 640, > 560, > 192, other
 *   Z     = smallest lifting size with Kb Z >= K (TS 38.212 Table 5.3.2-1)
 *   H     = base graph 2 lifted by Z, shift values V mod Z of the set of Z
 *   code word = 10 Z systematic bits (K message bits, then zeros that are
 *           not sent: shortening) and the parity bits
 *   E     = ceil(K / R)            bits on air for each code word: the
 *           message bits from bit 2 Z on (the first 2 Z bits are never
 *           sent, as in NR), then parity bits in their order
 * R is 1/2, 3/4 or 5/6. The bits on air are the code words one
 * after the other, C E bits. A long code word of rate 5/6 has the parity
 * bits of the four core rows only.
 *
 * The decoder is a layered normalised min-sum decoder (factor 3/4) in
 * 16-bit integers. It stops when all parity checks hold, or after a
 * fixed number of iterations. Its inner loop has a portable C version
 * and a version with compiler vector types; they give the same result.
 */
#ifndef FART_PHY_LDPC_H
#define FART_PHY_LDPC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The rates, the limits and the plan of a message (fart_ldpc_plan()):
 * the front end needs them for the length of a burst. */
#include "fe/geom.h"

#define FART_LDPC_Z_MAX     384u
#define FART_LDPC_COLS      52u
#define FART_LDPC_EDGES     197u
#define FART_LDPC_ROW_MAX   10u   /* elements in one row of the base graph */
#define FART_LDPC_DEF_ITER  20u

typedef struct fart_ldpc fart_ldpc_t;
fart_ldpc_t *fart_ldpc_create(void);
void fart_ldpc_destroy(fart_ldpc_t *l);
/* Use the portable kernels (true) or the build default (false). */
void fart_ldpc_set_portable(fart_ldpc_t *l, bool on);

/* Encode. msg: info_bits bits, the first bit is the top bit of msg[0].
 * out: tx_bits bits in the same packing; the unused bits of the last
 * byte are 0. */
void fart_ldpc_encode(fart_ldpc_t *l, const struct fart_ldpc_plan *pl,
                      const uint8_t *msg, uint8_t *out);

struct fart_ldpc_result {
    unsigned cw_fail;     /* code words with a parity check that fails */
    unsigned iterations;  /* sum over the code words */
};

/*
 * Decode. llr: tx_bits values, positive = bit 0, any scale (the decoder
 * does not depend on the scale). msg: (info_bits + 7) / 8 bytes. post,
 * if not NULL: tx_bits values, the decoder output for each bit on air in
 * the scale of llr, limited to +-32767. Returns the number of code words
 * that did not converge (0 = all parity checks hold).
 */
unsigned fart_ldpc_decode(fart_ldpc_t *l, const struct fart_ldpc_plan *pl,
                          const int8_t *llr, uint8_t *msg, int16_t *post,
                          struct fart_ldpc_result *res);

/*
 * Incremental redundancy (HARQ). The circular buffer of a code word is
 * the sequence of all bits that can go on air: the message bits from bit
 * 2 Z on (with the fill zeros of the last code word, without the
 * shortening zeros), then the parity bits of all 42 rows:
 *   Ncb = K - 2 Z + 42 Z
 * A burst carries E bits of each code word. With the redundancy version
 * (RV) 0 they are the first E bits of the buffer: the burst of today.
 * Bit j of a code word of the burst with RV r is the buffer bit
 * fart_ldpc_rv_pos(). Every RV carries the S = K - 2 Z message bits and
 * the parity of the four core rows (4 Z bits), then the parity of rows 4
 * to 41 from (r W) mod 38 Z on, W = E - S - 4 Z. So each RV continues the
 * parity of the one before, and each one decodes alone within 0.5 dB of
 * RV 0.
 */
#define FART_LDPC_RV_MAX 4u      /* RV 0 to 3 */

/* Ncb: bits in the circular buffer of one code word. */
unsigned fart_ldpc_cb_len(const struct fart_ldpc_plan *pl);
/* Buffer position of bit j (0 to E - 1) of a code word of a burst with
 * the redundancy version rv. RV 0 is j. */
unsigned fart_ldpc_rv_pos(const struct fart_ldpc_plan *pl, unsigned rv,
                          unsigned j);
/* Encode the burst with the redundancy version rv: tx_bits bits as
 * fart_ldpc_encode() (the same bits for rv 0). */
void fart_ldpc_encode_rv(fart_ldpc_t *l, const struct fart_ldpc_plan *pl,
                         unsigned rv, const uint8_t *msg, uint8_t *out);
/* Encode the whole circular buffer of each code word: ncw Ncb bits,
 * packed as fart_ldpc_encode(). */
void fart_ldpc_encode_cb(fart_ldpc_t *l, const struct fart_ldpc_plan *pl,
                         const uint8_t *msg, uint8_t *out);
/*
 * Decode from soft values in buffer order: ncw Ncb values, positive =
 * bit 0, 0 = not received. The decoder uses the rows whose parity bits
 * are in, up to the last one, and checks only the parity bits that came
 * in. Returns the number of code words that did not converge.
 */
unsigned fart_ldpc_decode_cb(fart_ldpc_t *l, const struct fart_ldpc_plan *pl,
                             const int8_t *llr, uint8_t *msg,
                             struct fart_ldpc_result *res);

/*
 * One layer of the decoder for n check nodes (kernel, for the tests).
 * t[e][i]: in, the value of the variable node of element e for check i;
 * out, the new value. r[e][i]: the message of check i to that variable
 * node, updated. d elements (2 to FART_LDPC_ROW_MAX); n is a multiple
 * of 8.
 */
void fart_ldpc_kern_layer_c(int16_t *const *t, int16_t *const *r, unsigned d,
                            unsigned n);
void fart_ldpc_kern_layer_v(int16_t *const *t, int16_t *const *r, unsigned d,
                            unsigned n);
int fart_ldpc_kern_have_vector(void);

#endif
