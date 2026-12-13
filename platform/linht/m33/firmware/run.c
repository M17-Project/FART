/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The runs of the front end on the M33.
 *
 * A run takes radio frames, gives them to the stage cond of FART
 * (fart_fe_cond_period(): DC removal, decimator, blocks of block_len
 * samples) in periods of 64 frames, and gives each block to the front
 * end of one profile (fart_fe_samples()). It talks to the back end of FART
 * on the A55 in the records of fart/fe_proto.h through the two record
 * rings of the shared region (m33_shm.h), as fart-fe talks to the split
 * backend of fartd through a socket:
 *
 *   down  SETTINGS before the run and whenever the back end changes
 *         them, the TX records of its bursts, a TICK without TX when
 *         it ends a burst early, and SOURCE with the station of a
 *         decoded frame, which the receiver takes between two blocks
 *   up    INFO at the start, then for every block the events of the
 *         front end, a SPECTRUM row when one is due, and the BLOCK record
 *         with the power of the energy detector and the flags (and the
 *         samples while the settings ask for them); TXDONE for each burst
 *
 * After a BLOCK record the A55 gets a doorbell, the RPMsg message "k"
 * (m33_shm.h). The bursts go out through tx.c.
 *
 * A live run has three contexts, so that the receiver, which spends
 * several milliseconds on the header of a burst, never holds up a block
 * or a burst, and cond and the spectrum never hold up a TX record:
 *
 *   TX tick   SysTick at TICK_HZ (8 kHz, 16 radio frames at 125 kS/s),
 *             priority 1: the TX and TICK records of the down ring (up to
 *             the next SETTINGS record, at most IN_BETWEEN burst samples
 *             per tick), the transmitter, the clock pair every 1 ms. It
 *             pends the intake when a period of frames is in or a TXDONE
 *             waits.
 *   intake    PendSV, the lowest priority, which the MU interrupt of
 *             rpmsg-lite has too, so that neither breaks into the other's
 *             walk of the virtqueues: the new frames of the eDMA ring
 *             through cond in periods, and for each block the energy
 *             detector, the spectrum, the BLOCK record, the doorbell and
 *             the block into the queue of the receiver; the TXDONE records
 *             of the TX tick from their mailbox.
 *   receiver  thread mode: the blocks of the queue through the front end,
 *             its events into the event ring, a SETTINGS record (the TX
 *             tick stops at it), the status page.
 *
 * The BLOCK record of a block therefore leaves before the receiver has
 * seen it. Its flag BUSY is the state of the receiver after the last
 * block it worked through, and LAG says that this is older than the two
 * blocks before this one (one block behind is the normal state, and a
 * flag for it marked the medium busy in about 5 % of the idle blocks,
 * which broke the idle periods of the ordered access of the MAC). The events carry their own sample index. A replay runs
 * in one context as before: each block through the receiver, its events
 * and then its BLOCK record, all into the up ring, so that its events are
 * the same as those of the front end on a PC.
 *
 *   live    the frames of SAI1, through the eDMA ring of sai_ring.c (in
 *           the data TCM behind the block of the front end when 32 KiB fit
 *           there, else in the OCRAM), with the transmitter when the
 *           control page asks for it.
 *   replay  the frames that the A55 writes into the replay ring, taken at
 *           the radio rate by the system counter, without a transmitter.
 *           The same samples give the same events as fart-phytest
 *           fe-split and the front end of fartd on a PC, which is how the
 *           firmware is tested without a radio.
 *
 * cond gets periods of 64 frames, the ALSA period of fartd on the LinHT,
 * because its DC removal uses the estimate of the start of a period for
 * the whole period. A fixed period keeps the samples independent of the
 * timing of the M33. cond and txcond have the settings of the ALSA
 * backend (fart_fe_cond_stream()), so the events are the same, byte for
 * byte, as those of the front end in fartd.
 *
 * An observation of an own burst for the online TX DC calibration of
 * fartd and the die temperature of the SX1255 (m33_obs.h): the OBSERVE
 * record of the down ring asks for it for the next burst, tx.c hands it
 * the frames of that burst, the intake the RX frames of the same numbers,
 * and the receiver context reduces them in slices between its blocks and
 * sends the result as an OBS record into the event ring.
 *
 * The block of the front end lies in the data TCM after .bss (the arena
 * of fart-m33.ld), and the stack at the end of the code TCM, so that the
 * data TCM is left to the block and the eDMA ring. The energy detector,
 * the spectrum and the transmitter work in a part of the code TCM below
 * the stack.
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "fsl_device_registers.h"
#include "fart/fe.h"
#include "fart/fe_proto.h"
#include "fw.h"
#include "m33_obs.h"
#include "m33_ring.h"
#include "m33_shm.h"
#include "otxcal.h"

#define SHM(off) (LINHT_M33_SHM_BASE + (off))
static volatile struct linht_m33_ctrl *const ctrl =
    (volatile struct linht_m33_ctrl *)SHM(LINHT_M33_CTRL_OFF);
static volatile struct linht_m33_status *const stp =
    (volatile struct linht_m33_status *)SHM(LINHT_M33_STATUS_OFF);
static const volatile uint32_t *const replay_ring =
    (const volatile uint32_t *)SHM(LINHT_M33_REPLAY_OFF);
static const volatile uint32_t *const dn_ring =
    (const volatile uint32_t *)SHM(LINHT_M33_DN_OFF);

/* the arena of the data TCM and the stack, from fart-m33.ld */
extern uint8_t __fe_arena_start[], __fe_arena_end[];
extern uint32_t __StackLimit[], __StackTop[];

#define OCRAM_RING       0x20480000u
#define OCRAM_RING_BYTES 0x10000u
#define TCM_RING_BYTES   0x8000u
/* the work area in the code TCM (fart-m33.ld): energy detector, zeros of
 * a blanked block, transmitter, spectrum */
extern uint8_t __tcm_work_start[], __tcm_work_end[];
static void *spec_mem;

#define CHUNK    256u  /* most frames taken at once */
#define PERIOD   64u   /* frames of one period of cond */
#define COND_MEM 4096u
#define BLOCK_MAX 1024u /* most samples of a block */
#define DN_PER_PASS 8u  /* most down records taken in one pass */
#define TX_PER_PASS 256u /* replay: most burst samples converted in one pass */
#define IN_BETWEEN 64u  /* most burst samples converted in one TX tick, and in
                         * a replay between two periods of cond */
/* The queue of blocks from the intake to the receiver, in the OCRAM behind
 * the eDMA ring (the TCM is taken by the receiver): RXQ_N blocks of at
 * most RXQ_BLOCK samples, 66 ms at 64 samples per block (33 KiB, up to
 * 0x20498400). The GMSK receiver of profile 1 fell 16 blocks behind on
 * long bursts. */
#define RXQ_ADDR  (OCRAM_RING + OCRAM_RING_BYTES)
#define RXQ_N     64u
#define RXQ_BLOCK 64u
struct rxq_entry {
    uint64_t index;           /* station index of the first sample */
    uint32_t blank, pad;
    fart_cf32_t iq[RXQ_BLOCK];
};
static struct rxq_entry *const rxq = (struct rxq_entry *)RXQ_ADDR;

