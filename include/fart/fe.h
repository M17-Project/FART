/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Front end (libfartfe). The part of the receiver and of the transmitter
 * that also runs on a small core next to the radio: it is written in a
 * restricted C without malloc(), without double and without a clock, and
 * every object lives in one block of memory that the caller gives. The caller asks
 * for the size first (*_mem_size()) and then builds the object in its
 * block (*_init()). On Linux the block comes from malloc(), on a
 * microcontroller it is a static array.
 *
 * Stage cond: the raw samples of the transceiver to blocks of samples at
 * the profile rate, with the DC offset of the receiver removed.
 *
 * The receiver of a profile: the stages det (detector), sync (start,
 * carrier offset, phase and level from the sync word), hdr (header),
 * demod (equaliser, carrier and timing loops) and demap (soft bits). It
 * tells its back end (the decoders, the estimates and the callback of
 * the PHY, fart/phy.h) what it found through events. In a normal build
 * the PHY creates the front end and gets the events in the same thread;
 * the time of every event is a sample index, and the front end reads no
 * clock. The energy detector gives the block power for the CCA.
 *
 * The transmitter of a profile: the stage mod (the header and the coded
 * bits of a burst to samples), the stage txrf (the corrections of
 * fart/rf.h) and the stage txcond (samples to the raw frames of the
 * transceiver). The encoders stay in the back end.
 */
#ifndef FART_FE_H
#define FART_FE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fart/iq.h"

/*
 * Low-pass FIR of n taps: sin(2 pi fc t) / (pi t) with a Kaiser window
 * for a stop band attenuation of as dB, t = i - (n - 1) / 2 + mu.
 * fc: cut-off over the sample rate (0 < fc <= 0.5). The DC gain is about
 * 1 / (2 fc). Returns 0, or -1 for bad parameters.
 */
int fart_firdes_kaiser(unsigned n, float fc, float as, float mu, float *h);

/*
 * Decimator by M: one output sample for each M input samples, the
 * filter output at the first sample of each group. Filter: 2 M m + 1
 * taps, fc = 0.5 / M, stop band as dB; output times the scale
 * (default 1). The filter design and the time behaviour follow
 * firdecim_crcf_create_kaiser of liquid-dsp 1.6.0.
 *
 * fart_fir_decim_mem_size() is the size of its block (0 for M < 2 or
 * m = 0); fart_fir_decim_init() builds it there and returns it, or NULL.
 * fart_fir_decim_create() of fart/dsp.h makes one on the heap.
 */
typedef struct fart_fir_decim fart_fir_decim_t;
size_t fart_fir_decim_mem_size(unsigned M, unsigned m);
fart_fir_decim_t *fart_fir_decim_init(void *mem, size_t size, unsigned M,
                                      unsigned m, float as);
void fart_fir_decim_reset(fart_fir_decim_t *q);
void fart_fir_decim_set_scale(fart_fir_decim_t *q, float scale);
/* x: M samples */
void fart_fir_decim_execute(fart_fir_decim_t *q, const fart_cf32_t *x,
                            fart_cf32_t *y);
/* x: M n samples, y: n samples */
void fart_fir_decim_execute_block(fart_fir_decim_t *q, const fart_cf32_t *x,
                                  size_t n, fart_cf32_t *y);

/*
 * Interpolator by M: for each input sample M output samples. Filter:
 * fart_firdes_kaiser() with 2 M m taps (the last of 2 M m + 1 dropped),
 * fc = 0.5 / M, stop band as dB, as a polyphase filter. The output is
 * the zero-stuffed input convolved with the filter, times the scale
 * (default 1, which gives a DC gain of about 1). The filter design and
 * the time behaviour follow firinterp_crcf_create_kaiser of liquid-dsp
 * 1.6.0.
 *
 * fart_fir_interp_mem_size() is the size of its block (0 for M < 2 or
 * m = 0); fart_fir_interp_init() builds it there and returns it, or
 * NULL. fart_fir_interp_create() of fart/dsp.h makes one on the heap.
 */
typedef struct fart_fir_interp fart_fir_interp_t;
size_t fart_fir_interp_mem_size(unsigned M, unsigned m);
fart_fir_interp_t *fart_fir_interp_init(void *mem, size_t size, unsigned M,
                                        unsigned m, float as);
