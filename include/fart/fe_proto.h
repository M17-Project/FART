/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Wire format of the events of the receiver front end (fart/fe.h), for a
 * front end that runs in another process or on another core than its
 * back end. Every event is a record of FART_FE_PROTO_RECORD bytes,
 * followed by its data (fart_fe_sink: data, len) in the same stream or in
 * a ring that the record names. All fields are little-endian; floats are
 * IEEE 754 single precision.
 *
 * Record:
 *    0  u8   version (FART_FE_PROTO_VERSION)
 *    1  u8   type (enum fart_fe_event_type)
 *    2  u8   framing (FART_PHY_FRAMING_*)
 *    3  u8   0
 *    4  u32  length of the data, bytes
 *    8  u32  sequence number of the record (from 0, wraps)
 *   12  u32  burst number
 *   16  u64  sample index
 *   24  the fields of the type, from offset 24 on (unused bytes 0):
 *       SYNC    u32 sub, u32 sub_steps, f32 cfo, f32 amp, f32 phase,
 *               f32 carrier_i, f32 carrier_q
 *       HEADER  u8 hdr[4], u8 profile, u8 code, u8 rv, u8 pilot_period,
 *               u16 len, u16 row_src, u32 nsym, u32 nbits, u64 end,
 *               u8 train, u8 nerr, u8 row, u8 0, f32 gain, f32 noise
 *       SOFT    u32 first_sym, u32 nsym, u32 first_bit, u32 nbits
 *       END     f32 power, u32 power_n, u8 carrier_valid, u8 demap,
 *               u8 0[2], f32 carrier_i, f32 carrier_q, f32 noise,
 *               f32 gain
 *       DROP    u8 reason, u8 train, u8 nerr, u8 row, u8 hdr[4],
 *               u16 row_src
 *       IQ      u32 n
 *
 * The data are the bytes of fart/fe.h: fart_cf32_t as two floats (real,
 * imaginary), soft bits and decisions as bytes. Both ends of a link must
 * be little-endian machines (LinHT: Cortex-A55 and Cortex-M33).
 *
 * The streams beside the events, for a back end whose samples stay with
 * the front end (struct fart_fe_rec). The same record, types from 16 on;
 * the burst field is 0 unless the type names it, and the index is the
 * one of the type:
 *
 *  type          dir   index            fields from offset 24
 *  16 BLOCK      f->b  first sample     u32 n, f32 power_db, u8 flags
 *     one block of the station clock: its power (energy detector) and
 *     the flags BLANKED (muted while this station sent), BUSY (a burst
 *     is open in the front end), SAMPLES (the data are its n samples,
 *     fart_cf32_t; else no data) and LAG (the receiver has not yet worked
 *     through the blocks before this one, so BUSY is that of an older
 *     block). A front end in lockstep with the back end sends the events
 *     of the block before it. One with its own clock (the M33 of the
 *     LinHT) may send the BLOCK first and the events of the block later,
 *     each event with its own sample index.
 *  17 TICK       b->f  first sample     u8 flags
 *     the back end is done with this block; flag TX: the block is part
 *     of a burst (else a burst that is still queued is given up). A front
 *     end on a lockstep medium waits for it; one with its own clock may
 *     use it to drop a burst that the back end ended early.
 *  18 SETTINGS   b->f  0                u32 profile, u32 fe_block,
 *                                       u32 sample_rate, u32 block_len,
 *                                       f32 capture_db, u8 carrier_cancel,
 *                                       u8 eq_ff, u8 eq_fb, u8 flags,
 *                                       u16 spectrum_ms, u8 det, u8 demap
 *     struct fart_fe_settings. A new profile, rate or block length starts
 *     the stream again, which the front end answers with INFO.
 *  19 SPECTRUM   f->b  first sample     u32 n
 *     a periodogram of n samples from index on, data n floats: linear
 *     power per bin, FFT shifted (bin 0 is -fs/2), a complex tone of
 *     amplitude A gives A^2. Every spectrum_ms at most, from windows
 *     without a blanked sample (the carrier test of the busy detector).
 *  20 TX         b->f  burst start      u32 offset, u32 n, u32 total,
 *                                       u8 form, u8 flags, u16 0,
 *                                       f32 level
 *     n samples of the burst `burst` from sample `offset` of the burst
 *     on; total is the length of the burst (0 = not known yet); flags
 *     FIRST and LAST. form CF32 (the only form): fart_cf32_t at the
 *     station rate, the front end conditions them. level: peak of |x| on
 *     the converter (0 = as set).
 *  21 TXDONE     f->b  real start       u32 sent, u32 late, u32 holes,
 *                                       u8 status
 *     the burst `burst` is over: samples sent, samples by which its
 *     start was late, samples of holes inside it, status COMPLETE or CUT
 *     (given up early by a TICK without TX).
 *  22 INFO       f->b  start index      u32 sample_rate, u32 block_len,
 *                                       u32 radio_rate, u32 station_id
 *     the stream of the front end: its first record and the first after
 *     a new start (struct fart_radio_info). The next BLOCK has index 0.
 *  23 SOURCE     b->f  0                u16 src
 *     the frame of the burst `burst` came from the station src: the
 *     front end calls fart_fe_chan_source() with them.
 *  24 OBSERVE    b->f  0                u8 kind, u8 0, u16 corr_len,
 *                                       u16 skip, u16 0, i32 lag_min,
 *                                       i32 lag_max, u32 n_max, f32 rot_i,
 *                                       f32 rot_q, f32 pair_i, f32 pair_q
 *     observe the next burst that begins after this record
 *     (fart_radio_observe(): kind FART_RADIO_OBS_*): copy its TX frames
 *     and the RX frames of the transceiver from lag_min to lag_max +
 *     its length, radio frames from its first frame, and reduce them:
 *     the delay search and the estimate of lib/otxcal (struct
 *     otx_config of these fields, the TX DC pair in the samples of the
 *     burst) or, for TEMP, otx_sensor_mean().
 *  25 OBS        f->b  burst start      u8 status, u8 kind, u16 flags,
 *                                       i32 lag, u32 n, f32 peak, then
 *                                       TXDC and BOOT: f32 residual_i,
 *                                       f32 residual_q, f32 gain_i,
 *                                       f32 gain_q, f32 evm
 *                                       TEMP: f32 mean_i, f32 mean_q,
 *                                       f32 sd_q
 *     the observation of the burst `burst`: status DONE, else CUT, GAP,
 *     SHORT or CONFIG with the numbers 0; the OTX_F_* flags of the
 *     estimate, the lag in radio frames from the first frame of the
 *     burst, the samples used, and the largest |I| or |Q| of them (full
 *     scale 1).
 *
 * Records in a byte stream (a pipe, a socket) follow each other with
 * their data; fart_fe_proto_read() finds them in any pieces of bytes.
 * Each direction counts its own sequence numbers.
 */
