/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The record rings of the M33 front end on a simulated region: records
 * written with linht_m33_ring_write() (record, data padded to 4 bytes,
 * across the end of the ring) come out of linht_m33_ring_read()
 * unchanged and in order, an incomplete record stays in the ring, a full
 * ring refuses a record, and a broken record is refused. Also the offsets
 * of the status page that the kernel module reads.
 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fart/fe_proto.h"
#include "m33_ring.h"
#include "m33_shm.h"

_Static_assert(offsetof(struct linht_m33_status, magic) == 0x00, "kmod reads magic at 0x00");
_Static_assert(offsetof(struct linht_m33_status, state) == 0x0c, "kmod reads state at 0x0c");
_Static_assert(offsetof(struct linht_m33_status, frames) == 0x10, "kmod reads frames at 0x10");

#define SIZE LINHT_M33_UP_SIZE

static uint32_t *ring;
static uint32_t head;

static int write_event(uint32_t tail, uint32_t seq, uint32_t len)
{
    struct fart_fe_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = FART_FE_EV_SOFT;
    ev.burst = seq / 3u;
    ev.index = 1000u * seq;
    uint8_t rec[FART_FE_PROTO_RECORD], data[4096];
    for (uint32_t i = 0; i < len; i++)
        data[i] = (uint8_t)(seq * 7u + i);
    fart_fe_proto_encode(&ev, seq, len, rec);
    return linht_m33_ring_write(ring, SIZE, &head, tail, rec, data, len);
}

/* The next record; 1 when it is the event seq, 0 for none, -1 else */
static int read_event(uint32_t h, uint32_t *tail, uint32_t seq, uint8_t *buf)
{
    uint8_t rec[FART_FE_PROTO_RECORD];
    uint32_t len;
    int rc = linht_m33_ring_read(ring, SIZE, h, tail, rec, buf, SIZE, &len);
    if (rc != 1)
        return rc;
    struct fart_fe_event ev;
    uint32_t s, n;
    if (fart_fe_proto_decode(rec, &ev, &s, &n) != 0 || n != len || s != seq ||
        ev.index != 1000u * seq || len != (seq * 37u) % 1500u)
        return -1;
    for (uint32_t i = 0; i < len; i++)
        if (buf[i] != (uint8_t)(seq * 7u + i))
            return -1;
    return 1;
}

int main(void)
{
    ring = calloc(SIZE / 4u, 4);
    uint8_t *buf = malloc(SIZE);
    if (!ring || !buf)
        return 1;
    /* Start just before the end of the ring and wrap it, with the byte
     * counts near their own wrap at 2^32. */
    head = 0u - 3u * SIZE / 2u - 4096u;
    uint32_t tail = head, seq = 0, got = 0;
    for (int round = 0; round < 200; round++) {
        while (write_event(tail, seq, (seq * 37u) % 1500u) == 0)
            seq++;
        if (SIZE - (head - tail) >= linht_m33_ring_need((seq * 37u) % 1500u)) {
            fprintf(stderr, "round %d: a record refused with room in the ring\n", round);
            return 1;
        }
        /* the last record is not complete yet: the reader sees a head in its data */
        uint32_t partial = head - 4u;
        int rc;
        while ((rc = read_event(partial, &tail, got, buf)) == 1)
            got++;
        if (rc != 0 || got != seq - 1u) {
            fprintf(stderr, "round %d: %u of %u records, rc %d\n", round, got, seq, rc);
            return 1;
        }
        if (read_event(head, &tail, got, buf) != 1 || tail != head) {
            fprintf(stderr, "round %d: last record not read\n", round);
            return 1;
        }
        got++;
    }
    /* a record of another version */
    if (write_event(tail, seq, 8) != 0)
        return 1;
    ring[((head - FART_FE_PROTO_RECORD - 8u) % SIZE) / 4u] ^= 0xffu;
    if (read_event(head, &tail, seq, buf) != -1) {
        fprintf(stderr, "broken record not refused\n");
        return 1;
    }
    printf("m33_ring: %u records through the ring\n", got);
    free(ring);
    free(buf);
    return 0;
}
