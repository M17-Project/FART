/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The transmitter of the firmware: the bursts of the TX records of
 * fart/fe_proto.h through the stage txcond into the TX ring of the shared
 * region, which eDMA1 channel 21 sends to SAI1 frame by frame (sai_ring.c).
 *
 * Both rings of SAI1 start together and run on one clock, so frame f of
 * the run leaves the transmitter when frame f of the receiver comes in (to
 * a few frames of the FIFOs). The TX ring holds frame f at f mod
 * LINHT_M33_TX_FRAMES, zeros outside a burst. A burst with the start
 * index s (samples of the station) begins at the frame frame0 + s decim,
 * where frame0 is the frame of station sample 0 (run.c: the first DC
 * estimate of cond is not delivered). A burst that comes too late for
 * its start, or that would overlap the previous one, starts at the first
 * frame that the eDMA has not taken yet, and its TXDONE says by how much.
 * A burst is placed when its first 64 samples are converted, against the
 * frame that the eDMA reads next, and its first frame goes to the A55 at
 * once in the start report of the status page (run.c), so that the A55
 * keys the T/R switch for the frames where the burst really goes.
 * A burst that follows one still on air starts after it, unless only the
 * tail of the interpolator of that one is left, which is added to it.
 *
 * The converted frames are written as far ahead as the ring allows. A
 * burst waits for room when it is longer than the ring, and the frames
 * that the eDMA took are set to zero again behind it. A TICK record
 * without the flag TX ends the open burst at once (CUT).
 *
 * The receiver is muted from tx_lead frames before the first frame of a
 * burst to tx_after frames after its last one (run.c asks tx_mute() for
 * each period of cond). The T/R switch belongs to the A55, which keys it
 * at the same times through the RF path helper.
 *
 * A live burst that the A55 asked to observe (an OBSERVE record before
 * it, m33_obs.h) gives fw_obs of run.c its start, its first frame, the
 * frames as they go into the TX ring and its end or cut.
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

#define NF       LINHT_M33_TX_FRAMES
/* Frames ahead of the receiver that the eDMA may have taken: the
 * transmit FIFO (watermark 24 words, 12 to 16 frames) and the age of the
 * frame count. For the end of a cut burst and the room in the ring. */
#define MARGIN   48u
/* A live burst is placed after its first 64 samples are converted, at
 * the frame that eDMA channel 21 reads next plus this: one request of the
 * FIFO (4 frames) and the write of the first frames. tx_head_lost counts
 * a burst whose first frame the eDMA had read before it was written. */
#define PLACE_MARGIN 8u
#define TX_AHEAD 1024u /* frames converted ahead of the eDMA at most, 8 ms */
#define TX_SOON  256u  /* below this many frames ahead the TX tick converts in
                        * every tick, above it in every fourth */
#define IN_MAX   64u   /* samples of one call of txcond */

static volatile uint32_t *const tx_ring =
    (volatile uint32_t *)(LINHT_M33_SHM_BASE + LINHT_M33_TX_OFF);

struct txw {
    fart_cf32_t in[IN_MAX];
    int32_t out[2u * IN_MAX * 8u];
};

static struct {
    bool live;               /* the TX ring is sent */
    fart_fe_txcond_t *txc;
    struct txw *w;
    uint32_t decim, lead, after;
    uint64_t frame0;
    /* the burst */
    bool on, last;
    bool placed;             /* f_start is final */
    uint32_t id, cut_id;
    bool cut_valid;
    uint64_t start;          /* station index of its first sample, as sent */
    uint64_t f_start, f_next, f_end;
    uint32_t taken;          /* station samples of the burst taken */
    uint32_t late;           /* station samples */
    uint32_t rec_off;        /* samples of the current record taken */
    bool rec_on;             /* the current record is begun */
    /* mute */
    uint64_t m_lo, m_hi, m_prev_hi;
    /* frames to clear behind the eDMA */
    uint64_t z_lo, z_hi;
    uint64_t written_end;    /* end of the frames of the last burst */
    uint64_t add_end;        /* frames before it are added to the last burst */
} t;