void fart_fir_interp_reset(fart_fir_interp_t *q);
void fart_fir_interp_set_scale(fart_fir_interp_t *q, float scale);
/* y: M samples */
void fart_fir_interp_execute(fart_fir_interp_t *q, fart_cf32_t x,
                             fart_cf32_t *y);
/* y: M n samples */
void fart_fir_interp_execute_block(fart_fir_interp_t *q, const fart_cf32_t *x,
                                   size_t n, fart_cf32_t *y);

/*
 * Stage cond. Input: periods of raw frames of the transceiver, 32-bit I
 * and Q (full scale 2^31), at the radio rate. Output: blocks of
 * block_len samples at the profile rate (radio rate / decim).
 *
 *   - Q gets the other sign if conj is set (an I2S link with I and Q in
 *     the other order).
 *   - The DC offset of the receiver is removed in front of the
 *     decimator, so that the step between muted and real samples does
 *     not ring in the filter.
 *   - The decimator has a pass band gain of 1.
 *   - The first DC estimate is the mean of the first cal_blocks blocks
 *     of a stream, which are not delivered. After them a tracker follows
 *     the mean of what is left with the weight dc_beta per block, but
 *     only in blocks without muted samples and without signal (power up
 *     to 8 times the noise floor, the lowest block power with a slow
 *     rise), so that a burst does not pull it.
 *   - A block with muted samples is a blanked block.
 *   - A DC estimate above bad_dc in I or Q means that the I2S frame of
 *     the stream does not line up any more: the samples are not valid.
 *
 * dc_off: no DC removal (the tracker and the first estimate are not
 * used).
 */
struct fart_fe_cond_config {
    unsigned decim;        /* radio rate / profile rate: 1, 2, 4 or 8   */
    unsigned fir_m;        /* decimator: delay, samples at the output   */
    float    fir_as;       /* decimator: stop band, dB                  */
    uint32_t block_len;    /* samples per block at the profile rate     */
    unsigned cal_blocks;   /* blocks of the first DC estimate, >= 1     */
    float    dc_beta;      /* tracker: weight of one block              */
    bool     dc_off;
    bool     conj;
    float    bad_dc;       /* broken stream above this DC               */
};

typedef struct fart_fe_cond fart_fe_cond_t;

/*
 * The stages cond and txcond of a radio stream as every sample path of
 * FART sets them up (the ALSA backend, the M33 firmware of the LinHT):
 * the filters of FART_FE_STREAM_FIR_M samples of delay with a stop band of
 * FART_FE_STREAM_FIR_AS dB, the first DC estimate over the first 50 ms
 * and a broken stream above a DC of half the full scale. dc_corner_hz is
 * the corner of the DC tracker (< 0: no DC removal). max_in: the most
 * samples of one call of fart_fe_txcond_run() (at least 2
 * FART_FE_STREAM_FIR_M).
 */
#define FART_FE_STREAM_FIR_M  10u
#define FART_FE_STREAM_FIR_AS 70.0f
void fart_fe_cond_stream(struct fart_fe_cond_config *c, unsigned decim,
                         uint32_t sample_rate, uint32_t block_len,
                         float dc_corner_hz, bool conj);

/* One complete block: block_len samples, blank if it holds muted
 * samples. */
typedef void (*fart_fe_block_fn)(void *user, const fart_cf32_t *iq,
                                 bool blank);

/* Size of the block of memory; 0 for a bad configuration. */
size_t fart_fe_cond_mem_size(const struct fart_fe_cond_config *cfg);
fart_fe_cond_t *fart_fe_cond_init(void *mem, size_t size,
                                  const struct fart_fe_cond_config *cfg);

/*
 * A new stream (after a stop of the transceiver): the first DC estimate
 * again, the noise floor and the block under construction are cleared,
 * the decimator starts from zeros. The DC estimate of the old stream
 * stays in use until the first estimate of the new one is ready.
 */
void fart_fe_cond_restart(fart_fe_cond_t *c);

/*
 * One period of `frames` raw frames (a multiple of decim). iq NULL or
 * mute: the period is zeros and counts as muted. track: the tracker may
 * follow (false while the transceiver measures itself). Calls out() for
 * each complete block. Returns 1 when the DC estimate became bad in this
 * period (once per stream, until fart_fe_cond_restart()), else 0.
 */
