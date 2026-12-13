/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The steps of the Viterbi decoder of conv.c, in a header so that
 * tests/phy/test_phy_vitpair.c runs the same code: the portable 32 bit
 * version, and the version with two 16 bit path metrics in each 32 bit
 * word for cores with the DSP extension of Armv7E-M and Armv8-M (the
 * Cortex-M33 of the LinHT). On other cores the few DSP instructions are
 * emulated in C, for that test.
 *
 * State: the last K - 1 input bits, the newest in bit 0. New state n
 * comes from the states n >> 1 (oldest bit 0) and (n >> 1) | S/2 (oldest
 * bit 1). Both polynomials of each code have their first and their last
 * tap, so the two branches into a state, and the two branches out of a
 * state, have complementary code bits: one butterfly needs one branch
 * metric. Path metric: correlation of the soft values (2 s - 255, a
 * punctured bit 0) with the code bits as +-1; the decoder keeps the
 * largest. The decision of a state is 1 when the path from the state
 * with the oldest bit 1 has the strictly larger metric.
 */
#ifndef FART_FE_VIT_H
#define FART_FE_VIT_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

struct conv_def {
    unsigned k;          /* constraint length                      */
    unsigned poly[2];    /* bit 0: the newest input bit             */
    unsigned period;     /* puncturing period, input bits           */
    uint8_t keep[2][3];  /* 1 = sent, per polynomial and column     */
};

/* The definition of a code of conv.h, or NULL for an unknown code. */
const struct conv_def *fart_conv_def(int code);

#define VIT_MAX_STATES 256u

static inline unsigned conv_parity(unsigned x)
{
    return (unsigned)__builtin_parity(x);
}

/* Signs (+1 for a code bit 1) of the two code bits of the branch from
 * state j into state 2 j with input bit 0, for the butterflies j = 0 to
 * S/2 - 1. */
struct vit_tab {
    int32_t s0[VIT_MAX_STATES / 2], s1[VIT_MAX_STATES / 2];
};

static inline void vit_make_tab(const struct conv_def *c, struct vit_tab *t)
{
    unsigned half = 1u << (c->k - 2);
    for (unsigned j = 0; j < half; j++) {
        unsigned reg = 2u * j;   /* oldest bit 0, input bit 0 */
        t->s0[j] = conv_parity(reg & c->poly[0]) ? 1 : -1;
        t->s1[j] = conv_parity(reg & c->poly[1]) ? 1 : -1;
    }
}

/* The soft values of the two code bits of the next step, 0 for a
 * punctured bit. n: the next soft value, p: the column of the
 * puncturing pattern. */
static inline void vit_soft(const struct conv_def *c, const uint8_t *soft,
                            size_t *n, unsigned *p, int32_t *a, int32_t *b)
{
    *a = c->keep[0][*p] ? 2 * (int32_t)soft[(*n)++] - 255 : 0;
    *b = c->keep[1][*p] ? 2 * (int32_t)soft[(*n)++] - 255 : 0;
    if (++*p == c->period)
        *p = 0;
}

/* Trace back from state 0 over steps steps. bit(dec, S, t, st): the
 * decision of state st at step t in the layout of the decoder. out:
 * nbytes bytes. */
static inline __attribute__((always_inline)) void
vit_trace(const struct conv_def *c, size_t steps, size_t nbytes,
          const void *dec,
          unsigned (*bit)(const void *, unsigned, size_t, unsigned),
          uint8_t *out)
{
    unsigned S = 1u << (c->k - 1);
    memset(out, 0, nbytes);
    unsigned st = 0;
    for (size_t t = steps; t-- > 0;) {
        unsigned x = bit(dec, S, t, st);
        if (t < 8u * nbytes && (st & 1u))
            out[t / 8] |= (uint8_t)(0x80u >> (t % 8));
        st = (st >> 1) | (x << (c->k - 2));
    }
}

/* ------------------------------------------------------------------ */
/* 32 bit path metrics                                                 */

/* Pack 8 decision bytes (0 or 1) into 8 bits, byte i to bit i. Each half
 * of four bytes takes one 32 bit product: byte i (bit 8 i) times 2^(28 -
 * 7 i) lands on bit 28 + i, and the other partial products on bits that
 * do not overlap. A 64 bit product costs a 32 bit core many instructions. */
static inline uint64_t vit_pack8(const uint8_t *d)
{
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    uint32_t lo, hi;
    memcpy(&lo, d, 4);
    memcpy(&hi, d + 4, 4);
    return ((lo * 0x10204080u) >> 28) | (((hi * 0x10204080u) >> 28) << 4);
#else
    uint64_t x = 0;
    for (unsigned i = 0; i < 8; i++)
        x |= (uint64_t)d[i] << i;
    return x;
#endif
}

