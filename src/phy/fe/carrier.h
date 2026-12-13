/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Residual carrier of the transmitter in a burst (LO leakage of a zero-IF
 * transmitter). The transmitter sends s(t) + c with a complex constant c.
 * After the channel gain h and the carrier offset f the receiver has
 *
 *     r[i] = h (s[i] + c) exp(j 2 pi f i) + noise:
 *
 * a tone at the carrier offset. With the carrier offset removed, the
 * tone is a constant, and h and h c come from a least squares fit of r to
 * the known part of the burst. c is a property of the transmitter: it
 * does not depend on the channel, and the receiver reports it
 * (fart_phy_rx_meta.carrier_i, carrier_q).
 */
#ifndef FART_PHY_CARRIER_H
#define FART_PHY_CARRIER_H

#include <complex.h>
#include <stdbool.h>
#include <stddef.h>

#include "fart/iq.h"

/* Least squares fit of r[i] exp(-j 2 pi f i) = h ref[i] + d, i = 0 ..
 * n - 1. Returns false if the fit is not possible (ref is a constant). */
bool fart_carrier_fit(const fart_cf32_t *r, const fart_cf32_t *ref, size_t n,
                      float f, fart_cf32_t *h, fart_cf32_t *d);

/* r[i] -= d exp(j 2 pi f (i + i0)), i = 0 .. n - 1. */
void fart_carrier_sub(fart_cf32_t *r, size_t n, float f, long i0,
                      fart_cf32_t d);

/*
 * As the EVM estimate of cgmsk.c, with the carrier: c[i] = r[i]
 * conj(s[i]) and s[i] (|s| = 1 in the mean), carrier offset f. In each
 * block of `block` samples the fit is c[i] exp(-j 2 pi f i) = g + g rho
 * conj(s[i]). Returns the error power over the signal power (NaN if
 * there is no signal); *power is the mean of |r|^2, *rho the mean of rho
 * over the blocks. *evm_sym is the ratio with the error (times s) summed
 * over two symbols (2 k samples) first: the noise in the band of the
 * signal (see est_evm in cgmsk.c), NaN if the burst is too short.
 */
float fart_carrier_evm(const fart_cf32_t *c, const fart_cf32_t *s, size_t n,
                       size_t block, unsigned k, float f, float *power,
                       fart_cf32_t *rho, float *evm_sym);

#endif
