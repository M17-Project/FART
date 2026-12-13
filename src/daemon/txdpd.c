/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Lookup table predistortion of the station (experimental, off by
 * default): [radio] tx_dpd names a table file (fart/dpd.h) with one table
 * per TX power level. The station applies the table of its current level
 * to every burst of a linear profile, after the PHY (and its low-IF
 * shift) and before the TX DC correction. The constant envelope of
 * profile 1 needs none and gets none. A level without a table is sent as
 * it is. "fartctl dpd" shows the state, "dpd reload" reads the file
 * again (after a new learning step on the bench), "dpd off" and "dpd on"
 * switch it.
 */
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "station.h"

int fd_dpd_load(struct fd_station *st, const char *path, char *err,
                size_t errlen)
{
    struct fart_dpd_set *s;
    int n;

    if (!path || !*path) {
        free(st->dpd);
        st->dpd = NULL;
        st->dpd_path[0] = 0;
        fd_dpd_update_peak(st);
        return 0;
    }
    s = malloc(sizeof(*s));
    if (!s) {
        snprintf(err, errlen, "out of memory");
        return -1;
    }
    n = fart_dpd_set_load(s, path, err, errlen);
    if (n < 0) {
        free(s);
        return -1;
    }
    free(st->dpd);
    st->dpd = s;
    if (path != st->dpd_path)
        snprintf(st->dpd_path, sizeof(st->dpd_path), "%s", path);
    st->dpd_enable = true;
    fd_dpd_update_peak(st);
    fd_log(FD_LOG_INFO, "tx_dpd: %s, %d table(s)", path, n);
    return n;
}

static bool dpd_linear(const struct fd_station *st)
{
    const struct fart_phy_profile *pr =
        fart_phy_profile_get(st->phy_info.phy_id);

    return pr && pr->framing == FART_PHY_FRAMING_LINEAR;
}

static const struct fart_rf_dpd *dpd_table(const struct fd_station *st)
{
    if (!st->dpd || !st->dpd_enable || !dpd_linear(st))
        return NULL;
    return fart_dpd_set_get(st->dpd, st->txidx);
}

void fd_dpd_apply(const struct fd_station *st, fart_cf32_t *x, size_t n)
{
    const struct fart_rf_dpd *d = dpd_table(st);

    if (d)
        fart_rf_dpd_apply(d, x, n);
}

const char *fd_dpd_state(const struct fd_station *st)
{
    if (!st->dpd)
        return "off";
    if (!st->dpd_enable)
        return "disabled";
    if (!dpd_linear(st))
        return "idle";        /* profile 1: constant envelope */
    return fart_dpd_set_get(st->dpd, st->txidx) ? "on" : "no-table";
}

/* The head room of the DAC (fd_txdc_fits) takes the largest output of
 * the tables: |x G| bounds |I| and |Q|. */
void fd_dpd_update_peak(struct fd_station *st)
{
    double pk = st->burst_peak_phy;

    if (st->dpd && st->dpd_enable && dpd_linear(st))
        for (unsigned i = 0; i < FART_DPD_LEVELS; i++) {
            const struct fart_rf_dpd *d = fart_dpd_set_get(st->dpd, i);
            double p = d ? (double)fart_dpd_peak(d, 1.0f) : 0.0;

            if (p > pk)
                pk = p;
        }
    st->burst_peak = pk;
}