static uint8_t cond_mem[COND_MEM] __attribute__((aligned(16)));
static int32_t frames_buf[2u * CHUNK];
static fart_fe_cond_t *cond;
static fart_fe_t *fe;
static fart_fe_energy_t *energy;
static fart_cf32_t *zeros;
static struct fart_fe_settings set;
static uint32_t block_len, decim, budget;
static uint64_t frame0;       /* radio frame of station sample 0 */
static bool prev_blank, live_tx;

/* The record rings of the M33 (m33_shm.h): the up ring of the TX tick (and
 * of everything in a replay) and the event ring of the receiver. Each has
 * one writer. */
struct uring {
    volatile uint32_t *ring;
    uint32_t size;
    uint32_t head, seq;
    volatile uint32_t *head_out;        /* in the status page */
    const volatile uint32_t *tail_in;   /* in the control page */
};
static struct uring up = { (volatile uint32_t *)SHM(LINHT_M33_UP_OFF), LINHT_M33_UP_SIZE, 0, 0,
                           &stp->up_head, &ctrl->up_tail };
static struct uring evr = { (volatile uint32_t *)SHM(LINHT_M33_EV_OFF), LINHT_M33_EV_SIZE, 0, 0,
                            &stp->ev_head, &ctrl->ev_tail };
static struct uring *ev_ring;  /* where the receiver writes: evr (live), up (replay) */

/* live: the contexts (see the top of the file) */
static volatile bool live_on;          /* the TX tick works the run */
static volatile bool settings_pending; /* the TX tick stopped at a SETTINGS record */
static volatile uint32_t rxq_head, rxq_tail;
static volatile uint32_t rx_done32;    /* station index (mod 2^32) up to which the
                                        * receiver has worked */
static volatile bool rx_busy;          /* fart_fe_busy() at rx_done32 */
/* cycles of the TX tick and of the intake, each with one writer, for the
 * contexts below them to take out of their own */
static volatile uint32_t isr_cyc_tick, isr_cyc_intake;
/* TXDONE records of the TX tick for the intake */
#define TXDONE_N 4u
static struct fart_fe_txdone_rec txdone_box[TXDONE_N];
static volatile uint32_t txdone_head, txdone_tail;
static uint32_t txdone_over;
static volatile uint32_t run_err;      /* an error of the TX tick: LINHT_M33_ERR_* */
static const char *volatile run_msg;
static uint64_t ticks;
static uint64_t cyc_tick, cyc_intake;
static uint32_t isr_tick_max, isr_intake_max, tick_merged;
static uint64_t rxlag_sum, rxlag_n, tread_sum, tread_n;
static uint32_t rxlag_max, tread_max, rxq_max, rxq_drop, up_drop, ev_waits, lag_blocks;
static uint32_t dn_seen;               /* dn_head at the last read of the TX tick */
/* SOURCE records of the down ring for the receiver, which gives them to
 * fart_fe_chan_source() between two blocks (in the code TCM, which leaves
 * the data TCM to the arena) */
#define SRC_N 16u
static struct fart_fe_source_rec src_box[SRC_N] FART_TCM_BSS;
static volatile uint32_t src_head FART_TCM_BSS, src_tail FART_TCM_BSS;
static uint32_t src_lost FART_TCM_BSS;

/* The observation of an own burst (m33_obs.h): 17 KiB of frames, in the
 * code TCM, which leaves the data TCM to the arena. */
struct m33_obs fw_obs FART_TCM_BSS;
#define OBS_LAGS    8u    /* lags of the delay search per slice */
#define OBS_SAMPLES 128u  /* samples of the estimate per slice */

/* the state of the last run, published in the status page */
static uint32_t state = LINHT_M33_IDLE, err, seq;
static uint32_t clk_now, clk_changes;
static uint32_t records, up_waits, dn_tail, kicks_sent, settings_n;
static volatile bool up_abort;
static uint64_t frames_done, samples, cnt0;
static uint64_t cyc_total, cyc_idle, cyc_fe;
static uint32_t blk_max, blk_over, backlog_max, underruns, overruns;
static uint64_t lag_sum, lag_n;
static uint32_t lag_max;
static uint32_t ring, ring_frames, mem_size, stack_used;
static uint32_t cyc_setup, cyc_settings_max; /* the set-up of the run and of a SETTINGS */

/* ------------------------------------------------------------------ up */

/* A record into a ring. The receiver and a replay wait for room as long
 * as the A55 does not ask to stop; the TX tick must not wait, so in a live
 * run it gives the run up (up_drop, LINHT_M33_ERR_EVENTS). */
static void ring_put(struct uring *g, const struct fart_fe_rec *r, const void *data, bool wait)
{
    if (up_abort)
        return;
    uint8_t rec[FART_FE_PROTO_RECORD];
    fart_fe_proto_put(r, g->seq++, rec);
    if (linht_m33_ring_write(g->ring, g->size, &g->head, *g->tail_in, rec, data, r->len) != 0) {
        if (!wait) {
            up_drop++;
            up_abort = true;
            return;
        }
        if (g == &evr)
            ev_waits++;
        else
            up_waits++;
        while (linht_m33_ring_write(g->ring, g->size, &g->head, *g->tail_in, rec, data,
                                    r->len) != 0)
            if (ctrl->stop) {
                up_abort = true;
                return;
            }
    }
    __DMB();
    *g->head_out = g->head;
    records++;
}

/* A record of the TX tick, or of a replay (which may wait) */
static void up_put(const struct fart_fe_rec *r, const void *data)
{
    ring_put(&up, r, data, !live_on);
}

static void kick(void)
{
    /* The head of the up ring must be out before kicks_seen is read: the
     * A55 writes kicks_seen and then reads the head, and with the two
     * accesses the other way round on both sides a block would wait for
     * the doorbell of the next one. */
    __DMB();
    if (kicks_sent != ctrl->kicks_seen)
        return;
    kicks_sent++;
    stp->kicks_sent = kicks_sent;
    __DMB();
    fw_kick();
}

static void sink_event(void *user, const struct fart_fe_event *ev, const void *data, size_t len)
{
    (void)user;
    struct fart_fe_rec r;
    memset(&r, 0, sizeof(r));
    r.type = ev->type;
    r.len = (uint32_t)len;
    r.u.ev = *ev;
    ring_put(ev_ring, &r, data, true);
}

void run_spectrum(uint64_t index, const float *psd)
{
    struct fart_fe_rec r;
    memset(&r, 0, sizeof(r));
    r.type = FART_FE_REC_SPECTRUM;
    r.len = FART_FE_SPECTRUM_N * (uint32_t)sizeof(float);
    r.u.spectrum.index = index;
    r.u.spectrum.n = FART_FE_SPECTRUM_N;
    up_put(&r, psd);
}

static void txdone_put(const struct fart_fe_txdone_rec *d)
{
    struct fart_fe_rec r;
    memset(&r, 0, sizeof(r));
    r.type = FART_FE_REC_TXDONE;
    r.u.txdone = *d;
    up_put(&r, NULL);
}

void run_txstart(uint32_t burst, uint64_t frame)
{
    uint32_t s = stp->txs_seq + 1u;
    stp->txs_seq = s;
    __DMB();
    stp->txs_burst = burst;
    stp->txs_frame = frame;
    __DMB();
    stp->txs_seq = s + 1u;
}

