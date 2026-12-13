/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * FART-HC, see fart/iphc.h. Written for FART from RFC 6282 (IPHC and the
 * UDP next header compression) and RFC 4944 (the short address in the
 * interface identifier). No code is taken from another implementation.
 *
 * The decompressor reads data from the air. Every read goes through
 * struct rd, which never passes the end of the input, and every write
 * checks the room in the output first.
 */
#include <string.h>

#include "fart/iphc.h"
#include "fart/net.h"

#define IP4_HDR 20u
#define IP6_HDR 40u
#define UDP_HDR 8u

#define PROTO_ICMP   1u
#define PROTO_TCP    6u
#define PROTO_UDP    17u
#define PROTO_ICMPV6 58u

/* ------------------------------------------------------------ helpers */

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 |
           p[3];
}
static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}
static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* One's complement sum, not folded, not inverted. */
static uint32_t csum_add(uint32_t sum, const uint8_t *p, size_t n)
{
    for (; n >= 2; p += 2, n -= 2)
        sum += (uint32_t)(p[0] << 8 | p[1]);
    if (n)
        sum += (uint32_t)p[0] << 8;
    return sum;
}

static uint16_t csum_fold(uint32_t sum)
{
    while (sum >> 16)
        sum = (sum & 0xffffu) + (sum >> 16);
    return (uint16_t)sum;
}

/* Output with a bound. */
struct wr {
    uint8_t *p;
    size_t n, cap;
    bool err;
};

static void w_bytes(struct wr *w, const uint8_t *s, size_t n)
{
    if (w->err || n > w->cap - w->n) {
        w->err = true;
        return;
    }
    memcpy(w->p + w->n, s, n);
    w->n += n;
}

static void w_u8(struct wr *w, uint8_t v) { w_bytes(w, &v, 1); }

/* Input with a bound. */
struct rd {
    const uint8_t *p;
    size_t n, len;
    bool err;
};

static const uint8_t *r_take(struct rd *r, size_t n)
{
    const uint8_t *q;

    if (r->err || n > r->len - r->n) {
        r->err = true;
        return NULL;
    }
    q = r->p + r->n;
    r->n += n;
    return q;
}

static int r_bytes(struct rd *r, uint8_t *d, size_t n)
{
    const uint8_t *q = r_take(r, n);

    if (!q)
        return -1;
    memcpy(d, q, n);
    return 0;
}

static int r_u8(struct rd *r, uint8_t *v) { return r_bytes(r, v, 1); }

/* Hop limit / TTL: 00 inline, 01 = 1, 10 = 64, 11 = 255. */
static unsigned hlim_code(uint8_t h)
{
    return h == 1 ? 1u : h == 64 ? 2u : h == 255 ? 3u : 0u;
}
static const uint8_t hlim_val[4] = { 0, 1, 64, 255 };

/* ------------------------------------------------- UDP (RFC 6282 4.3.3) */

/* The UDP header as NHC: 11110 C P1 P0, ports, checksum. The checksum is
 * always inline (C = 0). */
static void nhc_udp_put(struct wr *w, const uint8_t *udp)
{
    uint16_t sp = get16(udp), dp = get16(udp + 2);

    if ((sp & 0xfff0u) == 0xf0b0u && (dp & 0xfff0u) == 0xf0b0u) {
        w_u8(w, 0xf3);
        w_u8(w, (uint8_t)((sp & 0x0f) << 4 | (dp & 0x0f)));
    } else if ((dp & 0xff00u) == 0xf000u) {
        w_u8(w, 0xf1);
        w_bytes(w, udp, 2);
        w_u8(w, (uint8_t)dp);
    } else if ((sp & 0xff00u) == 0xf000u) {
        w_u8(w, 0xf2);
        w_u8(w, (uint8_t)sp);
        w_bytes(w, udp + 2, 2);
    } else {
        w_u8(w, 0xf0);
        w_bytes(w, udp, 4);
    }
    w_bytes(w, udp + 6, 2);
}

