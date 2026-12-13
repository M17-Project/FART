/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Synthetic observed bursts for the tests of otxcal, the model of the
 * numpy reference model in C, so that the tests need no numpy:
 * band-limited complex noise as the modulator output, the pair added, TX
 * IQ imbalance and LO leakage, a loop gain with a fractional delay, the
 * key lead (the leak alone) and tail, the RX LO lo_hz above the TX LO, RX
 * IQ image, RX DC and noise. Double precision;
 * the samples come out as cf32. Every burst comes from its seed.
 */
#ifndef OTX_TEST_SYNTH_H
#define OTX_TEST_SYNTH_H

#include <complex.h>
#include <stddef.h>
#include <stdint.h>

#include "otxcal.h"

struct syn {
    double fs, lo_hz;
    size_t n;                   /* TX samples of the burst              */
    double delay;               /* RX index of TX[0], with a fraction   */
    size_t lead, tail;          /* key lead and tail, samples           */
    size_t extra;               /* RX samples after the tail            */
    double gain_db, phase;      /* loop gain                            */
    double tx_gain_imb_db, tx_phase_imb_deg;
    double complex craw, pair, rx_dc;
    double rx_image_db, snr_db; /* RX image, SNR against the signal     */
    double rms;                 /* modulator output                     */
    double bw;                  /* of the signal, part of fs            */
    uint64_t seed;
};

struct syn_out {
    otx_c32 *tx, *rx;           /* malloc()ed: n and nrx samples        */
    size_t ntx, nrx;
    double complex r;           /* true residual r = c + d (TX units)   */
    double complex G;           /* true loop gain (with mu)             */
    double complex mu, nu;
};

/* The defaults of the numpy model, with a pair near full scale and
 * the delay of the LinHT. */
void syn_defaults(struct syn *p);
/* One burst; 0, or -1 without memory. */
int  syn_make(const struct syn *p, struct syn_out *o);
void syn_free(struct syn_out *o);
/* mu and nu of the TX IQ imbalance: the transmitter sends mu x + nu x*. */
void syn_munu(const struct syn *p, double complex *mu, double complex *nu);
/* Gaussian random number of the generator of the tests. */
double syn_gauss(uint64_t *s);
/* Band-limited noise of n samples, rms rms. */
void syn_signal(uint64_t *seed, double complex *x, size_t n, double bw,
                double rms);
/* The rotator step of a burst at -lo_hz in the receiver. */
otx_c32 syn_rot(double lo_hz, double fs);
/* A configuration of the tests for this burst. */
void syn_config(const struct syn *p, struct otx_config *c);

#endif