#ifdef FART_M33_RACE_HUNT
/* The race-hunting build: random waits in the intake and the receiver */
static uint32_t hunt_rng = 0x2545f491u;
static uint32_t hunt_next(void)
{
    hunt_rng ^= hunt_rng << 13;
    hunt_rng ^= hunt_rng >> 17;
    hunt_rng ^= hunt_rng << 5;
    return hunt_rng;
}
static void hunt_wait(uint32_t max_us)
{
    const uint32_t c = (hunt_next() % (max_us + 1u)) * (clk_now / 1000000u);
    const uint32_t c0 = DWT->CYCCNT;
    while (DWT->CYCCNT - c0 < c)
        ;
}
#endif

static void down_between(void);

/* A TXDONE of tx.c: in a live run from the TX tick into the mailbox of the
 * intake (one burst ends per tick at most, so four slots hold more than a
 * pass of the intake can leave behind), in a replay at once */
void run_txdone(const struct fart_fe_txdone_rec *d)
{
    if (!live_on) {
        txdone_put(d);
        return;
    }
    if (txdone_head - txdone_tail >= TXDONE_N) {
        txdone_over++;
        return;
    }
    txdone_box[txdone_head % TXDONE_N] = *d;
    __DMB();
    txdone_head = txdone_head + 1u;
    SCB->ICSR = SCB_ICSR_PENDSVSET_Msk;
}

static inline uint32_t isr_cyc(void)
{
    return isr_cyc_tick + isr_cyc_intake;
}

/* One slice of the observation in the receiver context; its result into
 * the event ring. Returns true when it did something. */
static bool obs_step(void)
{
    const int rc = m33_obs_work(&fw_obs, OBS_LAGS, OBS_SAMPLES);
    if (rc != M33_OBS_RESULT)
        return rc != M33_OBS_NONE;
    struct fart_fe_rec r;
    uint64_t f_start;
    memset(&r, 0, sizeof(r));
    r.type = FART_FE_REC_OBS;
    m33_obs_take(&fw_obs, &r.u.obs, &f_start);
    r.u.obs.start = f_start > frame0 ? (f_start - frame0) / decim : 0u;
    ring_put(ev_ring, &r, NULL, true);
    return true;
}

/* The receiver on one block, with the counters of its time net of the TX
 * tick, which can preempt it */
static void receive(const fart_cf32_t *iq, uint64_t index)
{
    uint32_t c0 = DWT->CYCCNT, i0 = isr_cyc();
    while (src_tail != src_head) {
        __DMB();
        const struct fart_fe_source_rec *s = &src_box[src_tail % SRC_N];
        if (fe)
            (void)fart_fe_chan_source(fe, s->burst, s->src);
        __DMB();
        src_tail = src_tail + 1u;
    }
    if (fe)
        fart_fe_samples(fe, iq, block_len, index);
    rx_busy = fe && fart_fe_busy(fe);
    __DMB();
    rx_done32 = (uint32_t)(index + block_len);
    /* a handler counts its cycles when it ends: net of those, clamped */
    const uint32_t el = DWT->CYCCNT - c0, hd = isr_cyc() - i0;
    const uint32_t dt = el > hd ? el - hd : 0u;
    cyc_fe += dt;
    if (dt > blk_max)
        blk_max = dt;
    if (dt > budget)
        blk_over++;
}

/* One block of block_len samples from cond. In a replay the receiver
 * takes it here, before its BLOCK record; in a live run it goes into the
 * queue of the receiver, and the BLOCK record leaves at once. */
static void on_block(void *user, const fart_cf32_t *iq, bool blank)
{
    (void)user;
    float power = -150.0f;
    bool busy, lag = false;

    /* the receiver is muted while the station sends: silence with
     * continuous indices, as fartd gives its own PHY */
    if (!live_on) {
        receive(blank ? zeros : iq, samples);
        down_between();
        busy = rx_busy;
    } else {
        if (rxq_head - rxq_tail >= RXQ_N) {
            rxq_drop++; /* the receiver sees a gap in the indices */
        } else {
            struct rxq_entry *e = &rxq[rxq_head % RXQ_N];
            e->index = samples;
            e->blank = blank;
            if (!blank)
                memcpy(e->iq, iq, block_len * sizeof(fart_cf32_t));
            __DMB();
            rxq_head = rxq_head + 1u;
        }
        uint32_t q = rxq_head - rxq_tail;
        if (q > rxq_max)
            rxq_max = q;
        /* the receiver after the block before this one, or older */
        const uint32_t done = rx_done32;
        __DMB();
        busy = rx_busy;
        lag = (int32_t)(done - (uint32_t)(samples - block_len)) < 0;
    }
    if (blank) {
        if (!prev_blank)
            fart_fe_energy_reset(energy);
        busy = false;
    } else {
        power = fart_fe_energy_process(energy, iq, block_len);
    }
    prev_blank = blank;
    spec_block(iq, block_len, samples, blank);

    struct fart_fe_rec r;
    memset(&r, 0, sizeof(r));
    r.type = FART_FE_REC_BLOCK;
    r.u.block.index = samples;
    r.u.block.n = block_len;
    r.u.block.power_db = power;
    r.u.block.flags = (uint8_t)((blank ? FART_FE_BLOCK_BLANKED : 0u) |
                                (busy ? FART_FE_BLOCK_BUSY : 0u) |
                                (lag && !blank ? FART_FE_BLOCK_LAG : 0u));
    if (lag && !blank)
        lag_blocks++;
    if (set.flags & FART_FE_SET_SAMPLES) {
        r.u.block.flags |= FART_FE_BLOCK_SAMPLES;
        r.len = block_len * (uint32_t)sizeof(fart_cf32_t);
    }
    up_put(&r, iq);
    kick();
    if (state == LINHT_M33_LIVE) {
        /* how long after its last frame the A55 can have the block */
        const uint64_t end = frame0 + (samples + block_len) * decim;
        const uint64_t now = sai_ring_frames();
        const uint32_t lag_f = now > end ? (uint32_t)(now - end) : 0u;
        lag_sum += lag_f;
        lag_n++;
        if (lag_f > lag_max)
            lag_max = lag_f;
    }
    samples += block_len;
}

/* ------------------------------------------------------------------ status */

/* The status page. In a live run the TX tick writes the counters, so the
 * page is copied with it masked (about 60 stores, a few us), and it stays
 * in the TCM, as do tx_stats() and tx_slack(). */