/* Read the NHC UDP header into udp[8] (length still 0). */
static int nhc_udp_get(struct rd *r, uint8_t udp[8])
{
    uint8_t d, b[4];

    if (r_u8(r, &d) < 0)
        return FART_HC_E_MALFORMED;
    if ((d & 0xf8u) != 0xf0u)
        return FART_HC_E_UNSUPPORTED; /* another NHC (extension headers) */
    if (d & 0x04u)
        return FART_HC_E_UNSUPPORTED; /* checksum left out: never sent */
    switch (d & 3u) {
    case 0:
        if (r_bytes(r, udp, 4) < 0)
            return FART_HC_E_MALFORMED;
        break;
    case 1:
        if (r_bytes(r, b, 3) < 0)
            return FART_HC_E_MALFORMED;
        udp[0] = b[0];
        udp[1] = b[1];
        udp[2] = 0xf0;
        udp[3] = b[2];
        break;
    case 2:
        if (r_bytes(r, b, 3) < 0)
            return FART_HC_E_MALFORMED;
        udp[0] = 0xf0;
        udp[1] = b[0];
        udp[2] = b[1];
        udp[3] = b[2];
        break;
    default:
        if (r_u8(r, b) < 0)
            return FART_HC_E_MALFORMED;
        udp[0] = 0xf0;
        udp[1] = (uint8_t)(0xb0 | b[0] >> 4);
        udp[2] = 0xf0;
        udp[3] = (uint8_t)(0xb0 | (b[0] & 0x0f));
        break;
    }
    udp[4] = udp[5] = 0;
    if (r_bytes(r, udp + 6, 2) < 0)
        return FART_HC_E_MALFORMED;
    return 0;
}

/* ------------------------------------------------------------ IPv4-HC */

static size_t compress4(const struct fart_hc_ctx *c, fart_addr_t dst_node,
                        uint32_t dst_ipv4, const uint8_t *pkt, size_t len,
                        uint8_t *out, size_t cap)
{
    struct wr w = { out, 2, cap, cap < 2 };
    uint8_t b0 = 0, b1 = 0, tos, ttl, proto;
    uint32_t src, dst;
    bool df, udp;
    unsigned tc;

    if (len < IP4_HDR || pkt[0] != 0x45 || get16(pkt + 2) != len ||
        (get16(pkt + 6) & 0xbfffu) != 0 || /* reserved bit, MF, offset */
        csum_fold(csum_add(0, pkt, IP4_HDR)) != 0xffffu)
        return 0;
    tos = pkt[1];
    df = (pkt[6] & 0x40u) != 0;
    ttl = pkt[8];
    proto = pkt[9];
    src = get32(pkt + 12);
    dst = get32(pkt + 16);
    udp = proto == PROTO_UDP && len >= IP4_HDR + UDP_HDR &&
          get16(pkt + IP4_HDR + 4) == len - IP4_HDR;

    if (tos)
        b0 |= 0x80;
    if (!df)
        b0 |= 0x40; /* the ID of a datagram that may be fragmented stays */
    else
        b0 |= 0x20;
    tc = hlim_code(ttl);
    b0 |= (uint8_t)(tc << 3);
    if (udp)
        b0 |= 0x04;
    /* source */
    if (c->ipv4 && src == c->ipv4 && c->ipv4_elide)
        b0 |= 3;
    else if (c->ipv4 && c->ipv4_prefix >= 24 && (src >> 8) == (c->ipv4 >> 8))
        b0 |= 1;
    /* destination */
    if (dst_node != FART_ADDR_BROADCAST && dst_ipv4 && dst == dst_ipv4)
        b1 |= 2u << 6;
    else if (dst == 0xffffffffu)
        b1 |= 3u << 6;
    else if (c->ipv4 && c->ipv4_prefix >= 24 && (dst >> 8) == (c->ipv4 >> 8))
        b1 |= 1u << 6;

    if (tos)
        w_u8(&w, tos);
    if (!df)
        w_bytes(&w, pkt + 4, 2);
    if (!tc)
        w_u8(&w, ttl);
    if (!udp)
        w_u8(&w, proto);
    switch (b0 & 3u) {
    case 0: w_bytes(&w, pkt + 12, 4); break;
    case 1: w_u8(&w, pkt[15]); break;
    default: break;
    }
    switch (b1 >> 6) {
    case 0: w_bytes(&w, pkt + 16, 4); break;
    case 1: w_u8(&w, pkt[19]); break;
    default: break;
    }
    if (udp) {
        nhc_udp_put(&w, pkt + IP4_HDR);
        w_bytes(&w, pkt + IP4_HDR + UDP_HDR, len - IP4_HDR - UDP_HDR);
    } else {
        w_bytes(&w, pkt + IP4_HDR, len - IP4_HDR);
    }
    if (w.err)
        return 0;
    out[0] = b0;
    out[1] = b1;
    return w.n;
}

