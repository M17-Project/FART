/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The sample path of the backend linht-m33: see radio_m33.h.
 *
 * The station thread does everything here: recv() reads the event ring
 * and then the up ring up to the next BLOCK record (the receiver of the
 * M33 runs behind its intake, so the events of a block may come with a
 * later block; a block whose BLOCK record says LAG counts as busy),
 * send_burst() writes TX records into the down ring,
 * and both feed the keyer, whose own thread switches the RF path. The fd
 * of the radio is an epoll set of the RPMsg device (the doorbell), an
 * eventfd that recv() sets while the up ring holds more records, and a
 * timer of 50 ms, so that a firmware that stopped is found even when no
 * doorbell comes.
 *
 * On a quiet channel the timer wakes the station, for IDLE_BLOCKS blocks
 * at a time: a doorbell costs the A55 a mailbox interrupt, two kernel
 * workers and the reading of a message, 1000 times a second. The M33 sends
 * the next one only after the last one is counted in kicks_seen, so recv()
 * leaves it uncounted and sets the timer to the time at which the last of
 * the blocks is due, from the clock pair and the usual time of the M33 for
 * a block (lag_us). A block that is not there by then is waited for with a
 * doorbell. With traffic every block rings: the samples of a burst must be
 * at the M33 within tx_cushion_us of the block.
 *
 * The region is device memory: every access is an aligned 32 or 64 bit
 * load or store (m33_ring.c, W() and the status copy).
 *
 * RX sleep (fart_radio_sleep()) ends the live run, so that SAI1, its
 * eDMA and the M33 rest, and a new run starts at the wake.
 *
 * The observation of an own burst (fart_radio_observe(), the online TX DC
 * calibration and the die temperature): an OBSERVE record ahead of the TX
 * records of the burst, the keyer asks the RF path helper for the
 * observation, and the OBS record of the M33 with the result comes in the
 * event ring, where recv() keeps it for fart_radio_obs_take().
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include "keying.h"
#include "m33_npu.h"
#include "m33_ring.h"
#include "m33_shm.h"
#include "otxcal.h"
#include "radio_internal.h"
#include "radio_m33.h"

#define TX_PART      16384u  /* most samples of one TX record            */
#define TX_MARGIN    48u     /* frames: MARGIN of tx.c of the firmware   */
#define WAIT_STEP_MS 50

/* The timer of a quiet channel: the first guess of the time from the last
 * sample of a block to its BLOCK record, and its limits. A block that is
 * not there yet makes it longer by LAG_UP_US, every other one shorter by
 * 1 us. */
#define LAG_START_US 300
#define LAG_MIN_US   50
#define LAG_MAX_US   900
#define LAG_UP_US    40
/* quiet: no event, no busy block and no burst for that long */
#define IDLE_AFTER_US 100000
#define IDLE_BLOCKS   4u      /* blocks of one wake-up then               */
/* fart_fe_rx_config.block of the receiver on the M33 when the settings
 * leave it at 0: its receive ring holds 65 ms of samples at 125 kS/s, and
 * the default of fart/fe.h (4096 samples) overran it while the receiver
 * decoded a burst in one piece. */
#define M33_FE_BLOCK 256u

struct m33_radio {
    struct fart_radio base;
    struct linht_m33_radio_config cfg;
    struct fart_radio_info info;
    struct fart_fe_settings set;
    int shm_fd, rpmsg_fd, ep_fd, ev_fd, tm_fd;
    volatile uint32_t *shm;
    uint8_t *data;                /* the data of one up record           */
    fart_cf32_t *iq;              /* samples of a block, if any          */
    float psd[FART_FE_SPECTRUM_N];
    uint32_t up_tail, ev_tail, dn_head, dn_seq;
    uint32_t kicks;
    int32_t lag_us;               /* the timer: see LAG_START_US          */
    bool idle;                    /* quiet: the timer wakes the station   */
    int64_t active_us;            /* the last event, busy block or burst  */
    bool running;                 /* a live run of the firmware          */
    bool reply_due;               /* a run was started (or found) and its
                                     reply has not been read yet          */
    bool asleep;                  /* fart_radio_sleep(): no run          */
    bool in_block;                /* between recv() and send()           */
    fart_sample_t next_index, cur_index;
    uint64_t frame0;              /* radio frame of station sample 0     */
    uint32_t decim, delay;        /* delay: samples of tx_delay_us       */
    uint32_t lead;                /* frames: the earliest first frame of a
                                     burst after now (see send_burst)     */
    /* the burst */
    uint32_t burst;
    bool burst_open;              /* the station may still send parts    */
    bool burst_last;              /* its last part was handed over       */
    bool report_due;              /* the start report of the M33 for it
                                     has not been read yet               */
    fart_sample_t rec_start;      /* station index in its TX records (with
                                     the delay and the late start)       */
    fart_sample_t burst_start;    /* station index on air: rec_start, or
                                     where the start report puts it      */
    fart_sample_t burst_end;      /* station end without the delay and
                                     without the late start              */
    uint32_t burst_late;          /* station samples of the late start   */
    uint32_t burst_off;
    uint64_t tx_end_f;            /* the radio frame after the last frame of
                                     the last burst, as tx.c has it      */
    int64_t burst_us;             /* air time of the last burst          */
    bool keyed;
    /* The keyer takes one request at a time: the receive state of a burst
     * is asked for once its first sample is out, near its end. */
    bool unkey_pending;
    int64_t first_us, last_us;
    struct fart_keyer key;
    volatile int key_failed;
    /* the OBS record of the last request, until fart_radio_obs_take(), and
     * its burst: the first that begins after the request */
    bool obs_have;
    uint32_t obs_burst;
    struct fart_fe_obs_rec obs;
    struct linht_m33_radio_stats st;
    uint64_t age_sum_us, age_n;
    uint64_t handover_sum_us, handover_n;
    char reply[256];              /* the last reply of the firmware      */
};

#define W(z, off) (&(z)->shm[(off) / 4u])
#define RCTRL(z, f) W(z, LINHT_M33_CTRL_OFF + offsetof(struct linht_m33_ctrl, f))
#define RSTAT(z, f) W(z, LINHT_M33_STATUS_OFF + offsetof(struct linht_m33_status, f))

static struct m33_radio *to_m33(fart_radio_t *r)
{
    return (struct m33_radio *)r;
}

uint64_t linht_m33_cnt(void)
{
#if defined(__aarch64__)
    uint64_t v;
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(v));
    return v;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * LINHT_M33_CNT_HZ + (uint64_t)ts.tv_nsec * 3u / 125u;
#endif
}

static void errf(char *err, size_t len, const char *fmt, ...)
{
    va_list ap;
    if (!err || !len)
        return;
    va_start(ap, fmt);
    vsnprintf(err, len, fmt, ap);
    va_end(ap);
}

/* The only radio rate of the backend, which carries the profiles of
 * 62.5 kS/s. At 250 kS/s, the rate of the 110 kHz profiles, the front end on
 * the M33 fell behind the eDMA (err 6, OVERRUN) within a second, and the
 * 25 kHz profiles from a stream of 250 kS/s failed every run of the former
 * offline TX DC calibration and overran after a few of them. */
