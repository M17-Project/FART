/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The checks are assert(): keep them in release builds. */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>

#include "fart/net.h"

int main(void)
{
    struct fart_ipmap m;
    uint8_t pkt[20] = { 0x45, 0, 0, 20, 0, 0, 0, 0, 64, 1, 0, 0,
                        10, 73, 0, 1, 10, 73, 0, 2 };

    assert(fart_ipv4_dst(pkt, sizeof(pkt)) == 0x0a490002u);
    pkt[0] = 0x60;
    assert(fart_ipv4_dst(pkt, sizeof(pkt)) == 0);
    assert(fart_ipv4_dst(pkt, 10) == 0);

    fart_ipmap_init(&m);
    assert(fart_ipmap_lookup(&m, 0x0a490002u, 0) == FART_ADDR_NONE);
    assert(fart_ipmap_set(&m, 0x0a490002u, 2, 1) == 0);
    assert(fart_ipmap_set(&m, 0x0a490002u, 7, 0) == 0); /* static wins */
    assert(fart_ipmap_lookup(&m, 0x0a490002u, 0) == 2);
    assert(fart_ipmap_set(&m, 0x0a490003u, 3, 0) == 0);
    assert(fart_ipmap_set(&m, 0x0a490003u, 4, 0) == 0); /* learned updates */
    assert(fart_ipmap_lookup(&m, 0x0a490003u, 0) == 4);
    assert(fart_ipmap_lookup(&m, 0x0a4900ffu, 0x0a4900ffu) == FART_ADDR_BROADCAST);
    assert(fart_ipmap_lookup(&m, 0xe0000001u, 0) == FART_ADDR_BROADCAST);
    /* a neighbour leaves: learned entries go, static entries stay */
    assert(fart_ipmap_del_addr(&m, 4) == 1);
    assert(fart_ipmap_lookup(&m, 0x0a490003u, 0) == FART_ADDR_NONE);
    assert(fart_ipmap_del_addr(&m, 2) == 0);
    assert(fart_ipmap_lookup(&m, 0x0a490002u, 0) == 2);

    /* prefixes: the subnet behind a node; the longest prefix wins */
    fart_ipmap_init(&m);
    assert(fart_ipmap_set(&m, 0x0a490002u, 2, 0) == 0);            /* 10.73.0.2 */
    assert(fart_ipmap_set_prefix(&m, 0x0a490264u, 24, 2, 0, 1) == 0); /* 10.73.2.0/24 */
    assert(m.e[1].ipv4 == 0x0a490200u && m.e[1].len == 24 && m.e[1].is_route);
    assert(fart_ipmap_set_prefix(&m, 0x0a490000u, 16, 5, 1, 0) == 0); /* 10.73.0.0/16 */
    assert(fart_ipmap_set_prefix(&m, 0x0a490205u, 32, 6, 0, 1) == 0); /* one host */
    assert(fart_ipmap_set_prefix(&m, 0, 33, 6, 0, 1) == -1);
    assert(fart_ipmap_lookup(&m, 0x0a490264u, 0) == 2);     /* 10.73.2.100 */
    assert(fart_ipmap_lookup(&m, 0x0a490205u, 0) == 6);     /* /32 over /24 */
    assert(fart_ipmap_lookup(&m, 0x0a490364u, 0) == 5);     /* only the /16 */
    assert(fart_ipmap_lookup(&m, 0x0a4a0001u, 0) == FART_ADDR_NONE);
    /* the default route of a backhaul, peer = 0.0.0.0/0 N: the longer
     * entries keep their node, broadcasts stay broadcasts */
    assert(fart_ipmap_set_prefix(&m, 0, 0, 0x1234, 0, 1) == 0);
    assert(fart_ipmap_lookup(&m, 0x0a4a0001u, 0) == 0x1234);
    assert(fart_ipmap_lookup(&m, 0x2c000001u, 0) == 0x1234);  /* 44.0.0.1 */
    assert(fart_ipmap_lookup(&m, 0x0a490264u, 0) == 2);
    assert(fart_ipmap_lookup(&m, 0xffffffffu, 0) == FART_ADDR_BROADCAST);
    assert(fart_ipmap_del_prefix(&m, 0, 0) == 1);
    assert(fart_ipmap_set_prefix(&m, 0x0a490000u, 16, 7, 0, 1) == 0); /* static stays */
    assert(fart_ipmap_lookup(&m, 0x0a490364u, 0) == 5);
    assert(fart_ipmap_del_prefix(&m, 0x0a490000u, 16) == 0);
    assert(fart_ipmap_del_prefix(&m, 0x0a490000u, 24) == 0);
    assert(fart_ipmap_del_prefix(&m, 0x0a490299u, 24) == 1); /* host bits ignored */
    assert(fart_ipmap_lookup(&m, 0x0a490264u, 0) == 5);
    /* the node leaves: its address and its routes go */
    assert(fart_ipmap_set_prefix(&m, 0x0a490200u, 24, 2, 0, 1) == 0);
    assert(fart_ipmap_del_addr(&m, 2) == 2);
    assert(fart_ipmap_lookup(&m, 0x0a490002u, 0) == 5);
    /* a default route */
    assert(fart_ipmap_set_prefix(&m, 0, 0, 9, 0, 1) == 0);
    assert(fart_ipmap_lookup(&m, 0x08080808u, 0) == 9);

    for (uint32_t i = 0; i < FART_IPMAP_MAX; i++)
        fart_ipmap_set(&m, 0x0b000000u + i, (fart_addr_t)(10 + i), 0);
    assert(fart_ipmap_set(&m, 0x0c000000u, 1, 0) == -1);

    puts("ipmap: ok");
    return 0;
}
