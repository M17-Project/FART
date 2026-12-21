/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The sample path of the backend linht-m33 (radio_m33.c) against a
 * simulated firmware on a simulated region: a thread plays the M33 with
 * the protocol of m33_shm.h (the "info" answer, the control page, the
 * settings as the first down record, INFO, events and BLOCK records in
 * real time with doorbells, the clock pair, TXDONE), and an RPMsg
 * endpoint is a socket pair of packets. As the firmware with its receiver
 * behind the intake, the simulated one writes the events into the event
 * ring 1 to 7 blocks after the BLOCK record of their block, and the
 * blocks in between with the flag LAG.
 *
 * Checked: open refuses a missing device and a firmware of another
 * layout; the events and blocks arrive in order with their data, power
 * and flags, a block with LAG counts as busy; a burst reaches the firmware as TX records with its start
 * index plus the delay, the RF path is keyed not before the lead time
 * ahead of the first sample and released not before the last one; a
 * burst handed over late reaches the firmware with a start one lead of
 * the keyer after the hand-over; the firmware places a burst as tx.c
 * does and reports its first frame, which tx_moved gives as the move of
 * the burst, and the RF path is released only
 * after the end of the burst where the firmware put it, also when the
 * firmware read the burst so late that it moved it by more than its
 * length; a burst that the station ends early is cut by a TICK; new
 * settings reach
 * the firmware; the NPU networks of the folder npu_dir are in the table
 * of the region before the run starts; the stats carry the state of the run; close ends the run
 * and returns only after its reply, so that the M33 is quiet when
 * fart-mode stops it.
 *
 * Nothing here assumes that a thread runs in time. A loaded host may let
 * the station fall behind the clock of the firmware or the firmware behind
 * the station, so the test waits for what it checks (the down ring read by
 * the firmware, the RF path released) and compares a late start with the
 * clock read around the call.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "fart/fe_proto.h"
#include "m33_npu.h"
#include "m33_ring.h"
#include "m33_shm.h"
#include "otxcal.h"
#include "radio_m33.h"

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: ", \
    __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

#define RATE   125000u
#define SRATE  62500u
#define L      64u
#define D      (RATE / SRATE)
#define FRAME0 4096u     /* the firmware says where station sample 0 is */
#define FW_MARGIN 48u    /* frames, MARGIN of tx.c of the firmware */
#define KEY_LEAD  100u   /* frames, the lead of the keyer (800 us), which
                          * radio_m33.c takes as its lead when it is
                          * longer than FW_MARGIN */
#define FIR_M     10u    /* FART_FE_STREAM_FIR_M: the tail of txcond */
#define WAIT_US 10000000 /* how long a check waits for the other threads */

static uint8_t *region;
static int fw_sock;
static char fw_info[96];

#define FW_CTRL ((volatile struct linht_m33_ctrl *)(region + LINHT_M33_CTRL_OFF))
#define FW_STP  ((volatile struct linht_m33_status *)(region + LINHT_M33_STATUS_OFF))
#define UP   ((volatile uint32_t *)(region + LINHT_M33_UP_OFF))
#define EV   ((volatile uint32_t *)(region + LINHT_M33_EV_OFF))
#define DN   ((volatile uint32_t *)(region + LINHT_M33_DN_OFF))

/* what the firmware saw */
static struct {
    atomic_int settings, ticks, tx_records, txdone;
    _Atomic uint32_t src_burst, src; /* the last SOURCE record */
    uint64_t tx_start;        /* of the record */
    _Atomic uint64_t air_start; /* where the burst goes on air, as tx.c
                                   places it */
    _Atomic uint32_t fw_late;   /* station samples that it moved the burst */
    _Atomic uint64_t seen_f;    /* the frame when the first record was read */
    _Atomic int64_t hold_us;    /* > 0: take the next first record this
                                   much later, as a long pass of the M33 */
    uint32_t tx_n, tx_total, tx_flags, tx_burst, tx_bad;
    _Atomic uint8_t set_flags;  /* FART_FE_SET_* of the last settings */
    int64_t cnt0_us;          /* CLOCK_MONOTONIC of frame 0 */
    _Atomic int64_t reply_us; /* CLOCK_MONOTONIC of the last reply of a run */
    _Atomic uint64_t cnt0;    /* the counter at frame 0 */
    uint8_t last_flags;
    int npu_at_live;          /* networks in the table at "live", -1 none */
    /* the last OBSERVE record, the burst that it observes (the next one
     * that begins after it) and whether its OBS record is due */
    struct fart_fe_observe_rec obs_req;
    atomic_int observes;
    bool obs_armed, obs_bound, obs_due;
    uint32_t obs_burst;
    atomic_bool quiet;           /* no events, no busy blocks */
} fw;

static int64_t mono_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* ------------------------------------------------------------ firmware */

static uint32_t up_head, up_seq, ev_head, ev_seq_rec, kicks_sent, dn_tail;
static uint64_t written_end;  /* the frame after the last burst, as tx.c */
static int64_t hold_until;

/* the start report of m33_shm.h */
static void report(uint32_t burst, uint64_t frame)
{
    const uint32_t s = FW_STP->txs_seq + 1u;
    FW_STP->txs_seq = s;
    __sync_synchronize();
    FW_STP->txs_burst = burst;
    FW_STP->txs_frame = frame;
    __sync_synchronize();
    FW_STP->txs_seq = s + 1u;
}

static void up_put(struct fart_fe_rec *r, const void *data)
{
    uint8_t rec[FART_FE_PROTO_RECORD];
    fart_fe_proto_put(r, up_seq++, rec);
    while (linht_m33_ring_write(UP, LINHT_M33_UP_SIZE, &up_head, FW_CTRL->up_tail, rec, data,
                                r->len) != 0)
        usleep(100);
    __sync_synchronize();
    FW_STP->up_head = up_head;
}