int fart_fe_cond_period(fart_fe_cond_t *c, const int32_t *iq, size_t frames,
                        bool mute, bool track, fart_fe_block_fn out,
                        void *user);

/* The DC estimate in use (I, Q; full scale 1). */
void fart_fe_cond_dc(const fart_fe_cond_t *c, float *i, float *q);
/* The first estimate of the stream is above bad_dc: a broken stream. */
bool fart_fe_cond_cal_bad(const fart_fe_cond_t *c);
/* fart_fe_cond_period() reported a bad DC in this stream. */
bool fart_fe_cond_broken(const fart_fe_cond_t *c);

/*
 * Stage mod of the transmitter: the modulator of a profile. Input: the
 * header of a burst as sent (4 bytes) and the coded bits of its payload
 * (MSB first, as the encoders of the back end make them). Output: the
 * samples of the burst at the profile rate, full scale 1, in pieces of
 * any length; the pieces give the same samples as the whole burst. The
 * back end makes the header and the coded bits (fart/phy.h), and the
 * stages txrf (fart/rf.h) and txcond follow.
 *
 * Linear framing: the pilot period of the bursts is that of the profile.
 */
struct fart_fe_mod_config {
    uint32_t profile;      /* profile of the transmitter (fart/phy.h)    */
};

typedef struct fart_fe_mod fart_fe_mod_t;

/* Size of the block of memory; 0 for a profile without a modulator. */
size_t fart_fe_mod_mem_size(const struct fart_fe_mod_config *cfg);
fart_fe_mod_t *fart_fe_mod_init(void *mem, size_t size,
                                const struct fart_fe_mod_config *cfg);
/* A new burst: hdr, and nbits coded bits (GMSK: whole bytes). coded NULL
 * makes a burst of the training part only. Returns the samples of the
 * burst, or -1 when nbits is too large for the profile. */
long fart_fe_mod_begin(fart_fe_mod_t *m, const uint8_t *hdr,
                       const uint8_t *coded, size_t nbits);
/* The next up to n samples of the burst. Returns the count, 0 at its
 * end. */
size_t fart_fe_mod_pull(fart_fe_mod_t *m, fart_cf32_t *out, size_t n);

/*
 * Stage txcond, the last stage of the transmitter: blocks of samples of
 * a burst at the profile rate (full scale |x| = 1) to raw frames of the
 * transceiver, 32-bit I and Q (full scale 2^31) at the radio rate. The
 * counterpart of the stage cond.
 *
 *   - The interpolator (radio rate / profile rate, filter delay fir_m
 *     samples at the profile rate, stop band fir_as dB) has a pass band
 *     gain of 1. It starts from zeros with each burst.
 *   - The samples are scaled by level (0 < level <= 1) times the full
 *     scale of the converter, limited to it in I and in Q, and rounded.
 *   - Q gets the other sign if conj is set (an I2S link with I and Q in
 *     the other order).
 *
 * All arithmetic is in float. The largest value is 2^31 - 128, the
 * largest float below 2^31.
 */
struct fart_fe_txcond_config {
    unsigned interp;       /* radio rate / profile rate: 1, 2, 4 or 8   */
    unsigned fir_m;        /* interpolator: delay, samples at the input */
    float    fir_as;       /* interpolator: stop band, dB               */
    uint32_t max_in;       /* most samples of one call, >= 2 fir_m      */
    float    level;        /* digital TX level, 0 < level <= 1          */
    bool     conj;
};

typedef struct fart_fe_txcond fart_fe_txcond_t;

/* txcond of a radio stream (see fart_fe_cond_stream()). */
void fart_fe_txcond_stream(struct fart_fe_txcond_config *c, unsigned interp,
                           uint32_t max_in, float level, bool conj);

/* Size of the block of memory; 0 for a bad configuration. */
size_t fart_fe_txcond_mem_size(const struct fart_fe_txcond_config *cfg);
fart_fe_txcond_t *fart_fe_txcond_init(void *mem, size_t size,
                                      const struct fart_fe_txcond_config *cfg);
