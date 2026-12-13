/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Backend and control dispatch for the radio API (fart/radio.h). */
#include <errno.h>

#include "radio_internal.h"

int fart_radio_get_info(fart_radio_t *r, struct fart_radio_info *info)
{
    if (!r || !info) {
        errno = EINVAL;
        return -1;
    }
    return r->ops->get_info(r, info);
}

int fart_radio_fd(fart_radio_t *r)
{
    if (!r) {
        errno = EINVAL;
        return -1;
    }
    return r->ops->fd(r);
}

int fart_radio_recv(fart_radio_t *r, struct fart_radio_block *blk)
{
    if (!r || !blk) {
        errno = EINVAL;
        return -1;
    }
    blk->keyed = false;
    return r->ops->recv(r, blk);
}

int fart_radio_send(fart_radio_t *r, bool tx_active, const fart_cf32_t *iq)
{
    if (!r || (tx_active && !iq)) {
        errno = EINVAL;
        return -1;
    }
    return r->ops->send(r, tx_active, iq);
}

int fart_radio_send_burst(fart_radio_t *r, fart_sample_t start,
                          const fart_cf32_t *iq, size_t n, bool first,
                          bool last)
{
    if (!r || !iq || !n) {
        errno = EINVAL;
        return -1;
    }
    /* A backend without this function takes the samples block by block. */
    return r->ops->send_burst ? r->ops->send_burst(r, start, iq, n, first,
                                                   last) : 0;
}

int fart_radio_set_measure(fart_radio_t *r, bool on)
{
    if (!r) {
        errno = EINVAL;
        return -1;
    }
    if (!r->ops->set_measure) {
        errno = ENOTSUP;
        return -1;
    }
    return r->ops->set_measure(r, on);
}

int fart_radio_sleep(fart_radio_t *r, bool sleep)
{
    if (!r) {
        errno = EINVAL;
        return -1;
    }
    if (!r->ops->sleep) {
        errno = ENOTSUP;
        return -1;
    }
    return r->ops->sleep(r, sleep);
}

int fart_radio_reopen(fart_radio_t **r, const struct fart_radio_stream *s,
                      fart_radio_reopen_hook hook, void *user)
{
    if (!r || !*r || !s || !s->sample_rate) {
        errno = EINVAL;
        return -1;
    }
    if (!(*r)->ops->reopen) {
        errno = ENOTSUP;
        return -1;
    }
    return (*r)->ops->reopen(r, s, hook, user);
}

int fart_radio_set_fe(fart_radio_t *r, const struct fart_fe_settings *s)
{
    if (!r || !s) {
        errno = EINVAL;
        return -1;
    }
    if (!r->ops->set_fe) {
        errno = ENOTSUP;
        return -1;
    }
    return r->ops->set_fe(r, s);
}

int fart_radio_fe_source(fart_radio_t *r, uint32_t burst, uint16_t src)
{
    if (!r) {
        errno = EINVAL;
        return -1;
    }
    if (!r->ops->fe_source) {
        errno = ENOTSUP;
        return -1;
    }
    return r->ops->fe_source(r, burst, src);
}

int fart_radio_observe(fart_radio_t *r, const struct fart_radio_obs *o)
{
    if (!r) {
        errno = EINVAL;
        return -1;
    }
    if (!r->ops->observe) {
        errno = ENOTSUP;
        return -1;
    }
    return r->ops->observe(r, o);
}

int fart_radio_obs_take(fart_radio_t *r, char *reply, size_t cap,
                        struct fart_fe_obs_rec *fe)
{
    if (!r) {
        errno = EINVAL;
        return -1;
    }
    if (!r->ops->obs_take) {
        errno = ENOTSUP;
        return -1;
    }
    return r->ops->obs_take(r, reply, cap, fe);
}

void fart_radio_obs_cancel(fart_radio_t *r)
{
    if (r && r->ops->obs_cancel)
        r->ops->obs_cancel(r);
}

void fart_radio_close(fart_radio_t *r)
{
    if (r)
        r->ops->close(r);
}

int fart_radio_ctl_request(fart_radio_ctl_t *c, const char *request,
                           char *reply, size_t reply_cap)
{
    if (reply && reply_cap)
        reply[0] = '\0';
    if (!c || !request) {
        errno = EINVAL;
        return -1;
    }
    if (!c->ops->request) {
        errno = ENOTSUP;
        return -1;
    }
    return c->ops->request(c, request, reply, reply_cap);
}
