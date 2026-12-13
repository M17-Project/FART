/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Payload coding with the convolutional code: see payload.h. */
#include <stdlib.h>
#include <string.h>

#include "fe/conv.h"
#include "crc.h"
#include "payload.h"

static const uint8_t white[4] = { 0xb4, 0x6a, 0x8b, 0xc5 };

struct fart_payload {
    size_t max_len;
    uint8_t *buf;          /* frame + CRC                          */
    uint8_t *soft;         /* soft values before the interleaver   */
    uint32_t *perm;        /* interleaver: bit k on air is bit
                            * perm[k] of the coded bytes           */
    uint32_t *pairs;       /* interleaver: partner bytes, 4 passes */
    size_t perm_n;         /* bytes of the table, 0 = none          */
    size_t pairs_n;        /* bytes of the partner table, 0 = none  */
    fart_viterbi_t *vit;
};

fart_payload_t *fart_payload_create(size_t max_len)
{
    fart_payload_t *p = calloc(1, sizeof(*p));
    if (!p)
        return NULL;
    size_t nmax = fart_payload_bytes(FART_PHY_FEC_CONV_R12, max_len);
    p->max_len = max_len;
    p->buf = calloc(max_len + FART_PAYLOAD_CRC_LEN, 1);
    p->pairs = calloc(4u * (nmax / 2u + 1u), sizeof(*p->pairs));
    p->soft = calloc(8u * nmax, 1);
    p->perm = calloc(8u * nmax, sizeof(*p->perm));
    size_t vn = fart_viterbi_mem_size(max_len + FART_PAYLOAD_CRC_LEN);
    void *vm = malloc(vn);
    p->vit = vm ? fart_viterbi_init(vm, vn, max_len + FART_PAYLOAD_CRC_LEN)
                : NULL;
    if (!p->vit)
        free(vm);
    if (!p->buf || !p->pairs || !p->soft || !p->perm || !p->vit) {
        fart_payload_destroy(p);
        return NULL;
    }
    return p;
}

void fart_payload_destroy(fart_payload_t *p)
{
    if (!p)
        return;
    free(p->buf);
    free(p->pairs);
    free(p->soft);
    free(p->perm);
    free(p->vit); /* the decoder is at the start of its block */
    free(p);
}

/* ------------------------------------------------------------------ */
/* Interleaver                                                         */

static unsigned isqrt(size_t n)
{
    unsigned r = 0;
    while ((size_t)(r + 1u) * (r + 1u) <= n)
        r++;
    return r;
}

static const uint8_t pass_mask[4] = { 0xff, 0x0f, 0x55, 0x33 };
static const unsigned pass_cols[4] = { 0, 2, 4, 8 };

/* Partner bytes of one pass: byte 2 i swaps with byte 2 pj[i] + 1. */
static void pass_pairs(uint32_t *pj, size_t n, size_t rows, size_t cols)
{
    size_t half = n / 2u, r = 0, c = n / 3u;
    for (size_t i = 0; i < half; i++) {
        size_t j;
        do {
            j = r * cols + c;
            if (++r == rows) {
                r = 0;
                c = (c + 1u) % cols;
            }
        } while (j >= half);
        pj[i] = (uint32_t)j;
    }
}

/* The partner bytes of the four passes (the encoder needs only these). */
static void make_pairs(fart_payload_t *p, size_t n)
{
    if (p->pairs_n == n)
        return;
    size_t half = n / 2u;
    size_t rows = 1u + isqrt(n);
    size_t cols = n / rows;
    while (rows * cols <= n)
        cols++;
    for (unsigned ps = 0; ps < 4; ps++)
        pass_pairs(p->pairs + ps * half, n, rows, cols + pass_cols[ps]);
    p->pairs_n = n;
}

