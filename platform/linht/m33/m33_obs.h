/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The observation of an own burst on the M33, for the online TX DC
 * calibration of fartd (lib/otxcal, src/daemon/txobs.c). The same code
 * runs in the firmware (firmware/run.c, firmware/tx.c) and in the host
 * tests (tests/test_m33_obs.c, tests/test_radio_m33.c).
 *
 * fartd asks for an observation with an OBSERVE record (fart/fe_proto.h)
 * before the burst, whose key asks the RF path helper for the observation
 * ("tx observe ...", fart_radio_observe()): the receiver hears the burst,
 * or gives the die temperature sensor of the SX1255 for kind TEMP. The transmitter and the
 * receiver of SAI1 run on one clock, so frame f of the TX ring leaves
 * when frame f of the RX ring comes in, and the delay through the
 * loop-back is nearly the same for every burst: the delay window of the
 * request is small. The firmware copies the frames of the burst as it
 * writes them into the TX ring and the frames of the same numbers plus
 * the window as its intake takes them from the RX ring. The receiver of
 * the firmware is muted during the burst, but the RX ring holds its
 * frames all the same. After the burst the receiver context runs the
 * delay search and the estimate of lib/otxcal in slices and sends the
 * result up in an OBS record; the tracker of the pair stays on the A55.
 *
 * Both copies are converted to the samples of the station: the TX frames
 * divided by the level of txcond and the full scale of the converter, the
 * RX frames by the full scale, each with the sign of Q of its stream
 * ([radio] tx_conj, rx_conj), so that the result has the units and the
 * LO direction of an observation in fartd.
 *
 * The contexts of a live run and what each one calls:
 *
 *   TX tick   m33_obs_request() for an OBSERVE record, m33_obs_begin() for
 *             the first TX record of every burst, m33_obs_place() once its
 *             first frame is known, m33_obs_tx() for the frames written
 *             into the TX ring, m33_obs_end() at its end or its cut
 *   intake    m33_obs_rx() for the frames taken from the RX ring
 *   receiver  m33_obs_work() until it returns M33_OBS_RESULT, then
 *             m33_obs_take()
 *
 * Each state has one context that leaves it: the TX tick leaves IDLE and
 * BOUND, the intake CAPTURE, the receiver READY, FAIL, WORK and DONE. The TX
 * tick preempts the intake and both preempt the receiver.
 */
#ifndef LINHT_M33_OBS_H
#define LINHT_M33_OBS_H

#include <stdbool.h>
#include <stdint.h>

#include "fart/fe_proto.h"
#include "otxcal.h"

#define M33_OBS_TX_MAX   1024u  /* radio frames of the burst, 8.2 ms at 125 kS/s */
#define M33_OBS_SPAN_MAX 128u   /* lag_max - lag_min of a request, frames */
#define M33_OBS_RX_MAX   (M33_OBS_TX_MAX + M33_OBS_SPAN_MAX + 1u)
#define M33_OBS_MIN      16u    /* frames after skip, else SHORT */

enum m33_obs_state {
    M33_OBS_IDLE = 0,
    M33_OBS_BOUND,     /* the burst after a request: its first frame is not known */
    M33_OBS_CAPTURE,   /* its frames are copied */
    M33_OBS_READY,     /* all frames are in */
    M33_OBS_FAIL,      /* no result: status says why */
    M33_OBS_WORK,      /* delay search and estimate */
    M33_OBS_DONE,      /* the result is there */
};

/* m33_obs_work() */
enum {
    M33_OBS_NONE = 0,  /* nothing to do */
    M33_OBS_MORE = 1,  /* call again */
    M33_OBS_RESULT = 2 /* m33_obs_take() */
};

struct m33_obs {
    volatile uint32_t state;  /* enum m33_obs_state */
    /* the request (TX tick) */
    bool req;
    uint8_t req_kind;
    struct otx_config req_cfg;
    otx_c32 req_pair;
    /* the conversion of the frames (m33_obs_setup()) */
    float tx_scale, tx_q, rx_scale, rx_q;
    /* the observation */
    uint32_t burst;
    uint8_t status;               /* FART_FE_OBS_* */
    uint8_t kind;                 /* FART_RADIO_OBS_* */
    struct otx_config cfg;
    otx_c32 pair;
    uint64_t f_start;             /* the first frame of the burst */
    volatile uint32_t ntx;        /* TX frames copied */
    volatile bool ended, cut;     /* written by the TX tick */
    uint32_t nrx;                 /* RX frames copied from f_start + lag_min */
    struct otx_job job;
    struct otx_result res;        /* TXDC, BOOT */
    otx_c32 mean, sd;             /* TEMP */
    uint32_t n_mean;
    otx_c32 tx[M33_OBS_TX_MAX];
    otx_c32 rx[M33_OBS_RX_MAX];
};

/* At the set-up of a run: no observation, the conversion of the frames
 * (the level of txcond, 0 < level <= 1, and the signs of Q). */
void m33_obs_setup(struct m33_obs *o, float tx_level, bool tx_conj, bool rx_conj);
/* An OBSERVE record: the next burst that begins is observed (kind
 * FART_RADIO_OBS_*). A request while the last one is not done is
 * dropped. */
void m33_obs_request(struct m33_obs *o, uint8_t kind, const struct otx_config *c,
                     otx_c32 pair);
/* The first TX record of a burst. */
void m33_obs_begin(struct m33_obs *o, uint32_t burst);
/* Its first frame on the TX ring (tx.c place()). */
void m33_obs_place(struct m33_obs *o, uint64_t f_start);
/* n frames from frame f on, as written into the TX ring. */
void m33_obs_tx(struct m33_obs *o, uint64_t f, const int32_t *x, uint32_t n);
/* The burst ended after its last frame was written, or was cut. */
void m33_obs_end(struct m33_obs *o, bool cut);
/* n frames from frame f on, as taken from the RX ring. */
void m33_obs_rx(struct m33_obs *o, uint64_t f, const int32_t *x, uint32_t n);
/* Receiver: at most `lags` lags of the delay search or `samples` samples
 * of the estimate per call. M33_OBS_NONE, M33_OBS_MORE or M33_OBS_RESULT. */
int m33_obs_work(struct m33_obs *o, unsigned lags, unsigned samples);
/* The result of M33_OBS_RESULT as an OBS record (its start left 0) and
 * the first frame of the burst, and back to idle. */
void m33_obs_take(struct m33_obs *o, struct fart_fe_obs_rec *r, uint64_t *f_start);

#endif /* LINHT_M33_OBS_H */
