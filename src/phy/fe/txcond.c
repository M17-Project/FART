/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Stage txcond: samples of a burst at the profile rate to raw frames of
 * the transceiver. See fart/fe.h.
 */
#include <math.h>
#include <string.h>

#include "fart/fe.h"
#include "fe_mem.h"

/* The largest float below 2^31: the limit of a converter value. */
#define TXC_MAX 2147483520.0f

struct fart_fe_txcond {
    struct fart_fe_txcond_config cfg;
    float scale;               /* level times the full scale             */
    fart_fir_interp_t *ip;     /* NULL for interp 1                      */
    fart_cf32_t *up;           /* max_in interp samples                  */
};

static bool txc_valid(const struct fart_fe_txcond_config *c)
{
    return (c->interp == 1 || c->interp == 2 || c->interp == 4 ||
            c->interp == 8) &&
           c->fir_m > 0 && c->max_in >= 2u * c->fir_m &&
           c->level > 0.0f && c->level <= 1.0f;
}

static fart_fe_txcond_t *txc_layout(struct fe_mem *m,
                                    const struct fart_fe_txcond_config *cfg,
                                    void **ip_mem, size_t *ip_size)
{
    fart_fe_txcond_t *c = fe_mem_take(m, sizeof(*c));
    fart_cf32_t *up = NULL;
    *ip_mem = NULL;
    *ip_size = 0;
    if (cfg->interp > 1) {
        up = fe_mem_take(m, (size_t)cfg->max_in * cfg->interp *
                                sizeof(fart_cf32_t));
        *ip_size = fart_fir_interp_mem_size(cfg->interp, cfg->fir_m);
        *ip_mem = fe_mem_take(m, *ip_size);
    }
    if (!c)
        return NULL;
    c->up = up;
    return c;
}

void fart_fe_txcond_stream(struct fart_fe_txcond_config *c, unsigned interp,
                           uint32_t max_in, float level, bool conj)
{
    memset(c, 0, sizeof(*c));
    c->interp = interp;
    c->fir_m = FART_FE_STREAM_FIR_M;
    c->fir_as = FART_FE_STREAM_FIR_AS;
    c->max_in = max_in;
    c->level = level;
    c->conj = conj;
}

size_t fart_fe_txcond_mem_size(const struct fart_fe_txcond_config *cfg)
{
    struct fe_mem mm;
    void *ipm;
    size_t ips;
    if (!cfg || !txc_valid(cfg))
        return 0;
    fe_mem_start(&mm, NULL, 0);
    txc_layout(&mm, cfg, &ipm, &ips);
    return fe_mem_size(&mm);
}

fart_fe_txcond_t *fart_fe_txcond_init(void *mem, size_t size,
                                      const struct fart_fe_txcond_config *cfg)
{
    struct fe_mem mm;
    void *ipm;
    size_t ips;
    if (!cfg || !txc_valid(cfg) || !mem ||
        size < fart_fe_txcond_mem_size(cfg))
        return NULL;
    fe_mem_start(&mm, mem, size);
    fart_fe_txcond_t *c = txc_layout(&mm, cfg, &ipm, &ips);
    if (!c)
        return NULL;
    c->cfg = *cfg;
    c->scale = 2147483648.0f * cfg->level;
    if (cfg->interp > 1) {
        c->ip = fart_fir_interp_init(ipm, ips, cfg->interp, cfg->fir_m,
                                     cfg->fir_as);
        if (!c->ip || !c->up)
            return NULL;
        /* a pass band gain of exactly 1: the step response settles at
         * 1 / scale */
        fart_cf32_t y[8];
        for (unsigned i = 0; i < 4u * cfg->fir_m + 4u; i++)
            fart_fir_interp_execute(c->ip, 1.0f, y);
        fart_fir_interp_set_scale(c->ip, 1.0f / crealf(y[0]));
        fart_fir_interp_reset(c->ip);
    }
    return c;
}

void fart_fe_txcond_start(fart_fe_txcond_t *c)
{
    if (c->ip)
        fart_fir_interp_reset(c->ip);
}

static inline int32_t txc_value(float v)
{
    if (v > TXC_MAX)
        v = TXC_MAX;
    if (v < -TXC_MAX)
        v = -TXC_MAX;
    return (int32_t)lrintf(v);
}

size_t fart_fe_txcond_run(fart_fe_txcond_t *c, const fart_cf32_t *x,
                          size_t n, int32_t *out)
{
    size_t frames = n * c->cfg.interp;
    if (c->ip) {
        fart_fir_interp_execute_block(c->ip, x, n, c->up);
        x = c->up;
    }
    const float s = c->scale, qs = c->cfg.conj ? -s : s;
    for (size_t i = 0; i < frames; i++) {
        out[2 * i] = txc_value(s * crealf(x[i]));
        out[2 * i + 1] = txc_value(qs * cimagf(x[i]));
    }
    return frames;
}

size_t fart_fe_txcond_end(fart_fe_txcond_t *c, int32_t *out)
{
    if (!c->ip)
        return 0;
    /* max_in >= 2 fir_m: the zeros fit into one call */
    fart_cf32_t z[2];
    size_t frames = 0;
    z[0] = z[1] = 0.0f;
    for (unsigned i = 0; i < c->cfg.fir_m; i++)
        frames += fart_fe_txcond_run(c, z, 2, out + 2 * frames);
    return frames;
}
