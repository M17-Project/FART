/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Busy channel detector of fartd: how much of the last window_s seconds
 * the channel carried signals that are not FART frames, and whether a
 * steady carrier sits in the channel. One detector serves the link, the
 * field test and the logger. Pure logic on the results of the carrier
 * sense (cca.h) and the spectrum (spectrum.h), so that the tests can
 * drive it without a radio.
 *
 * Share of foreign signals. Each run of consecutive blocks above the
 * threshold of the carrier sense is FART when the PHY delivers a frame
 * in it or within grace_blocks after its end (the PHY hands a frame over
 * a little after the last sample of the burst), so every frame that the
 * station decodes counts as FART, also one of another network, and the
 * tail of the run after the frame (up to grace_blocks) too. A frame is
 * one with a good CRC, or one whose PHY header decoded with its own CRC
 * at an SNR of at least FD_BUSY_HDR_SNR_DB (fd_busy_frame()): a FART
 * burst whose payload failed is still FART (without this rule one burst
 * of 784 ms of the peer at 32 dB SNR with a bad payload CRC made a busy
 * verdict over a cable).
 * "Inside a burst" of the PHY is not enough, and neither is a header at a
 * low SNR: a strong carrier or noise makes the synchroniser of the linear
 * profiles find false preambles all the time, and the CRC-8 of the header
 * passes one of 256 of them.
 * A run that begins within the grace time of the run before joins it, and
 * they wait for the frame together: a burst a few dB above the threshold
 * falls below it now and then and becomes several runs, of which only the
 * last ends near its frame (without the join a cable link 12 dB above the
 * floor counted 27 to 76 % foreign, with every frame decoded).
 * A run without a frame for max_burst_blocks (the longest burst of the
 * profile) is foreign while it lasts, and so are joined runs that span
 * more than that, and a shorter run without a frame is foreign at the end
 * of its grace time, unless it was shorter than min_busy_blocks (an
 * impulse, as in the carrier sense). The counts go
 * into buckets of one second, and the share is the foreign blocks of the
 * window over the blocks that were not blanked.
 *
 * Carrier test. A steady carrier raises the noise floor of the carrier
 * sense within 8 s, after which no block is above the threshold any
 * more. The detector therefore averages the periodograms of the blocks
 * that are idle or foreign (fd_busy_block() says which) over the same
 * window, each divided by the median of its own bins first so that a
 * strong burst counts like any other periodogram. Its value is the level
 * that all bins of a run of at least FD_BUSY_MIN_WIDTH_HZ inside the
 * occupied bandwidth exceed, over the 25th percentile of the bins in the
 * band: a transmission of a few kHz counts, a spur of one or two bins
 * does not, however strong. The bins next to the centre are left out
 * because of the DC of the receiver. The carrier flag (fd_busy_carrier())
 * holds the channel busy for the MAC and stops the noise floor estimate,
 * so that the carrier never becomes the floor.
 *
 * State, once per second: busy at share_pct or a carrier of carrier_db
 * (which counts until it falls below carrier_db - FD_BUSY_CARRIER_HYST_DB),
 * clear again at clear_pct or below without a carrier, unknown during the
 * first FD_BUSY_START_S seconds after a reset (start, retune, profile,
 * attenuator or gain change: levels before and after cannot be compared).
 * The share is judged only when the blocks that were not blanked fill at
 * least FD_BUSY_MIN_COUNTED of the seconds in the window; with less (the
 * station sent most of the time) the state is unknown unless a carrier
 * makes it busy. A single foreign burst of 0.8 s is 24 % of the 3.3 s
 * that a station sending 67 % of 10 s still hears.
 */
#ifndef FARTD_BUSY_H
#define FARTD_BUSY_H

#include <stdbool.h>
#include <stdint.h>

#include "spectrum.h"

#define FD_BUSY_WINDOW_MAX 60u
#define FD_BUSY_START_S    3u
#define FD_BUSY_PSD_MIN    8u     /* periodograms before a carrier verdict */
#define FD_BUSY_DC_BINS    2u     /* left out on each side of the centre  */
#define FD_BUSY_GRACE_US   20000.0 /* a frame this late after a run       */
/* A frame with a bad payload CRC is FART at this SNR of its header and
 * above: a false preamble on noise or on a carrier has none. */
#define FD_BUSY_HDR_SNR_DB 10.0f
/* The part of the window that must be counted (not blanked) for a
 * verdict on the share. */