/* The bit permutation (the decoder). */
static void make_perm(fart_payload_t *p, size_t n)
{
    if (p->perm_n == n)
        return;
    size_t half = n / 2u;
    make_pairs(p, n);
    /* the same passes on the bit numbers */
    for (size_t k = 0; k < 8u * n; k++)
        p->perm[k] = (uint32_t)k;
    for (unsigned ps = 0; ps < 4; ps++) {
        const uint32_t *pj = p->pairs + ps * half;
        for (size_t i = 0; i < half; i++) {
            uint32_t *a = p->perm + 8u * (2u * i);
            uint32_t *b = p->perm + 8u * (2u * pj[i] + 1u);
            for (unsigned k = 0; k < 8; k++)
                if (pass_mask[ps] & (0x80u >> k)) {
                    uint32_t t = a[k];
                    a[k] = b[k];
                    b[k] = t;
                }
        }
    }
    p->perm_n = n;
}

/* Interleave n bytes in place. */
static void interleave(fart_payload_t *p, uint8_t *x, size_t n)
{
    size_t half = n / 2u;
    make_pairs(p, n);
    for (unsigned ps = 0; ps < 4; ps++) {
        const uint32_t *pj = p->pairs + ps * half;
        uint8_t m = pass_mask[ps];
        for (size_t i = 0; i < half; i++) {
            uint8_t *a = x + 2u * i, *b = x + 2u * pj[i] + 1u;
            uint8_t d = (uint8_t)((*a ^ *b) & m);
            *a ^= d;
            *b ^= d;
        }
    }
}

/* ------------------------------------------------------------------ */

static void whiten(uint8_t *d, size_t n)
{
    for (size_t i = 0; i < n; i++)
        d[i] ^= white[i & 3u];
}

/* Steps 3 and 4 on the k whitened bytes of p->buf. out: n bytes. */
static void code_buf(fart_payload_t *p, int fec, size_t k, size_t n,
                     uint8_t *out)
{
    fart_conv_encode(fec, p->buf, k, out);
    interleave(p, out, n);
}

int fart_payload_encode(fart_payload_t *p, int fec, const uint8_t *frame,
                        size_t len, uint8_t *out)
{
    size_t n = fart_payload_bytes(fec, len);
    if (n == 0 || len > p->max_len)
        return -1;
    size_t k = len + FART_PAYLOAD_CRC_LEN;
    memcpy(p->buf, frame, len);
    uint32_t crc = fart_crc32(p->buf, len);
    for (unsigned i = 0; i < FART_PAYLOAD_CRC_LEN; i++)
        p->buf[len + i] = (uint8_t)(crc >> (24 - 8 * i));
    whiten(p->buf, k);
    code_buf(p, fec, k, n, out);
    return 0;
}

int fart_payload_recode_last(fart_payload_t *p, int fec, size_t len,
                             uint8_t *out)
{
    size_t n = fart_payload_bytes(fec, len);
    if (n == 0 || len > p->max_len)
        return -1;
    size_t k = len + FART_PAYLOAD_CRC_LEN;
    whiten(p->buf, k);
    code_buf(p, fec, k, n, out);
    whiten(p->buf, k);
    return 0;
}

void fart_payload_prepare(fart_payload_t *p, int fec, size_t len)
{
    size_t n = fart_payload_bytes(fec, len);
    if (n != 0 && len <= p->max_len)
        make_perm(p, n);
}

int fart_payload_decode(fart_payload_t *p, int fec, const uint8_t *soft,
                        size_t len, uint8_t *frame)
{
    size_t n = fart_payload_bytes(fec, len);
    if (n == 0 || len > p->max_len)
        return -1;
    size_t k = len + FART_PAYLOAD_CRC_LEN;
    make_perm(p, n);
    for (size_t b = 0; b < 8u * n; b++)
        p->soft[p->perm[b]] = soft[b];
    if (fart_viterbi_decode(p->vit, fec, p->soft, k, p->buf) != 0)
        return -1;
    whiten(p->buf, k);
    memcpy(frame, p->buf, len);
    uint32_t crc = ((uint32_t)p->buf[len] << 24) |
                   ((uint32_t)p->buf[len + 1] << 16) |
                   ((uint32_t)p->buf[len + 2] << 8) | p->buf[len + 3];
    return fart_crc32(p->buf, len) == crc;
}