static long decompress4(const struct fart_hc_ctx *c, uint32_t src_ipv4,
                        uint16_t *id, const uint8_t *in, size_t len,
                        uint8_t *out, size_t cap)
{
    struct rd r = { in, 0, len, false };
    uint8_t b0, b1, h[IP4_HDR], udp[UDP_HDR], v;
    size_t hdr, rest, total;
    int e;

    if (r_u8(&r, &b0) < 0 || r_u8(&r, &b1) < 0)
        return FART_HC_E_MALFORMED;
    if ((b1 & 0x3fu) || (b0 & 3u) == 2u || (!(b0 & 0x40u) && !(b0 & 0x20u)))
        return FART_HC_E_MALFORMED; /* spare bits, SRC 10, ID left out
                                       without DF */
    memset(h, 0, sizeof(h));
    h[0] = 0x45;
    if ((b0 & 0x80u) && r_u8(&r, &h[1]) < 0)
        return FART_HC_E_MALFORMED;
    if (b0 & 0x40u) {
        if (r_bytes(&r, h + 4, 2) < 0)
            return FART_HC_E_MALFORMED;
    } else {
        put16(h + 4, *id);
        (*id)++;
    }
    if (b0 & 0x20u)
        h[6] = 0x40;
    if (((b0 >> 3) & 3u) == 0) {
        if (r_u8(&r, &h[8]) < 0)
            return FART_HC_E_MALFORMED;
    } else {
        h[8] = hlim_val[(b0 >> 3) & 3u];
    }
    if (b0 & 0x04u)
        h[9] = PROTO_UDP;
    else if (r_u8(&r, &h[9]) < 0)
        return FART_HC_E_MALFORMED;
    /* source */
    switch (b0 & 3u) {
    case 0:
        if (r_bytes(&r, h + 12, 4) < 0)
            return FART_HC_E_MALFORMED;
        break;
    case 1:
        if (r_u8(&r, &v) < 0)
            return FART_HC_E_MALFORMED;
        if (!c->ipv4)
            return FART_HC_E_NOADDR;
        put32(h + 12, (c->ipv4 & 0xffffff00u) | v);
        break;
    default:
        if (!src_ipv4)
            return FART_HC_E_NOADDR;
        put32(h + 12, src_ipv4);
        break;
    }
    /* destination */
    switch (b1 >> 6) {
    case 0:
        if (r_bytes(&r, h + 16, 4) < 0)
            return FART_HC_E_MALFORMED;
        break;
    case 1:
        if (r_u8(&r, &v) < 0)
            return FART_HC_E_MALFORMED;
        if (!c->ipv4)
            return FART_HC_E_NOADDR;
        put32(h + 16, (c->ipv4 & 0xffffff00u) | v);
        break;
    case 2:
        if (!c->ipv4)
            return FART_HC_E_NOADDR;
        put32(h + 16, c->ipv4);
        break;
    default:
        put32(h + 16, 0xffffffffu);
        break;
    }
    hdr = IP4_HDR;
    if (b0 & 0x04u) {
        if ((e = nhc_udp_get(&r, udp)) < 0)
            return e;
        hdr += UDP_HDR;
    }
    rest = len - r.n;
    total = hdr + rest;
    if (total > 0xffffu)
        return FART_HC_E_MALFORMED;
    if (total > cap)
        return FART_HC_E_SPACE;
    put16(h + 2, (uint16_t)total);
    put16(h + 10, (uint16_t)~csum_fold(csum_add(0, h, IP4_HDR)));
    memcpy(out, h, IP4_HDR);
    if (b0 & 0x04u) {
        put16(udp + 4, (uint16_t)(total - IP4_HDR));
        memcpy(out + IP4_HDR, udp, UDP_HDR);
    }
    memcpy(out + hdr, in + r.n, rest);
    return (long)total;
}

