/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Small signal processing blocks for the radio backends and the tools:
 *
 *   - the interpolator, the decimator and the energy detector of
 *     fart/fe.h on the heap;
 *   - a radix-2 FFT of complex float samples;
 *   - power spectral density by the Welch method (averaged periodograms).
 *
 * The filter design and the time behaviour follow liquid-dsp 1.6.0
 * (liquid_firdes_kaiser, firinterp_crcf_create_kaiser,
 * firdecim_crcf_create_kaiser, spgramcf), so the delay and the gain of
 * the backends are those of liquid-dsp.
 */
#ifndef FART_DSP_H
#define FART_DSP_H

#include <stddef.h>

#include "fart/iq.h"
/* The FIR design, the decimator and the interpolator: the front end
 * library. */
#include "fart/fe.h"

/* An interpolator, a decimator or an energy detector of fart/fe.h in a block of its own from
 * malloc(); NULL if the parameters are bad or the memory is short. */
fart_fir_interp_t *fart_fir_interp_create(unsigned M, unsigned m, float as);
void fart_fir_interp_destroy(fart_fir_interp_t *q);
fart_fir_decim_t *fart_fir_decim_create(unsigned M, unsigned m, float as);
void fart_fir_decim_destroy(fart_fir_decim_t *q);
/* The energy detector of fart/fe.h on the heap. */
fart_fe_energy_t *fart_fe_energy_create(uint32_t window_samples);
void fart_fe_energy_destroy(fart_fe_energy_t *e);

/*
 * Radix-2 FFT of n points (a power of two), in place, without scaling:
 * X[k] = sum x[i] exp(-2 pi j i k / n). The bit-reversal table and the
 * twiddle factors are made once by fart_fft_create(), so that one run of
 * 256 points costs only the butterflies (fartd computes up to 244 of
 * them per second for the spectrum of the received samples).
 */
typedef struct fart_fft fart_fft_t;
fart_fft_t *fart_fft_create(unsigned n);
void fart_fft_destroy(fart_fft_t *f);
unsigned fart_fft_size(const fart_fft_t *f);
void fart_fft_run(const fart_fft_t *f, fart_cf32_t *x);

/*
 * Welch PSD: a periodogram of the last nfft samples (window w, scaled to
 * unit energy) after every `delay` input samples, starting with a
 * buffer of zeros; the PSD is the mean of all periodograms. nfft: a power
 * of two.
 */
#define FART_PSD_HANN           0
#define FART_PSD_BLACKMANHARRIS 1
typedef struct fart_psd fart_psd_t;
fart_psd_t *fart_psd_create(unsigned nfft, int window, unsigned delay);
void fart_psd_destroy(fart_psd_t *q);
void fart_psd_write(fart_psd_t *q, const fart_cf32_t *x, size_t n);
/* nfft values, linear power, FFT shifted: bin 0 is -fs/2, bin nfft/2
 * is DC. */
void fart_psd_get(const fart_psd_t *q, float *psd);

#endif
