/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The radio backend virtual: the simulated medium of fart-channeld. */
#include <errno.h>
#include <string.h>

#include "backend.h"
#include "log.h"
#include "station.h"

/* [radio] sim_helper: a helper with the virtual medium, for tests of the
 * requests of the helper protocol (level, freq, rate, span). It switches
 * no RF path. Without the key the medium ignores ctl_cmd. */
static int virtual_ctl_open(const struct fd_config *cfg,
                            fart_radio_ctl_t **ctl)
{
    *ctl = NULL;
    return cfg->sim_helper ? fd_ctl_helper_open(cfg, ctl) : 0;
}

static fart_radio_t *virtual_open(const struct fd_config *cfg,
                                  fart_radio_ctl_t *ctl,
                                  const struct fart_fe_sink *sink)
{
    const struct fart_phy_profile *prof =
        fart_phy_profile_get(cfg->profile);
    fart_radio_t *r;

    (void)sink;

    /* The station rate of the profile: the backend decimates the medium
     * when the medium is faster. */
    r = fart_radio_virtual_open_rate(cfg->medium, cfg->name,
                                     prof ? prof->sample_rate : 0);
    if (!r)
        fd_log(FD_LOG_ERROR, "medium %s: %s%s", cfg->medium,
               strerror(errno), errno == EINVAL ? " (the rate of the "
               "medium is not the rate of the profile times 1, 2, 4 or 8)"
               : "");
    return r;
}

const struct fd_backend fd_backend_virtual = {
    .name = "virtual",
    .flags = FD_BACKEND_MEDIUM,
    .ctl_open = virtual_ctl_open,
    .open = virtual_open,
};