/* ------------------------------------------------------------ IPv6-HC */

static const uint8_t ll_prefix[8] = { 0xfe, 0x80, 0, 0, 0, 0, 0, 0 };
static const uint8_t short_iid[6] = { 0, 0, 0, 0xff, 0xfe, 0 };

static bool is_zero(const uint8_t *p, size_t n)
{
    while (n--)
        if (*p++)
            return false;
    return true;
}

/* The contexts of the unique local prefix of a callsign. */
#define CID_ULA_SELF 1u /* PREFIX::1, the station        */
#define CID_ULA_LAN  2u /* PREFIX:1::/64, its first LAN  */
static const uint8_t ula_self[10] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };
static const uint8_t ula_lan[2] = { 0, 1 };

/* Address mode of a unicast address (RFC 6282 SAM / DAM with M = 0):
 * returns the mode bits | (context ? 4 : 0), or -1 for 128 bits inline
 * with SAC/DAC = 0. node: the link-layer address that gives the address
 * completely, or FART_ADDR_NONE. ula: the /48 of the callsign of the
 * station on this side of the hop, or NULL. *cid: the context. */
static int addr_mode(const struct fart_hc_ctx *c, const uint8_t a[16],
                     fart_addr_t node, const uint8_t *ula, unsigned *cid)
{
    int ctx;

    *cid = 0;
    if (ula && !memcmp(a, ula, 6)) {
        if (!memcmp(a + 6, ula_self, 10)) {
            *cid = CID_ULA_SELF;
            return 4 | 3;    /* 0 bits */
        }
        if (!memcmp(a + 6, ula_lan, 2)) {
            *cid = CID_ULA_LAN;
            return 4 | 1;    /* 64 bits */
        }
    }
    if (!memcmp(a, ll_prefix, 8))
        ctx = 0;
    else if (c->has_prefix6 && !memcmp(a, c->prefix6, 8))
        ctx = 4;
    else
        return -1;
    if (!memcmp(a + 8, short_iid, 6)) {
        if (node != FART_ADDR_NONE && node != FART_ADDR_BROADCAST &&
            get16(a + 14) == node)
            return ctx | 3;  /* 0 bits */
        return ctx | 2;      /* 16 bits */
    }
    return ctx | 1;          /* 64 bits */
}

static void addr_put(struct wr *w, const uint8_t a[16], int mode)
{
    switch (mode & 3) {
    case 0: w_bytes(w, a, 16); break;
    case 1: w_bytes(w, a + 8, 8); break;
    case 2: w_bytes(w, a + 14, 2); break;
    default: break;
    }
}

