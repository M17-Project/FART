/* SPDX-License-Identifier: GPL-3.0-or-later */
/* LDPC code and payload decoder of the burst receivers: see pfec.h. */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "crc.h"
#include "fart/frontend.h"
#include "payload.h"
#include "pfec.h"
#include "phy_internal.h"
#include "harq.h"
#include "ldpc.h"
#include "softber.h"

/* ------------------------------------------------------------------ */
/* Payload                                                             */

#define PFEC_CRC_LEN FART_PAYLOAD_CRC_LEN
/* Key of the LDPC bursts in the combining with incremental redundancy:
 * all profiles of a receiver family share the mother code of a length */
#define PFEC_KEY_IR 0x1000u

/* LDPC parameters of a frame of len bytes and its CRC. */
static int ldpc_plan(const struct fart_phy_profile *pr, size_t len,
                     struct fart_ldpc_plan *pl)
{
    return fart_ldpc_plan(8u * (len + PFEC_CRC_LEN), fart_pfec_ldpc_rate(pr),
                          pl);
}

struct fart_pfec {
    uint32_t fs;
    size_t max_frame, max_bits;
    fart_payload_t *pl_dec, *pl_enc;
    fart_ldpc_t *ldpc;
    fart_harq_t *harq;
    bool harq_ir;       /* incremental redundancy in the combining */
    unsigned tx_rv;     /* RV of the LDPC bursts that we send */
    uint64_t rx_rv[4];
    size_t cb_max;      /* circular buffers of the longest frame */
    int8_t *cbllr;      /* soft values in buffer order */
    uint32_t *pos;      /* buffer position of each bit of a burst */
    uint8_t *buf;       /* frame + CRC */
    uint8_t *code;      /* coded bits, packed */
    int8_t *llr, *llr2;
    uint8_t *soft2;
    int16_t *post;
    /* the last burst, for fart_phy_true_ber() */
    const struct fart_phy_profile *last_pr;
    const uint8_t *last_soft;
    size_t last_len;
    int last_code;
    unsigned last_rv;
    /* context of the encoder for harq.c */
    const struct fart_phy_profile *enc_pr;
    size_t enc_len;
    int enc_code;
    unsigned enc_rv;
    bool enc_cb;        /* the whole circular buffer */
};

fart_pfec_t *fart_pfec_create(uint32_t sample_rate, size_t max_frame,
                              size_t max_bits)
{
    fart_pfec_t *pf = calloc(1, sizeof(*pf));
    if (!pf)
        return NULL;
    pf->fs = sample_rate;
    pf->max_frame = max_frame;
    pf->max_bits = max_bits;
    pf->pl_dec = fart_payload_create(max_frame);
    pf->pl_enc = fart_payload_create(max_frame);
    pf->ldpc = fart_ldpc_create();
    pf->buf = calloc(max_frame + PFEC_CRC_LEN + 8u, 1);
    pf->code = calloc(max_bits / 8u + 8u, 1);
    pf->llr = calloc(max_bits + 8u, 1);
    pf->llr2 = calloc(max_bits + 8u, 1);
    pf->soft2 = calloc(max_bits + 8u, 1);
    pf->post = calloc(max_bits + 8u, sizeof(*pf->post));
    /* the circular buffers of the longest frame (any rate: Ncb does not
     * depend on it) */
    struct fart_ldpc_plan pl;
    if (fart_ldpc_plan(8u * (max_frame + PFEC_CRC_LEN), FART_LDPC_R12,
                       &pl) == 0)
        pf->cb_max = (size_t)pl.ncw * fart_ldpc_cb_len(&pl);
    pf->cbllr = calloc(pf->cb_max + 8u, 1);
    pf->pos = calloc(max_bits + 8u, sizeof(*pf->pos));
    if (!pf->pl_dec || !pf->pl_enc || !pf->ldpc || !pf->buf || !pf->code ||
        !pf->llr || !pf->llr2 || !pf->soft2 || !pf->post || !pf->cbllr ||
        !pf->pos) {
        fart_pfec_destroy(pf);
        return NULL;
    }
    return pf;
}

void fart_pfec_destroy(fart_pfec_t *pf)
{
    if (!pf)
        return;
    fart_payload_destroy(pf->pl_dec);
    fart_payload_destroy(pf->pl_enc);
    fart_ldpc_destroy(pf->ldpc);
    fart_harq_destroy(pf->harq);
    free(pf->buf);
    free(pf->code);
    free(pf->llr);
    free(pf->llr2);
    free(pf->soft2);
    free(pf->post);
    free(pf->cbllr);
    free(pf->pos);
    free(pf);
}


