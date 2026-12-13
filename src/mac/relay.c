/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Relay header, CODED frame and the pool of sent relayed MSDUs: the
 * pure parts of the relay mode and of COPE. See relay.h. The state
 * machine (what the hotspot codes, the two ACKs) is in mac.c, section
 * "Relay and COPE".
 */
#include <stdlib.h>
#include <string.h>

#include "relay.h"

void fart_relay_put_hdr(uint8_t *buf, const struct fart_relay_hdr *h)
{
    fart_put16(buf, h->dst);
    fart_put16(buf + 2, h->src);
    fart_put16(buf + 4, h->rid);
    buf[6] = h->pt;
}

static bool addr_ok(fart_addr_t a)
{
    return a != FART_ADDR_NONE && a != FART_ADDR_BROADCAST;
}

int fart_relay_parse(const uint8_t *msdu, size_t len, struct fart_relay_hdr *h)
{
    if (!msdu || len < FART_RELAY_HDR_LEN)
        return -1;
    h->dst = fart_get16(msdu);
    h->src = fart_get16(msdu + 2);
    h->rid = fart_get16(msdu + 4);
    h->pt = msdu[6];
    if (!addr_ok(h->dst) || !addr_ok(h->src) || h->dst == h->src)
        return -1;
    return 0;
}

/* The byte layout of the CODED frame is in mac_frame.h. */
size_t fart_coded_build(uint8_t *buf, size_t cap,
                        const struct fart_frame_hdr *hdr,
                        const struct fart_coded *c,
                        const uint8_t *n0, const uint8_t *n1)
{
    size_t l0 = c->len[0], l1 = c->len[1];
    size_t n = l0 > l1 ? l0 : l1;

    if (cap < FART_CODED_HDR_LEN + n || hdr->dst != c->dst[0])
        return 0;
    fart_frame_put_hdr(buf, hdr);
    fart_put16(buf + 10, c->dst[1]);
    fart_put16(buf + 12, c->seqctl[0]);
    fart_put16(buf + 14, c->seqctl[1]);
    fart_put16(buf + 16, c->len[0]);
    fart_put16(buf + 18, c->len[1]);
    fart_put16(buf + 20, c->key[0]);
    fart_put16(buf + 22, c->key[1]);
    uint8_t *p = buf + FART_CODED_HDR_LEN;
    for (size_t i = 0; i < n; i++)
        p[i] = (uint8_t)((i < l0 ? n0[i] : 0u) ^ (i < l1 ? n1[i] : 0u));
    return FART_CODED_HDR_LEN + n;
}

int fart_coded_parse(const uint8_t *mpdu, size_t len, struct fart_coded *c)
{
    if (!mpdu || len < FART_CODED_HDR_LEN)
        return -1;
    c->dst[0] = fart_get16(mpdu + 4);
    c->dst[1] = fart_get16(mpdu + 10);
    c->seqctl[0] = fart_get16(mpdu + 12);
    c->seqctl[1] = fart_get16(mpdu + 14);
    c->len[0] = fart_get16(mpdu + 16);
    c->len[1] = fart_get16(mpdu + 18);
    c->key[0] = fart_get16(mpdu + 20);
    c->key[1] = fart_get16(mpdu + 22);
    size_t n = c->len[0] > c->len[1] ? c->len[0] : c->len[1];
    if (!addr_ok(c->dst[0]) || !addr_ok(c->dst[1]) || c->dst[0] == c->dst[1] ||
        c->len[0] < FART_RELAY_HDR_LEN || c->len[1] < FART_RELAY_HDR_LEN ||
        len != FART_CODED_HDR_LEN + n)
        return -1;
    return 0;
}

int fart_coded_decode(const uint8_t *mpdu, const struct fart_coded *c,
                      unsigned k, const uint8_t *own, size_t own_len,
                      uint8_t *out)
{
    const uint8_t *p = mpdu + FART_CODED_HDR_LEN;
    size_t n = c->len[k & 1u];

    if (k > 1 || !own || own_len != c->len[1u - k])
        return -1;
    for (size_t i = 0; i < n; i++)
        out[i] = (uint8_t)(p[i] ^ (i < own_len ? own[i] : 0u));
    return 0;
}

void fart_relay_pool_init(struct fart_relay_pool *p)
{
    memset(p, 0, sizeof(*p));
}

void fart_relay_pool_free(struct fart_relay_pool *p)
{
    for (unsigned i = 0; i < FART_RELAY_POOL; i++)
        free(p->e[i].data);
    memset(p, 0, sizeof(*p));
}

int fart_relay_pool_put(struct fart_relay_pool *p, uint16_t rid,
                        const uint8_t *msdu, size_t len, fart_sample_t t)
{
    if (len > 0xFFFFu)
        return -1;
    /* an older MSDU with the same id must not be found any more */
    for (unsigned i = 0; i < FART_RELAY_POOL; i++)
        if (p->e[i].used && p->e[i].rid == rid)
            p->e[i].used = false;
    unsigned i = p->next;
    uint8_t *d = realloc(p->e[i].data, len ? len : 1u);
    if (!d)
        return -1;
    memcpy(d, msdu, len);
    p->e[i].data = d;
    p->e[i].used = true;
    p->e[i].rid = rid;
    p->e[i].t = t;
    p->e[i].len = (uint16_t)len;
    p->next = (i + 1u) % FART_RELAY_POOL;
    return 0;
}

const uint8_t *fart_relay_pool_get(const struct fart_relay_pool *p,
                                   uint16_t rid, fart_sample_t now,
                                   fart_sample_t max_age, size_t *len)
{
    for (unsigned i = 0; i < FART_RELAY_POOL; i++) {
        if (!p->e[i].used || p->e[i].rid != rid)
            continue;
        if (now > p->e[i].t && now - p->e[i].t > max_age)
            return NULL;
        *len = p->e[i].len;
        return p->e[i].data;
    }
    return NULL;
}