/* A new burst: the interpolator starts from zeros. */
void fart_fe_txcond_start(fart_fe_txcond_t *c);
/* n samples (n <= max_in) to n interp frames in out (2 values each).
 * Returns the number of frames. */
size_t fart_fe_txcond_run(fart_fe_txcond_t *c, const fart_cf32_t *x,
                          size_t n, int32_t *out);
/* The end of a burst: the tail of the interpolator (2 fir_m zeros at
 * the input) to out. Returns the number of frames, 0 without
 * interpolation. */
size_t fart_fe_txcond_end(fart_fe_txcond_t *c, int32_t *out);

/*
 * Energy detector for CCA: the mean of |x|^2 over the last
 * window_samples samples, in dBFS. Separate from the receiver of a
 * profile, so that the MAC can use one detector with any PHY.
 * fart_fe_energy_process() takes a block and returns the power over the
 * last window (over all samples seen, if fewer than the window), with a
 * floor of -150 dBFS. A window of 0 is invalid (mem_size 0, init NULL).
 * fart_fe_energy_create() of fart/dsp.h makes one on the heap.
 */
typedef struct fart_fe_energy fart_fe_energy_t;
size_t fart_fe_energy_mem_size(uint32_t window_samples);
fart_fe_energy_t *fart_fe_energy_init(void *mem, size_t size,
                                      uint32_t window_samples);
float fart_fe_energy_process(fart_fe_energy_t *e, const fart_cf32_t *iq,
                             size_t n);
void fart_fe_energy_reset(fart_fe_energy_t *e);

/* ------------------------------------------------------------------ */
/* Receiver front end and its events                                   */

enum fart_fe_event_type {
    FART_FE_EV_SYNC   = 1,  /* a burst passed the sync step             */
    FART_FE_EV_HEADER = 2,  /* its header decoded                       */
    FART_FE_EV_SOFT   = 3,  /* demodulated symbols and their soft bits  */
    FART_FE_EV_END    = 4,  /* the last symbol is demodulated           */
    FART_FE_EV_DROP   = 5,  /* the burst was given up                   */
    FART_FE_EV_IQ     = 6,  /* GMSK: samples of the burst               */
};

enum fart_fe_drop_reason {
    FART_FE_DROP_HEADER  = 1,  /* the header failed its CRC or checks   */
    FART_FE_DROP_LENGTH  = 2,  /* the header names a too long frame     */
    FART_FE_DROP_CAPTURE = 3,  /* a stronger burst took its place       */
    FART_FE_DROP_GAP     = 4,  /* a gap in the samples, or a new setting */
};

/* SYNC: the burst start (index of the event) and the carrier. */
struct fart_fe_sync {
    uint32_t sub;          /* fraction of the start, in sub_steps        */
    uint32_t sub_steps;    /* steps of the fraction per sample           */
    float    cfo;          /* carrier offset, cycles per sample          */
    float    amp;          /* level of the sync word                     */
    float    phase;        /* carrier phase at the burst start, rad      */
    float    carrier_i;    /* carrier of the sender over the signal,     */
    float    carrier_q;    /* from the sync word (0 without the function) */
};

/*
 * How the equaliser of the header was trained (linear framing), in the
 * HEADER and DROP events. The warm start (fart_fe_set_warm_start()) starts
 * from one of the stored channels of the last good headers, the one
 * nearest to the new burst in carrier offset and level; the other values
 * say why the training was cold. 0 for the GMSK framing, which has no
 * equaliser training.
 */
enum fart_fe_train {
    FART_FE_TRAIN_NONE   = 0,  /* GMSK: no training                       */
    FART_FE_TRAIN_COLD   = 1,  /* cold: the warm start is off (or a 110 kHz
                                  profile, or more equaliser taps than a
                                  stored channel holds)                   */
    FART_FE_TRAIN_WARM   = 2,  /* from a stored channel                   */
    FART_FE_TRAIN_NOCHAN = 3,  /* cold: no stored channel (the first
                                  header, or the last ones failed warm)   */
    FART_FE_TRAIN_LEVEL  = 4,  /* cold: the nearest stored channel is
                                  more than 6 dB away in level            */
    FART_FE_TRAIN_CFO    = 5,  /* cold: it is more than 150 Hz away in
                                  carrier offset                          */
    FART_FE_TRAIN_AGE    = 6,  /* cold: every stored channel is too old   */
    FART_FE_TRAIN_FAILED = 7,  /* cold again: the warm header failed      */
    FART_FE_TRAIN_WORSE  = 8,  /* cold again: the warm header fitted worse
                                  than the stored burst                   */
};