static void ev_put(struct fart_fe_rec *r, const void *data)
{
    uint8_t rec[FART_FE_PROTO_RECORD];
    fart_fe_proto_put(r, ev_seq_rec++, rec);
    while (linht_m33_ring_write(EV, LINHT_M33_EV_SIZE, &ev_head, FW_CTRL->ev_tail, rec, data,
                                r->len) != 0)
        usleep(100);
    __sync_synchronize();
    FW_STP->ev_head = ev_head;
}

static void kick(void)
{
    if (kicks_sent != FW_CTRL->kicks_seen)
        return;
    kicks_sent++;
    FW_STP->kicks_sent = kicks_sent;
    (void)!send(fw_sock, "k", 1, 0);
}

static uint64_t frames_now(uint64_t cnt0)
{
    return (linht_m33_cnt() - cnt0) * RATE / LINHT_M33_CNT_HZ;
}

/* The TX records and the TICKs of the down ring. A first record is
 * placed as tx.c does it: a burst that comes too late for its start, or
 * that would overlap the burst before it by more than the tail of the
 * interpolator, goes out whole from the first frame that the eDMA has not
 * taken and that is free. Its first frame goes into the start report. */
static void down(uint64_t now)
{
    for (;;) {
        uint32_t head = FW_CTRL->dn_head;
        uint8_t rec[FART_FE_PROTO_RECORD];
        struct fart_fe_rec r;
        if (head - dn_tail < FART_FE_PROTO_RECORD)
            return;
        linht_m33_ring_get(DN, LINHT_M33_DN_SIZE, dn_tail, rec, sizeof(rec));
        if (fart_fe_proto_get(rec, &r) != 0 || head - dn_tail < linht_m33_ring_need(r.len)) {
            fw.tx_bad++;
            return;
        }
        if (r.type == FART_FE_REC_SETTINGS) {
            fw.set_flags = r.u.settings.flags;
            fw.settings++;
        } else if (r.type == FART_FE_REC_TICK) {
            fw.ticks++;
        } else if (r.type == FART_FE_REC_SOURCE) {
            fw.src_burst = r.u.source.burst;
            fw.src = r.u.source.src;
        } else if (r.type == FART_FE_REC_OBSERVE) {
            if (r.len != 0)
                fw.tx_bad++;
            fw.obs_req = r.u.observe;
            fw.obs_armed = true;
            fw.observes++;
        } else if (r.type == FART_FE_REC_TX) {
            if ((r.u.tx.flags & FART_FE_TX_FIRST) && fw.obs_armed) {
                fw.obs_armed = false;
                fw.obs_bound = true;
                fw.obs_burst = r.u.tx.burst;
            }
            if ((r.u.tx.flags & FART_FE_TX_LAST) && fw.obs_bound &&
                fw.obs_burst == r.u.tx.burst) {
                fw.obs_bound = false;
                fw.obs_due = true;
            }
            if (r.u.tx.flags & FART_FE_TX_FIRST) {
                if (fw.hold_us > 0) {
                    if (!hold_until)
                        hold_until = mono_us() + fw.hold_us;
                    if (mono_us() < hold_until)
                        return;
                    hold_until = 0;
                    fw.hold_us = 0;
                }
                fw.tx_start = r.u.tx.start;
                uint64_t f = FRAME0 + r.u.tx.start * D;
                uint64_t earliest = now + FW_MARGIN;
                uint32_t late = 0;
                if (written_end > f && !(written_end - f <= 2u * FIR_M * D && f >= earliest) &&
                    earliest < written_end)
                    earliest = written_end;
                if (f < earliest) {
                    late = (uint32_t)((earliest - f + D - 1u) / D);
                    f += (uint64_t)late * D;
                }
                report(r.u.tx.burst, f);
                fw.air_start = (f - FRAME0) / D;
                fw.fw_late = late;
                fw.seen_f = now;
                fw.tx_n = 0;
                fw.tx_flags = 0;
                fw.tx_burst = r.u.tx.burst;
            }
            /* the samples: k + 1 + i j of the burst */
            for (uint32_t i = 0; i < r.u.tx.n; i++) {
                float v[2];
                linht_m33_ring_get(DN, LINHT_M33_DN_SIZE,
                                   dn_tail + FART_FE_PROTO_RECORD + 8u * i, v, 8);
                if (v[0] != (float)(r.u.tx.offset + i) || v[1] != 1.0f)
                    fw.tx_bad++;
            }
            if (r.u.tx.offset != fw.tx_n)
                fw.tx_bad++;
            fw.tx_n += r.u.tx.n;
            fw.tx_total = r.u.tx.total;
            fw.tx_flags |= r.u.tx.flags;
            fw.tx_records++;
        } else {
            fw.tx_bad++;
        }
        dn_tail += linht_m33_ring_need(r.len);
        __sync_synchronize();  /* what was seen before the record is gone */
        FW_STP->dn_tail = dn_tail;
    }
}

