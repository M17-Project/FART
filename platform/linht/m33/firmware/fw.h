/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Parts of the M33 firmware that its files share. */
#ifndef FART_M33_FW_H
#define FART_M33_FW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fart/fe.h"
#include "fart/fe_proto.h"

/*
 * Code that runs rarely: the start of the firmware, the set-up and the end
 * of a run, a change of the settings, the commands. It lies in the OCRAM
 * (fart-m33.ld), where an instruction costs about ten times as much as in
 * the code TCM, so nothing of the TX tick, the intake or the receiver of
 * a block may be FART_COLD, and nothing that runs with the interrupts
 * masked. The set-up of a run and of new settings runs with the cache of
 * the cold code on (fw_cold_cache()). Functions of the libraries are
 * placed by name in fart-m33.ld.
 */
#define FART_COLD __attribute__((section(".cold.text"), noinline))

/* Variables in the code TCM below the work area (fart-m33.ld), which
 * leaves the data TCM to the arena of the front end. main() clears them
 * before anything else runs. */
#define FART_TCM_BSS __attribute__((section(".tcm_bss")))

/* main.c */
extern volatile uint32_t fw_uptime_ms;   /* ticks of SysTick since the start */
uint32_t fw_clock(void);                 /* M33 clock in Hz, read again from the CCM */
void fw_cold_cache(bool on);             /* the cache of the cold code on or off */
uint64_t fw_cntcv(void);                 /* system counter, 24 MHz */
#define FW_CNT_HZ 24000000u
int fw_put_str(char *p, const char *s);
int fw_put_u64(char *p, uint64_t v);
int fw_put_kv(char *p, const char *key, uint64_t v);
void fw_kick(void);                      /* the doorbell "k" to the sender of the command */

/* sai_ring.c: SAI1 read by eDMA1 channel 22 into a ring, and written by
 * channel 21 from a second ring (tx_addr 0: no transmitter) */
int sai_ring_start(uint32_t addr, uint32_t bytes, uint32_t tx_addr, uint32_t tx_bytes,
                   char *out);
void sai_ring_stop(void);
void sai_ring_tick(void);                /* from SysTick */
uint64_t sai_ring_frames(void);          /* frames written by the eDMA so far */
uint64_t sai_ring_tx_frames(void);       /* the TX frame that the eDMA reads next */
uint64_t sai_ring_start_cnt(void);       /* system counter at the start */
int sai_ring_running(void);
uint32_t sai_ring_fifo_err(void);
uint32_t sai_ring_tx_fifo_err(void);
uint32_t sai_ring_dma_es(void);          /* error status of the channels, 0 = none */

/* spectrum.c: the SPECTRUM rows */
size_t spec_mem_size(void);
void spec_setup(void *mem, uint32_t sample_rate, bool on, uint32_t every_ms);
void spec_restart(void);
void spec_block(const fart_cf32_t *x, uint32_t n, uint64_t index, bool blanked);

/* tx.c: the bursts into the TX ring */
size_t tx_mem_size(uint32_t decim);
int tx_setup(void *mem, size_t size, bool live, uint32_t decim, float level, bool conj,
             uint32_t lead, uint32_t after, uint64_t frame0);
/* At most max samples of the record (at least one call of txcond). 1
 * taken, 0 waits for room in the TX ring or for the next call, -1 bad */
int tx_record(const struct fart_fe_tx_rec *r, const volatile uint32_t *ring, uint32_t size,
              uint32_t data_pos, uint64_t now, uint32_t max);
void tx_tick(const struct fart_fe_tick_rec *k, uint64_t now);
void tx_poll(uint64_t now);
bool tx_mute(uint64_t f0, uint32_t n);
bool tx_urgent(uint64_t now);            /* the burst needs samples within 2 ms */
uint64_t tx_cycles(void);                /* cycles in tx_record() */
void tx_stats(uint32_t *bursts, uint32_t *cut, uint32_t *late, uint32_t *waits);
uint32_t tx_head_lost(void);             /* see m33_shm.h */
void tx_slack(int32_t *min, int32_t *mean); /* frames, see m33_shm.h */

/* npu.c: the NPU with the networks of the table of the shared region.
 * npu_load() takes the table (at the start of a run and at "npu load"):
 * 0, or the length of an error text in out. A job: npu_select() the
 * network, its input at npu_input(), npu_invoke() (0 started, -1 busy or
 * failed), then npu_poll() until it is not 1 (0 done, the output at
 * npu_output(); -1 error or time-out, the NPU reset; -2 no job). One job
 * at a time, from one context. */
struct npu_net;
int npu_load(char *out);
uint32_t npu_count(void);
const struct npu_net *npu_select(uint32_t id);
void *npu_input(const struct npu_net *n);
const void *npu_output(const struct npu_net *n);
int npu_invoke(const struct npu_net *n);
int npu_poll(void);
void npu_stats(uint32_t *jobs, uint32_t *errors, uint32_t *max_cycles);
int npu_command(const char *args, char *out); /* "npu ARGS": load, info, run ID N */

/* run.c: the observation of an own burst (m33_obs.h), in the code TCM;
 * tx.c hands it the frames of the burst */
struct m33_obs;
extern struct m33_obs fw_obs;

/* run.c: the runs of the front end */
int run_command(const char *cmd, char *out);
#define TICK_HZ 8000u                    /* SysTick */
void run_systick(void);                  /* from SysTick, TICK_HZ */
void run_spectrum(uint64_t index, const float *psd);
void run_txdone(const struct fart_fe_txdone_rec *d);
void run_txstart(uint32_t burst, uint64_t frame); /* the start report, m33_shm.h */

#endif
