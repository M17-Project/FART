/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Radio backend API: the only part of a station that changes with the
 * hardware. Backends: virtual (fart-channeld over a Unix socket) and
 * alsa (the I2S PCM devices of an I/Q transceiver directly, full duplex,
 * short turnaround: LinHT, Raspberry Pi SX1255 HAT; needs libasound),
 * at the end of this file.
 *
 * The backend works in blocks. The daemon loop is:
 *
 *   for (;;) {
 *       poll(radio fd, tun fd, control fd)
 *       if radio readable:
 *           fart_radio_recv(...)          -> RX block k (or blanked)
 *           PHY receive, MAC tick
 *           fart_radio_send(...)          -> TX block k (samples or idle)
 *   }
 *
 * Every RX block must get exactly one TX block. The TX block always has
 * block_len samples when tx_active is true. The backend owns the T/R
 * switch: tx_active = true keys the transmitter for that block.
 */
#ifndef FART_RADIO_H
#define FART_RADIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fart/fe.h"
#include "fart/iq.h"

typedef struct fart_radio fart_radio_t;

struct fart_radio_info {
    uint32_t sample_rate; /* complex samples per second */
    uint32_t block_len;   /* samples per block          */
    /* Rate of the stream of the transceiver (or of the virtual medium),
     * which the backend decimates to sample_rate. 0 = sample_rate. */
    uint32_t radio_rate;
    /* The only radio rate that the backend runs: a sample rate must divide
     * it, so a PHY profile of another rate needs another backend. 0 = the
     * backend runs other radio rates too. */
    uint32_t radio_rate_fixed;
    uint32_t station_id;  /* backend-specific, 0 if n/a */
    /* Backend time of local sample 0. Virtual backend: the medium sample
     * index of the first RX block (for logs that compare stations).
     * 0 if n/a. */
    uint64_t start_index;
    /* A backend that hears its own bursts (fart_radio_set_measure()):
     * the first sample of a burst handed over at sample index i
     * (fart_radio_send_burst()) is in the RX stream between i +
     * tx_delay_min_us and i + tx_delay_max_us, in time at the sample
     * rate. Both 0 = not known. */
    uint32_t tx_delay_min_us, tx_delay_max_us;
};

/*
 * sample_index is the station's own sample clock (fart/iq.h): the first
 * RX block after open has sample_index 0, and each block adds block_len.
 * The backend never skips or repeats samples; a gap on the wire is an
 * error (recv returns -1).
 */
struct fart_radio_block {
    fart_sample_t sample_index; /* first sample of this block           */
    bool blanked;               /* RX muted because this station was TX */
    /* Measurement mode only (fart_radio_set_measure()): the samples are
     * real, but the station was keyed, so the block would be blanked
     * without the mode. A backend that does not know it leaves it false. */
    bool keyed;
    /* block_len samples, valid until the next recv. NULL for a backend
     * whose front end runs elsewhere (fart_radio_set_fe()) while the
     * station asks for no samples.                                     */
    const fart_cf32_t *iq;
    /* Only from a backend whose front end runs elsewhere: the events of
     * the block went to the sink of the backend before recv returned,
     * and these fields come from the front end.                        */
    float power_db;             /* energy detector, dBFS (-150 blanked) */
    bool fe_busy;               /* a burst is open in the front end     */
    const float *psd;           /* a spectrum row that ended in this
                                   block (FART_FE_SPECTRUM_N bins,
                                   fart/fe_proto.h), or NULL            */
    fart_sample_t psd_index;    /* first sample of its window           */
};

/*
 * Virtual backend: connect to fart-channeld at `socket_path`, send HELLO
 * and wait for WELCOME. Returns NULL on error (errno set; ECONNREFUSED or
 * ENOENT when the medium does not run, EADDRINUSE when the name is in use,
 * EUSERS when the medium is full, EPROTO on protocol errors).
 * station_name: 1..31 printable characters, unique on the medium.
 */
fart_radio_t *fart_radio_virtual_open(const char *socket_path,
                                      const char *station_name);