static size_t compress6(const struct fart_hc_ctx *c, fart_addr_t dst_node,
                        const uint8_t *pkt, size_t len, uint8_t *out,
                        size_t cap)
{
    struct wr w = { out, 2, cap, cap < 2 };
    const uint8_t *src = pkt + 8, *dst = pkt + 24;
    uint8_t b0 = 0x60, b1 = 0, tc, nh, hl;
    uint32_t fl;
    unsigned tf, hc, sci = 0, dci = 0;
    int sm, dm = 0;
    bool udp, mc;
    /* the contexts of the callsigns, on a hop to one station that takes
     * them */
    bool ula_ok = c->has_peer_ula && dst_node != FART_ADDR_BROADCAST &&
                  dst_node != FART_ADDR_NONE;

    if (len < IP6_HDR || (pkt[0] >> 4) != 6 || get16(pkt + 4) != len - IP6_HDR)
        return 0;
    tc = (uint8_t)((pkt[0] & 0x0f) << 4 | pkt[1] >> 4);
    fl = (uint32_t)(pkt[1] & 0x0f) << 16 | (uint32_t)pkt[2] << 8 | pkt[3];
    nh = pkt[6];
    hl = pkt[7];
    udp = nh == PROTO_UDP && len >= IP6_HDR + UDP_HDR &&
          get16(pkt + IP6_HDR + 4) == len - IP6_HDR;

    /* traffic class (ECN, DSCP) and flow label */
    if (!tc && !fl)
        tf = 3;
    else if (!fl)
        tf = 2;
    else if (!(tc >> 2))
        tf = 1;
    else
        tf = 0;
    b0 |= (uint8_t)(tf << 3);
    if (udp)
        b0 |= 0x04;
    hc = hlim_code(hl);
    b0 |= (uint8_t)hc;

    /* source: the own node address gives the address completely */
    if (is_zero(src, 16)) {
        sm = 4; /* SAC = 1, SAM = 00: the unspecified address */
    } else {
        sm = addr_mode(c, src, c->node,
                       ula_ok && c->has_ula ? c->ula : NULL, &sci);
        if (sm < 0)
            sm = 0;
    }
    b1 |= (uint8_t)(((sm & 4) ? 0x40 : 0) | (sm & 3) << 4);
    /* destination */
    mc = dst[0] == 0xff;
    if (mc) {
        b1 |= 0x08;
        if (dst[1] == 0x02 && is_zero(dst + 2, 13))
            dm = 3;
        else if (is_zero(dst + 2, 11))
            dm = 2;
        else if (is_zero(dst + 2, 9))
            dm = 1;
        else
            dm = 0;
        b1 |= (uint8_t)dm;
    } else {
        dm = addr_mode(c, dst, dst_node, ula_ok ? c->peer_ula : NULL, &dci);
        if (dm < 0)
            dm = 0;
        b1 |= (uint8_t)(((dm & 4) ? 0x04 : 0) | (dm & 3));
    }
    if (sci || dci) {
        /* context identifier extension: one byte after the base bytes */
        b1 |= 0x80;
        w.n = 3;
        if (cap < 3)
            w.err = true;
    }

    switch (tf) {
    case 0:
        w_u8(&w, (uint8_t)((tc & 3u) << 6 | tc >> 2));
        w_u8(&w, (uint8_t)(fl >> 16));
        w_u8(&w, (uint8_t)(fl >> 8));
        w_u8(&w, (uint8_t)fl);
        break;
    case 1:
        w_u8(&w, (uint8_t)((tc & 3u) << 6 | fl >> 16));
        w_u8(&w, (uint8_t)(fl >> 8));
        w_u8(&w, (uint8_t)fl);
        break;
    case 2:
        w_u8(&w, (uint8_t)((tc & 3u) << 6 | tc >> 2));
        break;
    default:
        break;
    }
    if (!udp)
        w_u8(&w, nh);
    if (!hc)
        w_u8(&w, hl);
    if (sm != 4)
        addr_put(&w, src, sm);
    if (mc) {
        switch (dm) {
        case 0: w_bytes(&w, dst, 16); break;
        case 1: w_u8(&w, dst[1]); w_bytes(&w, dst + 11, 5); break;
        case 2: w_u8(&w, dst[1]); w_bytes(&w, dst + 13, 3); break;
        default: w_u8(&w, dst[15]); break;
        }
    } else {
        addr_put(&w, dst, dm);
    }
    if (udp) {
        nhc_udp_put(&w, pkt + IP6_HDR);
        w_bytes(&w, pkt + IP6_HDR + UDP_HDR, len - IP6_HDR - UDP_HDR);
    } else {
        w_bytes(&w, pkt + IP6_HDR, len - IP6_HDR);
    }
    if (w.err)
        return 0;
    out[0] = b0;
    out[1] = b1;
    if (sci || dci)
        out[2] = (uint8_t)(sci << 4 | dci);
    return w.n;
}