#ifndef FART_FE_PROTO_H
#define FART_FE_PROTO_H

#include <stddef.h>
#include <stdint.h>

#include "fart/fe.h"

#define FART_FE_PROTO_VERSION 1u
#define FART_FE_PROTO_RECORD  64u

enum fart_fe_rec_type {
    FART_FE_REC_BLOCK    = 16,
    FART_FE_REC_TICK     = 17,
    FART_FE_REC_SETTINGS = 18,
    FART_FE_REC_SPECTRUM = 19,
    FART_FE_REC_TX       = 20,
    FART_FE_REC_TXDONE   = 21,
    FART_FE_REC_INFO     = 22,
    FART_FE_REC_SOURCE   = 23,
    FART_FE_REC_OBSERVE  = 24,
    FART_FE_REC_OBS      = 25,
};

#define FART_FE_BLOCK_BLANKED 0x01u
#define FART_FE_BLOCK_BUSY    0x02u
#define FART_FE_BLOCK_SAMPLES 0x04u
#define FART_FE_BLOCK_LAG     0x08u

#define FART_FE_TICK_TX       0x01u

/* SETTINGS flags: the back end wants the samples of each block (BLOCK
 * with SAMPLES), and spectrum rows (SPECTRUM). COLD: the receiver trains
 * the equaliser of every header cold (fart_fe_set_warm_start() off). */
#define FART_FE_SET_SAMPLES   0x01u
#define FART_FE_SET_SPECTRUM  0x02u
#define FART_FE_SET_COLD      0x04u

#define FART_FE_TX_CF32       0u
#define FART_FE_TX_FIRST      0x01u
#define FART_FE_TX_LAST       0x02u

#define FART_FE_TXDONE_COMPLETE 0u
#define FART_FE_TXDONE_CUT      1u

/* OBS status */
#define FART_FE_OBS_DONE      0u  /* the result is the data             */
#define FART_FE_OBS_CUT       1u  /* the burst was cut                  */
#define FART_FE_OBS_GAP       2u  /* RX frames of the burst were missed */
#define FART_FE_OBS_SHORT     3u  /* too few frames for an estimate     */
#define FART_FE_OBS_CONFIG    4u  /* a request that does not fit        */

/* Bins of a spectrum row. */
#define FART_FE_SPECTRUM_N    256u

struct fart_fe_block_rec {
    fart_sample_t index;
    uint32_t n;
    float    power_db;
    uint8_t  flags;
};

struct fart_fe_tick_rec {
    fart_sample_t index;
    uint8_t  flags;
};

/* The configuration of a front end in another process or on another
 * core: what fart_fe_init() and the setters of fart/fe.h take. 0 in a
 * field of the receiver is the default of fart/fe.h. */