/*
 * The same for a station whose PHY profile runs at sample_rate: the
 * medium rate divided by 1, 2, 4 or 8 (0 = the medium rate). The backend
 * decimates the RX blocks and interpolates the TX blocks with FIR
 * filters; the block of the station is the block of the medium divided
 * by the same factor. EINVAL for a rate that does not fit.
 */
fart_radio_t *fart_radio_virtual_open_rate(const char *socket_path,
                                           const char *station_name,
                                           uint32_t sample_rate);

/*
 * Front end model of the virtual backend, for simulations of the TX level
 * and the RX gain: TX samples are scaled by tx_db, RX samples by rx_db,
 * and a received sample above full scale on I or Q becomes overload (full
 * scale, random phase from `seed`). Off until the first call. Returns -1
 * (EINVAL) for a radio of another backend.
 */
int  fart_radio_virtual_set_gain(fart_radio_t *r, double tx_db, double rx_db,
                                 uint32_t seed);

int  fart_radio_get_info(fart_radio_t *r, struct fart_radio_info *info);
int  fart_radio_fd(fart_radio_t *r); /* for poll(), POLLIN = block ready */

/* Receive the next RX block. Returns 0, or -1 on error / medium closed.
 * EAGAIN: no block although fart_radio_fd() was readable (alsa: only
 * the counts of dropped blocks were left); poll again. */
int  fart_radio_recv(fart_radio_t *r, struct fart_radio_block *blk);

/*
 * Send the TX block for the block just received. `iq` is NULL or ignored
 * when tx_active is false. When tx_active is true, `iq` has block_len
 * samples (pad with zeros).
 */
int  fart_radio_send(fart_radio_t *r, bool tx_active, const fart_cf32_t *iq);

/*
 * A burst whose first sample leaves at the sample index `start`, handed
 * over ahead of its blocks. Call it between fart_radio_recv and the
 * fart_radio_send of the first block of the burst; start is the index
 * after the block just received, where the TX block of that
 * fart_radio_send leaves. The station then sends the same samples block
 * by block as always (the last block padded with zeros).
 *
 * The station hands the burst over whole (first and last set) or in
 * parts as it makes them (a PHY with mod_pull, fart/phy.h): the first
 * call has the first n samples, each later call the next n samples, the
 * call with last set the end, all before the fart_radio_send of the
 * first block of the burst.
 *
 * A hardware backend copies the burst into its TX queue at once, so it
 * has no gap when the station is late with a later block, and a backend
 * whose front end runs elsewhere sends it there with its start index. A
 * backend that does not need it ignores it (the lockstep virtual
 * medium). When the station stops the burst early (an idle block comes
 * before all samples were sent), the backend drops the rest.
 * Returns -1 on error (EINVAL for a start that is not the index after
 * the block just received). Otherwise, for the first call, the number of
 * samples at the station rate by which the first sample leaves later
 * than `start` (the station took longer than the cushion of the backend
 * to make the burst); 0 = in time, and 0 for the later calls. A backend
 * without the function, the virtual medium and a front end elsewhere
 * (which reports a late start afterwards) give 0.
 */
int  fart_radio_send_burst(fart_radio_t *r, fart_sample_t start,
                           const fart_cf32_t *iq, size_t n, bool first,
                           bool last);

/*
 * Measurement mode, for a calibration that sends and receives at the same
 * time through a loop-back of the transceiver (the online TX DC
 * calibration of fartd, src/daemon/txobs.h). While it
 * is on, the backend keeps the RX samples while the station transmits,
 * marks no block blanked for a transmission and pauses the updates of
 * the DC estimate of the receiver. It marks the blocks of a transmission
 * keyed instead (struct fart_radio_block), so that a station that
 * observes its own burst can keep them from its receiver. A block is then
 * blanked only when the backend lost samples. The owner of the RF path
 * decides what the receiver hears in this time (fart_radio_observe()).
 * Returns 0, or -1: errno ENOTSUP when the backend cannot receive while
 * it transmits (virtual medium).
 */