#define M33_RADIO_RATE 125000u

/* 0 when the backend can run a stream of radio_rate for sample_rate, else
 * -1 with errno EINVAL and the reason in err */
static int rate_check(uint32_t radio_rate, uint32_t sample_rate, char *err, size_t errlen)
{
    if (radio_rate == M33_RADIO_RATE && sample_rate && M33_RADIO_RATE % sample_rate == 0)
        return 0;
    errf(err, errlen, "%u S/s from a stream of %u S/s: linht-m33 runs the stream at %u S/s "
         "only, for the profiles of 62.5 kS/s; the other profiles need the backend linht-hwd",
         sample_rate, radio_rate, M33_RADIO_RATE);
    errno = EINVAL;
    return -1;
}

static void put_words(struct m33_radio *z, uint32_t off, const void *src, size_t n)
{
    const uint8_t *s = src;
    for (size_t i = 0; i < n; i += 4) {
        uint32_t w = 0;
        memcpy(&w, s + i, n - i < 4 ? n - i : 4);
        *W(z, off + i) = w;
    }
}

static uint64_t get64(volatile uint32_t *p)
{
    uint32_t hi, lo;
    do {
        hi = p[1];
        lo = p[0];
    } while (hi != p[1]);
    return ((uint64_t)hi << 32) | lo;
}

/* The status page by its sequence count. 0, or -1 when the M33 kept
 * writing it. */
static int read_status(struct m33_radio *z, struct linht_m33_status *s)
{
    for (int tries = 0; tries < 1000; tries++) {
        uint32_t a = *RSTAT(z, seq);
        if (a & 1u)
            continue;
        __sync_synchronize();
        uint8_t *d = (uint8_t *)s;
        for (size_t i = 0; i < sizeof(*s); i += 4) {
            uint32_t w = *W(z, LINHT_M33_STATUS_OFF + i);
            memcpy(d + i, &w, 4);
        }
        __sync_synchronize();
        if (*RSTAT(z, seq) == a)
            return 0;
    }
    return -1;
}

/* The clock pair: frames of the receive ring at the counter value cnt */
static int clock_pair(struct m33_radio *z, uint64_t *frames, uint64_t *cnt)
{
    for (int tries = 0; tries < 1000; tries++) {
        uint32_t a = *RSTAT(z, tick_seq);
        if (a & 1u)
            continue;
        __sync_synchronize();
        *frames = get64(RSTAT(z, tick_frames));
        *cnt = get64(RSTAT(z, tick_cnt));
        __sync_synchronize();
        if (*RSTAT(z, tick_seq) == a)
            return a ? 0 : -1;
    }
    return -1;
}

/* The start report of the M33 (m33_shm.h): 1 with the first frame of the
 * burst number burst, 0 while the M33 has not begun that burst. */
static int start_report(struct m33_radio *z, uint32_t burst, uint64_t *frame)
{
    for (int tries = 0; tries < 1000; tries++) {
        uint32_t a = *RSTAT(z, txs_seq);
        if (a & 1u)
            continue;
        __sync_synchronize();
        const uint32_t b = *RSTAT(z, txs_burst);
        *frame = get64(RSTAT(z, txs_frame));
        __sync_synchronize();
        if (*RSTAT(z, txs_seq) == a)
            return b == burst;
    }
    return 0;
}

/* The radio frame of the receive ring now */
static uint64_t frame_now(struct m33_radio *z)
{
    uint64_t f, c;
    if (clock_pair(z, &f, &c) != 0)
        return 0;
    int64_t d = (int64_t)(linht_m33_cnt() - c);
    return (uint64_t)((int64_t)f + d * (int64_t)z->cfg.radio_rate / LINHT_M33_CNT_HZ);
}

/* CLOCK_MONOTONIC in microseconds of the radio frame f */
static int64_t frame_us(struct m33_radio *z, uint64_t f)
{
    uint64_t pf, pc;
    int64_t now = fart_keyer_now_us();
    uint64_t cnt = linht_m33_cnt();
    if (clock_pair(z, &pf, &pc) != 0)
        return now;
    int64_t at = (int64_t)pc + ((int64_t)f - (int64_t)pf) * LINHT_M33_CNT_HZ /
                                   (int64_t)z->cfg.radio_rate;
    return now + (at - (int64_t)cnt) / (LINHT_M33_CNT_HZ / 1000000);
}

/* --------------------------------------------------------------- RPMsg */

/* The messages of the firmware that are there: doorbells are counted,
 * another message is the reply of a command (1 with it in z->reply). */
static int rpmsg_take(struct m33_radio *z)
{
    char buf[512];
    for (;;) {
        ssize_t r = read(z->rpmsg_fd, buf, sizeof(buf) - 1);
        if (r < 0)
            return 0;
        if (r == 1 && buf[0] == 'k') {
            z->kicks++;
            z->st.doorbells++;
            continue;
        }
        buf[r] = '\0';
        snprintf(z->reply, sizeof(z->reply), "%.255s", buf);
        z->reply_due = false;
        return 1;
    }
}

static int rpmsg_cmd(struct m33_radio *z, const char *cmd)
{
    return write(z->rpmsg_fd, cmd, strlen(cmd)) == (ssize_t)strlen(cmd) ? 0 : -1;
}

/* Wait for a reply up to ms. 1 with it, 0 without. */
static int rpmsg_wait(struct m33_radio *z, int ms)
{
    struct pollfd pf = { .fd = z->rpmsg_fd, .events = POLLIN };
    int64_t end = fart_keyer_now_us() + (int64_t)ms * 1000;
    for (;;) {
        if (rpmsg_take(z))
            return 1;
        int64_t left = (end - fart_keyer_now_us()) / 1000;
        if (left <= 0)
            return 0;
        poll(&pf, 1, (int)left);
    }
}

/* --------------------------------------------------------------- rings */

/* A record into the down ring, waiting up to 2 s for room. */
static int down_put(struct m33_radio *z, const struct fart_fe_rec *r, const void *data)
{
    uint8_t rec[FART_FE_PROTO_RECORD];
    fart_fe_proto_put(r, z->dn_seq, rec);
    for (int i = 0; i < 20000; i++) {
        if (linht_m33_ring_write(W(z, LINHT_M33_DN_OFF), LINHT_M33_DN_SIZE, &z->dn_head,
                                 *RSTAT(z, dn_tail), rec, data, r->len) == 0) {
            z->dn_seq++;
            /* the frame of the hand-over, for tx_read of the M33 */
            *RCTRL(z, dn_frame) = (uint32_t)frame_now(z);
            __sync_synchronize();
            *RCTRL(z, dn_head) = z->dn_head;
            __sync_synchronize();
            return 0;
        }
        if (z->running && *RSTAT(z, state) != LINHT_M33_LIVE)
            break;
        usleep(100);
    }
    errno = EIO;
    return -1;
}

