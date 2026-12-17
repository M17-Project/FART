/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * LDPC code of the payload: see ldpc.h. The base graph is Table 5.3.2-3
 * of 3GPP TS 38.212 (ldpc_bg2.inc).
 *
 * An element (row r, column c, shift s) of the lifted matrix connects
 * check node r Z + i with the bit c Z + (i + s) mod Z.
 *
 * Structure of base graph 2, used by the encoder: columns 0 to 9 are the
 * systematic bits. Rows 0 to 3 have the parity columns 10 to 13: column
 * 10 in rows 0, 2 and 3 (rows 0 and 3 with the same shift), and the pairs
 * (0,11) (1,11), (1,12) (2,12), (2,13) (3,13) with shift 0. The sum of
 * the four rows gives the bits of column 10, then rows 0, 1 and 3 give
 * columns 11, 12 and 13. Each row r from 4 on has one more parity column
 * 10 + r with shift 0. fart_ldpc_create() checks this structure.
 */
#include <stdlib.h>
#include <string.h>

#include "ldpc.h"

struct bg_edge {
    uint8_t row, col;
    uint16_t v[8];
};

static const struct bg_edge bg2[FART_LDPC_EDGES] = {
#include "ldpc_bg2.inc"
};

#define CORE_ROWS   4u
#define SYS_COLS    10u
#define NSIZES      51u
#define ZPAD        (FART_LDPC_Z_MAX + 8u)
#define LLR_UP      2       /* decoder value = llr << LLR_UP */
#define KNOWN       8191    /* value of a bit that is known to be 0 */

struct fart_ldpc {
    unsigned row_first[FART_LDPC_ROWS + 1]; /* index of the first element */
    unsigned max_iter;
    bool portable;
    /* decoder */
    int16_t *p;         /* COLS x Z values of the bits */
    int16_t *r;         /* EDGES x ZPAD check to variable messages */
    int16_t *t;         /* ROW_MAX x ZPAD */
    /* encoder and bit buffers */
    uint8_t *cw;        /* COLS x Z bits, one per byte */
    uint8_t *lam;       /* 5 x Z */
    /* decoder from the circular buffer (fart_ldpc_decode_cb): which
     * parity bits of the rows from 4 on came in */
    bool use_have;
    uint8_t row_on[FART_LDPC_ROWS];
    uint8_t *have;      /* ROWS x Z */
};

static bool check_structure(const struct fart_ldpc *l)
{
    for (unsigned set = 0; set < 8; set++) {
        unsigned a[CORE_ROWS] = { 9999, 9999, 9999, 9999 };
        for (unsigned i = 0; i < FART_LDPC_EDGES; i++) {
            const struct bg_edge *e = &bg2[i];
            if (e->col < SYS_COLS)
                continue;
            if (e->row < CORE_ROWS) {
                if (e->col == SYS_COLS) {
                    a[e->row] = e->v[set];
                } else {
                    unsigned j = e->col - SYS_COLS - 1u;
                    if (j > 2 || e->v[set] != 0)
                        return false;
                    /* pairs (0,11) (1,11) (1,12) (2,12) (2,13) (3,13) */
                    if (e->row != j && e->row != j + 1u)
                        return false;
                }
            } else {
                if (e->col >= SYS_COLS + CORE_ROWS &&
                    (e->col != SYS_COLS + e->row || e->v[set] != 0))
                    return false;
            }
        }
        if (a[0] != a[3] || a[1] != 9999 || a[2] == 9999 || a[0] == 9999)
            return false;
    }
    (void)l;
    return true;
}

fart_ldpc_t *fart_ldpc_create(void)
{
    fart_ldpc_t *l = calloc(1, sizeof(*l));
    if (!l)
        return NULL;
    unsigned row = 0;
    for (unsigned i = 0; i < FART_LDPC_EDGES; i++) {
        if (bg2[i].row < row || bg2[i].row > row + 1u) {
            free(l);
            return NULL;
        }
        if (bg2[i].row != row || i == 0)
            l->row_first[bg2[i].row] = i;
        row = bg2[i].row;
    }
    l->row_first[FART_LDPC_ROWS] = FART_LDPC_EDGES;
    l->max_iter = FART_LDPC_DEF_ITER;
    l->p = calloc((size_t)FART_LDPC_COLS * FART_LDPC_Z_MAX, sizeof(*l->p));
    l->r = calloc((size_t)FART_LDPC_EDGES * ZPAD, sizeof(*l->r));
    l->t = calloc((size_t)FART_LDPC_ROW_MAX * ZPAD, sizeof(*l->t));
    l->cw = calloc((size_t)FART_LDPC_COLS * FART_LDPC_Z_MAX, 1);
    l->lam = calloc(5u * FART_LDPC_Z_MAX, 1);
    l->have = calloc((size_t)FART_LDPC_ROWS * FART_LDPC_Z_MAX, 1);
    if (!l->p || !l->r || !l->t || !l->cw || !l->lam || !l->have ||
        !check_structure(l)) {
        fart_ldpc_destroy(l);
        return NULL;
    }
    return l;
}