static uint32_t st_bursts, st_cut, st_late, st_waits, st_head_lost;
static int64_t st_slack_sum;
static int32_t st_slack_min;
static uint64_t st_cyc;

FART_COLD size_t tx_mem_size(uint32_t decim)
{
    struct fart_fe_txcond_config tc;
    fart_fe_txcond_stream(&tc, decim, IN_MAX, 0.5f, false);
    return sizeof(struct txw) + fart_fe_txcond_mem_size(&tc) + 16u;
}

FART_COLD int tx_setup(void *mem, size_t size, bool live, uint32_t decim, float level, bool conj,
             uint32_t lead, uint32_t after, uint64_t frame0)
{
    struct fart_fe_txcond_config tc;
    memset(&t, 0, sizeof(t));
    st_bursts = st_cut = st_late = st_waits = st_head_lost = 0;
    st_slack_sum = 0;
    st_slack_min = INT32_MAX;
    st_cyc = 0;
    if (decim > 8u || size < tx_mem_size(decim))
        return -1;
    fart_fe_txcond_stream(&tc, decim, IN_MAX, level, conj);
    t.w = mem;
    uint8_t *p = (uint8_t *)mem + ((sizeof(struct txw) + 15u) & ~15u);
    t.txc = fart_fe_txcond_init(p, fart_fe_txcond_mem_size(&tc), &tc);
    if (!t.txc)
        return -1;
    t.live = live;
    t.decim = decim;
    t.lead = lead;
    t.after = after;
    t.frame0 = frame0;
    if (live)
        for (uint32_t i = 0; i < 2u * NF; i++)
            tx_ring[i] = 0;
    return 0;
}

uint64_t tx_cycles(void)
{
    return st_cyc;
}

void tx_slack(int32_t *min, int32_t *mean)
{
    *min = st_bursts ? st_slack_min : 0;
    *mean = st_bursts ? (int32_t)(st_slack_sum / st_bursts) : 0;
}

uint32_t tx_head_lost(void)
{
    return st_head_lost;
}

void tx_stats(uint32_t *bursts, uint32_t *cut, uint32_t *late, uint32_t *waits)
{
    *bursts = st_bursts;
    *cut = st_cut;
    *late = st_late;
    *waits = st_waits;
}

static int32_t sat_add(uint32_t a, int32_t b)
{
    int64_t s = (int64_t)(int32_t)a + b;
    return s > INT32_MAX ? INT32_MAX : s < INT32_MIN ? INT32_MIN : (int32_t)s;
}

/* The frames x from frame f on into the TX ring; x keeps what went in
 * (with the tail of the last burst added), which an observation copies. */
static void put_frames(uint64_t f, int32_t *x, uint32_t n)
{
    const uint64_t f0 = f;
    for (uint32_t i = 0; i < n; i++, f++) {
        uint32_t k = (uint32_t)(f & (NF - 1u));
        if (f < t.add_end) {
            x[2u * i] = sat_add(tx_ring[2u * k], x[2u * i]);
            x[2u * i + 1u] = sat_add(tx_ring[2u * k + 1u], x[2u * i + 1u]);
        }
        tx_ring[2u * k] = (uint32_t)x[2u * i];
        tx_ring[2u * k + 1u] = (uint32_t)x[2u * i + 1u];
    }
    m33_obs_tx(&fw_obs, f0, x, n);
}

static void zero_frames(uint64_t from, uint64_t to)
{
    for (uint64_t f = from; f < to; f++) {
        uint32_t k = (uint32_t)(f & (NF - 1u));
        tx_ring[2u * k] = 0;
        tx_ring[2u * k + 1u] = 0;
    }
}

static void done(uint8_t status, uint32_t sent)
{
    struct fart_fe_txdone_rec d;
    memset(&d, 0, sizeof(d));
    d.start = (t.f_start - t.frame0) / t.decim;
    d.burst = t.id;
    d.sent = sent;
    d.late = t.late;
    d.status = status;
    run_txdone(&d);
    t.on = false;
    if (t.m_hi > t.m_prev_hi)
        t.m_prev_hi = t.m_hi;
}