/* The row of the stored channels in HEADER and DROP, 1 to 8: the one that
 * started the training (also when that header then trained cold again);
 * FART_FE_ROW_NONE for a cold training. */
#define FART_FE_ROW_NONE 0u
/* The station of a stored channel (fart_fe_chan_source()), the MAC
 * address of fart/mac.h; FART_FE_SRC_NONE while it is not known. */
#define FART_FE_SRC_NONE 0u

/* nerr of HEADER and DROP when the decoder gave no header to count
 * against (a DROP for a capture or a gap). */
#define FART_FE_NERR_NONE 255u

/* HEADER: the bytes of the PHY header and what they say. */
struct fart_fe_header {
    uint8_t  hdr[4];       /* the header as sent                         */
    uint8_t  profile;      /* profile id of the sender                   */
    uint8_t  code;         /* FART_PHY_CODE_* of the payload             */
    uint8_t  rv;           /* redundancy version                         */
    uint8_t  pilot_period; /* linear: data symbols per pilot             */
    uint16_t len;          /* MPDU bytes                                 */
    uint32_t nsym;         /* symbols of the burst                       */
    uint32_t nbits;        /* soft bits of the payload that will come    */
    fart_sample_t end;     /* index just after the last sample           */
    uint8_t  train;        /* enum fart_fe_train                         */
    uint8_t  nerr;         /* hard decisions of the header soft bits that
                              differ from the code word of the decoded
                              header (0 to 80)                           */
    uint8_t  row;          /* stored channel of the training, or
                              FART_FE_ROW_NONE                           */
    uint16_t row_src;      /* its station when the training began, or
                              FART_FE_SRC_NONE                           */
    float    gain;         /* linear: gain and noise power of the        */
    float    noise;        /* equaliser output over the header symbols
                              (0 for GMSK)                               */
};

/*
 * SOFT: symbols first_sym .. first_sym + nsym - 1 of the burst and the
 * soft bits first_bit .. first_bit + nbits - 1 of its payload (0 to 255,
 * whitening removed). Data, linear framing: nsym equaliser outputs
 * (fart_cf32_t), nsym carrier phases (float, rad), then the nbits soft
 * bits (6 steps per unit of LLR); the symbols of the header come in one
 * event without soft bits after HEADER. GMSK framing: one soft bit per
 * symbol (nbits = nsym), then the decision of each symbol (int8_t, +1
 * or -1, before the decoder).
 */
struct fart_fe_soft {
    uint32_t first_sym, nsym;
    uint32_t first_bit, nbits;
};

/* END: the burst is complete; the index is its end. Linear framing:
 * all fields. GMSK framing: carrier_valid only, set when the carrier
 * function is on, and the back end estimates the carrier from the
 * samples. */
struct fart_fe_end {
    float    power;        /* sum of |x|^2 over the samples of the burst */
    uint32_t power_n;      /* samples in the sum                         */
    uint8_t  carrier_valid;
    float    carrier_i;    /* carrier of the sender over the level of    */
    float    carrier_q;    /* the symbols, from the equaliser            */
    float    noise;        /* noise power of the equaliser output        */
    float    gain;         /* gain of the equaliser output               */
    uint8_t  demap;        /* enum fart_fe_demap_used: who made the soft
                              bits                                       */
};

enum fart_fe_demap_used {
    FART_FE_DEMAP_C     = 0,  /* the C demapper of the front end         */
    FART_FE_DEMAP_STAGE = 1,  /* the demap stage (fart_fe_set_stage())   */
    FART_FE_DEMAP_MIXED = 2,  /* the stage, and after a failure the C one */
};

/* DROP: for HEADER and LENGTH also the decoder output and the training
 * of the header that failed. */
struct fart_fe_drop {
    uint8_t reason;        /* enum fart_fe_drop_reason                   */
    uint8_t train;         /* enum fart_fe_train of its last training,
                              NONE without a header                      */
    uint8_t nerr;          /* as in HEADER; FART_FE_NERR_NONE without one */
    uint8_t hdr[4];        /* the decoder output (CRC failed or another
                              check), 0 without one                      */
    uint8_t row;           /* as in HEADER, FART_FE_ROW_NONE without a   */
    uint16_t row_src;      /* header                                     */
};

