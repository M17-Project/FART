/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * PHY API. A PHY turns a MAC frame (MPDU, bytes) into a burst of complex
 * baseband samples, and finds and decodes bursts in a continuous RX
 * stream. The PHY owns preamble, sync, PHY header, FEC and CRC.
 *
 * The MAC never sees samples. It sees:
 *   - decoded frames with RX metadata (callback),
 *   - a carrier sense state (energy and "frame in progress"),
 *   - the exact airtime of a frame of a given length, in samples.
 *
 * A PHY is a table of functions, so a wrapper (fart_phy_frontend_wrap())
 * can stand in for it. There is no plugin loader.
 */
#ifndef FART_PHY_H
#define FART_PHY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fart/iq.h"

typedef struct fart_phy fart_phy_t;

/*
 * RX metadata. Full scale (0 dBFS) is |x| = 1.0, the level of the GMSK
 * modulator output.
 *
 * GMSK PHY definitions of the estimates:
 *   start, end  from the decode instant and the known frame length,
 *               refined by correlation with the re-modulated burst
 *               (typically within +-1 sample).
 *   rssi_db     mean |x|^2 over the burst, signal plus noise, dBFS.
 *   snr_db      data-aided Es/N0 (SNR in the symbol-rate bandwidth).
 *   evm_db      data-aided EVM of the received samples against the
 *               re-modulated burst, after gain, phase and CFO correction.
 *   cfo_hz      received carrier minus nominal carrier, Hz.
 * If crc_ok is true, the estimates use the full burst. If crc_ok is
 * false, they use only the preamble and the PHY header (which passed
 * their own CRC). cfo_hz uses the same part of the burst.
 *
 * Burst profiles (framing BURST and LINEAR), with
 * fart_phy_set_carrier_cancel(): the receiver estimates the
 * unmodulated carrier that the transmitter sends with the burst (LO
 * leakage of a zero-IF transmitter) and removes it. carrier_i + j
 * carrier_q is this carrier as a constant at the output of the
 * modulator of the transmitter (full scale 1.0, as modulate() gives the
 * burst): the transmitter cancels it when it adds the negative value to
 * its samples. evm_db and snr_db are values without the carrier;
 * rssi_db holds it. See fart/frontend.h.
 *
 * Burst profiles: ber is an estimate of the bit error rate of the coded
 * bits of the payload before the decoder, made from the soft bits alone
 * (the mean of 1 / (1 + e^|L|) over the bits, L = log-likelihood ratio).
 * It is there for a burst with a good and with a bad CRC. ber_post is
 * the same mean over the output of the LDPC decoder (NaN for the
 * convolutional code, whose decoder gives no soft output): near 0 for a
 * burst that decoded, large for one that did not. harq is true if the
 * payload decoded only from the sum with an earlier burst
 * (fart_phy_set_harq()).
 */
struct fart_phy_rx_meta {
    fart_sample_t start;   /* sample index of the burst start (estimate) */
    fart_sample_t end;     /* sample index just after the burst end      */
    float rssi_db;         /* burst power, dBFS                          */
    float snr_db;          /* estimate, NaN if not known                 */
    float evm_db;          /* estimate, NaN if not known                 */
    float cfo_hz;          /* carrier frequency offset estimate          */
    bool  crc_ok;          /* payload CRC result                         */
    uint8_t phy_id;        /* which PHY profile decoded it               */
    bool  carrier_valid;   /* carrier_i and carrier_q hold an estimate   */
    float carrier_i;       /* carrier of the transmitter, see above      */
    float carrier_q;
    bool  ber_valid;       /* ber and ber_post hold an estimate          */
    float ber;             /* bit error rate before the decoder          */
    float ber_post;        /* LDPC: after the decoder; else NaN          */
    bool  harq;            /* decoded with Chase combining               */
    uint32_t burst;        /* burst PHY: the number of the burst in its
                              front end (fart_fe_event.burst)            */
};

/* Frame decoded (also called for CRC failures, with crc_ok = false). */
typedef void (*fart_phy_rx_cb)(void *user, const uint8_t *frame, size_t len,
                               const struct fart_phy_rx_meta *meta);

struct fart_phy_config {
    uint32_t sample_rate;   /* complex samples per second          */
    uint32_t profile;       /* PHY-specific profile number, 0 = default */
    fart_phy_rx_cb rx_cb;
    void *rx_user;
};