/* One step for a code with S states (S / 2 butterflies, S >= 64). a, b:
 * soft values of the two code bits. Writes S / 64 decision words, the
 * decision of state st in bit st % 64 of word st / 64. The loop has no
 * branch, so that the compiler can use vector instructions. */
static inline void vit_step32(unsigned S, const struct vit_tab *t,
                              const int32_t *restrict old,
                              int32_t *restrict nw, int32_t a, int32_t b,
                              uint64_t *restrict dec)
{
    unsigned half = S / 2u;
    uint8_t d[VIT_MAX_STATES];
    for (unsigned j = 0; j < half; j++) {
        int32_t bm = t->s0[j] * a + t->s1[j] * b;
        int32_t p = old[j], q = old[j + half];
        int32_t m00 = p + bm, m01 = q - bm;   /* into 2j     */
        int32_t m10 = p - bm, m11 = q + bm;   /* into 2j + 1 */
        nw[2 * j] = m01 > m00 ? m01 : m00;
        nw[2 * j + 1] = m11 > m10 ? m11 : m10;
        d[2 * j] = (uint8_t)(m01 > m00);
        d[2 * j + 1] = (uint8_t)(m11 > m10);
    }
    for (unsigned w = 0; w < S / 64u; w++) {
        uint64_t x = 0;
        for (unsigned i = 0; i < 8; i++)
            x |= vit_pack8(d + 64u * w + 8u * i) << (8u * i);
        dec[w] = x;
    }
}

/* The start of the path metrics: the states that state 0 has not
 * reached start at -2^29, below every reached state. pm: two rows, the
 * metrics before step t are in row t % 2. */
static inline void vit_start32(unsigned S, int32_t pm[2][VIT_MAX_STATES])
{
    for (unsigned s = 0; s < S; s++)
        pm[0][s] = s ? INT32_MIN / 4 : 0;
}

/* The steps t to t_end - 1; S is a constant in each call, for the
 * compiler. n, p: the next soft value and the column of the puncturing
 * pattern, kept from one call to the next. */
static inline __attribute__((always_inline)) void
vit_steps32(const struct conv_def *c, unsigned S, const struct vit_tab *tab,
            const uint8_t *soft, size_t t, size_t t_end, size_t *n,
            unsigned *p, int32_t pm[2][VIT_MAX_STATES], uint64_t *dec)
{
    for (; t < t_end; t++) {
        int32_t a, b;
        vit_soft(c, soft, n, p, &a, &b);
        vit_step32(S, tab, pm[t & 1u], pm[(t + 1u) & 1u], a, b,
                   dec + t * (S / 64u));
    }
}

/* All steps. */
static inline __attribute__((always_inline)) void
vit_run32(const struct conv_def *c, unsigned S, const struct vit_tab *tab,
          const uint8_t *soft, size_t steps,
          int32_t pm[2][VIT_MAX_STATES], uint64_t *dec)
{
    size_t n = 0;
    unsigned p = 0;
    vit_start32(S, pm);
    vit_steps32(c, S, tab, soft, 0, steps, &n, &p, pm, dec);
}

/* Decision of state st at step t in the decisions of vit_run32(). */
static inline unsigned vit_bit32(const void *dec, unsigned S, size_t t,
                                 unsigned st)
{
    const uint64_t *d = (const uint64_t *)dec + t * (S / 64u);
    return (unsigned)(d[st / 64u] >> (st % 64u)) & 1u;
}

/* ------------------------------------------------------------------ */
/* Two 16 bit path metrics per 32 bit word                             */

/*
 * The metrics of states 2 w and 2 w + 1 are the low and the high half of
 * word w. Pair i (butterflies 2 i and 2 i + 1) adds its two branch
 * metrics, one per half, to word i and to word i + S/4 with SADD16 and
 * SSUB16, and keeps the larger of each two candidates with SSUB16 and
 * SEL: SSUB16 sets the GE flags of a half when the exact difference m00
 * - m01 is >= 0, and SEL then takes m00 there, else m01, which is the
 * strict m01 > m00 of vit_step32(). The sign bit of that difference is
 * the decision.
 *
 * The 16 bit metrics differ from the 32 bit ones by the same amount in
 * all states, so the decisions are the same, as long as no value
 * overflows. A branch metric is at most |a| + |b| = 510. After K - 1
 * steps every state is reached from every other one, so the metrics of
 * two states differ by at most 2 (K - 1) x 510, 8160 for K = 9. Every 32
 * steps the metric of state 0 is taken away from all states (all are
 * reached by then), which leaves every metric within +-8160, and 32
 * more steps add at most 32 x 510: candidates stay within +-24990. Two
 * candidates of one state differ by at most 8160 + 2 x 510 = 9180, so
 * the sign bit of SSUB16 does not wrap. In the first K - 1 steps the
 * states that state 0 has not reached start at -16384, as -2^29 in the
 * 32 bit version: they stay below every reached state (8 x 510 above
 * -16384 is still more than 8 x 510 below 0) and above -16384 - 8 x 510.
 */
