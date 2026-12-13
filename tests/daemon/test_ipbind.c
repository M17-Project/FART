/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * IP addresses and the stations that may use them (ipbind.h): the claims
 * of an IPv4 address and of a unique local prefix, and the source
 * address of a received datagram. The keys of the rig stand for the
 * policy: no station has one in the mode off and in a network without
 * keys, some have one in verify-if-known, every partner in require.
 */
#include <stdio.h>
#include <string.h>

#include "ipbind.h"

static int failures;
#define CHECK(c)                                                            \
    do {                                                                    \
        if (!(c)) {                                                         \
            failures++;                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);    \
        }                                                                   \
    } while (0)

#define IP(a, b, c, d) ((uint32_t)(a) << 24 | (b) << 16 | (c) << 8 | (d))

/* The station of the test: node address 1, 10.0.0.1, the hotspot or a
 * peer. A, B and C are the others. */
enum { OWN = 1, A = 2, B = 3, C = 4, GW = 9 };

struct rig {
    struct fart_ipmap ip4;
    struct fart_ip6map ip6;
    struct fd_ipbind b;
    int key[16];                /* verified key of a node address, 0 = none */
    uint32_t lease_ip;          /* the hotspot gave it to lease_addr */
    fart_addr_t lease_addr;
    fart_addr_t deleg6_addr;    /* the hotspot delegated DELEG6 to it */
};

static bool rig_verified(void *user, fart_addr_t a)
{
    const struct rig *r = user;

    return a < 16 && r->key[a];
}

static bool rig_same_key(void *user, fart_addr_t a, fart_addr_t c)
{
    const struct rig *r = user;

    return a < 16 && c < 16 && r->key[a] && r->key[a] == r->key[c];
}

/* the /64 that the hotspot delegated to deleg6_addr */
static const uint8_t DELEG6[8] = { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 9 };

static fart_addr_t rig_assigned6(void *user, const uint8_t a[16])
{
    const struct rig *r = user;

    return r->deleg6_addr && !memcmp(a, DELEG6, 8) ? r->deleg6_addr
                                                   : FART_ADDR_NONE;
}

static fart_addr_t rig_assigned(void *user, uint32_t ip)
{
    const struct rig *r = user;

    return r->lease_ip && ip == r->lease_ip ? r->lease_addr : FART_ADDR_NONE;
}

static const uint8_t PREFIX6[8] = { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 1 };
static const uint8_t OWN_ULA[16] = { 0xfd, 0x11, 0x11, 0x11, 0x11, 0x11 };
static const uint8_t ULA_A[16] = { 0xfd, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa };

static void rig_init(struct rig *r)
{
    memset(r, 0, sizeof(*r));
    fart_ipmap_init(&r->ip4);
    fart_ip6map_init(&r->ip6);
    r->b.ip4 = &r->ip4;
    r->b.ip6 = &r->ip6;
    r->b.prefix6 = PREFIX6;
    r->b.own_addr = OWN;
    r->b.own_ip = IP(10, 0, 0, 1);
    r->b.own_prefix = 24;
    r->b.own_ula = OWN_ULA;
    r->b.verified = rig_verified;
    r->b.same_key = rig_same_key;
    r->b.assigned = rig_assigned;
    r->b.assigned6 = rig_assigned6;
    r->b.user = r;
}

static fart_addr_t owner4(const struct rig *r, uint32_t ip)
{
    return fart_ipmap_lookup(&r->ip4, ip, 0);
}

static enum fd_ip_claim claim4(struct rig *r, uint32_t ip, fart_addr_t a)
{
    fart_addr_t holder;

    return fd_ip4_claim(&r->b, ip, a, &holder);
}