static void cut(struct m33_radio *z)
{
    struct fart_fe_rec r;
    memset(&r, 0, sizeof(r));
    r.type = FART_FE_REC_TICK;
    r.u.tick.index = z->cur_index;
    (void)down_put(z, &r, NULL);
    /* tx.c ends the burst at its first frame or at the first frame that
     * the eDMA has not taken, so the next burst cannot overlap more than
     * the first frame of this one (an earliest start comes later). */
    z->tx_end_f = z->frame0 + z->burst_start * z->decim;
    z->burst_open = false;
    z->report_due = false;
    z->unkey_pending = false;
    if (z->keyed)
        fart_keyer_unkey(&z->key, fart_keyer_now_us(), fart_keyer_now_us());
    z->keyed = false;
}

/* --------------------------------------------------------------- run */

/* A run of the firmware on the status page, ours or one left by an
 * earlier fartd */
static bool run_live(struct m33_radio *z)
{
    const uint32_t state = *RSTAT(z, state);
    return *RSTAT(z, magic) == LINHT_M33_MAGIC &&
           (state == LINHT_M33_LIVE || state == LINHT_M33_REPLAY);
}

/*
 * End the run of the firmware, if one runs, and wait up to 2 s until its
 * state left LIVE and its reply was read. After that the firmware sends
 * nothing more, so close leaves the M33 quiet for fart-mode, which stops
 * it: the kernel of the image (imx_rproc, 6.6.52) frees the mailbox of
 * the M33 when it stops it, while a message that came just before is
 * still in its work queue, and then oopses in mbox_send_message(), which
 * overnight runs on a LinHT showed repeatedly. A run sends
 * a doorbell after a block and its reply at its end, and the doorbells
 * come before the reply, so the read reply means that the work queue has
 * handled all of them.
 */
static void run_stop(struct m33_radio *z)
{
    if (z->running || run_live(z)) {
        *RCTRL(z, stop) = 1;
        __sync_synchronize();
    }
    z->running = false;
    const int64_t end = fart_keyer_now_us() + 2000000;
    while (z->reply_due || run_live(z)) {
        if (rpmsg_take(z))
            continue;
        if (fart_keyer_now_us() > end) {
            fprintf(stderr, "linht-m33: the run of the M33 did not end within 2 s "
                    "(state %u, %s)\n", *RSTAT(z, state),
                    z->reply_due ? "no reply" : "replied");
            return;
        }
        struct pollfd pf = { .fd = z->rpmsg_fd, .events = POLLIN };
        poll(&pf, 1, 10);
    }
}

/*
 * A live run with the settings z->set at the radio rate of the
 * configuration: the control page, the settings as the first record of
 * the down ring, the command, then INFO. 0, or -1 with errno and err.
 */
static int run_start(struct m33_radio *z, char *err, size_t errlen)
{
    const struct linht_m33_radio_config *c = &z->cfg;
    struct linht_m33_ctrl ctl;
    struct linht_m33_status s;

    if (!z->set.sample_rate || !z->set.block_len || c->radio_rate % z->set.sample_rate) {
        errf(err, errlen, "sample rate %u does not divide the radio rate %u",
             z->set.sample_rate, c->radio_rate);
        errno = EINVAL;
        return -1;
    }
    z->decim = c->radio_rate / z->set.sample_rate;
    memset(&ctl, 0, sizeof(ctl));
    ctl.magic = LINHT_M33_MAGIC;
    ctl.version = LINHT_M33_VERSION;
    ctl.rate = c->radio_rate;
    ctl.dc_corner_hz = c->dc_corner_hz;
    ctl.rx_conj = c->rx_conj;
    ctl.tx_conj = c->tx_conj;
    ctl.tx_level = c->tx_level;
    ctl.tx = !c->tx_inhibit;
    ctl.tx_lead = (uint32_t)((uint64_t)c->tx_key_lead_us * c->radio_rate / 1000000u);
    ctl.tx_after = (uint32_t)((uint64_t)(c->tx_tail_us + c->rx_guard_us) * c->radio_rate /
                              1000000u);
    ctl.ring = LINHT_M33_RING_OCRAM;
    ctl.clk_expect = c->clk_expect;
    put_words(z, LINHT_M33_CTRL_OFF, &ctl, sizeof(ctl));
    z->up_tail = 0;
    z->ev_tail = 0;
    z->dn_head = 0;
    z->dn_seq = 0;
    z->kicks = 0;

    struct fart_fe_rec r;
    memset(&r, 0, sizeof(r));
    r.type = FART_FE_REC_SETTINGS;
    r.u.settings = z->set;
    uint8_t rec[FART_FE_PROTO_RECORD];
    fart_fe_proto_put(&r, z->dn_seq++, rec);
    linht_m33_ring_write(W(z, LINHT_M33_DN_OFF), LINHT_M33_DN_SIZE, &z->dn_head, 0, rec, NULL,
                         0);
    __sync_synchronize();
    *RCTRL(z, dn_head) = z->dn_head;
    __sync_synchronize();

    while (rpmsg_take(z))
        ;
    z->kicks = 0;
    if (rpmsg_cmd(z, "live") != 0) {
        errf(err, errlen, "RPMsg: %s", strerror(errno));
        return -1;
    }
    z->running = true;
    z->reply_due = true;
    /* LIVE, or the reply of a run that did not start */
    int64_t end = fart_keyer_now_us() + (int64_t)c->open_timeout_ms * 1000;
    for (;;) {
        if (rpmsg_take(z)) {
            z->running = false;
            errf(err, errlen, "the firmware refused the run: %s", z->reply);
            errno = EIO;
            return -1;
        }
        if (read_status(z, &s) == 0 && s.state == LINHT_M33_LIVE)
            break;
        if (fart_keyer_now_us() > end) {
            run_stop(z);
            errf(err, errlen, "the firmware did not start its run");
            errno = ETIMEDOUT;
            return -1;
        }
        usleep(1000);
    }
    /* INFO is the first record of the run */
    uint32_t len;
    int rc;
    end = fart_keyer_now_us() + 1000000;
    while ((rc = linht_m33_ring_read(W(z, LINHT_M33_UP_OFF), LINHT_M33_UP_SIZE,
                                     *RSTAT(z, up_head), &z->up_tail, rec, z->data,
                                     LINHT_M33_UP_SIZE, &len)) == 0 &&
           fart_keyer_now_us() < end)
        usleep(1000);
    if (rc != 1 || fart_fe_proto_get(rec, &r) != 0 || r.type != FART_FE_REC_INFO ||
        r.u.info.sample_rate != z->set.sample_rate || r.u.info.block_len != z->set.block_len) {
        run_stop(z);
        errf(err, errlen, "the run of the firmware did not begin with its INFO");
        errno = EPROTO;
        return -1;
    }
    *RCTRL(z, up_tail) = z->up_tail;
    z->frame0 = r.u.info.start_index;
    z->info.sample_rate = r.u.info.sample_rate;
    z->info.block_len = r.u.info.block_len;
    z->info.radio_rate = r.u.info.radio_rate;
    z->info.start_index = r.u.info.start_index;
    z->next_index = 0;
    z->cur_index = 0;
    z->burst_open = false;
    z->report_due = false;
    z->tx_end_f = 0;
    z->in_block = false;
    z->asleep = false;
    z->delay = (uint32_t)((uint64_t)c->tx_delay_us * z->set.sample_rate / 1000000u);
    z->lead = TX_MARGIN;
    if (!c->tx_inhibit && ctl.tx_lead > z->lead)
        z->lead = ctl.tx_lead;
    fart_keyer_restart(&z->key);
    return 0;
}

