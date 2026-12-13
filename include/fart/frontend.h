/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Analogue front end of a zero-IF transceiver (SX1255): the model of its
 * faults for the simulation, and the digital corrections of a station.
 *
 * Faults (all in complex baseband, full scale |x| = 1.0):
 *
 *   TX   I/Q imbalance   y = mu x + nu conj(x)
 *        LO leakage      y = y + c           a carrier at the TX LO
 *        PA              AM/AM and AM/PM (Rapp or Saleh), input back-off
 *   LO   phase noise     random walk of the phase (Wiener), set by its
 *                        level in dBc/Hz at one offset
 *   RX   I/Q imbalance   y = mu x + nu conj(x)
 *        DC offset       y = y + d           at the RX LO
 *
 * I/Q imbalance, with the gain ratio g (Q against I) and the phase error
 * phi: mu = a (1 + g exp(j phi)) / 2, nu = a (1 - g exp(j phi)) / 2 in the
 * transmitter, and mu = a (1 + g exp(-j phi)) / 2, nu = a (1 - g exp(j
 * phi)) / 2 in the receiver, with a = sqrt(2 / (1 + g^2)): the power of
 * the signal stays. The image rejection is |mu|^2 / |nu|^2.
 *
 * The digital corrections of a station (low IF, predistorter, RX I/Q
 * correction, TX DC) are in the front end library, fart/rf.h. This
 * header adds what runs on the host only: the learning step of the
 * predistorter, the text form of the TX DC table, and the PHY wrapper
 * that applies the low IF and the RX I/Q correction around a PHY
 * (fart_phy_frontend_wrap).
 *
 * The receivers of the burst profiles can remove the carrier of the
 * transmitter from each burst themselves (cgmsk.c, lphy.c;
 * fart_phy_set_carrier_cancel() in fart/phy.h, off by default). They then
 * report it in fart_phy_rx_meta.carrier_i and carrier_q.
 */
#ifndef FART_FRONTEND_H
#define FART_FRONTEND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fart/iq.h"
#include "fart/phy.h"
#include "fart/rf.h"

/* ------------------------------------------------------------------ */
/* Fault model (simulation only)                                       */

#define FART_RF_PA_NONE  0
#define FART_RF_PA_RAPP  1   /* solid state: AM/AM only                  */
#define FART_RF_PA_SALEH 2   /* AM/AM and AM/PM, the values of Saleh 1981 */

struct fart_rf_impair {
    uint32_t sample_rate;     /* for the phase noise                     */
    uint64_t seed;            /* of the phase noise                      */

    /* transmitter */
    float tx_iq_gain_db;      /* Q against I, 0 = none                   */
    float tx_iq_phase_deg;
    float lo_leak_i;          /* carrier at the TX LO, full scale        */
    float lo_leak_q;
    int   pa_model;           /* FART_RF_PA_*                            */
    float pa_backoff_db;      /* saturation level of the PA input above
                                 pa_ref_rms                              */
    float pa_ref_rms;         /* mean level of the signal, 0 = 1.0       */
    float pa_smooth;          /* Rapp: p, 0 = 2.0                        */

    /* oscillators (TX and RX together) */
    float pn_dbc_hz;          /* level at pn_offset_hz, 0 = none         */
    float pn_offset_hz;       /* 0 = 10 kHz                              */

    /* receiver */
    float rx_iq_gain_db;
    float rx_iq_phase_deg;
    float rx_dc_i;            /* DC at the RX LO, full scale             */
    float rx_dc_q;
};

struct fart_rf_impair_state {
    struct fart_rf_impair cfg;
    fart_cf32_t tx_mu, tx_nu, rx_mu, rx_nu;
    bool tx_iq, rx_iq;
    float pn_sigma;           /* phase step per sample, rad (standard
                                 deviation)                              */
    float pn_phase;
    uint64_t rng;
    float pa_sat;             /* saturation level of the PA input        */
};

void fart_rf_impair_init(struct fart_rf_impair_state *s,
                         const struct fart_rf_impair *cfg);
/* True if cfg changes the samples at all. */
bool fart_rf_impair_active(const struct fart_rf_impair *cfg);
/* The samples of a keyed transmitter (a burst): imbalance, LO leakage,
 * PA. Samples of an idle transmitter must not pass through it. */
void fart_rf_impair_tx(struct fart_rf_impair_state *s, fart_cf32_t *x,
                       size_t n);
/* The stream of a receiver, after the channel and its noise: phase noise,
 * imbalance, DC offset. */
void fart_rf_impair_rx(struct fart_rf_impair_state *s, fart_cf32_t *x,
                       size_t n);
/* Image rejection of an imbalance, dB (the formula above). */
float fart_rf_image_rejection_db(float gain_db, float phase_deg);

/* ------------------------------------------------------------------ */
/* Corrections of fart/rf.h that run on the host only                  */

/* Predistorter (fart/rf.h): one learning step. x the burst before the
 * predistorter, y the loop-back of the transmitted burst, n samples.
 * Returns the NMSE of y (after the loop gain) against x, dB, before this
 * step. */
float fart_rf_dpd_learn(struct fart_rf_dpd *d, const fart_cf32_t *x,
                        const fart_cf32_t *y, size_t n);

/* TX DC table (fart/rf.h) from its text form "I:Q, I:Q, ..." (level 0
 * first). Returns the number of values, or -1 for a bad string or a
 * value that is not in -1 .. 1. The radio must have the head room: the
 * DAC limits I and Q each, so (largest |I| or |Q| of a burst + largest
 * of |I| and |Q| of dc) times its digital TX level must not be above its
 * full scale. */
int  fart_rf_txdc_parse(struct fart_rf_txdc *t, const char *s);

/* ------------------------------------------------------------------ */
/*
 * PHY wrapper: the corrections around a PHY, as a PHY. The station uses
 * the wrapper in place of the inner PHY; airtime, frame formats and RX
 * metadata do not change (start and end are sample indices of the
 * stream, cfo_hz is relative to the shifted carrier).
 *
 *   modulate:  inner burst -> shift by +low_if_hz
 *   receive:   I/Q correction -> shift by -low_if_hz -> inner receive
 *
 * low_if_hz: 0 = zero IF. The occupied band of the profile must fit:
 * |low_if_hz| + bandwidth / 2 < sample_rate / 2 (create returns NULL if
 * the 99 % bandwidth does not fit). The shifted signal is not filtered
 * again: the selectivity is that of the matched filters of the PHY.
 * rx_iq: 0 = off, 1 = blind estimate from the idle channel, 2 = the
 * fixed values rx_iq_gain_db and rx_iq_phase_deg.
 *
 * The wrapper owns the inner PHY: destroy() destroys both.
 */
struct fart_rf_config {
    float  low_if_hz;
    int    rx_iq;
    float  rx_iq_gain_db, rx_iq_phase_deg;
    float  rx_iq_tau_s;       /* blind estimate: time constant, 0 = 2 s  */
};
fart_phy_t *fart_phy_frontend_wrap(fart_phy_t *inner, uint32_t sample_rate,
                                   const struct fart_rf_config *cfg);
/* The inner PHY of a wrapper, or p itself if p is no wrapper. */
fart_phy_t *fart_phy_frontend_inner(fart_phy_t *p);
/* The I/Q estimator of a wrapper (NULL if p is no wrapper). */
const struct fart_rf_iqcomp *fart_phy_frontend_iqcomp(fart_phy_t *p);

#endif /* FART_FRONTEND_H */