/* Without keys the last HELLO wins, as without the rules. */
static void test_claim_open(void)
{
    const uint32_t x = IP(10, 0, 0, 5);
    fart_addr_t holder = 77;
    struct rig r;

    rig_init(&r);
    CHECK(fd_ip4_claim(&r.b, x, A, &holder) == FD_CLAIM_STORED);
    CHECK(holder == FART_ADDR_NONE);
    CHECK(owner4(&r, x) == A);
    CHECK(fd_ip4_claim(&r.b, x, A, &holder) == FD_CLAIM_KNOWN);
    CHECK(holder == A);
    CHECK(fd_ip4_claim(&r.b, x, B, &holder) == FD_CLAIM_STORED);
    CHECK(holder == A);
    CHECK(owner4(&r, x) == B);
    CHECK(fd_ip_claim_ok(FD_CLAIM_STORED) && fd_ip_claim_ok(FD_CLAIM_KNOWN));
    CHECK(!fd_ip_claim_ok(FD_CLAIM_FULL) && !fd_ip_claim_ok(FD_CLAIM_VERIFIED) &&
          !fd_ip_claim_ok(FD_CLAIM_OUTSIDE));
    /* no address, and the address of this station */
    CHECK(claim4(&r, 0, A) == FD_CLAIM_NONE);
    CHECK(claim4(&r, IP(10, 0, 0, 1), A) == FD_CLAIM_OWN);
    CHECK(r.ip4.n == 1);
}

/* A claim is taken only inside the subnet of the radio link, or under
 * a route of the operator through the claimant: no HELLO draws the
 * datagrams for a host behind the gateway to its sender. */
static void test_claim_place(void)
{
    struct rig r;

    rig_init(&r);
    r.b.gateway4 = GW;
    /* a DNS server, a host of the Internet, the next subnet */
    CHECK(claim4(&r, IP(1, 1, 1, 1), A) == FD_CLAIM_OUTSIDE);
    CHECK(claim4(&r, IP(192, 0, 2, 53), A) == FD_CLAIM_OUTSIDE);
    CHECK(claim4(&r, IP(10, 0, 1, 5), A) == FD_CLAIM_OUTSIDE);
    /* the network and the broadcast address of the subnet, the limited
     * broadcast, multicast, loopback */
    CHECK(claim4(&r, IP(10, 0, 0, 0), A) == FD_CLAIM_OUTSIDE);
    CHECK(claim4(&r, IP(10, 0, 0, 255), A) == FD_CLAIM_OUTSIDE);
    CHECK(claim4(&r, 0xffffffffu, A) == FD_CLAIM_OUTSIDE);
    CHECK(claim4(&r, IP(224, 0, 0, 1), A) == FD_CLAIM_OUTSIDE);
    CHECK(claim4(&r, IP(127, 0, 0, 1), A) == FD_CLAIM_OUTSIDE);
    CHECK(r.ip4.n == 0);
    CHECK(claim4(&r, IP(10, 0, 0, 254), A) == FD_CLAIM_STORED);
    /* the operator routes 192.168.5.0/24 through B: B may announce an
     * address of it, A may not */
    fart_ipmap_set_prefix(&r.ip4, IP(192, 168, 5, 0), 24, B, 0, 1);
    CHECK(claim4(&r, IP(192, 168, 5, 1), B) == FD_CLAIM_STORED);
    CHECK(claim4(&r, IP(192, 168, 5, 2), A) == FD_CLAIM_OUTSIDE);
    /* a default route through B is no such route */
    fart_ipmap_set_prefix(&r.ip4, 0, 0, B, 1, 0);
    CHECK(claim4(&r, IP(1, 1, 1, 1), B) == FD_CLAIM_OUTSIDE);
    /* a station without an IPv4 address takes no claim */
    r.b.own_ip = 0;
    r.b.own_prefix = 0;
    CHECK(claim4(&r, IP(10, 0, 0, 9), C) == FD_CLAIM_OUTSIDE);
    /* a /31 link has neither a network nor a broadcast address */
    r.b.own_ip = IP(10, 9, 0, 0);
    r.b.own_prefix = 31;
    CHECK(claim4(&r, IP(10, 9, 0, 1), C) == FD_CLAIM_STORED);
}

