/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * IP addresses and the stations that may use them: the rules are in
 * ipbind.h.
 */
#include <string.h>

#include "ipbind.h"

static bool verified(const struct fd_ipbind *b, fart_addr_t a)
{
    return b->verified && b->verified(b->user, a);
}

/* One verified station on both node addresses. */
static bool same_key(const struct fd_ipbind *b, fart_addr_t a, fart_addr_t c)
{
    return a == c || (b->same_key && b->same_key(b->user, a, c));
}

static fart_addr_t assigned(const struct fd_ipbind *b, uint32_t ip)
{
    return b->assigned ? b->assigned(b->user, ip) : FART_ADDR_NONE;
}

static fart_addr_t assigned6(const struct fd_ipbind *b, const uint8_t *a)
{
    return b->assigned6 ? b->assigned6(b->user, a) : FART_ADDR_NONE;
}

static bool in4(const struct fart_ipmap_entry *e, uint32_t ip)
{
    uint32_t mask = e->len ? 0xffffffffu << (32 - e->len) : 0;

    return (ip & mask) == e->ipv4;
}

static bool in6(const uint8_t *prefix, uint8_t len, const uint8_t *a)
{
    unsigned full = len / 8u, rest = len % 8u;

    if (memcmp(prefix, a, full) != 0)
        return false;
    return !rest || ((prefix[full] ^ a[full]) & (0xffu << (8 - rest))) == 0;
}

/* Rule 5: the entries of the addresses that `addr` announced before.
 * What the hotspot gave to it stays. */
static void forget_old(const struct fd_ipbind *b, uint32_t ip,
                       fart_addr_t addr)
{
    struct fart_ipmap *m = b->ip4;

    for (size_t i = 0; i < m->n;) {
        const struct fart_ipmap_entry *e = &m->e[i];

        if (e->len == 32 && e->addr == addr && e->ipv4 != ip &&
            !e->is_static && !e->is_route && assigned(b, e->ipv4) != addr &&
            fart_ipmap_del_prefix(m, e->ipv4, 32))
            continue; /* the next entry is at i now */
        i++;
    }
}

/* Rule 1: a unicast address of the radio subnet, or one under a static
 * entry or a route of the operator through the claimant. */
static bool claim_place_ok(const struct fd_ipbind *b, uint32_t ip,
                           fart_addr_t addr)
{
    uint32_t mask;

    if ((ip >> 24) == 0 || (ip >> 24) == 127 || (ip >> 28) >= 0xe)
        return false;
    for (size_t i = 0; i < b->ip4->n; i++) {
        const struct fart_ipmap_entry *e = &b->ip4->e[i];

        if (e->len && e->addr == addr && (e->is_static || e->is_route) &&
            in4(e, ip))
            return true;
    }
    if (!b->own_ip || !b->own_prefix || b->own_prefix > 32)
        return false;
    mask = 0xffffffffu << (32 - b->own_prefix);
    if ((ip ^ b->own_ip) & mask)
        return false;
    /* not the network and not the broadcast address of the subnet */
    return b->own_prefix >= 31 || ((ip & ~mask) != 0 && (ip | mask) != ~0u);
}

enum fd_ip_claim fd_ip4_claim(const struct fd_ipbind *b, uint32_t ip,
                              fart_addr_t addr, fart_addr_t *holder)
{
    const struct fart_ipmap_entry *e = NULL;
    fart_addr_t a;

    *holder = FART_ADDR_NONE;
    if (ip == 0)
        return FD_CLAIM_NONE;
    if (ip == b->own_ip)
        return FD_CLAIM_OWN;
    for (size_t i = 0; i < b->ip4->n; i++)
        if (b->ip4->e[i].len == 32 && b->ip4->e[i].ipv4 == ip)
            e = &b->ip4->e[i];
    if (e) {
        *holder = e->addr;
        if (e->addr == addr)
            return FD_CLAIM_KNOWN;
        if (e->is_static || e->is_route)
            return FD_CLAIM_FIXED;
    }
    if (!claim_place_ok(b, ip, addr))
        return FD_CLAIM_OUTSIDE;
    a = assigned(b, ip);
    if (a != FART_ADDR_NONE && a != addr) {
        *holder = a;
        return FD_CLAIM_ASSIGNED;
    }
    if (e && verified(b, e->addr) && !same_key(b, e->addr, addr))
        return FD_CLAIM_VERIFIED;
    /* A static prefix or a route of the operator around the address,
     * through another station: the longer entry of the claim would
     * take the address out of it. The word of the operator counts
     * whatever the keys are. A default route owns nothing. */
    for (size_t i = 0; i < b->ip4->n; i++) {
        const struct fart_ipmap_entry *p = &b->ip4->e[i];

        if (!p->len || p->len == 32 || !in4(p, ip) ||
            same_key(b, p->addr, addr))
            continue;
        *holder = p->addr;
        return FD_CLAIM_FIXED;
    }
    if (fart_ipmap_set(b->ip4, ip, addr, 0) < 0)
        return FD_CLAIM_FULL;
    forget_old(b, ip, addr);
    return FD_CLAIM_STORED;
}

