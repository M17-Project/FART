/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Clear channel assessment of fartd. See cca.h. */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "fart/phy.h"
#include "cca.h"

static int cmp_float(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;
    return (x > y) - (x < y);
}

/* Sort v in place and return the median of its n values. */
static float median_sort(float *v, unsigned n)
{
    qsort(v, n, sizeof(*v), cmp_float);
    return n % 2 ? v[n / 2] : 0.5f * (v[n / 2 - 1] + v[n / 2]);
}

void fd_cca_init(struct fd_cca *c, const struct fd_cca_config *cfg)
{
    memset(c, 0, sizeof(*c));
    c->cfg = *cfg;
    if (c->cfg.min_busy_blocks < 1)
        c->cfg.min_busy_blocks = 1;
    if (c->cfg.block_len < 1)
        c->cfg.block_len = 1;
    c->floor_db = NAN;
    c->thr_db = (float)cfg->threshold_dbfs; /* auto: until the floor */

    uint64_t per = (uint64_t)cfg->sample_rate * FD_CCA_PERIOD_MS / 1000u /
                   c->cfg.block_len;
    c->per_len = per ? (uint32_t)per : 1u;
    c->per_stride = (c->per_len + FD_CCA_PERIOD_MAX - 1) / FD_CCA_PERIOD_MAX;

    uint64_t mw = (uint64_t)cfg->sample_rate * FD_CCA_MIN_WINDOW_MS / 1000u /
                  c->cfg.block_len;
    c->min_len = mw ? (uint32_t)mw : 1u;
    c->min_win = 0.0f;
}

void fd_cca_restart(struct fd_cca *c)
{
    const struct fd_cca_config cfg = c->cfg;
    const uint64_t short_runs = c->short_runs, above = c->blocks_above;
    const bool hold = c->hold_floor;

    fd_cca_init(c, &cfg);
    c->short_runs = short_runs;
    c->blocks_above = above;
    c->hold_floor = hold;
}

/* End of a period of the "mean" estimator. */
static void period_end(struct fd_cca *c)
{
    float m, lim, tmp[FD_CCA_HISTORY];
    double sum = 0.0;
    unsigned n = 0;

    if (!c->per_n)
        return;
    m = median_sort(c->per, c->per_n);
    lim = m * (float)pow(10.0, FD_CCA_OUTLIER_DB / 10.0);
    for (unsigned i = 0; i < c->per_n && c->per[i] <= lim; i++) {
        sum += c->per[i];
        n++;
    }
    c->per_n = 0;
    c->per_blocks = 0;
    c->per_skip = 0;
    if (!n || !(sum > 0.0))
        return;
    c->hist[c->hist_pos] = (float)(10.0 * log10(sum / n));
    c->hist_pos = (c->hist_pos + 1) % FD_CCA_HISTORY;
    if (c->hist_n < FD_CCA_HISTORY)
        c->hist_n++;
    memcpy(tmp, c->hist, c->hist_n * sizeof(*tmp));
    c->floor_db = median_sort(tmp, c->hist_n);
}

static void floor_mean(struct fd_cca *c, float power_db, bool idle)
{
    c->per_blocks++;
    if (idle && c->per_n < FD_CCA_PERIOD_MAX) {
        if (c->per_skip == 0)
            c->per[c->per_n++] = powf(10.0f, power_db / 10.0f);
        if (++c->per_skip >= c->per_stride)
            c->per_skip = 0;
    }
    if (c->hist_n == 0) {
        /* first estimate: as soon as there are some idle blocks */
        if (c->per_n >= FD_CCA_FIRST_BLOCKS ||
            (c->per_blocks >= c->per_len && c->per_n > 0))
            period_end(c);
        return;
    }
    if (c->per_blocks >= c->per_len) {
        /* A period with less than a quarter of idle blocks (the PHY
         * received or we sent most of the time) does not count. */
        if (c->per_n >= 8u && c->per_n * c->per_stride * 4u >= c->per_len)
            period_end(c);
        else {
            c->per_n = 0;
            c->per_blocks = 0;
            c->per_skip = 0;
        }
    }
}