/* The address of a verified station stays with it while its pin lives. */
static void test_claim_verified(void)
{
    const uint32_t x = IP(10, 0, 0, 5), y = IP(10, 0, 0, 6);
    fart_addr_t holder = 0;
    struct rig r;

    rig_init(&r);
    /* a station without a key had the address first: the verified one
     * takes it */
    CHECK(claim4(&r, x, B) == FD_CLAIM_STORED);
    r.key[A] = 1;
    CHECK(fd_ip4_claim(&r.b, x, A, &holder) == FD_CLAIM_STORED);
    CHECK(holder == B);
    /* nobody else gets it now: not a station without a key ... */
    CHECK(fd_ip4_claim(&r.b, x, B, &holder) == FD_CLAIM_VERIFIED);
    CHECK(holder == A);
    CHECK(owner4(&r, x) == A);
    /* ... and not another verified station */
    r.key[C] = 2;
    CHECK(claim4(&r, x, C) == FD_CLAIM_VERIFIED);
    CHECK(owner4(&r, x) == A);
    /* The station comes back on a new node address with the same key
     * while its old entry is still there: it keeps its address. */
    r.key[7] = 1;
    CHECK(fd_ip4_claim(&r.b, x, 7, &holder) == FD_CLAIM_STORED);
    CHECK(holder == A && owner4(&r, x) == 7);
    CHECK(claim4(&r, x, A) == FD_CLAIM_STORED);
    r.key[7] = 0;
    /* the station itself moves to another address, and the old one is
     * free again */
    CHECK(claim4(&r, y, A) == FD_CLAIM_STORED);
    CHECK(owner4(&r, y) == A);
    CHECK(owner4(&r, x) == FART_ADDR_NONE);
    CHECK(claim4(&r, x, B) == FD_CLAIM_STORED);
    /* the pin ended (key removed, neighbour timed out): open again */
    r.key[A] = 0;
    CHECK(claim4(&r, y, B) == FD_CLAIM_STORED);
    CHECK(owner4(&r, y) == B);
    CHECK(owner4(&r, x) == FART_ADDR_NONE); /* B has one address */
}

/* Static entries, routes, leases and the gateway are not for claims. */
static void test_claim_fixed(void)
{
    const uint32_t s = IP(10, 0, 0, 7), rt = IP(10, 0, 0, 8);
    const uint32_t lease = IP(10, 0, 0, 20), other = IP(10, 0, 0, 30);
    fart_addr_t holder = 0;
    struct rig r;

    rig_init(&r);
    fart_ipmap_set(&r.ip4, s, A, 1);
    fart_ipmap_set_prefix(&r.ip4, rt, 32, A, 0, 1);
    CHECK(fd_ip4_claim(&r.b, s, B, &holder) == FD_CLAIM_FIXED);
    CHECK(holder == A);
    CHECK(claim4(&r, rt, B) == FD_CLAIM_FIXED);
    CHECK(claim4(&r, s, A) == FD_CLAIM_KNOWN);
    CHECK(owner4(&r, s) == A && owner4(&r, rt) == A);

    /* The hotspot gave `lease` to B. Before and after the entry of the
     * lease is in the map, no other client gets the address, verified
     * or not. */
    r.lease_ip = lease;
    r.lease_addr = B;
    r.key[C] = 2;
    CHECK(fd_ip4_claim(&r.b, lease, C, &holder) == FD_CLAIM_ASSIGNED);
    CHECK(holder == B);
    CHECK(owner4(&r, lease) == FART_ADDR_NONE);
    fart_ipmap_set(&r.ip4, lease, B, 0);
    CHECK(claim4(&r, lease, C) == FD_CLAIM_ASSIGNED);
    CHECK(claim4(&r, lease, B) == FD_CLAIM_KNOWN);
    /* B announces a second address: the lease stays in the map */
    CHECK(claim4(&r, other, B) == FD_CLAIM_STORED);
    CHECK(owner4(&r, lease) == B && owner4(&r, other) == B);
}