static void publish(void)
{
    uint32_t b, c, l, w;
    const uint32_t mask = __get_PRIMASK();
    __disable_irq();
    tx_stats(&b, &c, &l, &w);
    stp->seq = ++seq;
    __DMB();
    stp->magic = LINHT_M33_MAGIC;
    stp->version = LINHT_M33_VERSION;
    stp->state = state;
    if (state != LINHT_M33_LIVE)
        stp->frames = frames_done;
    stp->err = err;
    stp->clk_hz = clk_now;
    stp->clk_changes = clk_changes;
    stp->records = records;
    stp->up_waits = up_waits;
    stp->samples = samples;
    stp->cnt_start = cnt0;
    stp->cnt_now = fw_cntcv();
    stp->cyc_total = cyc_total;
    stp->cyc_idle = cyc_idle;
    stp->cyc_fe = cyc_fe;
    stp->blk_max = blk_max;
    stp->blk_over = blk_over;
    stp->backlog_max = backlog_max;
    stp->underruns = underruns;
    stp->overruns = overruns;
    stp->ring = ring;
    stp->ring_frames = ring_frames;
    stp->fifo_err = sai_ring_fifo_err();
    stp->tx_fifo_err = sai_ring_tx_fifo_err();
    stp->dma_es = sai_ring_dma_es();
    stp->mem_size = mem_size;
    stp->stack_used = stack_used;
    stp->settings = settings_n;
    stp->blk_lag_mean = lag_n ? (uint32_t)(lag_sum / lag_n) : 0u;
    stp->blk_lag_max = lag_max;
    {
        int32_t smin, smean;
        tx_slack(&smin, &smean);
        stp->tx_slack_min = smin;
        stp->tx_slack_mean = smean;
    }
    stp->tx_bursts = b;
    stp->tx_cut = c;
    stp->tx_late = l;
    stp->tx_waits = w;
    stp->tx_head_lost = tx_head_lost();
    stp->rx_busy = rx_busy;
    stp->rx_done = samples - (uint32_t)((uint32_t)samples - rx_done32);
    stp->cyc_tick = cyc_tick;
    stp->cyc_intake = cyc_intake;
    stp->isr_tick_max = isr_tick_max;
    stp->isr_intake_max = isr_intake_max;
    stp->rx_lag_mean = rxlag_n ? (uint32_t)(rxlag_sum / rxlag_n) : 0u;
    stp->rx_lag_max = rxlag_max;
    stp->tx_read_mean = tread_n ? (uint32_t)(tread_sum / tread_n) : 0u;
    stp->tx_read_max = tread_max;
    stp->rxq_max = rxq_max;
    stp->rxq_drop = rxq_drop;
    stp->up_drop = up_drop;
    stp->tick_merged = tick_merged;
    stp->ev_waits = ev_waits;
    stp->lag_blocks = lag_blocks;
    stp->cyc_setup = cyc_setup;
    stp->cyc_settings_max = cyc_settings_max;
    {
        uint32_t j, e, m;
        npu_stats(&j, &e, &m);
        stp->npu_nets = npu_count();
        stp->npu_jobs = j;
        stp->npu_errors = e;
        stp->npu_cyc_max = m;
    }
    {
        struct fart_fe_stats f;
        memset(&f, 0, sizeof(f));
        if (fe)
            fart_fe_get_stats(fe, &f);
        stp->fe_detected = (uint32_t)f.detected;
        stp->fe_warm = (uint32_t)f.warm;
        stp->fe_warm_failed = (uint32_t)f.warm_failed;
        stp->fe_warm_worse = (uint32_t)f.warm_worse;
        stp->fe_chan_new = (uint32_t)f.chan_new;
        stp->fe_chan_replaced = (uint32_t)f.chan_replaced;
        stp->fe_chan_tagged = (uint32_t)f.chan_tagged;
        stp->fe_chan_merged = (uint32_t)f.chan_merged;
        stp->src_records = src_tail;
        stp->src_lost = src_lost;
    }
    __DMB();
    stp->seq = ++seq;
    __DMB();
    __set_PRIMASK(mask);
}

/* Every 1 ms: the frame count of the eDMA for the stall watch of
 * linht-m33, and the clock pair for the keying on the A55 */
static void clock_pair(void)
{
    if (state != LINHT_M33_LIVE)
        return;
    uint64_t f = sai_ring_frames();
    uint64_t c = fw_cntcv();
    stp->frames = f;
    uint32_t s = stp->tick_seq + 1u;
    stp->tick_seq = s;
    __DMB();
    stp->tick_frames = f;
    stp->tick_cnt = c;
    __DMB();
    stp->tick_seq = s + 1u;
}

/* ------------------------------------------------------------------ stack */

#define STACK_PAINT 0x5354434bu

FART_COLD static void stack_paint(void)
{
    uint32_t sp;
    __asm__ volatile("mov %0, sp" : "=r"(sp));
    for (uint32_t *p = __StackLimit, *e = (uint32_t *)((sp - 256u) & ~3u); p < e; p++)
        *p = STACK_PAINT;
}

FART_COLD static uint32_t stack_depth(void)
{
    uint32_t *p = __StackLimit;
    while (p < __StackTop && *p == STACK_PAINT)
        p++;
    return (uint32_t)((uintptr_t)__StackTop - (uintptr_t)p);
}

/* ------------------------------------------------------------------ the run */

FART_COLD static int summary(char *out)
{
    uint32_t b, c, l, w;
    tx_stats(&b, &c, &l, &w);
    int n = fw_put_kv(out, "run state=", state);
    n += fw_put_kv(out + n, " err=", err);
    n += fw_put_kv(out + n, " clk=", clk_now);
    n += fw_put_kv(out + n, " frames=", frames_done);
    n += fw_put_kv(out + n, " samples=", samples);
    n += fw_put_kv(out + n, " records=", records);
    n += fw_put_kv(out + n, " busy_pm=",
                   cyc_total ? ((cyc_total - cyc_idle) * 1000u) / cyc_total : 0u);
    n += fw_put_kv(out + n, " fe_pm=", cyc_total ? (cyc_fe * 1000u) / cyc_total : 0u);
    n += fw_put_kv(out + n, " blk_max=", blk_max);
    n += fw_put_kv(out + n, " blk_over=", blk_over);
    n += fw_put_kv(out + n, " backlog=", backlog_max);
    n += fw_put_kv(out + n, " underruns=", underruns);
    n += fw_put_kv(out + n, " overruns=", overruns);
    n += fw_put_kv(out + n, " upwait=", up_waits);
    n += fw_put_kv(out + n, " tx=", b);
    n += fw_put_kv(out + n, " tx_cut=", c);
    n += fw_put_kv(out + n, " tx_late=", l);
    n += fw_put_kv(out + n, " tx_head_lost=", tx_head_lost());
    n += fw_put_kv(out + n, " tx_pm=", cyc_total ? (tx_cycles() * 1000u) / cyc_total : 0u);
    n += fw_put_kv(out + n, " ring=", ring);
    n += fw_put_kv(out + n, " mem=", mem_size);
    return n + fw_put_kv(out + n, " stack=", stack_used);
}

FART_COLD static int fail(char *out, uint32_t e, const char *msg)
{
    state = LINHT_M33_ERROR;
    err = e;
    publish();
    int n = fw_put_str(out, "error ");
    return n + fw_put_str(out + n, msg);
}