void fart_ldpc_destroy(fart_ldpc_t *l)
{
    if (!l)
        return;
    free(l->p);
    free(l->r);
    free(l->t);
    free(l->cw);
    free(l->lam);
    free(l->have);
    free(l);
}

void fart_ldpc_set_portable(fart_ldpc_t *l, bool on)
{
    l->portable = on;
}

static inline unsigned get_bit(const uint8_t *b, size_t i)
{
    return (b[i >> 3] >> (7u - (i & 7u))) & 1u;
}

/* n bits of b from bit i on, one per byte of x */
static void unpack_bits(uint8_t *x, const uint8_t *b, size_t i, size_t n)
{
    size_t k = 0;
    for (; k < n && ((i + k) & 7u); k++)
        x[k] = (uint8_t)get_bit(b, i + k);
    for (; k + 8u <= n; k += 8u) {
        unsigned v = b[(i + k) >> 3];
        for (unsigned j = 0; j < 8u; j++)
            x[k + j] = (uint8_t)((v >> (7u - j)) & 1u);
    }
    for (; k < n; k++)
        x[k] = (uint8_t)get_bit(b, i + k);
}

/* The n bits x, one per byte, into out from bit o on (out is zero there) */
static void pack_bits(uint8_t *out, size_t o, const uint8_t *x, size_t n)
{
    size_t k = 0;
    for (; k < n && ((o + k) & 7u); k++)
        out[(o + k) >> 3] |= (uint8_t)(x[k] << (7u - ((o + k) & 7u)));
    for (; k + 8u <= n; k += 8u) {
        const uint8_t *y = x + k;
        out[(o + k) >> 3] = (uint8_t)(y[0] << 7 | y[1] << 6 | y[2] << 5 |
                                      y[3] << 4 | y[4] << 3 | y[5] << 2 |
                                      y[6] << 1 | y[7]);
    }
    for (; k < n; k++)
        out[(o + k) >> 3] |= (uint8_t)(x[k] << (7u - ((o + k) & 7u)));
}

/* x ^= rot(src, s): x[i] ^= src[(i + s) mod z] */
static void xor_rot(uint8_t *x, const uint8_t *src, unsigned s, unsigned z)
{
    unsigned n1 = z - s;
    for (unsigned i = 0; i < n1; i++)
        x[i] ^= src[i + s];
    for (unsigned i = n1; i < z; i++)
        x[i] ^= src[i - n1];
}

/* Parity bits of one code word; l->cw has the systematic columns. */
static void encode_cw(fart_ldpc_t *l, const struct fart_ldpc_plan *pl)
{
    unsigned z = pl->z, set = pl->set;
    uint8_t *cw = l->cw, *lam = l->lam;
    unsigned a0 = 0, a2 = 0;

    memset(lam, 0, 5u * z);
    for (unsigned i = 0; i < l->row_first[CORE_ROWS]; i++) {
        const struct bg_edge *e = &bg2[i];
        unsigned s = e->v[set] % z;
        if (e->col < SYS_COLS)
            xor_rot(lam + e->row * z, cw + e->col * z, s, z);
        else if (e->col == SYS_COLS && e->row == 0)
            a0 = s;
        else if (e->col == SYS_COLS && e->row == 2)
            a2 = s;
    }
    uint8_t *sum = lam + 4u * z;
    for (unsigned i = 0; i < z; i++)
        sum[i] = lam[i] ^ lam[z + i] ^ lam[2u * z + i] ^ lam[3u * z + i];
    uint8_t *pa = cw + SYS_COLS * z, *pb = pa + z, *pc = pb + z, *pd = pc + z;
    /* sum[i] = pa[(i + a2) mod z] */
    for (unsigned i = 0; i < z; i++)
        pa[(i + a2) % z] = sum[i];
    /* row 0: lam0 + rot(pa, a0) + pb = 0 */
    memcpy(pb, lam, z);
    xor_rot(pb, pa, a0, z);
    /* row 1: lam1 + pb + pc = 0 */
    for (unsigned i = 0; i < z; i++)
        pc[i] = lam[z + i] ^ pb[i];
    /* row 3: lam3 + rot(pa, a0) + pd = 0 */
    memcpy(pd, lam + 3u * z, z);
    xor_rot(pd, pa, a0, z);
    /* the other rows: one new parity column each */
    for (unsigned row = CORE_ROWS; row < pl->rows; row++) {
        uint8_t *px = cw + (SYS_COLS + row) * z;
        memset(px, 0, z);
        for (unsigned i = l->row_first[row]; i < l->row_first[row + 1]; i++) {
            const struct bg_edge *e = &bg2[i];
            if (e->col < SYS_COLS + CORE_ROWS)
                xor_rot(px, cw + e->col * z, e->v[set] % z, z);
        }
    }
}

