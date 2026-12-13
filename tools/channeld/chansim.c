/* SPDX-License-Identifier: GPL-3.0-or-later */
/* libfartchannel: one link of fart-channeld, see chansim.h. */
#define _GNU_SOURCE
#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "chan.h"
#include "chansim.h"
#include "config.h"

struct ch_sim {
    struct ch_config cfg;
    char tx_name[CH_NAME_MAX], rx_name[CH_NAME_MAX];
    struct ch_station_state tx, rx;
    struct ch_link_state link;
    fart_cf32_t *hist;      /* hist_d past samples, then L of the block */
    uint32_t hist_d;
    uint32_t L;
    uint64_t block;
    double noise_dbfs;      /* of the receiver, resolved */
    int dirty;
};

int ch_sim_api_version(void)
{
    return CH_SIM_API_VERSION;
}

static int valid_name(const char *n)
{
    size_t k = strlen(n);
    return k > 0 && k < CH_NAME_MAX;
}

struct ch_sim *ch_sim_new(uint32_t sample_rate, uint32_t block_len,
                          uint64_t seed, const char *tx_name,
                          const char *rx_name)
{
    struct ch_sim *s;

    if (!tx_name)
        tx_name = "A";
    if (!rx_name)
        rx_name = "B";
    if (!sample_rate || !block_len || block_len > (1u << 24) ||
        !valid_name(tx_name) || !valid_name(rx_name) ||
        !strcmp(tx_name, rx_name))
        return NULL;
    s = calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    ch_config_defaults(&s->cfg);
    s->cfg.sample_rate = sample_rate;
    s->cfg.block_len = block_len;
    s->cfg.seed = seed;
    s->L = block_len;
    snprintf(s->tx_name, sizeof(s->tx_name), "%s", tx_name);
    snprintf(s->rx_name, sizeof(s->rx_name), "%s", rx_name);
    s->hist = calloc(block_len, sizeof(*s->hist));
    if (!s->hist) {
        free(s);
        return NULL;
    }
    /* the order of fart-channeld: station seeds at the join, then the
     * link seeds, then the parameters */
    ch_station_seed(&s->tx, seed, s->tx_name);
    ch_station_seed(&s->rx, seed, s->rx_name);
    ch_link_seed(&s->link, seed, s->tx_name, s->rx_name);
    s->dirty = 1;
    return s;
}

void ch_sim_free(struct ch_sim *s)
{
    if (!s)
        return;
    ch_config_free(&s->cfg);
    free(s->hist);
    free(s);
}

int ch_sim_set(struct ch_sim *s, const char *section, const char *key,
               const char *val, char *err, size_t errlen)
{
    int rc;

    if (!s || !section || !key || !val) {
        if (err && errlen)
            snprintf(err, errlen, "missing argument");
        return -1;
    }
    if (!strcmp(section, "medium")) {
        if (strcmp(key, "noise_dbfs")) {
            if (err && errlen)
                snprintf(err, errlen, "medium: only noise_dbfs can be set");
            return -1;
        }
        rc = ch_config_set_medium(&s->cfg, key, val, err, errlen);
    } else if (!strcmp(section, "link")) {
        struct ch_link_rule *r = ch_config_add_link(&s->cfg, s->tx_name,
                                                    s->rx_name, false);
        if (!r)
            return -1;
        rc = ch_link_rule_set(r, key, val, err, errlen);
    } else if (!strcmp(section, "tx") || !strcmp(section, "rx")) {
        struct ch_station_rule *r = ch_config_add_station(
            &s->cfg, section[0] == 't' ? s->tx_name : s->rx_name, false);
        if (!r)
            return -1;
        rc = ch_station_rule_set(r, key, val, err, errlen);
    } else {
        if (err && errlen)
            snprintf(err, errlen, "unknown section %s", section);
        return -1;
    }
    if (rc == 0)
        s->dirty = 1;
    return rc;
}

/* Effective parameters from the rules, as recompute() of the medium. */
static int apply(struct ch_sim *s)
{
    struct ch_station_params sp;
    struct ch_link_params lp;
    uint32_t need;

    ch_config_station(&s->cfg, s->tx_name, &sp);
    ch_station_configure(&s->tx, &sp, s->cfg.sample_rate, s->cfg.seed,
                         s->tx_name);
    ch_config_station(&s->cfg, s->rx_name, &sp);
    ch_station_configure(&s->rx, &sp, s->cfg.sample_rate, s->cfg.seed,
                         s->rx_name);
    s->noise_dbfs = isnan(sp.noise_dbfs) ? s->cfg.noise_dbfs : sp.noise_dbfs;
    ch_config_link(&s->cfg, s->tx_name, s->rx_name, &lp);
    ch_link_configure(&s->link, &lp);
    need = ch_link_history(&s->link);
    if (need != s->hist_d) {
        fart_cf32_t *h = calloc((size_t)need + s->L, sizeof(*h));
        uint32_t keep = need < s->hist_d ? need : s->hist_d;

        if (!h)
            return -1;
        memcpy(h + need - keep, s->hist + s->hist_d - keep,
               ((size_t)keep + s->L) * sizeof(*h));
        free(s->hist);
        s->hist = h;
        s->hist_d = need;
    }
    s->dirty = 0;
    return 0;
}

int ch_sim_run(struct ch_sim *s, const fart_cf32_t *tx, const uint8_t *tx_on,
               const uint8_t *rx_on, fart_cf32_t *rx, size_t nblocks)
{
    const uint32_t L = s ? s->L : 0;
    const uint32_t fs = s ? s->cfg.sample_rate : 0;

    if (!s || !tx || !rx)
        return -1;
    if (s->dirty && apply(s) < 0)
        return -1;
    for (size_t k = 0; k < nblocks; k++) {
        fart_cf32_t *x = s->hist + s->hist_d;
        fart_cf32_t *y = rx + k * L;

        if (s->hist_d)
            memmove(s->hist, s->hist + L, s->hist_d * sizeof(*s->hist));
        if (!tx_on || tx_on[k]) {
            memcpy(x, tx + k * L, L * sizeof(*x));
            ch_station_tx(&s->tx, x, L, fs);
        } else {
            memset(x, 0, L * sizeof(*x));
        }
        ch_station_tick(&s->tx, L, fs);
        ch_station_tick(&s->rx, L, fs);
        ch_link_step(&s->link, s->block, L, fs);
        memset(y, 0, L * sizeof(*y));
        if (!rx_on || rx_on[k]) {
            fart_cf32_t a = ch_link_block_gain(&s->link);

            if (a != 0.0f)
                ch_link_add(&s->link, a, x, y, L);
            ch_station_rx(&s->rx, y, L, fs, (s->block + 1) * L,
                          s->noise_dbfs);
        }
        s->block++;
    }
    return 0;
}

uint64_t ch_sim_blocks(const struct ch_sim *s)
{
    return s ? s->block : 0;
}

void ch_sim_last_gain(const struct ch_sim *s, float *re, float *im)
{
    fart_cf32_t a = s ? ch_link_block_gain(&s->link) : 0;

    if (re)
        *re = crealf(a);
    if (im)
        *im = cimagf(a);
}

void ch_sim_counters(const struct ch_sim *s, uint64_t *pulses,
                     uint64_t *qrm_samples, uint64_t *bad_blocks)
{
    if (pulses)
        *pulses = s ? s->rx.imp_pulses : 0;
    if (qrm_samples)
        *qrm_samples = s ? s->rx.qrm_samples : 0;
    if (bad_blocks)
        *bad_blocks = s ? s->link.bad_blocks : 0;
}
