/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The record rings of the M33 front end: see m33_ring.h. */
#include <string.h>

#include "m33_ring.h"

void linht_m33_ring_get(const volatile uint32_t *ring, uint32_t size, uint32_t pos,
                        void *dst, uint32_t n)
{
    uint8_t *d = dst;
    for (uint32_t i = 0; i < n; i += 4u) {
        uint32_t w = ring[((pos + i) & (size - 1u)) / 4u];
        memcpy(d + i, &w, n - i < 4u ? n - i : 4u);
    }
}

static void ring_put(volatile uint32_t *ring, uint32_t size, uint32_t pos, const void *src,
                     uint32_t n)
{
    const uint8_t *s = src;
    for (uint32_t i = 0; i < n; i += 4u) {
        uint32_t w = 0;
        memcpy(&w, s + i, n - i < 4u ? n - i : 4u);
        ring[((pos + i) & (size - 1u)) / 4u] = w;
    }
}

int linht_m33_ring_read(const volatile uint32_t *ring, uint32_t size, uint32_t head,
                        uint32_t *tail, uint8_t rec[FART_FE_PROTO_RECORD], uint8_t *data,
                        uint32_t cap, uint32_t *len)
{
    uint32_t n;
    if (head - *tail < FART_FE_PROTO_RECORD)
        return 0;
    linht_m33_ring_get(ring, size, *tail, rec, FART_FE_PROTO_RECORD);
    memcpy(&n, rec + 4, 4);
    if (rec[0] != FART_FE_PROTO_VERSION || n > cap || n > size - FART_FE_PROTO_RECORD)
        return -1;
    if (head - *tail < linht_m33_ring_need(n))
        return 0;
    linht_m33_ring_get(ring, size, *tail + FART_FE_PROTO_RECORD, data, n);
    *tail += linht_m33_ring_need(n);
    *len = n;
    return 1;
}

int linht_m33_ring_write(volatile uint32_t *ring, uint32_t size, uint32_t *head,
                         uint32_t tail, const uint8_t rec[FART_FE_PROTO_RECORD],
                         const void *data, uint32_t len)
{
    if (*head - tail + linht_m33_ring_need(len) > size)
        return -1;
    ring_put(ring, size, *head, rec, FART_FE_PROTO_RECORD);
    if (len)
        ring_put(ring, size, *head + FART_FE_PROTO_RECORD, data, len);
    *head += linht_m33_ring_need(len);
    return 0;
}
