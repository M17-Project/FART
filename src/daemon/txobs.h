/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Observation of the station's own bursts: the online TX DC calibration and the die
 * temperature of the SX1255.
 *
 * The online TX DC calibration finds the pair that cancels the LO leakage
 * of the transmitter from the station's own bursts, which the receiver of the same
 * transceiver hears, with the library lib/otxcal (its README has the
 * model and the tracker). The RF path helper chooses the path by the PA:
 * the RF loop-back of the SX1255 with the PA off, the isolation of the
 * T/R switch with the PA on (fart_radio_observe()).
 *
 * The pairs are kept per slot: TX level with its gains, LO, stream rate
 * and radio rate. A slot without a pair gets a bootstrap first: the
 * boot_shots bursts of otx_track (8), each a known burst of 2 ms of the
 * own modulator that no MAC sees, sent in a pause on a free channel with
 * the PA held off ("tx observe boot"). Until the last shot gave a pair no
 * burst goes out at the slot (fd_txobs_ok()). After it every burst of
 * normal traffic is observed (CONVERGE) and then one in tx_dc_every, and
 * the first after FD_TXOBS_IDLE_MS without a burst (TRACK). A stored pair is
 * the seed of the first shot, unless it does not fit in the DAC at the
 * tx_level now. After rejects_max rejected shots in a row (otx_track())
 * the bootstrap goes on from the pair 0, and a bootstrap that keeps
 * failing gets a warning with its flags in the log.
 *
 * An observation is a mark on the next burst: fd_txobs_key() tells the
 * radio (fart_radio_observe()), whose keyer asks the RF path helper for a
 * "tx observe" in place of "tx", and the answer to the "rx" after the
 * burst gives the PA state and whether the helper set the receiver up
 * (fart_radio_obs_take()). The states:
 *
 *   idle     nothing observed
 *   capture  a radio that gives the station its samples (measurement
 *            mode): the RX samples of the burst are collected in
 *            fd_txobs_rx(), the PHY gets silence for them
 *   work     the answer of the helper; then the delay search and the
 *            estimate in slices of the station loop, or the result of a
 *            front end elsewhere (linht-m33), which copies the frames of
 *            the burst and runs the same library itself; then
 *            otx_track() of the slot
 *
 * Die temperature ([radio] die_temp_s): every die_temp_s seconds the next
 * burst that is not observed for the pair is observed with "tx observe
 * temp": the RX ADC digitises the temperature sensor of the chip
 * (datasheet 3.7.3, -1 degree C per LSB with an offset of each chip), and
 * the value replaces the Q samples of the stream, about 0.70 of full scale
 * with a noise of 1e-3 (FD_TXOBS_TEMP_SD). The reading is the mean of
 * Q over the second half of the samples of the sensor (otx_sensor_mean(),
 * no lag needed: the lag differs by 70 samples between a long and a
 * short burst on the A55 path of a LinHT), valid when it is
 * large, of the sign of the stream ([radio] rx_conj) and nearly constant
 * (FD_TXOBS_TEMP_MIN, FD_TXOBS_TEMP_SD). In the raw 32 bit Q word of the
 * I2S stream, bits 30 to 23 held the same value (179) in 99.97 % of 599
 * 530 samples of a LinHT Rev C on the bench, bits 20 and below varied: one
 * LSB of AdcTemp is 1/256 of full scale, and code = 256 Q. [radio]
 * die_temp_ref = CODE:CELSIUS, a reading taken at a known temperature,
 * gives celsius = CELSIUS + (CODE - code). A station that sends nothing
 * gets no reading.
 *
 * The pairs are stored in [radio] tx_dc_store (a version line, then one
 * tab separated row per slot, through a temporary file and a rename) when
 * a slot enters TRACK and at the end.
 * [radio] tx_dc_log appends one row per observation (fd_txobs_log()).
 */
#ifndef FARTD_TXOBS_H
#define FARTD_TXOBS_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "fart/fe_proto.h"
#include "fart/iq.h"
#include "fart/radio.h"
#include "otxcal.h"

#define FD_TXOBS_SLOTS     64u
#define FD_TXOBS_TX_MAX    4096u    /* TX samples of one estimate          */
#define FD_TXOBS_SPAN_MAX  1024u    /* lag_max - lag_min, samples           */
#define FD_TXOBS_RX_MAX    (FD_TXOBS_TX_MAX + FD_TXOBS_SPAN_MAX + 1u)
#define FD_TXOBS_LAGS      16u      /* delay search: lags per block        */
#define FD_TXOBS_PUSH      512u     /* estimate: samples per block         */
#define FD_TXOBS_IDLE_MS   60000.0  /* TRACK: observe after this idle time */
#define FD_TXOBS_TEMP_MIN  0.2      /* die temperature: |mean Q| above     */
/* The spread of the sensor was 1.1e-3 on two Rev C, 2e-3 to 4e-3 on a Rev
 * B and 8e-4 on the Pi HAT; a window with receiver samples in
 * it would spread by about 0.3. */
#define FD_TXOBS_TEMP_SD   1e-2     /* ... and its deviation below         */

struct fd_station;

/* The pair of one TX level and radio state. */
struct fd_txobs_slot {
    unsigned level;
    bool     pa;
    double   mixer_db;
    int      dac_db;
    double   lo_hz;
    uint32_t rate, radio_rate;
    struct otx_track trk;           /* NONE with a pair: the seed        */
    unsigned since;                 /* bursts since the last observation */
    unsigned boot_fails;            /* bootstrap shots rejected in a row */
    double   last_tx_ms;            /* fd_mono_ms() of the last burst    */
    uint64_t n_obs, n_ok;
    struct otx_result last;         /* the last result                   */
    bool     has_last;
};

