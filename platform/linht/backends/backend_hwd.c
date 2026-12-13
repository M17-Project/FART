/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The radio backend linht-hwd of the LinHT: the A55 alone. The samples of
 * the SX1255 come through ALSA (the sample path alsa of the core), the
 * whole receiver and transmitter run in fartd, and fart-linht-ctl, the
 * helper of [radio] ctl_cmd, owns the RF path. linht-m33 (m33/) is the
 * other LinHT backend with the same control; one line of fartd.ini and a
 * restart choose between them, and fart-mode radio-owner gives SAI1 to
 * the backend that the line names.
 */
#include "backend.h"

static fart_radio_t *hwd_open(const struct fd_config *cfg, fart_radio_ctl_t *ctl,
                              const struct fart_fe_sink *sink)
{
    return fd_backend_alsa.open(cfg, ctl, sink);
}

static void hwd_show(fart_radio_t *r, struct obuf *b)
{
    fd_backend_alsa.show(r, b);
}

static unsigned hwd_faults(fart_radio_t *r, struct fd_fault *f, unsigned max)
{
    return fd_backend_alsa.faults(r, f, max);
}

const struct fd_backend fd_backend_linht_hwd = {
    .name = "linht-hwd",
    .flags = FD_BACKEND_RECOVER,
    .ctl_open = fd_ctl_helper_open,
    .open = hwd_open,
    .show = hwd_show,
    .faults = hwd_faults,
};