int  fart_radio_set_measure(fart_radio_t *r, bool on);

/*
 * RX sleep, for a station that needs no samples for a while (on the
 * LinHT: the link is off, and no waterfall and no test runs).
 * fart_radio_sleep(r, true) stops the stream, so that the backend, its
 * threads and the transceiver interface rest; the RF path stays in
 * receive state. It is refused with EINPROGRESS between fart_radio_recv()
 * and fart_radio_send(), and while a burst is still in the queue or on
 * air. While the radio sleeps, fart_radio_fd() is -1 or never readable,
 * and recv and send fail with EAGAIN.
 *
 * fart_radio_sleep(r, false) starts the stream again and returns when its
 * first block is ready. The sample index then starts at 0 again, as after
 * fart_radio_reopen(); fart_radio_fd() can change, and
 * fart_radio_get_info() can have a new start_index. Asking for the state
 * the radio is in does nothing.
 * Returns 0, or -1: errno ENOTSUP when the backend cannot stop its
 * stream, else the error of the stream; a radio that did not
 * start again is unusable (the station must stop).
 */
int  fart_radio_sleep(fart_radio_t *r, bool sleep);

/*
 * New stream parameters at run time, for a change of the PHY profile to
 * another sample rate.
 */
struct fart_radio_stream {
    uint32_t sample_rate;   /* station rate, of the new PHY profile       */
    uint32_t radio_rate;    /* rate of the transceiver stream. 0 = the
                               lowest of sample_rate x 1, 2, 4, 8 that the
                               hook takes (without a hook: the old rate
                               when sample_rate divides it, else
                               sample_rate)                               */
    uint32_t block_len;     /* samples per block at sample_rate; 0 = the
                               same time as the old block                 */
    uint32_t tx_buffer_us;  /* playback buffer; 0 = as before             */
};

/* Called by fart_radio_reopen() while no stream runs and the RF path is
 * in receive state: the owner of the RF path sets the transceiver to
 * radio_rate (on LinHT: "rate HZ" to the helper). 0, or -1 with errno:
 * EINVAL = the transceiver does not take this rate (the backend tries
 * the next one), anything else = the rate cannot change. */
typedef int (*fart_radio_reopen_hook)(void *user, uint32_t radio_rate);

/*
 * Reopen the stream with new parameters, without closing the control
 * plane: the stream stops (the RF path goes to receive state), hook()
 * runs, and the stream starts again at the new rates. The station must
 * call it between the fart_radio_send() of a block and the next
 * fart_radio_recv(), with no burst in progress. After it the sample
 * index starts at 0 again, fart_radio_fd() can change, and
 * fart_radio_get_info() has the new rate and block length.
 *
 * After fart_radio_recv() failed with EPROTO (the alsa backend: the
 * stream carries no valid samples any more, its I2S frame does not line
 * up), the same call with the parameters of the stream that ran makes a
 * new set-up of the transceiver (the hook runs also for the same rate)
 * and starts the stream again.
 *
 * A backend may give a new handle: *r is updated. Returns 0, or -1 with
 * errno: ENOTSUP when the backend cannot change its rate; otherwise the error of the hook or of the new
 * stream. On -1 the backend has tried to start the old stream again
 * (calling the hook with the old rate when the new one was set): *r runs
 * as before, or is NULL when that failed too (the station must stop).
 */
int  fart_radio_reopen(fart_radio_t **r, const struct fart_radio_stream *s,
                       fart_radio_reopen_hook hook, void *user);

/*
 * The settings of a front end that runs elsewhere (fart/fe_proto.h): the
 * profile and the settings of the receiver, the samples and the spectrum
 * rows that the station wants. A new profile, sample rate or block length
 * starts a new receiver there; the station sends them when its PHY
 * changes. Returns 0, or -1: errno ENOTSUP for a backend whose samples
 * reach the station (the station runs the front end itself).
 */
