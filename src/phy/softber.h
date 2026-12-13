/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Bit error rate of a frame from the soft bits, without knowledge of the
 * bits that were sent (the SoftRate estimate). A bit with the
 * log-likelihood ratio L is wrong with the probability 1 / (1 + e^|L|).
 * The estimate is the mean of this value over the bits of the frame.
 *
 * Soft bits are in the format of the receivers: 0 to 255, 255 = a sure
 * 1, the centre is 127.5.
 */
#ifndef FART_PHY_SOFTBER_H
#define FART_PHY_SOFTBER_H

#include <stddef.h>
#include <stdint.h>

/* Mean of 1 / (1 + e^|L|), L = scale (soft - 127.5). */
float fart_softber_soft(const uint8_t *soft, size_t n, float scale);

/* The same for signed values, L = scale v (the output of the LDPC
 * decoder). */
float fart_softber_llr(const int16_t *v, size_t n, float scale);

/*
 * LLR per step of soft bits that are a level +-mu with Gaussian noise of
 * the deviation s (the GMSK receiver: its soft bits have a fixed gain,
 * the level does not follow the noise). mu / s comes from the first and
 * the second moment of the magnitudes, (E|y|)^2 / E[y^2], which rises
 * with mu / s; the scale is 2 mu / s^2. Returns 0 if the values have no
 * level (noise only).
 */
float fart_softber_scale_blind(const uint8_t *soft, size_t n);

/* Share of the soft bits whose sign is not the bit of ref (packed, the
 * first bit is the top bit of ref[0]): the error rate against a known
 * or a decoded frame. */
float fart_softber_count(const uint8_t *soft, const uint8_t *ref, size_t n);

#endif
