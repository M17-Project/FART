/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Chase combining of a failed burst with its retransmission: see harq.h. */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "harq.h"

#define HARQ_MIN_FREE   64u    /* coded bits that no changing bit touches */
#define HARQ_RHO_MIN    0.10f  /* smallest normalised correlation */
#define HARQ_RHO_SIGMA  5.0f   /* and so many standard deviations of the
                                * correlation of two different frames */
#define HARQ_COUNT_MAX  15u
/* Step 1 also runs on HARQ_CHUNKS parts of the new burst, in its bit
 * order: two frames that differ in a few bits (MSDUs of one flow, a
 * payload of zeros) correlate on the message bits and not on the parity
 * bits. The pair must correlate in every part with enough common bits. */
#define HARQ_CHUNKS     16u
#define HARQ_CHUNK_MIN  64u

struct harq_entry {
    bool used;
    unsigned key;
    size_t len, blen;
    fart_sample_t t;
    unsigned count;         /* bursts in the sum */
    int16_t *sum;
};

struct fart_harq {
    unsigned n;
    struct harq_entry *e;
    uint64_t timeout;       /* samples */
    uint64_t protect;       /* samples */
    size_t min_len, max_frame, max_bits;
    /* bits of the frame that can change in a retransmission */
    unsigned m;
    uint32_t pos[FART_HARQ_MASK_BITS_MAX];  /* byte << 3 | bit from the top */
    /* dependence pattern of each coded bit, for one profile and length */
    uint32_t *label;
    bool label_ok;
    unsigned label_key;
    size_t label_len, label_blen;
    int32_t *bins;          /* 2^m */
    uint8_t *frame, *c0, *c1;
    int cur;                /* entry of the last combination, or -1 */
    fart_sample_t cur_t;
    struct fart_phy_harq_stats st;
};

/* With [phy] rx_thread the decoder counts in its thread while the station
 * loop reads the statistics. */
#define COUNT(c)   ((void)__atomic_fetch_add(&(c), 1, __ATOMIC_RELAXED))
#define COUNTED(c) __atomic_load_n(&(c), __ATOMIC_RELAXED)

fart_harq_t *fart_harq_create(const struct fart_phy_harq_config *cfg,
                              uint32_t sample_rate, size_t max_frame,
                              size_t max_bits)
{
    if (!cfg || cfg->entries == 0 || max_bits == 0 || max_frame == 0)
        return NULL;
    fart_harq_t *h = calloc(1, sizeof(*h));
    if (!h)
        return NULL;
    for (size_t i = 0; i < cfg->mask_len && cfg->mask; i++)
        for (unsigned b = 0; b < 8; b++)
            if (cfg->mask[i] & (0x80u >> b)) {
                if (h->m == FART_HARQ_MASK_BITS_MAX) {
                    free(h);
                    return NULL;
                }
                h->pos[h->m++] = (uint32_t)(i << 3 | b);
            }
    h->n = cfg->entries;
    uint32_t ms = cfg->timeout_ms ? cfg->timeout_ms : 3000u;
    h->timeout = (uint64_t)ms * sample_rate / 1000u;
    uint32_t pms = cfg->protect_ms ? cfg->protect_ms : ms / 3u;
    h->protect = (uint64_t)pms * sample_rate / 1000u;
    h->min_len = cfg->min_len;
    h->max_frame = max_frame;
    h->max_bits = max_bits;
    h->cur = -1;
    h->e = calloc(h->n, sizeof(*h->e));
    h->label = calloc(max_bits, sizeof(*h->label));
    h->bins = calloc((size_t)1 << h->m, sizeof(*h->bins));
    h->frame = calloc(max_frame, 1);
    h->c0 = calloc(max_bits / 8 + 1, 1);
    h->c1 = calloc(max_bits / 8 + 1, 1);
    bool ok = h->e && h->label && h->bins && h->frame && h->c0 && h->c1;
    for (unsigned i = 0; ok && i < h->n; i++) {
        h->e[i].sum = calloc(max_bits, sizeof(*h->e[i].sum));
        ok = h->e[i].sum != NULL;
    }
    if (!ok) {
        fart_harq_destroy(h);
        return NULL;
    }
    h->st.mem_bytes = h->n * max_bits * sizeof(int16_t) +
                      max_bits * (sizeof(*h->label) + 1u) +
                      2u * (max_bits / 8u + 1u) +
                      ((size_t)1 << h->m) * sizeof(*h->bins);
    return h;
}