struct fart_fe_settings;
int  fart_radio_set_fe(fart_radio_t *r, const struct fart_fe_settings *s);

/*
 * The station of a received frame to a front end that runs elsewhere:
 * the MAC header of the frame of burst `burst` (fart_fe_event.burst) names
 * src, which goes to fart_fe_chan_source() of that front end as a SOURCE
 * record (fart/fe_proto.h). Returns 0, or -1: errno ENOTSUP as
 * fart_radio_set_fe().
 */
int  fart_radio_fe_source(fart_radio_t *r, uint32_t burst, uint16_t src);

/*
 * The observation of an own burst (src/daemon/txobs.h): the online TX DC
 * calibration, whose receiver hears the burst, and the die temperature of
 * the SX1255, whose receiver gives its sensor during the burst. The next
 * burst that the station hands over after fart_radio_observe() is keyed
 * with a request of its kind to the owner of the RF path in place of
 * "tx" (the helper protocol):
 *
 *   FART_RADIO_OBS_TXDC   "tx observe STEPS": the receiver on the burst,
 *                         its LO STEPS synthesizer steps above the TX LO.
 *                         STEPS counts steps of the SX1255 (32 MHz / 2^20,
 *                         30.5 Hz) on every board: the helper of another
 *                         transceiver puts its RX LO that many hertz away
 *   FART_RADIO_OBS_BOOT   "tx observe boot STEPS": the same with the PA
 *                         held off (a bootstrap burst)
 *   FART_RADIO_OBS_TEMP   "tx observe temp": the die temperature sensor
 *                         on the RX ADC
 *
 * and the answer to the "rx" after it is kept for fart_radio_obs_take().
 * A front end that runs elsewhere (cfg not NULL) also copies the TX and RX
 * samples of the burst and reduces them there (lib/otxcal: the estimate,
 * or the mean for TEMP): cfg is at the radio rate, its delay window in
 * radio samples from the first sample of the burst on air, and pair is
 * the TX DC correction in the samples of the burst. A burst that joins a
 * transmission still in its tail is not observed (its answer is
 * "err=join"). o NULL asks only whether the backend can. Returns 0, or
 * -1: errno ENOTSUP for a backend without an owner of the RF path that
 * takes requests.
 */
enum fart_radio_obs_kind {
    FART_RADIO_OBS_TXDC = 0,
    FART_RADIO_OBS_BOOT = 1,
    FART_RADIO_OBS_TEMP = 2,
};

struct otx_config;
struct fart_radio_obs {
    uint8_t  kind;                 /* enum fart_radio_obs_kind            */
    uint32_t lo_steps;             /* TXDC, BOOT                          */
    const struct otx_config *cfg;  /* a front end elsewhere, else NULL    */
    float    pair_i, pair_q;
};

int  fart_radio_observe(fart_radio_t *r, const struct fart_radio_obs *o);

/*
 * The observation of fart_radio_observe() is done: 1 with the answer of
 * the owner of the RF path to the "rx" after the burst in reply ("pa=0|1
 * err=-|STEP", see the LinHT helper) and, from a front end elsewhere, its
 * OBS record (fart/fe_proto.h) in *fe; 0 while it is not; -1 (ENOTSUP) as
 * fart_radio_observe(). fe may be NULL for a backend without a front end
 * elsewhere.
 */
struct fart_fe_obs_rec;
int  fart_radio_obs_take(fart_radio_t *r, char *reply, size_t cap,
                         struct fart_fe_obs_rec *fe);

/*
 * The station gives the observation of fart_radio_observe() up: a burst
 * not keyed yet is no longer observed, so that a later burst does not
 * take the request (a bootstrap burst holds the PA off), and the answer
 * of a burst still on air is not kept.
 */
void fart_radio_obs_cancel(fart_radio_t *r);

void fart_radio_close(fart_radio_t *r);