/* Unicast address of mode bits m (SAM / DAM), context flag ctx and
 * context cid. ula: the /48 of the callsign of the station on this side
 * of the hop, or NULL when it is not known. */
static int addr_get(const struct fart_hc_ctx *c, struct rd *r, unsigned m,
                    bool ctx, unsigned cid, fart_addr_t node,
                    const uint8_t *ula, uint8_t a[16])
{
    if (ctx && m == 0) {
        memset(a, 0, 16); /* SAC = 1, SAM = 00: :: (DAC: rejected before) */
        return 0;
    }
    if (m == 0)
        return r_bytes(r, a, 16) < 0 ? FART_HC_E_MALFORMED : 0;
    if (ctx && cid) {
        if ((cid == CID_ULA_SELF && m != 3) || (cid == CID_ULA_LAN && m != 1) ||
            cid > CID_ULA_LAN)
            return FART_HC_E_UNSUPPORTED;
        if (!ula)
            return FART_HC_E_NOADDR;
        memcpy(a, ula, 6);
        if (cid == CID_ULA_SELF) {
            memcpy(a + 6, ula_self, 10);
            return 0;
        }
        memcpy(a + 6, ula_lan, 2);
        return r_bytes(r, a + 8, 8) < 0 ? FART_HC_E_MALFORMED : 0;
    }
    if (ctx) {
        if (!c->has_prefix6)
            return FART_HC_E_NOADDR;
        memcpy(a, c->prefix6, 8);
    } else {
        memcpy(a, ll_prefix, 8);
    }
    if (m == 1)
        return r_bytes(r, a + 8, 8) < 0 ? FART_HC_E_MALFORMED : 0;
    memcpy(a + 8, short_iid, 6);
    if (m == 2)
        return r_bytes(r, a + 14, 2) < 0 ? FART_HC_E_MALFORMED : 0;
    if (node == FART_ADDR_NONE || node == FART_ADDR_BROADCAST)
        return FART_HC_E_NOADDR;
    put16(a + 14, node);
    return 0;
}

