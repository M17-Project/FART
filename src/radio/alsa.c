/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * ALSA radio backend (fart/radio.h): full duplex I/Q streams of an I2S
 * transceiver, for a short T/R turnaround. Boards: the LinHT handheld and
 * the Raspberry Pi SX1255 HAT. Nothing here knows the board; the RF path
 * belongs to the control plane (fart_radio_ctl).
 *
 * The transceiver (SX1255) sends and takes I/Q samples on one I2S
 * interface, with one clock for both directions. This backend keeps the capture stream and the
 * playback stream running all the time. A turnaround is then only the
 * switch of the RF path; no stream stops or starts, and no sample is
 * lost.
 *
 * Three threads:
 *
 *   I/O thread (SCHED_FIFO when rt_prio is set). One loop per period:
 *       read one period          -> stage cond of the front end
 *                                   (fart/fe.h): mute or remove DC,
 *                                   decimate, blocks to the station
 *       write one period         <- TX queue, or zeros
 *     One period out for each period in: the playback buffer always
 *     holds the same number of samples (tx_buffer), so the delay from
 *     the write to the antenna is constant.
 *   Request thread of the keyer (keying.h). Calls set_tx() of the RF
 *     path owner, so a slow answer never stops the sample loop.
 *   Station thread (the caller). Takes the RX blocks from a ring and
 *     puts the TX samples of each block into the TX queue.
 *
 * Transmit sequence:
 *
 *   first active TX block   the station thread queues zeros, then the
 *                           samples. The zeros fill the time to
 *                           tx_cushion after the RX block was ready, so
 *                           each later block may come that late. The
 *                           end of a previous burst that is still in
 *                           the queue is part of that time.
 *   next loop               the I/O thread sees samples in the queue and
 *                           writes them. It knows the playback buffer
 *                           level, so it knows when the first sample
 *                           leaves the buffer: set_tx(true) is requested
 *                           for tx_key_lead before that time, and RX is
 *                           muted from there. The transmitter is not
 *                           keyed earlier, because a keyed SX1255
 *                           without samples sends its carrier leakage.
 *   first idle TX block     the burst is complete
 *   queue empty             set_tx(false) is requested for the time the
 *                           last sample leaves the buffer + tx_tail
 *   set_tx(false) done      + rx_guard: RX samples are real again
 *
 * A burst that starts before set_tx(false) joins the running
 * transmission. The backend un-keys on its own when the transmitter is
 * keyed longer than tx_max_ms, on a control error and in close(). These
 * rules are those of the keyer (keying.h), which this backend feeds with
 * the times from its playback buffer.
 *
 * RX sleep (fart_radio_sleep()): the I/O thread stops both streams and
 * waits on a condition variable, without a timer, until the station
 * wakes it. It then starts both streams as at the open: the first DC
 * estimate again, the sample index from 0.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <alsa/asoundlib.h>

#include "fart/fe.h"

#include "alsa_sched.h"
#include "keying.h"
#include "radio_internal.h"

#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "the sample format code assumes a little-endian host"
#endif

#define LA_RING_BLOCKS  1024u   /* RX ring, blocks                        */
#define LA_AHEAD_BLOCKS 16u     /* blocks of a burst that send_burst queues
                                   in one piece                           */
#define LA_REOPEN_TRIES 3u      /* new set-ups of a broken stream          */

struct la_radio {
    struct fart_radio base;
    struct fart_radio_alsa_config cfg;
    struct fart_radio_info info;
    unsigned D;                 /* radio_rate / sample_rate               */
    uint32_t L;                 /* block_len                              */
    uint32_t P;                 /* period, frames                         */
    uint32_t fill;              /* playback buffer level, frames          */
    uint32_t cushion_now;       /* zeros in front of the current burst
                                   (under mu)                             */
    uint32_t cushion_io;        /* I/O thread: its copy                   */

    snd_pcm_t *rx, *tx;
    int evfd;                   /* blocks ready, semaphore                */
    atomic_bool measure;        /* fart_radio_set_measure                 */
    pthread_t th;
    bool th_started;
    struct fart_keyer key;      /* T/R keying, its request thread         */
    bool keep_ctl;              /* open failed: do not close cfg.ctl      */

    pthread_mutex_t mu;
    pthread_cond_t io_cv;       /* RX sleep: request and answer           */
    /* --- under mu --- */
    fart_cf32_t *ring;          /* LA_RING_BLOCKS x L                     */
    bool *ring_blank;
    bool *ring_keyed;           /* measurement mode: the station was
                                   keyed (the block would be blanked)     */
    int64_t *ring_t;            /* time the block was ready               */
    unsigned ring_head, ring_count;
    int32_t *txq;               /* TX queue: frames of int32 I, Q         */
    size_t txq_cap, txq_head, txq_count;
    bool tx_open;               /* the station is inside a burst          */
    bool tx_drop;               /* watchdog: drop the rest of the burst   */
    bool stop;
    bool sleep_req;             /* the station wants the streams stopped  */
    bool asleep;                /* the I/O thread has stopped them        */
    bool consuming;             /* the station took its first block       */
    int dead_errno;             /* != 0: a thread gave up                 */
    struct fart_radio_alsa_stats st;
    /* --- station thread only --- */
    fart_cf32_t *cur;
    int64_t cur_t;
    uint64_t next_index;
    bool tx_pending;
    bool in_burst;
    bool sleeping;              /* fart_radio_sleep(r, true) was done     */
    uint64_t ahead_left;        /* samples of the burst that are already
                                   in the TX queue (send_burst)           */
    bool ahead_open;            /* send_burst: a burst in parts started
                                   and its last part is still to come     */
    uint64_t ahead_n;           /* send_burst: samples of it so far       */
    fart_fe_txcond_t *txc;      /* stage txcond of the front end:
                                   interpolation, level, int32 frames     */
    int32_t *txi;               /* frames of up to LA_AHEAD_BLOCKS blocks */

    /* --- I/O thread only --- */
    fart_fe_cond_t *cond;       /* DC removal, decimation, blocks; reads
                                   of its DC estimate from other threads
                                   are diagnostics                        */
    int32_t *rxbuf, *txbuf;     /* one period                             */
    int64_t rx_now;             /* time of the period in rx_period()      */
    bool rx_keyed;              /* the period of rx_period() is keyed in
                                   measurement mode                       */
    int64_t period_us;
    uint64_t burst_frames;      /* burst samples written since the key    */
    int64_t rate_t0;
    uint64_t rate_n0;
    int64_t last_loop_us;
};

static int64_t now_us(void)
{
    return fart_keyer_now_us();
}