/* ------------------------------------------------------------------ */
/*
 * Control plane of a hardware backend: who switches the RF path.
 *
 * The I/Q plane of a hardware backend carries samples only. The T/R
 * switch, the synthesizer and the gains belong to one hardware owner
 * (on LinHT: linht-hwd). The backend and the station ask the owner
 * through this small interface, so the owner can change (helper process
 * now, a linht-hwd client later) and the I/Q code stays the same.
 *
 * set_tx(true) returns when the RF path is in transmit state, and
 * set_tx(false) when it is back in receive state. Both block for a few
 * milliseconds at most. request() is optional (NULL = no requests), see
 * fart_radio_ctl_request(). close() must leave the radio in receive
 * state.
 */
typedef struct fart_radio_ctl fart_radio_ctl_t;

struct fart_radio_ctl_ops {
    int  (*set_tx)(fart_radio_ctl_t *c, bool tx);
    int  (*request)(fart_radio_ctl_t *c, const char *request, char *reply,
                    size_t reply_cap);
    void (*close)(fart_radio_ctl_t *c);
};

struct fart_radio_ctl {
    const struct fart_radio_ctl_ops *ops;
};

/*
 * A request of the helper protocol to the owner of the RF path, one line
 * of text without the newline ("level PA MIXER_DB DAC_DB", "atten DB1
 * DB2", "freq HZ", "mute", "unmute", "status", "active 0|1 WHY", ...),
 * and wait for its answer. Safe to call from any thread. Returns 0 on
 * "ok", or -1: errno EIO when the owner answers "err TEXT", EBUSY when it
 * answers "err in transmit state" (the request cannot be done while the
 * RF path is keyed; the caller may ask again after the burst), ENOTSUP
 * when the owner takes no requests. When reply is not NULL, the text
 * after "ok" or "err" is copied to it.
 */
int fart_radio_ctl_request(fart_radio_ctl_t *c, const char *request,
                           char *reply, size_t reply_cap);

/*
 * Control through a helper process. `command` runs with /bin/sh -c; its
 * standard input and output are one socket. Protocol, one line each way:
 *
 *   helper -> backend   "ready"            after the radio is configured
 *   backend -> helper   "tx" | "rx"        switch the RF path
 *   helper -> backend   "ok" | "err TEXT"  answer to each request
 *   (more requests of the LinHT helper: fart_radio_ctl_request)
 *   backend -> helper   "active 0|1 WHY"   fartd: the radio is idle or
 *                                          in use, WHY = [radio] active
 *                                          (tx: the transmitter switch,
 *                                          always: a test session), sent
 *                                          after the start and at each
 *                                          change. The helper may hold
 *                                          board resources only while
 *                                          it is in use (LinHT: the
 *                                          charger in HIZ). A helper
 *                                          without it answers "err
 *                                          unknown request"; fartd then
 *                                          stops sending it.
 *   backend -> helper   "link 0|1"         fartd: a partner is associated
 *                                          (fart_mac_linked()), so an
 *                                          answer must come within the
 *                                          turnaround; the same rules as
 *                                          "active". The helper chooses
 *                                          the idle states of the host
 *                                          from it.
 *
 * The helper must go to receive state when its input closes, when it
 * gets a signal, and when "tx" lasts longer than its own time limit.
 * Returns NULL on error (errno set; ETIMEDOUT when "ready" does not come
 * within ready_timeout_ms, EPROTO when the helper says something else).
 */
fart_radio_ctl_t *fart_radio_ctl_cmd_open(const char *command,
                                          unsigned ready_timeout_ms);

/* ------------------------------------------------------------------ */
/*
 * Split backend: the front end runs in a second process, the station
 * gets its events, block records and spectrum rows over a socket in the
 * records of fart/fe_proto.h, and hands its bursts over as TX records.
 * `command` runs with /bin/sh -c, its standard input and output are one
 * socket (as the RF path helper). The process gets the settings first
 * and answers with INFO; then it sends the records of each block (the
 * events, a spectrum row, BLOCK) and waits for the TICK of the station
 * for that block. fart-fe (tools/fe) is such a process on the virtual
 * medium, the test of the split without hardware.
 *
 * Events go to `sink` from inside fart_radio_recv(). A burst of
 * fart_radio_send_burst() goes to the process as TX records with its
 * start index; the per-block fart_radio_send() then only says whether
 * the block is part of it. The process reports each burst with TXDONE.
 */