static void put_crc(uint8_t *buf, size_t len)
{
    uint32_t key = fart_crc32(buf, len);
    buf[len] = (uint8_t)(key >> 24);
    buf[len + 1] = (uint8_t)(key >> 16);
    buf[len + 2] = (uint8_t)(key >> 8);
    buf[len + 3] = (uint8_t)key;
}

void fart_pfec_ldpc_encode(fart_pfec_t *pf,
                           const struct fart_phy_profile *pr,
                           const uint8_t *frame, size_t len, unsigned rv,
                           uint8_t *out)
{
    struct fart_ldpc_plan pl;
    if (len > pf->max_frame ||
        ldpc_plan(pr, len, &pl) != 0)
        return;
    memcpy(pf->buf, frame, len);
    put_crc(pf->buf, len);
    fart_ldpc_encode_rv(pf->ldpc, &pl, rv, pf->buf, out);
}

unsigned fart_pfec_tx_rv(const fart_pfec_t *pf)
{
    return pf->tx_rv;
}

/* The whole circular buffer of a frame (incremental redundancy). */
static void ldpc_encode_cb(fart_pfec_t *pf,
                           const struct fart_phy_profile *pr,
                           const uint8_t *frame, size_t len, uint8_t *out)
{
    struct fart_ldpc_plan pl;
    if (len > pf->max_frame || ldpc_plan(pr, len, &pl) != 0)
        return;
    memcpy(pf->buf, frame, len);
    put_crc(pf->buf, len);
    fart_ldpc_encode_cb(pf->ldpc, &pl, pf->buf, out);
}


static void encode_any(fart_pfec_t *pf, int code,
                       const struct fart_phy_profile *pr,
                       const uint8_t *frame, size_t len, unsigned rv,
                       uint8_t *out)
{
    if (fart_pfec_is_ldpc(code, pr)) {
        fart_pfec_ldpc_encode(pf, pr, frame, len, rv, out);
        return;
    }
    fart_payload_encode(pf->pl_enc, pr->fec, frame, len, out);
}

static void harq_enc(void *ctx, const uint8_t *frame, uint8_t *out)
{
    fart_pfec_t *pf = ctx;
    if (pf->enc_cb)
        ldpc_encode_cb(pf, pf->enc_pr, frame, pf->enc_len, out);
    else
        encode_any(pf, pf->enc_code, pf->enc_pr, frame, pf->enc_len,
                   pf->enc_rv, out);
}

/* Soft bit (0 to 255, 255 = 1) <-> signed value (positive = 0), without
 * a zero. */
static inline int8_t soft_to_llr(uint8_t s)
{
    int v = s >= 128 ? 127 - (int)s : 128 - (int)s;
    return (int8_t)(v > 127 ? 127 : v < -127 ? -127 : v);
}

static inline uint8_t llr_to_soft(int8_t v)
{
    return (uint8_t)(v > 0 ? 128 - v : 127 - v);
}

/* The CRC of the frame in pf->buf, after the decoder. */
static int crc_good(fart_pfec_t *pf, size_t len, uint8_t *msg)
{
    memcpy(msg, pf->buf, len);
    uint32_t key = ((uint32_t)pf->buf[len] << 24) |
                   ((uint32_t)pf->buf[len + 1] << 16) |
                   ((uint32_t)pf->buf[len + 2] << 8) | pf->buf[len + 3];
    return fart_crc32(pf->buf, len) == key;
}

/* Buffer positions of the bits of a burst with the redundancy version
 * rv, into pf->pos. */
static void rv_positions(fart_pfec_t *pf, const struct fart_ldpc_plan *pl,
                         unsigned rv)
{
    unsigned ncb = fart_ldpc_cb_len(pl);
    for (unsigned c = 0; c < pl->ncw; c++)
        for (unsigned j = 0; j < pl->e; j++)
            pf->pos[(size_t)c * pl->e + j] =
                c * ncb + fart_ldpc_rv_pos(pl, rv, j);
}

/* Decode from soft values in buffer order (pf->cbllr or out of harq.c). */
static int decode_cb(fart_pfec_t *pf, const struct fart_phy_profile *pr,
                     size_t len, const int8_t *cb, uint8_t *msg)
{
    struct fart_ldpc_plan pl;
    if (ldpc_plan(pr, len, &pl) != 0)
        return 0;
    fart_ldpc_decode_cb(pf->ldpc, &pl, cb, pf->buf, NULL);
    return crc_good(pf, len, msg);
}