static long decompress6(const struct fart_hc_ctx *c, fart_addr_t src_node,
                        const uint8_t *in, size_t len, uint8_t *out,
                        size_t cap)
{
    struct rd r = { in, 0, len, false };
    uint8_t b0, b1, h[IP6_HDR], udp[UDP_HDR], t[4];
    unsigned tf, sam, dam, sci = 0, dci = 0;
    bool sac, m, dac;
    size_t hdr, rest, total;
    uint8_t tc = 0;
    uint32_t fl = 0;
    int e;

    if (r_u8(&r, &b0) < 0 || r_u8(&r, &b1) < 0)
        return FART_HC_E_MALFORMED;
    if ((b0 & 0xe0u) != 0x60u)
        return FART_HC_E_MALFORMED; /* not the IPHC dispatch */
    if (b1 & 0x80u) {
        uint8_t cid;

        if (r_u8(&r, &cid) < 0)
            return FART_HC_E_MALFORMED;
        sci = cid >> 4;
        dci = cid & 15u;
    }
    tf = (b0 >> 3) & 3u;
    sac = (b1 & 0x40u) != 0;
    sam = (b1 >> 4) & 3u;
    m = (b1 & 0x08u) != 0;
    dac = (b1 & 0x04u) != 0;
    dam = b1 & 3u;
    if ((sci && !sac) || (dci && !dac))
        return FART_HC_E_UNSUPPORTED; /* a context without its flag */
    if (m && dac)
        return dam ? FART_HC_E_MALFORMED : FART_HC_E_UNSUPPORTED;
    if (!m && dac && dam == 0)
        return FART_HC_E_MALFORMED; /* reserved */

    memset(h, 0, sizeof(h));
    switch (tf) {
    case 0:
        if (r_bytes(&r, t, 4) < 0)
            return FART_HC_E_MALFORMED;
        tc = (uint8_t)((t[0] & 0x3fu) << 2 | t[0] >> 6);
        fl = (uint32_t)(t[1] & 0x0f) << 16 | (uint32_t)t[2] << 8 | t[3];
        break;
    case 1:
        if (r_bytes(&r, t, 3) < 0)
            return FART_HC_E_MALFORMED;
        tc = (uint8_t)(t[0] >> 6);
        fl = (uint32_t)(t[0] & 0x0f) << 16 | (uint32_t)t[1] << 8 | t[2];
        break;
    case 2:
        if (r_u8(&r, t) < 0)
            return FART_HC_E_MALFORMED;
        tc = (uint8_t)((t[0] & 0x3fu) << 2 | t[0] >> 6);
        break;
    default:
        break;
    }
    h[0] = (uint8_t)(0x60 | tc >> 4);
    h[1] = (uint8_t)((tc & 0x0f) << 4 | fl >> 16);
    h[2] = (uint8_t)(fl >> 8);
    h[3] = (uint8_t)fl;
    if (b0 & 0x04u)
        h[6] = PROTO_UDP;
    else if (r_u8(&r, &h[6]) < 0)
        return FART_HC_E_MALFORMED;
    if ((b0 & 3u) == 0) {
        if (r_u8(&r, &h[7]) < 0)
            return FART_HC_E_MALFORMED;
    } else {
        h[7] = hlim_val[b0 & 3u];
    }
    if ((e = addr_get(c, &r, sam, sac, sci, src_node,
                      c->has_peer_ula ? c->peer_ula : NULL, h + 8)) < 0)
        return e;
    if (m) {
        uint8_t *d = h + 24;

        d[0] = 0xff;
        switch (dam) {
        case 0:
            if (r_bytes(&r, d, 16) < 0)
                return FART_HC_E_MALFORMED;
            break;
        case 1:
            if (r_u8(&r, d + 1) < 0 || r_bytes(&r, d + 11, 5) < 0)
                return FART_HC_E_MALFORMED;
            break;
        case 2:
            if (r_u8(&r, d + 1) < 0 || r_bytes(&r, d + 13, 3) < 0)
                return FART_HC_E_MALFORMED;
            break;
        default:
            d[1] = 0x02;
            if (r_u8(&r, d + 15) < 0)
                return FART_HC_E_MALFORMED;
            break;
        }
    } else if ((e = addr_get(c, &r, dam, dac, dci, c->node,
                             c->has_ula ? c->ula : NULL, h + 24)) < 0) {
        return e;
    }
    hdr = IP6_HDR;
    if (b0 & 0x04u) {
        if ((e = nhc_udp_get(&r, udp)) < 0)
            return e;
        hdr += UDP_HDR;
    }
    rest = len - r.n;
    total = hdr + rest;
    if (total - IP6_HDR > 0xffffu)
        return FART_HC_E_MALFORMED;
    if (total > cap)
        return FART_HC_E_SPACE;
    put16(h + 4, (uint16_t)(total - IP6_HDR));
    memcpy(out, h, IP6_HDR);
    if (b0 & 0x04u) {
        put16(udp + 4, (uint16_t)(total - IP6_HDR));
        memcpy(out + IP6_HDR, udp, UDP_HDR);
    }
    memcpy(out + hdr, in + r.n, rest);
    return (long)total;
}

