/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Internal backend interface. Every backend embeds struct fart_radio as
 * its first member and fills the ops table. radio.c only dispatches.
 */
#ifndef FART_RADIO_INTERNAL_H
#define FART_RADIO_INTERNAL_H

#include "fart/radio.h"

struct fart_radio_ops {
    int  (*get_info)(fart_radio_t *r, struct fart_radio_info *info);
    int  (*fd)(fart_radio_t *r);
    int  (*recv)(fart_radio_t *r, struct fart_radio_block *blk);
    int  (*send)(fart_radio_t *r, bool tx_active, const fart_cf32_t *iq);
    /* Optional (NULL = not used): see fart_radio_send_burst. */
    int  (*send_burst)(fart_radio_t *r, fart_sample_t start,
                       const fart_cf32_t *iq, size_t n, bool first,
                       bool last);
    void (*close)(fart_radio_t *r);
    /* Optional (NULL = not used): see fart_radio_set_measure. */
    int  (*set_measure)(fart_radio_t *r, bool on);
    /* Optional (NULL = ENOTSUP): see fart_radio_sleep. */
    int  (*sleep)(fart_radio_t *r, bool sleep);
    /* Optional (NULL = ENOTSUP): see fart_radio_reopen. A backend that
     * makes a new handle frees the old one and stores the new one in *r
     * (NULL when no stream runs). */
    int  (*reopen)(fart_radio_t **r, const struct fart_radio_stream *s,
                   fart_radio_reopen_hook hook, void *user);
    /* Optional (NULL = ENOTSUP): see fart_radio_set_fe. */
    int  (*set_fe)(fart_radio_t *r, const struct fart_fe_settings *s);
    /* Optional (NULL = ENOTSUP): see fart_radio_fe_source. */
    int  (*fe_source)(fart_radio_t *r, uint32_t burst, uint16_t src);
    /* Optional (NULL = ENOTSUP): see fart_radio_observe and
     * fart_radio_obs_take. */
    int  (*observe)(fart_radio_t *r, const struct fart_radio_obs *o);
    int  (*obs_take)(fart_radio_t *r, char *reply, size_t cap,
                     struct fart_fe_obs_rec *fe);
    /* Optional (NULL = nothing to cancel): see fart_radio_obs_cancel. */
    void (*obs_cancel)(fart_radio_t *r);
};

struct fart_radio {
    const struct fart_radio_ops *ops;
};

#endif /* FART_RADIO_INTERNAL_H */
