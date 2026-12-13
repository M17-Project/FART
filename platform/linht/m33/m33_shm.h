/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The shared region of the Cortex-M33 front end of the LinHT: 8 MiB of
 * DDR at 0xa4220000, reserved with no-map by the boot script
 * (boot/boot-m33shm.txt). The firmware (firmware/) maps it without cache
 * through its MPU, and Linux maps it through the module linht-m33
 * (/dev/linht-m33) or /dev/mem, also without cache. The kernel module
 * reads the first words of the status page for its stall watch, so their
 * offsets are fixed (see kmod/linht-m33.c).
 *
 *   0x000000  status page, written by the M33 (struct linht_m33_status)
 *   0x001000  control page, written by the A55 (struct linht_m33_ctrl)
 *   0x002000  crash record, written by the fault handler of the M33
 *   0x003000  table of the NPU networks, written by the A55 before a run
 *             (struct linht_m33_npu_table)
 *   0x010000  NPU area, 1984 KiB: the command streams, weights and arenas
 *             of the networks of the table and their shared fast scratch,
 *             written by the A55 before a run; the NPU reads it and writes
 *             the arenas
 *   0x200000  up ring, 2 MiB, written by the M33: the records of
 *             fart/fe_proto.h from the front end to the back end (INFO,
 *             BLOCK, SPECTRUM, TXDONE, and in a replay the events)
 *   0x400000  event ring, 2 MiB, written by the M33 in a live run: the
 *             events of the receiver, which runs behind the intake of the
 *             blocks (firmware/run.c), so they may come after the BLOCK
 *             records of their samples. The A55 reads the event ring
 *             before the up ring.
 *   0x600000  down ring, 1 MiB, written by the A55: the records from the
 *             back end to the front end (SETTINGS, TX, TICK, SOURCE)
 *   0x700000  TX ring, 512 KiB, written by the M33 and read by the eDMA
 *             into SAI1: LINHT_M33_TX_FRAMES radio frames of two 32 bit
 *             words, frame f of the run at f mod LINHT_M33_TX_FRAMES
 *   0x780000  replay ring, 512 KiB: LINHT_M33_REPLAY_FRAMES radio frames
 *             of two 32 bit words (I, Q), written by the A55 (frame k at
 *             k mod LINHT_M33_REPLAY_FRAMES)
 *
 * A record ring holds each record of FART_FE_PROTO_RECORD bytes followed
 * by its data, padded to 4 bytes, across the end of the ring. Its head
 * and tail count bytes since the start of the run, modulo 2^32; the
 * writer moves the head after the record is complete, the reader moves
 * the tail after it took the record.
 *
 * Every field is written by one side only. The M33 publishes the status
 * page with a sequence count: it makes seq odd, writes the fields and
 * makes it even again, so a reader copies the page and takes it when seq
 * was even and the same before and after the copy. The ring heads and
 * tails, the frame count and the clock pair have their own rules (see the
 * fields). All accesses of the A55 are aligned 32 or 64 bit loads and
 * stores, because the mapping is device memory.
 */
#ifndef LINHT_M33_SHM_H
#define LINHT_M33_SHM_H

#include <stdint.h>

#define LINHT_M33_SHM_BASE      0xa4220000u
#define LINHT_M33_SHM_SIZE      0x00800000u

#define LINHT_M33_STATUS_OFF    0x00000000u
#define LINHT_M33_CTRL_OFF      0x00001000u
#define LINHT_M33_CRASH_OFF     0x00002000u
#define LINHT_M33_NPU_TABLE_OFF 0x00003000u
#define LINHT_M33_NPU_OFF       0x00010000u
#define LINHT_M33_NPU_SIZE      0x001f0000u
#define LINHT_M33_UP_OFF        0x00200000u
#define LINHT_M33_UP_SIZE       0x00200000u
#define LINHT_M33_EV_OFF        0x00400000u
#define LINHT_M33_EV_SIZE       0x00200000u
#define LINHT_M33_DN_OFF        0x00600000u
#define LINHT_M33_DN_SIZE       0x00100000u
#define LINHT_M33_TX_OFF        0x00700000u
#define LINHT_M33_TX_FRAMES     65536u
#define LINHT_M33_REPLAY_OFF    0x00780000u
#define LINHT_M33_REPLAY_FRAMES 65536u