/* --------------------------------------------------------------- ops */

static int m33_get_info(fart_radio_t *r, struct fart_radio_info *info)
{
    *info = to_m33(r)->info;
    return 0;
}

static int m33_fd(fart_radio_t *r)
{
    struct m33_radio *z = to_m33(r);
    return z->asleep ? -1 : z->ep_fd;
}

static void drain_fd(int fd)
{
    uint64_t v;
    while (read(fd, &v, sizeof(v)) == (ssize_t)sizeof(v))
        ;
}

/* The OBS record of the observation that fartd asked for: kept for
 * fart_radio_obs_take(); one of an earlier request is dropped. */
static void obs_record(struct m33_radio *z, const struct fart_fe_obs_rec *o)
{
    if (o->burst != z->obs_burst)
        return;
    z->obs = *o;
    z->obs_have = true;
}

static void txdone(struct m33_radio *z, const struct fart_fe_txdone_rec *t)
{
    z->st.tx_done++;
    if (t->status == FART_FE_TXDONE_CUT)
        z->st.tx_cut++;
    if (t->late) {
        z->st.tx_late++;
        if (t->late > z->st.tx_late_max)
            z->st.tx_late_max = t->late;
    }
}

/* The end of the burst on the TX ring and the time of it: the frame after
 * the last one of txcond, which is the burst and the tail of its
 * interpolator. */
static void burst_end_at(struct m33_radio *z)
{
    z->tx_end_f = z->frame0 + (z->burst_start + z->burst_off + 2u * FART_FE_STREAM_FIR_M) * z->decim;
    if (z->keyed)
        z->last_us = frame_us(z, z->tx_end_f);
}

/* The start report of the burst: where the M33 put its first frame. A
 * burst that the M33 had to move goes on air that much later than its
 * records say, and the RF path is released for its real end. The
 * transmit state was asked for the planned start, so it comes early by
 * the move, while the M33 sends zeros. */
static void report_step(struct m33_radio *z)
{
    uint64_t f;
    if (!z->report_due || start_report(z, z->burst, &f) != 1)
        return;
    z->report_due = false;
    const uint64_t planned = z->frame0 + z->rec_start * z->decim;
    if (f == planned || f < z->frame0)
        return;
    z->burst_start = (f - z->frame0) / z->decim;
    if (z->keyed)
        z->first_us = frame_us(z, f);
    if (z->burst_last)
        burst_end_at(z);
}

/* The keyer after a block: the start report, its time limit, a failed
 * key, the mute. The RF path is released only after the start report of
 * the burst, because before it the end on air is not known. */
static void keyer_step(struct m33_radio *z)
{
    report_step(z);
    int64_t now = fart_keyer_now_us();
    int64_t block_us = (int64_t)z->info.block_len * 1000000 / z->info.sample_rate;
    if (z->unkey_pending && !z->report_due && now >= z->first_us &&
        now >= z->last_us - 2 * block_us) {
        z->unkey_pending = false;
        fart_keyer_unkey(&z->key, now, z->last_us);
    }
    int ev = fart_keyer_poll(&z->key, now, block_us, z->burst_us);
    if (ev == FART_KEYER_DONE)
        z->keyed = false;
    if (ev == FART_KEYER_LIMIT || __atomic_exchange_n(&z->key_failed, 0, __ATOMIC_ACQ_REL)) {
        z->keyed = false;
        z->unkey_pending = false;
        if (z->burst_open || ev == FART_KEYER_LIMIT)
            cut(z);
    }
    *RCTRL(z, rx_hold) = fart_keyer_muted(&z->key) ? 1u : 0u;
}

/* The next wake-up of the station at the time us (CLOCK_MONOTONIC), and
 * every WAIT_STEP_MS after it. */
static void timer_at(struct m33_radio *z, int64_t us)
{
    struct itimerspec its = { { 0, WAIT_STEP_MS * 1000000L },
                              { us / 1000000, us % 1000000 * 1000 } };
    timerfd_settime(z->tm_fd, TFD_TIMER_ABSTIME, &its, NULL);
}