/* End the open burst at once: frames from the first one the eDMA has
 * not taken on are zeros again. */
static void cut(uint64_t now)
{
    uint64_t from = now + MARGIN;
    if (from < t.f_start)
        from = t.f_start;
    if (from < t.f_next)
        zero_frames(from, t.f_next);
    t.f_end = from < t.f_next ? from : t.f_next;
    t.m_hi = t.f_end + t.after;
    t.written_end = t.f_end;
    t.cut_id = t.id;
    t.cut_valid = true;
    st_cut++;
    if (t.live && fw_obs.burst == t.id)
        m33_obs_end(&fw_obs, true);
    done(FART_FE_TXDONE_CUT, (uint32_t)((t.f_end - t.f_start) / t.decim));
}

/* Room in the TX ring for frames up to (not including) this one: a
 * ring ahead of the eDMA, and no frame over one that is not clear yet. */
static uint64_t room_end(uint64_t now)
{
    uint64_t a = now + NF - MARGIN;
    uint64_t b = (t.z_lo < t.z_hi ? t.z_lo : now) + NF;
    return a < b ? a : b;
}

/* The first frame of the burst, once its first samples are converted:
 * the start of the records, or the first frame that the eDMA has not
 * read (live: from the address of channel 21 now, else now and MARGIN)
 * and that is free of the burst before it. */
static void place(uint64_t now)
{
    uint64_t earliest = t.live ? sai_ring_tx_frames() + PLACE_MARGIN : now + MARGIN;
    const int64_t slack = (int64_t)t.f_start - (int64_t)earliest;
    st_slack_sum += slack;
    if (slack < st_slack_min)
        st_slack_min = (int32_t)slack;
    /* A burst right behind the last one: the tail of the interpolator of
     * the last one is added to the first frames of this one, as in the
     * stream of the ALSA backend. Without that the burst moved by the
     * tail, a quarter of the bursts of a ping at profile 3 by 2 samples.
     * A burst that would overlap more waits for the end of the last one. */
    if (t.written_end > t.f_start) {
        if (t.written_end - t.f_start <= 2u * FART_FE_STREAM_FIR_M * t.decim &&
            t.f_start >= earliest)
            t.add_end = t.written_end;
        else if (earliest < t.written_end)
            earliest = t.written_end;
    }
    if (t.f_start < earliest) {
        uint64_t d = earliest - t.f_start;
        t.late = (uint32_t)((d + t.decim - 1u) / t.decim);
        t.f_start += (uint64_t)t.late * t.decim;
        st_late++;
    }
    /* the place is final now: the A55 keys the T/R switch for it */
    run_txstart(t.id, t.f_start);
    if (t.live)
        m33_obs_place(&fw_obs, t.f_start);
    t.f_next = t.f_start;
    t.m_lo = t.f_start > t.lead ? t.f_start - t.lead : 0;
    t.placed = true;
}