struct fart_phy_info {
    const char *name;       /* profile name, e.g. "qpsk-25k-r34"     */
    uint8_t  phy_id;
    uint32_t symbol_rate;   /* symbols per second                    */
    float    raw_bit_rate;  /* channel bits per second before FEC    */
    size_t   max_frame_len; /* largest MPDU in bytes                 */
    float    occupied_bw_hz;/* approximate 99 % bandwidth            */
};

struct fart_phy_ops {
    int    (*get_info)(fart_phy_t *p, struct fart_phy_info *info);

    /* Exact number of samples of a burst that carries `len` bytes,
     * including ramp up/down and tail. The MAC uses it for timers, NAV
     * and the duration field. */
    size_t (*airtime)(fart_phy_t *p, size_t len);

    /* Build the burst for `frame`. Writes airtime(len) samples to `out`
     * (caller gives enough space). Returns the sample count or -1. */
    long   (*modulate)(fart_phy_t *p, const uint8_t *frame, size_t len,
                       fart_cf32_t *out, size_t out_cap);

    /* Feed RX samples in order, any block size. Calls rx_cb for each
     * decoded burst, from inside this call. If first_sample is not the
     * index after the last sample of the previous call, the PHY acts as
     * if rx_gap() was called. */
    int    (*receive)(fart_phy_t *p, const fart_cf32_t *iq, size_t n,
                      fart_sample_t first_sample);

    /* Tell the PHY the RX stream had a gap (blanked block during own TX).
     * The PHY resets its sync state. */
    void   (*rx_gap)(fart_phy_t *p);

    /* Carrier sense, valid after the last receive() call:
     * true if the PHY is inside a burst (preamble seen, frame open), and
     * after a decoded frame until the estimated burst end. GMSK: the
     * preamble is detected only at its end, so a burst is "busy" about
     * 54 symbols (FART burst framing) after its first sample. Use the
     * energy detector too. */
    bool   (*rx_busy)(fart_phy_t *p);

    void   (*destroy)(fart_phy_t *p);

    /* Optional (NULL = not supported): the burst of modulate() in
     * pieces, so that its first samples are ready before the PHY has
     * made the rest. mod_begin() prepares the burst for `frame` and
     * returns airtime(len), or -1. mod_pull() then writes the next
     * min(n, samples left) samples of it to `out` and returns their
     * count (0 after the end). The samples are the same as those of
     * modulate(), whatever the size of the pieces. modulate() and a new
     * mod_begin() end the burst in progress. */
    long   (*mod_begin)(fart_phy_t *p, const uint8_t *frame, size_t len);
    size_t (*mod_pull)(fart_phy_t *p, fart_cf32_t *out, size_t n);
};

struct fart_phy {
    const struct fart_phy_ops *ops;
};

/*
 * The PHY. Two framings, selected by the profile:
 *   - FART_PHY_FRAMING_GMSK (profile 1): the FART burst with
 *     GMSK, a short sync word and a coherent receiver with soft
 *     decisions (src/phy/cgmsk.c);
 *   - FART_PHY_FRAMING_LINEAR (profiles 2 to 13): QPSK and QAM, see
 *     below (src/phy/lphy.c).
 * The profiles are numbered by bandwidth and then by bit rate: 1 to 6
 * in the class 25k, 7 to 13 in the class 110k, 14 and 15 in the class 350k
 * (src/phy/fe/profiles.c).
 * Id 0 is not a profile on air. The name of a class is the nominal
 * channel width that it fits into: 25k a 25 kHz channel (about 22 kHz
 * occupied), 110k about 110 kHz occupied.
 *
 * Profile 0 in fart_phy_config selects
 * FART_PHY_DEFAULT_PROFILE: profile 1, gmsk-25k-r34, the GMSK
 * profile of the class 25k and the control profile (20.8 kBd, 99 % bandwidth
 * 21.5 kHz, code rate 3/4, 62.5 kS/s). Each profile has a fixed complex
 * sample rate. cfg->sample_rate must be equal to it, or 0 (then the PHY
 * uses the profile rate). Create returns NULL for an unknown profile or
 * a rate mismatch.
 *
 * A receiver decodes every burst of its framing with the same sample
 * rate, samples per symbol and BT, whatever the CRC and FEC of the
 * burst: the PHY header of the burst tells the coding. meta.phy_id is
 * the profile number of the transmitter (from the PHY header).
 *
 * The profile rate is the rate at the PHY. A radio backend with a
 * faster stream decimates to it.
 */
#define FART_PHY_DEFAULT_PROFILE 1u