static int m33_recv(fart_radio_t *r, struct fart_radio_block *blk)
{
    struct m33_radio *z = to_m33(r);
    bool row = false;
    int64_t t0 = 0;
    const uint64_t ev0 = z->st.events;

    if (z->asleep) {
        errno = EAGAIN;
        return -1;
    }
    drain_fd(z->ev_fd);
    for (;;) {
        if (rpmsg_take(z)) {
            /* the run ended: its reply */
            z->running = false;
            fprintf(stderr, "linht-m33: the firmware ended its run: %s\n", z->reply);
            errno = EIO;
            return -1;
        }
        if (t0 || !z->idle) {
            /* waiting, or traffic: the next block shall ring */
            *RCTRL(z, kicks_seen) = z->kicks;
            __sync_synchronize();
        }
        const uint32_t head = *RSTAT(z, up_head);
        uint8_t rec[FART_FE_PROTO_RECORD];
        struct fart_fe_rec rd;
        uint32_t len;
        int rc;
        /* the events first: those of the blocks below come no later than
         * the blocks, and those of older blocks may come after them */
        const uint32_t ev_head = *RSTAT(z, ev_head);
        while ((rc = linht_m33_ring_read(W(z, LINHT_M33_EV_OFF), LINHT_M33_EV_SIZE, ev_head,
                                         &z->ev_tail, rec, z->data, LINHT_M33_EV_SIZE,
                                         &len)) == 1) {
            if (fart_fe_proto_get(rec, &rd) != 0 ||
                (rd.type >= FART_FE_REC_BLOCK && rd.type != FART_FE_REC_OBS)) {
                fprintf(stderr, "linht-m33: a bad record in the event ring\n");
                errno = EPROTO;
                return -1;
            }
            if (rd.type == FART_FE_REC_OBS) {
                obs_record(z, &rd.u.obs);
                continue;
            }
            z->st.events++;
            z->st.event_bytes += len;
            z->cfg.sink.event(z->cfg.sink.user, &rd.u.ev, z->data, len);
        }
        if (rc < 0) {
            errno = EPROTO;
            return -1;
        }
        *RCTRL(z, ev_tail) = z->ev_tail;
        while ((rc = linht_m33_ring_read(W(z, LINHT_M33_UP_OFF), LINHT_M33_UP_SIZE, head,
                                         &z->up_tail, rec, z->data, LINHT_M33_UP_SIZE,
                                         &len)) == 1) {
            if (fart_fe_proto_get(rec, &rd) != 0) {
                fprintf(stderr, "linht-m33: a bad record in the up ring\n");
                errno = EPROTO;
                return -1;
            }
            if (rd.type < FART_FE_REC_BLOCK) {
                z->st.events++;
                z->st.event_bytes += len;
                z->cfg.sink.event(z->cfg.sink.user, &rd.u.ev, z->data, len);
                continue;
            }
            if (rd.type == FART_FE_REC_SPECTRUM) {
                if (rd.u.spectrum.n != FART_FE_SPECTRUM_N || len != sizeof(z->psd)) {
                    errno = EPROTO;
                    return -1;
                }
                memcpy(z->psd, z->data, sizeof(z->psd));
                blk->psd_index = rd.u.spectrum.index;
                row = true;
                z->st.rows++;
                continue;
            }
            if (rd.type == FART_FE_REC_TXDONE) {
                txdone(z, &rd.u.txdone);
                continue;
            }
            if (rd.type == FART_FE_REC_OBS) {
                obs_record(z, &rd.u.obs);
                continue;
            }
            if (rd.type != FART_FE_REC_BLOCK) {
                errno = EPROTO;
                return -1;
            }
            const struct fart_fe_block_rec *b = &rd.u.block;
            if (b->index != z->next_index || b->n != z->info.block_len) {
                fprintf(stderr, "linht-m33: block %llu of %u samples, expected %llu\n",
                        (unsigned long long)b->index, b->n,
                        (unsigned long long)z->next_index);
                errno = EPROTO;
                return -1;
            }
            blk->sample_index = b->index;
            blk->blanked = (b->flags & FART_FE_BLOCK_BLANKED) != 0;
            blk->power_db = b->power_db;
            blk->fe_busy = (b->flags & (FART_FE_BLOCK_BUSY | FART_FE_BLOCK_LAG)) != 0;
            if (b->flags & FART_FE_BLOCK_LAG)
                z->st.lag_blocks++;
            blk->psd = row ? z->psd : NULL;
            blk->iq = NULL;
            if (b->flags & FART_FE_BLOCK_SAMPLES) {
                if (len != b->n * sizeof(fart_cf32_t)) {
                    errno = EPROTO;
                    return -1;
                }
                memcpy(z->iq, z->data, len);
                blk->iq = z->iq;
                z->st.sample_blocks++;
            }
            z->cur_index = b->index;
            z->next_index = b->index + b->n;
            z->in_block = true;
            z->st.blocks++;
            const uint64_t f_end = z->frame0 + (b->index + b->n) * z->decim;
            const uint64_t f_now = frame_now(z);
            if (f_now > f_end) {
                const uint32_t age = (uint32_t)((f_now - f_end) * 1000000u / z->cfg.radio_rate);
                z->age_sum_us += age;
                z->age_n++;
                if (age > z->st.block_age_max_us)
                    z->st.block_age_max_us = age;
            }
            *RCTRL(z, up_tail) = z->up_tail;
            const int64_t t = fart_keyer_now_us();
            if (blk->fe_busy || blk->blanked || z->burst_open || z->keyed || z->unkey_pending ||
                z->st.events != ev0)
                z->active_us = t;
            if (t0)
                z->lag_us = z->lag_us + LAG_UP_US < LAG_MAX_US ? z->lag_us + LAG_UP_US : LAG_MAX_US;
            else if (z->lag_us > LAG_MIN_US)
                z->lag_us--;
            if (*RSTAT(z, up_head) == z->up_tail && *RSTAT(z, ev_head) == z->ev_tail) {
                z->idle = t - z->active_us > IDLE_AFTER_US;
                if (!z->idle) {
                    *RCTRL(z, kicks_seen) = z->kicks;
                    __sync_synchronize();
                    if (*RSTAT(z, up_head) != z->up_tail) {
                        uint64_t one = 1;
                        if (write(z->ev_fd, &one, sizeof(one)) < 0) {
                            /* the counter is set already */
                        }
                    }
                }
                timer_at(z, !z->idle ? t + WAIT_STEP_MS * 1000 :
                         frame_us(z, f_end + (uint64_t)IDLE_BLOCKS * z->info.block_len *
                                     z->decim) + z->lag_us);
            } else {
                uint64_t one = 1;
                if (write(z->ev_fd, &one, sizeof(one)) < 0) {
                    /* the counter is set already */
                }
            }
            keyer_step(z);
            if (t0) {
                uint32_t w = (uint32_t)(fart_keyer_now_us() - t0);
                if (w > z->st.wait_max_us)
                    z->st.wait_max_us = w;
            }
            return 0;
        }
        if (rc < 0) {
            errno = EPROTO;
            return -1;
        }
        *RCTRL(z, up_tail) = z->up_tail;
        /* no block yet: wait for the doorbell, and check the run */
        int64_t now = fart_keyer_now_us();
        if (!t0)
            t0 = now;
        else if (now - t0 > 1000000) {
            fprintf(stderr, "linht-m33: no block of the M33 for 1 s\n");
            errno = ETIMEDOUT;
            return -1;
        }
        if (*RSTAT(z, state) != LINHT_M33_LIVE) {
            z->running = false;
            fprintf(stderr, "linht-m33: the run of the firmware ended (state %u, err %u)\n",
                    *RSTAT(z, state), *RSTAT(z, err));
            errno = EIO;
            return -1;
        }
        if (t0 == now)
            continue;       /* once more, with the doorbell on */
        struct pollfd pf = { .fd = z->rpmsg_fd, .events = POLLIN };
        poll(&pf, 1, WAIT_STEP_MS);
    }
}

static int m33_send(fart_radio_t *r, bool tx_active, const fart_cf32_t *iq)
{
    struct m33_radio *z = to_m33(r);
    const fart_sample_t at = z->cur_index + z->info.block_len;

    if (z->asleep) {
        errno = EAGAIN;
        return -1;
    }
    z->in_block = false;
    (void)iq; /* the samples went ahead in TX records */
    if (!z->burst_open)
        return 0;
    if (!tx_active && at < z->burst_end)
        cut(z);  /* the station ended the burst early */
    else if (at >= z->burst_end)
        z->burst_open = false;
    return 0;
}

