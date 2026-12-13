/* SPDX-License-Identifier: GPL-3.0-or-later */
/* IPv6 -> node address mapping (fart/net.h). */
#undef NDEBUG
#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "fart/net.h"

static const uint8_t *a6(const char *s)
{
    static uint8_t buf[8][16];
    static unsigned k;
    uint8_t *p = buf[k++ % 8];

    assert(inet_pton(AF_INET6, s, p) == 1);
    return p;
}

static enum fart_ip6_route route(const struct fart_ip6map *m,
                                 const uint8_t *pfx, const char *dst,
                                 fart_addr_t *node)
{
    *node = 0x1234;
    return fart_ip6_route(m, pfx, a6(dst), node);
}

int main(void)
{
    static const uint8_t ula[8] = { 0xfd, 0x00, 0x00, 0x73, 0, 0, 0, 0 };
    struct fart_ip6map m;
    uint8_t a[16], pkt[64];
    fart_addr_t n;

    /* the identifier of a node address, RFC 6282 Section 3.2.2 */
    fart_ip6_from_node(ula, 0x0002, a);
    assert(!memcmp(a, a6("fd00:73::ff:fe00:2"), 16));
    assert(fart_ip6_iid_node(a) == 0x0002);
    assert(fart_ip6_iid_node(a6("fe80::ff:fe00:abcd")) == 0xabcd);
    assert(fart_ip6_iid_node(a6("fe80::1")) == FART_ADDR_NONE);
    assert(fart_ip6_iid_node(a6("fe80::1ff:fe00:2")) == FART_ADDR_NONE);
    assert(fart_ip6_iid_node(a6("fe80::ff:fe00:ffff")) == FART_ADDR_NONE);
    assert(fart_ip6_iid_node(a6("fe80::ff:fe00:0")) == FART_ADDR_NONE);
    assert(fart_ip6_is_linklocal(a6("fe80::5")));
    assert(!fart_ip6_is_linklocal(a6("fe81::5")));

    /* link-local and on-link addresses with a derived identifier */
    assert(route(NULL, NULL, "fe80::ff:fe00:3", &n) == FART_IP6_NODE && n == 3);
    assert(route(NULL, NULL, "fd00:73::ff:fe00:3", &n) == FART_IP6_UNKNOWN);
    assert(route(NULL, ula, "fd00:73::ff:fe00:3", &n) == FART_IP6_NODE && n == 3);
    assert(route(NULL, ula, "fd00:73:0:1::ff:fe00:3", &n) == FART_IP6_UNKNOWN);
    assert(route(NULL, ula, "fd00:73::1", &n) == FART_IP6_UNKNOWN);
    assert(route(NULL, ula, "2001:db8::ff:fe00:3", &n) == FART_IP6_UNKNOWN);
    assert(route(NULL, ula, "fe80::1234", &n) == FART_IP6_UNKNOWN);

    /* multicast: all nodes is a broadcast, the rest is not sent */
    assert(route(NULL, ula, "ff02::1", &n) == FART_IP6_BROADCAST);
    assert(route(NULL, ula, "ff01::1", &n) == FART_IP6_BROADCAST);
    assert(route(NULL, ula, "ff05::1", &n) == FART_IP6_MULTICAST);
    assert(route(NULL, ula, "ff02::2", &n) == FART_IP6_MULTICAST);
    assert(route(NULL, ula, "ff02::1:ff00:3", &n) == FART_IP6_MULTICAST);
    assert(route(NULL, ula, "ff02::fb", &n) == FART_IP6_MULTICAST);
    assert(route(NULL, ula, "ff12::1", &n) == FART_IP6_MULTICAST);

    /* static entries and client prefixes, longest prefix first */
    fart_ip6map_init(&m);
    assert(fart_ip6map_set(&m, a6("2001:db8::"), 32, 9, 1) == 0);
    assert(fart_ip6map_set(&m, a6("2001:db8:5::"), 48, 5, 0) == 0);
    assert(fart_ip6map_set(&m, a6("fd00:73:0:1::"), 64, 7, 0) == 0);
    assert(fart_ip6map_set(&m, a6("2001:db8::"), 32, 8, 0) == 0); /* static wins */
    assert(fart_ip6map_set(&m, a6("::"), 129, 8, 0) == -1);
    assert(route(&m, ula, "2001:db8:1::1", &n) == FART_IP6_NODE && n == 9);
    assert(route(&m, ula, "2001:db8:5::1", &n) == FART_IP6_NODE && n == 5);
    assert(route(&m, ula, "fd00:73:0:1::ff:fe00:3", &n) == FART_IP6_NODE && n == 7);
    assert(route(&m, ula, "fd00:73::ff:fe00:3", &n) == FART_IP6_NODE && n == 3);
    assert(route(&m, ula, "2001:db9::1", &n) == FART_IP6_UNKNOWN);
    assert(fart_ip6map_set(&m, a6("2001:db8:5:0:1::"), 80, 6, 0) == 0);
    assert(route(&m, ula, "2001:db8:5:0:1::7", &n) == FART_IP6_NODE && n == 6);
    assert(route(&m, ula, "2001:db8:5:0:2::7", &n) == FART_IP6_NODE && n == 5);
    /* run time routes: removed by prefix, never a static one */
    assert(fart_ip6map_set_route(&m, a6("fd73:0:0:2::"), 64, 2, 0, 1) == 0);
    assert(m.e[m.n - 1].is_route);
    assert(fart_ip6map_del_prefix(&m, a6("fd73:0:0:2::"), 64) == 1);
    assert(fart_ip6map_del_prefix(&m, a6("fd73:0:0:2::"), 64) == 0);
    assert(fart_ip6map_del_prefix(&m, a6("2001:db8::"), 32) == 0);
    assert(fart_ip6map_del_addr(&m, 5) == 1);
    assert(fart_ip6map_del_addr(&m, 9) == 0);
    assert(route(&m, ula, "2001:db8:5::1", &n) == FART_IP6_NODE && n == 9);
    for (unsigned i = 0; i < FART_IP6MAP_MAX; i++) {
        uint8_t p[16] = { 0x20, 0x01, 0x0d, 0xb9, (uint8_t)i };
        fart_ip6map_set(&m, p, 40, (fart_addr_t)(10 + i), 0);
    }
    assert(fart_ip6map_set(&m, a6("2001:dba::"), 32, 1, 0) == -1);

    /* destination of a packet; neighbour discovery and MLD */
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 0x60;
    pkt[6] = 58;
    memcpy(pkt + 24, a6("ff02::2"), 16);
    assert(fart_ipv6_dst(pkt, 40, a) == 0 && !memcmp(a, a6("ff02::2"), 16));
    assert(fart_ipv6_dst(pkt, 39, a) == -1);
    for (int t = 128; t <= 143; t++) {
        pkt[40] = (uint8_t)t;
        assert(fart_ip6_is_nd(pkt, 48) ==
               ((t >= 130 && t <= 137) || t == 143));
    }
    pkt[40] = 143;
    assert(fart_ip6_is_nd(pkt, 40) == 0);   /* too short */
    pkt[6] = 0;                              /* hop-by-hop, then MLDv2 */
    pkt[40] = 58;
    pkt[41] = 0;
    pkt[48] = 143;
    assert(fart_ip6_is_nd(pkt, 56) == 1);
    pkt[48] = 128;                           /* echo request */
    assert(fart_ip6_is_nd(pkt, 56) == 0);
    pkt[6] = 17;
    assert(fart_ip6_is_nd(pkt, 56) == 0);
    pkt[0] = 0x45;
    assert(fart_ipv6_dst(pkt, 48, a) == -1 && fart_ip6_is_nd(pkt, 56) == 0);

    puts("ip6map: ok");
    return 0;
}
