/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Inner loop of the LDPC decoder: one layer (one row of the base graph)
 * for n check nodes, normalised min-sum.
 *
 * For each check node i and each of its d elements e:
 *   q_e  = t_e - r_e                 variable to check message
 *   m1, m2 = the two smallest |q_e|, s = product of the signs
 *   r_e' = s sign(q_e) 3/4 (|q_e| == m1 ? m2 : m1)
 *   t_e' = q_e + r_e', limited to +-LIM
 * All values are 16-bit integers, so the portable version and the vector
 * version give the same result.
 */
#include "ldpc.h"

#define LIM 8191

void fart_ldpc_kern_layer_c(int16_t *const *t, int16_t *const *r, unsigned d,
                            unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        int16_t q[FART_LDPC_ROW_MAX];
        int m1 = 32767, m2 = 32767, s = 0;
        for (unsigned e = 0; e < d; e++) {
            int v = t[e][i] - r[e][i];
            q[e] = (int16_t)v;
            int neg = v < 0;
            int a = neg ? -v : v;
            s ^= neg;
            if (a < m1) {
                m2 = m1;
                m1 = a;
            } else if (a < m2) {
                m2 = a;
            }
        }
        m1 -= m1 >> 2;
        m2 -= m2 >> 2;
        for (unsigned e = 0; e < d; e++) {
            int v = q[e];
            int neg = v < 0;
            int a = neg ? -v : v;
            int m = (a - (a >> 2)) == m1 ? m2 : m1;
            /* two elements with the smallest value: m2 == m1 */
            if (s ^ neg)
                m = -m;
            v += m;
            if (v > LIM)
                v = LIM;
            else if (v < -LIM)
                v = -LIM;
            r[e][i] = (int16_t)m;
            t[e][i] = (int16_t)v;
        }
    }
}

#if defined(__GNUC__) && !defined(FART_PHY_NO_VECTOR)

/* v16 is the value type, with the natural alignment of the vector, so that
 * it may be a function argument: gcc 14.2 for aarch64 (Debian 13) stops
 * with an internal error on a vector argument of a smaller alignment.
 * v16m is the type of the memory access, two-byte aligned, because the
 * rows of the messages start at any int16_t. */
typedef int16_t v16 __attribute__((vector_size(16)));
typedef int16_t v16m __attribute__((vector_size(16), aligned(2), may_alias));

static inline v16 vmin(v16 a, v16 b)
{
    v16 m = a < b;
    return (a & m) | (b & ~m);
}

static inline v16 vmax(v16 a, v16 b)
{
    v16 m = a > b;
    return (a & m) | (b & ~m);
}

void fart_ldpc_kern_layer_v(int16_t *const *t, int16_t *const *r, unsigned d,
                            unsigned n)
{
    const v16 big = { 32767, 32767, 32767, 32767, 32767, 32767, 32767, 32767 };
    const v16 lim = { LIM, LIM, LIM, LIM, LIM, LIM, LIM, LIM };
    for (unsigned i = 0; i < n; i += 8) {
        v16 q[FART_LDPC_ROW_MAX];
        v16 m1 = big, m2 = big, s = big ^ big;
        for (unsigned e = 0; e < d; e++) {
            v16 v = *(const v16m *)(t[e] + i) - *(const v16m *)(r[e] + i);
            q[e] = v;
            v16 neg = v >> 15;          /* all ones if negative */
            v16 a = (v ^ neg) - neg;
            s ^= neg;
            m2 = vmin(m2, vmax(a, m1));
            m1 = vmin(m1, a);
        }
        m1 -= m1 >> 2;
        m2 -= m2 >> 2;
        for (unsigned e = 0; e < d; e++) {
            v16 v = q[e];
            v16 neg = v >> 15;
            v16 a = (v ^ neg) - neg;
            v16 eq = (a - (a >> 2)) == m1;
            v16 m = (m2 & eq) | (m1 & ~eq);
            v16 sg = s ^ neg;
            m = (m ^ sg) - sg;
            v = vmax(vmin(v + m, lim), -lim);
            *(v16m *)(r[e] + i) = m;
            *(v16m *)(t[e] + i) = v;
        }
    }
}

int fart_ldpc_kern_have_vector(void)
{
    return 1;
}

#else

void fart_ldpc_kern_layer_v(int16_t *const *t, int16_t *const *r, unsigned d,
                            unsigned n)
{
    fart_ldpc_kern_layer_c(t, r, d, n);
}

int fart_ldpc_kern_have_vector(void)
{
    return 0;
}

#endif