/* One run of the decoder. post: for LDPC, the decoder output (RV 0). */
static int decode_once(fart_pfec_t *pf, bool ldpc, unsigned rv,
                       const struct fart_phy_profile *pr, size_t len,
                       const uint8_t *soft, const int8_t *llr, uint8_t *msg,
                       bool want_post)
{
    if (!ldpc) {
        return fart_payload_decode(pf->pl_dec, pr->fec, soft, len, msg) == 1;
    }
    struct fart_ldpc_plan pl;
    if (ldpc_plan(pr, len, &pl) != 0)
        return 0;
    if (rv) {
        /* a burst with another part of the buffer: decode in buffer
         * order */
        size_t nb = (size_t)pl.ncw * fart_ldpc_cb_len(&pl);
        if (nb > pf->cb_max)
            return 0;
        rv_positions(pf, &pl, rv);
        memset(pf->cbllr, 0, nb);
        for (size_t i = 0; i < pl.tx_bits; i++)
            pf->cbllr[pf->pos[i]] = llr[i];
        return decode_cb(pf, pr, len, pf->cbllr, msg);
    }
    fart_ldpc_decode(pf->ldpc, &pl, llr, pf->buf, want_post ? pf->post : NULL,
                     NULL);
    memcpy(msg, pf->buf, len);
    uint32_t key = ((uint32_t)pf->buf[len] << 24) |
                   ((uint32_t)pf->buf[len + 1] << 16) |
                   ((uint32_t)pf->buf[len + 2] << 8) | pf->buf[len + 3];
    /* The CRC decides. A code word whose parity bits did not all
     * converge can still have the right message. */
    return fart_crc32(pf->buf, len) == key;
}

/* The bursts of the combining: key, positions and encoder. */
static void harq_burst(fart_pfec_t *pf, int code, unsigned rv,
                       const struct fart_phy_profile *pr, size_t len,
                       size_t nbits, bool ldpc, struct fart_harq_burst *b)
{
    memset(b, 0, sizeof(*b));
    b->len = len;
    b->v = pf->llr;
    b->nbits = nbits;
    pf->enc_pr = pr;
    pf->enc_len = len;
    pf->enc_code = code;
    pf->enc_rv = rv;
    pf->enc_cb = false;
    struct fart_ldpc_plan pl;
    if (ldpc && pf->harq_ir && ldpc_plan(pr, len, &pl) == 0 &&
        (size_t)pl.ncw * fart_ldpc_cb_len(&pl) <= pf->cb_max) {
        /* incremental redundancy: buffer positions, any profile */
        rv_positions(pf, &pl, rv);
        b->key = PFEC_KEY_IR;
        b->pos = pf->pos;
        b->blen = (size_t)pl.ncw * fart_ldpc_cb_len(&pl);
        pf->enc_cb = true;
        return;
    }
    /* chase: bursts of one profile, code and RV are the same burst */
    b->key = (unsigned)pr->id | (ldpc ? 0x100u : 0u) | (rv << 9);
    b->blen = nbits;
}

void fart_pfec_prepare(fart_pfec_t *pf, int code,
                       const struct fart_phy_profile *pr, size_t len)
{
    if (!fart_pfec_is_ldpc(code, pr) && len <= pf->max_frame)
        fart_payload_prepare(pf->pl_dec, pr->fec, len);
}

int fart_pfec_decode(fart_pfec_t *pf, int code, unsigned rv,
                     const struct fart_phy_profile *pr, size_t len,
                     const uint8_t *soft, float llr_scale, fart_sample_t now,
                     uint8_t *msg, struct fart_pfec_result *res)
{
    size_t nbits = fart_coded_bits(code, pr, len);
    bool ldpc = fart_pfec_is_ldpc(code, pr);

    res->ber = NAN;
    res->ber_post = NAN;
    res->harq = false;
    pf->last_pr = NULL;
    if (nbits == 0 || nbits > pf->max_bits || len > pf->max_frame)
        return 0;
    pf->last_pr = pr;
    pf->last_soft = soft;
    pf->last_len = len;
    pf->last_code = code;
    if (!ldpc)
        rv = 0;
    pf->last_rv = rv & 3u;
    if (ldpc)
        (void)__atomic_fetch_add(&pf->rx_rv[rv & 3u], 1, __ATOMIC_RELAXED);

    float scale = llr_scale > 0 ? llr_scale
                                : fart_softber_scale_blind(soft, nbits);
    res->ber = fart_softber_soft(soft, nbits, scale);

    bool need_llr = ldpc || pf->harq;
    if (need_llr)
        for (size_t i = 0; i < nbits; i++)
            pf->llr[i] = soft_to_llr(soft[i]);
    rv &= 3u;
    int valid = decode_once(pf, ldpc, rv, pr, len, soft, pf->llr, msg, true);
    if (ldpc && rv == 0) {
        struct fart_ldpc_plan pl;
        ldpc_plan(pr, len, &pl);
        res->ber_post = fart_softber_llr(pf->post, pl.tx_bits, scale);
    }
    if (!pf->harq)
        return valid;

    struct fart_harq_burst hb;
    harq_burst(pf, code, rv, pr, len, nbits, ldpc, &hb);
    if (valid) {
        /* kept bursts of this frame wait for nothing now */
        fart_harq_decoded(pf->harq, &hb, harq_enc, pf);
        return valid;
    }
    int8_t *out = hb.pos ? pf->cbllr : pf->llr2;
    if (!fart_harq_failed(pf->harq, &hb, now, harq_enc, pf, out))
        return 0;
    if (hb.pos) {
        valid = decode_cb(pf, pr, len, pf->cbllr, msg);
    } else {
        for (size_t i = 0; i < nbits; i++)
            pf->soft2[i] = llr_to_soft(pf->llr2[i]);
        valid = decode_once(pf, ldpc, rv, pr, len, pf->soft2, pf->llr2, msg,
                            false);
    }
    fart_harq_result(pf->harq, valid != 0);
    res->harq = valid != 0;
    return valid;
}

