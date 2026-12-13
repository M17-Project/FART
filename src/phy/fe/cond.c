/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Stage cond of the front end: DC removal and decimation (fart/fe.h). */
#include <complex.h>
#include <math.h>
#include <string.h>

#include "fart/fe.h"
#include "fe_mem.h"

struct fart_fe_cond {
    struct fart_fe_cond_config cfg;
    fart_fir_decim_t *decim;    /* NULL for decim 1 */
    fart_cf32_t *x;             /* one group of decim frames as float */
    fart_cf32_t *acc;           /* block under construction */
    uint32_t acc_n, acc_muted;
    float dc_re, dc_im;         /* estimate in use */
    float floor_p;              /* noise floor of the tracker */
    float cal_re, cal_im;       /* first estimate, summed */
    unsigned cal_left;
    bool broken;                /* bad DC reported in this stream */
};

/* time of the first DC estimate of a stream, microseconds */
#define STREAM_DC_CAL_US 50000u

void fart_fe_cond_stream(struct fart_fe_cond_config *c, unsigned decim,
                         uint32_t sample_rate, uint32_t block_len,
                         float dc_corner_hz, bool conj)
{
    memset(c, 0, sizeof(*c));
    c->decim = decim;
    c->fir_m = FART_FE_STREAM_FIR_M;
    c->fir_as = FART_FE_STREAM_FIR_AS;
    c->block_len = block_len;
    c->cal_blocks = (unsigned)((uint64_t)STREAM_DC_CAL_US * sample_rate /
                               1000000u / block_len) + 1u;
    c->dc_beta = 1.0f - expf(-2.0f * (float)M_PI * dc_corner_hz *
                             (float)block_len / (float)sample_rate);
    c->dc_off = dc_corner_hz < 0;
    c->conj = conj;
    c->bad_dc = 0.5f;
}

static bool cfg_ok(const struct fart_fe_cond_config *c)
{
    return c && (c->decim == 1 || c->decim == 2 || c->decim == 4 ||
                 c->decim == 8) && c->block_len > 0 && c->cal_blocks > 0 &&
           (c->decim == 1 || c->fir_m > 0);
}

static fart_fe_cond_t *layout(struct fe_mem *m,
                              const struct fart_fe_cond_config *cfg)
{
    fart_fe_cond_t *c = fe_mem_take(m, sizeof(*c));
    fart_cf32_t *x = fe_mem_take(m, cfg->decim * sizeof(fart_cf32_t));
    fart_cf32_t *acc = fe_mem_take(m, cfg->block_len * sizeof(fart_cf32_t));
    size_t dn = cfg->decim > 1 ? fart_fir_decim_mem_size(cfg->decim, cfg->fir_m)
                               : 0;
    void *dm = dn ? fe_mem_take(m, dn) : NULL;
    if (!c)
        return NULL;
    c->x = x;
    c->acc = acc;
    c->decim = dm ? fart_fir_decim_init(dm, dn, cfg->decim, cfg->fir_m,
                                        cfg->fir_as)
                  : NULL;
    return c;
}

size_t fart_fe_cond_mem_size(const struct fart_fe_cond_config *cfg)
{
    struct fe_mem m;
    if (!cfg_ok(cfg))
        return 0;
    fe_mem_start(&m, NULL, 0);
    layout(&m, cfg);
    return fe_mem_size(&m);
}

fart_fe_cond_t *fart_fe_cond_init(void *mem, size_t size,
                                  const struct fart_fe_cond_config *cfg)
{
    struct fe_mem m;
    if (!cfg_ok(cfg) || !mem || size < fart_fe_cond_mem_size(cfg))
        return NULL;
    fe_mem_start(&m, mem, size);
    fart_fe_cond_t *c = layout(&m, cfg);
    if (!c || !c->x || !c->acc || (cfg->decim > 1 && !c->decim))
        return NULL;
    c->cfg = *cfg;
    if (c->decim) {
        /* pass band gain 1: the scale from the response to a constant */
        unsigned n = 4 * cfg->fir_m + 4;
        fart_cf32_t last = 0;
        for (unsigned i = 0; i < cfg->decim; i++)
            c->x[i] = 1.0f;
        for (unsigned i = 0; i < n; i++)
            fart_fir_decim_execute(c->decim, c->x, &last);
        fart_fir_decim_set_scale(c->decim, 1.0f / crealf(last));
        fart_fir_decim_reset(c->decim);
    }
    c->cal_left = cfg->cal_blocks;
    return c;
}

