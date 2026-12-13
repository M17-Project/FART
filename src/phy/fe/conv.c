/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Convolutional codes and the Viterbi decoder: see conv.h. */
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "conv.h"
#include "fe_mem.h"
#include "vit.h"

static const struct conv_def conv_r12 = { 7, { 0x6d, 0x4f }, 1,
                                          { { 1 }, { 1 } } };
static const struct conv_def conv_r34 = { 7, { 0x6d, 0x4f }, 3,
                                          { { 1, 1, 0 }, { 1, 0, 1 } } };
static const struct conv_def conv_k9 = { 9, { 0x1af, 0x11d }, 1,
                                         { { 1 }, { 1 } } };

const struct conv_def *fart_conv_def(int code)
{
    switch (code) {
    case FART_PHY_FEC_CONV_R12: return &conv_r12;
    case FART_PHY_FEC_CONV_R34: return &conv_r34;
    case FART_CONV_K9_R12:      return &conv_k9;
    default:                    return NULL;
    }
}

/* Coded bits sent for the input bits of one puncturing period. */
static unsigned bits_per_period(const struct conv_def *c)
{
    unsigned n = 0;
    for (unsigned p = 0; p < c->period; p++)
        n += c->keep[0][p] + c->keep[1][p];
    return n;
}

static size_t enc_bits(const struct conv_def *c, size_t nbytes)
{
    size_t steps = 8u * nbytes + c->k - 1u;
    size_t n = steps / c->period * bits_per_period(c);
    for (unsigned p = 0; p < steps % c->period; p++)
        n += c->keep[0][p] + c->keep[1][p];
    return n;
}

size_t fart_conv_enc_bytes(int code, size_t nbytes)
{
    const struct conv_def *c = fart_conv_def(code);
    return c ? (enc_bits(c, nbytes) + 7u) / 8u : 0;
}

void fart_conv_encode(int code, const uint8_t *in, size_t nbytes,
                      uint8_t *out)
{
    const struct conv_def *c = fart_conv_def(code);
    if (!c)
        return;
    /* code bits of each register value and column of the puncturing
     * pattern: the sent bits (first polynomial first) and their count */
    unsigned nreg = 1u << c->k;
    uint8_t tb[3][512], tn[3];
    for (unsigned p = 0; p < c->period; p++) {
        tn[p] = (uint8_t)(c->keep[0][p] + c->keep[1][p]);
        for (unsigned sr = 0; sr < nreg; sr++) {
            unsigned v = 0;
            for (unsigned r = 0; r < 2; r++)
                if (c->keep[r][p])
                    v = (v << 1) | conv_parity(sr & c->poly[r]);
            tb[p][sr] = (uint8_t)v;
        }
    }
    size_t steps = 8u * nbytes + c->k - 1u;
    unsigned sr = 0, p = 0, mask = nreg - 1u;
    /* the output bits collect in acc, na of them, and leave it in bytes */
    uint64_t acc = 0;
    unsigned na = 0;
    size_t ob = 0;
    for (size_t t = 0; t < steps; t += 8) {
        /* eight input bits, the zero bits of the tail after the message */
        unsigned byte = t / 8 < nbytes ? in[t / 8] : 0;
        unsigned nb = steps - t < 8 ? (unsigned)(steps - t) : 8u;
        for (unsigned i = 0; i < nb; i++) {
            sr = ((sr << 1) | ((byte >> (7 - i)) & 1u)) & mask;
            acc = (acc << tn[p]) | tb[p][sr];
            na += tn[p];
            if (++p == c->period)
                p = 0;
        }
        while (na >= 8) {
            na -= 8;
            out[ob++] = (uint8_t)(acc >> na);
        }
    }
    /* zero bits fill the last byte */
    if (na)
        out[ob] = (uint8_t)(acc << (8 - na));
}/* ------------------------------------------------------------------ */
/* Viterbi decoder                                                     */

/*
 * The steps are in vit.h. The path: on a core with the DSP extension
 * (the Cortex-M33 of the LinHT) two 16 bit metrics per word for all
 * codes; elsewhere the vector version below for the codes with 64 states
 * where the compiler has vector types, and the 32 bit version for the
 * rest. All give the same decisions.
 */