#define LINHT_M33_MAGIC         0x4633334du /* "M33F" */
#define LINHT_M33_VERSION       9u

/* state of the status page */
enum linht_m33_state {
    LINHT_M33_IDLE = 0,    /* firmware up, no run */
    LINHT_M33_LIVE = 1,    /* live run: the eDMA writes the SAI1 ring */
    LINHT_M33_REPLAY = 2,  /* replay of frames from the replay ring */
    LINHT_M33_DONE = 3,    /* the last run ended */
    LINHT_M33_ERROR = 4,   /* the last run ended with err */
};

/* place of the eDMA ring of a live run */
enum linht_m33_ring {
    LINHT_M33_RING_AUTO = 0,  /* the TCM if 32 KiB fit behind the front end, else the OCRAM */
    LINHT_M33_RING_TCM = 1,   /* 32 KiB of the data TCM */
    LINHT_M33_RING_OCRAM = 2, /* 64 KiB of the OCRAM at 0x20480000 */
};

/* err of the status page */
enum linht_m33_err {
    LINHT_M33_OK = 0,
    LINHT_M33_ERR_CONFIG = 1,   /* no or a bad control page or settings */
    LINHT_M33_ERR_CLOCK = 2,    /* the M33 runs at another clock than clk_expect */
    LINHT_M33_ERR_MEMORY = 3,   /* the front end or the ring does not fit */
    LINHT_M33_ERR_FE = 4,       /* fart_fe_init() or fart_fe_cond_init() failed */
    LINHT_M33_ERR_SAI = 5,      /* SAI1 or an eDMA channel cannot be used */
    LINHT_M33_ERR_OVERRUN = 6,  /* cond fell behind the eDMA by most of the ring */
    LINHT_M33_ERR_EVENTS = 7,   /* stopped while waiting for room in the up ring */
    LINHT_M33_ERR_DMA = 8,      /* eDMA error or SAI1 clock gone during the run */
    LINHT_M33_ERR_RECORD = 9,   /* a bad record in the down ring */
    LINHT_M33_ERR_NPU = 10,     /* a bad table of NPU networks, or the NPU failed */
};

/*
 * Control page. The A55 writes the stream before it sends the command of
 * a run ("live" or "replay", see firmware/main.c), and the SETTINGS
 * record of fart/fe_proto.h as the first record of the down ring. During
 * a run it writes only stop, rx_hold, replay_head, up_tail,
 * ev_tail, dn_frame, dn_head and kicks_seen.
 */
struct linht_m33_ctrl {
    uint32_t magic, version;
    uint32_t stop;          /* 1: end the run */
    uint32_t rate;          /* radio frames per second */
    float dc_corner_hz;     /* cond: corner of the DC tracker, < 0 = no DC removal */
    uint32_t rx_conj;       /* cond: Q with the other sign */
    uint32_t tx_conj;       /* txcond: Q with the other sign */
    float tx_level;         /* txcond: peak of |x| on the converter, 0 < l <= 1, 0 = 0.5 */
    uint32_t tx;            /* live: 1 = SAI1 sends the TX ring (else no data line) */
    uint32_t tx_lead;       /* frames muted before the first frame of a burst */
    uint32_t tx_after;      /* frames muted after the last frame of a burst */
    uint32_t rx_hold;       /* 1: the receiver muted now (the keyer of the A55) */
    uint32_t ring;          /* live: enum linht_m33_ring */
    uint32_t clk_expect;    /* M33 clock in Hz that the run needs, 0 = any */
    uint32_t duration_ms;   /* 0 = until stop (or the end of the replay) */
    uint32_t replay_total;  /* replay: frames of the recording */
    uint32_t replay_head;   /* replay: frames written by the A55 so far */
    uint32_t up_tail;       /* up ring: bytes taken by the A55 (mod 2^32) */
    uint32_t dn_head;       /* down ring: bytes written by the A55 (mod 2^32) */
    uint32_t kicks_seen;    /* doorbells that the A55 has read */
    uint32_t ev_tail;       /* event ring: bytes taken by the A55 (mod 2^32) */
    uint32_t dn_frame;      /* the radio frame (mod 2^32, from the clock pair)
                             * at which the A55 moved dn_head last, written
                             * before dn_head: tx_read of the status page */
    uint32_t reserved[10];
};

