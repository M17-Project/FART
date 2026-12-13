/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The double build of the library (otx_double.c), behind plain types. */
#ifndef OTX_TEST_DOUBLE_H
#define OTX_TEST_DOUBLE_H

#include <stddef.h>
#include <stdint.h>

struct otxd_in {
    const float *tx, *rx;      /* interleaved I, Q                       */
    size_t n;                  /* TX samples pushed                      */
    uint32_t lag;              /* RX index of TX[0]                      */
    double rot[2], pair[2];
    uint32_t n_max;
    uint16_t skip;
};

struct otxd_out {
    double residual[2], gain[2], evm;
    unsigned flags;
};

int otxd_run(const struct otxd_in *in, struct otxd_out *out);

#endif
