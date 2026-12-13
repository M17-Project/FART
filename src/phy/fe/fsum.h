/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Compensated sum in float (Neumaier's variant of the Kahan sum) for the
 * sums over a sliding window of the receivers: the power over the sync
 * word of the detectors, the mean of their filter output, the power gate
 * of the capture search. Such a sum adds the new sample and takes away
 * the oldest one at every sample, for as long as the receiver runs. In
 * plain float the rounding errors of a strong burst would stay in the sum
 * after the burst has left the window and swamp the noise floor. The
 * compensation c keeps the low digits that the sum s lost, so s + c is
 * the sum to about the precision of double.
 *
 * Built without -ffast-math: reassociation would remove the compensation.
 */
#ifndef FART_PHY_FSUM_H
#define FART_PHY_FSUM_H

#include <math.h>

struct fart_fsum {
    float s, c;
};

static inline void fart_fsum_add(struct fart_fsum *a, float x)
{
    float t = a->s + x;
    if (fabsf(a->s) >= fabsf(x))
        a->c += (a->s - t) + x;
    else
        a->c += (x - t) + a->s;
    a->s = t;
}

static inline float fart_fsum_get(const struct fart_fsum *a)
{
    return a->s + a->c;
}

/* Sum of n values of one sign (powers), to start a sum again from its
 * window. A plain float sum of such values has an error of at most n eps
 * of the sum itself, so no compensation is needed here: the error that
 * the compensation is for comes from values that have left the window. */
static inline struct fart_fsum fart_fsum_of(const float *x, unsigned n)
{
    float s = 0.0f;
    for (unsigned i = 0; i < n; i++)
        s += x[i];
    return (struct fart_fsum){ s, 0.0f };
}

#endif