void fart_fe_cond_restart(fart_fe_cond_t *c)
{
    c->cal_left = c->cfg.cal_blocks;
    /* The estimate in use is removed from the samples of the first
     * blocks, so their mean is only what is left of the DC. The sum
     * starts from the estimate in use and ends at the DC of the new
     * stream. */
    c->cal_re = c->dc_re;
    c->cal_im = c->dc_im;
    c->floor_p = 0;
    c->acc_n = c->acc_muted = 0;
    c->broken = false;
    if (c->decim)
        fart_fir_decim_reset(c->decim);
}

/* A complete block. Returns 1 if the DC estimate became bad. */
static int block_done(fart_fe_cond_t *c, bool track, fart_fe_block_fn out,
                      void *user)
{
    const uint32_t L = c->cfg.block_len;
    const float n = (float)L;
    float sr = 0, si = 0, p = 0;
    int bad = 0;

    if (c->cal_left) {
        /* First DC estimate: the estimate in use plus the mean of the
         * first blocks. They are not delivered; the sample clock starts
         * after them. */
        for (uint32_t i = 0; i < L; i++) {
            sr += crealf(c->acc[i]);
            si += cimagf(c->acc[i]);
        }
        c->cal_re += sr / n / (float)c->cfg.cal_blocks;
        c->cal_im += si / n / (float)c->cfg.cal_blocks;
        if (--c->cal_left == 0 && !c->cfg.dc_off) {
            c->dc_re = c->cal_re;
            c->dc_im = c->cal_im;
        }
        return 0;
    }
    if (c->acc_muted == 0 && !c->cfg.dc_off && track) {
        /* The tracker. The estimate was removed before the decimator; it
         * follows the mean of what is left, but only in blocks without
         * signal (power near the floor), so a burst does not pull it. */
        for (uint32_t i = 0; i < L; i++) {
            float re = crealf(c->acc[i]), im = cimagf(c->acc[i]);

            sr += re;
            si += im;
            p += re * re + im * im;
        }
        sr /= n;
        si /= n;
        p /= n;
        if (c->floor_p <= 0 || p < c->floor_p)
            c->floor_p = p;
        else
            c->floor_p *= 1.0005f;
        if (p <= 8.0f * c->floor_p) {
            c->dc_re += c->cfg.dc_beta * sr;
            c->dc_im += c->cfg.dc_beta * si;
        }
        if ((fabsf(c->dc_re) > c->cfg.bad_dc || fabsf(c->dc_im) > c->cfg.bad_dc) &&
            !c->broken) {
            c->broken = true;
            bad = 1;
        }
    }
    out(user, c->acc, c->acc_muted != 0);
    return bad;
}

int fart_fe_cond_period(fart_fe_cond_t *c, const int32_t *iq, size_t frames,
                        bool mute, bool track, fart_fe_block_fn out,
                        void *user)
{
    const float scale = 1.0f / 2147483648.0f;
    float dre = c->dc_re, dim = c->dc_im;
    const unsigned D = c->cfg.decim;
    size_t nd = frames / D;
    int bad = 0;

    if (!iq)
        mute = true;
    for (size_t g = 0; g < nd; g++) {
        fart_cf32_t y;

        if (mute) {
            memset(c->x, 0, D * sizeof(fart_cf32_t));
        } else {
            const int32_t *f = iq + 2 * g * D;

            for (unsigned i = 0; i < D; i++) {
                float re = (float)f[2 * i] * scale;
                float im = (float)f[2 * i + 1] * scale;

                if (c->cfg.conj)
                    im = -im;
                c->x[i] = (re - dre) + (im - dim) * I;
            }
        }
        if (c->decim)
            fart_fir_decim_execute(c->decim, c->x, &y);
        else
            y = c->x[0];
        c->acc[c->acc_n++] = y;
        if (mute)
            c->acc_muted++;
        if (c->acc_n == c->cfg.block_len) {
            bad |= block_done(c, track, out, user);
            c->acc_n = 0;
            c->acc_muted = 0;
            /* the next block removes the estimate of this one */
            dre = c->dc_re;
            dim = c->dc_im;
        }
    }
    return bad;
}

void fart_fe_cond_dc(const fart_fe_cond_t *c, float *i, float *q)
{
    *i = c->dc_re;
    *q = c->dc_im;
}

bool fart_fe_cond_cal_bad(const fart_fe_cond_t *c)
{
    return fabsf(c->cal_re) > c->cfg.bad_dc || fabsf(c->cal_im) > c->cfg.bad_dc;
}

bool fart_fe_cond_broken(const fart_fe_cond_t *c)
{
    return c->broken;
}