static int m33_send_burst(fart_radio_t *r, fart_sample_t start, const fart_cf32_t *iq,
                          size_t n, bool first, bool last)
{
    struct m33_radio *z = to_m33(r);
    int late = 0;

    if (first && start != z->next_index) {
        errno = EINVAL;
        return -1;
    }
    if (first) {
        z->burst++;
        z->burst_end = UINT64_MAX;
        z->burst_off = 0;
        z->burst_open = true;
        z->burst_last = false;
        z->report_due = true;
        z->st.tx_bursts++;
        /* A late burst goes out whole from the earliest frame, and the
         * TX records carry that start. The station learns the delay from
         * the return value and keeps its burst open that much longer, so
         * burst_end stays the end that it planned. The earliest frame is
         * z->lead after now: the margin of the eDMA, or the lead of the
         * keyer when that is longer, so that the T/R switch is asked for
         * transmit state as early before the first frame as with a burst
         * in time. When the M33 reads the record later than that and
         * moves the burst further, its start report says so (keyer_step). */
        uint64_t f = z->frame0 + (start + z->delay) * z->decim;
        const uint64_t f_now = frame_now(z);
        uint64_t earliest = f_now + z->lead;
        {
            /* the hand-over after the end of the block of the station */
            const uint64_t f_blk = z->frame0 + start * z->decim;
            const uint32_t h = f_now > f_blk ?
                (uint32_t)((f_now - f_blk) * 1000000u / z->cfg.radio_rate) : 0u;
            z->handover_sum_us += h;
            z->handover_n++;
            if (h > z->st.handover_max_us)
                z->st.handover_max_us = h;
        }
        /* as tx.c: a burst that overlaps the last one by more than the
         * tail of its interpolator waits for the end of that one */
        if (z->tx_end_f > f && earliest < z->tx_end_f &&
            !(z->tx_end_f - f <= 2u * FART_FE_STREAM_FIR_M * z->decim && f >= earliest))
            earliest = z->tx_end_f;
        if (f < earliest) {
            late = (int)((earliest - f + z->decim - 1u) / z->decim);
            f += (uint64_t)late * z->decim;
            z->st.tx_late_a55++;
            if ((uint32_t)late > z->st.tx_late_a55_max)
                z->st.tx_late_a55_max = (uint32_t)late;
        }
        z->rec_start = start + z->delay + (uint64_t)late;
        z->burst_start = z->rec_start;
        z->burst_late = (uint32_t)late;
        if (!z->cfg.tx_inhibit && z->cfg.ctl) {
            z->first_us = frame_us(z, f);
            fart_keyer_key(&z->key, fart_keyer_now_us(), z->first_us);
            z->keyed = true;
            z->unkey_pending = false;
        }
    }
    if (!z->burst_open) {
        /* cut while the station was still making it */
        return first ? late : 0;
    }
    size_t done = 0;
    do {
        size_t k = n - done < TX_PART ? n - done : TX_PART;
        struct fart_fe_rec rec;
        memset(&rec, 0, sizeof(rec));
        rec.type = FART_FE_REC_TX;
        rec.len = (uint32_t)(k * sizeof(*iq));
        rec.u.tx.start = z->rec_start;
        rec.u.tx.burst = z->burst;
        rec.u.tx.offset = z->burst_off;
        rec.u.tx.n = (uint32_t)k;
        const bool end = last && done + k == n;
        rec.u.tx.total = end ? z->burst_off + (uint32_t)k : 0;
        rec.u.tx.form = FART_FE_TX_CF32;
        rec.u.tx.flags = (uint8_t)((first && done == 0 ? FART_FE_TX_FIRST : 0) |
                                   (end ? FART_FE_TX_LAST : 0));
        if (down_put(z, &rec, iq ? iq + done : NULL) != 0)
            return -1;
        z->burst_off += (uint32_t)k;
        done += k;
    } while (done < n);
    if (last) {
        z->burst_end = z->rec_start - z->delay - z->burst_late + z->burst_off;
        z->burst_us = (int64_t)z->burst_off * 1000000 / z->info.sample_rate;
        z->burst_last = true;
        burst_end_at(z);
        if (z->keyed)
            z->unkey_pending = true;
    }
    return first ? late : 0;
}

/* The settings for the M33 as a SETTINGS record */
static int send_settings(struct m33_radio *z)
{
    struct fart_fe_rec rec;
    memset(&rec, 0, sizeof(rec));
    rec.type = FART_FE_REC_SETTINGS;
    rec.u.settings = z->set;
    return down_put(z, &rec, NULL);
}

static bool settings_equal(const struct fart_fe_settings *a, const struct fart_fe_settings *b)
{
    return a->profile == b->profile && a->fe_block == b->fe_block &&
           a->sample_rate == b->sample_rate && a->block_len == b->block_len &&
           a->capture_db == b->capture_db && a->carrier_cancel == b->carrier_cancel &&
           a->eq_ff == b->eq_ff && a->eq_fb == b->eq_fb && a->flags == b->flags &&
           a->spectrum_ms == b->spectrum_ms && a->det == b->det && a->demap == b->demap;
}

static int m33_set_fe(fart_radio_t *r, const struct fart_fe_settings *s)
{
    struct m33_radio *z = to_m33(r);
    struct fart_fe_settings n = *s;

    /* a new rate or block length is a new run: fart_radio_reopen() */
    if ((s->sample_rate && s->sample_rate != z->info.sample_rate) ||
        (s->block_len && s->block_len != z->info.block_len)) {
        errno = EINVAL;
        return -1;
    }
    n.sample_rate = z->info.sample_rate;
    n.block_len = z->info.block_len;
    if (!n.fe_block)
        n.fe_block = M33_FE_BLOCK;
    if (settings_equal(&n, &z->set))
        return 0;
    const struct fart_fe_settings old = z->set;
    z->set = n;
    if (send_settings(z) != 0) {
        z->set = old;
        return -1;
    }
    return 0;
}

/* The station of a burst to the stored channels of the receiver of the
 * M33, which takes the record between two blocks */
static int m33_fe_source(fart_radio_t *r, uint32_t burst, uint16_t src)
{
    struct m33_radio *z = to_m33(r);
    struct fart_fe_rec rec;

    if (!z->running)
        return 0;
    memset(&rec, 0, sizeof(rec));
    rec.type = FART_FE_REC_SOURCE;
    rec.u.source.burst = burst;
    rec.u.source.src = src;
    return down_put(z, &rec, NULL);
}

/* The observation of the next burst (radio.h): an OBSERVE record for the
 * M33, and the keyer asks the helper for it. */
static int m33_observe(fart_radio_t *r, const struct fart_radio_obs *o)
{
    struct m33_radio *z = to_m33(r);
    struct fart_fe_rec rec;

    if (fart_keyer_observe(&z->key, NULL) != 0)
        return -1;
    if (!o)
        return 0;
    if (!o->cfg) {
        errno = EINVAL;
        return -1;
    }
    if (!z->running || z->asleep) {
        errno = EAGAIN;
        return -1;
    }
    memset(&rec, 0, sizeof(rec));
    rec.type = FART_FE_REC_OBSERVE;
    rec.u.observe.kind = o->kind;
    rec.u.observe.corr_len = o->cfg->corr_len;
    rec.u.observe.skip = o->cfg->skip;
    rec.u.observe.lag_min = o->cfg->lag_min;
    rec.u.observe.lag_max = o->cfg->lag_max;
    rec.u.observe.n_max = o->cfg->n_max;
    rec.u.observe.rot_i = o->cfg->rot.re;
    rec.u.observe.rot_q = o->cfg->rot.im;
    rec.u.observe.pair_i = o->pair_i;
    rec.u.observe.pair_q = o->pair_q;
    if (down_put(z, &rec, NULL) != 0)
        return -1;
    z->obs_have = false;
    z->obs_burst = z->burst + 1u;
    return fart_keyer_observe(&z->key, o);
}

