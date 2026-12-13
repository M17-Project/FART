/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Payload of a burst with the convolutional code of its profile
 * (FART_PHY_CODE_CONV). The coded payload of len bytes is made in four
 * steps:
 *
 *   1. CRC-32 (crc.h) of the frame after the frame, most significant
 *      byte first: len + 4 bytes;
 *   2. whitening: XOR of the bytes with the repeated sequence
 *      b4 6a 8b c5, from the first byte of the frame;
 *   3. the convolutional code of the profile (conv.h);
 *   4. the interleaver, a permutation of the bits of the coded bytes
 *      (below).
 *
 * Interleaver of n bytes: four passes over the bytes. Each pass swaps
 * the bits under a mask between byte 2 i and byte 2 j + 1 for
 * i = 0 .. n/2 - 1, where j is the next value of the sequence r C + c
 * (r = 0 .. R - 1 for each c; c starts at n/3 and counts modulo C) that
 * is smaller than n/2. R = 1 + floor(sqrt(n)), C0 = the smallest number
 * with R C0 > n. Passes: (C0, mask ff), (C0 + 2, 0f), (C0 + 4, 55),
 * (C0 + 8, 33).
 *
 * This is the format of the packetizer of liquid-dsp 1.6.0 with CRC-32,
 * no first code and the convolutional code as its second code;
 * tests/phy/test_phy_conv.c checks it bit by bit against vectors of
 * liquid-dsp, an independent implementation.
 */
#ifndef FART_PHY_PAYLOAD_H
#define FART_PHY_PAYLOAD_H

#include <stddef.h>
#include <stdint.h>

#include "fart/phy.h"

/* FART_PAYLOAD_CRC_LEN and fart_payload_bytes(), the length of the
 * code, are in the front end library. */
#include "fe/geom.h"

typedef struct fart_payload fart_payload_t;

/* Encoder and decoder for frames of up to max_len bytes. */
fart_payload_t *fart_payload_create(size_t max_len);
void fart_payload_destroy(fart_payload_t *p);

/* Encode a frame. out: fart_payload_bytes() bytes, packed bits, MSB
 * first. Returns 0, or -1 for a bad length or code. */
int fart_payload_encode(fart_payload_t *p, int fec, const uint8_t *frame,
                        size_t len, uint8_t *out);

/* Build the tables of the interleaver for frames of len bytes now, so
 * that fart_payload_decode() of such a frame does not (a receiver calls
 * it when it knows the length from the header). Changes no result. */
void fart_payload_prepare(fart_payload_t *p, int fec, size_t len);

/* Decode a frame from the soft values of the coded bits (0 to 255,
 * 255 = 1; 8 fart_payload_bytes() values). frame: len bytes. Returns 1
 * if the CRC is good, 0 if not, -1 for a bad length or code. */
int fart_payload_decode(fart_payload_t *p, int fec, const uint8_t *soft,
                        size_t len, uint8_t *frame);

/* For tests: encode again the frame and CRC that the last
 * fart_payload_decode() found (with the same fec and len), as they came
 * out of the decoder, to compare the decoder output with the soft
 * values. */
int fart_payload_recode_last(fart_payload_t *p, int fec, size_t len,
                             uint8_t *out);

#endif