/* IQ (GMSK framing): n samples of the burst from the index of the event
 * on, as the front end received them (fart_cf32_t). The back end compares
 * them with the burst made again from the decoded frame; they come in
 * order, from the end of the ramp up to the start of the tail, each
 * before the SOFT event that needs it. */
struct fart_fe_iq {
    uint32_t n;
};

struct fart_fe_event {
    uint8_t  type;         /* enum fart_fe_event_type                    */
    uint8_t  framing;      /* FART_PHY_FRAMING_*                         */
    uint32_t burst;        /* number of the burst in this front end      */
    fart_sample_t index;   /* SYNC, HEADER: burst start; END: its end    */
    union {
        struct fart_fe_sync   sync;
        struct fart_fe_header header;
        struct fart_fe_soft   soft;
        struct fart_fe_end    end;
        struct fart_fe_drop   drop;
        struct fart_fe_iq     iq;
    } u;
};

/* The back end: event() gets each event with its data, in order, from
 * inside fart_fe_samples() or fart_fe_gap(). */
struct fart_fe_sink {
    void (*event)(void *user, const struct fart_fe_event *ev,
                  const void *data, size_t len);
    void *user;
};

struct fart_fe_rx_config {
    uint32_t profile;      /* profile of the receiver (fart/phy.h)       */
    uint32_t block;        /* samples that the state machine takes in
                              one piece; the history holds it and what
                              the stages read behind it. 0 = 4096        */
};

typedef struct fart_fe fart_fe_t;

/* Size of the block of memory of a front end; 0 for a profile without
 * one. */
size_t fart_fe_mem_size(const struct fart_fe_rx_config *cfg);
/* Build it in mem (size bytes). NULL for a bad configuration or a block
 * that is too small. The front end is at the start of its block. */
fart_fe_t *fart_fe_init(void *mem, size_t size,
                        const struct fart_fe_rx_config *cfg,
                        const struct fart_fe_sink *sink);

/* Samples in order, any count, at the profile rate. If first is not the
 * index after the last sample of the previous call, the front end acts
 * as after fart_fe_gap(). */
void fart_fe_samples(fart_fe_t *fe, const fart_cf32_t *iq, size_t n,
                     fart_sample_t first);
/* The stream had a gap: an open burst is given up, the search starts
 * again. */
void fart_fe_gap(fart_fe_t *fe);
/* A burst is open, or the last one has not yet ended (carrier sense of
 * the PHY, fart_phy_ops.rx_busy). */
bool fart_fe_busy(const fart_fe_t *fe);

/* Settings, as the functions of fart/phy.h with the same names. Each
 * returns 0, or -1 for a value or a framing without it. */
int fart_fe_set_carrier_cancel(fart_fe_t *fe, bool on);
int fart_fe_set_capture(fart_fe_t *fe, float margin_db);
int fart_fe_set_equaliser(fart_fe_t *fe, unsigned ff, unsigned fb);
/* Warm start of the header training of the linear framing, on by default:
 * the equaliser starts from a stored channel of an earlier good header and
 * follows it with NLMS, and trains cold with RLS when the header fails or
 * fits worse than that one. The front end keeps the channels of up to 8
 * stations and takes the one nearest to the new burst in carrier offset
 * and level, within 150 Hz and 6 dB; a channel trained cold goes into a
 * free row or replaces the one used least recently. Only the 25 kHz
 * profiles (symbol rates up to 25 kBd) with up to 7 forward and 3 feedback
 * taps use it; off trains every header cold. -1 for the GMSK framing,
 * whose training is always cold. */
int fart_fe_set_warm_start(fart_fe_t *fe, bool on);
/* The back end decoded the frame of burst `burst` (fart_fe_event.burst)
 * and its MAC header names the station `src` as its sender: the stored
 * channel of that burst belongs to src, and another stored channel of src
 * goes, so that a station keeps one row after a cold training. Nothing
 * happens when no stored channel comes from that burst (a failed header,
 * a channel replaced since). Returns 0, or -1 for FART_FE_SRC_NONE and for
 * the GMSK framing. */
