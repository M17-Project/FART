/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Digital corrections of the RF front end of a zero-IF transceiver
 * (SX1255), the stage txrf of the transmitter and its counterparts in
 * the receiver. They are part of the front end library (fart_fe): no
 * allocator, float only, no clock, every object in memory of its
 * caller.
 *
 *   - low IF: the PHY works f_if away from the LO, so that the LO leakage
 *     of the transmitter and the DC offset of the receiver are out of the
 *     signal band (fart_rf_shift, fart_phy_frontend_wrap of
 *     fart/frontend.h);
 *   - predistorter of the PA (fart_rf_dpd_*);
 *   - RX I/Q imbalance: y = x + w conj(x), w from the statistics of the
 *     samples (fart_rf_iqcomp_*);
 *   - TX DC offset: a complex constant added to the samples of a burst.
 *     It cancels the LO leakage (fart_rf_txdc_*: one value per TX power
 *     level, because the leakage referred to the DAC changes with the
 *     analogue gain).
 *
 * The order in the transmitter: modulator, low IF shift, predistorter,
 * TX DC, then the stage txcond of fart/fe.h.
 */
#ifndef FART_RF_H
#define FART_RF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fart/iq.h"

/*
 * The coefficients of an I/Q imbalance with the gain ratio g (gain_db, Q
 * against I) and the phase error phi: mu = a (1 + g exp(j phi)) / 2,
 * nu = a (1 - g exp(j phi)) / 2 in the transmitter, and mu = a (1 + g
 * exp(-j phi)) / 2, nu = a (1 - g exp(j phi)) / 2 in the receiver (rx),
 * with a = sqrt(2 / (1 + g^2)): the power of the signal stays.
 */
void fart_rf_iq_coeff(float gain_db, float phase_deg, bool rx,
                      fart_cf32_t *mu, fart_cf32_t *nu);

/*
 * Memoryless predistorter of the transmitter: a table of
 * complex gains over the input level, as Cavers' lookup table
 * predistorter (1990), y = x G(|x|) with linear interpolation between
 * nbins bins from 0 to max_in. Trained by iterative learning through a
 * loop-back: send a known burst x through the predistorter and the PA,
 * capture the loop-back y (time aligned with x), and call
 * fart_rf_dpd_learn() of fart/frontend.h. The loop gain is estimated
 * from the samples below a third of the RMS level, so the loop may have
 * any gain and phase.
 * |x G| is limited to lim_in (the level beyond which the PA gives no more
 * output), so that the bins above saturation do not run away.
 */
#define FART_RF_DPD_MAX_BINS 128u
struct fart_rf_dpd {
    unsigned nbins;
    float max_in, lim_in;
    fart_cf32_t g[FART_RF_DPD_MAX_BINS + 1];
};
void fart_rf_dpd_init(struct fart_rf_dpd *d, unsigned nbins, float max_in,
                      float lim_in);
void fart_rf_dpd_apply(const struct fart_rf_dpd *d, fart_cf32_t *x, size_t n);

/* Multiply by exp(j 2 pi f i), f in cycles per sample; *phase (cycles,
 * 0..1) is kept across calls. f = +-0.25 is exact (no rounding). The
 * phasor is set again from the phase every 256 samples. */
void fart_rf_shift(fart_cf32_t *x, size_t n, float f, float *phase);

/* The shift of a burst in pieces of any length: the pieces give the same
 * bits as fart_rf_shift() over the whole burst from the phase 0, because
 * the phasor is set again at the same samples. */
struct fart_rf_shift_stream {
    float f;                  /* cycles per sample                       */
    float phase;              /* at the start of the current run of 256  */
    unsigned run;             /* samples of the run done                 */
    fart_cf32_t r, w;         /* phasor and its step                     */
};
void fart_rf_shift_begin(struct fart_rf_shift_stream *s, float f);
void fart_rf_shift_pull(struct fart_rf_shift_stream *s, fart_cf32_t *x,
                        size_t n);

/*
 * RX I/Q imbalance, blind. A signal without imbalance is circular:
 * E[x^2] = 0. The estimator averages x^2 and |x|^2 over a long time
 * (first order, time constant tau samples) and gives the w that makes
 * E[y^2] = 0 for y = x + w conj(x):
 *
 *     w = -c / (p + sqrt(p^2 - |c|^2)),   c = E[x^2], p = E[|x|^2]
 *
 * The samples must be free of DC. A burst is not a circular signal over
 * its short time (its carrier, the imbalance of its transmitter), so the
 * estimator uses only the blocks of 64 samples at the level of the idle
 * channel: less than twice the lowest block power of the last blocks.
 */
struct fart_rf_iqcomp {
    float c_re, c_im, p;      /* averages                                */
    float floor;              /* lowest block power: the idle channel    */
    float beta;               /* weight of one block of 64 samples       */
    uint64_t n;               /* samples seen                            */
    fart_cf32_t w;            /* correction in use                       */
    bool fixed;               /* w is set by hand: no estimation         */
};
void fart_rf_iqcomp_init(struct fart_rf_iqcomp *q, float tau_samples);
/* Use a known imbalance of the receiver (gain of Q against I, phase). */
void fart_rf_iqcomp_set(struct fart_rf_iqcomp *q, float gain_db,
                        float phase_deg);
/* Update the averages with n samples (not changed). */
void fart_rf_iqcomp_learn(struct fart_rf_iqcomp *q, const fart_cf32_t *x,
                          size_t n);
/* x = x + w conj(x). */
void fart_rf_iqcomp_apply(const struct fart_rf_iqcomp *q, fart_cf32_t *x,
                          size_t n);
/* Estimated image rejection of the uncorrected receiver in dB,
 * computed from the current correction coefficient w, and 200 for
 * w = 0. */
float fart_rf_iqcomp_irr_db(const struct fart_rf_iqcomp *q);

/*
 * TX DC offset table: one complex constant per TX power level, in units
 * of the PHY full scale (|x| = 1.0 is the peak of a burst).
 * A level without a value has 0. The text form is read by
 * fart_rf_txdc_parse() of fart/frontend.h.
 */
#define FART_RF_TXDC_LEVELS 12
struct fart_rf_txdc {
    fart_cf32_t dc[FART_RF_TXDC_LEVELS];
    unsigned n;               /* values given                            */
};
fart_cf32_t fart_rf_txdc_get(const struct fart_rf_txdc *t, unsigned level);
/* x = x + dc. */
void fart_rf_txdc_apply(fart_cf32_t *x, size_t n, fart_cf32_t dc);

#endif /* FART_RF_H */