FART_COLD static void reset_counters(void)
{
    err = 0;
    records = up_waits = dn_tail = kicks_sent = settings_n = 0;
    up.head = up.seq = evr.head = evr.seq = 0;
    ev_ring = &up;
    live_on = false;
    settings_pending = false;
    rxq_head = rxq_tail = 0;
    src_head = src_tail = src_lost = 0;
    rx_done32 = 0;
    rx_busy = false;
    isr_cyc_tick = isr_cyc_intake = 0;
    txdone_head = txdone_tail = txdone_over = 0;
    run_err = 0;
    run_msg = NULL;
    ticks = 0;
    cyc_tick = cyc_intake = 0;
    isr_tick_max = isr_intake_max = tick_merged = 0;
    rxlag_sum = rxlag_n = tread_sum = tread_n = 0;
    rxlag_max = tread_max = rxq_max = rxq_drop = up_drop = ev_waits = lag_blocks = 0;
    dn_seen = 0;
    up_abort = false;
    frames_done = samples = 0;
    cyc_total = cyc_idle = cyc_fe = 0;
    blk_max = blk_over = backlog_max = underruns = overruns = 0;
    lag_sum = lag_n = 0;
    lag_max = 0;
    cyc_setup = cyc_settings_max = 0;
    clk_changes = 0;
    ring = ring_frames = 0;
    prev_blank = false;
    stp->up_head = 0;
    stp->ev_head = 0;
    stp->dn_tail = 0;
    stp->kicks_sent = 0;
    stp->tick_seq = 0;
    stp->txs_seq = 0;
    stp->txs_burst = 0;
    stp->txs_frame = 0;
}

/* The receiver of the settings in the arena, with the settings of the
 * receiver applied. Returns 0, or the length of an error text in out. */
FART_COLD static int receiver_make(char *out)
{
    struct fart_fe_rx_config rc = { .profile = set.profile, .block = set.fe_block };
    const uint32_t arena = (uint32_t)__fe_arena_start;
    uint32_t arena_end = (uint32_t)__fe_arena_end & ~31u;
    if (ring == LINHT_M33_RING_TCM)
        arena_end -= TCM_RING_BYTES;
    fe = NULL;
    mem_size = (uint32_t)fart_fe_mem_size(&rc);
    if (mem_size == 0u)
        return fail(out, LINHT_M33_ERR_FE, "no front end for this profile");
    if (mem_size > arena_end - arena) {
        int n = fail(out, LINHT_M33_ERR_MEMORY, "front end of ");
        n += fw_put_u64(out + n, mem_size);
        n += fw_put_str(out + n, " B does not fit the ");
        return n + fw_put_u64(out + n, arena_end - arena);
    }
    struct fart_fe_sink sink = { sink_event, NULL };
    fe = fart_fe_init((void *)arena, mem_size, &rc, &sink);
    if (!fe)
        return fail(out, LINHT_M33_ERR_FE, "fart_fe_init");
    /* as fartd with its own front end: a setting that the profile does
     * not have is left out */
    (void)fart_fe_settings_apply(fe, &set);
    return 0;
}

/* ------------------------------------------------------------------ down */

/* The records of the down ring, at most DN_PER_PASS, with at most max
 * samples of a burst, up to the next SETTINGS record, which sets
 * settings_pending and waits there for settings_take() of the thread.
 * Returns 0, or LINHT_M33_ERR_* with the text in run_msg. */
static uint32_t down_pass(uint64_t now, uint32_t max)
{
    for (unsigned i = 0; i < DN_PER_PASS && !settings_pending; i++) {
        uint32_t head = ctrl->dn_head;
        uint8_t rec[FART_FE_PROTO_RECORD];
        struct fart_fe_rec r;
        if (head - dn_tail < FART_FE_PROTO_RECORD)
            return 0;
        linht_m33_ring_get(dn_ring, LINHT_M33_DN_SIZE, dn_tail, rec, FART_FE_PROTO_RECORD);
        if (fart_fe_proto_get(rec, &r) != 0 || r.len > LINHT_M33_DN_SIZE / 2u) {
            run_msg = "a bad record in the down ring";
            return LINHT_M33_ERR_RECORD;
        }
        if (head - dn_tail < linht_m33_ring_need(r.len))
            return 0;
        const uint32_t data_pos = dn_tail + FART_FE_PROTO_RECORD;
        switch (r.type) {
        case FART_FE_REC_SETTINGS:
            settings_pending = true;
            return 0;
        case FART_FE_REC_TX: {
            int rc = tx_record(&r.u.tx, dn_ring, LINHT_M33_DN_SIZE, data_pos, now, max);
            if (rc < 0) {
                run_msg = "a TX record out of order";
                return LINHT_M33_ERR_RECORD;
            }
            if (rc == 0)
                return 0; /* no room in the TX ring yet, or max: again later */
            break;
        }
        case FART_FE_REC_TICK:
            tx_tick(&r.u.tick, now);
            break;
        case FART_FE_REC_OBSERVE: {
            const struct fart_fe_observe_rec *q = &r.u.observe;
            const struct otx_config c = {
                .rot = { q->rot_i, q->rot_q },
                .lag_min = q->lag_min,
                .lag_max = q->lag_max,
                .corr_len = q->corr_len,
                .skip = q->skip,
                .n_max = q->n_max,
            };
            const otx_c32 pair = { q->pair_i, q->pair_q };
            m33_obs_request(&fw_obs, q->kind, &c, pair);
            break;
        }
        case FART_FE_REC_SOURCE:
            if (src_head - src_tail < SRC_N) {
                src_box[src_head % SRC_N] = r.u.source;
                __DMB();
                src_head = src_head + 1u;
            } else {
                src_lost++;
            }
            break;
        default:
            run_msg = "an unexpected record in the down ring";
            return LINHT_M33_ERR_RECORD;
        }
        dn_tail += linht_m33_ring_need(r.len);
        __DMB();
        stp->dn_tail = dn_tail;
    }
    return 0;
}

/* The receiver on the blocks of the queue, as far as head (live) */
static void receive_queue(uint32_t head)
{
    while (rxq_tail != head) {
        __DMB();
        const struct rxq_entry *e = &rxq[rxq_tail % RXQ_N];
        receive(e->blank ? zeros : e->iq, e->index);
#ifdef FART_M33_RACE_HUNT
        if (hunt_next() % 8u == 0u)
            hunt_wait(3000u);
#endif
        __DMB();
        rxq_tail = rxq_tail + 1u;
        /* frames from the end of the block to the receiver done with it */
        const uint64_t end = frame0 + (e->index + block_len) * decim;
        const uint64_t now = sai_ring_frames();
        const uint32_t l = now > end ? (uint32_t)(now - end) : 0u;
        rxlag_sum += l;
        rxlag_n++;
        if (l > rxlag_max)
            rxlag_max = l;
    }
}

/* The SETTINGS record at which the down ring stopped (settings_pending):
 * a live run first gives the old receiver the blocks queued for it. The
 * spectrum and the flags of the settings are used by the TX tick, so they
 * change with it masked. Returns 0, or the length of an error text in
 * out. */
