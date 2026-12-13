/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Builders of IPv4 and IPv6 datagrams with correct checksums, for the
 * header compression tests. The layouts are the ones Linux sends: ping
 * with 56 bytes of data, TCP with the timestamp option (RFC 7323). */
#ifndef FART_TEST_PKT_UTIL_H
#define FART_TEST_PKT_UTIL_H

#include <arpa/inet.h>
#include <stdint.h>
#include <string.h>

static inline uint32_t pk_sum(uint32_t s, const uint8_t *p, size_t n)
{
    for (; n >= 2; p += 2, n -= 2)
        s += (uint32_t)(p[0] << 8 | p[1]);
    if (n)
        s += (uint32_t)p[0] << 8;
    return s;
}

static inline uint16_t pk_fold(uint32_t s)
{
    while (s >> 16)
        s = (s & 0xffffu) + (s >> 16);
    return (uint16_t)~s;
}

static inline void pk_put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

/* Fields of a test datagram. */
struct pk {
    int      v6;
    uint8_t  src[16], dst[16];  /* IPv4: the first 4 bytes */
    uint8_t  proto;             /* 1, 6, 17, 58 or any */
    uint8_t  ttl;
    uint8_t  tos;               /* IPv4 TOS, IPv6 traffic class */
    uint32_t flow;              /* IPv6 flow label */
    int      df;                /* IPv4 */
    uint16_t id;                /* IPv4 */
    uint16_t frag;              /* IPv4 flags MF and offset (0x3fff) */
    uint16_t sport, dport;      /* UDP, TCP */
    size_t   data;              /* bytes after the L4 header */
    int      tcp_ts;            /* TCP with 12 bytes of options */
};

static inline void pk_ip(struct pk *p, const char *src, const char *dst)
{
    memset(p->src, 0, 16);
    memset(p->dst, 0, 16);
    p->v6 = strchr(src, ':') != NULL;
    inet_pton(p->v6 ? AF_INET6 : AF_INET, src, p->src);
    inet_pton(p->v6 ? AF_INET6 : AF_INET, dst, p->dst);
}

/* Build the datagram into out; returns its length. */
static inline size_t pk_build(const struct pk *p, uint8_t *out)
{
    size_t ih = p->v6 ? 40 : 20, l4h, len;
    uint8_t *l4 = out + ih;
    uint32_t s = 0;

    switch (p->proto) {
    case 17: l4h = 8; break;
    case 6:  l4h = p->tcp_ts ? 32 : 20; break;
    case 1: case 58: l4h = 8; break;
    default: l4h = 0; break;
    }
    len = ih + l4h + p->data;
    memset(out, 0, len);
    for (size_t i = 0; i < p->data; i++)
        out[ih + l4h + i] = (uint8_t)(0x10 + i * 7);
    if (p->v6) {
        out[0] = (uint8_t)(0x60 | p->tos >> 4);
        out[1] = (uint8_t)((p->tos & 0x0f) << 4 | (p->flow >> 16 & 0x0f));
        out[2] = (uint8_t)(p->flow >> 8);
        out[3] = (uint8_t)p->flow;
        pk_put16(out + 4, (uint16_t)(len - 40));
        out[6] = p->proto;
        out[7] = p->ttl;
        memcpy(out + 8, p->src, 16);
        memcpy(out + 24, p->dst, 16);
    } else {
        out[0] = 0x45;
        out[1] = p->tos;
        pk_put16(out + 2, (uint16_t)len);
        pk_put16(out + 4, p->id);
        pk_put16(out + 6, (uint16_t)((p->df ? 0x4000 : 0) | p->frag));
        out[8] = p->ttl;
        out[9] = p->proto;
        memcpy(out + 12, p->src, 4);
        memcpy(out + 16, p->dst, 4);
        pk_put16(out + 10, pk_fold(pk_sum(0, out, 20)));
    }
    switch (p->proto) {
    case 17:
        pk_put16(l4, p->sport);
        pk_put16(l4 + 2, p->dport);
        pk_put16(l4 + 4, (uint16_t)(l4h + p->data));
        break;
    case 6:
        pk_put16(l4, p->sport);
        pk_put16(l4 + 2, p->dport);
        l4[4] = 0x12; l4[5] = 0x34; l4[6] = 0x56; l4[7] = 0x78; /* seq */
        l4[8] = 0x9a; l4[11] = 0x01;                            /* ack */
        l4[12] = (uint8_t)((l4h / 4) << 4);
        l4[13] = 0x10;                                           /* ACK */
        pk_put16(l4 + 14, 501);
        if (p->tcp_ts) {
            l4[20] = 1; l4[21] = 1; l4[22] = 8; l4[23] = 10;     /* NOP NOP TS */
            l4[24] = 0x00; l4[25] = 0x11; l4[26] = 0x22; l4[27] = 0x33;
            l4[28] = 0x00; l4[29] = 0x44; l4[30] = 0x55; l4[31] = 0x66;
        }
        break;
    case 1:
    case 58:
        l4[0] = p->proto == 1 ? 8 : 128; /* echo request */
        pk_put16(l4 + 4, 0x1d2c);        /* identifier */
        pk_put16(l4 + 6, 1);             /* sequence */
        break;
    default:
        break;
    }
    if (p->proto == 17 || p->proto == 6 || p->proto == 58 || p->proto == 1) {
        size_t l = l4h + p->data;
        size_t ck = p->proto == 17 ? 6 : p->proto == 6 ? 16 : 2;

        if (p->proto != 1) {
            if (p->v6) {
                uint8_t ph[8] = { 0, 0, (uint8_t)(l >> 8), (uint8_t)l,
                                  0, 0, 0, p->proto };
                s = pk_sum(pk_sum(s, out + 8, 32), ph, 8);
            } else {
                uint8_t ph[4] = { 0, p->proto, (uint8_t)(l >> 8), (uint8_t)l };
                s = pk_sum(pk_sum(s, out + 12, 8), ph, 4);
            }
        }
        s = pk_sum(s, l4, l);
        pk_put16(l4 + ck, pk_fold(s));
        if (p->proto == 17 && l4[6] == 0 && l4[7] == 0)
            l4[6] = l4[7] = 0xff;
    }
    return len;
}

#endif /* FART_TEST_PKT_UTIL_H */