struct fart_fe_settings {
    uint32_t profile;
    uint32_t fe_block;     /* fart_fe_rx_config.block                    */
    uint32_t sample_rate;  /* of the station (the profile)               */
    uint32_t block_len;    /* samples per block of the station clock     */
    float    capture_db;   /* fart_fe_set_capture(), 0 = off             */
    uint8_t  carrier_cancel;
    uint8_t  eq_ff, eq_fb; /* fart_fe_set_equaliser(), 0 = default       */
    uint8_t  flags;        /* FART_FE_SET_*                              */
    uint16_t spectrum_ms;  /* rows at most this often                    */
    uint8_t  det, demap;   /* the stage implementation, 0 = the C one    */
};

struct fart_fe_spectrum_rec {
    fart_sample_t index;
    uint32_t n;
};

struct fart_fe_tx_rec {
    fart_sample_t start;
    uint32_t burst;
    uint32_t offset, n, total;
    uint8_t  form, flags;
    float    level;
};

struct fart_fe_txdone_rec {
    fart_sample_t start;
    uint32_t burst;
    uint32_t sent, late, holes;
    uint8_t  status;
};

struct fart_fe_info_rec {
    fart_sample_t start_index;
    uint32_t sample_rate, block_len, radio_rate, station_id;
};

struct fart_fe_source_rec {
    uint32_t burst;
    uint16_t src;
};

struct fart_fe_observe_rec {
    uint8_t  kind;
    uint16_t corr_len, skip;
    int32_t  lag_min, lag_max;
    uint32_t n_max;
    float    rot_i, rot_q, pair_i, pair_q;
};

struct fart_fe_obs_rec {
    fart_sample_t start;
    uint32_t burst;
    uint8_t  status, kind;
    uint16_t flags;
    int32_t  lag;
    uint32_t n;
    float    peak;
    union {
        struct { float residual_i, residual_q, gain_i, gain_q, evm; } txdc;
        struct { float mean_i, mean_q, sd_q; } temp;
    } v;
};

/* Any record: an event (type 1 to 6, u.ev) or a record of the streams
 * beside them. len: bytes of data that follow it. */
struct fart_fe_rec {
    uint8_t  type;
    uint32_t seq;
    uint32_t len;
    union {
        struct fart_fe_event        ev;
        struct fart_fe_block_rec    block;
        struct fart_fe_tick_rec     tick;
        struct fart_fe_settings     settings;
        struct fart_fe_spectrum_rec spectrum;
        struct fart_fe_tx_rec       tx;
        struct fart_fe_txdone_rec   txdone;
        struct fart_fe_info_rec     info;
        struct fart_fe_source_rec   source;
        struct fart_fe_observe_rec  observe;
        struct fart_fe_obs_rec      obs;
    } u;
};

/* The record of r (type, len and the fields of its type) with the
 * sequence number seq, into rec. */
void fart_fe_proto_put(const struct fart_fe_rec *r, uint32_t seq,
                       uint8_t rec[FART_FE_PROTO_RECORD]);
/* A record back. Returns 0, or -1 for another version or an unknown
 * type. */
int fart_fe_proto_get(const uint8_t rec[FART_FE_PROTO_RECORD],
                      struct fart_fe_rec *r);

/*
 * Records on a byte stream. The reader collects a record and its data
 * from bytes that come in any pieces; the data go to the buffer of the
 * caller (cap bytes, the largest record that the stream may carry).
 * fart_fe_proto_read() takes bytes from *p (n bytes left in *n) and
 * stops after a whole record: it returns 1 with the record in rd->r and
 * its data in rd->data (valid until the next call), 0 when it took all
 * bytes without finishing one, and -1 for a bad record (another version,
 * an unknown type, more data than cap, a sequence number out of order);
 * the stream is then lost.
 */
struct fart_fe_proto_reader {
    uint8_t  rec[FART_FE_PROTO_RECORD];
    size_t   have;         /* bytes of the record or of its data         */
    int      in_data;
    uint32_t seq;          /* the next sequence number                   */
    uint8_t *data;
    size_t   cap;
    struct fart_fe_rec r;
};
void fart_fe_proto_reader_init(struct fart_fe_proto_reader *rd, void *data,
                               size_t cap);
int fart_fe_proto_read(struct fart_fe_proto_reader *rd, const uint8_t **p,
                       size_t *n);

/* The settings into a front end that was made with their profile and
 * fe_block. Returns 0, or -1 when the front end refuses one of them (the
 * others are set). */
int fart_fe_settings_apply(fart_fe_t *fe, const struct fart_fe_settings *s);

/* The record of ev with the sequence number seq and data_len bytes of
 * data, into rec. */
void fart_fe_proto_encode(const struct fart_fe_event *ev, uint32_t seq,
                          uint32_t data_len,
                          uint8_t rec[FART_FE_PROTO_RECORD]);

/* The event of a record, its sequence number and the length of its data.
 * Returns 0, or -1 for another version or an unknown type. */
int fart_fe_proto_decode(const uint8_t rec[FART_FE_PROTO_RECORD],
                         struct fart_fe_event *ev, uint32_t *seq,
                         uint32_t *data_len);

#endif /* FART_FE_PROTO_H */