/* Payload code of a profile (field fec). Each code has a CRC-32 of the
 * frame; the convolutional code has K = 7 (src/phy/fe/conv.h, payload.h). */
#define FART_PHY_FEC_CONV_R12 1  /* convolutional, rate 1/2              */
#define FART_PHY_FEC_CONV_R34 3  /* convolutional, punctured, rate 3/4   */
/* A rate of the LDPC code alone: a profile with it has no convolutional
 * code, each of its bursts has the LDPC code. */
#define FART_PHY_FEC_LDPC_R56 4  /* LDPC, rate 5/6                        */

#define FART_PHY_FRAMING_GMSK   1  /* GMSK burst, coherent receiver (cgmsk.c) */
#define FART_PHY_FRAMING_LINEAR 2  /* FART linear burst: QPSK, QAM (lphy.c) */

struct fart_phy_profile {
    uint8_t     id;             /* profile number, 1..15 (8 bits in the
                                 * PHY header, bit id of a 16-bit mask
                                 * in the MAC)                           */
    const char *name;
    uint32_t    sample_rate;    /* complex samples per second            */
    unsigned    k;              /* samples per symbol                    */
    unsigned    m;              /* length of the Gaussian pulse, symbols
                                 * (linear profiles: see below)          */
    float       bt;             /* Gaussian filter bandwidth-time        */
    int         fec;            /* rate of the payload code:
                                 * FART_PHY_FEC_* (each with a CRC-32)   */
    int         code;           /* payload code that the PHY sends by
                                 * default, FART_PHY_CODE_* (below)      */
    size_t      max_frame_len;  /* largest MPDU, bytes                   */
    float       occupied_bw_hz; /* 99 % bandwidth, measured by fart-phytest */
    uint8_t     framing;        /* FART_PHY_FRAMING_*                    */
};

/* Largest profile id. The ids are 1..count. */
unsigned fart_phy_profile_count(void);
/* Short name of a convolutional payload code (field fec, K = 7): v27,
 * or v27p34, and "unknown" for any other value. */
const char *fart_phy_fec_name(int fec);
/* Profile by id (0 = default). NULL if unknown. */
const struct fart_phy_profile *fart_phy_profile_get(uint32_t id);

/* Counters of one PHY instance (diagnostics, tests, tools). */
struct fart_phy_stats {
    uint64_t detected;       /* preamble detections                       */
    uint64_t header_errors;  /* PHY header failed CRC or version check    */
    uint64_t crc_ok;         /* frames delivered with crc_ok = true       */
    uint64_t crc_fail;       /* frames delivered with crc_ok = false      */
    uint64_t too_long;       /* header length > max_frame_len, dropped    */
    uint64_t gaps;           /* sync resets (rx_gap or sample index jump) */
    uint64_t captured;       /* open bursts given up for a stronger one
                              * (fart_phy_set_capture)                    */
};
fart_phy_t *fart_phy_create(const struct fart_phy_config *cfg);

/*
 * Linear profiles (FART_PHY_FRAMING_LINEAR, ids 2 to 13): QPSK, 16QAM,
 * 64QAM and 256QAM with a root raised cosine pulse, for a high bit rate in the
 * same channel. They are entries of the profile table above, made with
 * fart_phy_create(); in such an entry k is the number of samples per
 * symbol rounded down, m the half length of the pulse in symbols and bt
 * its roll-off. The burst has a sync word and a header in pi/2-BPSK, so
 * that one receiver decodes every profile with the same sample rate,
 * symbol rate and roll-off.
 *
 * The signal is not a constant envelope: the mean level of a burst is
 * tx_rms (full scale = 1.0) and the peaks reach full scale. The power
 * amplifier must be linear up to the peak.
 *
 * RX metadata of the linear profiles:
 *   evm_db      error power of the equaliser output against the symbols
 *               of the decoded burst, relative to the mean symbol power
 *               (data-aided; header only if crc_ok is false).
 *   snr_db      -evm_db: the Es/N0 that gives this EVM. Distortion
 *               (multipath that the equaliser leaves, phase noise) counts
 *               as noise.
 *   cfo_hz, rssi_db, start, end: as for the GMSK profiles.
 */