FART_COLD static int settings_take(char *out)
{
    uint8_t rec[FART_FE_PROTO_RECORD];
    struct fart_fe_rec r;
    if (live_on)
        receive_queue(rxq_head);
    const uint32_t c0 = DWT->CYCCNT;
    linht_m33_ring_get(dn_ring, LINHT_M33_DN_SIZE, dn_tail, rec, FART_FE_PROTO_RECORD);
    if (fart_fe_proto_get(rec, &r) != 0 || r.type != FART_FE_REC_SETTINGS)
        return fail(out, LINHT_M33_ERR_RECORD, "a bad record in the down ring");
    const struct fart_fe_settings *s = &r.u.settings;
    if (s->sample_rate != set.sample_rate || s->block_len != set.block_len)
        return fail(out, LINHT_M33_ERR_CONFIG, "settings with another rate or block need a new run");
    const bool rx = s->profile != set.profile || s->fe_block != set.fe_block ||
                    s->capture_db != set.capture_db || s->carrier_cancel != set.carrier_cancel ||
                    s->eq_ff != set.eq_ff || s->eq_fb != set.eq_fb || s->det != set.det ||
                    s->demap != set.demap ||
                    ((s->flags ^ set.flags) & FART_FE_SET_COLD);
    const bool spec = ((s->flags ^ set.flags) & FART_FE_SET_SPECTRUM) != 0 ||
                      s->spectrum_ms != set.spectrum_ms;
    const uint32_t mask = __get_PRIMASK();
    __disable_irq();
    set = *s;
    /* the tables of the spectrum only when it changes (a few ms) */
    if (spec)
        spec_setup(spec_mem, set.sample_rate, (set.flags & FART_FE_SET_SPECTRUM) != 0,
                   set.spectrum_ms);
    __set_PRIMASK(mask);
    settings_n++;
    if (rx) {
        int n = receiver_make(out);
        if (n)
            return n;
    }
    dn_tail += linht_m33_ring_need(r.len);
    __DMB();
    stp->dn_tail = dn_tail;
    settings_pending = false;
    const uint32_t dt = DWT->CYCCNT - c0;
    if (dt > cyc_settings_max)
        cyc_settings_max = dt;
    return 0;
}

/* settings_take() with the cache of the cold code on: the set-up of the
 * receiver holds the TX tick (fw_cold_cache()) */
static int settings_take_cached(char *out)
{
    fw_cold_cache(true);
    int n = settings_take(out);
    fw_cold_cache(false);
    return n;
}

/* The frame of the run now: live the frames of the eDMA, replay the
 * frames due by the system counter */
static uint64_t frames_now(void)
{
    if (state == LINHT_M33_LIVE)
        return sai_ring_frames();
    uint64_t paced = ((fw_cntcv() - cnt0) * ctrl->rate) / FW_CNT_HZ;
    return paced > ctrl->replay_total ? ctrl->replay_total : paced;
}

/* Replay: the TX and TICK records between two periods */
static void down_between(void)
{
    if (run_err || state != LINHT_M33_REPLAY)
        return;
    run_err = down_pass(frames_now(), IN_BETWEEN);
}

/*
 * The stream of the control page and the settings, which the A55 wrote as
 * the first record of the down ring: cond, the front end, the energy
 * detector, the spectrum, the transmitter and for a live run the place of
 * the eDMA ring (*ring_addr, *ring_bytes). Returns 0, or the length of
 * the error text in out.
 */
FART_COLD static int setup(char *out, bool live, uint32_t *ring_addr, uint32_t *ring_bytes)
{
    if (ctrl->magic != LINHT_M33_MAGIC || ctrl->version != LINHT_M33_VERSION)
        return fail(out, LINHT_M33_ERR_CONFIG, "no configuration in the control page");
    reset_counters();
    stack_paint();
    clk_now = fw_clock();
    if (ctrl->clk_expect && clk_now != ctrl->clk_expect) {
        int n = fail(out, LINHT_M33_ERR_CLOCK, "clock ");
        n += fw_put_u64(out + n, clk_now);
        n += fw_put_str(out + n, " Hz, the run needs ");
        return n + fw_put_u64(out + n, ctrl->clk_expect);
    }
    const uint32_t rate = ctrl->rate;
    if (rate == 0u || (!live && ctrl->replay_total == 0u))
        return fail(out, LINHT_M33_ERR_CONFIG, "rate and replay_total must be set");

    /* the settings: the first record of the down ring */
    {
        uint8_t rec[FART_FE_PROTO_RECORD];
        struct fart_fe_rec r;
        if (ctrl->dn_head < FART_FE_PROTO_RECORD)
            return fail(out, LINHT_M33_ERR_CONFIG, "no settings in the down ring");
        linht_m33_ring_get(dn_ring, LINHT_M33_DN_SIZE, 0, rec, FART_FE_PROTO_RECORD);
        if (fart_fe_proto_get(rec, &r) != 0 || r.type != FART_FE_REC_SETTINGS || r.len)
            return fail(out, LINHT_M33_ERR_CONFIG, "the first record is not SETTINGS");
        set = r.u.settings;
        dn_tail = FART_FE_PROTO_RECORD;
        stp->dn_tail = dn_tail;
        settings_n = 1;
    }
    if (set.sample_rate == 0u || set.block_len == 0u || set.block_len > BLOCK_MAX ||
        rate % set.sample_rate != 0u)
        return fail(out, LINHT_M33_ERR_CONFIG, "settings: bad sample rate or block");
    if (live && set.block_len > RXQ_BLOCK)
        return fail(out, LINHT_M33_ERR_CONFIG, "settings: a live run takes blocks of at most "
                                               "64 samples");
    decim = rate / set.sample_rate;
    if (decim != 1u && decim != 2u && decim != 4u && decim != 8u)
        return fail(out, LINHT_M33_ERR_CONFIG, "settings: the radio rate is not 1, 2, 4 or 8 "
                                               "times the sample rate");

    struct fart_fe_cond_config cc;
    fart_fe_cond_stream(&cc, decim, set.sample_rate, set.block_len, ctrl->dc_corner_hz,
                        ctrl->rx_conj != 0u);
    size_t cs = fart_fe_cond_mem_size(&cc);
    if (cs == 0u || cs > COND_MEM)
        return fail(out, LINHT_M33_ERR_MEMORY, "cond configuration or its block too large");
    cond = fart_fe_cond_init(cond_mem, sizeof(cond_mem), &cc);
    if (!cond)
        return fail(out, LINHT_M33_ERR_FE, "fart_fe_cond_init");
    block_len = set.block_len;
    frame0 = (uint64_t)cc.cal_blocks * block_len * decim;

    /* the work area: energy, zeros, transmitter, spectrum. The TCM has
     * ECC, so it is cleared before any part reads it. */
    uint8_t *w = __tcm_work_start;
    const size_t es = fart_fe_energy_mem_size(block_len);
    const size_t zs = block_len * sizeof(fart_cf32_t);
    const size_t ts = tx_mem_size(decim);
    const size_t need = ((es + 15u) & ~15u) + ((zs + 15u) & ~15u) + ((ts + 15u) & ~15u) +
                        spec_mem_size();
    if (need > (size_t)(__tcm_work_end - __tcm_work_start))
        return fail(out, LINHT_M33_ERR_MEMORY, "the work area of the TCM is too small");
    memset(__tcm_work_start, 0, (size_t)(__tcm_work_end - __tcm_work_start));
    energy = fart_fe_energy_init(w, es, block_len);
    w += (es + 15u) & ~15u;
    zeros = (fart_cf32_t *)w;
    w += (zs + 15u) & ~15u;
    live_tx = live && ctrl->tx != 0u;
    if (!energy ||
        tx_setup(w, ts, live_tx, decim, ctrl->tx_level > 0.0f ? ctrl->tx_level : 0.5f,
                 ctrl->tx_conj != 0u, ctrl->tx_lead, ctrl->tx_after, frame0) != 0)
        return fail(out, LINHT_M33_ERR_FE, "energy detector or txcond");
    w += (ts + 15u) & ~15u;
    m33_obs_setup(&fw_obs, ctrl->tx_level > 0.0f ? ctrl->tx_level : 0.5f, ctrl->tx_conj != 0u,
                  ctrl->rx_conj != 0u);
    spec_mem = w;
    spec_setup(spec_mem, set.sample_rate, (set.flags & FART_FE_SET_SPECTRUM) != 0,
               set.spectrum_ms);
    spec_restart();

    if (live) {
        struct fart_fe_rx_config rc = { .profile = set.profile, .block = set.fe_block };
        const uint32_t arena = (uint32_t)__fe_arena_start;
        const uint32_t arena_end = (uint32_t)__fe_arena_end & ~31u;
        const uint32_t room_lo = (arena + (uint32_t)fart_fe_mem_size(&rc) + 31u) & ~31u;
        const bool tcm_fits = room_lo <= arena_end && arena_end - room_lo >= TCM_RING_BYTES;
        ring = ctrl->ring == LINHT_M33_RING_AUTO ?
                   (tcm_fits ? LINHT_M33_RING_TCM : LINHT_M33_RING_OCRAM) :
                   ctrl->ring;
        if (ring == LINHT_M33_RING_TCM) {
            if (!tcm_fits)
                return fail(out, LINHT_M33_ERR_MEMORY, "no room for the TCM ring");
            *ring_addr = arena_end - TCM_RING_BYTES;
            *ring_bytes = TCM_RING_BYTES;
        } else if (ring == LINHT_M33_RING_OCRAM) {
            *ring_addr = OCRAM_RING;
            *ring_bytes = OCRAM_RING_BYTES;
        } else {
            return fail(out, LINHT_M33_ERR_CONFIG, "unknown ring place");
        }
        ring_frames = *ring_bytes / 8u;
    }
    int n = receiver_make(out);
    if (n)
        return n;
    /* the networks of the NPU that the A55 placed before the run */
    if ((n = npu_load(out)) != 0) {
        char msg[80];
        memcpy(msg, out, (size_t)n < sizeof(msg) - 1u ? (size_t)n : sizeof(msg) - 1u);
        msg[(size_t)n < sizeof(msg) - 1u ? (size_t)n : sizeof(msg) - 1u] = '\0';
        return fail(out, LINHT_M33_ERR_NPU, msg);
    }
    /* cycles of one block at the profile rate */
    budget = (uint32_t)(((uint64_t)clk_now * block_len * decim) / rate);

    struct fart_fe_rec r;
    memset(&r, 0, sizeof(r));
    r.type = FART_FE_REC_INFO;
    r.u.info.start_index = frame0;
    r.u.info.sample_rate = set.sample_rate;
    r.u.info.block_len = block_len;
    r.u.info.radio_rate = rate;
    up_put(&r, NULL);
    return 0;
}