enum fd_ip_claim fd_ula_claim(const struct fd_ipbind *b,
                              const uint8_t ula[16], fart_addr_t addr,
                              fart_addr_t *holder)
{
    *holder = FART_ADDR_NONE;
    if (b->own_ula && !memcmp(ula, b->own_ula, FART_ULA_LEN / 8u))
        return FD_CLAIM_OWN;
    for (size_t i = 0; i < b->ip6->n; i++) {
        struct fart_ip6map_entry *e = &b->ip6->e[i];

        if (e->len != FART_ULA_LEN || memcmp(e->prefix, ula, 16))
            continue;
        *holder = e->addr;
        if (e->addr == addr)
            return FD_CLAIM_KNOWN;
        if (e->is_static)
            return FD_CLAIM_FIXED;
        if (verified(b, e->addr) && !same_key(b, e->addr, addr))
            return FD_CLAIM_VERIFIED;
        e->addr = addr;
        return FD_CLAIM_STORED;
    }
    if (fart_ip6map_set_route(b->ip6, ula, FART_ULA_LEN, addr, 0, 1) < 0)
        return FD_CLAIM_FULL;
    return FD_CLAIM_STORED;
}

static bool src4_ok(const struct fd_ipbind *b, fart_addr_t src,
                    const uint8_t *pkt)
{
    uint32_t ip = (uint32_t)pkt[12] << 24 | (uint32_t)pkt[13] << 16 |
                  (uint32_t)pkt[14] << 8 | pkt[15];
    fart_addr_t a;
    bool held = false;

    if (b->own_ip && ip == b->own_ip)
        return false;
    if (b->gateway4 != FART_ADDR_NONE && src == b->gateway4)
        return true;
    for (size_t i = 0; i < b->ip4->n; i++) {
        const struct fart_ipmap_entry *e = &b->ip4->e[i];

        if (!e->len || !in4(e, ip))
            continue;
        if (e->addr == src)
            return true;
        held = held || e->is_static || e->is_route || verified(b, e->addr);
    }
    /* the lease and the gateway, also while the map has no entry */
    a = assigned(b, ip);
    if (b->hotspot)
        return a == src;
    return !held && (a == FART_ADDR_NONE || a == src);
}

static bool src6_ok(const struct fd_ipbind *b, fart_addr_t src,
                    const uint8_t *pkt)
{
    const uint8_t *a = pkt + 8;
    fart_addr_t node = fart_ip6_iid_node(a);
    bool held = false;

    /* the address of a node on the radio link names that node */
    if (node != FART_ADDR_NONE && !fart_ip6_is_linklocal(a) &&
        !(b->prefix6 && !memcmp(a, b->prefix6, 8)))
        node = FART_ADDR_NONE;
    if (node != FART_ADDR_NONE && node == b->own_addr)
        return false;
    if (b->own_ula && !memcmp(a, b->own_ula, FART_ULA_LEN / 8u))
        return false;
    if (b->gateway6 != FART_ADDR_NONE && src == b->gateway6)
        return true;
    for (size_t i = 0; i < b->ip6->n; i++) {
        const struct fart_ip6map_entry *e = &b->ip6->e[i];
        /* learned from a callsign, not a word of the operator */
        bool ula = e->is_route && e->len == FART_ULA_LEN &&
                   fart_ip6_is_ula(e->prefix);

        if (!e->len || !in6(e->prefix, e->len, a))
            continue;
        if (e->addr == src)
            return true;
        /* a static entry, a route, a prefix that this hotspot gave to
         * a client (neither static nor a route), or a verified station */
        held = held || !ula || verified(b, e->addr);
    }
    /* the delegated prefix, also while the map has no entry (the
     * neighbour entry of the client ended, its lease runs) */
    if (b->hotspot)
        return node == src || assigned6(b, a) == src;
    if (held)
        return false;
    return node == FART_ADDR_NONE || node == src || !verified(b, node);
}

bool fd_ip_src_ok(const struct fd_ipbind *b, fart_addr_t src,
                  const uint8_t *pkt, size_t len)
{
    if (len >= 20 && pkt[0] >> 4 == 4)
        return src4_ok(b, src, pkt);
    if (len >= 40 && pkt[0] >> 4 == 6)
        return src6_ok(b, src, pkt);
    return false;
}