/* A static prefix and a route of the operator belong to their station,
 * with or without keys. A claim of one address inside would be the
 * longer entry and take the address out of the prefix. */
static void test_claim_in_prefix(void)
{
    fart_addr_t holder = 0;
    struct rig r;

    rig_init(&r);
    /* a route of the operator and a static entry, both inside the
     * radio subnet so that only this rule decides */
    fart_ipmap_set_prefix(&r.ip4, IP(10, 0, 0, 64), 26, A, 0, 1);
    fart_ipmap_set_prefix(&r.ip4, IP(10, 0, 0, 128), 26, C, 1, 0);
    /* nobody has a key: the word of the operator counts all the same */
    CHECK(fd_ip4_claim(&r.b, IP(10, 0, 0, 70), B, &holder) == FD_CLAIM_FIXED);
    CHECK(holder == A && owner4(&r, IP(10, 0, 0, 70)) == A);
    CHECK(claim4(&r, IP(10, 0, 0, 130), B) == FD_CLAIM_FIXED);
    CHECK(owner4(&r, IP(10, 0, 0, 130)) == C);
    /* the station of the prefix announces an address of it */
    CHECK(claim4(&r, IP(10, 0, 0, 131), C) == FD_CLAIM_STORED);
    /* a default route through A owns nothing */
    fart_ipmap_set_prefix(&r.ip4, 0, 0, A, 1, 0);
    CHECK(claim4(&r, IP(10, 0, 0, 10), B) == FD_CLAIM_STORED);
    r.key[A] = 1;
    r.key[C] = 2;
    CHECK(fd_ip4_claim(&r.b, IP(10, 0, 0, 71), B, &holder) == FD_CLAIM_FIXED);
    CHECK(holder == A);
    CHECK(owner4(&r, IP(10, 0, 0, 71)) == A);
    CHECK(fd_ip4_claim(&r.b, IP(10, 0, 0, 132), B, &holder) == FD_CLAIM_FIXED);
    CHECK(holder == C);
    /* another verified station does not get it either, the station of
     * the prefix does */
    CHECK(claim4(&r, IP(10, 0, 0, 72), C) == FD_CLAIM_FIXED);
    CHECK(claim4(&r, IP(10, 0, 0, 72), A) == FD_CLAIM_STORED);
    /* outside the two prefixes nothing changed */
    CHECK(claim4(&r, IP(10, 0, 0, 9), B) == FD_CLAIM_STORED);
}

static void test_claim_full(void)
{
    struct rig r;

    rig_init(&r);
    r.b.own_ip = IP(10, 1, 9, 9);
    r.b.own_prefix = 16;
    for (unsigned i = 0; i < FART_IPMAP_MAX; i++)
        CHECK(claim4(&r, IP(10, 1, 0, i + 1), (fart_addr_t)(100 + i)) ==
              FD_CLAIM_STORED);
    CHECK(claim4(&r, IP(10, 1, 1, 1), A) == FD_CLAIM_FULL);
    CHECK(claim4(&r, IP(10, 1, 0, 1), 100) == FD_CLAIM_KNOWN);
}