static void run(void)
{
    uint8_t rec[FART_FE_PROTO_RECORD];
    struct fart_fe_rec r;
    uint8_t data[64];
    static fart_cf32_t iq[L];

    const volatile struct linht_m33_npu_table *nt =
        (const volatile struct linht_m33_npu_table *)(region + LINHT_M33_NPU_TABLE_OFF);
    fw.npu_at_live = nt->magic == LINHT_M33_NPU_MAGIC ? (int)nt->count : -1;
    up_head = up_seq = ev_head = ev_seq_rec = kicks_sent = 0;
    written_end = 0;
    hold_until = 0;
    FW_STP->txs_seq = 0;
    FW_STP->txs_burst = 0;
    FW_STP->txs_frame = 0;
    FW_STP->up_head = 0;
    FW_STP->ev_head = 0;
    FW_STP->kicks_sent = 0;
    linht_m33_ring_get(DN, LINHT_M33_DN_SIZE, 0, rec, sizeof(rec));
    if (FW_CTRL->magic != LINHT_M33_MAGIC || FW_CTRL->rate != RATE ||
        fart_fe_proto_get(rec, &r) != 0 || r.type != FART_FE_REC_SETTINGS ||
        r.u.settings.sample_rate != SRATE || r.u.settings.block_len != L) {
        (void)!send(fw_sock, "error bad run", 13, 0);
        return;
    }
    fw.settings++;
    fw.set_flags = r.u.settings.flags;
    dn_tail = FART_FE_PROTO_RECORD;
    FW_STP->dn_tail = dn_tail;
    memset(&r, 0, sizeof(r));
    r.type = FART_FE_REC_INFO;
    r.u.info.start_index = FRAME0;
    r.u.info.sample_rate = SRATE;
    r.u.info.block_len = L;
    r.u.info.radio_rate = RATE;
    const uint64_t cnt0 = linht_m33_cnt();
    fw.cnt0 = cnt0;
    fw.cnt0_us = mono_us();
    /* The clock pair once: this clock does not drift, and a pair written
     * in every pass could leave tick_seq odd for as long as the host keeps
     * this thread off the CPU. */
    FW_STP->tick_seq = 1;
    __sync_synchronize();
    FW_STP->tick_frames = 0;
    FW_STP->tick_cnt = cnt0;
    __sync_synchronize();
    FW_STP->tick_seq = 2;
    up_put(&r, NULL);
    FW_STP->tx_head_lost = 3;  /* reaches the stats */
    FW_STP->magic = LINHT_M33_MAGIC;
    FW_STP->state = LINHT_M33_LIVE;

    uint64_t k = 0, tx_end = 0;
    fw.tx_flags = 0;
    uint32_t ev_seq = 0;
    /* the event of block k leaves after the BLOCK record of block
     * k + 1 + (k / 8) % 7 */
    uint64_t ev_due = 0, ev_block = 0;
    bool ev_wait = false;
    bool tx_pending = false;
    while (!FW_CTRL->stop) {
        const uint64_t f = frames_now(cnt0);
        uint32_t before = fw.tx_records;
        down(f);
        if (fw.obs_due) {
            /* the result of m33_obs: here the pair of the request as the
             * residual and the middle of the window as the delay */
            memset(&r, 0, sizeof(r));
            r.type = FART_FE_REC_OBS;
            r.u.obs.burst = fw.obs_burst;
            r.u.obs.start = fw.air_start;
            r.u.obs.status = FART_FE_OBS_DONE;
            r.u.obs.kind = fw.obs_req.kind;
            r.u.obs.lag = (fw.obs_req.lag_min + fw.obs_req.lag_max) / 2;
            r.u.obs.n = 640;
            r.u.obs.peak = 0.25f;
            r.u.obs.v.txdc.residual_i = fw.obs_req.pair_i;
            r.u.obs.v.txdc.residual_q = fw.obs_req.pair_q;
            ev_put(&r, NULL);
            fw.obs_due = false;
        }
        if (fw.tx_records != (int)before && (fw.tx_flags & FART_FE_TX_LAST) && !tx_pending) {
            tx_pending = true;
            tx_end = FRAME0 + (fw.air_start + fw.tx_total + 2u * FIR_M) * D;
            written_end = tx_end;
        }
        if (tx_pending && f >= tx_end) {
            memset(&r, 0, sizeof(r));
            r.type = FART_FE_REC_TXDONE;
            r.u.txdone.start = fw.air_start;
            r.u.txdone.burst = fw.tx_burst;
            r.u.txdone.sent = fw.tx_total;
            r.u.txdone.late = fw.fw_late;
            up_put(&r, NULL);
            fw.txdone++;
            tx_pending = false;
        }
        while (FRAME0 + (k + 1) * L * D <= f) {
            if (ev_wait && k == ev_due) {
                ev_wait = false;
                struct fart_fe_event ev;
                memset(&ev, 0, sizeof(ev));
                ev.type = FART_FE_EV_SYNC;
                ev.burst = ev_seq;
                ev.index = ev_block * L + 5;
                for (unsigned i = 0; i < sizeof(data); i++)
                    data[i] = (uint8_t)(ev_seq + i);
                memset(&r, 0, sizeof(r));
                r.type = ev.type;
                r.len = sizeof(data);
                r.u.ev = ev;
                ev_put(&r, data);
                ev_seq++;
            }
            if (k % 8 == 3 && !fw.quiet) {
                ev_wait = true;
                ev_block = k;
                ev_due = k + 2u + (k / 8) % 7;
            }
            memset(&r, 0, sizeof(r));
            r.type = FART_FE_REC_BLOCK;
            r.u.block.index = k * L;
            r.u.block.n = L;
            r.u.block.power_db = -100.0f + (float)(k % 7);
            r.u.block.flags = (uint8_t)((k % 5 == 0 && !fw.quiet ? FART_FE_BLOCK_BUSY : 0) |
                                        (k % 8 == 6 && !fw.quiet ? FART_FE_BLOCK_LAG : 0) |
                                        (FW_CTRL->rx_hold ? FART_FE_BLOCK_BLANKED : 0));
            if (fw.set_flags & FART_FE_SET_SAMPLES) {
                /* the samples: k + i j */
                for (unsigned i = 0; i < L; i++)
                    iq[i] = (float)k + (float)i * I;
                r.u.block.flags |= FART_FE_BLOCK_SAMPLES;
                r.len = sizeof(iq);
            }
            up_put(&r, r.len ? (const void *)iq : NULL);
            kick();
            k++;
        }
        usleep(200);
    }
    /* as the firmware: the state, then the reply, here with time between
     * them, which the A55 must wait for */
    usleep(20000);
    FW_STP->state = LINHT_M33_DONE;
    usleep(50000);
    fw.reply_us = mono_us();
    (void)!send(fw_sock, "run state=3 err=0", 17, 0);
}

