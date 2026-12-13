/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The library built in double precision (OTX_DOUBLE), with the function
 * names otxd_*, for the precision test: the same source as the float
 * build, so the difference is the precision alone.
 */
#define OTX_DOUBLE 1
#include "../otxcal.c"

#include "otx_double.h"

int otxd_run(const struct otxd_in *in, struct otxd_out *out)
{
    struct otx_config c;
    struct otx_est e;
    struct otx_result r;
    otx_c32 pair = { in->pair[0], in->pair[1] };
    size_t done = 0;

    memset(&c, 0, sizeof(c));
    c.rot.re = in->rot[0];
    c.rot.im = in->rot[1];
    c.n_max = in->n_max;
    c.skip = in->skip;
    otx_begin(&e, &c, pair, in->lag);
    while (done < in->n) {
        enum { CH = 1000 };
        otx_c32 tx[CH], rx[CH];
        size_t m = in->n - done < CH ? in->n - done : CH;

        for (size_t i = 0; i < m; i++) {
            tx[i].re = in->tx[2 * (done + i)];
            tx[i].im = in->tx[2 * (done + i) + 1];
            rx[i].re = in->rx[2 * (in->lag + done + i)];
            rx[i].im = in->rx[2 * (in->lag + done + i) + 1];
        }
        otx_push(&e, &c, tx, rx, m);
        done += m;
    }
    otx_end(&e, &r);
    out->residual[0] = r.residual.re;
    out->residual[1] = r.residual.im;
    out->gain[0] = r.gain.re;
    out->gain[1] = r.gain.im;
    out->evm = r.evm;
    out->flags = r.flags;
    return 0;
}