/* Done when both the OBS record and the answer of the helper are in. */
static int m33_obs_take(fart_radio_t *r, char *reply, size_t cap, struct fart_fe_obs_rec *fe)
{
    struct m33_radio *z = to_m33(r);

    if (!z->obs_have || !fart_keyer_obs_take(&z->key, reply, cap))
        return 0;
    *fe = z->obs;
    z->obs_have = false;
    return 1;
}

/* The keyer forgets the request. The OBSERVE record stays with the M33,
 * and an OBS record that still comes is only kept until the next
 * m33_observe(), which nothing reads before. */
static void m33_obs_cancel(fart_radio_t *r)
{
    struct m33_radio *z = to_m33(r);

    fart_keyer_obs_cancel(&z->key);
    z->obs_have = false;
}

static int m33_sleep(fart_radio_t *r, bool sleep)
{
    struct m33_radio *z = to_m33(r);
    char err[160];

    if (sleep == z->asleep)
        return 0;
    if (sleep) {
        if (z->in_block || z->burst_open || fart_keyer_rf_busy(&z->key)) {
            errno = EINPROGRESS;
            return -1;
        }
        run_stop(z);
        z->asleep = true;
        return 0;
    }
    if (run_start(z, err, sizeof(err)) != 0) {
        int e = errno;
        fprintf(stderr, "linht-m33: the run did not start again after the RX sleep: %s\n",
                err);
        errno = e;
        return -1;
    }
    /* back when the first block is ready */
    const int64_t end = fart_keyer_now_us() + 1000000;
    while (*RSTAT(z, up_head) == z->up_tail) {
        if (*RSTAT(z, state) != LINHT_M33_LIVE || fart_keyer_now_us() > end) {
            errno = EIO;
            return -1;
        }
        usleep(500);
    }
    return 0;
}

static int m33_reopen(fart_radio_t **rp, const struct fart_radio_stream *s,
                      fart_radio_reopen_hook hook, void *user)
{
    struct m33_radio *z = to_m33(*rp);
    const uint32_t old_rate = z->cfg.radio_rate;
    const struct fart_fe_settings old = z->set;
    char err[200];

    /* a rate that the backend does not run leaves the stream as it is */
    if (rate_check(s->radio_rate ? s->radio_rate : M33_RADIO_RATE, s->sample_rate, err,
                   sizeof(err)) != 0) {
        fprintf(stderr, "linht-m33: %s\n", err);
        return -1;
    }
    run_stop(z);
    fart_keyer_release(&z->key);
    z->set.sample_rate = s->sample_rate;
    z->set.block_len = s->block_len ? s->block_len :
        (uint32_t)((uint64_t)z->info.block_len * s->sample_rate / z->info.sample_rate);
    if (!hook || hook(user, M33_RADIO_RATE) == 0) {
        z->cfg.radio_rate = M33_RADIO_RATE;
        if (run_start(z, err, sizeof(err)) == 0)
            return 0;
    }
    /* the old stream again */
    int e = errno;
    z->set = old;
    z->cfg.radio_rate = old_rate;
    if ((!hook || hook(user, old_rate) == 0) && run_start(z, err, sizeof(err)) == 0) {
        errno = e;
        return -1;
    }
    fart_radio_close(*rp);
    *rp = NULL;
    errno = e;
    return -1;
}

static void m33_close(fart_radio_t *r)
{
    struct m33_radio *z = to_m33(r);

    if (z->key.started)
        fart_keyer_stop(&z->key);
    if (z->shm)
        run_stop(z);
    if (z->shm)
        munmap((void *)z->shm, LINHT_M33_SHM_SIZE);
    if (z->shm_fd >= 0)
        close(z->shm_fd);
    if (z->rpmsg_fd >= 0)
        close(z->rpmsg_fd);
    if (z->ep_fd >= 0)
        close(z->ep_fd);
    if (z->ev_fd >= 0)
        close(z->ev_fd);
    if (z->tm_fd >= 0)
        close(z->tm_fd);
    if (z->cfg.ctl)
        z->cfg.ctl->ops->close(z->cfg.ctl);
    free(z->data);
    free(z->iq);
    free(z);
}

static const struct fart_radio_ops m33_ops = {
    .get_info = m33_get_info,
    .fd = m33_fd,
    .recv = m33_recv,
    .send = m33_send,
    .send_burst = m33_send_burst,
    .close = m33_close,
    .sleep = m33_sleep,
    .reopen = m33_reopen,
    .set_fe = m33_set_fe,
    .fe_source = m33_fe_source,
    .observe = m33_observe,
    .obs_take = m33_obs_take,
    .obs_cancel = m33_obs_cancel,
};

static void key_fail(void *user, int err)
{
    struct m33_radio *z = user;
    (void)err;
    __atomic_store_n(&z->key_failed, 1, __ATOMIC_RELEASE);
}