static void *firmware(void *arg)
{
    char cmd[256];
    (void)arg;
    for (;;) {
        ssize_t n = recv(fw_sock, cmd, sizeof(cmd) - 1, 0);
        if (n <= 0)
            return NULL;
        cmd[n] = '\0';
        if (!strcmp(cmd, "info"))
            (void)!send(fw_sock, fw_info, strlen(fw_info), 0);
        else if (!strcmp(cmd, "live"))
            run();
    }
}

/* ------------------------------------------------------------ control */

static struct {
    atomic_int calls;
    _Atomic int64_t t_tx, t_rx;
    atomic_bool closed;
} rf;

static int fake_set_tx(fart_radio_ctl_t *c, bool tx)
{
    (void)c;
    if (tx)
        rf.t_tx = mono_us();
    else if (rf.t_tx && !rf.t_rx)
        rf.t_rx = mono_us();
    rf.calls++;
    return 0;
}

static void fake_close(fart_radio_ctl_t *c)
{
    (void)c;
    rf.closed = true;
}

/* The requests of an observed burst: "tx observe ..." as set_tx(true),
 * and the answer of the helper to the "rx" after it. */
static char rf_obs_req[32];

static int fake_request(fart_radio_ctl_t *c, const char *req, char *reply, size_t cap)
{
    if (!strncmp(req, "tx observe ", 11)) {
        snprintf(rf_obs_req, sizeof(rf_obs_req), "%s", req);
        return fake_set_tx(c, true);
    }
    if (!strcmp(req, "rx")) {
        if (reply)
            snprintf(reply, cap, "pa=0 err=-");
        return fake_set_tx(c, false);
    }
    return 0;
}

static const struct fart_radio_ctl_ops fake_ops = { .set_tx = fake_set_tx,
                                                    .request = fake_request,
                                                    .close = fake_close };
static struct fart_radio_ctl fake_ctl = { &fake_ops };

/* ------------------------------------------------------------ station */

static struct {
    uint32_t n, bad;
} sink_seen;

static void sink(void *user, const struct fart_fe_event *ev, const void *data, size_t len)
{
    const uint8_t *d = data;
    (void)user;
    if (ev->type != FART_FE_EV_SYNC || ev->burst != sink_seen.n || len != 64)
        sink_seen.bad++;
    for (size_t i = 0; i < len; i++)
        if (d[i] != (uint8_t)(sink_seen.n + i))
            sink_seen.bad++;
    sink_seen.n++;
}

/* the folder of the NPU networks: one network 7-ident, of the files of
 * vela_extract with a command stream of only its first words */
static char npu_dir[] = "/tmp/test_radio_m33.XXXXXX";

static void npu_file(const char *ext, const void *data, size_t n)
{
    char path[64];
    snprintf(path, sizeof(path), "%s/7-ident.%s", npu_dir, ext);
    FILE *f = fopen(path, "wb");
    if (f) {
        (void)!fwrite(data, 1, n, f);
        fclose(f);
    }
}

static void npu_files(bool make)
{
    static const char *const ext[3] = { "cms", "flash", "layout" };
    static const char layout[] = "arena 1024\nscratch 0 1024\nscratch_fast 0 80\n"
                                 "input 0 512\noutput 512 512\n";
    const uint32_t cms[4] = { LINHT_M33_NPU_COP1, 0x10000001u, 0u, 5u }, flash[4] = { 1, 2, 3 };
    if (make) {
        if (!mkdtemp(npu_dir))
            return;
        npu_file(ext[0], cms, sizeof(cms));
        npu_file(ext[1], flash, sizeof(flash));
        npu_file(ext[2], layout, strlen(layout));
        return;
    }
    for (unsigned i = 0; i < 3; i++) {
        char path[64];
        snprintf(path, sizeof(path), "%s/7-ident.%s", npu_dir, ext[i]);
        unlink(path);
    }
    rmdir(npu_dir);
}