struct fart_phy_linear_profile {
    uint8_t  id;               /* profile number, as in the profile table */
    uint32_t symbol_rate;      /* symbols per second                      */
    uint8_t  sps16;            /* samples per symbol, times 16 (even)     */
    uint8_t  bits_per_symbol;  /* 2 = QPSK, 4 = 16QAM, 6 = 64QAM,
                                * 8 = 256QAM                               */
    float    tx_rms;           /* mean level of the burst, full scale 1.0 */
    uint8_t  pilot_period;     /* data symbols per pilot symbol           */
};
/* Parameters of a linear profile. NULL for the other profiles. */
const struct fart_phy_linear_profile *fart_phy_linear_profile_get(uint32_t id);

/* Energy of one symbol of a burst of profile id, in sample power times
 * samples (GMSK: k; linear: samples per symbol times tx_rms^2). Es/N0 is
 * this value over the noise power per sample. 0 for an unknown id. */
float fart_phy_profile_symbol_energy(uint32_t id);

/*
 * Rate table of a profile, for a rate selection: against the link
 * quality q = FART_PHY_RATE_Q0_DB + k * FART_PHY_RATE_STEP_DB (the peak
 * power of the transmitter, full scale 1, over the noise power per
 * sample at the PHY rate, dB), the loss probability of a 1500-byte MPDU
 * and what the receiver reports for a burst of the profile: the mean SNR
 * estimate (meta.snr_db) and the mean log10 of the BER estimate
 * (meta.ber). NaN where the receiver has no value. One scale for the
 * profiles of a group: a transmitter with a peak limit sends 16-QAM and
 * 64-QAM with less mean power than QPSK, and the curves hold that.
 * Measured with the receiver of this library in white noise
 * (src/phy/ratecal/, ratetab.c is made from it). NULL for a profile without
 * curves (profile 1).
 */
#define FART_PHY_RATE_POINTS  45u
#define FART_PHY_RATE_Q0_DB   (-4.0f)
#define FART_PHY_RATE_STEP_DB 1.0f
struct fart_phy_rate_curve {
    uint8_t id;
    float per[FART_PHY_RATE_POINTS];
    float snr[FART_PHY_RATE_POINTS];
    float lber[FART_PHY_RATE_POINTS];
};
const struct fart_phy_rate_curve *fart_phy_rate_curve_get(uint32_t id);

/*
 * Equaliser of a linear PHY instance: ff forward taps, half a symbol
 * apart (odd, 1 to 33; 1 = no equaliser, one complex gain), and fb
 * decision feedback taps, one symbol apart (0 to 8). The default is 7
 * and 3. Returns 0, or -1 for a bad value or another PHY.
 */
int fart_phy_linear_set_equaliser(fart_phy_t *p, unsigned ff, unsigned fb);

/*
 * Warm start of the header training of a linear PHY instance
 * (fart_fe_set_warm_start() in fart/fe.h), on by default; off trains the
 * equaliser of every header cold. Returns 0, or -1 for another PHY.
 */
int fart_phy_linear_set_warm_start(fart_phy_t *p, bool on);

/*
 * Receive worker of a linear PHY instance: the decoder of the bursts runs
 * where the worker wants, for example in a thread on another core. The
 * jobs have the numbers 0, 1, 2 and so on.
 *
 *   post(ctx, n)  the jobs below n are ready to run. The worker calls
 *                 fart_phy_linear_rx_job() once for each, in order.
 *   done(ctx, n)  wait until the jobs below n are finished, and return
 *                 how many are (at least n). It does not wait for an n
 *                 that is reached already.
 *   destroy(ctx)  the PHY goes away, all jobs are finished.
 *
 * The PHY calls both from the thread that calls receive(). The worker
 * gives the memory order: what is written before post() is seen by the
 * job, and what the job writes is seen after done(). rx_cb still runs
 * inside receive(), in burst order, but in a call after the one with the
 * end of the burst, and rx_busy() is true until then. At most 4 bursts
 * wait, then receive() waits. fart_phy_true_ber() has no meaning with a
 * worker.
 *
 * Call fart_phy_linear_set_rx_worker() once, after the other settings and
 * before the first samples. Returns 0, or -1 for another PHY, without
 * memory or with a worker already set. fart_phy_linear_rx_flush() waits
 * for the bursts that are still in the decoder and calls rx_cb for them.
 */
struct fart_phy_rx_worker {
    void *ctx;
    void (*post)(void *ctx, unsigned n);
    unsigned (*done)(void *ctx, unsigned n);
    void (*destroy)(void *ctx);
};
int fart_phy_linear_set_rx_worker(fart_phy_t *p,
                                  const struct fart_phy_rx_worker *w);
