/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Inner loops of the burst detector, see kernels.h. */
#include "kernels.h"

void fart_kern_firc_c(const float *x, const float *h2, unsigned nv, float *y)
{
    float a0 = 0, a1 = 0, a2 = 0, a3 = 0;
    for (unsigned i = 0; i < nv; i++) {
        a0 += x[4 * i] * h2[4 * i];
        a1 += x[4 * i + 1] * h2[4 * i + 1];
        a2 += x[4 * i + 2] * h2[4 * i + 2];
        a3 += x[4 * i + 3] * h2[4 * i + 3];
    }
    y[0] = a0 + a2;
    y[1] = a1 + a3;
}

void fart_kern_firc2_c(const float *x, const float *h0, const float *h1,
                       unsigned nv, float *y0, float *y1)
{
    fart_kern_firc_c(x, h0, nv, y0);
    fart_kern_firc_c(x, h1, nv, y1);
}

void fart_kern_firc_blk_c(const float *x, const float *h2, unsigned nv,
                          unsigned n, float *y)
{
    for (unsigned k = 0; k < n; k++)
        fart_kern_firc_c(x + 2 * k, h2, nv, y + 2 * k);
}

void fart_kern_firc2_blk_c(const float *x, const float *h0, const float *h1,
                           unsigned nv, unsigned n, float *y)
{
    for (unsigned k = 0; k < n; k++)
        fart_kern_firc2_c(x + 2 * k, h0, h1, nv, y + 4 * k, y + 4 * k + 2);
}

float fart_kern_corr1_c(const float *a, const float *p, unsigned n)
{
    float r0 = 0, r1 = 0, r2 = 0, r3 = 0;
    for (unsigned i = 0; i < n; i += 4) {
        r0 += a[i] * p[i];
        r1 += a[i + 1] * p[i + 1];
        r2 += a[i + 2] * p[i + 2];
        r3 += a[i + 3] * p[i + 3];
    }
    return ((r0 + r1) + r2) + r3;
}

#if (defined(__GNUC__) || defined(__clang__)) && !defined(FART_PHY_NO_VECTOR)

typedef float v4f __attribute__((vector_size(16), may_alias, aligned(4)));

void fart_kern_firc_v(const float *x, const float *h2, unsigned nv, float *y)
{
    v4f acc = { 0, 0, 0, 0 };
    for (unsigned i = 0; i < nv; i++)
        acc += *(const v4f *)(x + 4 * i) * *(const v4f *)(h2 + 4 * i);
    y[0] = acc[0] + acc[2];
    y[1] = acc[1] + acc[3];
}

/* Both filters in one pass: the samples are loaded once, and the two
 * sums are independent, so the adds of one wait less for the other.
 * Each sum keeps the order of fart_kern_firc_v. */
void fart_kern_firc2_v(const float *x, const float *h0, const float *h1,
                       unsigned nv, float *y0, float *y1)
{
    v4f a0 = { 0, 0, 0, 0 }, a1 = { 0, 0, 0, 0 };
    for (unsigned i = 0; i < nv; i++) {
        v4f v = *(const v4f *)(x + 4 * i);
        a0 += v * *(const v4f *)(h0 + 4 * i);
        a1 += v * *(const v4f *)(h1 + 4 * i);
    }
    y0[0] = a0[0] + a0[2];
    y0[1] = a0[1] + a0[3];
    y1[0] = a1[0] + a1[2];
    y1[1] = a1[1] + a1[3];
}

/* Two outputs per loop: two independent sums, each in the order of
 * fart_kern_firc_v. */
void fart_kern_firc_blk_v(const float *x, const float *h2, unsigned nv,
                          unsigned n, float *y)
{
    unsigned k = 0;

    for (; k + 2 <= n; k += 2) {
        const float *xa = x + 2 * k, *xb = xa + 2;
        v4f a = { 0, 0, 0, 0 }, b = { 0, 0, 0, 0 };

        for (unsigned i = 0; i < nv; i++) {
            v4f g = *(const v4f *)(h2 + 4 * i);

            a += *(const v4f *)(xa + 4 * i) * g;
            b += *(const v4f *)(xb + 4 * i) * g;
        }
        y[2 * k] = a[0] + a[2];
        y[2 * k + 1] = a[1] + a[3];
        y[2 * k + 2] = b[0] + b[2];
        y[2 * k + 3] = b[1] + b[3];
    }
    for (; k < n; k++)
        fart_kern_firc_v(x + 2 * k, h2, nv, y + 2 * k);
}

/* Two outputs per loop: four independent sums. The samples of output
 * k + 1 start one complex sample (two floats) later, so they are an
 * unaligned load of the same buffer. */
void fart_kern_firc2_blk_v(const float *x, const float *h0, const float *h1,
                           unsigned nv, unsigned n, float *y)
{
    unsigned k = 0;

    for (; k + 2 <= n; k += 2) {
        const float *xa = x + 2 * k, *xb = xa + 2;
        v4f a0 = { 0, 0, 0, 0 }, a1 = { 0, 0, 0, 0 };
        v4f b0 = { 0, 0, 0, 0 }, b1 = { 0, 0, 0, 0 };

        for (unsigned i = 0; i < nv; i++) {
            v4f va = *(const v4f *)(xa + 4 * i);
            v4f vb = *(const v4f *)(xb + 4 * i);
            v4f g0 = *(const v4f *)(h0 + 4 * i);
            v4f g1 = *(const v4f *)(h1 + 4 * i);

            a0 += va * g0;
            a1 += va * g1;
            b0 += vb * g0;
            b1 += vb * g1;
        }
        y[4 * k] = a0[0] + a0[2];
        y[4 * k + 1] = a0[1] + a0[3];
        y[4 * k + 2] = a1[0] + a1[2];
        y[4 * k + 3] = a1[1] + a1[3];
        y[4 * k + 4] = b0[0] + b0[2];
        y[4 * k + 5] = b0[1] + b0[3];
        y[4 * k + 6] = b1[0] + b1[2];
        y[4 * k + 7] = b1[1] + b1[3];
    }
    for (; k < n; k++)
        fart_kern_firc2_v(x + 2 * k, h0, h1, nv, y + 4 * k, y + 4 * k + 2);
}

float fart_kern_corr1_v(const float *a, const float *p, unsigned n)
{
    v4f r = { 0, 0, 0, 0 };
    for (unsigned i = 0; i < n; i += 4)
        r += *(const v4f *)(a + i) * *(const v4f *)(p + i);
    return ((r[0] + r[1]) + r[2]) + r[3];
}

int fart_kern_have_vector(void)
{
    return 1;
}

#else

void fart_kern_firc_v(const float *x, const float *h2, unsigned nv, float *y)
{
    fart_kern_firc_c(x, h2, nv, y);
}

void fart_kern_firc2_v(const float *x, const float *h0, const float *h1,
                       unsigned nv, float *y0, float *y1)
{
    fart_kern_firc2_c(x, h0, h1, nv, y0, y1);
}

void fart_kern_firc2_blk_v(const float *x, const float *h0, const float *h1,
                           unsigned nv, unsigned n, float *y)
{
    fart_kern_firc2_blk_c(x, h0, h1, nv, n, y);
}

void fart_kern_firc_blk_v(const float *x, const float *h2, unsigned nv,
                          unsigned n, float *y)
{
    fart_kern_firc_blk_c(x, h2, nv, n, y);
}

float fart_kern_corr1_v(const float *a, const float *p, unsigned n)
{
    return fart_kern_corr1_c(a, p, n);
}

int fart_kern_have_vector(void)
{
    return 0;
}

#endif