void fart_ldpc_encode(fart_ldpc_t *l, const struct fart_ldpc_plan *pl,
                      const uint8_t *msg, uint8_t *out)
{
    unsigned z = pl->z, k = pl->k;
    size_t o = 0;

    memset(out, 0, (pl->tx_bits + 7u) / 8u);
    for (unsigned c = 0; c < pl->ncw; c++) {
        memset(l->cw, 0, SYS_COLS * z);
        size_t b = (size_t)c * k;
        if (b < pl->info_bits)
            unpack_bits(l->cw, msg, b,
                        pl->info_bits - b < k ? pl->info_bits - b : k);
        encode_cw(l, pl);
        /* bits on air: systematic from 2 Z, then parity */
        unsigned ns = k > 2u * z ? k - 2u * z : 0u;
        if (ns > pl->e)
            ns = pl->e;
        pack_bits(out, o, l->cw + 2u * z, ns);
        pack_bits(out, o + ns, l->cw + 2u * z + ns + SYS_COLS * z - k,
                  pl->e - ns);
        o += pl->e;
    }
}

/* True if all parity checks of the rows in use hold for the signs of p. */
static bool checks_ok(const fart_ldpc_t *l, const struct fart_ldpc_plan *pl)
{
    unsigned z = pl->z;
    uint8_t *acc = l->lam;

    for (unsigned row = 0; row < pl->rows; row++) {
        if (l->use_have && row >= CORE_ROWS && !l->row_on[row])
            continue;
        memset(acc, 0, z);
        for (unsigned i = l->row_first[row]; i < l->row_first[row + 1]; i++) {
            const int16_t *src = l->p + (size_t)bg2[i].col * z;
            unsigned s = bg2[i].v[pl->set] % z, n1 = z - s;
            for (unsigned j = 0; j < n1; j++)
                acc[j] ^= (uint8_t)(src[j + s] < 0);
            for (unsigned j = n1; j < z; j++)
                acc[j] ^= (uint8_t)(src[j - n1] < 0);
        }
        /* A check of a row from 4 on, whose own parity bit is not on
         * air, says nothing about the other bits. */
        unsigned nchk = z;
        if (l->use_have && row >= CORE_ROWS) {
            const uint8_t *hv = l->have + (size_t)row * z;
            unsigned any = 0;
            for (unsigned j = 0; j < z; j++)
                any |= acc[j] & hv[j];
            if (any)
                return false;
            continue;
        }
        if (row >= CORE_ROWS) {
            unsigned par = pl->e - (pl->k - 2u * z);
            nchk = par > row * z ? par - row * z : 0;
            if (nchk > z)
                nchk = z;
        }
        unsigned any = 0;
        for (unsigned j = 0; j < nchk; j++)
            any |= acc[j];
        if (any)
            return false;
    }
    return true;
}