void fart_phy_linear_rx_job(fart_phy_t *p, unsigned n);
void fart_phy_linear_rx_flush(fart_phy_t *p);

/*
 * The MAC header of the frame of burst `burst` (fart_phy_rx_meta.burst)
 * names the station src (fart_fe_chan_source() in fart/fe.h), for the
 * stored channels of the warm start of a linear PHY instance with its own
 * front end. Returns 0, or -1 for another PHY.
 */
int fart_phy_linear_rx_source(fart_phy_t *p, uint32_t burst, uint16_t src);


/*
 * Linear PHY instance, for plot and test tools: the payload symbols of
 * the burst whose rx_cb is running, if its CRC passed. *y is the
 * equaliser output and *sent the symbols that were sent (data symbols
 * and pilots, in burst order), both with the mean power 1. Valid only
 * inside rx_cb. Returns the count, or 0 (other PHY, failed CRC, outside
 * rx_cb).
 */
size_t fart_phy_linear_rx_symbols(fart_phy_t *p, const fart_cf32_t **y,
                                  const fart_cf32_t **sent);

/*
 * Burst profiles: estimate and remove the carrier of the transmitter in
 * each burst (default: off). Returns 0, or -1
 * for a PHY without this function.
 */
int fart_phy_set_carrier_cancel(fart_phy_t *p, bool on);

/*
 * Capture of a stronger burst (burst profiles, GMSK and linear; off by
 * default). While the receiver demodulates a burst, its detector keeps
 * searching. A sync word that verifies with a level at least margin_db
 * above the level of the open burst replaces it: the open burst is
 * given up (it cannot decode under a burst that much stronger) and the
 * new one is demodulated. Nothing changes on air. margin_db <= 0 turns
 * it off. fart_phy_stats.captured counts the bursts given up.
 * Returns 0, or -1 for a PHY without this function.
 */
int fart_phy_set_capture(fart_phy_t *p, float margin_db);

/*
 * Chase combining (HARQ) in the receiver of a burst profile. The PHY
 * keeps the soft bits of up to `entries` bursts whose payload failed
 * the CRC. When a later burst of the same profile and length fails too,
 * and carries the same frame, the PHY decodes the sum of both. Nothing
 * changes on air.
 *
 * mask marks the bits of a frame that can differ between a frame and
 * its retransmission (a 1 in mask[i] marks the same bit of byte i of
 * the frame; at most 20 bits). The PHY finds their change from the two
 * bursts. fart_mac_harq_mask() gives the mask of the FART MAC.
 *
 * ir: incremental redundancy for the bursts with the LDPC code. The PHY
 * header of such a burst names its redundancy version (RV 0 to 3,
 * fart_phy_set_tx_rv()): the part of the circular buffer of the code
 * that it carries (src/phy/ldpc.h). The receiver keeps the
 * soft values in buffer positions and combines the bursts of one frame
 * with any RV and any profile of the receiver family, because the
 * profiles of one length share the mother code. Without ir a burst with
 * RV 1 to 3 still decodes alone, and combines only with bursts of the
 * same profile and RV. A burst with the convolutional code always has
 * RV 0.
 *
 * Buffer limits: entries, timeout_ms, min_len. When all entries are in
 * use, a new failed burst takes the place of the oldest entry if that
 * one is older than protect_ms, else the place of the newest entry
 * (not_kept counts the burst that lost its place). So the first losses
 * of an aggregate stay until its retransmission, which repeats them in
 * their order, and the last failed burst is always kept. A burst that
 * decodes alone frees the entries of its frame (freed).
 */
struct fart_phy_harq_config {
    unsigned entries;       /* failed bursts kept; 0 = off               */
    uint32_t timeout_ms;    /* a kept burst is dropped after this time;
                               0 = 3000                                  */
    size_t   min_len;       /* shorter frames are not kept, bytes        */
    const uint8_t *mask;    /* copied by fart_phy_set_harq()             */
    size_t   mask_len;
    bool     ir;            /* incremental redundancy (LDPC bursts)      */
    uint32_t protect_ms;    /* 0 = timeout_ms / 3                        */
};
struct fart_phy_harq_stats {
    uint64_t stored;        /* failed bursts kept                        */
    uint64_t combined;      /* decoder runs on a sum                     */
    uint64_t recovered;     /* of these, frames with a good CRC          */
    uint64_t not_kept;      /* kept bursts younger than protect_ms that
                               gave their place to a new one             */
    uint64_t freed;         /* kept bursts dropped because a later burst
                               of their frame decoded alone              */
    uint64_t mismatch;      /* kept bursts that correlated with a failed
                               burst, but not in every part of the
                               buffer: another frame (step 1)            */
    uint64_t rx_rv[4];      /* LDPC bursts received with RV 0 to 3       */
    size_t   mem_bytes;     /* memory of the kept bursts and the tables  */
};
/* Returns 0, or -1 for a PHY without this function or a bad mask. A
 * NULL cfg or entries = 0 turns the combining off (the default). */
