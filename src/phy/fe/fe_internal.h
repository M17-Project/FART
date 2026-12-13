/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Common part of the front ends of the framings (fart/fe.h). */
#ifndef FART_FE_INTERNAL_H
#define FART_FE_INTERNAL_H

#include "fart/fe.h"

/* The piece of fart_fe_rx_config.block without a value. */
#define FE_BLOCK_DEFAULT 4096u

struct fe_ops {
    void (*samples)(fart_fe_t *fe, const fart_cf32_t *iq, size_t n,
                    fart_sample_t first);
    void (*gap)(fart_fe_t *fe);
    bool (*busy)(const fart_fe_t *fe);
    int (*set_carrier_cancel)(fart_fe_t *fe, bool on);
    int (*set_capture)(fart_fe_t *fe, float margin_db);
    int (*set_equaliser)(fart_fe_t *fe, unsigned ff, unsigned fb);
    int (*set_warm_start)(fart_fe_t *fe, bool on);
    int (*chan_source)(fart_fe_t *fe, uint32_t burst, uint16_t src);
};

/* First member of the front end of each framing. */
struct fart_fe {
    const struct fe_ops *ops;
    struct fart_fe_sink sink;
    uint8_t framing;
    uint32_t burst;          /* number of the open (or the last) burst */
    struct fart_fe_stats st;
    /* stage table (fart_fe_set_stage()); NULL: the C implementation */
    const struct fart_fe_stage_ops *det_ops, *demap_ops;
    void *det_ctx, *demap_ctx;
};

/* An event of the open burst to the back end. */
static inline void fe_emit(struct fart_fe *fe, struct fart_fe_event *ev,
                           const void *data, size_t len)
{
    ev->framing = fe->framing;
    ev->burst = fe->burst;
    if (fe->sink.event)
        fe->sink.event(fe->sink.user, ev, data, len);
}

/* GMSK burst framing (gfe.c). */
size_t gfe_mem_size(const struct fart_fe_rx_config *cfg);
fart_fe_t *gfe_init(void *mem, size_t size, const struct fart_fe_rx_config *cfg,
                    const struct fart_fe_sink *sink);

/* Linear framing (lfe.c). */
size_t lfe_mem_size(const struct fart_fe_rx_config *cfg);
fart_fe_t *lfe_init(void *mem, size_t size, const struct fart_fe_rx_config *cfg,
                    const struct fart_fe_sink *sink);

#endif