static void floor_min(struct fd_cca *c, float power_db, bool idle)
{
    if (idle && power_db < c->min_win)
        c->min_win = power_db;
    if (c->min_win < 0.0f && (isnan(c->floor_db) || c->min_win < c->floor_db))
        c->floor_db = c->min_win;
    if (++c->min_blocks >= c->min_len) {
        if (c->min_win < 0.0f)
            c->floor_db = c->min_win;
        c->min_win = 0.0f;
        c->min_blocks = 0;
    }
}

bool fd_cca_block(struct fd_cca *c, float power_db, bool blanked,
                  bool phy_busy)
{
    if (blanked) {
        c->run = 0;
        c->energy_busy = false;
        return false;
    }
    bool idle = !phy_busy && !c->hold_floor;

    /* Before the first estimate (cca.h, point 4): a block above the
     * fixed threshold is a signal, not noise, for the first FD_CCA_START
     * periods. The "min" estimator takes the lowest block anyway. */
    if (c->cfg.auto_thr && c->cfg.floor == FD_CCA_FLOOR_MEAN &&
        isnan(c->floor_db) &&
        power_db > c->cfg.threshold_dbfs &&
        c->per_blocks < FD_CCA_START * c->per_len)
        idle = false;
    if (c->cfg.floor == FD_CCA_FLOOR_MIN)
        floor_min(c, power_db, idle);
    else
        floor_mean(c, power_db, idle);
    if (c->cfg.auto_thr)
        c->thr_db = isnan(c->floor_db) ? (float)c->cfg.threshold_dbfs
                                       : c->floor_db + (float)c->cfg.margin_db;

    if (power_db > c->thr_db) {
        c->run++;
        c->blocks_above++;
    } else {
        if (c->run > 0 && c->run < c->cfg.min_busy_blocks)
            c->short_runs++;
        c->run = 0;
    }
    c->energy_busy = c->run >= c->cfg.min_busy_blocks;
    return phy_busy || c->energy_busy;
}

/* ------------------------------------------------------------ timing */

/* Lead and sync symbols of each framing (see cca.h). */
#define SYNC_SYMS_BURST  50u
#define SYNC_SYMS_LINEAR 64u

double fd_cca_sync_us(uint32_t profile)
{
    const struct fart_phy_profile *p;
    const struct fart_phy_linear_profile *lp;

    if (!profile)
        return 0.0;
    p = fart_phy_profile_get(profile);
    if (!p || !p->sample_rate || !p->k)
        return 0.0;
    switch (p->framing) {
    case FART_PHY_FRAMING_GMSK:
        return SYNC_SYMS_BURST * 1e6 * p->k / p->sample_rate;
    case FART_PHY_FRAMING_LINEAR:
        lp = fart_phy_linear_profile_get(profile);
        if (!lp || !lp->symbol_rate)
            return 0.0;
        return SYNC_SYMS_LINEAR * 1e6 / lp->symbol_rate;
    default:
        return 0.0;
    }
}

double fd_cca_shortest_sync_us(uint32_t sample_rate)
{
    double best = 0.0;
    unsigned n = fart_phy_profile_count();

    for (unsigned id = 1; id <= n; id++) {
        const struct fart_phy_profile *p = fart_phy_profile_get(id);
        double s;

        if (!p || p->sample_rate != sample_rate)
            continue;
        s = fd_cca_sync_us(id);
        if (s > 0.0 && (best == 0.0 || s < best))
            best = s;
    }
    return best;
}

unsigned fd_cca_auto_min_busy(double block_us, double pulse_us,
                              double sync_us)
{
    long n, cap;

    if (!(block_us > 0.0))
        return 1;
    n = (long)floor(pulse_us / block_us) + 2;
    if (sync_us > 0.0) {
        cap = (long)floor(sync_us / block_us) - 1;
        if (n > cap)
            n = cap;
    }
    return n < 1 ? 1u : (unsigned)n;
}