static void set_max(uint32_t *last, uint32_t *max, int64_t v)
{
    uint32_t u = v < 0 ? 0 : v > UINT32_MAX ? UINT32_MAX : (uint32_t)v;

    *last = u;
    if (u > *max)
        *max = u;
}

static void die(struct la_radio *z, int err)
{
    uint64_t one = 1;

    pthread_mutex_lock(&z->mu);
    if (!z->dead_errno)
        z->dead_errno = err;
    pthread_mutex_unlock(&z->mu);
    /* Wake the station thread. */
    if (write(z->evfd, &one, sizeof(one)) < 0) {
    }
}

/* The keyer: set_tx() failed. */
static void key_fail(void *user, int err)
{
    die(user, err);
}

/* -------------------------------------------------- blocks to station */

static void emit_block(struct la_radio *z, const fart_cf32_t *iq, bool blank,
                       bool keyed, int64_t now)
{
    uint64_t one = 1;
    bool ok = false;

    pthread_mutex_lock(&z->mu);
    z->st.blocks++;
    if (blank)
        z->st.blocks_blanked++;
    if (!z->consuming && z->ring_count) {
        /* The station is not in its loop yet: keep only the newest
         * block, so the sample clock starts when the station starts. */
        if (blank)
            memset(z->ring + (size_t)z->ring_head * z->L, 0,
                   z->L * sizeof(fart_cf32_t));
        else
            memcpy(z->ring + (size_t)z->ring_head * z->L, iq,
                   z->L * sizeof(fart_cf32_t));
        z->ring_blank[z->ring_head] = blank;
        z->ring_keyed[z->ring_head] = keyed;
        z->ring_t[z->ring_head] = now;
    } else {
        unsigned slot;

        if (z->ring_count == LA_RING_BLOCKS) {
            /* The station did not take a block for the length of the
             * ring. Drop the whole backlog, so it works on fresh samples
             * again instead of staying that far behind. Its sample index
             * stays continuous: its clock loses the dropped time once,
             * as if the process had been stopped. The event fd keeps
             * one count for each dropped block; la_recv() skips them. */
            z->st.overruns += z->ring_count;
            z->ring_count = 0;
            if (z->tx_open) {
                /* The station is inside a burst that it feeds block by
                 * block and is not there to feed it: un-key after the
                 * samples that are already in the playback buffer
                 * (txq_pop()), and drop the rest of the burst, as the
                 * time limit does. A burst that is complete in the
                 * queue goes out without the station. */
                z->txq_count = 0;
                z->tx_drop = true;
            }
        }
        slot = (z->ring_head + z->ring_count) % LA_RING_BLOCKS;

        if (blank)
            memset(z->ring + (size_t)slot * z->L, 0,
                   z->L * sizeof(fart_cf32_t));
        else
            memcpy(z->ring + (size_t)slot * z->L, iq,
                   z->L * sizeof(fart_cf32_t));
        z->ring_blank[slot] = blank;
        z->ring_keyed[slot] = keyed;
        z->ring_t[slot] = now;
        z->ring_count++;
        ok = true;
    }
    pthread_mutex_unlock(&z->mu);
    if (ok && write(z->evfd, &one, sizeof(one)) < 0) {
        /* cannot happen with a 64-bit counter */
    }
}

/* ------------------------------------------------------------ RX path */

/* A block of the stage cond. A block with muted samples is a blanked
 * block: a block that is partly zeros would pull down the noise floor
 * estimate of the station. */
static void rx_block(void *user, const fart_cf32_t *iq, bool blank)
{
    struct la_radio *z = user;

    emit_block(z, iq, blank, z->rx_keyed, z->rx_now);
}

/* One period of capture samples; NULL = lost samples (zeros). */
static void rx_period(struct la_radio *z, const int32_t *iq, int64_t now)
{
    const bool measure = atomic_load(&z->measure);
    const bool keyed = fart_keyer_muted(&z->key);
    const bool mute = (keyed && !z->cfg.rx_no_mute && !measure) || !iq;

    z->rx_now = now;
    z->rx_keyed = keyed && measure;
    if (fart_fe_cond_period(z->cond, iq, z->P, mute, !measure, rx_block, z)) {
        /* The DC of the receiver follows a stream whose I2S frame does
         * not line up any more (after the restart of an xrun, or of a
         * reopen): I or Q near full scale. The samples are not valid:
         * the station gets EPROTO and sets the transceiver up again
         * (fart_radio_reopen()). */
        pthread_mutex_lock(&z->mu);
        z->st.stream_broken++;
        pthread_mutex_unlock(&z->mu);
        die(z, EPROTO);
    }
}

/* ------------------------------------------------------------ TX path */

/* Take up to P frames from the TX queue into txbuf, zeros behind them.
 * Returns the number of frames taken; *open: the burst is not complete. */
static size_t txq_pop(struct la_radio *z, bool *open)
{
    size_t n, first;

    pthread_mutex_lock(&z->mu);
    n = z->txq_count < z->P ? z->txq_count : z->P;
    first = z->txq_cap - z->txq_head;
    if (first > n)
        first = n;
    memcpy(z->txbuf, z->txq + 2 * z->txq_head, first * 2 * sizeof(int32_t));
    memcpy(z->txbuf + 2 * first, z->txq, (n - first) * 2 * sizeof(int32_t));
    z->txq_head = (z->txq_head + n) % z->txq_cap;
    z->txq_count -= n;
    /* a cut burst (time limit, RX overrun) is complete */
    *open = z->tx_open && !z->tx_drop;
    z->cushion_io = z->cushion_now;
    pthread_mutex_unlock(&z->mu);
    memset(z->txbuf + 2 * n, 0, (z->P - n) * 2 * sizeof(int32_t));
    return n;
}

/* Station thread: append frames to the TX queue (iq NULL = zeros), with
 * mu held. */
static void txq_push_locked(struct la_radio *z, const int32_t *iq, size_t n,
                            bool open)
{
    if (z->tx_drop) {
        /* The burst was cut (time limit, RX overrun) while this thread
         * still made it: its rest must not key the transmitter again.
         * The first idle block of la_send() ends the cut. */
    } else if (z->txq_count + n > z->txq_cap) {
        z->st.tx_dropped++;
    } else {
        size_t tail = (z->txq_head + z->txq_count) % z->txq_cap;
        size_t first = z->txq_cap - tail;

        if (first > n)
            first = n;
        if (iq) {
            memcpy(z->txq + 2 * tail, iq, first * 2 * sizeof(int32_t));
            memcpy(z->txq, iq + 2 * first,
                   (n - first) * 2 * sizeof(int32_t));
        } else {
            memset(z->txq + 2 * tail, 0, first * 2 * sizeof(int32_t));
            memset(z->txq, 0, (n - first) * 2 * sizeof(int32_t));
        }
        z->txq_count += n;
    }
    z->tx_open = open;
}