int fart_phy_set_harq(fart_phy_t *p, const struct fart_phy_harq_config *cfg);
/* Returns -1 (and zeros) if the combining is off. */
int fart_phy_get_harq_stats(fart_phy_t *p, struct fart_phy_harq_stats *st);

/* Redundancy version (0 to 3) of the next bursts with the LDPC code that
 * the PHY sends (default 0, the burst of a PHY without incremental
 * redundancy). Send RV 1 to 3 only to a receiver with ir: a receiver
 * without it drops such a burst (its length field looks too long). The
 * airtime does not change. Returns 0, or -1 for another PHY or rv > 3. */
int fart_phy_set_tx_rv(fart_phy_t *p, unsigned rv);
unsigned fart_phy_get_tx_rv(fart_phy_t *p);

/*
 * Code of the payload of the bursts that a burst profile sends. CONV:
 * the convolutional code of the profile (fec). LDPC: the LDPC code of
 * src/phy/ldpc.h with the rate of the profile (fec) and a CRC-32. A new
 * PHY sends with the code of its profile (field code), which is LDPC on
 * every profile. One bit of the PHY header of each burst names its code,
 * so a receiver decodes both without a setting, and two stations with
 * different codes work together. airtime() follows the choice. Returns
 * 0, or -1 for another PHY, a bad value, LDPC on a profile without an
 * LDPC rate, or CONV on a profile whose rate is a rate of the LDPC code
 * alone (profile 12).
 */
#define FART_PHY_CODE_CONV 0
#define FART_PHY_CODE_LDPC 1
int fart_phy_set_code(fart_phy_t *p, int code);
/* The code of the bursts that the PHY sends, FART_PHY_CODE_*; CONV for a
 * PHY without the switch. */
int fart_phy_get_code(fart_phy_t *p);

/* For tests and tools: the true bit error rate of the soft bits of the
 * last burst that the PHY decoded, against the coded bits of `frame`
 * (the frame that was sent, len bytes). Valid inside the RX callback.
 * NaN if len is not the length of that burst. */
float fart_phy_true_ber(fart_phy_t *p, const uint8_t *frame, size_t len);

/* p must come from fart_phy_create. */
void fart_phy_get_stats(fart_phy_t *p, struct fart_phy_stats *st);

/*
 * The back end of a burst PHY alone: an event of a front end (fart/fe.h)
 * that runs elsewhere, in another process or on another core, with the
 * same profile and settings, and whose events come through the wire
 * format of fart/fe_proto.h. The PHY decodes the bursts of the events and
 * calls rx_cb as if it had received the samples itself; its own front
 * end, and so receive() and rx_busy(), are not used. Returns 0, or -1 for
 * a PHY without a front end of this framing.
 */
struct fart_fe_event;
int fart_phy_rx_event(fart_phy_t *p, const struct fart_fe_event *ev,
                      const void *data, size_t len);

/*
 * Event tap of a burst PHY, for a log of the bursts: fn gets every SYNC,
 * HEADER, END and DROP event of the front end (fart/fe.h) of the PHY
 * just before the PHY acts on it, inside receive() or fart_phy_rx_event(),
 * so it sees the same events whether the front end runs in this process
 * or elsewhere. The rx_cb of a burst comes after the tap of its END. NULL
 * fn turns it off. Returns 0, or -1 for a PHY without a front end.
 */
typedef void (*fart_phy_event_fn)(void *user, const struct fart_fe_event *ev);
int fart_phy_set_event_tap(fart_phy_t *p, fart_phy_event_fn fn, void *user);

/* The 4 bytes of the PHY header that the burst PHY p puts on a burst of
 * len bytes now (its profile, its code and its redundancy version,
 * fart_phy_set_code(), fart_phy_set_tx_rv()). Returns 0, or -1. */
int fart_phy_tx_header(fart_phy_t *p, size_t len, uint8_t hdr[4]);

#endif /* FART_PHY_H */