/* Decode the code word in l->p. Returns true if it converged. */
static bool decode_cw(fart_ldpc_t *l, const struct fart_ldpc_plan *pl,
                      unsigned *iters)
{
    unsigned z = pl->z, zp = (z + 7u) & ~7u;
    int16_t *tp[FART_LDPC_ROW_MAX], *rp[FART_LDPC_ROW_MAX];
    void (*kern)(int16_t *const *, int16_t *const *, unsigned, unsigned) =
        l->portable ? fart_ldpc_kern_layer_c : fart_ldpc_kern_layer_v;

    for (unsigned i = 0; i < l->row_first[pl->rows]; i++)
        memset(l->r + (size_t)i * ZPAD, 0, zp * sizeof(*l->r));
    for (unsigned e = 0; e < FART_LDPC_ROW_MAX; e++) {
        tp[e] = l->t + (size_t)e * ZPAD;
        memset(tp[e], 0, zp * sizeof(*l->t));
    }
    for (unsigned it = 0; it < l->max_iter; it++) {
        if (checks_ok(l, pl)) {
            *iters += it;
            return true;
        }
        for (unsigned row = 0; row < pl->rows; row++) {
            if (l->use_have && row >= CORE_ROWS && !l->row_on[row])
                continue;   /* no parity bit of the row came in */
            unsigned first = l->row_first[row];
            unsigned d = l->row_first[row + 1] - first;
            for (unsigned e = 0; e < d; e++) {
                const int16_t *src = l->p + (size_t)bg2[first + e].col * z;
                unsigned s = bg2[first + e].v[pl->set] % z;
                memcpy(tp[e], src + s, (z - s) * sizeof(*src));
                memcpy(tp[e] + (z - s), src, s * sizeof(*src));
                rp[e] = l->r + (size_t)(first + e) * ZPAD;
            }
            kern(tp, rp, d, zp);
            for (unsigned e = 0; e < d; e++) {
                int16_t *dst = l->p + (size_t)bg2[first + e].col * z;
                unsigned s = bg2[first + e].v[pl->set] % z;
                memcpy(dst + s, tp[e], (z - s) * sizeof(*dst));
                memcpy(dst, tp[e] + (z - s), s * sizeof(*dst));
            }
        }
    }
    *iters += l->max_iter;
    return checks_ok(l, pl);
}

unsigned fart_ldpc_decode(fart_ldpc_t *l, const struct fart_ldpc_plan *pl,
                          const int8_t *llr, uint8_t *msg, int16_t *post,
                          struct fart_ldpc_result *res)
{
    unsigned z = pl->z, k = pl->k;
    unsigned ncol = SYS_COLS + pl->rows;
    unsigned fail = 0, iters = 0;

    memset(msg, 0, (pl->info_bits + 7u) / 8u);
    for (unsigned c = 0; c < pl->ncw; c++) {
        const int8_t *in = llr + (size_t)c * pl->e;
        int16_t *p = l->p;
        memset(p, 0, (size_t)ncol * z * sizeof(*p));
        for (unsigned i = k; i < SYS_COLS * z; i++)
            p[i] = KNOWN;
        /* the zeros that fill the message to C K bits */
        for (unsigned i = 0; i < k; i++)
            if ((size_t)c * k + i >= pl->info_bits)
                p[i] = KNOWN;
        for (unsigned j = 0; j < pl->e; j++) {
            unsigned i = 2u * z + j;
            if (i >= k)
                i += SYS_COLS * z - k;
            else if (p[i] == KNOWN)
                continue;   /* a fill bit: its value is known */
            p[i] = (int16_t)((int)in[j] * (1 << LLR_UP));
        }
        if (!decode_cw(l, pl, &iters))
            fail++;
        for (unsigned i = 0; i < k; i++) {
            size_t b = (size_t)c * k + i;
            if (b < pl->info_bits && p[i] < 0)
                msg[b >> 3] |= (uint8_t)(0x80u >> (b & 7u));
        }
        if (post) {
            int16_t *o = post + (size_t)c * pl->e;
            for (unsigned j = 0; j < pl->e; j++) {
                unsigned i = 2u * z + j;
                if (i >= k)
                    i += SYS_COLS * z - k;
                /* same scale as the input */
                int v = p[i] >= 0 ? (p[i] + 2) >> LLR_UP
                                  : -((-p[i] + 2) >> LLR_UP);
                o[j] = (int16_t)v;
            }
        }
    }
    if (res) {
        res->cw_fail = fail;
        res->iterations = iters;
    }
    return fail;
}

/* ------------------------------------------------------------------ */
/* Incremental redundancy: the circular buffer                         */

#define PAR_BITS(pl) (FART_LDPC_ROWS * (pl)->z)

unsigned fart_ldpc_cb_len(const struct fart_ldpc_plan *pl)
{
    return pl->k - 2u * pl->z + PAR_BITS(pl);
}

/* Code word index of the buffer bit b. */
static inline unsigned cb_to_cw(const struct fart_ldpc_plan *pl, unsigned b)
{
    unsigned i = 2u * pl->z + b;
    return i >= pl->k ? i + SYS_COLS * pl->z - pl->k : i;
}

unsigned fart_ldpc_rv_pos(const struct fart_ldpc_plan *pl, unsigned rv,
                          unsigned j)
{
    unsigned s = pl->k - 2u * pl->z, par = PAR_BITS(pl);
    rv %= FART_LDPC_RV_MAX;
    if (rv == 0 || j < s)
        return j;
    unsigned q = j - s, w = pl->e - s;
    unsigned core = CORE_ROWS * pl->z;
    if (q < core || w <= core)
        return s + q;
    w -= core;
    return s + core + (unsigned)(((uint64_t)rv * w + q - core) % (par - core));
}