/* Station thread: append frames to the TX queue. */
static void txq_push(struct la_radio *z, const int32_t *iq, size_t n,
                     bool open)
{
    pthread_mutex_lock(&z->mu);
    txq_push_locked(z, iq, n, open);
    pthread_mutex_unlock(&z->mu);
}

/* Station thread: float samples at the station rate to int32 frames at
 * the radio rate (stage txcond). Returns the number of frames in txi. */
static size_t tx_convert(struct la_radio *z, const fart_cf32_t *x, uint32_t n)
{
    return fart_fe_txcond_run(z->txc, x, n, z->txi);
}

/* I/O thread: the TX side of one loop. Fills txbuf. `queued` is the
 * playback buffer level before this period is written: the first frame
 * of this period leaves the buffer queued / radio_rate from now. Only a
 * burst needs it, so it is read only while a burst is in the queue or on
 * air: each read is an ioctl that walks the DMA descriptors of the
 * stream. Returns the level, or -1 when it was not read. */
static long tx_period(struct la_radio *z, int64_t now)
{
    const int64_t rate = z->cfg.radio_rate;
    bool open;
    size_t n = txq_pop(z, &open);
    long queued = -1;
    int ev;

    if (n || fart_keyer_state(&z->key) != FART_KEYER_IDLE) {
        snd_pcm_sframes_t d;

        queued = snd_pcm_delay(z->tx, &d) < 0 ? 0 : (long)d;
    }

    if (n) {
        if (fart_keyer_state(&z->key) == FART_KEYER_IDLE) {
            z->burst_frames = 0;
            pthread_mutex_lock(&z->mu);
            z->st.tx_bursts++;
            pthread_mutex_unlock(&z->mu);
        }
        /* A burst starts, or goes on, or joins the one in its tail. Its
         * first sample comes after the cushion. */
        fart_keyer_key(&z->key, now,
                       now + ((int64_t)queued + z->cushion_io) * 1000000 /
                             rate);
        z->burst_frames += n;
    }
    if (fart_keyer_state(&z->key) == FART_KEYER_ON && n < z->P) {
        if (open && z->burst_frames <= z->cushion_io) {
            /* The short period is still within the transmit cushion. */
        } else if (open) {
            /* The station supplied the next samples too late, which
             * leaves a gap in the burst. */
            pthread_mutex_lock(&z->mu);
            z->st.tx_late_pos = (uint32_t)z->burst_frames;
            z->st.tx_late++;
            pthread_mutex_unlock(&z->mu);
        } else {
            /* The last samples are in this period. */
            fart_keyer_unkey(&z->key, now,
                             now + ((int64_t)queued + (int64_t)n) * 1000000 /
                                   rate);
        }
    }
    ev = fart_keyer_poll(&z->key, now, z->period_us,
                         (int64_t)(z->burst_frames * 1000000 /
                                   z->cfg.radio_rate));
    if (ev == FART_KEYER_DONE) {
        pthread_mutex_lock(&z->mu);
        z->st.tx_samples += z->burst_frames;
        pthread_mutex_unlock(&z->mu);
    } else if (ev == FART_KEYER_LIMIT) {
        /* Keyed for too long: drop the rest of the burst. */
        pthread_mutex_lock(&z->mu);
        z->st.tx_wd_trips++;
        z->txq_count = 0;
        z->tx_drop = z->tx_open;
        pthread_mutex_unlock(&z->mu);
        memset(z->txbuf, 0, z->P * 2 * sizeof(int32_t));
    }
    return queued;
}

/* -------------------------------------------------------------- ALSA */

static int pcm_setup(snd_pcm_t *pcm, uint32_t rate, uint32_t period,
                     uint32_t periods)
{
    snd_pcm_hw_params_t *hw;
    snd_pcm_sw_params_t *sw;
    snd_pcm_uframes_t per = period, buf = (snd_pcm_uframes_t)period * periods;
    unsigned r = rate;
    int rc;

    snd_pcm_hw_params_alloca(&hw);
    snd_pcm_sw_params_alloca(&sw);
    if ((rc = snd_pcm_hw_params_any(pcm, hw)) < 0 ||
        (rc = snd_pcm_hw_params_set_access(pcm, hw,
                                    SND_PCM_ACCESS_RW_INTERLEAVED)) < 0 ||
        (rc = snd_pcm_hw_params_set_format(pcm, hw,
                                           SND_PCM_FORMAT_S32_LE)) < 0 ||
        (rc = snd_pcm_hw_params_set_channels(pcm, hw, 2)) < 0)
        return rc;
    /* The transceiver can be the clock master of the I2S interface: then
     * the real rate is its rate, and the driver may not know that rate.
     * Any value the driver accepts is good. */
    snd_pcm_hw_params_set_rate_near(pcm, hw, &r, NULL);
    if ((rc = snd_pcm_hw_params_set_period_size_near(pcm, hw, &per,
                                                     NULL)) < 0 ||
        (rc = snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &buf)) < 0 ||
        (rc = snd_pcm_hw_params(pcm, hw)) < 0)
        return rc;
    if (per != period || buf < 4u * period)
        return -EINVAL;
    /* The streams start and stop by explicit calls only. */
    if ((rc = snd_pcm_sw_params_current(pcm, sw)) < 0 ||
        (rc = snd_pcm_sw_params_set_start_threshold(pcm, sw,
                                                    INT_MAX)) < 0 ||
        (rc = snd_pcm_sw_params_set_avail_min(pcm, sw, period)) < 0 ||
        (rc = snd_pcm_sw_params(pcm, sw)) < 0)
        return rc;
    return 0;
}

/* Start both streams, with `fill` frames of zeros in the playback
 * buffer. Also the recovery after an overrun or underrun. */
static int streams_start(struct la_radio *z)
{
    int rc;

    snd_pcm_drop(z->rx);
    snd_pcm_drop(z->tx);
    if ((rc = snd_pcm_prepare(z->tx)) < 0 ||
        (rc = snd_pcm_prepare(z->rx)) < 0)
        return rc;
    memset(z->txbuf, 0, z->P * 2 * sizeof(int32_t));
    for (uint32_t done = 0; done < z->fill; ) {
        uint32_t n = z->fill - done < z->P ? z->fill - done : z->P;
        snd_pcm_sframes_t w = snd_pcm_writei(z->tx, z->txbuf, n);

        if (w < 0)
            return (int)w;
        done += (uint32_t)w;
    }
    if ((rc = snd_pcm_start(z->rx)) < 0 || (rc = snd_pcm_start(z->tx)) < 0)
        return rc;
    return 0;
}