/*
 * Status page. The first six words keep their offsets, because the
 * kernel module reads them: magic, state and frames. It stops SAI1 and
 * the eDMA when frames stands still for 100 ms in state LIVE.
 *
 * The doorbell: after a BLOCK record the M33 sends the message "k" on its
 * RPMsg endpoint when kicks_sent equals kicks_seen of the control page,
 * and counts it in kicks_sent. The A55 counts the messages it read in
 * kicks_seen before it reads the up ring, so no record waits for a
 * doorbell that is not coming.
 *
 * The clock pair: every 1 ms the M33 writes the frames of the RX ring and
 * the system counter (24 MHz, the counter of the A55 too) at the same
 * moment, with tick_seq odd while it writes them.
 *
 * The start report: when the M33 takes the first TX record of a burst, it
 * writes the burst number of the record and the frame of the TX ring at
 * which the burst begins, with txs_seq odd while it writes them. That
 * frame is final, because the M33 places a burst only once. It is later
 * than the start of the record when the record came too late for it or
 * the burst before it was still on air, and the A55 keys the T/R switch
 * for the frames that the report gives.
 */
struct linht_m33_status {
    uint32_t magic, version;
    uint32_t seq;           /* odd while the M33 writes the page */
    uint32_t state;         /* enum linht_m33_state */
    uint64_t frames;        /* radio frames of the run: live the frames that
                             * the eDMA wrote, updated every 1 ms outside
                             * the sequence count (read high, low, high);
                             * replay the frames taken by cond */
    uint32_t err;           /* enum linht_m33_err of the last run */
    uint32_t clk_hz;        /* M33 clock now */
    uint32_t clk_changes;   /* changes of the clock during the run */
    uint32_t up_head;       /* up ring: bytes written (mod 2^32), outside seq */
    uint32_t records;       /* records written into the up ring */
    uint32_t up_waits;      /* times the M33 waited for room in the up ring */
    uint64_t samples;       /* samples given to the front end */
    uint64_t cnt_start;     /* system counter (24 MHz) at the start of the run */
    uint64_t cnt_now;       /* system counter at this update */
    uint64_t cyc_total;     /* cycles of the run loop */
    uint64_t cyc_idle;      /* of them in passes without work */
    uint64_t cyc_fe;        /* of them in the front end and its records */
    uint32_t blk_max;       /* most cycles of one block of the front end */
    uint32_t blk_over;      /* blocks above their real time */
    uint32_t backlog_max;   /* most frames waiting for cond */
    uint32_t underruns;     /* replay: times the A55 was behind */
    uint32_t overruns;      /* live: cond fell behind the eDMA */
    uint32_t ring;          /* live: enum linht_m33_ring in use */
    uint32_t ring_frames;   /* live: size of the eDMA ring in frames */
    uint32_t fifo_err;      /* live: receive FIFO errors of SAI1 */
    uint32_t dma_es;        /* live: error status of the eDMA channels, 0 = none */
    uint32_t mem_size;      /* fart_fe_mem_size() of the run */
    uint32_t stack_used;    /* bytes of the stack used since the start of the firmware */
    uint32_t dn_tail;       /* down ring: bytes taken (mod 2^32), outside seq */
    uint32_t kicks_sent;    /* doorbells sent, outside seq */
    uint32_t tick_seq;      /* the clock pair: odd while it is written */
    uint64_t tick_frames;   /* frames of the RX ring at tick_cnt */
    uint64_t tick_cnt;      /* system counter */
    uint32_t tx_bursts;     /* bursts begun */
    uint32_t tx_cut;        /* of them ended early */
    uint32_t tx_late;       /* of them started late */
    uint32_t tx_waits;      /* passes in which a burst waited for room in the TX ring */
    uint32_t tx_fifo_err;   /* live: transmit FIFO errors of SAI1 */
    uint32_t settings;      /* SETTINGS records taken */
    uint32_t blk_lag_mean;  /* live: frames from the last frame of a block to its
                             * BLOCK record, mean since the start of the run */
    uint32_t blk_lag_max;   /* live: the most of them */
    int32_t tx_slack_min;   /* frames from taking the first record of a burst to
                             * its first frame, less the margin: the least */
    int32_t tx_slack_mean;  /* and the mean */
    uint32_t txs_seq;       /* the start report: odd while it is written */
    uint32_t txs_burst;     /* burst number of the last burst begun, 0 = none */
    uint64_t txs_frame;     /* its first frame on the TX ring */
    uint32_t tx_head_lost;  /* bursts whose first frame the eDMA had read
                             * before the M33 wrote it: their head went out
                             * as zeros */
    /* Version 5: a live run has three contexts (firmware/run.c): the TX
     * tick (SysTick, 8 kHz), the intake (PendSV: cond, energy, spectrum,
     * BLOCK) and the receiver (thread mode). */
    uint32_t ev_head;       /* event ring: bytes written (mod 2^32), outside seq */
    uint32_t rx_busy;       /* the receiver has a burst open at rx_done */
    uint64_t rx_done;       /* station samples that the receiver has worked through */
    uint64_t cyc_tick;      /* cycles of the TX tick */
    uint64_t cyc_intake;    /* cycles of the intake */
    uint32_t isr_tick_max;  /* most cycles of one TX tick */
    uint32_t isr_intake_max; /* most cycles of one intake */
    uint32_t rx_lag_mean;   /* frames from the last frame of a block to the
                             * receiver done with it: mean */
    uint32_t rx_lag_max;    /* and the most */
    uint32_t tx_read_mean;  /* frames from dn_frame to the read of the down
                             * records it announced: mean */
    uint32_t tx_read_max;   /* and the most */
    uint32_t rxq_max;       /* most blocks waiting for the receiver */
    uint32_t rxq_drop;      /* blocks the receiver lost to a full queue */
    uint32_t up_drop;       /* records the intake or the tick lost to a full
                             * up ring (the run ends with LINHT_M33_ERR_EVENTS) */
    uint32_t tick_merged;   /* TX ticks that found more than 32 new frames */
    uint32_t ev_waits;      /* times the receiver waited for room in the event ring */
    uint32_t lag_blocks;    /* BLOCK records with the flag LAG */
    /* Version 6: the set-up and the settings run from the OCRAM
     * (firmware/fart-m33.ld), and the networks of the NPU */
    uint32_t cyc_setup;     /* cycles of the set-up of the run */
    uint32_t cyc_settings_max; /* most cycles of one SETTINGS record in the run */
    uint32_t npu_nets;      /* networks of the table taken at the start of the run */
    uint32_t npu_jobs;      /* NPU jobs ended since the start of the firmware */
    uint32_t npu_errors;    /* of them with an error or a time-out */
    uint32_t npu_cyc_max;   /* most cycles from the start of a job to its end */
    /* Version 7: the counters of the receiver since its last set-up
     * (struct fart_fe_stats), the stored channels of the warm start among
     * them, and the SOURCE records (fart_fe_chan_source()) */
    uint32_t fe_detected;   /* headers decoded */
    uint32_t fe_warm;       /* header trainings from a stored channel */
    uint32_t fe_warm_failed; /* of them failed and trained cold again */
    uint32_t fe_warm_worse; /* of them fitted worse and trained cold again */
    uint32_t fe_chan_new;   /* channels stored in a new row */
    uint32_t fe_chan_replaced; /* of them in place of the row used least recently */
    uint32_t fe_chan_tagged; /* rows given their station */
    uint32_t fe_chan_merged; /* rows dropped for a newer row of their station */
    uint32_t src_records;   /* SOURCE records given to the receiver in the run */
    uint32_t src_lost;      /* SOURCE records lost to a full box */
    uint32_t reserved[2];
};

