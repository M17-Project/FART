/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The record rings of the shared region of the M33 front end (m33_shm.h):
 * each record of fart/fe_proto.h with its data, padded to 4 bytes, across
 * the end of the ring, read and written in aligned 32 bit words, because
 * the A55 maps the region as device memory. The firmware and the A55 use
 * the same code, each for the rings it writes and reads.
 */
#ifndef LINHT_M33_RING_H
#define LINHT_M33_RING_H

#include <stdint.h>

#include "fart/fe_proto.h"

/* Bytes that a record with len bytes of data takes in a ring. */
static inline uint32_t linht_m33_ring_need(uint32_t len)
{
    return FART_FE_PROTO_RECORD + ((len + 3u) & ~3u);
}

/*
 * The next record between *tail and head of a ring of size bytes (a
 * power of two): its FART_FE_PROTO_RECORD bytes into rec and its data
 * into data (cap bytes). Returns 1 and moves *tail past it, 0 when no
 * whole record is there yet, or -1 for a record of another version or
 * with more data than cap or the ring can hold.
 */
int linht_m33_ring_read(const volatile uint32_t *ring, uint32_t size, uint32_t head,
                        uint32_t *tail, uint8_t rec[FART_FE_PROTO_RECORD], uint8_t *data,
                        uint32_t cap, uint32_t *len);

/*
 * A record and its len bytes of data at *head, which then moves past it
 * (the caller publishes it). Returns 0, or -1 without a change when the
 * ring has no room for it before tail.
 */
int linht_m33_ring_write(volatile uint32_t *ring, uint32_t size, uint32_t *head,
                         uint32_t tail, const uint8_t rec[FART_FE_PROTO_RECORD],
                         const void *data, uint32_t len);

/* Bytes [pos, pos + n) of a ring, across its end; pos a multiple of 4. */
void linht_m33_ring_get(const volatile uint32_t *ring, uint32_t size, uint32_t pos,
                        void *dst, uint32_t n);

#endif