/* ---------------------------------------------------------- I/O thread */

/*
 * RX sleep: both streams stop, and the thread waits without a timer until
 * the station wants samples again or the radio closes. Then the state of
 * a new stream, as after the open (the first DC estimate, no burst, no
 * muted samples), and both streams start. 0, or -1 when they do not.
 */
static int io_sleep(struct la_radio *z)
{
    bool stop;

    snd_pcm_drop(z->rx);
    snd_pcm_drop(z->tx);
    pthread_mutex_lock(&z->mu);
    z->asleep = true;
    pthread_cond_broadcast(&z->io_cv);
    while (z->sleep_req && !z->stop)
        pthread_cond_wait(&z->io_cv, &z->mu);
    z->asleep = false;
    stop = z->stop;
    pthread_mutex_unlock(&z->mu);
    if (stop)
        return 0;
    fart_fe_cond_restart(z->cond);
    fart_keyer_restart(&z->key);
    z->burst_frames = 0;
    z->rate_t0 = 0;
    z->last_loop_us = 0;
    return streams_start(z) < 0 ? -1 : 0;
}

static void *io_thread(void *arg)
{
    struct la_radio *z = arg;
    uint64_t rx_total = 0;
    int64_t t_xrun = 0;

    if (z->cfg.rt_prio > 0) {
        struct sched_param sp = { .sched_priority = z->cfg.rt_prio };
        bool ok = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) == 0;

        pthread_mutex_lock(&z->mu);
        z->st.rt = ok;
        pthread_mutex_unlock(&z->mu);
    }

    /* The streams start here, so the loop takes over at once. */
    if (streams_start(z) < 0) {
        die(z, EIO);
        return NULL;
    }

    for (;;) {
        snd_pcm_sframes_t n, avail;
        long delay = -1;
        bool stop, sleep, xrun = false;
        int64_t now;

        pthread_mutex_lock(&z->mu);
        stop = z->stop;
        sleep = z->sleep_req;
        pthread_mutex_unlock(&z->mu);
        if (stop)
            break;
        if (sleep) {
            if (io_sleep(z) != 0) {
                die(z, EIO);
                break;
            }
            t_xrun = 0;
            continue;
        }

        avail = snd_pcm_avail_update(z->rx);
        n = snd_pcm_readi(z->rx, z->rxbuf, z->P);
        now = now_us();
        if (n != (snd_pcm_sframes_t)z->P)
            xrun = true;

        if (!xrun) {
            rx_period(z, z->rxbuf, now);
            rx_total += z->P;
            delay = tx_period(z, now);
            n = snd_pcm_writei(z->tx, z->txbuf, z->P);
            if (n != (snd_pcm_sframes_t)z->P)
                xrun = true;
        }

        if (xrun) {
            /* Samples were lost. Start both streams again and give the
             * station zeros for the lost time, so its sample clock stays
             * near real time. A burst in progress is cut. */
            int64_t t0 = t_xrun ? t_xrun : z->last_loop_us ? z->last_loop_us
                                                           : now;
            int64_t lost;

            if (streams_start(z) < 0) {
                die(z, EIO);
                break;
            }
            now = now_us();
            lost = (now - t0) * (int64_t)z->cfg.radio_rate / 1000000;
            for (int64_t i = 0; i < lost / (int64_t)z->P; i++)
                rx_period(z, NULL, now);
            pthread_mutex_lock(&z->mu);
            z->st.xruns++;
            pthread_mutex_unlock(&z->mu);
            z->rate_t0 = 0;
            z->last_loop_us = now;
            t_xrun = now;
            continue;
        }
        t_xrun = 0;

        pthread_mutex_lock(&z->mu);
        z->st.periods++;
        z->st.rx_samples = rx_total;
        if (z->last_loop_us && z->st.blocks) {
            uint32_t d = (uint32_t)(now - z->last_loop_us);

            if (d > z->st.loop_max_us)
                z->st.loop_max_us = d;
            if (delay >= 0) {
                uint32_t f = (uint32_t)delay + z->P;

                if (f > z->st.tx_fill_max)
                    z->st.tx_fill_max = f;
                if (!z->st.tx_fill_min || f < z->st.tx_fill_min)
                    z->st.tx_fill_min = f;
            }
            if (avail > 0 && (uint32_t)avail > z->st.rx_backlog_max)
                z->st.rx_backlog_max = (uint32_t)avail;
        }
        /* Rate of the stream against the system clock. */
        if (z->rate_t0 == 0) {
            z->rate_t0 = now;
            z->rate_n0 = rx_total;
        } else if (now - z->rate_t0 > 2000000) {
            z->st.measured_rate = (double)(rx_total - z->rate_n0) * 1e6 /
                                  (double)(now - z->rate_t0);
        }
        pthread_mutex_unlock(&z->mu);
        z->last_loop_us = now;
    }

    /* Leave in receive state. */
    fart_keyer_release(&z->key);
    return NULL;
}

/* ------------------------------------------------------------ the API */

static int la_get_info(fart_radio_t *r, struct fart_radio_info *info)
{
    *info = ((struct la_radio *)r)->info;
    return 0;
}

static int la_fd(fart_radio_t *r)
{
    return ((struct la_radio *)r)->evfd;
}

static int la_recv(fart_radio_t *r, struct fart_radio_block *blk)
{
    struct la_radio *z = (struct la_radio *)r;
    uint64_t v;
    int err = 0;

    if (z->sleeping) {
        errno = EAGAIN;
        return -1;
    }
    if (z->tx_pending) {
        errno = EINPROGRESS;
        return -1;
    }
    /* The first read waits for a block, as always. A count without a
     * block is one of a block that emit_block() dropped: the next counts
     * are read only while there are some, so that recv never waits on
     * them (the I/O thread may deliver nothing more). When only such
     * counts were left: EAGAIN, the station polls again. */
    for (bool first = true;;) {
        if (!first) {
            struct pollfd pfd = { .fd = z->evfd, .events = POLLIN };
            int rc = poll(&pfd, 1, 0);

            if (rc < 0 && errno == EINTR)
                continue;
            if (rc != 1) {
                errno = EAGAIN;
                return -1;
            }
        }
        if (read(z->evfd, &v, sizeof(v)) != sizeof(v)) {
            if (errno != EINTR)
                return -1;
            continue;
        }
        first = false;
        pthread_mutex_lock(&z->mu);
        if (z->ring_count || z->dead_errno)
            break;
        pthread_mutex_unlock(&z->mu);
    }
    z->consuming = true;
    if (z->ring_count) {
        memcpy(z->cur, z->ring + (size_t)z->ring_head * z->L,
               z->L * sizeof(fart_cf32_t));
        blk->blanked = z->ring_blank[z->ring_head];
        blk->keyed = z->ring_keyed[z->ring_head];
        z->cur_t = z->ring_t[z->ring_head];
        z->ring_head = (z->ring_head + 1) % LA_RING_BLOCKS;
        z->ring_count--;
    } else {
        err = z->dead_errno;
    }
    pthread_mutex_unlock(&z->mu);
    if (err) {
        /* Keep the handle readable: the error is permanent. */
        v = 1;
        if (write(z->evfd, &v, sizeof(v)) < 0) {
        }
        errno = err;
        return -1;
    }
    blk->sample_index = z->next_index;
    blk->iq = z->cur;
    z->next_index += z->L;
    z->tx_pending = true;
    return 0;
}