/* Crash record of the fault handler; magic is LINHT_M33_MAGIC when set. */
struct linht_m33_crash {
    uint32_t magic;
    uint32_t cfsr, hfsr, bfar, mmfar;
    uint32_t pc, lr, psr, sp;
    uint32_t cnt_lo, cnt_hi;
};

/*
 * The networks of the NPU (Arm Ethos-U65), compiled by Vela. The A55
 * writes the command streams, weights and arenas into the NPU area and
 * then the table, count last; the firmware takes the table at the start of
 * a run and at the command "npu load", checks it with
 * linht_m33_npu_check() (m33_npu.h) and runs a network by its id.
 * Offsets are bytes from the start of the NPU area, each a multiple of
 * LINHT_M33_NPU_ALIGN, as the NPU needs. A network runs with three base
 * addresses: region 0 its weights (flash), region 1 its arena (the
 * scratch of Vela, with the input and the output), region 2 the fast
 * scratch, which all networks of the table share, because one job runs
 * at a time.
 */
#define LINHT_M33_NPU_MAGIC     0x3155504eu /* "NPU1" */
#define LINHT_M33_NPU_NETS      16u
#define LINHT_M33_NPU_ALIGN     16u
#define LINHT_M33_NPU_COP1      0x31504f43u /* the first word of a command stream, "COP1" */

