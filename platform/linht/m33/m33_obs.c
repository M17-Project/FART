/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The observation of an own burst on the M33: see m33_obs.h. */
#include <string.h>

#include "fart/radio.h"
#include "m33_obs.h"

#if defined(__arm__)
#define BARRIER() __asm__ volatile("dmb" ::: "memory")
#else
#define BARRIER() __sync_synchronize()
#endif

void m33_obs_setup(struct m33_obs *o, float tx_level, bool tx_conj, bool rx_conj)
{
    o->state = M33_OBS_IDLE;
    o->req = false;
    o->tx_scale = 1.0f / (2147483648.0f * (tx_level > 0.0f ? tx_level : 0.5f));
    o->tx_q = tx_conj ? -o->tx_scale : o->tx_scale;
    o->rx_scale = 1.0f / 2147483648.0f;
    o->rx_q = rx_conj ? -o->rx_scale : o->rx_scale;
}

void m33_obs_request(struct m33_obs *o, uint8_t kind, const struct otx_config *c,
                     otx_c32 pair)
{
    o->req_kind = kind;
    o->req_cfg = *c;
    o->req_pair = pair;
    o->req = true;
}

void m33_obs_begin(struct m33_obs *o, uint32_t burst)
{
    if (!o->req)
        return;
    o->req = false;
    if (o->state != M33_OBS_IDLE)
        return;  /* the last one is not done: this burst is not observed */
    const struct otx_config *c = &o->req_cfg;
    const int64_t span = (int64_t)c->lag_max - c->lag_min;
    o->burst = burst;
    o->kind = o->req_kind;
    o->cfg = *c;
    o->pair = o->req_pair;
    o->f_start = 0;
    o->ntx = 0;
    o->nrx = 0;
    o->ended = false;
    o->cut = false;
    if (span < 2 || span > (int64_t)M33_OBS_SPAN_MAX || c->corr_len == 0u ||
        c->skip + M33_OBS_MIN > M33_OBS_TX_MAX) {
        o->status = FART_FE_OBS_CONFIG;
        BARRIER();
        o->state = M33_OBS_FAIL;
        return;
    }
    o->status = FART_FE_OBS_DONE;
    BARRIER();
    o->state = M33_OBS_BOUND;
}

void m33_obs_place(struct m33_obs *o, uint64_t f_start)
{
    if (o->state != M33_OBS_BOUND)
        return;
    o->f_start = f_start;
    BARRIER();
    o->state = M33_OBS_CAPTURE;
}

void m33_obs_tx(struct m33_obs *o, uint64_t f, const int32_t *x, uint32_t n)
{
    if (o->state != M33_OBS_CAPTURE || o->ended || f < o->f_start)
        return;
    uint64_t k = f - o->f_start;
    uint32_t i = 0;
    /* frames in order from the first one; a frame written again (the tail
     * of the interpolator added to the next burst) is not */
    if (k != o->ntx)
        return;
    for (; i < n && k < M33_OBS_TX_MAX; i++, k++) {
        o->tx[k].re = (float)x[2u * i] * o->tx_scale;
        o->tx[k].im = (float)x[2u * i + 1u] * o->tx_q;
    }
    BARRIER();
    o->ntx = (uint32_t)k;
}

void m33_obs_end(struct m33_obs *o, bool cut)
{
    if (o->state == M33_OBS_BOUND) {
        /* not placed: no frame of it was written */
        o->status = cut ? FART_FE_OBS_CUT : FART_FE_OBS_SHORT;
        BARRIER();
        o->state = M33_OBS_FAIL;
        return;
    }
    if (o->state != M33_OBS_CAPTURE || o->ended)
        return;
    o->cut = cut;
    BARRIER();
    o->ended = true;
}