#if defined(__ARM_FEATURE_DSP)
#define VIT_PAIR 1
#else
#define VIT_PAIR 0
#endif

struct fart_viterbi {
    size_t max_bytes;
    bool scalar;              /* fart_viterbi_set_scalar()        */
    void *dec;                /* decisions, S / 8 bytes per step  */
    /* fart_viterbi_begin(): the open message, its steps and the next
     * step t, soft value n and column p of the puncturing pattern */
    const struct conv_def *c;
    size_t nbytes, steps, t, n;
    unsigned p;
#if VIT_PAIR
    /* vit_pair_idx() of the code with the polynomials idx_poly (0: none
     * yet), made once and not in every call */
    unsigned idx_poly[2];
    uint8_t idx[VIT_MAX_STATES / 4];
#endif
#if VIT_PAIR
    uint32_t pm[2][VIT_MAX_STATES / 2];
#else
    int32_t pm[2][VIT_MAX_STATES];
#endif
};

void fart_viterbi_set_scalar(fart_viterbi_t *v, bool on)
{
    v->scalar = on;
}

/* The decoder and its decisions in one block, also for counting. */
static fart_viterbi_t *vit_layout(struct fe_mem *m, size_t max_bytes)
{
    size_t steps = 8u * max_bytes + 8u;
    fart_viterbi_t *v = fe_mem_take(m, sizeof(*v));
    void *dec = fe_mem_take(m, steps * (VIT_MAX_STATES / 8u));
    if (v) {
        v->max_bytes = max_bytes;
        v->dec = dec;
        v->c = NULL;
#if VIT_PAIR
        v->idx_poly[0] = 0;
#endif
    }
    return v;
}

size_t fart_viterbi_mem_size(size_t max_bytes)
{
    struct fe_mem m;
    fe_mem_start(&m, NULL, 0);
    vit_layout(&m, max_bytes);
    return fe_mem_size(&m);
}

fart_viterbi_t *fart_viterbi_init(void *mem, size_t size, size_t max_bytes)
{
    struct fe_mem m;
    if (!mem || size < fart_viterbi_mem_size(max_bytes))
        return NULL;
    fe_mem_start(&m, mem, size);
    return vit_layout(&m, max_bytes);
}

/*
 * The codes with 64 states in vectors of 16 bit integers (GCC and Clang
 * vector types: SSE2, NEON, ...): eight vectors of eight states. The
 * path metrics of the 32 bit version of vit.h differ from these by the same
 * amount in all states (the metric of state 0 is taken away after each
 * step), and every decision compares two metrics, so the decisions and
 * the decoded bits are the same. No value overflows: after K - 1 = 6
 * steps every state is reached from every other one, so the metrics of
 * two states differ by at most 12 x 510 (a branch metric is at most
 * |a| + |b| = 510). In the first 6 steps the states that state 0 has not
 * reached start at -8192 and stay below every reached state (at most
 * 6 x 510 apart in each direction), as the -2^29 of the 32 bit version
 * does. A unit test compares both versions.
 */
#if (defined(__GNUC__) || defined(__clang__)) && defined(__has_builtin) && \
    !defined(FART_PHY_NO_VECTOR) && !VIT_PAIR
#if __has_builtin(__builtin_shufflevector) && __has_builtin(__builtin_convertvector)
#define VIT_HAVE_V16 1
#endif
#endif
#ifndef VIT_HAVE_V16
#define VIT_HAVE_V16 0
#endif

#if VIT_HAVE_V16
typedef int16_t v8s16 __attribute__((vector_size(16)));
typedef uint8_t v8u8 __attribute__((vector_size(8)));

/*
 * One step. old: P[0..3] = states 0..31, P[4..7] = states 32..63, eight
 * states per vector in order. Butterfly j (0..31) is lane j % 8 of vector
 * j / 8. New state 2 j is the larger of p + bm and q - bm, 2 j + 1 of
 * p - bm and q + bm (as vit_step32). Decisions: byte L of the 8 bytes of
 * the step holds in bit v (v = 0..3) the decision of state 2 (8 v + L)
 * and in bit 4 + v that of state 2 (8 v + L) + 1.
 */