static void test_claim_ula(void)
{
    fart_addr_t holder = 77;
    struct rig r;

    rig_init(&r);
    CHECK(fd_ula_claim(&r.b, OWN_ULA, A, &holder) == FD_CLAIM_OWN);
    CHECK(fd_ula_claim(&r.b, ULA_A, A, &holder) == FD_CLAIM_STORED);
    CHECK(holder == FART_ADDR_NONE);
    CHECK(r.ip6.n == 1 && r.ip6.e[0].addr == A && r.ip6.e[0].is_route);
    CHECK(fd_ula_claim(&r.b, ULA_A, A, &holder) == FD_CLAIM_KNOWN);
    /* without keys the callsign moves with its last HELLO */
    CHECK(fd_ula_claim(&r.b, ULA_A, B, &holder) == FD_CLAIM_STORED);
    CHECK(holder == A && r.ip6.e[0].addr == B);
    /* the prefix of a verified station moves only with its key: not to
     * a station without a key, not to another verified station, but to
     * the same station on a new node address */
    r.key[B] = 1;
    CHECK(fd_ula_claim(&r.b, ULA_A, C, &holder) == FD_CLAIM_VERIFIED);
    CHECK(holder == B && r.ip6.e[0].addr == B);
    r.key[C] = 2;
    CHECK(fd_ula_claim(&r.b, ULA_A, C, &holder) == FD_CLAIM_VERIFIED);
    r.key[C] = 1;
    CHECK(fd_ula_claim(&r.b, ULA_A, C, &holder) == FD_CLAIM_STORED);
    CHECK(r.ip6.e[0].addr == C && r.ip6.n == 1);
    /* a static entry of the operator stays */
    r.ip6.e[0].is_static = 1;
    CHECK(fd_ula_claim(&r.b, ULA_A, B, &holder) == FD_CLAIM_FIXED);
    CHECK(r.ip6.e[0].addr == C);
}

/* An IPv4 datagram with this source address. */
static bool src4(const struct rig *r, fart_addr_t from, uint32_t ip)
{
    uint8_t p[20] = { 0x45 };

    p[12] = (uint8_t)(ip >> 24);
    p[13] = (uint8_t)(ip >> 16);
    p[14] = (uint8_t)(ip >> 8);
    p[15] = (uint8_t)ip;
    return fd_ip_src_ok(&r->b, from, p, sizeof(p));
}

/* Without keys every datagram passes as without the rules: one with the
 * address that another station announced (a third station forwards
 * it, or two stations announce one address), and one with an address
 * that nobody has. Only the own address never comes from the air. */
static void test_src_open(void)
{
    static const uint8_t ll[8] = { 0xfe, 0x80 };
    const uint32_t a = IP(10, 0, 0, 5), b = IP(10, 0, 0, 6);
    fart_addr_t holder;
    struct rig r;

    rig_init(&r);
    CHECK(src4(&r, A, a));
    CHECK(claim4(&r, a, A) == FD_CLAIM_STORED);
    CHECK(claim4(&r, b, B) == FD_CLAIM_STORED);
    CHECK(src4(&r, A, a));
    CHECK(src4(&r, B, a));      /* B forwards for A */
    CHECK(src4(&r, C, b));
    CHECK(src4(&r, B, IP(192, 0, 2, 1)));
    CHECK(!src4(&r, A, IP(10, 0, 0, 1)));
    CHECK(fd_ula_claim(&r.b, ULA_A, A, &holder) == FD_CLAIM_STORED);
    {
        uint8_t p[40] = { 0x60 };

        memcpy(p + 8, ULA_A, 6);
        p[23] = 1;
        CHECK(fd_ip_src_ok(&r.b, A, p, sizeof(p)));
        CHECK(fd_ip_src_ok(&r.b, B, p, sizeof(p)));
        /* fe80::ff:fe00:2 (the node A) from B */
        memset(p + 8, 0, 16);
        memcpy(p + 8, ll, 2);
        p[8 + 11] = 0xff;
        p[8 + 12] = 0xfe;
        p[8 + 15] = A;
        CHECK(fd_ip_src_ok(&r.b, B, p, sizeof(p)));
        p[8 + 15] = OWN;
        CHECK(!fd_ip_src_ok(&r.b, B, p, sizeof(p)));
    }
}