#define FD_BUSY_MIN_COUNTED 0.5
/* A carrier seen at carrier_db stays seen until it falls below carrier_db
 * less this (12 dB with the default 15 dB): a bench line at 15.0 to
 * 15.1 dB flipped the state every 1 to 3 s without it. The
 * mean of 160 periodograms varies by well under 1 dB, so 3 dB is far
 * above the noise of the test and still well above an empty channel. */
#define FD_BUSY_CARRIER_HYST_DB 3.0
/* The narrowest signal that the carrier test counts: 3 bins on the 110 kHz
 * profiles (976.6 Hz), 12 on the 25 kHz ones (244.1 Hz). Spurs of the
 * bench are one or two bins wide, an FM voice signal about 10 kHz. */
#define FD_BUSY_MIN_WIDTH_HZ 3000.0
/* The carrier test also over the newest seconds, so that a new signal is
 * seen before the noise floor learns it (busy.c, carrier_eval()). */
#define FD_BUSY_FAST_S 2u

enum fd_busy_state { FD_BUSY_UNKNOWN, FD_BUSY_CLEAR, FD_BUSY_BUSY };

struct fd_busy_config {
    double   share_pct, clear_pct, carrier_db;
    unsigned window_s;
    uint32_t rate, block_len;
    unsigned min_busy_blocks;   /* shorter runs are impulses             */
    unsigned max_burst_blocks;  /* a run without a frame this long is
                                   foreign while it lasts                */
    unsigned grace_blocks;      /* a frame this late still belongs to the
                                   run before                            */
    double   bin_hz;            /* of the periodograms                   */
    double   ch_offset_hz;      /* channel centre from the LO (low IF)   */
    double   ch_bw_hz;          /* occupied bandwidth of the profile     */
};

struct fd_busy_bucket {
    uint32_t foreign, fart, total;
    float    peak_db;
    uint32_t npsd;
    float    psd[FD_SPEC_N];
};

struct fd_busy {
    struct fd_busy_config cfg;
    struct fd_busy_bucket b[FD_BUSY_WINDOW_MAX];
    unsigned cur, filled;       /* bucket now, buckets in the window     */
    uint32_t sec_samples;       /* samples of the current second         */
    unsigned secs;              /* seconds since the reset               */
    /* run: blocks not judged yet, in the run and after its end */
    unsigned run, pending;
    unsigned closing, grace;    /* blocks of ended runs, blocks left     */
    unsigned chain;             /* blocks since the first of these runs  */
    bool     run_frame;         /* the run had a frame                   */
    /* results */
    enum fd_busy_state state;
    double   share_pct, fart_pct, peak_db, carrier_db, carrier_hz;
    bool     carrier;
    bool     carrier_known;     /* the carrier test has a verdict since
                                   the reset (always without a test)    */
    bool     cause_share, cause_carrier;
    unsigned since_s;           /* seconds in the state                  */
    uint64_t changes;
    bool     changed;           /* the last fd_busy_block() changed it   */
};

void fd_busy_init(struct fd_busy *b, const struct fd_busy_config *cfg);
/* Forget the window: state unknown, no carrier. */
void fd_busy_reset(struct fd_busy *b);
/*
 * One block. blanked: own burst or no samples for the PHY (scan); above:
 * the block power is above the threshold of the carrier sense; frame:
 * the PHY delivered a frame in this block (fd_busy_frame()). Returns whether the block is eligible for
 * the carrier test (idle, or above the threshold for longer than a
 * burst). b->changed tells whether the state changed at this block.
 */
bool fd_busy_block(struct fd_busy *b, bool blanked, bool above, bool frame,
                   float power_db);
/* Whether a frame that the PHY delivered counts as a frame for
 * fd_busy_block(): a good CRC, or a bad payload CRC with the SNR of its
 * header (NaN when not known) at FD_BUSY_HDR_SNR_DB or more. */
static inline bool fd_busy_frame(bool crc_ok, float snr_db)
{
    return crc_ok || snr_db >= FD_BUSY_HDR_SNR_DB;
}
/* A periodogram of eligible blocks (fd_spec_block()). */
void fd_busy_psd(struct fd_busy *b, const float *psd);
/* The carrier test sees a carrier now. */
static inline bool fd_busy_carrier(const struct fd_busy *b)
{
    return b->carrier;
}
/* The channel must count as busy for the MAC and the noise floor must
 * stand still: a carrier, or no verdict of the carrier test yet. */
static inline bool fd_busy_hold(const struct fd_busy *b)
{
    return b->carrier || !b->carrier_known;
}
const char *fd_busy_state_name(enum fd_busy_state s);
/* "-", "share", "carrier" or "share+carrier". */
const char *fd_busy_cause(const struct fd_busy *b);

#endif /* FARTD_BUSY_H */