static inline void vit_step_v16(v8s16 *P, const v8s16 *t0, const v8s16 *t1,
                                int16_t a, int16_t b, uint8_t *dec)
{
    v8s16 E[4], O[4], acc = { 0, 0, 0, 0, 0, 0, 0, 0 };
    for (unsigned v = 0; v < 4; v++) {
        v8s16 bm = t0[v] * a + t1[v] * b;
        v8s16 p = P[v], q = P[v + 4];
        v8s16 m00 = p + bm, m01 = q - bm, m10 = p - bm, m11 = q + bm;
        v8s16 d0 = m01 > m00, d1 = m11 > m10;
        E[v] = (m01 & d0) | (m00 & ~d0);
        O[v] = (m11 & d1) | (m10 & ~d1);
        acc |= (d0 & (int16_t)(1 << v)) | (d1 & (int16_t)(16 << v));
    }
    v8u8 bytes = __builtin_convertvector(acc, v8u8);
    memcpy(dec, &bytes, 8);
    /* new states in order: 2 j, 2 j + 1 = lane j of E, O */
    for (unsigned v = 0; v < 4; v++) {
        P[2 * v] = __builtin_shufflevector(E[v], O[v], 0, 8, 1, 9, 2, 10, 3, 11);
        P[2 * v + 1] = __builtin_shufflevector(E[v], O[v], 4, 12, 5, 13, 6, 14,
                                               7, 15);
    }
    int16_t z = P[0][0];
    for (unsigned v = 0; v < 8; v++)
        P[v] -= z;
}

static void vit_run_v16(fart_viterbi_t *v, const struct conv_def *c,
                        const struct vit_tab *tab, const uint8_t *soft,
                        size_t steps)
{
    v8s16 P[8], t0[4], t1[4];
    for (unsigned s = 0; s < 64; s++)
        P[s / 8][s % 8] = (int16_t)(s ? -8192 : 0);
    for (unsigned j = 0; j < 32; j++) {
        t0[j / 8][j % 8] = (int16_t)tab->s0[j];
        t1[j / 8][j % 8] = (int16_t)tab->s1[j];
    }
    uint8_t *dec = (uint8_t *)v->dec;
    size_t n = 0;
    unsigned p = 0;
    for (size_t t = 0; t < steps; t++) {
        int16_t a = 0, b = 0;
        if (c->keep[0][p])
            a = (int16_t)(2 * (int)soft[n++] - 255);
        if (c->keep[1][p])
            b = (int16_t)(2 * (int)soft[n++] - 255);
        if (++p == c->period)
            p = 0;
        vit_step_v16(P, t0, t1, a, b, dec + 8u * t);
    }
}
#endif

#if VIT_HAVE_V16
/* Decision of state st at step t in the layout of vit_step_v16(). */
static inline unsigned vit_bit_v16(const void *dec, unsigned S, size_t t,
                                   unsigned st)
{
    (void)S;
    const uint8_t *db = (const uint8_t *)dec + 8u * t;
    unsigned j = st >> 1;
    return (db[j & 7u] >> ((st & 1u) * 4u + (j >> 3))) & 1u;
}
#endif

#if VIT_PAIR
/* The branch metric index of the pairs of butterflies of code c. */
static const uint8_t *vit_idx(fart_viterbi_t *v, const struct conv_def *c)
{
    if (v->idx_poly[0] != c->poly[0] || v->idx_poly[1] != c->poly[1]) {
        struct vit_tab tab;
        vit_make_tab(c, &tab);
        vit_pair_idx(1u << (c->k - 1), &tab, v->idx);
        v->idx_poly[0] = c->poly[0];
        v->idx_poly[1] = c->poly[1];
    }
    return v->idx;
}
#endif