int fart_fe_chan_source(fart_fe_t *fe, uint32_t burst, uint16_t src);

struct fart_fe_stats {
    uint64_t detected;       /* bursts whose header was decoded           */
    uint64_t header_errors;  /* header failed its CRC or checks           */
    uint64_t too_long;       /* header length > max_frame_len, dropped    */
    uint64_t gaps;           /* sync resets (gap or a new setting)        */
    uint64_t captured;       /* open bursts given up for a stronger one   */
    uint64_t warm;           /* header trainings from the stored channel  */
    uint64_t warm_failed;    /* of them: the header failed, trained cold  */
    uint64_t warm_worse;     /* of them: the header fitted worse than the
                                stored one, trained cold                  */
    uint64_t chan_new;       /* channels stored in a new row               */
    uint64_t chan_replaced;  /* of them: a stored channel was dropped for
                                it (the one used least recently)          */
    uint64_t chan_tagged;    /* rows given their station
                                (fart_fe_chan_source())                    */
    uint64_t chan_merged;    /* rows dropped as an older row of a station
                                that was tagged again                     */
};
void fart_fe_get_stats(const fart_fe_t *fe, struct fart_fe_stats *st);

/* ------------------------------------------------------------------ */
/* Stage table                                                         */

/*
 * The stages det and demap have a C implementation in the front end,
 * which is the default and always present, and may have another one, for
 * example on an NPU, which fart_fe_set_stage() puts in their place. Each
 * call of an implementation gets a deadline as a sample index: the
 * sample by which the front end needs the result. The implementation
 * maps it to its own clock. When it reports an error or a missed
 * deadline, the front end takes the result of its C implementation and
 * keeps it for the rest of the burst (demap), or until the next burst
 * (det).
 */
enum fart_fe_stage {
    FART_FE_STAGE_DET   = 1,
    FART_FE_STAGE_DEMAP = 2,
};

/*
 * A run of data symbols of the payload of a linear burst for the demap
 * stage. Symbol i is the equaliser output y[i]; the constellation of the
 * profile (bps bits per symbol, Gray mapped, mean power 1) times gain[i]
 * is its expected value, and noise[i] the power of the noise around it.
 * The stage writes bps soft bits per symbol to soft (I bits first, the
 * top bit first): 127.5 + 6 L before the whitening, with L the LLR of a 1
 * bit; white[i bps + j] = 1 inverts bit j of symbol i (255 - value)
 * before the value is limited to 0 .. 255 and rounded down, as
 * fart_fe_demap_c() does.
 */
struct fart_fe_demap_job {
    unsigned bps;
    size_t n;
    const fart_cf32_t *y;
    const float *gain;
    const float *noise;
    const uint8_t *white;
    uint8_t *soft;
};

/* A hit of the det stage: the burst start, to a sample, and if known the
 * carrier offset (cycles per sample). */
struct fart_fe_hit {
    fart_sample_t start;
    bool cfo_valid;
    float cfo;
    size_t used;           /* samples of the call up to the decision */
};

struct fart_fe_stage_ops {
    /* demap: 0, or -1 for an error or a missed deadline */
    int (*demap)(void *ctx, const struct fart_fe_demap_job *job,
                 fart_sample_t deadline);
    /* det: the n samples from index first on, in order, without a gap
     * since the last call (else first jumps). 1: a hit (hit filled,
     * used = the samples of the call that it consumed); 0: no hit, all
     * consumed; -1: an error or a missed deadline. */
    int (*det)(void *ctx, const fart_cf32_t *iq, size_t n, fart_sample_t first,
               fart_sample_t deadline, struct fart_fe_hit *hit);
};

/* Use ops (with ctx) for the stage `which`; NULL ops = the C
 * implementation again. Returns 0, or -1 for a stage that the framing of
 * the front end does not have (demap: linear framing only). Takes effect
 * with the next burst. */
int fart_fe_set_stage(fart_fe_t *fe, enum fart_fe_stage which,
                      const struct fart_fe_stage_ops *ops, void *ctx);

/* The C demapper (max-log), as the front end runs it. */
void fart_fe_demap_c(const struct fart_fe_demap_job *job);

#endif /* FART_FE_H */