/* Station thread: the zeros in front of a burst. The samples of a block
 * enter the playback buffer tx_cushion after its RX block was ready, so
 * the delay of a burst is constant, and the station may take the whole
 * tx_cushion for each later block. Frames that are still in the TX queue
 * (the end of the previous burst) count as part of the cushion
 * (alsa_sched.h). Returns the time by which the first sample leaves
 * later than that, microseconds. */
static int64_t burst_begin(struct la_radio *z)
{
    int64_t late = now_us() - z->cur_t, delay_us;
    uint32_t c;

    z->in_burst = true;
    pthread_mutex_lock(&z->mu);
    set_max(&z->st.station_first_us, &z->st.station_first_max_us, late);
    /* The queue level and the zeros under one lock: the I/O thread must
     * not take frames in between. */
    c = la_burst_cushion(z->cfg.tx_cushion_us, late, z->txq_count,
                         z->cfg.radio_rate, &delay_us);
    z->cushion_now = c;
    txq_push_locked(z, NULL, c, true);
    pthread_mutex_unlock(&z->mu);
    return delay_us;
}

/* Station thread: the tail of the interpolation filter ends a burst. */
static void burst_end(struct la_radio *z)
{
    txq_push(z, z->txi, fart_fe_txcond_end(z->txc, z->txi), false);
}

static int la_send(fart_radio_t *r, bool tx_active, const fart_cf32_t *iq)
{
    struct la_radio *z = (struct la_radio *)r;
    bool drop;
    int err;

    if (!z->tx_pending) {
        errno = EALREADY;
        return -1;
    }
    pthread_mutex_lock(&z->mu);
    err = z->dead_errno;
    drop = z->tx_drop;
    if (drop && !tx_active) {
        z->tx_drop = false;     /* the cut burst is over */
        z->tx_open = false;
    }
    if (drop && tx_active)
        z->st.tx_dropped++;
    set_max(&z->st.station_us, &z->st.station_max_us, now_us() - z->cur_t);
    pthread_mutex_unlock(&z->mu);
    if (err) {
        errno = err;
        return -1;
    }
    z->tx_pending = false;
    if (z->cfg.tx_inhibit || drop) {
        z->in_burst = false;
        z->ahead_left = 0;
        return 0;
    }
    if (tx_active) {
        if (z->ahead_left) {
            /* These samples are in the TX queue already. */
            z->ahead_left -= z->ahead_left < z->L ? z->ahead_left : z->L;
            if (!z->ahead_left)
                z->in_burst = false;
            return 0;
        }
        if (!z->in_burst) {
            fart_fe_txcond_start(z->txc);
            burst_begin(z);
        }
        txq_push(z, z->txi, tx_convert(z, iq, z->L), true);
    } else if (z->ahead_left) {
        /* The station stopped a queued burst: drop what is left. */
        pthread_mutex_lock(&z->mu);
        z->txq_count = 0;
        z->tx_open = false;
        z->st.tx_dropped++;
        pthread_mutex_unlock(&z->mu);
        z->ahead_left = 0;
        z->in_burst = false;
    } else if (z->in_burst) {
        z->in_burst = false;
        burst_end(z);
    }
    return 0;
}

static int la_send_burst(fart_radio_t *r, fart_sample_t start,
                         const fart_cf32_t *iq, size_t n, bool first,
                         bool last)
{
    struct la_radio *z = (struct la_radio *)r;
    int64_t late_us = 0;
    size_t done = 0;

    /* the TX block of the block just received leaves at its end: the
     * playback buffer gives the time, the index must be this one */
    if (first && start != z->next_index) {
        errno = EINVAL;
        return -1;
    }
    if (first) {
        bool drop;

        z->ahead_open = false;
        pthread_mutex_lock(&z->mu);
        drop = z->tx_drop || z->dead_errno;
        pthread_mutex_unlock(&z->mu);
        if (!z->tx_pending || z->in_burst || z->cfg.tx_inhibit || drop)
            return 0;           /* this burst goes block by block */
        /*
         * The first LA_AHEAD_BLOCKS blocks are converted before the burst
         * starts and go to the queue in one piece, right behind the
         * cushion. A short burst (ACK, CTS, HELLO) is then complete in
         * the queue, and a long one has that much in store while this
         * thread converts the rest: the thread has no real-time
         * priority, and when it had to wait between the first and the
         * second block, the burst went out with a hole of up to 1.6 ms
         * after its first block (seen on about 1 % of the ACK bursts on
         * the LinHT).
         */
        size_t n0 = n < (size_t)LA_AHEAD_BLOCKS * z->L
                  ? n : (size_t)LA_AHEAD_BLOCKS * z->L;
        size_t frames;

        fart_fe_txcond_start(z->txc);
        frames = tx_convert(z, iq, (uint32_t)n0);
        late_us = burst_begin(z);
        txq_push(z, z->txi, frames, true);
        done = n0;
        z->ahead_n = 0;
        z->ahead_open = true;
    } else if (!z->ahead_open) {
        return 0;               /* the first part went block by block */
    }
    /* The rest of this part, after the start of the burst (a part of a
     * burst in parts follows each time the station has made it). */
    for (; done < n; done += z->L) {
        uint32_t m = n - done < z->L ? (uint32_t)(n - done) : z->L;

        txq_push(z, z->txi, tx_convert(z, iq + done, m), true);
    }
    z->ahead_n += n;
    if (last) {
        burst_end(z);
        z->ahead_left = (z->ahead_n + z->L - 1) / z->L * z->L;
        z->ahead_open = false;
    }
    if (!first)
        return 0;
    /* The station took longer than the cushion to make the burst (a long
     * frame needs several milliseconds), or the previous burst still
     * fills the queue: tell it, so that its timers count from the real
     * end of the burst. */
    return (int)((late_us * (int64_t)z->cfg.sample_rate + 999999) / 1000000);
}
static int la_set_measure(fart_radio_t *r, bool on)
{
    atomic_store(&((struct la_radio *)r)->measure, on);
    return 0;
}