void fart_harq_destroy(fart_harq_t *h)
{
    if (!h)
        return;
    for (unsigned i = 0; h->e && i < h->n; i++)
        free(h->e[i].sum);
    free(h->e);
    free(h->label);
    free(h->bins);
    free(h->frame);
    free(h->c0);
    free(h->c1);
    free(h);
}

void fart_harq_get_stats(const fart_harq_t *h, struct fart_phy_harq_stats *st)
{
    *st = (struct fart_phy_harq_stats){
        .stored = COUNTED(h->st.stored),
        .combined = COUNTED(h->st.combined),
        .recovered = COUNTED(h->st.recovered),
        .not_kept = COUNTED(h->st.not_kept),
        .freed = COUNTED(h->st.freed),
        .mismatch = COUNTED(h->st.mismatch),
        .mem_bytes = h->st.mem_bytes,
    };
}

/* label[i]: bit j is set if the coded bit i depends on the changing bit j */
static void make_labels(fart_harq_t *h, unsigned key, size_t len, size_t nbits,
                        fart_harq_enc_fn enc, void *ctx)
{
    if (h->label_ok && h->label_key == key && h->label_len == len &&
        h->label_blen == nbits)
        return;
    size_t nb = (nbits + 7u) / 8u;
    memset(h->label, 0, nbits * sizeof(*h->label));
    memset(h->frame, 0, len);
    enc(ctx, h->frame, h->c0);
    for (unsigned j = 0; j < h->m; j++) {
        size_t byte = h->pos[j] >> 3;
        if (byte >= len)
            continue;
        uint8_t bit = (uint8_t)(0x80u >> (h->pos[j] & 7u));
        h->frame[byte] = bit;
        enc(ctx, h->frame, h->c1);
        h->frame[byte] = 0;
        for (size_t i = 0; i < nb; i++) {
            uint8_t x = h->c0[i] ^ h->c1[i];
            if (!x)
                continue;
            for (unsigned b = 0; b < 8 && i * 8u + b < nbits; b++)
                if (x & (0x80u >> b))
                    h->label[i * 8u + b] |= UINT32_C(1) << j;
        }
    }
    h->label_ok = true;
    h->label_key = key;
    h->label_len = len;
    h->label_blen = nbits;
}

/* Walsh-Hadamard transform, n = 2^m values, in place. */
static void wht(int32_t *x, size_t n)
{
    for (size_t s = 1; s < n; s <<= 1)
        for (size_t i = 0; i < n; i += s << 1)
            for (size_t j = i; j < i + s; j++) {
                int32_t a = x[j], b = x[j + s];
                x[j] = a + b;
                x[j + s] = a - b;
            }
}

static void keep(fart_harq_t *h, const struct fart_harq_burst *b,
                 fart_sample_t now)
{
    struct harq_entry *e = NULL, *newest = NULL;
    bool free_one = false;
    for (unsigned i = 0; i < h->n; i++) {
        if (!h->e[i].used) {
            e = &h->e[i];
            free_one = true;
            break;
        }
        if (!e || h->e[i].t < e->t)
            e = &h->e[i];   /* the oldest */
        if (!newest || h->e[i].t > newest->t)
            newest = &h->e[i];
    }
    /* All in use and the oldest one younger than `protect`: the older
     * entries wait for their retransmission (an aggregate repeats its
     * losses in their order), the newest one gives its place. */
    if (!free_one && (now <= e->t || now - e->t < h->protect)) {
        e = newest;
        COUNT(h->st.not_kept);
    }
    e->used = true;
    e->key = b->key;
    e->len = b->len;
    e->blen = b->blen;
    e->t = now;
    e->count = 1;
    if (b->pos) {
        memset(e->sum, 0, b->blen * sizeof(*e->sum));
        for (size_t i = 0; i < b->nbits; i++)
            e->sum[b->pos[i]] = b->v[i];
    } else {
        for (size_t i = 0; i < b->nbits; i++)
            e->sum[i] = b->v[i];
    }
    COUNT(h->st.stored);
}