fart_radio_t *linht_m33_radio_open(const struct linht_m33_radio_config *cfg, char *err,
                                   size_t errlen)
{
    struct m33_radio *z;
    struct fart_keyer_config kc;
    int e;

    if (!cfg || !cfg->settings || !cfg->sink.event || !cfg->radio_rate) {
        errf(err, errlen, "bad configuration");
        errno = EINVAL;
        return NULL;
    }
    if (rate_check(cfg->radio_rate, cfg->settings->sample_rate, err, errlen) != 0)
        return NULL;
    z = calloc(1, sizeof(*z));
    if (!z) {
        errno = ENOMEM;
        return NULL;
    }
    z->base.ops = &m33_ops;
    z->info.radio_rate_fixed = M33_RADIO_RATE;
    z->shm_fd = z->rpmsg_fd = z->ep_fd = z->ev_fd = z->tm_fd = -1;
    z->cfg = *cfg;
    z->set = *cfg->settings;
    if (!z->set.fe_block)
        z->set.fe_block = M33_FE_BLOCK;
    if (z->cfg.dc_corner_hz == 0)
        z->cfg.dc_corner_hz = 10.0f;
    if (z->cfg.tx_level == 0)
        z->cfg.tx_level = 0.5f;
    if (!z->cfg.tx_delay_us)
        z->cfg.tx_delay_us = 2500;
    if (!z->cfg.tx_key_lead_us)
        z->cfg.tx_key_lead_us = 800;
    if (!z->cfg.tx_tail_us)
        z->cfg.tx_tail_us = 200;
    if (!z->cfg.rx_guard_us)
        z->cfg.rx_guard_us = 300;
    if (!z->cfg.tx_max_ms)
        z->cfg.tx_max_ms = 1500;
    if (!z->cfg.open_timeout_ms)
        z->cfg.open_timeout_ms = 3000;
    if (!z->cfg.ctl)
        z->cfg.tx_inhibit = true;
    /* the caller keeps the control when open fails */
    fart_radio_ctl_t *ctl = z->cfg.ctl;
    z->cfg.ctl = NULL;

    z->data = malloc(LINHT_M33_UP_SIZE);
    z->iq = malloc(sizeof(fart_cf32_t) * 4096u);
    if (!z->data || !z->iq || z->set.block_len > 4096u) {
        errf(err, errlen, "out of memory");
        e = ENOMEM;
        goto fail;
    }

    const char *rdev = cfg->rpmsg_dev ? cfg->rpmsg_dev : "/dev/rpmsg0";
    z->rpmsg_fd = cfg->rpmsg_fd > 0 ? cfg->rpmsg_fd :
                                      open(rdev, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (z->rpmsg_fd < 0) {
        e = errno;
        errf(err, errlen, "%s: %s (the firmware fart-m33.elf does not run: "
             "fart-mode radio-owner start)", rdev, strerror(e));
        goto fail;
    }
    if (cfg->rpmsg_fd > 0)
        fcntl(z->rpmsg_fd, F_SETFL, fcntl(z->rpmsg_fd, F_GETFL) | O_NONBLOCK);
    const char *sdev = cfg->shm_dev ? cfg->shm_dev : "/dev/linht-m33";
    z->shm_fd = cfg->shm_fd > 0 ? cfg->shm_fd : open(sdev, O_RDWR | O_SYNC | O_CLOEXEC);
    if (z->shm_fd < 0) {
        e = errno;
        errf(err, errlen, "%s: %s (the module linht-m33 is not bound to SAI1: "
             "fart-mode radio-owner start)", sdev, strerror(e));
        goto fail;
    }
    void *m = mmap(NULL, LINHT_M33_SHM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, z->shm_fd, 0);
    if (m == MAP_FAILED) {
        e = errno;
        errf(err, errlen, "%s: mmap: %s", sdev, strerror(e));
        goto fail;
    }
    z->shm = m;

    /* a run left by an earlier fartd ends first, and its reply comes
     * here, then the firmware must answer with the layout of this build */
    if (run_live(z)) {
        z->reply_due = true;
        run_stop(z);
    }
    while (rpmsg_take(z))
        ;
    if (rpmsg_cmd(z, "info") != 0 || !rpmsg_wait(z, 2000)) {
        e = ETIMEDOUT;
        errf(err, errlen, "no answer of the M33 firmware on %s", rdev);
        goto fail;
    }
    snprintf(z->st.firmware, sizeof(z->st.firmware), "%.63s", z->reply);
    const char *v = strstr(z->reply, " shm=");
    if (strncmp(z->reply, "fart-m33 ", 9) != 0 || !v ||
        strtoul(v + 5, NULL, 10) != LINHT_M33_VERSION) {
        e = EPROTO;
        errf(err, errlen, "the M33 firmware \"%s\" is not the fart-m33 of shared region "
             "version %u", z->reply, LINHT_M33_VERSION);
        goto fail;
    }

    /* the networks before the first run, which takes the table */
    struct linht_m33_npu_table nt;
    z->st.npu_nets = linht_m33_npu_load_dir(z->shm, &nt, cfg->npu_dir, z->st.npu_err,
                                            sizeof(z->st.npu_err));

    memset(&kc, 0, sizeof(kc));
    kc.ctl = ctl;
    kc.rt_prio = cfg->rt_prio;
    kc.key_lead_us = z->cfg.tx_key_lead_us;
    kc.tail_us = z->cfg.tx_tail_us;
    kc.rx_guard_us = z->cfg.rx_guard_us;
    kc.max_ms = z->cfg.tx_max_ms;
    kc.fail = key_fail;
    kc.user = z;
    if ((e = fart_keyer_start(&z->key, &kc)) != 0) {
        errf(err, errlen, "keyer: %s", strerror(e));
        goto fail;
    }
    if (run_start(z, err, errlen) != 0) {
        e = errno;
        goto fail;
    }

    z->lag_us = LAG_START_US;
    z->ev_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    z->tm_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    z->ep_fd = epoll_create1(EPOLL_CLOEXEC);
    struct itimerspec its = { { 0, WAIT_STEP_MS * 1000000L }, { 0, WAIT_STEP_MS * 1000000L } };
    struct epoll_event ev = { .events = EPOLLIN };
    if (z->ev_fd < 0 || z->tm_fd < 0 || z->ep_fd < 0 ||
        timerfd_settime(z->tm_fd, 0, &its, NULL) != 0 ||
        (ev.data.fd = z->rpmsg_fd, epoll_ctl(z->ep_fd, EPOLL_CTL_ADD, z->rpmsg_fd, &ev)) != 0 ||
        (ev.data.fd = z->ev_fd, epoll_ctl(z->ep_fd, EPOLL_CTL_ADD, z->ev_fd, &ev)) != 0 ||
        (ev.data.fd = z->tm_fd, epoll_ctl(z->ep_fd, EPOLL_CTL_ADD, z->tm_fd, &ev)) != 0) {
        e = errno;
        errf(err, errlen, "epoll: %s", strerror(e));
        goto fail;
    }
    z->cfg.ctl = ctl;
    return &z->base;

fail:
    z->cfg.ctl = NULL; /* the caller closes it */
    m33_close(&z->base);
    errno = e;
    return NULL;
}

int linht_m33_radio_tx_moved(fart_radio_t *r, uint32_t *moved)
{
    struct m33_radio *z;

    if (!r || r->ops != &m33_ops || !moved) {
        errno = EINVAL;
        return -1;
    }
    z = to_m33(r);
    if (z->report_due)
        return 0;
    *moved = z->burst_start > z->rec_start ? (uint32_t)(z->burst_start - z->rec_start) : 0u;
    return 1;
}

int linht_m33_radio_get_stats(fart_radio_t *r, struct linht_m33_radio_stats *st)
{
    struct m33_radio *z;
    struct linht_m33_status s;
    struct fart_keyer_stats ks;

    if (!r || r->ops != &m33_ops || !st) {
        errno = EINVAL;
        return -1;
    }
    z = to_m33(r);
    if (read_status(z, &s) == 0) {
        if (s.cyc_total)
            z->st.busy_pm = (uint32_t)((s.cyc_total - s.cyc_idle) * 1000u / s.cyc_total);
        z->st.state = s.magic == LINHT_M33_MAGIC ? s.state : LINHT_M33_IDLE;
        z->st.tx_head_lost = s.magic == LINHT_M33_MAGIC ? s.tx_head_lost : 0;
        z->st.err = s.magic == LINHT_M33_MAGIC ? s.err : 0;
    }
    fart_keyer_get_stats(&z->key, &ks);
    z->st.ctl_tx_us = ks.ctl_tx_us;
    z->st.ctl_tx_max_us = ks.ctl_tx_max_us;
    z->st.ctl_rx_us = ks.ctl_rx_us;
    z->st.ctl_rx_max_us = ks.ctl_rx_max_us;
    z->st.key_us = ks.key_us;
    z->st.key_max_us = ks.key_max_us;
    z->st.unkey_us = ks.unkey_us;
    z->st.unkey_max_us = ks.unkey_max_us;
    z->st.blank_us = ks.blank_us;
    z->st.blank_max_us = ks.blank_max_us;
    z->st.block_age_us = z->age_n ? (uint32_t)(z->age_sum_us / z->age_n) : 0;
    z->st.handover_us = z->handover_n ? (uint32_t)(z->handover_sum_us / z->handover_n) : 0;
    *st = z->st;
    return 0;
}