static void test_src_ipv4(void)
{
    const uint32_t a = IP(10, 0, 0, 5), b = IP(10, 0, 0, 6);
    const uint32_t lease = IP(10, 0, 0, 20);
    uint8_t p[20] = { 0x45 };
    struct rig r;

    rig_init(&r);
    r.key[A] = 1;
    CHECK(claim4(&r, a, A) == FD_CLAIM_STORED);
    CHECK(claim4(&r, b, B) == FD_CLAIM_STORED);
    /* the address of the verified station A comes only from A */
    CHECK(src4(&r, A, a));
    CHECK(!src4(&r, B, a));
    CHECK(!src4(&r, C, a));
    /* the address of B, which has no key, is not protected */
    CHECK(src4(&r, A, b));
    CHECK(src4(&r, B, IP(192, 0, 2, 1)));
    /* the address of this station never comes from the air */
    CHECK(!src4(&r, A, IP(10, 0, 0, 1)));
    /* The operator routes 10.0.0.0/24 through C: it forwards for the
     * stations in it, also for A. Nobody else sends an address of the
     * route that no entry gives to it. */
    fart_ipmap_set_prefix(&r.ip4, IP(10, 0, 0, 0), 24, C, 0, 1);
    CHECK(src4(&r, C, a));
    CHECK(src4(&r, C, IP(10, 0, 0, 99)));
    CHECK(!src4(&r, B, IP(10, 0, 0, 99)));
    CHECK(src4(&r, B, b));
    CHECK(!src4(&r, C, IP(10, 0, 0, 1)));
    /* a default route owns nothing */
    fart_ipmap_set_prefix(&r.ip4, 0, 0, C, 1, 0);
    CHECK(src4(&r, B, IP(192, 0, 2, 1)));
    /* A lease of the hotspot, also while the map has no entry for it
     * (the neighbour entry of the client ended) */
    r.lease_ip = lease;
    r.lease_addr = 5;
    fart_ipmap_del_prefix(&r.ip4, IP(10, 0, 0, 0), 24);
    CHECK(src4(&r, 5, lease));
    CHECK(!src4(&r, B, lease));
    /* the hotspot of a client forwards for the whole network, but not
     * with the address of the client itself */
    r.b.gateway4 = GW;
    CHECK(src4(&r, GW, a));
    CHECK(src4(&r, GW, lease));
    CHECK(src4(&r, GW, IP(192, 0, 2, 1)));
    CHECK(!src4(&r, GW, IP(10, 0, 0, 1)));
    /* not a datagram */
    CHECK(!fd_ip_src_ok(&r.b, A, p, 19));
    p[0] = 0x55;
    CHECK(!fd_ip_src_ok(&r.b, A, p, sizeof(p)));
}

/* An IPv6 datagram with the source address prefix (n bytes) + iid. */
static bool src6(const struct rig *r, fart_addr_t from, const uint8_t *prefix,
                 size_t n, uint16_t iid_node, bool node_form)
{
    uint8_t p[40] = { 0x60 };

    memcpy(p + 8, prefix, n);
    if (node_form) {
        p[8 + 11] = 0xff;
        p[8 + 12] = 0xfe;
    } else {
        p[8 + 8] = 0x02; /* an identifier that names no node */
    }
    p[8 + 14] = (uint8_t)(iid_node >> 8);
    p[8 + 15] = (uint8_t)iid_node;
    return fd_ip_src_ok(&r->b, from, p, sizeof(p));
}