/* Code word c with all rows into l->cw. */
static void encode_full(fart_ldpc_t *l, const struct fart_ldpc_plan *pl,
                        const uint8_t *msg, unsigned c)
{
    struct fart_ldpc_plan full = *pl;
    full.rows = FART_LDPC_ROWS;
    memset(l->cw, 0, (size_t)FART_LDPC_COLS * pl->z);
    for (unsigned i = 0; i < pl->k; i++) {
        size_t b = (size_t)c * pl->k + i;
        l->cw[i] = b < pl->info_bits ? (uint8_t)get_bit(msg, b) : 0;
    }
    encode_cw(l, &full);
}

void fart_ldpc_encode_cb(fart_ldpc_t *l, const struct fart_ldpc_plan *pl,
                         const uint8_t *msg, uint8_t *out)
{
    unsigned ncb = fart_ldpc_cb_len(pl);
    size_t o = 0;
    memset(out, 0, ((size_t)pl->ncw * ncb + 7u) / 8u);
    for (unsigned c = 0; c < pl->ncw; c++) {
        encode_full(l, pl, msg, c);
        for (unsigned b = 0; b < ncb; b++, o++)
            if (l->cw[cb_to_cw(pl, b)])
                out[o >> 3] |= (uint8_t)(0x80u >> (o & 7u));
    }
}

void fart_ldpc_encode_rv(fart_ldpc_t *l, const struct fart_ldpc_plan *pl,
                         unsigned rv, const uint8_t *msg, uint8_t *out)
{
    if (rv % FART_LDPC_RV_MAX == 0) {
        fart_ldpc_encode(l, pl, msg, out);
        return;
    }
    size_t o = 0;
    memset(out, 0, (pl->tx_bits + 7u) / 8u);
    for (unsigned c = 0; c < pl->ncw; c++) {
        encode_full(l, pl, msg, c);
        for (unsigned j = 0; j < pl->e; j++, o++) {
            unsigned b = fart_ldpc_rv_pos(pl, rv, j);
            if (l->cw[cb_to_cw(pl, b)])
                out[o >> 3] |= (uint8_t)(0x80u >> (o & 7u));
        }
    }
}

unsigned fart_ldpc_decode_cb(fart_ldpc_t *l, const struct fart_ldpc_plan *pl,
                             const int8_t *llr, uint8_t *msg,
                             struct fart_ldpc_result *res)
{
    unsigned z = pl->z, k = pl->k, ncb = fart_ldpc_cb_len(pl);
    unsigned s = k - 2u * z;
    unsigned fail = 0, iters = 0;
    struct fart_ldpc_plan up = *pl;

    memset(msg, 0, (pl->info_bits + 7u) / 8u);
    for (unsigned c = 0; c < pl->ncw; c++) {
        const int8_t *in = llr + (size_t)c * ncb;
        int16_t *p = l->p;
        memset(p, 0, (size_t)FART_LDPC_COLS * z * sizeof(*p));
        for (unsigned i = k; i < SYS_COLS * z; i++)
            p[i] = KNOWN;
        for (unsigned i = 0; i < k; i++)
            if ((size_t)c * k + i >= pl->info_bits)
                p[i] = KNOWN;
        for (unsigned b = 0; b < s; b++) {
            unsigned i = 2u * z + b;
            if (p[i] != KNOWN)
                p[i] = (int16_t)((int)in[b] * (1 << LLR_UP));
        }
        /* parity: the rows in use and the bits that came in */
        unsigned last = CORE_ROWS;
        memset(l->row_on, 0, sizeof(l->row_on));
        memset(l->have, 0, (size_t)FART_LDPC_ROWS * z);
        for (unsigned q = 0; q < PAR_BITS(pl); q++) {
            int v = in[s + q];
            if (!v)
                continue;
            unsigned row = q / z;
            p[SYS_COLS * z + q] = (int16_t)(v * (1 << LLR_UP));
            l->have[q] = 1;
            l->row_on[row] = 1;
            if (row + 1u > last)
                last = row + 1u;
        }
        up.rows = last;
        l->use_have = true;
        if (!decode_cw(l, &up, &iters))
            fail++;
        l->use_have = false;
        for (unsigned i = 0; i < k; i++) {
            size_t b = (size_t)c * k + i;
            if (b < pl->info_bits && p[i] < 0)
                msg[b >> 3] |= (uint8_t)(0x80u >> (b & 7u));
        }
    }
    if (res) {
        res->cw_fail = fail;
        res->iterations = iters;
    }
    return fail;
}
