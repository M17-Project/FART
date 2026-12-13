/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The sample path of the backend linht-m33 (fart/radio.h): the front end
 * runs on the Cortex-M33 of the LinHT (firmware/), and fartd gets its
 * records through the shared region (m33_shm.h) as a split backend gets
 * them through its socket: the events of the receiver go to the sink, a
 * block comes as its BLOCK record without samples (unless the settings ask
 * for them), and a burst goes to the M33 as TX records with its start
 * index. The M33 conditions the burst (txcond) and sends it through SAI1
 * at that index.
 *
 * The T/R switch stays with the owner of the RF path on the A55 (ctl),
 * and the keyer of fart_radio (src/radio/keying.h) keys it, with the same
 * rules as the ALSA backend. The times come from the clock pair of the
 * status page: the frame count of the receive ring and the system counter
 * of the i.MX 93 at the same moment, which the A55 reads too.
 *
 * A burst with the start index s leaves the antenna tx_delay_us after the
 * time of the station sample s, or later when the station hands it over
 * too late for that: then at the earliest frame, which is the lead of the
 * keyer (tx_key_lead_us) after the hand-over, and later only when the M33
 * reads it later still. The M33 reports where it put the first frame of
 * every burst, and the keyer releases the RF path for that place. The M33 mutes its receiver from
 * tx_key_lead_us before the burst to tx_tail_us + rx_guard_us after it,
 * and while the keyer holds the receiver muted.
 *
 * The backend needs the module linht-m33 bound to SAI1 and the firmware
 * running (fart-mode radio-owner does both): without them, or with a
 * firmware of another layout of the shared region, open fails with a
 * message in err. It runs one live run of the firmware from open to close;
 * a new sample rate and the wake from RX sleep start a new run. The radio
 * rate is 125000 S/s, for the profiles of 62.5 kS/s: open and
 * fart_radio_reopen() refuse any other rate with EINVAL (the 110 kHz profiles
 * need linht-hwd). The receiver on the M33 takes its samples in pieces of
 * 256 unless the settings name another fart_fe_rx_config.block.
 *
 * Open loads the NPU networks of the folder npu_dir into the shared region
 * (linht_m33_npu_load_dir() of m33_npu.h) before the first run, which
 * takes them; without a folder or networks the table is empty and the
 * firmware leaves the NPU alone. A network that does not load empties the
 * table too, and open goes on: the stats say why (npu_nets -1, npu_err).
 */
#ifndef LINHT_RADIO_M33_H
#define LINHT_RADIO_M33_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fart/fe_proto.h"
#include "fart/radio.h"

struct linht_m33_radio_config {
    const char *shm_dev;          /* NULL = "/dev/linht-m33"              */
    const char *rpmsg_dev;        /* NULL = "/dev/rpmsg0"                 */
    int shm_fd, rpmsg_fd;         /* > 0: these instead (tests); the radio
                                     closes them                           */
    uint32_t radio_rate;          /* rate of the SX1255 stream             */
    const struct fart_fe_settings *settings; /* the first settings, with
                                     sample_rate and block_len             */
    float    dc_corner_hz;        /* 0 = 10 Hz, < 0 = no DC removal        */
    bool     rx_conj, tx_conj;
    float    tx_level;            /* 0 = 0.5                               */
    uint32_t tx_delay_us;         /* start index -> antenna, 0 = 2500      */
    uint32_t tx_key_lead_us;      /* 0 = 800                               */
    uint32_t tx_tail_us;          /* 0 = 200                               */
    uint32_t rx_guard_us;         /* 0 = 300                               */
    uint32_t tx_max_ms;           /* 0 = 1500                              */
    bool     tx_inhibit;          /* never key                             */
    int      rt_prio;             /* SCHED_FIFO of the keyer thread        */
    uint32_t clk_expect;          /* M33 clock that the run needs, 0 = any */
    unsigned open_timeout_ms;     /* 0 = 3000                              */
    const char *npu_dir;          /* NPU networks, NULL or "" = none       */
    fart_radio_ctl_t *ctl;        /* RF path owner, closed by close; not
                                     when open fails                        */
    struct fart_fe_sink sink;     /* the events                            */
};

struct linht_m33_radio_stats {
    uint64_t blocks, events, event_bytes, rows, sample_blocks;
    uint64_t tx_bursts, tx_done, tx_cut, tx_late;
    uint32_t tx_late_max;         /* samples                               */
    uint64_t tx_late_a55;         /* bursts that fartd moved to a later
                                     start in their TX records (tx_late:
                                     those that the M33 moved further)     */
    uint32_t tx_late_a55_max;     /* samples                               */
    /* the hand-over of a burst after the end of the block of its tick,
     * from the clock pair: mean and worst */
    uint32_t handover_us, handover_max_us;
    uint32_t tx_head_lost;        /* bursts whose first frame the eDMA of
                                     the M33 had read before the M33 wrote
                                     it (status page of the run)          */
    uint64_t doorbells;           /* "k" messages read                     */
    uint64_t lag_blocks;          /* blocks whose receiver ran behind (LAG),
                                     counted as busy                       */
    uint32_t busy_pm;             /* M33 cycles outside its idle passes    */
    uint32_t wait_max_us;         /* longest wait of recv for a block      */
    /* the age of a block when recv returns it: from the time of its
     * last sample on the receive ring, mean and worst */
    uint32_t block_age_us, block_age_max_us;
    /* the keyer, as in struct fart_radio_alsa_stats */
    uint32_t ctl_tx_us, ctl_tx_max_us, ctl_rx_us, ctl_rx_max_us;
    uint32_t key_us, key_max_us, unkey_us, unkey_max_us;
    uint32_t blank_us, blank_max_us;
    char firmware[64];            /* the answer of "info"                  */
    uint32_t state, err;          /* of the status page of the M33: enum
                                     linht_m33_state and linht_m33_err     */
    int      npu_nets;            /* networks loaded at open, -1 = error  */
    char     npu_err[200];        /* why they did not load                 */
};

/* NULL on error, errno set and a message for the log in err. */
fart_radio_t *linht_m33_radio_open(const struct linht_m33_radio_config *cfg, char *err,
                                   size_t errlen);
/* r must come from linht_m33_radio_open (else -1, errno EINVAL). */
int linht_m33_radio_get_stats(fart_radio_t *r, struct linht_m33_radio_stats *st);

/* The start of the burst handed over last, as the firmware placed it:
 * 1 with *moved the samples (sample index of the radio) by which the
 * firmware started it later than its TX records say, which is the start
 * that fart_radio_send_burst() returned; 0 while the start report of the
 * firmware has not come. A burst cut before its report counts as not
 * moved. -1 with errno EINVAL when r is not of linht_m33_radio_open. */
int linht_m33_radio_tx_moved(fart_radio_t *r, uint32_t *moved);

/* The system counter of the i.MX 93 (24 MHz), which the M33 reads too.
 * On another host (the tests) CLOCK_MONOTONIC in the same unit. */
uint64_t linht_m33_cnt(void);
#define LINHT_M33_CNT_HZ 24000000u

#endif
