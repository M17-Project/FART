/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Common I/Q sample types and the sample clock.
 *
 * FART uses one time base everywhere: the index of the complex sample on
 * the radio interface. A station counts samples from the moment it opens
 * the radio. All MAC timers, PHY timestamps and channel blocks use this
 * index. On real hardware the same index comes from the ALSA stream, so
 * the MAC does not change when the backend changes.
 */
#ifndef FART_IQ_H
#define FART_IQ_H

#include <complex.h>
#include <stdint.h>

typedef float complex fart_cf32_t;

/* Index of a complex sample on the radio interface. */
typedef uint64_t fart_sample_t;

/* Convert between samples and microseconds at a given sample rate. */
static inline uint64_t fart_samples_to_us(fart_sample_t n, uint32_t rate_hz)
{
    return (uint64_t)((n * 1000000ull) / rate_hz);
}

static inline fart_sample_t fart_us_to_samples(uint64_t us, uint32_t rate_hz)
{
    return (fart_sample_t)((us * rate_hz + 999999ull) / 1000000ull);
}

#endif /* FART_IQ_H */