/* The keyer asks the helper for the observation of the next burst. */
static int la_observe(fart_radio_t *r, const struct fart_radio_obs *o)
{
    return fart_keyer_observe(&((struct la_radio *)r)->key, o);
}

static int la_obs_take(fart_radio_t *r, char *reply, size_t cap,
                       struct fart_fe_obs_rec *fe)
{
    (void)fe;
    return fart_keyer_obs_take(&((struct la_radio *)r)->key, reply, cap);
}

static void la_obs_cancel(fart_radio_t *r)
{
    fart_keyer_obs_cancel(&((struct la_radio *)r)->key);
}

/* Wait until the event fd is readable: the first block of a stream.
 * 0, or an errno value. */
static int wait_first_block(struct la_radio *z)
{
    struct pollfd pfd = { .fd = z->evfd, .events = POLLIN };
    int rc, err;

    for (;;) {
        rc = poll(&pfd, 1, (int)z->cfg.open_timeout_ms);
        if (rc < 0 && errno == EINTR)
            continue;
        if (rc <= 0)
            return rc == 0 ? ETIMEDOUT : errno;
        break;
    }
    pthread_mutex_lock(&z->mu);
    err = z->dead_errno;
    pthread_mutex_unlock(&z->mu);
    return err;
}

static int la_sleep(fart_radio_t *r, bool sleep)
{
    struct la_radio *z = (struct la_radio *)r;
    struct pollfd pfd = { .fd = z->evfd, .events = POLLIN };
    uint64_t v;
    int err = 0;

    if (sleep == z->sleeping)
        return 0;
    if (sleep) {
        if (z->tx_pending || z->in_burst || z->ahead_left) {
            errno = EINPROGRESS;
            return -1;
        }
        pthread_mutex_lock(&z->mu);
        if (z->dead_errno) {
            err = z->dead_errno;
        } else if (z->txq_count || z->tx_open ||
                   fart_keyer_rf_busy(&z->key)) {
            err = EINPROGRESS;
        } else {
            z->sleep_req = true;
            pthread_cond_broadcast(&z->io_cv);
            while (!z->asleep && !z->dead_errno)
                pthread_cond_wait(&z->io_cv, &z->mu);
            err = z->dead_errno;
            /* the blocks before the stop are of no use any more */
            z->ring_count = 0;
            z->consuming = false;
        }
        pthread_mutex_unlock(&z->mu);
        if (err) {
            errno = err;
            return -1;
        }
        while (poll(&pfd, 1, 0) == 1 &&
               read(z->evfd, &v, sizeof(v)) == sizeof(v))
            ;
        z->sleeping = true;
        return 0;
    }
    /* the station side of a new stream */
    z->next_index = 0;
    z->tx_pending = false;
    z->in_burst = false;
    z->ahead_left = 0;
    z->ahead_open = false;
    fart_fe_txcond_start(z->txc);
    pthread_mutex_lock(&z->mu);
    z->sleep_req = false;
    pthread_cond_broadcast(&z->io_cv);
    pthread_mutex_unlock(&z->mu);
    z->sleeping = false;
    err = wait_first_block(z);
    if (err) {
        errno = err;
        return -1;
    }
    return 0;
}

static void la_close(fart_radio_t *r)
{
    struct la_radio *z = (struct la_radio *)r;

    if (z->th_started) {
        pthread_mutex_lock(&z->mu);
        z->stop = true;
        pthread_cond_broadcast(&z->io_cv);
        pthread_mutex_unlock(&z->mu);
        pthread_join(z->th, NULL);   /* the thread asks for receive state */
    }
    fart_keyer_stop(&z->key);
    if (z->cfg.ctl && !z->keep_ctl)
        z->cfg.ctl->ops->close(z->cfg.ctl);
    if (z->rx)
        snd_pcm_close(z->rx);
    if (z->tx)
        snd_pcm_close(z->tx);
    free(z->cond);
    free(z->txc);
    if (z->evfd >= 0)
        close(z->evfd);
    pthread_cond_destroy(&z->io_cv);
    pthread_mutex_destroy(&z->mu);
    free(z->ring);
    free(z->ring_blank);
    free(z->ring_keyed);
    free(z->ring_t);
    free(z->txq);
    free(z->cur);
    free(z->txi);
    free(z->rxbuf);
    free(z->txbuf);
    free((void *)z->cfg.rx_device);
    free((void *)z->cfg.tx_device);
    free(z);
}

/* The first DC estimate of a new stream is near full scale. */
static bool stream_bad(fart_radio_t *r)
{
    struct la_radio *z = (struct la_radio *)r;

    return fart_fe_cond_cal_bad(z->cond);
}

/*
 * A new stream: the I/O and control threads end (the control thread puts
 * the RF path in receive state), the PCM devices close, the hook changes
 * the transceiver, and a new backend opens the devices at the new rates
 * with the same control plane. On an error the old stream opens again.
 */