static inline int8_t level(const struct harq_entry *e, size_t i)
{
    int s = e->sum[i], c = (int)e->count;
    int q = s >= 0 ? (s + c / 2) / c : -((-s + c / 2) / c);
    return (int8_t)(q > 127 ? 127 : q < -127 ? -127 : q);
}

/* Step 1: the kept burst that carries the frame of b, or -1. */
static int find_match(fart_harq_t *h, const struct fart_harq_burst *b,
                      size_t blen, float *o_rho, int64_t *o_num,
                      int64_t *o_ea, int64_t *o_eb)
{
    const int8_t *v = b->v;
    const uint32_t *pos = b->pos;
    size_t nbits = b->nbits, len = b->len;
    unsigned key = b->key;
    /* the bits that both bursts carry and that never change */
    int best = -1;
    /* the sums of products of soft values (at most 127 each) are
     * integers: exact in int64, the correlations from them in float */
    float best_rho = 0;
    int64_t best_num = 0, best_ea = 0, best_eb = 0;
    for (unsigned k = 0; k < h->n; k++) {
        const struct harq_entry *e = &h->e[k];
        if (!e->used || e->key != key || e->len != len || e->blen != blen)
            continue;
        int64_t num = 0, ea = 0, eb = 0, ea_all = 0, eb_all = 0;
        int64_t cn[HARQ_CHUNKS] = { 0 }, ca[HARQ_CHUNKS] = { 0 },
                cb[HARQ_CHUNKS] = { 0 };
        size_t cc[HARQ_CHUNKS] = { 0 };
        size_t nfree = 0;
        for (size_t i = 0; i < nbits; i++) {
            size_t p = pos ? pos[i] : i;
            if (e->sum[p] == 0)
                continue;       /* not in the kept burst */
            int32_t a = v[i], bv = level(e, p);
            ea_all += a * a;
            eb_all += bv * bv;
            if (h->label[p] == 0) {
                size_t c = i * HARQ_CHUNKS / nbits;
                num += a * bv;
                ea += a * a;
                eb += bv * bv;
                cn[c] += a * bv;
                ca[c] += a * a;
                cb[c] += bv * bv;
                cc[c]++;
                nfree++;
            }
        }
        if (nfree < HARQ_MIN_FREE || ea <= 0 || eb <= 0)
            continue;
        float thr = HARQ_RHO_SIGMA / sqrtf((float)nfree);
        if (thr < HARQ_RHO_MIN)
            thr = HARQ_RHO_MIN;
        float rho = (float)num / sqrtf((float)ea * (float)eb);
        if (rho < thr || rho <= best_rho)
            continue;
        bool even = true;
        for (unsigned c = 0; c < HARQ_CHUNKS && even; c++) {
            if (cc[c] < HARQ_CHUNK_MIN || ca[c] <= 0 || cb[c] <= 0)
                continue;
            float r = (float)cn[c] / sqrtf((float)ca[c] * (float)cb[c]);
            even = r >= 0.5f * rho - 3.0f / sqrtf((float)cc[c]);
        }
        if (!even) {
            COUNT(h->st.mismatch);
            continue;
        }
        best = (int)k;
        best_rho = rho;
        best_num = num;
        best_ea = ea_all;
        best_eb = eb_all;
    }
    *o_rho = best_rho;
    *o_num = best_num;
    *o_ea = best_ea;
    *o_eb = best_eb;
    return best;
}