enum fd_txobs_state { FD_TXOBS_IDLE, FD_TXOBS_CAPTURE, FD_TXOBS_WORK };

/* The die temperature, the last valid reading. It is only shown and
 * logged: a reading or its failure never touches the TX DC observation. */
struct fd_txobs_temp {
    double every_ms;                /* 0 = off                             */
    double next_ms;
    double sign;                    /* of the sensor Q: -1 with rx_conj    */
    double ref_code, ref_c;         /* [radio] die_temp_ref, NAN = none    */
    bool   valid;
    double q, q_sd, i;              /* PHY full scale                      */
    double code;                    /* AdcTemp, 256 q                      */
    double celsius;                 /* with die_temp_ref, else NAN         */
    double at_ms;                   /* fd_mono_ms() of it                  */
    uint64_t n_read, n_failed;      /* valid readings, failed attempts     */
    char err[160];                  /* the last failure, or "-"            */
};

struct fd_txobs {
    bool on;                        /* TX DC: online calibration           */
    bool can;                       /* the radio and its helper observe    */
    bool fe;                        /* a front end elsewhere reduces       */
    char store[256];
    FILE *log;                      /* [radio] tx_dc_log                   */
    unsigned every;
    long lo_steps;
    int rot_sign;                   /* -1 with rx_conj and tx_conj       */
    enum fd_txobs_state state;
    double state_ms, retry_ms;
    double boot_warn_ms;            /* no warning of a failing bootstrap
                                       before this time                   */
    uint8_t kind;                   /* FART_RADIO_OBS_* of the observation */
    bool marked;                    /* the next burst is observed: from
                                       fd_txobs_key() to fd_txobs_sent()  */
    bool replied;                   /* the answer of the helper is in     */
    bool pa, pll_ok;                /* from the answer                    */

    unsigned nslot;
    struct fd_txobs_slot slot[FD_TXOBS_SLOTS];
    int cur;                        /* slot of the observation, -1 = none */

    struct otx_track_config tc;
    otx_real evm_max;               /* gate of the profiles up to 250 kS/s */
    struct otx_config cfg;          /* of the observation                 */
    otx_c32 pair;                   /* the pair of the observed burst    */
    fart_sample_t tx_start;         /* its first sample on air, RX index */
    /* the samples in fartd */
    struct otx_job job;
    otx_c32 tx[FD_TXOBS_TX_MAX];
    otx_c32 rx[FD_TXOBS_RX_MAX];
    size_t ntx, nrx, need;
    /* the result of a front end elsewhere */
    struct fart_fe_obs_rec rec;

    struct fd_txobs_temp temp;

    /* counters */
    uint64_t n_observed, n_accepted, n_rejected, n_boot, n_dropped;
    char err[160];
};

/* At the start, with the radio open: asks the radio and its helper once
 * whether they observe; loads the store. */
void fd_txobs_start(struct fd_station *st);
/* The end: the pairs to the store. */
void fd_txobs_stop(struct fd_station *st);

/* May a burst go out at the level and radio state now: no online
 * calibration, or the slot has a pair (CONVERGE, TRACK). */
bool fd_txobs_ok(struct fd_station *st);
/* The TX DC calibration of the level and radio state now, for "status":
 * "off" (no online calibration), "none" (no pair: a bootstrap comes
 * before the next burst), "boot", "converge" or "track". */
const char *fd_txobs_status(struct fd_station *st);
/* The pair of the slot now (fd_txobs_ok()). */
fart_cf32_t fd_txobs_pair(struct fd_station *st);
/* tx_burst(), before the burst of n samples goes to the radio with the
 * pair dc: the burst is observed when an observation is due. */
void fd_txobs_key(struct fd_station *st, fart_cf32_t dc, size_t n);
/* The samples at the stream rate that a burst needs for an estimate of
 * the pair: OBS_SKIP left out at the start and n_min in the fit. A
 * shorter burst is not observed for the pair. The shortest burst of the
 * profiles, an RTS of profile 13, has 454 samples, and this is 320. */
size_t fd_txobs_min_len(const struct fd_station *st);
/* tx_burst() and the bootstrap, after it: the burst x of n samples went
 * to the radio from the radio index start + late. */
void fd_txobs_sent(struct fd_station *st, const fart_cf32_t *x, size_t n,
                   fart_sample_t start, int late);
/* An RX block, before the PHY: true = the PHY gets silence for it. */
bool fd_txobs_rx(struct fd_station *st, const struct fart_radio_block *blk);
/* Station loop, once per block after the MAC. */
void fd_txobs_step(struct fd_station *st);
/* The radio is busy with an observation (fd_radio_busy()). */
bool fd_txobs_busy(const struct fd_station *st);
/* The MAC sees a busy medium: a bootstrap burst and its observation. */
bool fd_txobs_medium(const struct fd_station *st);

const char *fd_txobs_state_name(enum fd_txobs_state s);
const char *fd_txobs_track_name(unsigned s);
/* RX LO distance of an observation at the stream rate now: [radio]
 * tx_dc_lo_steps, at most a quarter of the stream rate (512 steps, 15.6
 * kHz, at the 62.5 kS/s of profiles 1 to 6). */
long fd_txobs_lo_steps(const struct fd_station *st);
/* The slot of the level and radio state now, made if new; NULL without
 * the online calibration. */
struct fd_txobs_slot *fd_txobs_slot_now(struct fd_station *st);

/* The store: write the pairs, read the rows into the seeds of slots. 0
 * or -1. */
int fd_txobs_save(struct fd_station *st);
int fd_txobs_load(struct fd_station *st);

#endif /* FARTD_TXOBS_H */
