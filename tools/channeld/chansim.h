/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * libfartchannel: one link of fart-channeld as a library, for simulations
 * outside the medium (Python through ctypes, test programs). Station
 * `tx` sends through the link tx -> rx to station `rx`, with the same
 * code and the same random streams as fart-channeld: a medium with the
 * same seed, the same station names and the same parameters gives the
 * same samples (see ch_sim_run for the block alignment).
 *
 * Levels are in dB relative to full scale (dBFS): noise_dbfs is the
 * power of the complex white noise per sample, E|w|^2 = 10^(noise/10).
 */
#ifndef CH_CHANSIM_H
#define CH_CHANSIM_H

#include <stddef.h>
#include <stdint.h>

#include "fart/iq.h"

#define CH_SIM_API_VERSION 1

struct ch_sim;

int ch_sim_api_version(void);

/* New link at sample_rate S/s with blocks of block_len samples, medium
 * seed `seed`, station names tx_name and rx_name (NULL: "A" and "B").
 * Default parameters are those of fart-channeld: no path impairments,
 * noise_dbfs -60. Returns NULL on bad arguments or no memory. */
struct ch_sim *ch_sim_new(uint32_t sample_rate, uint32_t block_len,
                          uint64_t seed, const char *tx_name,
                          const char *rx_name);
void ch_sim_free(struct ch_sim *s);

/*
 * Set one parameter with the keys of the fart-channeld INI file:
 * section "medium" (noise_dbfs only), "link" (the [link tx -> rx] keys),
 * "tx" or "rx" (the [station] keys of the two ends). A change between
 * runs keeps the state of the random processes, as a reload of the
 * medium does. Returns 0, or -1 with a message in err.
 */
int ch_sim_set(struct ch_sim *s, const char *section, const char *key,
               const char *val, char *err, size_t errlen);

/*
 * Run nblocks blocks. tx: nblocks * block_len TX samples of station tx;
 * tx_on[k] = 0: the transmitter is not keyed in block k (its samples are
 * ignored, the link carries zeros); rx_on[k] = 0: the receiver is blanked
 * in block k (rx gets zeros and its noise processes do not advance, as in
 * the medium while the station sends). NULL means 1 for every block.
 * rx gets nblocks * block_len samples. Block k of the output is the TX
 * block k through the link; the medium delivers the same samples one
 * block later. The block counter continues over calls.
 */
int ch_sim_run(struct ch_sim *s, const fart_cf32_t *tx, const uint8_t *tx_on,
               const uint8_t *rx_on, fart_cf32_t *rx, size_t nblocks);

/* Number of blocks run so far. */
uint64_t ch_sim_blocks(const struct ch_sim *s);

/* Complex gain of the link in the last block (fading, ramp and outage
 * included, without the FIR taps). */
void ch_sim_last_gain(const struct ch_sim *s, float *re, float *im);

/* Pulses of the impulse noise and samples with the foreign transmitter
 * keyed, both since the start. */
void ch_sim_counters(const struct ch_sim *s, uint64_t *pulses,
                     uint64_t *qrm_samples, uint64_t *bad_blocks);

#endif /* CH_CHANSIM_H */