static void test_src_ipv6(void)
{
    static const uint8_t ll[8] = { 0xfe, 0x80 };
    static const uint8_t other[8] = { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 2 };
    static const uint8_t deleg[16] = { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 7 };
    static const uint8_t routed[16] = { 0xfd, 0xbb, 0xbb, 0xbb, 0xbb, 0xbb };
    fart_addr_t holder;
    struct rig r;

    rig_init(&r);
    r.key[A] = 1;
    /* the node address of a verified station in an address of the
     * radio link is the sender */
    CHECK(src6(&r, A, ll, 8, A, true));
    CHECK(!src6(&r, B, ll, 8, A, true));
    CHECK(src6(&r, A, PREFIX6, 8, A, true));
    CHECK(!src6(&r, B, PREFIX6, 8, A, true));
    CHECK(src6(&r, A, ll, 8, B, true));     /* B has no key */
    CHECK(!src6(&r, A, ll, 8, OWN, true));
    CHECK(!src6(&r, A, PREFIX6, 8, OWN, true));
    /* another prefix, or an identifier of another form: nobody owns it */
    CHECK(src6(&r, B, other, 8, A, true));
    CHECK(src6(&r, B, PREFIX6, 8, A, false));
    /* the /48 of the callsign of A, with the networks behind it */
    CHECK(fd_ula_claim(&r.b, ULA_A, A, &holder) == FD_CLAIM_STORED);
    CHECK(src6(&r, A, ULA_A, 8, 1, false));
    CHECK(!src6(&r, B, ULA_A, 8, 1, false));
    CHECK(!src6(&r, A, OWN_ULA, 8, 1, false));
    /* The prefix that the hotspot gave to the network behind B, and a
     * /48 that the operator routes through C: protected without keys */
    fart_ip6map_set(&r.ip6, deleg, 64, B, 0);
    CHECK(src6(&r, B, deleg, 8, 5, false));
    CHECK(!src6(&r, A, deleg, 8, 5, false));
    fart_ip6map_set_route(&r.ip6, routed, 48, C, 1, 0);
    CHECK(src6(&r, C, routed, 8, 5, false));
    CHECK(!src6(&r, B, routed, 8, 5, false));
    /* the IPv6 gateway forwards, but not with our addresses */
    r.b.gateway6 = GW;
    CHECK(src6(&r, GW, ULA_A, 8, 1, false));
    CHECK(src6(&r, GW, deleg, 8, 5, false));
    CHECK(!src6(&r, GW, OWN_ULA, 8, 1, false));
    CHECK(!src6(&r, GW, ll, 8, OWN, true));
    /* the gateway of IPv4 is no gateway of IPv6 */
    r.b.gateway6 = FART_ADDR_NONE;
    r.b.gateway4 = GW;
    CHECK(!src6(&r, GW, ULA_A, 8, 1, false));
    /* without a prefix on the radio link only fe80::/64 names a node */
    r.b.prefix6 = NULL;
    CHECK(src6(&r, B, PREFIX6, 8, A, true));
    CHECK(!src6(&r, B, ll, 8, A, true));
}

/* The subnet that a hotspot gives against a network of the host. */
static void test_overlap(void)
{
    CHECK(fd_ip4_overlap(IP(192, 168, 1, 129), 25, IP(192, 168, 1, 10), 24));
    CHECK(fd_ip4_overlap(IP(192, 168, 1, 10), 24, IP(192, 168, 1, 129), 25));
    CHECK(fd_ip4_overlap(IP(10, 0, 0, 7), 16, IP(10, 0, 200, 1), 24));
    CHECK(!fd_ip4_overlap(IP(10, 73, 0, 10), 24, IP(10, 73, 1, 1), 24));
    CHECK(!fd_ip4_overlap(IP(192, 168, 1, 129), 25, IP(192, 168, 1, 10), 25));
    CHECK(fd_ip4_overlap(IP(10, 73, 0, 10), 32, IP(10, 73, 0, 10), 32));
    CHECK(!fd_ip4_overlap(IP(10, 73, 0, 10), 32, IP(10, 73, 0, 11), 32));
    CHECK(fd_ip4_overlap(IP(10, 73, 0, 10), 24, 0, 0));
}

/* A hotspot takes from a client only the addresses of that client, so
 * that no other source reaches the uplink: its lease, also while the
 * map has no entry, the address of its HELLO, a route of the operator
 * through it, the /48 of its callsign, the prefix that the hotspot gave
 * to it and the addresses of the radio link with its node address. An
 * address that nobody holds is dropped too, with keys or without. */