#define VIT_PAIR_NORM 32u
#define VIT_PAIR_FAR (-16384)

#if defined(__ARM_FEATURE_DSP)
static inline uint32_t vp_sadd16(uint32_t x, uint32_t y)
{
    uint32_t r;
    __asm__("sadd16 %0, %1, %2" : "=r"(r) : "r"(x), "r"(y));
    return r;
}

static inline uint32_t vp_ssub16(uint32_t x, uint32_t y)
{
    uint32_t r;
    __asm__("ssub16 %0, %1, %2" : "=r"(r) : "r"(x), "r"(y));
    return r;
}

/* Per half: x - y into *d, and x where x >= y, else y. SEL reads the GE
 * flags of the SSUB16 just before it, in the same asm statement. */
static inline uint32_t vp_max16(uint32_t x, uint32_t y, uint32_t *d)
{
    uint32_t r, dd;
    __asm__("ssub16 %0, %2, %3\n\tsel %1, %2, %3"
            : "=&r"(dd), "=r"(r)
            : "r"(x), "r"(y));
    *d = dd;
    return r;
}

/* The low halves of x and y (PKHBT), and the high halves (PKHTB). */
static inline uint32_t vp_pack_lo(uint32_t x, uint32_t y)
{
    uint32_t r;
    __asm__("pkhbt %0, %1, %2, lsl #16" : "=r"(r) : "r"(x), "r"(y));
    return r;
}

static inline uint32_t vp_pack_hi(uint32_t x, uint32_t y)
{
    uint32_t r;
    __asm__("pkhtb %0, %2, %1, asr #16" : "=r"(r) : "r"(x), "r"(y));
    return r;
}
#else
/* The same instructions in C: wrapping halves, GE from the exact
 * difference. */
static inline int32_t vp_half(uint32_t x, unsigned h)
{
    return (int32_t)((x >> (16u * h)) & 0xffffu) - (int32_t)(((x >> (16u * h)) & 0x8000u) << 1);
}

static inline uint32_t vp_sadd16(uint32_t x, uint32_t y)
{
    return ((x + y) & 0xffffu) | (((x >> 16) + (y >> 16)) << 16);
}

static inline uint32_t vp_ssub16(uint32_t x, uint32_t y)
{
    return ((x - y) & 0xffffu) | (((x >> 16) - (y >> 16)) << 16);
}

static inline uint32_t vp_max16(uint32_t x, uint32_t y, uint32_t *d)
{
    uint32_t r = 0;
    *d = vp_ssub16(x, y);
    for (unsigned h = 0; h < 2; h++) {
        uint32_t m = 0xffffu << (16u * h);
        r |= (vp_half(x, h) - vp_half(y, h) >= 0 ? x : y) & m;
    }
    return r;
}

static inline uint32_t vp_pack_lo(uint32_t x, uint32_t y)
{
    return (x & 0xffffu) | y << 16;
}

static inline uint32_t vp_pack_hi(uint32_t x, uint32_t y)
{
    return x >> 16 | (y & 0xffff0000u);
}
#endif

/* Index of the branch metric word of pair i in the table of a step: bit
 * 0 and 1 the signs of butterfly 2 i, bit 2 and 3 of butterfly 2 i + 1. */
static inline void vit_pair_idx(unsigned S, const struct vit_tab *t,
                                uint8_t *idx)
{
    for (unsigned i = 0; i < S / 4u; i++)
        idx[i] = (uint8_t)((t->s0[2 * i] > 0) | (t->s1[2 * i] > 0) << 1 |
                           (t->s0[2 * i + 1] > 0) << 2 |
                           (t->s1[2 * i + 1] > 0) << 3);
}

/* Pair of butterflies j and j + 1 from the old words p (states j, j + 1)
 * and q (states j + S/2, j + 1 + S/2) with the branch metrics bm. The new
 * words of the states 2 j to 2 j + 3 go to nw, the decisions into *da
 * and *db. */
static inline void vit_pair_bfly(uint32_t p, uint32_t q, uint32_t bm,
                                 uint32_t *nw, uint32_t *da, uint32_t *db)
{
    uint32_t de, dO;
    uint32_t e = vp_max16(vp_sadd16(p, bm), vp_ssub16(q, bm), &de);
    uint32_t o = vp_max16(vp_ssub16(p, bm), vp_sadd16(q, bm), &dO);
    nw[0] = vp_pack_lo(e, o);
    nw[1] = vp_pack_hi(e, o);
    *da = (*da >> 1) | (de & 0x80008000u);
    *db = (*db >> 1) | (dO & 0x80008000u);
}