static int la_reopen(fart_radio_t **rp, const struct fart_radio_stream *s,
                     fart_radio_reopen_hook hook, void *user)
{
    struct la_radio *z = (struct la_radio *)*rp;
    struct fart_radio_alsa_config oc = z->cfg, nc;
    char rxd[128], txd[128];
    uint32_t cand[4], ncand = 0, old_rate = z->cfg.radio_rate;
    fart_radio_t *n;
    bool rate_set = false;
    int err;

    bool broken = fart_fe_cond_broken(z->cond);

    if (broken) {
        /* the stream is dead: what the station had queued is gone */
        z->tx_pending = false;
        z->in_burst = false;
        z->ahead_left = 0;
    }
    if (z->tx_pending || z->in_burst || z->ahead_left || z->sleeping) {
        errno = EINPROGRESS;
        return -1;
    }
    /* The transceiver rate: the one asked for, or the lowest multiple of
     * the station rate (by 1, 2, 4, 8) that the RF path owner takes. */
    if (s->radio_rate) {
        cand[ncand++] = s->radio_rate;
    } else if (hook) {
        for (uint32_t d = 1; d <= 8; d *= 2)
            cand[ncand++] = s->sample_rate * d;
    } else {
        cand[ncand++] = old_rate % s->sample_rate == 0 ? old_rate
                                                       : s->sample_rate;
    }
    for (uint32_t i = 0; i < ncand; i++)
        if (cand[i] % s->sample_rate != 0 || cand[i] / s->sample_rate > 8) {
            errno = EINVAL;
            return -1;
        }
    snprintf(rxd, sizeof(rxd), "%s", z->cfg.rx_device);
    snprintf(txd, sizeof(txd), "%s", z->cfg.tx_device);
    oc.rx_device = rxd;
    oc.tx_device = txd;
    /* Close the old ALSA backend but keep its radio control
     * connection open. */
    z->keep_ctl = true;
    la_close(*rp);
    *rp = NULL;
    err = EINVAL;
    nc = oc;
    for (uint32_t i = 0; i < ncand; i++) {
        /* a broken stream: the owner sets the transceiver up again,
         * also at the same rate */
        if (!hook || (cand[i] == old_rate && !broken)) {
            nc.radio_rate = cand[i];
            err = 0;
            break;
        }
        errno = 0;
        if (hook(user, cand[i]) == 0) {
            nc.radio_rate = cand[i];
            rate_set = true;
            err = 0;
            break;
        }
        err = errno ? errno : EIO;
        if (err != EINVAL)
            break;      /* the owner cannot change the rate at all */
    }
    if (!err) {
        nc.sample_rate = s->sample_rate;
        /* 0: the same time per block as before */
        nc.block_len = s->block_len ? s->block_len :
            (uint32_t)((uint64_t)oc.block_len * s->sample_rate /
                       oc.sample_rate);
        if (s->tx_buffer_us)
            nc.tx_buffer_us = s->tx_buffer_us;
        if (!nc.block_len ||
            (!s->block_len &&
             (uint64_t)oc.block_len * s->sample_rate % oc.sample_rate)) {
            err = EINVAL;
        } else {
            n = fart_radio_alsa_open(&nc);
            /* A stream whose first DC estimate is near full scale has no
             * valid samples: the I2S frame of the transceiver and of the
             * PCM device do not line up (seen on the LinHT after a rate
             * change: Q stuck at +1.0). The owner sets the transceiver up
             * again and the stream opens once more. */
            for (unsigned k = 0; n && stream_bad(n) && k < LA_REOPEN_TRIES;
                 k++) {
                struct la_radio *b = (struct la_radio *)n;

                b->keep_ctl = true;
                la_close(n);
                n = NULL;
                if (hook && hook(user, nc.radio_rate) != 0)
                    break;
                n = fart_radio_alsa_open(&nc);
                if (n)
                    ((struct la_radio *)n)->st.stream_retries = k + 1;
            }
            if (n && stream_bad(n)) {
                ((struct la_radio *)n)->keep_ctl = true;
                la_close(n);
                n = NULL;
                errno = EIO;
            }
            if (n) {
                *rp = n;
                return 0;
            }
            err = errno ? errno : EIO;
        }
    }
    /* Back to the old stream. */
    if (rate_set && hook(user, old_rate) != 0) {
        if (oc.ctl)
            oc.ctl->ops->close(oc.ctl);
        errno = err;
        return -1;
    }
    n = fart_radio_alsa_open(&oc);
    if (!n && oc.ctl)
        oc.ctl->ops->close(oc.ctl);
    *rp = n;
    errno = err;
    return -1;
}

static const struct fart_radio_ops la_ops = {
    .get_info = la_get_info,
    .fd = la_fd,
    .recv = la_recv,
    .send = la_send,
    .send_burst = la_send_burst,
    .close = la_close,
    .set_measure = la_set_measure,
    .observe = la_observe,
    .obs_take = la_obs_take,
    .obs_cancel = la_obs_cancel,
    .reopen = la_reopen,
    .sleep = la_sleep,
};

int fart_radio_alsa_get_stats(fart_radio_t *r,
                                    struct fart_radio_alsa_stats *st)
{
    struct la_radio *z = (struct la_radio *)r;

    if (!r || !st || r->ops != &la_ops) {
        errno = EINVAL;
        return -1;
    }
    pthread_mutex_lock(&z->mu);
    *st = z->st;
    pthread_mutex_unlock(&z->mu);
    {
        struct fart_keyer_stats ks;

        fart_keyer_get_stats(&z->key, &ks);
        st->ctl_tx_us = ks.ctl_tx_us;
        st->ctl_tx_max_us = ks.ctl_tx_max_us;
        st->ctl_rx_us = ks.ctl_rx_us;
        st->ctl_rx_max_us = ks.ctl_rx_max_us;
        st->key_us = ks.key_us;
        st->key_max_us = ks.key_max_us;
        st->unkey_us = ks.unkey_us;
        st->unkey_max_us = ks.unkey_max_us;
        st->blank_us = ks.blank_us;
        st->blank_max_us = ks.blank_max_us;
    }
    st->period_frames = z->P;
    st->tx_buffer_frames = z->fill;
    /* Racy read of two floats: diagnostics only. */
    {
        float di, dq;

        fart_fe_cond_dc(z->cond, &di, &dq);
        st->dc_i = di;
        st->dc_q = dq;
    }
    return 0;
}

