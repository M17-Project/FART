/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Clear channel assessment (CCA) of fartd: the noise floor estimate and
 * the energy part of the carrier sense. Pure logic on the block power,
 * so that the tests can drive it without a radio.
 *
 * Noise floor ("mean" estimator, default). The idea is the noise floor
 * estimate of B-MAC (Polastre, Hill, Culler, SenSys 2004): take the
 * signal strength at times when the channel is probably free, and use a
 * median, so that single outliers do not move the estimate. Here:
 *
 *   1. Each period of FD_CCA_PERIOD_MS collects the power of the blocks
 *      in which the PHY is not inside a burst and the receiver is not
 *      blanked (own TX).
 *   2. At the end of the period: the median m of these blocks, then the
 *      mean of the blocks below m + FD_CCA_OUTLIER_DB. The mean, not the
 *      median or the minimum, is the noise power that the PHY sees and
 *      that the SNR uses. Impulses and short signals are above the limit
 *      and do not count.
 *   3. The floor is the median of the last FD_CCA_HISTORY period values.
 *      A slow change of the noise (minutes) moves the floor within half
 *      of the history (8 s). Short events, and traffic that uses less
 *      than half of the history, do not move it.
 *   4. Before the first estimate the threshold is the fixed one
 *      (threshold_dbfs), and a block above it is not taken for noise.
 *      A station that starts while another one sends, or whose first
 *      burst covers the start of a burst of the other, gets the rest of
 *      that burst without its preamble: the PHY is not inside a burst
 *      there. Taken for noise, it put the floor of the station at the
 *      level of the other station, the threshold above its bursts, and
 *      the station sent into them for seconds without carrier sense (an
 *      MSDU of the e2e test was given up after 8 attempts). A noise above
 *      the fixed threshold is taken after FD_CCA_START periods.
 *
 * The "min" estimator is the one of the first versions: the lowest block
 * of the last 1 to 2 s. It sits below the mean noise power (more for
 * short blocks) and makes the threshold too low. It is kept for
 * comparison measurements only.
 *
 * Energy carrier sense: the channel is busy when the block power is
 * above the threshold in min_busy_blocks consecutive blocks. This is the
 * outlier idea of B-MAC the other way round: a burst has a steady power,
 * so a short impulse (a switching regulator, a charger) is not a burst.
 * The PHY's own preamble detection is a separate input and sets busy at
 * once (fd_cca_block, phy_busy).
 */
#ifndef FARTD_CCA_H
#define FARTD_CCA_H

#include <stdbool.h>
#include <stdint.h>

#define FD_CCA_PERIOD_MS    250u  /* one value of the floor history       */
#define FD_CCA_HISTORY      64u   /* periods in the history: 16 s          */
#define FD_CCA_START        32u   /* loud noise counts after this: 8 s     */
#define FD_CCA_PERIOD_MAX   1024u /* stored blocks per period              */
#define FD_CCA_FIRST_BLOCKS 64u   /* idle blocks of the first period       */
#define FD_CCA_OUTLIER_DB   3.0   /* above the median + this: not noise    */
#define FD_CCA_MIN_WINDOW_MS 1000u /* "min" estimator: window length       */

/* Longest impulse that the automatic minimum busy time rejects: the
 * charger pulses of the LinHT are 0.26 ms long at most. */
#define FD_CCA_PULSE_US     260.0

enum fd_cca_floor {
    FD_CCA_FLOOR_MEAN = 0,   /* mean power without impulses (default) */
    FD_CCA_FLOOR_MIN,        /* lowest block of 1..2 s (old)         */
};

struct fd_cca_config {
    uint32_t sample_rate;
    uint32_t block_len;
    bool     auto_thr;          /* threshold = floor + margin_db       */
    double   threshold_dbfs;    /* fixed threshold if !auto_thr, and
                                   before the first floor estimate     */
    double   margin_db;
    unsigned min_busy_blocks;   /* consecutive blocks above, >= 1      */
    enum fd_cca_floor floor;
};

struct fd_cca {
    struct fd_cca_config cfg;
    float floor_db;             /* NAN until the first estimate         */
    float thr_db;               /* threshold_dbfs until the floor      */
    unsigned run;               /* consecutive blocks above threshold   */
    bool energy_busy;
    uint64_t short_runs;        /* runs above threshold that ended
                                   before min_busy_blocks (impulses)    */
    uint64_t blocks_above;      /* blocks above threshold               */
    bool hold_floor;            /* set by the station: no block counts
                                   as noise (a foreign carrier, busy.h) */

    /* "mean" estimator */
    float per[FD_CCA_PERIOD_MAX];  /* linear power of the idle blocks   */
    unsigned per_n;
    uint32_t per_blocks;        /* blocks of the running period         */
    uint32_t per_len;           /* blocks per period                    */
    uint32_t per_stride;        /* store every per_stride-th idle block */
    uint32_t per_skip;
    float hist[FD_CCA_HISTORY]; /* dB values of the past periods        */
    unsigned hist_n, hist_pos;

    /* "min" estimator */
    float min_win;
    uint32_t min_blocks, min_len;
};

void fd_cca_init(struct fd_cca *c, const struct fd_cca_config *cfg);

/*
 * Forget the floor and learn it again as after fd_cca_init(), with the
 * counters kept: for a change of the receiver gain, after which the
 * levels before and after cannot be compared. In a simulation a floor
 * learnt with the gain 100 dB lower put the threshold at -140 dBFS after
 * the gain went up again, every block was busy and the sender deferred
 * its frames for seconds, until the median of the history moved.
 */
void fd_cca_restart(struct fd_cca *c);

/* One block: its power (dBFS), whether the receiver was blanked, and the
 * carrier sense of the PHY. Returns the carrier sense of the block. */
bool fd_cca_block(struct fd_cca *c, float power_db, bool blanked,
                  bool phy_busy);

/*
 * Time from the start of a burst to the end of the sync word that the
 * PHY detects, for one profile, in microseconds (0 for an unknown
 * profile). Lead and sync symbols: FART burst 2 + 48, linear burst 64
 * (cgmsk.c, lphy.c).
 */
double fd_cca_sync_us(uint32_t profile);

/* Shortest fd_cca_sync_us() of the profiles with this sample rate. */
double fd_cca_shortest_sync_us(uint32_t sample_rate);

/*
 * Default of min_busy_blocks for blocks of block_us:
 *
 *   N = floor(pulse_us / block_us) + 2
 *
 * so that a pulse of pulse_us fills at most N - 1 blocks and only the
 * edges of a further one, and is not counted as a burst. N is then
 * limited so that a signal of sync_us still fills N whole blocks at any
 * position: N <= floor(sync_us / block_us) - 1. At least 1.
 */
unsigned fd_cca_auto_min_busy(double block_us, double pulse_us,
                              double sync_us);

#endif /* FARTD_CCA_H */
