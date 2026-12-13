/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The radio backend virtual-split: the simulated medium of fart-channeld
 * with the front end in a second process ([radio] fe_cmd, fart-fe). The
 * station gets events, block powers and spectrum rows instead of the
 * samples (the split backend of fart/radio.h), the test of a split
 * station without hardware.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "backend.h"
#include "ctl_doc.h"
#include "fart/fe_proto.h"
#include "log.h"
#include "station.h"

/* The word for /bin/sh: in single quotes, a quote as '\''. */
static int quote(char *out, size_t cap, const char *s)
{
    size_t o = 0;

    if (cap < 3)
        return -1;
    out[o++] = '\'';
    for (; *s; s++) {
        const char *q = *s == '\'' ? "'\\''" : NULL;
        size_t n = q ? 4 : 1;

        if (o + n + 2 > cap)
            return -1;
        if (q)
            memcpy(out + o, q, n);
        else
            out[o] = *s;
        o += n;
    }
    out[o++] = '\'';
    out[o] = '\0';
    return 0;
}

static fart_radio_t *split_open(const struct fd_config *cfg,
                                fart_radio_ctl_t *ctl,
                                const struct fart_fe_sink *sink)
{
    const struct fart_phy_profile *prof =
        fart_phy_profile_get(cfg->profile);
    struct fd_profile_params pp;
    struct fart_fe_settings set;
    struct fart_radio_split_config sc;
    char med[2 * sizeof(cfg->medium) + 8], name[2 * sizeof(cfg->name) + 8];
    char cmd[sizeof(cfg->fe_cmd) + sizeof(med) + sizeof(name) + 32];
    fart_radio_t *r;

    (void)ctl;
    if (!prof || !sink) {
        fd_log(FD_LOG_ERROR, "unknown PHY profile %u", cfg->profile);
        errno = EINVAL;
        return NULL;
    }
    if (quote(med, sizeof(med), cfg->medium) != 0 ||
        quote(name, sizeof(name), cfg->name) != 0 ||
        snprintf(cmd, sizeof(cmd), "%s --medium %s --name %s", cfg->fe_cmd,
                 med, name) >= (int)sizeof(cmd)) {
        fd_log(FD_LOG_ERROR, "fe_cmd: command too long");
        errno = E2BIG;
        return NULL;
    }
    fd_profile_params_get(cfg, prof->id, &pp);
    fd_fe_settings(cfg, prof, &pp, false, &set);
    set.sample_rate = prof->sample_rate; /* the stream of the start */
    memset(&sc, 0, sizeof(sc));
    sc.command = cmd;
    sc.sink = *sink;
    sc.settings = &set;
    r = fart_radio_split_open(&sc);
    if (!r)
        fd_log(FD_LOG_ERROR, "front end \"%s\": %s", cmd, strerror(errno));
    return r;
}

static void split_show(fart_radio_t *r, struct obuf *b)
{
    struct fart_radio_split_stats s;

    if (fart_radio_split_get_stats(r, &s) != 0)
        return;
    FD_RADIO_F(b, fe_blocks, "%llu", (unsigned long long)s.blocks);
    FD_RADIO_F(b, fe_events, "%llu", (unsigned long long)s.events);
    FD_RADIO_F(b, fe_event_bytes, "%llu", (unsigned long long)s.event_bytes);
    FD_RADIO_F(b, fe_rows, "%llu", (unsigned long long)s.rows);
    FD_RADIO_F(b, fe_sample_blocks, "%llu",
               (unsigned long long)s.sample_blocks);
    FD_RADIO_F(b, fe_tx_bursts, "%llu", (unsigned long long)s.tx_bursts);
    FD_RADIO_F(b, fe_tx_done, "%llu", (unsigned long long)s.tx_done);
    FD_RADIO_F(b, fe_tx_cut, "%llu", (unsigned long long)s.tx_cut);
    FD_RADIO_F(b, fe_tx_late, "%llu", (unsigned long long)s.tx_late);
    FD_RADIO_F(b, fe_tx_late_max, "%u", s.tx_late_max);
    FD_RADIO_F(b, fe_bytes_in, "%llu", (unsigned long long)s.bytes_in);
    FD_RADIO_F(b, fe_bytes_out, "%llu", (unsigned long long)s.bytes_out);
}

/* [radio] sim_helper as for the virtual medium. */
static int split_ctl_open(const struct fd_config *cfg, fart_radio_ctl_t **ctl)
{
    *ctl = NULL;
    return cfg->sim_helper ? fd_ctl_helper_open(cfg, ctl) : 0;
}

const struct fd_backend fd_backend_virtual_split = {
    .name = "virtual-split",
    .flags = FD_BACKEND_MEDIUM | FD_BACKEND_SPLIT,
    .ctl_open = split_ctl_open,
    .open = split_open,
    .show = split_show,
};