/* ---------------------------------------------------------------- API */

size_t fart_hc_compress(const struct fart_hc_ctx *c, fart_addr_t dst_node,
                        uint32_t dst_ipv4, const uint8_t *pkt, size_t len,
                        uint8_t *out, size_t cap, uint8_t *pt)
{
    size_t n = 0;

    if (len < 1)
        return 0;
    switch (pkt[0] >> 4) {
    case 4:
        n = compress4(c, dst_node, dst_ipv4, pkt, len, out, cap);
        *pt = FART_PT_IPV4_HC;
        break;
    case 6:
        n = compress6(c, dst_node, pkt, len, out, cap);
        *pt = FART_PT_IPV6_HC;
        break;
    default:
        break;
    }
    return n;
}

long fart_hc_decompress(const struct fart_hc_ctx *c, uint8_t pt,
                        fart_addr_t src_node, uint32_t src_ipv4, uint16_t *id,
                        const uint8_t *in, size_t len, uint8_t *out,
                        size_t cap)
{
    if (pt == FART_PT_IPV4_HC)
        return decompress4(c, src_ipv4, id, in, len, out, cap);
    if (pt == FART_PT_IPV6_HC)
        return decompress6(c, src_node, in, len, out, cap);
    return FART_HC_E_UNSUPPORTED;
}

int fart_ip_l4_check(const uint8_t *pkt, size_t len)
{
    const uint8_t *l4;
    size_t l4len;
    uint32_t sum = 0;
    uint8_t proto;
    uint8_t ph[4];

    if (len < 1)
        return -1;
    if (pkt[0] >> 4 == 4) {
        size_t ihl = (size_t)(pkt[0] & 0x0f) * 4u;

        if (ihl < IP4_HDR || len < ihl || get16(pkt + 2) > len ||
            get16(pkt + 2) < ihl || (get16(pkt + 6) & 0x3fffu))
            return -1;
        proto = pkt[9];
        l4 = pkt + ihl;
        l4len = get16(pkt + 2) - ihl;
        if (proto == PROTO_ICMP) {
            if (l4len < 4)
                return -1;
            return csum_fold(csum_add(0, l4, l4len)) == 0xffffu;
        }
        if (proto == PROTO_UDP) {
            if (l4len < UDP_HDR || get16(l4 + 6) == 0)
                return -1;
        } else if (proto != PROTO_TCP || l4len < 20) {
            return -1;
        }
        sum = csum_add(sum, pkt + 12, 8);
    } else if (pkt[0] >> 4 == 6) {
        if (len < IP6_HDR || (size_t)get16(pkt + 4) + IP6_HDR > len)
            return -1;
        proto = pkt[6];
        l4 = pkt + IP6_HDR;
        l4len = get16(pkt + 4);
        if ((proto == PROTO_UDP && l4len < UDP_HDR) ||
            (proto == PROTO_TCP && l4len < 20) ||
            (proto == PROTO_ICMPV6 && l4len < 4) ||
            (proto != PROTO_UDP && proto != PROTO_TCP &&
             proto != PROTO_ICMPV6))
            return -1;
        sum = csum_add(sum, pkt + 8, 32);
    } else {
        return -1;
    }
    ph[0] = (uint8_t)(l4len >> 8);
    ph[1] = (uint8_t)l4len;
    ph[2] = 0;
    ph[3] = proto;
    if (pkt[0] >> 4 == 6) {
        uint8_t l32[4] = { 0, 0, ph[0], ph[1] };
        sum = csum_add(sum, l32, 4);
        sum += proto;
    } else {
        sum = csum_add(sum, ph + 2, 2);
        sum = csum_add(sum, ph, 2);
    }
    sum = csum_add(sum, l4, l4len);
    return csum_fold(sum) == 0xffffu;
}
