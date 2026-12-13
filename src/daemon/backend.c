/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The table of the radio backends (backend.h) and the opening of the
 * backend of [radio] backend.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "backend.h"
#include "log.h"
#include "station.h"

/* The entries of the platforms, made by the build (fart_radio_backend()
 * in CMakeLists.txt). */
#define FD_PLATFORM_BACKEND(sym) extern const struct fd_backend sym;
#include "fd_backends_platform.h"
#undef FD_PLATFORM_BACKEND

static const struct fd_backend *const table[] = {
    &fd_backend_virtual,
    &fd_backend_virtual_split,
#ifdef FART_HAVE_ALSA
    &fd_backend_alsa,
#endif
#define FD_PLATFORM_BACKEND(sym) &sym,
#include "fd_backends_platform.h"
#undef FD_PLATFORM_BACKEND
};

#define NTABLE (sizeof(table) / sizeof(table[0]))

const struct fd_backend *fd_backend_find(const char *name)
{
    for (size_t i = 0; i < NTABLE; i++)
        if (!strcmp(table[i]->name, name))
            return table[i];
    return NULL;
}

unsigned fd_backend_flags(const char *name)
{
    const struct fd_backend *b = fd_backend_find(name);

    return b ? b->flags : 0;
}

void fd_backend_names(char *out, size_t len)
{
    size_t o = 0;

    out[0] = '\0';
    for (size_t i = 0; i < NTABLE && o < len; i++) {
        int n = snprintf(out + o, len - o, "%s%s", i ? ", " : "",
                         table[i]->name);

        if (n < 0)
            break;
        o += (size_t)n;
    }
}

void fd_radio_stream_start(const struct fd_config *cfg, uint32_t *radio_rate,
                           uint32_t *block_len, uint32_t *tx_buffer_us)
{
    struct fd_profile_params pp;

    fd_profile_params_get(cfg, cfg->profile, &pp);
    *radio_rate = (pp.set & FD_PP_RADIO_RATE) ? pp.radio_rate
                                              : cfg->radio_rate;
    *block_len = (pp.set & FD_PP_BLOCK_LEN) ? pp.block_len : cfg->block_len;
    *tx_buffer_us = (pp.set & FD_PP_TX_BUFFER) ? pp.tx_buffer_us
                                               : cfg->tx_buffer_us;
}

int fd_ctl_helper_open(const struct fd_config *cfg, fart_radio_ctl_t **ctl)
{
    char cmd[sizeof(cfg->ctl_cmd) + 96];

    *ctl = NULL;
    if (!cfg->ctl_cmd[0])
        return 0;
    if (fd_ctl_cmd_expand(cfg, cmd, sizeof(cmd)) != 0) {
        fd_log(FD_LOG_ERROR, "radio control: ctl_cmd too long");
        errno = E2BIG;
        return -1;
    }
    *ctl = fart_radio_ctl_cmd_open(cmd, 5000);
    if (!*ctl) {
        fd_log(FD_LOG_ERROR, "radio control \"%s\": %s", cmd,
               strerror(errno));
        return -1;
    }
    return 0;
}

fart_radio_t *fd_radio_open(const struct fd_config *cfg,
                            fart_radio_ctl_t **ctl,
                            const struct fart_fe_sink *sink)
{
    const struct fd_backend *b = fd_backend_find(cfg->backend);
    fart_radio_t *r;

    *ctl = NULL;
    if (!b) {
        fd_log(FD_LOG_ERROR, "radio backend \"%s\" is not known or not "
               "built in", cfg->backend);
        errno = EINVAL;
        return NULL;
    }
    if (b->ctl_open(cfg, ctl) != 0)
        return NULL;
    r = b->open(cfg, *ctl, sink);
    if (!r && *ctl) {
        int err = errno;

        (*ctl)->ops->close(*ctl);
        *ctl = NULL;
        errno = err;
    }
    return r;
}