bool fart_harq_failed(fart_harq_t *h, const struct fart_harq_burst *b,
                      fart_sample_t now, fart_harq_enc_fn enc, void *ctx,
                      int8_t *out)
{
    const int8_t *v = b->v;
    const uint32_t *pos = b->pos;
    size_t nbits = b->nbits, blen = pos ? b->blen : b->nbits;
    unsigned key = b->key;
    size_t len = b->len;
    struct fart_harq_burst bb = *b;
    bb.blen = blen;

    h->cur = -1;
    for (unsigned i = 0; i < h->n; i++)
        if (h->e[i].used && now > h->e[i].t && now - h->e[i].t > h->timeout)
            h->e[i].used = false;
    if (len < h->min_len || len > h->max_frame || blen > h->max_bits ||
        nbits == 0 || nbits > blen)
        return false;

    bool any = false;
    for (unsigned i = 0; i < h->n; i++)
        any |= h->e[i].used && h->e[i].key == key && h->e[i].len == len &&
               h->e[i].blen == blen;
    if (!any) {
        keep(h, &bb, now);
        return false;
    }
    make_labels(h, key, len, blen, enc, ctx);

    float best_rho;
    int64_t best_num, best_ea, best_eb;
    int best = find_match(h, &bb, blen, &best_rho, &best_num, &best_ea,
                          &best_eb);
    if (best < 0) {
        keep(h, &bb, now);
        return false;
    }

    /* 2. the change of the frame: all hypotheses at once */
    struct harq_entry *e = &h->e[best];
    uint32_t d = 0;
    if (h->m) {
        size_t nh = (size_t)1 << h->m;
        bool any_lab = false;
        memset(h->bins, 0, nh * sizeof(*h->bins));
        for (size_t i = 0; i < nbits; i++) {
            size_t p = pos ? pos[i] : i;
            if (h->label[p] && e->sum[p] != 0) {
                h->bins[h->label[p]] += (int32_t)v[i] * level(e, p);
                any_lab = true;
            }
        }
        if (any_lab) {
            wht(h->bins, nh);
            int32_t top = h->bins[0];
            for (size_t k = 1; k < nh; k++)
                if (h->bins[k] > top) {
                    top = h->bins[k];
                    d = (uint32_t)k;
                }
            /* the correlation over all common bits must be as good as
             * over the bits that do not change */
            float rho = (float)(best_num + top) /
                        sqrtf((float)best_ea * (float)best_eb);
            if (rho < 0.5f * best_rho) {
                keep(h, &bb, now);
                return false;
            }
        }
    }

    /* 3. give the kept burst the bits of the new one, add */
    if (d)
        for (size_t p = 0; p < blen; p++)
            if (__builtin_parity(h->label[p] & d))
                e->sum[p] = (int16_t)-e->sum[p];
    if (e->count < HARQ_COUNT_MAX) {
        for (size_t i = 0; i < nbits; i++) {
            size_t p = pos ? pos[i] : i;
            e->sum[p] = (int16_t)(e->sum[p] + v[i]);
        }
        e->count++;
    }
    for (size_t p = 0; p < blen; p++)
        out[p] = e->sum[p] == 0 ? 0 : level(e, p);
    /* a bit that came in keeps a value: 0 means "not received" */
    for (size_t p = 0; p < blen; p++)
        if (out[p] == 0 && e->sum[p] != 0)
            out[p] = e->sum[p] > 0 ? 1 : -1;
    h->cur = best;
    h->cur_t = now;
    COUNT(h->st.combined);
    return true;
}

void fart_harq_result(fart_harq_t *h, bool ok)
{
    if (h->cur < 0)
        return;
    if (ok) {
        h->e[h->cur].used = false;
        COUNT(h->st.recovered);
    } else {
        h->e[h->cur].t = h->cur_t;
    }
    h->cur = -1;
}

void fart_harq_decoded(fart_harq_t *h, const struct fart_harq_burst *b,
                       fart_harq_enc_fn enc, void *ctx)
{
    size_t blen = b->pos ? b->blen : b->nbits;
    bool any = false;
    for (unsigned i = 0; i < h->n; i++)
        any |= h->e[i].used && h->e[i].key == b->key &&
               h->e[i].len == b->len && h->e[i].blen == blen;
    if (!any || b->len < h->min_len || blen > h->max_bits)
        return;
    make_labels(h, b->key, b->len, blen, enc, ctx);
    for (;;) {
        float rho;
        int64_t num, ea, eb;
        int k = find_match(h, b, blen, &rho, &num, &ea, &eb);
        if (k < 0)
            break;
        h->e[k].used = false;
        COUNT(h->st.freed);
    }
}