FART_COLD static int finish(char *out)
{
    if (up_abort && !err)
        err = LINHT_M33_ERR_EVENTS;
    stack_used = stack_depth();
    state = err ? LINHT_M33_ERROR : LINHT_M33_DONE;
    publish();
    return summary(out);
}

/* every 100 ms: the clock and the status page; 1 when the A55 asks to stop */
static int tick_100ms(void)
{
    uint32_t clk = fw_clock();
    if (clk != clk_now) {
        clk_changes++;
        clk_now = clk;
    }
    publish();
    return ctrl->stop != 0u;
}

/* n frames of frames_buf through cond, in periods of PERIOD frames, the
 * periods around a burst muted. */
static void run_cond(uint32_t n)
{
    for (uint32_t o = 0; o < n; o += PERIOD) {
        uint32_t p = n - o < PERIOD ? n - o : PERIOD;
        down_between();
        /* the mute window belongs to the TX tick */
        const uint32_t mask = __get_PRIMASK();
        __disable_irq();
        const bool mute = ctrl->rx_hold != 0u || tx_mute(frames_done + o, p);
        __set_PRIMASK(mask);
        (void)fart_fe_cond_period(cond, frames_buf + 2u * o, p, mute, true, on_block, NULL);
    }
    frames_done += n;
}

/* ------------------------------------------------------------------ TX tick */

static const volatile uint32_t *rx_ring;   /* live: the eDMA ring */
static uint32_t rx_mask;

/* The new frames of the eDMA ring through cond, whole periods, one request
 * of the eDMA (4 frames) behind the channel */
static void intake(uint64_t prod)
{
    prod = prod > 4u ? prod - 4u : 0u;
    uint64_t avail = prod - frames_done;
    if (avail > backlog_max)
        backlog_max = (uint32_t)avail;
    if (avail > ring_frames - ring_frames / 8u) {
        overruns++;
        run_msg = "cond fell behind the eDMA";
        run_err = LINHT_M33_ERR_OVERRUN;
        return;
    }
    while (avail >= PERIOD && !up_abort) {
        uint32_t n = avail > CHUNK ? CHUNK : (uint32_t)avail;
        n -= n % PERIOD;
        uint32_t k = (uint32_t)(frames_done & rx_mask);
        for (uint32_t i = 0; i < n; i++) {
            frames_buf[2u * i] = (int32_t)rx_ring[2u * k];
            frames_buf[2u * i + 1u] = (int32_t)rx_ring[2u * k + 1u];
            k = (k + 1u) & rx_mask;
        }
        /* the raw frames, also those that cond mutes around a burst */
        m33_obs_rx(&fw_obs, frames_done, frames_buf, n);
        run_cond(n);
        avail -= n;
    }
}

/*
 * SysTick, TICK_HZ: the clock pair every 1 ms, and in a live run the TX
 * and TICK records and the transmitter. It pends the intake when a period
 * of frames is in.
 */
void run_systick(void)
{
    const uint32_t c0 = DWT->CYCCNT;
    if (ticks++ % (TICK_HZ / 1000u) == 0u)
        clock_pair();
    if (!live_on || run_err)
        return;
    uint64_t now = sai_ring_frames();
    static uint64_t last;
    if (now - last > 32u)
        tick_merged++;
    last = now;
    if (!sai_ring_running() || sai_ring_dma_es() != 0u) {
        run_msg = "eDMA error or SAI1 clock gone";
        run_err = LINHT_M33_ERR_DMA;
        return;
    }
    const uint32_t dh = ctrl->dn_head;
    if (dh != dn_seen) {
        /* frames from the A55's write of the records to their read */
        const int32_t d = (int32_t)((uint32_t)now - ctrl->dn_frame);
        const uint32_t f = d > 0 ? (uint32_t)d : 0u;
        tread_sum += f;
        tread_n++;
        if (f > tread_max)
            tread_max = f;
        dn_seen = dh;
    }
    /* One call of txcond costs about 0.3 ms with the reads and writes of
     * the shared DDR, so a burst ahead of the air is converted only in
     * every fourth tick, which leaves the intake its gaps. */
    uint32_t e = down_pass(now, tx_urgent(now) || ticks % 4u == 0u ? IN_BETWEEN : 0u);
    if (e) {
        run_err = e;
        return;
    }
    tx_poll(now);
    if (now >= frames_done + PERIOD + 4u)
        SCB->ICSR = SCB_ICSR_PENDSVSET_Msk;
    const uint32_t dt = DWT->CYCCNT - c0;
    cyc_tick += dt;
    if (dt > isr_tick_max)
        isr_tick_max = dt;
    isr_cyc_tick = isr_cyc_tick + dt;
}


