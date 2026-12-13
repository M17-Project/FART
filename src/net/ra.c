/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Router advertisement (RFC 4861) for the wired side of a station. See
 * fart/net.h. Only the ICMPv6 message is built here. The kernel adds
 * the IPv6 header and the checksum (raw ICMPv6 socket).
 */
#include <string.h>

#include "fart/net.h"

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 |
           p[3];
}

/* The first `len` bits of src, the rest zero. */
static void copy_prefix(uint8_t *dst, const uint8_t *src, unsigned len)
{
    memset(dst, 0, 16);
    for (unsigned b = 0; b < len && b < 128; b++)
        dst[b / 8] |= src[b / 8] & (uint8_t)(0x80u >> (b % 8));
}

size_t fart_ra_build(const struct fart_ra *ra, uint8_t *out, size_t cap)
{
    size_t n = 16;

    if (ra->nprefix > FART_RA_PREFIX_MAX || ra->nroute > FART_RA_ROUTE_MAX ||
        cap < FART_RA_MAX_LEN)
        return 0;
    memset(out, 0, FART_RA_MAX_LEN);
    out[0] = 134;
    out[4] = ra->hop_limit;
    /* M and O are 0: no DHCPv6. Prf (RFC 4191): 11 low, 00 medium. A
     * router with lifetime 0 must send Prf 00. */
    out[5] = ra->router_lifetime_s && ra->low_preference ? 0x18 : 0x00;
    out[6] = (uint8_t)(ra->router_lifetime_s >> 8);
    out[7] = (uint8_t)ra->router_lifetime_s;
    /* reachable time and retransmission timer: 0, not specified */
    if (ra->has_lladdr) {            /* source link-layer address */
        out[n] = 1;
        out[n + 1] = 1;
        memcpy(out + n + 2, ra->lladdr, 6);
        n += 8;
    }
    if (ra->mtu) {
        out[n] = 5;
        out[n + 1] = 1;
        put32(out + n + 4, ra->mtu);
        n += 8;
    }
    for (unsigned i = 0; i < ra->nprefix; i++) { /* prefix information */
        const struct fart_ra_prefix *p = &ra->prefix[i];

        out[n] = 3;
        out[n + 1] = 4;
        out[n + 2] = p->len;
        out[n + 3] = 0xC0; /* L: on-link, A: SLAAC */
        put32(out + n + 4, p->valid_s);
        put32(out + n + 8, p->preferred_s);
        copy_prefix(out + n + 16, p->prefix, p->len);
        n += 32;
    }
    for (unsigned i = 0; i < ra->nroute; i++) {  /* route information */
        const struct fart_ra_route *r = &ra->route[i];
        unsigned units = r->len == 0 ? 1 : r->len <= 64 ? 2 : 3;
        uint8_t pfx[16];

        out[n] = 24;
        out[n + 1] = (uint8_t)units;
        out[n + 2] = r->len;
        out[n + 3] = r->low_preference && r->lifetime_s ? 0x18 : 0x00;
        put32(out + n + 4, r->lifetime_s);
        copy_prefix(pfx, r->prefix, r->len);
        memcpy(out + n + 8, pfx, 8u * (units - 1u));
        n += 8u * units;
    }
    return n;
}

int fart_ra_parse(const uint8_t *msg, size_t len, struct fart_ra *ra)
{
    size_t n = 16;

    memset(ra, 0, sizeof(*ra));
    if (len < 16 || msg[0] != 134 || msg[1] != 0)
        return -1;
    ra->hop_limit = msg[4];
    ra->low_preference = (msg[5] & 0x18) == 0x18;
    ra->router_lifetime_s = (uint16_t)(msg[6] << 8 | msg[7]);
    while (n < len) {
        size_t ol;

        if (len - n < 2 || msg[n + 1] == 0)
            return -1;
        ol = 8u * msg[n + 1];
        if (ol > len - n)
            return -1;
        switch (msg[n]) {
        case 1:
            if (ol == 8) {
                ra->has_lladdr = true;
                memcpy(ra->lladdr, msg + n + 2, 6);
            }
            break;
        case 5:
            if (ol == 8)
                ra->mtu = get32(msg + n + 4);
            break;
        case 3:
            if (ol == 32 && ra->nprefix < FART_RA_PREFIX_MAX) {
                struct fart_ra_prefix *p = &ra->prefix[ra->nprefix++];

                p->len = msg[n + 2];
                p->valid_s = get32(msg + n + 4);
                p->preferred_s = get32(msg + n + 8);
                memcpy(p->prefix, msg + n + 16, 16);
            }
            break;
        case 24:
            if (ol >= 8 && ra->nroute < FART_RA_ROUTE_MAX) {
                struct fart_ra_route *r = &ra->route[ra->nroute++];

                r->len = msg[n + 2];
                r->low_preference = (msg[n + 3] & 0x18) == 0x18;
                r->lifetime_s = get32(msg + n + 4);
                memcpy(r->prefix, msg + n + 8, ol - 8 > 16 ? 16 : ol - 8);
            }
            break;
        default:
            break;
        }
        n += ol;
    }
    return 0;
}

int fart_icmp6_is_rs(const uint8_t *msg, size_t len)
{
    return len >= 8 && msg[0] == 133 && msg[1] == 0;
}