static void test_src_hotspot(void)
{
    static const uint8_t ll[8] = { 0xfe, 0x80 };
    static const uint8_t other[8] = { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 2 };
    static const uint8_t deleg[16] = { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 7 };
    const uint32_t lease = IP(10, 0, 0, 20), hello = IP(10, 0, 0, 6);
    fart_addr_t holder;
    struct rig r;

    rig_init(&r);
    r.b.hotspot = true;
    r.lease_ip = lease;
    r.lease_addr = A;
    /* the lease of A, before clients_apply() wrote its entry */
    CHECK(src4(&r, A, lease));
    CHECK(!src4(&r, B, lease));
    fart_ipmap_set(&r.ip4, lease, A, 0);
    CHECK(src4(&r, A, lease));
    CHECK(!src4(&r, B, lease));
    /* B announces an address of the subnet in its HELLO */
    CHECK(claim4(&r, hello, B) == FD_CLAIM_STORED);
    CHECK(src4(&r, B, hello));
    CHECK(!src4(&r, A, hello));
    /* addresses that nobody holds, inside the subnet and outside */
    CHECK(!src4(&r, A, IP(10, 0, 0, 99)));
    CHECK(!src4(&r, A, IP(192, 168, 1, 10)));
    CHECK(!src4(&r, B, IP(8, 8, 8, 8)));
    CHECK(!src4(&r, A, IP(10, 0, 0, 1)));
    /* the network behind B, routed by the operator through B */
    fart_ipmap_set_prefix(&r.ip4, IP(192, 168, 1, 0), 24, B, 0, 1);
    CHECK(src4(&r, B, IP(192, 168, 1, 10)));
    CHECK(!src4(&r, A, IP(192, 168, 1, 10)));
    /* a default route through B owns nothing */
    fart_ipmap_set_prefix(&r.ip4, 0, 0, B, 1, 0);
    CHECK(!src4(&r, B, IP(8, 8, 8, 8)));
    /* IPv6: the node address of the sender in the radio link, the /48
     * of its callsign, the prefix that the hotspot gave to it */
    CHECK(src6(&r, A, ll, 8, A, true));
    CHECK(src6(&r, A, PREFIX6, 8, A, true));
    CHECK(!src6(&r, B, ll, 8, A, true));
    CHECK(!src6(&r, A, PREFIX6, 8, A, false));
    CHECK(!src6(&r, A, other, 8, A, true));
    CHECK(fd_ula_claim(&r.b, ULA_A, A, &holder) == FD_CLAIM_STORED);
    CHECK(src6(&r, A, ULA_A, 8, 1, false));
    CHECK(!src6(&r, B, ULA_A, 8, 1, false));
    fart_ip6map_set(&r.ip6, deleg, 64, B, 0);
    CHECK(src6(&r, B, deleg, 8, 5, false));
    CHECK(!src6(&r, A, deleg, 8, 5, false));
    CHECK(!src6(&r, A, OWN_ULA, 8, 1, false));
    CHECK(!src6(&r, A, ll, 8, OWN, true));
    /* the delegated prefix of a client whose neighbour entry ended
     * while its lease runs: the map has no entry, the lease has it */
    CHECK(!src6(&r, A, DELEG6, 8, 5, false));
    r.deleg6_addr = A;
    CHECK(src6(&r, A, DELEG6, 8, 5, false));
    CHECK(!src6(&r, B, DELEG6, 8, 5, false));
}

int main(void)
{
    test_claim_open();
    test_claim_place();
    test_claim_verified();
    test_claim_fixed();
    test_claim_in_prefix();
    test_claim_full();
    test_claim_ula();
    test_src_open();
    test_src_ipv4();
    test_src_ipv6();
    test_overlap();
    test_src_hotspot();
    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("test_ipbind: ok\n");
    return 0;
}