struct fart_radio_split_config {
    const char *command;
    struct fart_fe_sink sink;               /* the events             */
    const struct fart_fe_settings *settings; /* the first settings    */
    unsigned open_timeout_ms;               /* for INFO, 0 = 10000    */
};

struct fart_radio_split_stats {
    uint64_t blocks;
    uint64_t events, event_bytes;  /* records of the events and their
                                      data                              */
    uint64_t rows;                 /* spectrum rows                     */
    uint64_t sample_blocks;        /* blocks with their samples         */
    uint64_t tx_bursts, tx_done, tx_cut;
    uint64_t tx_late;              /* bursts that started late          */
    uint32_t tx_late_max;          /* samples                           */
    uint64_t bytes_in, bytes_out;
};

fart_radio_t *fart_radio_split_open(const struct fart_radio_split_config *cfg);
/* r must come from fart_radio_split_open (else -1, errno EINVAL). */
int fart_radio_split_get_stats(fart_radio_t *r,
                               struct fart_radio_split_stats *st);

/* ------------------------------------------------------------------ */
/*
 * ALSA backend: full duplex, for a short T/R turnaround. Needs libasound
 * (FART_HAVE_ALSA). For every board where the I/Q transceiver is an ALSA
 * PCM device with capture and playback on one I2S interface and one
 * clock (LinHT: SX1255 on SAI; Raspberry Pi: SX1255 HAT). The board
 * specific part (T/R switch, PA, transceiver set-up) is behind `ctl`.
 *
 * The backend owns the two PCM devices. No other program may use them
 * (on LinHT: stop the stock linht-zmq-proxy).
 * Both streams run all the time, except during an RX sleep
 * (fart_radio_sleep(), both streams stopped):
 *
 *   RX   never stops. While the station transmits, the samples are
 *        replaced by zeros (blanked blocks). The sample clock of the
 *        station is the capture stream itself.
 *   TX   plays zeros when idle. One period is written for each period
 *        read, so the playback buffer always holds tx_buffer_us of
 *        samples, and a TX sample is on air a fixed time after it is
 *        written. There is no stop, no start and no PTT message.
 *
 * The RF path is switched through `ctl` shortly before the first sample
 * of a burst leaves the playback buffer, and back when the last sample
 * has left it. The backend knows these times from the buffer level.
 */
struct fart_radio_alsa_config {
    const char *rx_device;     /* NULL = "hw:SX1255,0"                  */
    const char *tx_device;     /* NULL = "hw:SX1255,1"                  */
    uint32_t radio_rate;       /* rate of the SX1255 stream, S/s        */
    uint32_t sample_rate;      /* rate of the station (PHY profile)     */
    uint32_t block_len;        /* samples per block, 0 = 64             */
    uint32_t tx_buffer_us;     /* samples kept in the playback buffer,
                                  0 = 1500; at least two periods. The
                                  period and the capture buffer are
                                  fixed by the build (alsa_sched.h)     */
    uint32_t tx_cushion_us;    /* RX block ready -> the TX samples of that
                                  block enter the playback buffer: the
                                  time the station has for one block,
                                  0 = 1000                              */
    uint32_t tx_key_lead_us;   /* transmit state this long before the
                                  first sample leaves the playback
                                  buffer, 0 = 800                       */
    uint32_t tx_tail_us;       /* last sample left the playback buffer ->
                                  receive state, 0 = 200                */
    uint32_t rx_guard_us;      /* RX samples blanked after the RF path is
                                  back in receive state, 0 = 300        */
    float    tx_level;         /* peak of |x| = 1.0 on the DAC, 0 < l <= 1;
                                  0 = 0.5                               */
    float    dc_corner_hz;     /* RX DC tracker, 0 = 10 Hz; < 0 = off   */
    bool     rx_conj, tx_conj; /* conjugate the RX or TX samples (I/Q
                                  sense)                                */
    bool     tx_inhibit;       /* never key                             */
    bool     rx_no_mute;       /* measurement only: the RX samples stay
                                  as they are while the station transmits,
                                  and no block is marked blanked        */
    uint32_t tx_max_ms;        /* longest keyed time, 0 = 1500          */
    uint32_t open_timeout_ms;  /* wait for the RX stream, 0 = 3000      */
    int      rt_prio;          /* SCHED_FIFO priority of the I/O thread,
                                  0 = normal scheduling                 */
    fart_radio_ctl_t *ctl;     /* RF path owner, NULL = none.
                                  fart_radio_close() closes it. If open
                                  fails, the backend does not close it:
                                  the caller does                       */
};

