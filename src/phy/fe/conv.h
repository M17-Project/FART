/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Convolutional codes of the burst profiles, terminated, with a soft
 * decision Viterbi decoder:
 *
 *   FART_PHY_FEC_CONV_R12  K = 7, rate 1/2, polynomials 0x6d and 0x4f
 *   FART_PHY_FEC_CONV_R34  the same code punctured to rate 3/4
 *   FART_CONV_K9_R12       K = 9, rate 1/2, polynomials 0x1af and 0x11d
 *                          (PHY header of the burst profiles)
 *
 * The encoder shifts the bits of each byte in MSB first. For each input
 * bit it sends the parity of the shift register and the first
 * polynomial, then of the second one, without the bits that the
 * puncturing pattern removes. K - 1 zero bits end the code word (the
 * encoder ends in state 0), and zero bits fill the last byte.
 * Puncturing patterns (a column per input bit, 1 = the bit is sent):
 *
 *   rate 3/4   first polynomial 1 1 0, second 1 0 1
 *
 * The bits on air are the same as those of liquid-dsp 1.6.0
 * (LIQUID_FEC_CONV_V27, V27P34 and V29). tests/phy/test_phy_conv.c
 * checks this against vectors of liquid-dsp.
 */
#ifndef FART_PHY_CONV_H
#define FART_PHY_CONV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fart/phy.h"

#define FART_CONV_K9_R12 16

/* Coded bytes of a message of nbytes bytes (the coded bits, rounded up
 * to whole bytes). 0 for an unknown code. */
size_t fart_conv_enc_bytes(int code, size_t nbytes);

/* Encode nbytes bytes. out: fart_conv_enc_bytes() bytes. */
void fart_conv_encode(int code, const uint8_t *in, size_t nbytes,
                      uint8_t *out);

typedef struct fart_viterbi fart_viterbi_t;

/* A decoder for messages of up to max_bytes bytes, in a block of the
 * caller (the size from fart_viterbi_mem_size(); NULL if the block is too
 * small). The decoder is at the start of its block. */
size_t fart_viterbi_mem_size(size_t max_bytes);
fart_viterbi_t *fart_viterbi_init(void *mem, size_t size, size_t max_bytes);

/*
 * Decode a message of nbytes bytes from the soft values of its coded
 * bits (0 to 255, 255 = a sure 1, 0 = a sure 0; the values that the
 * encoder sent, without the punctured bits), maximum likelihood path
 * that ends in state 0. out: nbytes bytes. Returns 0, or -1 if nbytes is
 * larger than the decoder or the code is unknown.
 */
int fart_viterbi_decode(fart_viterbi_t *v, int code, const uint8_t *soft,
                        size_t nbytes, uint8_t *out);

/*
 * The same decoding in parts, while the soft values come in:
 * fart_viterbi_begin() opens a message of nbytes bytes,
 * fart_viterbi_feed() runs the steps whose soft values are all among the
 * first nsoft of soft, and fart_viterbi_end() runs the rest with all soft
 * values in and writes the nbytes bytes to out. soft is the same array in
 * every call, and its values already fed must not change. The bytes equal
 * those of fart_viterbi_decode() of the same soft values. begin returns -1
 * as fart_viterbi_decode() does, end -1 when no message is open.
 */
int fart_viterbi_begin(fart_viterbi_t *v, int code, size_t nbytes);
void fart_viterbi_feed(fart_viterbi_t *v, const uint8_t *soft, size_t nsoft);
int fart_viterbi_end(fart_viterbi_t *v, const uint8_t *soft, uint8_t *out);

/* For tests: true = always the portable 32 bit decoder; false (the
 * default) = the vector decoder for the codes with 64 states where the
 * compiler has vector types. Both give the same bits. No effect on a
 * core with the DSP extension, which always keeps two 16 bit metrics
 * per word (vit.h). */
void fart_viterbi_set_scalar(fart_viterbi_t *v, bool on);

#endif