/*
 * One step. old, nw: S / 2 words. Writes S / 32 decision words, two per
 * block of 16 pairs (64 states): the first holds the decisions of the
 * states 4 i in bits 0 to 15 and of 4 i + 2 in bits 16 to 31, the second
 * those of 4 i + 1 and 4 i + 3 (i: the pair in the block).
 */
static inline void vit_pair_step(unsigned S, const uint8_t *idx,
                                 const uint32_t *bmw,
                                 const uint32_t *restrict old,
                                 uint32_t *restrict nw,
                                 uint32_t *restrict dec)
{
    unsigned quarter = S / 4u;
    const uint32_t *lo = old, *hi = old + quarter;
    for (unsigned blk = 0; blk < quarter / 16u; blk++) {
        uint32_t da = 0, db = 0;
        for (unsigned k = 0; k < 16u; k++) {
            vit_pair_bfly(*lo++, *hi++, bmw[*idx++], nw, &da, &db);
            nw += 2;
        }
        *dec++ = da;
        *dec++ = db;
    }
}

/* The start of the path metrics: the states that state 0 has not
 * reached start at VIT_PAIR_FAR. pm: two rows of S / 2 words, the metrics
 * before step t in row t % 2. */
static inline void vit_pair_start(unsigned S,
                                  uint32_t pm[2][VIT_MAX_STATES / 2])
{
    uint32_t far = (uint16_t)VIT_PAIR_FAR;
    for (unsigned w = 0; w < S / 2u; w++)
        pm[0][w] = far << 16 | (w ? far : 0u);
}

/* The steps t to t_end - 1. idx: vit_pair_idx() of the code. n, p: the
 * next soft value and the column of the puncturing pattern, kept from one
 * call to the next. */
static inline void vit_pair_steps(const struct conv_def *c,
                                  const uint8_t *idx,
                                  const uint8_t *soft, size_t t,
                                  size_t t_end, size_t *n, unsigned *p,
                                  uint32_t pm[2][VIT_MAX_STATES / 2],
                                  uint32_t *dec)
{
    unsigned S = 1u << (c->k - 1);
    for (; t < t_end; t++) {
        int32_t a, b;
        vit_soft(c, soft, n, p, &a, &b);
        /* branch metrics of the four sign pairs, then of the 16 pairs
         * of butterflies */
        uint32_t l[4] = { (uint16_t)(-a - b), (uint16_t)(a - b),
                          (uint16_t)(b - a), (uint16_t)(a + b) }, bmw[16];
        for (unsigned h = 0; h < 4; h++) {
            uint32_t x = l[h] << 16;
            bmw[4 * h] = l[0] | x;
            bmw[4 * h + 1] = l[1] | x;
            bmw[4 * h + 2] = l[2] | x;
            bmw[4 * h + 3] = l[3] | x;
        }
        uint32_t *nw = pm[(t + 1u) & 1u];
        vit_pair_step(S, idx, bmw, pm[t & 1u], nw, dec + t * (S / 32u));
        if ((t + 1u) % VIT_PAIR_NORM == 0) {
            uint32_t z = nw[0] & 0xffffu;
            z |= z << 16;
            for (unsigned w = 0; w < S / 2u; w++)
                nw[w] = vp_ssub16(nw[w], z);
        }
    }
}

/* All steps. */
static inline void vit_pair_run(const struct conv_def *c,
                                const struct vit_tab *tab,
                                const uint8_t *soft, size_t steps,
                                uint32_t pm[2][VIT_MAX_STATES / 2],
                                uint32_t *dec)
{
    size_t n = 0;
    unsigned p = 0;
    uint8_t idx[VIT_MAX_STATES / 4];
    vit_pair_idx(1u << (c->k - 1), tab, idx);
    vit_pair_start(1u << (c->k - 1), pm);
    vit_pair_steps(c, idx, soft, 0, steps, &n, &p, pm, dec);
}

/* Decision of state st at step t in the decisions of vit_pair_run(). */
static inline unsigned vit_pair_bit(const void *dec, unsigned S, size_t t,
                                    unsigned st)
{
    const uint32_t *d = (const uint32_t *)dec + t * (S / 32u);
    unsigned i = st >> 2;
    return (d[2u * (i >> 4) + (st & 1u)] >> ((i & 15u) + 8u * (st & 2u))) & 1u;
}

/* Metric of state st in the words of vit_pair_run(), for the test. */
static inline int32_t vit_pair_metric(const uint32_t *pm, unsigned st)
{
    uint32_t h = (pm[st / 2u] >> (16u * (st & 1u))) & 0xffffu;
    return (int32_t)h - (int32_t)((h & 0x8000u) << 1);
}

#endif