struct fart_radio_alsa_stats {
    uint64_t periods;              /* loops of the I/O thread            */
    uint64_t rx_samples;           /* at radio_rate                      */
    uint64_t blocks, blocks_blanked;
    uint64_t overruns;             /* RX blocks dropped: the station did
                                      not take them for the length of the
                                      ring. The whole backlog is dropped,
                                      the sample index stays continuous,
                                      an open burst is cut               */
    uint64_t xruns;                /* ALSA overrun or underrun; both
                                      streams start again                */
    uint64_t tx_bursts;
    uint64_t tx_samples;           /* burst samples played, radio_rate   */
    uint64_t tx_late;              /* periods inside a burst without
                                      samples: the station was late      */
    uint64_t tx_dropped;           /* TX blocks dropped (queue full or
                                      watchdog)                          */
    uint64_t tx_wd_trips;
    double   measured_rate;        /* radio rate against the system clock */
    double   dc_i, dc_q;
    bool     rt;                   /* the I/O thread runs with SCHED_FIFO */
    uint32_t period_frames, tx_buffer_frames;
    /* Last and worst values, microseconds; 0 = not measured yet. */
    uint32_t ctl_tx_us, ctl_tx_max_us;   /* set_tx(true) duration        */
    uint32_t ctl_rx_us, ctl_rx_max_us;   /* set_tx(false) duration       */
    uint32_t key_us, key_max_us;         /* planned key time -> RF path in
                                            transmit state               */
    uint32_t unkey_us, unkey_max_us;     /* planned unkey time -> RF path
                                            in receive state             */
    uint32_t blank_us, blank_max_us;     /* RX blanked for one burst,
                                            beyond the burst itself      */
    uint32_t station_us, station_max_us; /* RX block ready -> its TX block
                                            is back                      */
    uint32_t station_first_us, station_first_max_us;
                                         /* the same, for the first block
                                            of a burst: it holds the time
                                            to modulate the burst        */
    uint32_t tx_late_pos;                /* frames of the burst played
                                            before the last hole         */
    uint32_t loop_max_us;                /* worst time between two loops
                                            of the I/O thread            */
    uint32_t tx_fill_min, tx_fill_max;   /* playback buffer after a write
                                            during a burst, frames       */
    uint32_t rx_backlog_max;             /* capture frames waiting before
                                            a read                       */
    uint64_t stream_broken;              /* the RX DC went near full
                                            scale: the I2S frame of the
                                            stream is broken, recv gives
                                            EPROTO (call fart_radio_reopen) */
    uint32_t stream_retries;             /* fart_radio_reopen(): new
                                            set-ups of the transceiver
                                            because the first DC estimate
                                            of the stream was near full
                                            scale (I2S frame not lined up) */
};

/* Returns NULL on error (errno set; EBUSY when another program has the
 * PCM devices). */
fart_radio_t *fart_radio_alsa_open(
    const struct fart_radio_alsa_config *cfg);

/* r must come from fart_radio_alsa_open (else -1, errno EINVAL). */
int fart_radio_alsa_get_stats(fart_radio_t *r,
                                    struct fart_radio_alsa_stats *st);

#endif /* FART_RADIO_H */
