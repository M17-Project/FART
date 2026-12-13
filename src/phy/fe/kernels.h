/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Inner loops of the burst detector. Each kernel has a portable C11
 * version (suffix _c) and a version with compiler vector types (suffix
 * _v, GCC and Clang, any CPU: SSE, NEON, ...). Both add in the same
 * order (four lanes, then lane 0 + 2 and 1 + 3, or ((0 + 1) + 2) + 3), and
 * the file is built without contraction to fused multiply-add, so the
 * results are bit-identical. A unit test compares them.
 *
 * Without a suffix: the version that the build selects
 * (FART_PHY_NO_VECTOR forces the portable one).
 */
#ifndef FART_PHY_KERNELS_H
#define FART_PHY_KERNELS_H

/*
 * Complex samples x (interleaved re, im) times real taps h2, where
 * h2[2 t] = h2[2 t + 1] = tap t. nv groups of 4 floats (2 samples);
 * the arrays must hold 4 nv floats. y[0] = re, y[1] = im.
 */
void fart_kern_firc_c(const float *x, const float *h2, unsigned nv, float *y);
void fart_kern_firc_v(const float *x, const float *h2, unsigned nv, float *y);

/* The same with two tap sets h0 and h1 on the same samples: y0 with
 * h0, y1 with h1, each bit-identical to fart_kern_firc. */
void fart_kern_firc2_c(const float *x, const float *h0, const float *h1,
                       unsigned nv, float *y0, float *y1);
void fart_kern_firc2_v(const float *x, const float *h0, const float *h1,
                       unsigned nv, float *y0, float *y1);

/* n outputs of fart_kern_firc on x, x + 2, ..., output k at y[2 k]. */
void fart_kern_firc_blk_c(const float *x, const float *h2, unsigned nv,
                          unsigned n, float *y);
void fart_kern_firc_blk_v(const float *x, const float *h2, unsigned nv,
                          unsigned n, float *y);

/* n outputs of fart_kern_firc2 on x, x + 2, ..., x + 2 (n - 1): output
 * k at y[4 k] (h0, re im) and y[4 k + 2] (h1). x must hold
 * 2 (n - 1) + 4 nv floats. */
void fart_kern_firc2_blk_c(const float *x, const float *h0, const float *h1,
                           unsigned nv, unsigned n, float *y);
void fart_kern_firc2_blk_v(const float *x, const float *h0, const float *h1,
                           unsigned nv, unsigned n, float *y);

/* sum a[i] p[i], i < n, n a multiple of 4. */
float fart_kern_corr1_c(const float *a, const float *p, unsigned n);
float fart_kern_corr1_v(const float *a, const float *p, unsigned n);

/* 1 if the vector versions are real vector code, 0 if they are the
 * portable code under another name. */
int fart_kern_have_vector(void);

#if defined(FART_PHY_NO_VECTOR)
#define fart_kern_firc  fart_kern_firc_c
#define fart_kern_firc2 fart_kern_firc2_c
#define fart_kern_firc2_blk fart_kern_firc2_blk_c
#define fart_kern_firc_blk fart_kern_firc_blk_c
#define fart_kern_corr1 fart_kern_corr1_c
#else
#define fart_kern_firc  fart_kern_firc_v
#define fart_kern_firc2 fart_kern_firc2_v
#define fart_kern_firc2_blk fart_kern_firc2_blk_v
#define fart_kern_firc_blk fart_kern_firc_blk_v
#define fart_kern_corr1 fart_kern_corr1_v
#endif

#endif
