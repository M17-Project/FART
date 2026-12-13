/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The signal processing of fart-channeld as a library: one directed link
 * (gain, ramp, delay, FIR, fading, outages) and the two ends of it (the
 * transmitter with its front end faults and carrier offset, the receiver
 * with its noise, impulses, foreign transmitter and front end faults).
 * The medium (medium.c) runs these functions block by block for every
 * pair of stations; libfartchannel (chansim.h) runs them for one link.
 *
 * All random processes have their own generator, seeded from the medium
 * seed and the station names, so a seed and a configuration give the same
 * samples in the medium and in the library.
 */
#ifndef CH_CHAN_H
#define CH_CHAN_H

#include <stdbool.h>
#include <stdint.h>

#include "config.h"
#include "fart/frontend.h"
#include "fart/iq.h"
#include "rng.h"

#define CH_JAKES_PATHS 16

/* State of one directed link src -> dst. */
struct ch_link_state {
    struct ch_link_params p;
    float amp;            /* 10^(gain/20), 0 = no path */
    float bad_amp;        /* 10^(ge_bad_db/20)         */
    bool bad;             /* Gilbert-Elliott state     */
    struct ch_rng rng;
    uint64_t bad_blocks;
    /* rayleigh, rice: the paths of the sum of sinusoids, and the gain
     * of the current block (also with the ramp of the gain) */
    double jk_alpha[CH_JAKES_PATHS], jk_phi[CH_JAKES_PATHS], jk_th0;
    fart_cf32_t gain;     /* complex gain of this block            */
    bool cplx;            /* gain is not the real number amp       */
};

/* State of one station: its transmitter and its receiver. */
struct ch_station_state {
    struct ch_station_params sp;
    double cfo_phase;        /* radians at the start of the block    */
    struct fart_rf_impair_state fe; /* front end faults of sp */
    bool fe_on;
    struct ch_rng noise_rng;
    struct ch_rng imp_rng;   /* impulsive noise: times and samples   */
    bool imp_armed;          /* imp_wait is drawn                    */
    uint64_t imp_wait;       /* samples to the next pulse            */
    uint64_t imp_left;       /* samples left of the current pulse    */
    uint64_t imp_pulses;
    struct ch_rng qrm_rng;   /* foreign transmitter: phase and noise   */
    uint64_t qrm_phase;      /* samples added to the medium index      */
    double qrm_osc;          /* phase of the carrier, cycles           */
    double qrm_mod;          /* FM: the low-pass modulating noise      */
    uint64_t qrm_samples;    /* samples with the transmitter on        */
};

/* ---- link ------------------------------------------------------------ */

/* Seed the generators of link src -> dst and reset its outage state.
 * The Doppler paths depend on the two names in sorted order, so that
 * A -> B and B -> A fade together, as a real link does. */
void ch_link_seed(struct ch_link_state *l, uint64_t seed, const char *src,
                  const char *dst);

/* Take new parameters (the state of the random processes stays). */
void ch_link_configure(struct ch_link_state *l,
                       const struct ch_link_params *p);

/* TX history this link needs before the current block, in samples:
 * delay + taps - 1, or 0 for a link without a path. */
uint32_t ch_link_history(const struct ch_link_state *l);

/* Advance the link to TX block `block` of L samples at fs: the gain with
 * its ramp and Doppler fading at the middle of the block, then one step
 * of the Gilbert-Elliott chain. Call it once per block. */
void ch_link_step(struct ch_link_state *l, uint64_t block, uint32_t L,
                  uint32_t fs);

/* Complex gain of the current block, the outage included. */
fart_cf32_t ch_link_block_gain(const struct ch_link_state *l);

/* y[n] += a * sum_t taps[t] x[n - delay - t], n = 0 .. L-1. `x` points
 * at the first sample of the current TX block, and ch_link_history()
 * samples before it must be readable. `a` is ch_link_block_gain(). */
void ch_link_add(const struct ch_link_state *l, fart_cf32_t a,
                 const fart_cf32_t *x, fart_cf32_t *y, uint32_t L);

/* ---- station --------------------------------------------------------- */

/* Seed the noise, impulse and foreign transmitter generators of station
 * `name` and reset its state. */
void ch_station_seed(struct ch_station_state *s, uint64_t seed,
                     const char *name);

/* Take new parameters. The front end model is rebuilt only if its
 * values changed, and the phase of the oscillator noise continues. */
void ch_station_configure(struct ch_station_state *s,
                          const struct ch_station_params *p, uint32_t fs,
                          uint64_t seed, const char *name);

/* The samples of a keyed transmitter, in place: front end faults (I/Q
 * imbalance, LO leakage), then the carrier offset. */
void ch_station_tx(struct ch_station_state *s, fart_cf32_t *x, uint32_t L,
                   uint32_t fs);

/* The oscillator of the station runs one block further, also when it
 * does not transmit. Call it once per block after ch_station_tx(). */
void ch_station_tick(struct ch_station_state *s, uint32_t L, uint32_t fs);

/*
 * The receiver of the station, in place on the sum of the links: white
 * noise of noise_dbfs per complex sample (-INF: none), impulses, the
 * foreign transmitter, then the front end faults (phase noise, I/Q
 * imbalance, DC). t0 is the medium sample index of y[0] (the keying of
 * the foreign transmitter depends on it).
 */
void ch_station_rx(struct ch_station_state *s, fart_cf32_t *y, uint32_t L,
                   uint32_t fs, uint64_t t0, double noise_dbfs);

#endif /* CH_CHAN_H */