void m33_obs_rx(struct m33_obs *o, uint64_t f, const int32_t *x, uint32_t n)
{
    if (o->state != M33_OBS_CAPTURE)
        return;
    const bool ended = o->ended;
    BARRIER();
    const uint32_t ntx = o->ntx;
    const int64_t base = (int64_t)o->f_start + o->cfg.lag_min;
    const uint32_t need = ntx + (uint32_t)(o->cfg.lag_max - o->cfg.lag_min) + 1u;
    uint8_t status = FART_FE_OBS_DONE;
    int64_t k = (int64_t)f - base;
    uint32_t i = 0;

    if (k < 0) {
        if ((uint64_t)-k >= n)
            return;  /* all before the window */
        i = (uint32_t)-k;
        k = 0;
    }
    if (k > (int64_t)o->nrx && o->nrx < M33_OBS_RX_MAX) {
        status = FART_FE_OBS_GAP;  /* the intake took these frames before */
    } else {
        for (; i < n && k < (int64_t)M33_OBS_RX_MAX; i++, k++) {
            o->rx[k].re = (float)x[2u * i] * o->rx_scale;
            o->rx[k].im = (float)x[2u * i + 1u] * o->rx_q;
        }
        /* k stays where the buffer ends once it is full */
        if (k > (int64_t)M33_OBS_RX_MAX)
            k = (int64_t)M33_OBS_RX_MAX;
        if ((uint32_t)k > o->nrx)
            o->nrx = (uint32_t)k;
    }
    if (status == FART_FE_OBS_DONE && ended) {
        if (o->cut)
            status = FART_FE_OBS_CUT;
        else if (ntx < o->cfg.skip + M33_OBS_MIN)
            status = FART_FE_OBS_SHORT;
        else if (o->nrx < need)
            return;  /* the RX frames of the end are still to come */
    } else if (status == FART_FE_OBS_DONE) {
        return;
    }
    o->status = status;
    BARRIER();
    o->state = status == FART_FE_OBS_DONE ? M33_OBS_READY : M33_OBS_FAIL;
}

int m33_obs_work(struct m33_obs *o, unsigned lags, unsigned samples)
{
    switch (o->state) {
    case M33_OBS_READY:
        if (o->kind == FART_RADIO_OBS_TEMP) {
            /* the die temperature sensor: the mean of Q where it is on */
            o->n_mean = otx_sensor_mean(o->rx, o->nrx, &o->mean, &o->sd);
            if (!o->n_mean)
                o->status = FART_FE_OBS_SHORT;
            o->state = M33_OBS_DONE;
            return M33_OBS_RESULT;
        }
        otx_job_begin(&o->job, &o->cfg, o->pair, o->tx, o->ntx, o->rx, o->nrx);
        o->state = M33_OBS_WORK;
        return M33_OBS_MORE;
    case M33_OBS_WORK:
        if (otx_job_step(&o->job, lags, samples, &o->res))
            return M33_OBS_MORE;
        o->state = M33_OBS_DONE;
        return M33_OBS_RESULT;
    case M33_OBS_FAIL:
    case M33_OBS_DONE:
        return M33_OBS_RESULT;
    default:
        return M33_OBS_NONE;
    }
}

void m33_obs_take(struct m33_obs *o, struct fart_fe_obs_rec *r, uint64_t *f_start)
{
    memset(r, 0, sizeof(*r));
    r->burst = o->burst;
    r->status = o->status;
    r->kind = o->kind;
    *f_start = o->f_start;
    if (o->status == FART_FE_OBS_DONE && o->kind == FART_RADIO_OBS_TEMP) {
        r->n = o->n_mean;
        r->v.temp.mean_i = o->mean.re;
        r->v.temp.mean_q = o->mean.im;
        r->v.temp.sd_q = o->sd.im;
    } else if (o->status == FART_FE_OBS_DONE) {
        r->flags = o->res.flags;
        r->lag = o->res.lag;
        r->n = o->res.n_used;
        r->peak = o->res.peak;
        r->v.txdc.residual_i = o->res.residual.re;
        r->v.txdc.residual_q = o->res.residual.im;
        r->v.txdc.gain_i = o->res.gain.re;
        r->v.txdc.gain_q = o->res.gain.im;
        r->v.txdc.evm = o->res.evm;
    }
    BARRIER();
    o->state = M33_OBS_IDLE;
}