/* PendSV: the intake of a live run and the TXDONE records */
void PendSV_Handler(void)
{
    if (!live_on)
        return;
    const uint32_t c0 = DWT->CYCCNT, t0 = isr_cyc_tick;
#ifdef FART_M33_RACE_HUNT
    hunt_wait(100u);
#endif
    while (txdone_tail != txdone_head) {
        __DMB();
        txdone_put(&txdone_box[txdone_tail % TXDONE_N]);
        __DMB();
        txdone_tail = txdone_tail + 1u;
    }
    if (!run_err)
        intake(sai_ring_frames());
    const uint32_t el = DWT->CYCCNT - c0, td = isr_cyc_tick - t0;
    const uint32_t dt = el > td ? el - td : 0u;
    cyc_intake += dt;
    if (dt > isr_intake_max)
        isr_intake_max = dt;
    isr_cyc_intake = isr_cyc_intake + dt;
}

/* ------------------------------------------------------------------ runs */

__attribute__((noinline)) static int replay(char *out)
{
    const uint32_t cs = DWT->CYCCNT;
    fw_cold_cache(true);
    int e = setup(out, false, NULL, NULL);
    fw_cold_cache(false);
    cyc_setup = DWT->CYCCNT - cs;
    if (e)
        return e;
    const uint32_t rate = ctrl->rate, total = ctrl->replay_total;
    cnt0 = fw_cntcv();
    state = LINHT_M33_REPLAY;
    publish();

    const uint64_t end = ctrl->duration_ms ?
                             cnt0 + (uint64_t)ctrl->duration_ms * (FW_CNT_HZ / 1000u) : 0u;
    uint64_t next_pub = cnt0 + FW_CNT_HZ / 10u, head = 0;
    uint32_t c_prev = DWT->CYCCNT;
    bool did = true, starved = false;
    for (;;) {
        uint32_t c0 = DWT->CYCCNT;
        cyc_total += c0 - c_prev;
        if (!did)
            cyc_idle += c0 - c_prev;
        c_prev = c0;
        did = false;

        uint64_t now = fw_cntcv();
        uint64_t paced = ((now - cnt0) * rate) / FW_CNT_HZ;
        if (paced > total)
            paced = total;
        if (!run_err)
            run_err = down_pass(paced, TX_PER_PASS);
        if (run_err)
            return fail(out, run_err, run_msg);
        if (settings_pending && (e = settings_take_cached(out)) != 0)
            return e;
        tx_poll(paced);
        if (head < paced)
            head = ctrl->replay_head;
        uint64_t prod = paced;
        if (head < paced) {
            prod = head;
            if (!starved)
                underruns++;
            starved = true;
        } else {
            starved = false;
        }
        uint64_t avail = prod - frames_done;
        if (avail > backlog_max)
            backlog_max = (uint32_t)avail;
        uint32_t n = avail > CHUNK ? CHUNK : (uint32_t)avail;
        bool last = prod == total && frames_done + n == total;
        if (!last)
            n -= n % PERIOD;
        if (n) {
            uint32_t k = (uint32_t)(frames_done & (LINHT_M33_REPLAY_FRAMES - 1u));
            for (uint32_t i = 0; i < n; i++) {
                frames_buf[2u * i] = (int32_t)replay_ring[2u * k];
                frames_buf[2u * i + 1u] = (int32_t)replay_ring[2u * k + 1u];
                k = (k + 1u) & (LINHT_M33_REPLAY_FRAMES - 1u);
            }
            run_cond(n);
            did = true;
        }
        if (run_err)
            return fail(out, run_err, run_msg);
        if (last || up_abort)
            break;
        if (now >= next_pub) {
            next_pub = now + FW_CNT_HZ / 10u;
            if (tick_100ms())
                break;
        }
        if (end && now >= end)
            break;
    }
    return finish(out);
}

/*
 * The frames of the eDMA ring through cond as they come (the TX tick),
 * and the blocks of the queue through the receiver (here, in thread
 * mode).
 */
__attribute__((noinline)) static int live(char *out)
{
    uint32_t ring_addr = 0, ring_bytes = 0;
    const uint32_t cs = DWT->CYCCNT;
    fw_cold_cache(true);
    int e = setup(out, true, &ring_addr, &ring_bytes);
    fw_cold_cache(false);
    cyc_setup = DWT->CYCCNT - cs;
    if (e)
        return e;
    char why[96];
    int wn = sai_ring_start(ring_addr, ring_bytes,
                            live_tx ? LINHT_M33_SHM_BASE + LINHT_M33_TX_OFF : 0u,
                            LINHT_M33_TX_FRAMES * 8u, why);
    if (wn > 0) {
        why[wn] = '\0';
        return fail(out, LINHT_M33_ERR_SAI, why);
    }
    rx_ring = (const volatile uint32_t *)ring_addr;
    rx_mask = ring_frames - 1u;
    cnt0 = sai_ring_start_cnt();
    state = LINHT_M33_LIVE;
    ev_ring = &evr;
    publish();
    __DMB();
    live_on = true;

    const uint64_t end = ctrl->duration_ms ?
                             fw_cntcv() + (uint64_t)ctrl->duration_ms * (FW_CNT_HZ / 1000u) : 0u;
    uint64_t next_pub = fw_cntcv() + FW_CNT_HZ / 10u;
    uint32_t c_prev = DWT->CYCCNT, i_prev = isr_cyc();
    bool did = true;
    for (;;) {
        /* cycles of this context and of the TX tick in its passes */
        uint32_t c0 = DWT->CYCCNT, i0 = isr_cyc();
        cyc_total += c0 - c_prev;
        /* a handler counts its cycles when it ends, so those of one that
         * began before this pass can exceed the pass */
        if (!did && c0 - c_prev > i0 - i_prev)
            cyc_idle += (c0 - c_prev) - (i0 - i_prev);
        c_prev = c0;
        i_prev = i0;
        did = false;

        if (rxq_tail != rxq_head) {
            receive_queue(rxq_head);
            did = true;
        }
        if (obs_step())
            did = true;
        if (settings_pending) {
            if ((e = settings_take_cached(out)) != 0)
                break;
            did = true;
        }
        if (run_err || up_abort)
            break;
        uint64_t now = fw_cntcv();
        if (now >= next_pub) {
            next_pub = now + FW_CNT_HZ / 10u;
            if (tick_100ms())
                break;
        }
        if (end && now >= end)
            break;
    }
    live_on = false;
    __DMB();
    sai_ring_stop();
    if (e)
        return e;
    if (run_err) {
        if (run_err == LINHT_M33_ERR_OVERRUN || run_err == LINHT_M33_ERR_DMA)
            err = run_err;
        else
            return fail(out, run_err, run_msg);
    }
    return finish(out);
}

/* The commands of a run, or -1 for another command */
FART_COLD int run_command(const char *cmd, char *out)
{
    if (strcmp(cmd, "live") == 0)
        return live(out);
    if (strcmp(cmd, "replay") == 0)
        return replay(out);
    if (strcmp(cmd, "status") == 0)
        return summary(out);
    return -1;
}