static fart_radio_t *open_radio(int *sv, struct fart_fe_settings *set, fart_radio_ctl_t *ctl,
                                char *err, size_t errlen)
{
    struct linht_m33_radio_config c;
    int mfd = memfd_create("m33-shm", 0);
    if (mfd < 0 || ftruncate(mfd, LINHT_M33_SHM_SIZE) != 0)
        return NULL;
    region = mmap(NULL, LINHT_M33_SHM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
    memset(set, 0, sizeof(*set));
    set->profile = 1;
    set->sample_rate = SRATE;
    set->block_len = L;
    memset(&c, 0, sizeof(c));
    c.shm_fd = mfd;
    c.rpmsg_fd = sv[0];
    c.radio_rate = RATE;
    c.settings = set;
    c.ctl = ctl;
    c.sink.event = sink;
    c.npu_dir = npu_dir;
    return linht_m33_radio_open(&c, err, errlen);
}

/* One block: recv, then send with tx_active as the station does */
static int block(fart_radio_t *r, struct fart_radio_block *b, bool tx)
{
    static const fart_cf32_t zeros[L];
    if (fart_radio_recv(r, b) != 0)
        return -1;
    return fart_radio_send(r, tx, tx ? zeros : NULL);
}

/* The station goes on block by block until the firmware has read all that
 * the station wrote into the down ring. */
static bool drained(fart_radio_t *r, struct fart_radio_block *b)
{
    const int64_t end = mono_us() + WAIT_US;
    while (mono_us() < end) {
        if (FW_STP->dn_tail == FW_CTRL->dn_head) {
            __sync_synchronize();
            return true;
        }
        if (block(r, b, false) != 0)
            return false;
    }
    return false;
}

/* The start of a burst at station sample start is late by this many
 * samples when the backend looks at the clock at radio frame now. */
static int late_at(uint64_t now, fart_sample_t start)
{
    const uint64_t f = FRAME0 + (start + 2500u * SRATE / 1000000u) * D;
    return now + KEY_LEAD > f ? (int)((now + KEY_LEAD - f + D - 1u) / D) : 0;
}

/* CLOCK_MONOTONIC of radio frame f, by the clock of the firmware */
static int64_t frame_at_us(uint64_t f)
{
    return fw.cnt0_us + (int64_t)f * 1000000 / RATE;
}

int main(void)
{
    char err[256];
    struct fart_fe_settings set;
    struct linht_m33_radio_config c;
    int sv[2];
    pthread_t th;

    /* no device */
    memset(&c, 0, sizeof(c));
    memset(&set, 0, sizeof(set));
    set.sample_rate = SRATE;
    set.block_len = L;
    c.rpmsg_dev = "/nonexistent/rpmsg0";
    c.radio_rate = RATE;
    c.settings = &set;
    c.sink.event = sink;
    err[0] = '\0';
    CHECK(!linht_m33_radio_open(&c, err, sizeof(err)) && strstr(err, "radio-owner"),
          "missing device: %s", err);

    /* the stream of the 110 kHz profiles: refused before any device */
    c.radio_rate = 250000;
    err[0] = '\0';
    CHECK(!linht_m33_radio_open(&c, err, sizeof(err)) && errno == EINVAL &&
          strstr(err, "linht-hwd"), "radio rate 250000: %s", err);
    set.sample_rate = 250000;
    err[0] = '\0';
    CHECK(!linht_m33_radio_open(&c, err, sizeof(err)) && errno == EINVAL &&
          strstr(err, "linht-hwd"), "sample rate 250000: %s", err);
    c.radio_rate = RATE;
    set.sample_rate = SRATE;

    /* a firmware of another layout */
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0)
        return 1;
    fw_sock = sv[1];
    snprintf(fw_info, sizeof(fw_info), "fart-m33 old shm=%u clk=250000000 up=1",
             LINHT_M33_VERSION - 1u);
    pthread_create(&th, NULL, firmware, NULL);
    err[0] = '\0';
    fart_radio_t *r = open_radio(sv, &set, &fake_ctl, err, sizeof(err));
    CHECK(!r && errno == EPROTO && strstr(err, "shared region version"), "old firmware: %s",
          err);
    CHECK(!rf.closed, "a failed open leaves the control to the caller");
    shutdown(sv[1], SHUT_RDWR);
    pthread_join(th, NULL);
    close(sv[1]);
    munmap(region, LINHT_M33_SHM_SIZE);

    /* the real run */
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0)
        return 1;
    npu_files(true);
    fw_sock = sv[1];
    snprintf(fw_info, sizeof(fw_info), "fart-m33 test shm=%u clk=250000000 up=1",
             LINHT_M33_VERSION);
    pthread_create(&th, NULL, firmware, NULL);
    r = open_radio(sv, &set, &fake_ctl, err, sizeof(err));
    CHECK(r, "open: %s", err);
    if (!r)
        return 1;
    struct fart_radio_info info;
    fart_radio_get_info(r, &info);
    CHECK(info.sample_rate == SRATE && info.block_len == L && info.radio_rate == RATE &&
          info.radio_rate_fixed == RATE && info.start_index == FRAME0,
          "info %u %u %u %u %llu", info.sample_rate, info.block_len, info.radio_rate,
          info.radio_rate_fixed, (unsigned long long)info.start_index);
    CHECK(FW_CTRL->tx == 1 && FW_CTRL->tx_lead == 100 && FW_CTRL->tx_after == 62 &&
          FW_CTRL->dc_corner_hz == 10.0f, "control page %u %u %u", FW_CTRL->tx, FW_CTRL->tx_lead,
          FW_CTRL->tx_after);
    {
        const struct linht_m33_npu_table *nt =
            (const struct linht_m33_npu_table *)(region + LINHT_M33_NPU_TABLE_OFF);
        struct linht_m33_radio_stats st0;
        int bad_net;
        CHECK(fw.npu_at_live == 1 && nt->net[0].id == 7u && !strcmp(nt->net[0].name, "ident") &&
              linht_m33_npu_check(nt, (const uint32_t *)(region + LINHT_M33_NPU_OFF),
                                  &bad_net) == LINHT_M33_NPU_OK,
              "NPU table at the start of the run: %d networks", fw.npu_at_live);
        CHECK(linht_m33_radio_get_stats(r, &st0) == 0 && st0.npu_nets == 1,
              "stats: %d NPU networks (%s)", st0.npu_nets, st0.npu_err);
        npu_files(false);
    }

    struct fart_radio_block b;
    uint64_t want = 0;
    int bad = 0;
    for (int i = 0; i < 200; i++) {
        if (block(r, &b, false) != 0) {
            bad++;
            break;
        }
        if (b.sample_index != want || b.iq ||
            b.power_db != -100.0f + (float)((want / L) % 7) ||
            b.fe_busy != ((want / L) % 5 == 0 || (want / L) % 8 == 6))
            bad++;
        want += L;
    }
    CHECK(!bad, "200 blocks in order with power and flags");
    CHECK(sink_seen.n >= 24 && !sink_seen.bad, "events %u, bad %u", sink_seen.n, sink_seen.bad);

    /* a burst of 1000 samples, whole */
    static fart_cf32_t burst[3000];
    for (unsigned i = 0; i < 3000; i++)
        burst[i] = (float)i + 1.0f * I;
    const fart_sample_t start = want;
    const int64_t t_send = mono_us();
    const int late_lo = late_at(frames_now(fw.cnt0), start);
    int late = fart_radio_send_burst(r, start, burst, 1000, true, true);
    const int late_hi = late_at(frames_now(fw.cnt0), start);
    CHECK(late >= late_lo && late <= late_hi, "late %d, the clock says %d to %d", late, late_lo,
          late_hi);
    /* The keyer thread keys at the lead time before the first sample. A
     * station that went on would ask for receive state at the end of the
     * burst, and a keyer thread that the host kept off the CPU until then
     * would find both requests gone and never key, so the station waits. */
    const int64_t key_end = mono_us() + WAIT_US;
    while (!rf.t_tx && mono_us() < key_end)
        usleep(100);
    while (b.sample_index + L < start + 1000) {
        if (block(r, &b, true) != 0)
            break;
    }
    /* the keyer releases the RF path after the last frame, the firmware
     * sends TXDONE, and the station reads it */
    struct linht_m33_radio_stats st;
    const int64_t wait_end = mono_us() + WAIT_US;
    while (mono_us() < wait_end) {
        if (rf.t_rx && linht_m33_radio_get_stats(r, &st) == 0 && st.tx_done == 1 &&
            drained(r, &b))
            break;
        if (block(r, &b, false) != 0)
            break;
    }
    const uint64_t delay = 2500u * SRATE / 1000000u;
    CHECK(fw.tx_start == start + delay + (uint64_t)late && fw.tx_n == 1000 && fw.tx_total == 1000 &&
          fw.tx_flags == (FART_FE_TX_FIRST | FART_FE_TX_LAST) && !fw.tx_bad,
          "TX records: start %llu want %llu, n %u total %u flags %u bad %u",
          (unsigned long long)fw.tx_start, (unsigned long long)(start + delay + late), fw.tx_n,
          fw.tx_total, fw.tx_flags, fw.tx_bad);
    const int64_t t_first = frame_at_us(FRAME0 + (start + delay) * D);
    const int64_t t_last = frame_at_us(FRAME0 + (start + delay + 1000) * D);
    const int64_t ahead = t_first - rf.t_tx;
    CHECK(rf.t_tx >= t_send && rf.t_tx >= t_first - 800 - 300,
          "keyed %lld us before the first sample", (long long)ahead);
    CHECK(rf.t_rx >= t_last - 300, "released %lld us after the last sample",
          (long long)(rf.t_rx - t_last));
    CHECK(fw.txdone == 1, "TXDONE");
    uint32_t moved = UINT32_MAX;
    CHECK(linht_m33_radio_tx_moved(r, &moved) == 1 && moved == fw.fw_late,
          "the start of the burst: moved by %u, the firmware says %u", moved, fw.fw_late);

    /* A late burst: the station hands it over 10 ms after its start.
     * fartd gives it a start one lead of the keyer after the hand-over and
     * keys the RF path for that start. The firmware may read the record
     * later than that and move the burst further, so the RF path must be
     * released only after the last sample where the firmware put it and
     * the tail of the interpolator. */
    for (int i = 0; i < 5; i++)
        block(r, &b, false);
    rf.t_tx = 0;
    rf.t_rx = 0;
    const fart_sample_t lstart = b.sample_index + L;
    usleep(10000);
    const uint64_t lf_lo = frames_now(fw.cnt0);
    const int llate = fart_radio_send_burst(r, lstart, burst, 300, true, true);
    const int llate_lo = late_at(lf_lo, lstart);
    const int64_t lkey_end = mono_us() + WAIT_US;
    while (!rf.t_tx && mono_us() < lkey_end)
        usleep(100);
    for (int i = 0; i < 5; i++)
        block(r, &b, true);
    const int64_t lwait_end = mono_us() + WAIT_US;
    while (mono_us() < lwait_end) {
        if (rf.t_rx && fw.txdone == 2 && drained(r, &b))
            break;
        if (block(r, &b, false) != 0)
            break;
    }
    CHECK(llate >= llate_lo && llate_lo > 0, "late burst: late %d, at least %d", llate,
          llate_lo);
    CHECK(fw.tx_start == lstart + delay + (uint64_t)llate &&
          fw.air_start == fw.tx_start + fw.fw_late,
          "late burst: records at %llu, fartd said %llu, on air at %llu",
          (unsigned long long)fw.tx_start,
          (unsigned long long)(lstart + delay + (uint64_t)llate),
          (unsigned long long)fw.air_start);
    /* the times of what went on air, as the firmware placed it */
    const int64_t la_plan = frame_at_us(FRAME0 + fw.tx_start * D);
    const int64_t la_end = frame_at_us(FRAME0 + (fw.air_start + 300u + 2u * FIR_M) * D);
    CHECK(rf.t_tx && rf.t_tx >= la_plan - 800 - 300,
          "late burst keyed %lld us before the first sample of its records",
          (long long)(la_plan - rf.t_tx));
    CHECK(rf.t_rx >= la_end, "late burst released %lld us before its end on air",
          (long long)(la_end - rf.t_rx));
    CHECK(fw.txdone == 2, "TXDONE of the late burst");
    moved = UINT32_MAX;
    CHECK(linht_m33_radio_tx_moved(r, &moved) == 1 && moved == fw.fw_late,
          "the start of the late burst: moved by %u, the firmware says %u", moved, fw.fw_late);

    /* A burst that the firmware reads 15 ms after the hand-over, as in a
     * long pass of the M33 that decodes a frame in one piece: it moves the
     * burst of 300 samples (4.8 ms) by more than its length. The RF path
     * must stay in transmit state until the end of the burst there, which
     * only the start report of the firmware tells. */
    for (int i = 0; i < 5; i++)
        block(r, &b, false);
    rf.t_tx = 0;
    rf.t_rx = 0;
    fw.hold_us = 15000;
    const fart_sample_t hstart = b.sample_index + L;
    const int hlate = fart_radio_send_burst(r, hstart, burst, 300, true, true);
    const int64_t hkey_end = mono_us() + WAIT_US;
    while (!rf.t_tx && mono_us() < hkey_end)
        usleep(100);
    for (int i = 0; i < 5; i++)
        block(r, &b, true);
    const int64_t hwait_end = mono_us() + WAIT_US;
    while (mono_us() < hwait_end) {
        if (rf.t_rx && fw.txdone == 3 && drained(r, &b))
            break;
        if (block(r, &b, false) != 0)
            break;
    }
    const int64_t ha_end = frame_at_us(FRAME0 + (fw.air_start + 300u + 2u * FIR_M) * D);
    CHECK(hlate >= 0 && fw.tx_start == hstart + delay + (uint64_t)hlate &&
          fw.fw_late * 1000000ull / SRATE > 10000u,
          "held burst: the firmware moved it by %u samples", fw.fw_late);
    CHECK(rf.t_rx >= ha_end, "held burst released %lld us before its end on air",
          (long long)(ha_end - rf.t_rx));
    CHECK(fw.txdone == 3, "TXDONE of the held burst");
    moved = UINT32_MAX;
    CHECK(linht_m33_radio_tx_moved(r, &moved) == 1 && moved == fw.fw_late && moved > 0,
          "the start of the held burst: moved by %u, the firmware says %u", moved, fw.fw_late);
    CHECK(linht_m33_radio_tx_moved(NULL, &moved) == -1 && errno == EINVAL,
          "tx_moved of no radio");

    /* a burst in parts that the station ends early: a TICK cuts it */
    for (int i = 0; i < 5; i++)
        block(r, &b, false);
    const int ticks = fw.ticks;
    fart_radio_send_burst(r, b.sample_index + L, burst, 640, true, false);
    block(r, &b, true);
    block(r, &b, false);
    CHECK(drained(r, &b), "the firmware reads the down ring");
    CHECK(fw.ticks == ticks + 1, "the early end of a burst is a TICK (%d)", fw.ticks - ticks);

    /* settings */
    const int ns = fw.settings;
    set.flags = FART_FE_SET_SPECTRUM;
    set.spectrum_ms = 16;
    CHECK(fart_radio_set_fe(r, &set) == 0, "set_fe");
    CHECK(fart_radio_set_fe(r, &set) == 0, "set_fe again");
    set.sample_rate = 2 * SRATE;
    CHECK(fart_radio_set_fe(r, &set) != 0 && errno == EINVAL, "set_fe with another rate");
    set.sample_rate = SRATE;
    /* a profile of the 110 kHz stream: refused, and the run goes on */
    {
        struct fart_radio_stream ws = { .sample_rate = 250000 };
        fart_radio_t *keep = r;
        const uint64_t next = b.sample_index + L;
        CHECK(fart_radio_reopen(&r, &ws, NULL, NULL) != 0 && errno == EINVAL && r == keep,
              "reopen at 250000 S/s refused");
        CHECK(r && block(r, &b, false) == 0 && b.sample_index == next,
              "the run goes on after the refused reopen (block %llu, want %llu)",
              (unsigned long long)b.sample_index, (unsigned long long)next);
    }
    CHECK(drained(r, &b), "the firmware reads the down ring");
    CHECK(fw.settings == ns + 1, "one SETTINGS record (%d)", fw.settings - ns);

    /* the station of a burst for the stored channels of the receiver */
    CHECK(fart_radio_fe_source(r, 77, 0x1234) == 0, "fe_source");
    CHECK(drained(r, &b), "the firmware reads the down ring");
    CHECK(fw.src_burst == 77 && fw.src == 0x1234 && fw.tx_bad == 0,
          "a SOURCE record (burst %u, station %#x)", (unsigned)fw.src_burst, (unsigned)fw.src);

    CHECK(linht_m33_radio_get_stats(r, &st) == 0 && st.blocks > 200 && st.doorbells > 0 &&
          st.tx_bursts == 4 && st.tx_done == 3 && st.tx_late >= 1 &&
          st.handover_max_us > 10000u && st.tx_head_lost == 3 &&
          strstr(st.firmware, "fart-m33 test"),
          "stats blocks %llu doorbells %llu bursts %llu done %llu",
          (unsigned long long)st.blocks, (unsigned long long)st.doorbells,
          (unsigned long long)st.tx_bursts, (unsigned long long)st.tx_done);

    /* The observation of a burst (the online TX DC calibration): the
     * OBSERVE record with the config goes ahead of the burst, and the OBS
     * record of the firmware comes back in the event ring. */
    {
        struct otx_config oc;
        struct fart_fe_obs_rec orec;
        char reply[64];
        memset(&oc, 0, sizeof(oc));
        oc.rot.re = 1.0f;
        oc.lag_min = -16;
        oc.lag_max = 112;
        oc.corr_len = 256;
        oc.skip = 64;
        oc.n_max = 1024;
        const struct fart_radio_obs ob = {
            .kind = FART_RADIO_OBS_BOOT, .lo_steps = 512, .cfg = &oc,
            .pair_i = 0.125f, .pair_q = -0.25f,
        };
        CHECK(fart_radio_observe(r, NULL) == 0, "observe probe");
        CHECK(fart_radio_obs_take(r, reply, sizeof(reply), &orec) == 0,
              "no result before a request");
        for (int i = 0; i < 5; i++)
            block(r, &b, false);
        CHECK(fart_radio_observe(r, &ob) == 0, "observe");
        const int done0 = fw.txdone;
        fart_radio_send_burst(r, b.sample_index + L, burst, 1000, true, true);
        int got = 0;
        const int64_t oend = mono_us() + WAIT_US;
        while (mono_us() < oend && got != 1) {
            if (block(r, &b, false) != 0)
                break;
            got = fart_radio_obs_take(r, reply, sizeof(reply), &orec);
        }
        while (mono_us() < oend && !(fw.txdone == done0 + 1 && drained(r, &b)))
            block(r, &b, false);
        CHECK(fw.observes == 1 && fw.obs_req.kind == FART_RADIO_OBS_BOOT &&
              fw.obs_req.lag_min == -16 && fw.obs_req.lag_max == 112 &&
              fw.obs_req.skip == 64 && fw.obs_req.corr_len == 256 &&
              fw.obs_req.n_max == 1024 && fw.obs_req.rot_i == 1.0f,
              "the firmware has the OBSERVE record (%d)", (int)fw.observes);
        CHECK(got == 1 && orec.status == FART_FE_OBS_DONE && orec.burst == fw.tx_burst &&
              orec.peak == 0.25f && orec.v.txdc.residual_i == 0.125f &&
              orec.v.txdc.residual_q == -0.25f && orec.lag == 48 && orec.n == 640,
              "the OBS record: got %d, burst %u of %u, residual %g %g, lag %d", got,
              orec.burst, fw.tx_burst, (double)orec.v.txdc.residual_i,
              (double)orec.v.txdc.residual_q, (int)orec.lag);
        CHECK(!strcmp(rf_obs_req, "tx observe boot 512") && !strcmp(reply, "pa=0 err=-"),
              "the keyer asked the helper (%s), its answer (%s)", rf_obs_req, reply);
        CHECK(fart_radio_obs_take(r, reply, sizeof(reply), &orec) == 0,
              "a result is taken once");
    }

    /* no measurement mode: the online TX DC calibration and the die
     * temperature of fartd do not ask for it with a front end that
     * observes (tests/daemon), and TX blocks with samples make no burst */
    CHECK(fart_radio_set_measure(r, true) != 0 && errno == ENOTSUP,
          "no measurement mode");
    {
        const int records_before = fw.tx_records;
        for (unsigned i = 0; i < 4; i++) {
            if (fart_radio_recv(r, &b) != 0 || fart_radio_send(r, true, burst + i * L) != 0)
                break;
        }
        block(r, &b, false);
        CHECK(drained(r, &b) && fw.tx_records == records_before,
              "TX blocks make no burst: %d records", fw.tx_records - records_before);
    }

    /* RX sleep: refused inside a block and while the RF path is keyed,
     * then the run ends and a new one starts at the wake */
    CHECK(fart_radio_recv(r, &b) == 0 && fart_radio_sleep(r, true) != 0 &&
          errno == EINPROGRESS, "no sleep between recv and send");
    fart_radio_send(r, false, NULL);
    int slept = -1;
    const int64_t sleep_end = mono_us() + WAIT_US;
    while (mono_us() < sleep_end) {
        if ((slept = fart_radio_sleep(r, true)) == 0 || errno != EINPROGRESS)
            break;
        block(r, &b, false);
    }
    CHECK(slept == 0 && FW_CTRL->stop == 1 && FW_STP->state == LINHT_M33_DONE &&
          fart_radio_fd(r) < 0, "asleep: the run ended");
    CHECK(linht_m33_radio_get_stats(r, &st) == 0 && st.state == LINHT_M33_DONE,
          "asleep: state %u", st.state);
    CHECK(fart_radio_recv(r, &b) != 0 && errno == EAGAIN, "no block while asleep");
    CHECK(fart_radio_sleep(r, false) == 0 && FW_STP->state == LINHT_M33_LIVE &&
          fart_radio_fd(r) >= 0, "awake: a new run");
    CHECK(block(r, &b, false) == 0 && b.sample_index == 0 && block(r, &b, false) == 0 &&
          b.sample_index == L, "the blocks of the new run");

    CHECK(linht_m33_radio_get_stats(r, &st) == 0 && st.state == LINHT_M33_LIVE,
          "awake: state %u", st.state);

    /* A quiet channel: the station waits on the fd as fartd does. The timer
     * wakes it for several blocks at a time, so there is a doorbell only for
     * a block that comes late, and no block is lost. With traffic the
     * doorbell is on again: it rings each time the station has waited. */
    {
        fart_sample_t next = b.sample_index + L;
        uint64_t bells[3];
        fw.quiet = true;
        for (int part = 0; part < 3; part++) {
            int wrong = 0;
            if (part == 2)
                fw.quiet = false;
            /* 0: until it is quiet, 1: quiet, 2: traffic */
            for (int i = 0; i < (part == 1 ? 1000 : 300); i++) {
                struct pollfd pf = { .fd = fart_radio_fd(r), .events = POLLIN };
                if (poll(&pf, 1, 1000) != 1 || block(r, &b, false) != 0 ||
                    b.sample_index != next)
                    wrong++;
                next = b.sample_index + L;
            }
            CHECK(!wrong, "part %d: %d blocks missing", part, wrong);
            linht_m33_radio_get_stats(r, &st);
            bells[part] = st.doorbells;
        }
        CHECK(bells[1] - bells[0] < 500, "quiet: %llu doorbells for 1000 blocks",
              (unsigned long long)(bells[1] - bells[0]));
        CHECK(bells[2] - bells[1] > 10, "traffic: %llu doorbells for 300 blocks",
              (unsigned long long)(bells[2] - bells[1]));
        printf("radio_m33: doorbells quiet %llu of 1000, traffic %llu of 300\n",
               (unsigned long long)(bells[1] - bells[0]),
               (unsigned long long)(bells[2] - bells[1]));
    }
    fart_radio_close(r);
    const int64_t closed_us = mono_us();
    CHECK(FW_CTRL->stop == 1 && FW_STP->state == LINHT_M33_DONE && rf.closed,
          "close ends the run and closes the control");
    CHECK(closed_us >= fw.reply_us, "close returned %lld us before the reply of the run",
          (long long)(fw.reply_us - closed_us));
    shutdown(sv[1], SHUT_RDWR);
    pthread_join(th, NULL);
    close(sv[1]);
    if (failures)
        fprintf(stderr, "%d failures\n", failures);
    else
        printf("radio_m33: ok, %llu blocks, %u events, keyed %lld us ahead\n",
               (unsigned long long)st.blocks, sink_seen.n, (long long)ahead);
    return failures ? 1 : 0;
}