/* the element of a tensor */
enum linht_m33_npu_type {
    LINHT_M33_NPU_INT8 = 1,
    LINHT_M33_NPU_UINT8 = 2,
    LINHT_M33_NPU_INT16 = 3,
};

/* An input or output in the arena: real value = scale * (q - zero) */
struct linht_m33_npu_tensor {
    uint32_t off, size;     /* bytes from the start of the arena */
    uint32_t type;          /* enum linht_m33_npu_type */
    float scale;
    int32_t zero;
};

struct linht_m33_npu_net {
    uint32_t id;            /* the number that selects it, not 0, unique in the table */
    uint32_t cms_off, cms_size;     /* the payload of the ethos-u operator ("COP1",
                                     * the command stream), a multiple of 4 bytes */
    uint32_t flash_off, flash_size; /* region 0 */
    uint32_t arena_off, arena_size; /* region 1 */
    uint32_t fast_size;     /* bytes of region 2 that it needs */
    struct linht_m33_npu_tensor in, out;
    char name[24];          /* for the logs, ends with a 0 */
};

struct linht_m33_npu_table {
    uint32_t magic, version; /* LINHT_M33_NPU_MAGIC, LINHT_M33_VERSION */
    uint32_t count;          /* networks in net[], written last */
    uint32_t fast_off, fast_size; /* region 2 of every network */
    uint32_t used;           /* bytes of the NPU area in use */
    uint32_t reserved[10];
    struct linht_m33_npu_net net[LINHT_M33_NPU_NETS];
};

_Static_assert(sizeof(struct linht_m33_ctrl) == 128, "control page layout");
_Static_assert(sizeof(struct linht_m33_status) == 384, "status page layout");
_Static_assert(sizeof(struct linht_m33_npu_net) == 96, "NPU network layout");
_Static_assert(sizeof(struct linht_m33_npu_table) <= LINHT_M33_NPU_OFF - LINHT_M33_NPU_TABLE_OFF,
               "NPU table layout");

#endif /* LINHT_M33_SHM_H */