fart_radio_t *fart_radio_alsa_open(
    const struct fart_radio_alsa_config *cfg)
{
    struct la_radio *z;
    pthread_mutexattr_t ma;
    pthread_condattr_t ca;
    struct fart_fe_cond_config cc;
    struct fart_fe_txcond_config tc;
    struct fart_keyer_config kc;
    size_t blk_frames, cond_size, txc_size;
    void *cond_mem, *txc_mem;
    int err, rc;

    if (!cfg || !cfg->sample_rate || !cfg->radio_rate ||
        cfg->radio_rate % cfg->sample_rate != 0 ||
        (cfg->radio_rate / cfg->sample_rate != 1 &&
         cfg->radio_rate / cfg->sample_rate != 2 &&
         cfg->radio_rate / cfg->sample_rate != 4 &&
         cfg->radio_rate / cfg->sample_rate != 8) ||
        cfg->tx_level < 0 || cfg->tx_level > 1.0f) {
        errno = EINVAL;
        return NULL;
    }
    z = calloc(1, sizeof(*z));
    if (!z) {
        errno = ENOMEM;
        return NULL;
    }
    z->base.ops = &la_ops;
    z->evfd = -1;
    /* The I/O thread has a real-time priority and shares this mutex with
     * the station thread: priority inheritance. */
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_setprotocol(&ma, PTHREAD_PRIO_INHERIT);
    pthread_mutex_init(&z->mu, &ma);
    pthread_mutexattr_destroy(&ma);
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&z->io_cv, &ca);
    pthread_condattr_destroy(&ca);
    z->cfg = *cfg;
    z->cfg.rx_device = strdup(cfg->rx_device ? cfg->rx_device : "hw:SX1255,0");
    z->cfg.tx_device = strdup(cfg->tx_device ? cfg->tx_device
                                             : "hw:SX1255,1");
    if (!z->cfg.block_len)
        z->cfg.block_len = 64;
    if (!z->cfg.tx_buffer_us)
        z->cfg.tx_buffer_us = 1500;
    if (!z->cfg.tx_cushion_us)
        z->cfg.tx_cushion_us = 1000;
    if (!z->cfg.tx_key_lead_us)
        z->cfg.tx_key_lead_us = 800;
    if (!z->cfg.tx_tail_us)
        z->cfg.tx_tail_us = 200;
    if (!z->cfg.rx_guard_us)
        z->cfg.rx_guard_us = 300;
    if (z->cfg.tx_level == 0)
        z->cfg.tx_level = 0.5f;
    if (z->cfg.dc_corner_hz == 0)
        z->cfg.dc_corner_hz = 10.0f;
    if (!z->cfg.tx_max_ms)
        z->cfg.tx_max_ms = 1500;
    if (!z->cfg.open_timeout_ms)
        z->cfg.open_timeout_ms = 3000;
    z->D = cfg->radio_rate / cfg->sample_rate;
    z->L = z->cfg.block_len;
    z->P = la_period_frames(cfg->radio_rate);
    z->fill = la_fill_frames(z->cfg.tx_buffer_us, cfg->radio_rate, z->P);
    z->period_us = (int64_t)z->P * 1000000 / cfg->radio_rate;
    z->info.sample_rate = cfg->sample_rate;
    z->info.block_len = z->L;
    z->info.radio_rate = cfg->radio_rate;
    la_tx_delay_us(z->cfg.tx_cushion_us, z->fill, z->P, cfg->radio_rate,
                   &z->info.tx_delay_min_us, &z->info.tx_delay_max_us);
    fart_fe_cond_stream(&cc, z->D, cfg->sample_rate, z->L,
                        z->cfg.dc_corner_hz, z->cfg.rx_conj);

    blk_frames = (size_t)z->L * z->D;
    if (blk_frames < 2u * FART_FE_STREAM_FIR_M * z->D)
        blk_frames = 2u * FART_FE_STREAM_FIR_M * z->D;
    z->txq_cap = (size_t)((uint64_t)(z->cfg.tx_max_ms + 500) *
                          cfg->radio_rate / 1000u) + 2u * blk_frames;
    z->ring = malloc(sizeof(fart_cf32_t) * LA_RING_BLOCKS * z->L);
    z->ring_blank = calloc(LA_RING_BLOCKS, sizeof(bool));
    z->ring_keyed = calloc(LA_RING_BLOCKS, sizeof(bool));
    z->ring_t = calloc(LA_RING_BLOCKS, sizeof(int64_t));
    z->txq = malloc(sizeof(int32_t) * 2 * z->txq_cap);
    z->cur = calloc(z->L, sizeof(fart_cf32_t));
    z->txi = malloc(sizeof(int32_t) * 2 * blk_frames * LA_AHEAD_BLOCKS);
    z->rxbuf = malloc(sizeof(int32_t) * 2 * z->P);
    z->txbuf = malloc(sizeof(int32_t) * 2 * z->P);
    cond_size = fart_fe_cond_mem_size(&cc);
    cond_mem = cond_size ? malloc(cond_size) : NULL;
    z->cond = cond_mem ? fart_fe_cond_init(cond_mem, cond_size, &cc) : NULL;
    if (!z->cond)
        free(cond_mem);
    fart_fe_txcond_stream(&tc, z->D,
                          (uint32_t)(blk_frames / z->D) * LA_AHEAD_BLOCKS,
                          z->cfg.tx_level, z->cfg.tx_conj);
    txc_size = fart_fe_txcond_mem_size(&tc);
    txc_mem = txc_size ? malloc(txc_size) : NULL;
    z->txc = txc_mem ? fart_fe_txcond_init(txc_mem, txc_size, &tc) : NULL;
    if (!z->txc)
        free(txc_mem);
    z->evfd = eventfd(0, EFD_SEMAPHORE | EFD_CLOEXEC);
    if (!z->ring || !z->ring_blank || !z->ring_keyed || !z->ring_t || !z->txq || !z->cur ||
        !z->txc || !z->txi || !z->rxbuf || !z->txbuf || !z->cond ||
        !z->cfg.rx_device || !z->cfg.tx_device || z->evfd < 0) {
        err = ENOMEM;
        goto fail;
    }
    if (z->P % z->D != 0) {
        err = EINVAL;
        goto fail;
    }

    if ((rc = snd_pcm_open(&z->rx, z->cfg.rx_device, SND_PCM_STREAM_CAPTURE,
                           0)) < 0 ||
        (rc = snd_pcm_open(&z->tx, z->cfg.tx_device, SND_PCM_STREAM_PLAYBACK,
                           0)) < 0 ||
        (rc = pcm_setup(z->rx, cfg->radio_rate, z->P,
                        la_rx_periods(cfg->radio_rate, z->P))) < 0 ||
        (rc = pcm_setup(z->tx, cfg->radio_rate, z->P,
                        z->fill / z->P + 8)) < 0) {
        err = -rc;
        goto fail;
    }

    if (z->cfg.rt_prio > 0 && mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
        /* Not fatal: page faults can then delay the I/O thread. */
    }
    kc.ctl = z->cfg.ctl;
    kc.rt_prio = z->cfg.rt_prio;
    kc.key_lead_us = z->cfg.tx_key_lead_us;
    kc.tail_us = z->cfg.tx_tail_us;
    kc.rx_guard_us = z->cfg.rx_guard_us;
    kc.max_ms = z->cfg.tx_max_ms;
    kc.fail = key_fail;
    kc.user = z;
    if ((err = fart_keyer_start(&z->key, &kc)) != 0)
        goto fail;
    if (pthread_create(&z->th, NULL, io_thread, z) != 0) {
        err = EAGAIN;
        goto fail;
    }
    z->th_started = true;

    /* Wait for the first block: the stream runs and DC is calibrated. */
    if ((err = wait_first_block(z)) != 0)
        goto fail;
    return &z->base;

fail:
    /* The caller keeps the control plane when open fails. */
    z->keep_ctl = true;
    la_close(&z->base);
    errno = err;
    return NULL;
}
