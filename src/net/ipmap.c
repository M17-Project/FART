/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <string.h>

#include "fart/net.h"

uint32_t fart_ipv4_dst(const uint8_t *pkt, size_t len)
{
    if (len < 20 || (pkt[0] >> 4) != 4 || (size_t)(pkt[0] & 0x0f) * 4 > len)
        return 0;
    return ((uint32_t)pkt[16] << 24) | ((uint32_t)pkt[17] << 16) |
           ((uint32_t)pkt[18] << 8) | pkt[19];
}

static uint32_t mask4(uint8_t len)
{
    return len == 0 ? 0 : 0xffffffffu << (32u - len);
}

void fart_ipmap_init(struct fart_ipmap *m)
{
    memset(m, 0, sizeof(*m));
}

int fart_ipmap_set_prefix(struct fart_ipmap *m, uint32_t net, uint8_t len,
                          fart_addr_t addr, int is_static, int is_route)
{
    if (len > 32)
        return -1;
    net &= mask4(len);
    for (size_t i = 0; i < m->n; i++) {
        if (m->e[i].ipv4 != net || m->e[i].len != len)
            continue;
        if (m->e[i].is_static && !is_static)
            return 0;
        m->e[i].addr = addr;
        m->e[i].is_static = (uint8_t)(is_static != 0);
        m->e[i].is_route = (uint8_t)(!is_static && is_route);
        return 0;
    }
    if (m->n >= FART_IPMAP_MAX)
        return -1;
    m->e[m->n].ipv4 = net;
    m->e[m->n].len = len;
    m->e[m->n].addr = addr;
    m->e[m->n].is_static = (uint8_t)(is_static != 0);
    m->e[m->n].is_route = (uint8_t)(!is_static && is_route);
    m->n++;
    return 0;
}

int fart_ipmap_set(struct fart_ipmap *m, uint32_t ipv4, fart_addr_t addr,
                   int is_static)
{
    return fart_ipmap_set_prefix(m, ipv4, 32, addr, is_static, 0);
}

int fart_ipmap_del_prefix(struct fart_ipmap *m, uint32_t net, uint8_t len)
{
    net &= mask4(len);
    for (size_t i = 0; i < m->n; i++) {
        if (m->e[i].ipv4 != net || m->e[i].len != len || m->e[i].is_static)
            continue;
        m->e[i] = m->e[--m->n];
        return 1;
    }
    return 0;
}

fart_addr_t fart_ipmap_lookup(const struct fart_ipmap *m, uint32_t ipv4,
                              uint32_t bcast)
{
    const struct fart_ipmap_entry *best = NULL;

    if (ipv4 == 0xffffffffu || (bcast && ipv4 == bcast) ||
        (ipv4 >> 28) == 0xe) /* multicast goes as link broadcast */
        return FART_ADDR_BROADCAST;
    for (size_t i = 0; i < m->n; i++)
        if ((ipv4 & mask4(m->e[i].len)) == m->e[i].ipv4 &&
            (!best || m->e[i].len > best->len))
            best = &m->e[i];
    return best ? best->addr : FART_ADDR_NONE;
}

size_t fart_ipmap_del_addr(struct fart_ipmap *m, fart_addr_t addr)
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