int tx_record(const struct fart_fe_tx_rec *r, const volatile uint32_t *ring, uint32_t size,
              uint32_t data_pos, uint64_t now, uint32_t max)
{
    if (r->form != FART_FE_TX_CF32)
        return -1;
    if (r->flags & FART_FE_TX_FIRST && !t.rec_on) {
        /* The station is done with a burst at its end, which the eDMA
         * sends tx_delay later: a burst whose last part is in the ring
         * goes out whole before the new one, one that is not is given
         * up. */
        if (t.on && t.last)
            done(FART_FE_TXDONE_COMPLETE, t.taken);
        else if (t.on)
            cut(now);
        t.on = true;
        t.last = false;
        t.placed = false;
        t.id = r->burst;
        t.cut_valid = false;
        t.start = r->start;
        t.f_start = t.frame0 + r->start * t.decim;
        t.f_next = t.f_start;
        t.late = 0;
        t.add_end = 0;
        t.taken = 0;
        /* muted from the planned start until the place is known */
        t.m_lo = t.f_start > t.lead ? t.f_start - t.lead : 0;
        t.m_hi = UINT64_MAX;
        st_bursts++;
        if (t.live)
            m33_obs_begin(&fw_obs, t.id);
        fart_fe_txcond_start(t.txc);
    }
    if (!t.on || r->burst != t.id) {
        /* a part of a burst that was cut: dropped */
        t.rec_on = false;
        t.rec_off = 0;
        return 1;
    }
    if (r->offset != t.taken - t.rec_off)
        return -1;
    t.rec_on = true;
    uint32_t pass = 0;
    const uint32_t c0 = DWT->CYCCNT;
    while (t.rec_off < r->n) {
        uint32_t k = r->n - t.rec_off < IN_MAX ? r->n - t.rec_off : IN_MAX;
        /* a burst that is placed and far enough ahead of the eDMA waits,
         * so that the TX tick converts about at the rate of the air and
         * leaves the rest of the M33 to the intake and the receiver */
        if (t.live && t.placed && t.f_next > now + TX_AHEAD) {
            st_cyc += DWT->CYCCNT - c0;
            return 0;
        }
        if (t.live && t.f_next + (uint64_t)k * t.decim > room_end(now)) {
            st_waits++;
            st_cyc += DWT->CYCCNT - c0;
            return 0;
        }
        if (pass >= max) {
            st_cyc += DWT->CYCCNT - c0;
            return 0;
        }
        pass += k;
        linht_m33_ring_get(ring, size, data_pos + t.rec_off * (uint32_t)sizeof(fart_cf32_t),
                           t.w->in, k * (uint32_t)sizeof(fart_cf32_t));
        size_t nf = fart_fe_txcond_run(t.txc, t.w->in, k, t.w->out);
        if (!t.placed) {
            place(now);
            /* has the eDMA read past the first frame already? Then
             * zeros went out in place of the head of the burst. */
            if (t.live && sai_ring_tx_frames() > t.f_start)
                st_head_lost++;
        }
        if (t.live)
            put_frames(t.f_next, t.w->out, (uint32_t)nf);
        t.f_next += nf;
        t.rec_off += k;
        t.taken += k;
    }
    st_cyc += DWT->CYCCNT - c0;
    t.rec_off = 0;
    t.rec_on = false;
    if (t.f_next > t.z_hi)
        t.z_hi = t.f_next;
    if (r->flags & FART_FE_TX_LAST) {
        if (!t.placed)
            place(now); /* a burst without samples */
        size_t nf = fart_fe_txcond_end(t.txc, t.w->out);
        if (t.live)
            put_frames(t.f_next, t.w->out, (uint32_t)nf);
        t.f_next += nf;
        if (t.f_next > t.z_hi)
            t.z_hi = t.f_next;
        t.last = true;
        t.f_end = t.f_next;
        t.written_end = t.f_end;
        t.m_hi = t.f_end + t.after;
        if (t.live && fw_obs.burst == t.id)
            m33_obs_end(&fw_obs, false);
    }
    return 1;
}

void tx_tick(const struct fart_fe_tick_rec *k, uint64_t now)
{
    if (!(k->flags & FART_FE_TICK_TX) && t.on)
        cut(now);
}

void tx_poll(uint64_t now)
{
    uint64_t lim = t.z_hi < now ? t.z_hi : now;
    if (t.z_lo < lim) {
        if (t.live)
            zero_frames(t.z_lo, lim);
        t.z_lo = lim;
    }
    if (t.z_lo >= t.z_hi)
        t.z_lo = t.z_hi = now; /* nothing to clear */
    if (t.on && t.last && now >= t.f_end)
        done(FART_FE_TXDONE_COMPLETE, t.taken);
}

/* The open burst needs its next samples soon: not yet placed, or its
 * converted frames less than TX_SOON ahead of the eDMA */
bool tx_urgent(uint64_t now)
{
    return t.on && (!t.placed || t.f_next < now + TX_SOON);
}

bool tx_mute(uint64_t f0, uint32_t n)
{
    if (f0 < t.m_prev_hi)
        return true;
    return t.on && f0 + n > t.m_lo && f0 < t.m_hi;
}
