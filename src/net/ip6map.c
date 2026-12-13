/* SPDX-License-Identifier: GPL-3.0-or-later */
/* IPv6 destination -> node address. See fart/net.h. */
#include <string.h>

#include "fart/net.h"

#define IP6_HDR_LEN 40u

int fart_ipv6_dst(const uint8_t *pkt, size_t len, uint8_t dst[16])
{
    if (len < IP6_HDR_LEN || (pkt[0] >> 4) != 6)
        return -1;
    memcpy(dst, pkt + 24, 16);
    return 0;
}

void fart_ip6_from_node(const uint8_t prefix[8], fart_addr_t node,
                        uint8_t out[16])
{
    memcpy(out, prefix, 8);
    out[8] = 0x00;
    out[9] = 0x00;
    out[10] = 0x00;
    out[11] = 0xff;
    out[12] = 0xfe;
    out[13] = 0x00;
    out[14] = (uint8_t)(node >> 8);
    out[15] = (uint8_t)node;
}

fart_addr_t fart_ip6_iid_node(const uint8_t a[16])
{
    static const uint8_t iid[6] = { 0x00, 0x00, 0x00, 0xff, 0xfe, 0x00 };
    fart_addr_t n;

    if (memcmp(a + 8, iid, sizeof(iid)) != 0)
        return FART_ADDR_NONE;
    n = (fart_addr_t)(a[14] << 8 | a[15]);
    return n == FART_ADDR_BROADCAST ? FART_ADDR_NONE : n;
}

int fart_ip6_is_linklocal(const uint8_t a[16])
{
    static const uint8_t ll[8] = { 0xfe, 0x80, 0, 0, 0, 0, 0, 0 };
    return memcmp(a, ll, 8) == 0;
}

int fart_ip6_is_nd(const uint8_t *pkt, size_t len)
{
    size_t off = IP6_HDR_LEN;
    uint8_t nh;

    if (len < IP6_HDR_LEN || (pkt[0] >> 4) != 6)
        return 0;
    nh = pkt[6];
    if (nh == 0) { /* hop-by-hop options: next header, length in 8 B - 1 */
        if (len < off + 8)
            return 0;
        nh = pkt[off];
        off += 8u * (pkt[off + 1] + 1u);
    }
    if (nh != 58 || len < off + 1)
        return 0;
    switch (pkt[off]) {
    case 130: case 131: case 132: /* MLDv1 query, report, done */
    case 133: case 134:           /* router solicitation, advertisement */
    case 135: case 136:           /* neighbour solicitation, advertisement */
    case 137:                     /* redirect */
    case 143:                     /* MLDv2 report */
        return 1;
    default:
        return 0;
    }
}

void fart_ip6map_init(struct fart_ip6map *m)
{
    memset(m, 0, sizeof(*m));
}

/* The first `len` bits of a and b are equal. */
static int prefix_eq(const uint8_t *a, const uint8_t *b, unsigned len)
{
    unsigned full = len / 8u, rest = len % 8u;

    if (memcmp(a, b, full) != 0)
        return 0;
    if (rest) {
        uint8_t mask = (uint8_t)(0xffu << (8u - rest));
        if ((a[full] ^ b[full]) & mask)
            return 0;
    }
    return 1;
}

int fart_ip6map_set_route(struct fart_ip6map *m, const uint8_t prefix[16],
                          uint8_t len, fart_addr_t addr, int is_static,
                          int is_route)
{
    if (len > 128)
        return -1;
    for (size_t i = 0; i < m->n; i++) {
        if (m->e[i].len != len || !prefix_eq(m->e[i].prefix, prefix, len))
            continue;
        if (m->e[i].is_static && !is_static)
            return 0;
        m->e[i].addr = addr;
        m->e[i].is_static = (uint8_t)(is_static != 0);
        m->e[i].is_route = (uint8_t)(!is_static && is_route);
        return 0;
    }
    if (m->n >= FART_IP6MAP_MAX)
        return -1;
    memcpy(m->e[m->n].prefix, prefix, 16);
    m->e[m->n].len = len;
    m->e[m->n].addr = addr;
    m->e[m->n].is_static = (uint8_t)(is_static != 0);
    m->e[m->n].is_route = (uint8_t)(!is_static && is_route);
    m->n++;
    return 0;
}

int fart_ip6map_set(struct fart_ip6map *m, const uint8_t prefix[16],
                    uint8_t len, fart_addr_t addr, int is_static)
{
    return fart_ip6map_set_route(m, prefix, len, addr, is_static, 0);
}

int fart_ip6map_del_prefix(struct fart_ip6map *m, const uint8_t prefix[16],
                           uint8_t len)
{
    for (size_t i = 0; i < m->n; i++) {
        if (m->e[i].len != len || m->e[i].is_static ||
            !prefix_eq(m->e[i].prefix, prefix, len))
            continue;
        m->e[i] = m->e[--m->n];
        return 1;
    }
    return 0;
}

size_t fart_ip6map_del_addr(struct fart_ip6map *m, fart_addr_t addr)
{
    size_t removed = 0, w = 0;

    for (size_t i = 0; i < m->n; i++) {
        if (m->e[i].addr == addr && !m->e[i].is_static) {
            removed++;
            continue;
        }
        m->e[w++] = m->e[i];
    }
    m->n = w;
    return removed;
}

enum fart_ip6_route fart_ip6_route(const struct fart_ip6map *m,
                                   const uint8_t *prefix64,
                                   const uint8_t dst[16], fart_addr_t *node)
{
    static const uint8_t allnodes[15] = { 0 };
    const struct fart_ip6map_entry *best = NULL;
    fart_addr_t n;

    if (dst[0] == 0xff) {
        /* ff01::1 and ff02::1: flags 0, interface- or link-local scope */
        if ((dst[1] == 0x01 || dst[1] == 0x02) &&
            memcmp(dst + 2, allnodes, 13) == 0 && dst[15] == 1)
            return FART_IP6_BROADCAST;
        return FART_IP6_MULTICAST;
    }
    if (m)
        for (size_t i = 0; i < m->n; i++)
            if (prefix_eq(m->e[i].prefix, dst, m->e[i].len) &&
                (!best || m->e[i].len > best->len))
                best = &m->e[i];
    if (best) {
        *node = best->addr;
        return FART_IP6_NODE;
    }
    n = fart_ip6_iid_node(dst);
    if (n != FART_ADDR_NONE &&
        (fart_ip6_is_linklocal(dst) ||
         (prefix64 && memcmp(dst, prefix64, 8) == 0))) {
        *node = n;
        return FART_IP6_NODE;
    }
    return FART_IP6_UNKNOWN;
}
