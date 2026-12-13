/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Chase combining of a burst that failed with its retransmission.
 *
 * The receiver keeps the soft bits of the bursts whose payload did not
 * decode. When a later burst of the same profile and length fails too,
 * it looks for the kept burst that carries the same frame, adds the soft
 * bits and decodes the sum.
 *
 * A retransmission is not the same bit for bit: a few bits of the frame
 * (the retry flag, the duration field) change, and with them the coded
 * bits that depend on them. The code is linear, so the coded bits of the
 * retransmission are those of the first burst XOR a word of a small
 * linear code: the code that the changed bits span. The receiver finds
 * that word from the two bursts:
 *   1. coded bits that depend on none of the changing bits are the same
 *      in both bursts: the correlation of the two bursts over these bits
 *      tells if they carry the same frame;
 *   2. for the other coded bits, the products of the soft bits of the
 *      two bursts are summed for each pattern of dependence. A
 *      Walsh-Hadamard transform of these sums gives the correlation for
 *      every possible change at once. The largest one is the change.
 * The kept soft bits get the sign of that word before the addition.
 *
 * The caller gives the encoder as a function, so the same code serves
 * the convolutional and the LDPC profiles.
 *
 * Incremental redundancy: the bursts of one frame carry different parts
 * of the circular buffer of the LDPC code (ldpc.h). The caller then gives
 * the buffer position of each soft value of a burst, and the encoder
 * makes the whole buffer. The kept sum is in buffer positions, a position
 * that no burst carried has the value 0. Steps 1 and 2 use the positions
 * that both bursts carry (the message bits are in every RV, ldpc.h), and
 * step 3 adds the new burst at its positions.
 *
 * Memory: entries x buffer length x 2 bytes for the sums, 4 bytes per
 * buffer position for the dependence patterns.
 */
#ifndef FART_PHY_HARQ_H
#define FART_PHY_HARQ_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fart/phy.h"

#define FART_HARQ_MASK_BITS_MAX 20u

typedef struct fart_harq fart_harq_t;

/* Encode a frame of the length of the burst to its coded bits (packed,
 * the first bit is the top bit of out[0]). */
typedef void (*fart_harq_enc_fn)(void *ctx, const uint8_t *frame,
                                 uint8_t *out);

/* cfg->entries >= 1. max_frame: longest frame in bytes; max_bits: the
 * longest buffer (coded bits of a burst, or the circular buffers of the
 * longest frame with incremental redundancy). Returns NULL for a bad configuration (more than
 * FART_HARQ_MASK_BITS_MAX bits in the mask) or no memory. */
fart_harq_t *fart_harq_create(const struct fart_phy_harq_config *cfg,
                              uint32_t sample_rate, size_t max_frame,
                              size_t max_bits);
void fart_harq_destroy(fart_harq_t *h);

/* A burst whose payload did not decode. */
struct fart_harq_burst {
    unsigned key;           /* bursts with the same key, length and buffer
                               length can carry the same frame           */
    size_t len;             /* frame, bytes                              */
    const int8_t *v;        /* soft values, positive = bit 0             */
    size_t nbits;
    const uint32_t *pos;    /* buffer position of v[i]; NULL: i          */
    size_t blen;            /* buffer length; nbits if pos is NULL       */
};

/*
 * The burst b did not decode at the time `now`. enc encodes a frame to
 * the blen bits of the buffer. If a kept burst carries the same frame:
 * write the combined soft values to out (blen values in buffer order, 0
 * where no burst had a bit) and return true. Then call
 * fart_harq_result(). If not: keep the burst and return false.
 */
bool fart_harq_failed(fart_harq_t *h, const struct fart_harq_burst *b,
                      fart_sample_t now, fart_harq_enc_fn enc, void *ctx,
                      int8_t *out);

/* Result of the decoder for the combined values: true = the frame is
 * good (the kept burst is dropped), false = keep the sum. */
void fart_harq_result(fart_harq_t *h, bool ok);

/* A burst decoded alone (b->v are its soft values). Kept bursts that
 * carry the same frame are dropped: the retransmission of a frame that
 * failed once often decodes alone, and its kept burst would wait for
 * nothing until the timeout. The test is step 1 of fart_harq_failed().
 * Costs nothing when no kept burst has the key and the length. */
void fart_harq_decoded(fart_harq_t *h, const struct fart_harq_burst *b,
                       fart_harq_enc_fn enc, void *ctx);

void fart_harq_get_stats(const fart_harq_t *h, struct fart_phy_harq_stats *st);

#endif