int fart_viterbi_decode(fart_viterbi_t *v, int code, const uint8_t *soft,
                        size_t nbytes, uint8_t *out)
{
    const struct conv_def *c = fart_conv_def(code);
    if (!c || nbytes > v->max_bytes)
        return -1;
    size_t steps = 8u * nbytes + c->k - 1u;

#if VIT_PAIR
    size_t n = 0;
    unsigned p = 0;
    vit_pair_start(1u << (c->k - 1), v->pm);
    vit_pair_steps(c, vit_idx(v, c), soft, 0, steps, &n, &p, v->pm, v->dec);
    vit_trace(c, steps, nbytes, v->dec, vit_pair_bit, out);
#else
    struct vit_tab tab;
    vit_make_tab(c, &tab);
    unsigned S = 1u << (c->k - 1);
#if VIT_HAVE_V16
    if (S == 64u && !v->scalar) {
        vit_run_v16(v, c, &tab, soft, steps);
        vit_trace(c, steps, nbytes, v->dec, vit_bit_v16, out);
        return 0;
    }
#endif
    if (S == 64u)
        vit_run32(c, 64u, &tab, soft, steps, v->pm, v->dec);
    else
        vit_run32(c, 256u, &tab, soft, steps, v->pm, v->dec);
    vit_trace(c, steps, nbytes, v->dec, vit_bit32, out);
#endif
    return 0;
}

/*
 * The incremental decoder runs the same steps as fart_viterbi_decode(),
 * on the 32 bit metrics where the core has no DSP extension (the vector
 * version gives the same decisions, see above), in as many calls as the
 * soft values come in.
 */
int fart_viterbi_begin(fart_viterbi_t *v, int code, size_t nbytes)
{
    const struct conv_def *c = fart_conv_def(code);
    v->c = NULL;
    if (!c || nbytes > v->max_bytes)
        return -1;
    v->c = c;
    v->nbytes = nbytes;
    v->steps = 8u * nbytes + c->k - 1u;
    v->t = 0;
    v->n = 0;
    v->p = 0;
#if VIT_PAIR
    vit_pair_start(1u << (c->k - 1), v->pm);
#else
    vit_start32(1u << (c->k - 1), v->pm);
#endif
    return 0;
}

/* The steps from v->t to t_end. */
static void vit_inc_run(fart_viterbi_t *v, const uint8_t *soft,
                        size_t t_end)
{
    const struct conv_def *c = v->c;
    if (t_end <= v->t)
        return;
#if VIT_PAIR
    vit_pair_steps(c, vit_idx(v, c), soft, v->t, t_end, &v->n, &v->p, v->pm,
                   v->dec);
#else
    struct vit_tab tab;
    vit_make_tab(c, &tab);
    if (c->k == 7u)
        vit_steps32(c, 64u, &tab, soft, v->t, t_end, &v->n, &v->p, v->pm,
                    v->dec);
    else
        vit_steps32(c, 256u, &tab, soft, v->t, t_end, &v->n, &v->p, v->pm,
                    v->dec);
#endif
    v->t = t_end;
}

void fart_viterbi_feed(fart_viterbi_t *v, const uint8_t *soft, size_t nsoft)
{
    const struct conv_def *c = v->c;
    if (!c)
        return;
    /* the steps whose soft values are all in */
    size_t t = v->t, n = v->n;
    unsigned p = v->p;
    while (t < v->steps) {
        unsigned need = c->keep[0][p] + c->keep[1][p];
        if (n + need > nsoft)
            break;
        n += need;
        if (++p == c->period)
            p = 0;
        t++;
    }
    vit_inc_run(v, soft, t);
}

int fart_viterbi_end(fart_viterbi_t *v, const uint8_t *soft, uint8_t *out)
{
    const struct conv_def *c = v->c;
    if (!c)
        return -1;
    vit_inc_run(v, soft, v->steps);
    v->c = NULL;
#if VIT_PAIR
    vit_trace(c, v->steps, v->nbytes, v->dec, vit_pair_bit, out);
#else
    vit_trace(c, v->steps, v->nbytes, v->dec, vit_bit32, out);
#endif
    return 0;
}