/* ------------------------------------------------------------------ */
/* Public functions                                                    */

static fart_pfec_t *pfec_of(fart_phy_t *p)
{
    p = fart_phy_frontend_inner(p);   /* behind a front end wrapper */
    if (fart_phy_is_cgmsk(p))
        return fart_phy_cgmsk_pfec(p);
    if (fart_phy_is_lphy(p))
        return fart_phy_lphy_pfec(p);
    return NULL;
}

static int *code_of(fart_phy_t *p)
{
    p = fart_phy_frontend_inner(p);
    if (fart_phy_is_cgmsk(p))
        return fart_phy_cgmsk_code(p);
    if (fart_phy_is_lphy(p))
        return fart_phy_lphy_code(p);
    return NULL;
}

int fart_phy_set_code(fart_phy_t *p, int code)
{
    int *c = code_of(p);
    struct fart_phy_info info;

    if (!c || (code != FART_PHY_CODE_CONV && code != FART_PHY_CODE_LDPC))
        return -1;
    if (code == FART_PHY_CODE_LDPC) {
        const struct fart_phy_profile *pr;
        if (p->ops->get_info(p, &info) != 0)
            return -1;
        pr = fart_phy_profile_get(info.phy_id);
        if (!pr || !fart_pfec_ldpc_rate(pr))
            return -1;
    } else {
        const struct fart_phy_profile *pr;
        if (p->ops->get_info(p, &info) != 0)
            return -1;
        pr = fart_phy_profile_get(info.phy_id);
        if (pr && !fart_pfec_has_conv(pr))
            return -1;
    }
    *c = code;
    return 0;
}

int fart_phy_get_code(fart_phy_t *p)
{
    int *c = code_of(p);
    return c ? *c : FART_PHY_CODE_CONV;
}

int fart_phy_set_harq(fart_phy_t *p, const struct fart_phy_harq_config *cfg)
{
    fart_pfec_t *pf = pfec_of(p);
    if (!pf)
        return -1;
    fart_harq_t *h = NULL;
    if (cfg && cfg->entries) {
        size_t mb = pf->max_bits;
        if (cfg->ir && pf->cb_max > mb)
            mb = pf->cb_max;
        h = fart_harq_create(cfg, pf->fs, pf->max_frame, mb);
        if (!h)
            return -1;
    }
    fart_harq_destroy(pf->harq);
    pf->harq = h;
    pf->harq_ir = h && cfg->ir;
    return 0;
}

int fart_phy_get_harq_stats(fart_phy_t *p, struct fart_phy_harq_stats *st)
{
    fart_pfec_t *pf = pfec_of(p);
    memset(st, 0, sizeof(*st));
    if (!pf || !pf->harq)
        return -1;
    fart_harq_get_stats(pf->harq, st);
    /* the decoder may count in its thread ([phy] rx_thread) */
    for (unsigned i = 0; i < 4; i++)
        st->rx_rv[i] = __atomic_load_n(&pf->rx_rv[i], __ATOMIC_RELAXED);
    return 0;
}

int fart_phy_set_tx_rv(fart_phy_t *p, unsigned rv)
{
    fart_pfec_t *pf = pfec_of(p);
    if (!pf || rv >= FART_LDPC_RV_MAX)
        return -1;
    pf->tx_rv = rv;
    return 0;
}

unsigned fart_phy_get_tx_rv(fart_phy_t *p)
{
    fart_pfec_t *pf = pfec_of(p);
    return pf ? pf->tx_rv : 0;
}

float fart_phy_true_ber(fart_phy_t *p, const uint8_t *frame, size_t len)
{
    fart_pfec_t *pf = pfec_of(p);
    if (!pf || !pf->last_pr || len != pf->last_len)
        return NAN;
    size_t nbits = fart_coded_bits(pf->last_code, pf->last_pr, len);
    encode_any(pf, pf->last_code, pf->last_pr, frame, len, pf->last_rv,
               pf->code);
    return fart_softber_count(pf->last_soft, pf->code, nbits);
}
