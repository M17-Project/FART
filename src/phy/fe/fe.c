/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The front end of a profile: see fart/fe.h. */
#include "fart/phy.h"
#include "fe_internal.h"

size_t fart_fe_mem_size(const struct fart_fe_rx_config *cfg)
{
    const struct fart_phy_profile *pr =
        cfg ? fart_phy_profile_get(cfg->profile) : NULL;
    if (!pr)
        return 0;
    if (pr->framing == FART_PHY_FRAMING_LINEAR)
        return lfe_mem_size(cfg);
    if (pr->framing == FART_PHY_FRAMING_GMSK)
        return gfe_mem_size(cfg);
    return 0;
}

fart_fe_t *fart_fe_init(void *mem, size_t size,
                        const struct fart_fe_rx_config *cfg,
                        const struct fart_fe_sink *sink)
{
    const struct fart_phy_profile *pr =
        cfg ? fart_phy_profile_get(cfg->profile) : NULL;
    if (!pr || !mem)
        return NULL;
    if (pr->framing == FART_PHY_FRAMING_LINEAR)
        return lfe_init(mem, size, cfg, sink);
    if (pr->framing == FART_PHY_FRAMING_GMSK)
        return gfe_init(mem, size, cfg, sink);
    return NULL;
}

void fart_fe_samples(fart_fe_t *fe, const fart_cf32_t *iq, size_t n,
                     fart_sample_t first)
{
    fe->ops->samples(fe, iq, n, first);
}

void fart_fe_gap(fart_fe_t *fe)
{
    fe->ops->gap(fe);
}

bool fart_fe_busy(const fart_fe_t *fe)
{
    return fe->ops->busy(fe);
}

int fart_fe_set_carrier_cancel(fart_fe_t *fe, bool on)
{
    return fe->ops->set_carrier_cancel ? fe->ops->set_carrier_cancel(fe, on)
                                       : -1;
}

int fart_fe_set_capture(fart_fe_t *fe, float margin_db)
{
    return fe->ops->set_capture ? fe->ops->set_capture(fe, margin_db) : -1;
}

int fart_fe_set_equaliser(fart_fe_t *fe, unsigned ff, unsigned fb)
{
    return fe->ops->set_equaliser ? fe->ops->set_equaliser(fe, ff, fb) : -1;
}

int fart_fe_set_warm_start(fart_fe_t *fe, bool on)
{
    return fe->ops->set_warm_start ? fe->ops->set_warm_start(fe, on) : -1;
}

int fart_fe_chan_source(fart_fe_t *fe, uint32_t burst, uint16_t src)
{
    if (src == FART_FE_SRC_NONE || !fe->ops->chan_source)
        return -1;
    return fe->ops->chan_source(fe, burst, src);
}

void fart_fe_get_stats(const fart_fe_t *fe, struct fart_fe_stats *st)
{
    *st = fe->st;
}

int fart_fe_set_stage(fart_fe_t *fe, enum fart_fe_stage which,
                      const struct fart_fe_stage_ops *ops, void *ctx)
{
    switch (which) {
    case FART_FE_STAGE_DET:
        if (ops && !ops->det)
            return -1;
        fe->det_ops = ops;
        fe->det_ctx = ctx;
        return 0;
    case FART_FE_STAGE_DEMAP:
        if (fe->framing != FART_PHY_FRAMING_LINEAR || (ops && !ops->demap))
            return -1;
        fe->demap_ops = ops;
        fe->demap_ctx = ctx;
        return 0;
    }
    return -1;
}
