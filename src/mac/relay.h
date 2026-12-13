/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Relay through the hotspot and COPE network coding (internal to the MAC).
 *
 * Relay
 * -----
 * A client sends an MSDU for another client of the same hotspot to the
 * hotspot, inside a relay header (payload type FART_PT_RELAY). The
 * hotspot puts the same bytes in its queue to the final destination. The
 * destination takes off the header and delivers the inner MSDU with the
 * originator as the source. The MSDU keeps its bytes on both hops, so
 * the originator knows exactly what the hotspot sends on the second hop.
 *
 * Relay header, 7 bytes, little-endian, in front of the inner MSDU:
 *
 *   off len field
 *    0   2  dst   final destination (a client of the hotspot)
 *    2   2  src   originator (the link source of the first hop)
 *    4   2  rid   relay id: counter of the originator, one per relayed
 *                 MSDU; names the MSDU in a CODED frame
 *    6   1  pt    payload type of the inner MSDU
 *    7   n  inner MSDU
 *
 * COPE (Katti et al., "XORs in the air", SIGCOMM 2006)
 * ----------------------------------------------------
 * The hotspot holds a relayed MSDU P1 for client R1 that came from R2,
 * and a relayed MSDU P2 for R2 that came from R1. It sends P1 XOR P2 in
 * one CODED frame to both. R1 knows P2 (it sent it) and gets P1 = X XOR
 * P2, R2 gets P2 the same way. Two exchanges then need three bursts in
 * place of four. Each client keeps a copy of the relayed MSDUs it sent
 * (the pool below). The hotspot codes only opportunistically: it never
 * waits for a partner.
 *
 * CODED frame (FART_FT_CODED), 24 bytes + payload, see mac_frame.h.
 */
#ifndef FART_MAC_RELAY_H
#define FART_MAC_RELAY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fart/iq.h"
#include "fart/mac.h"
#include "mac_frame.h"

#define FART_RELAY_HDR_LEN   7u
#define FART_CODED_HDR_LEN   24u
/* Relayed MSDUs that a client keeps for the decoding of CODED frames.
 * The partner of a CODED frame waited at most the MSDU lifetime in the
 * hotspot; a client sends at most a few hundred MSDUs in that time (the
 * hotspot drops many of them when it is the bottleneck). A miss costs
 * one ACK (the MSDU goes again as normal DATA). The relay id has 65536
 * values, so a hit in the pool is unique. */
#define FART_RELAY_POOL      256u

struct fart_relay_hdr {
    fart_addr_t dst, src;
    uint16_t rid;
    uint8_t  pt;
};

/* Write the relay header into buf (FART_RELAY_HDR_LEN bytes). */
void fart_relay_put_hdr(uint8_t *buf, const struct fart_relay_hdr *h);
/* Parse the relay header of a relayed MSDU. Returns 0, or -1 if the MSDU
 * is shorter than the header or an address is 0 or broadcast. */
int  fart_relay_parse(const uint8_t *msdu, size_t len,
                      struct fart_relay_hdr *h);

/* The header fields of a CODED frame behind the common header. Index 0
 * is the receiver in the dst field of the common header. */
struct fart_coded {
    fart_addr_t dst[2];      /* dst[0] = common header dst              */
    uint16_t seqctl[2];      /* of the native MSDU for dst[k]           */
    uint16_t len[2];         /* length of the native MSDU for dst[k]    */
    uint16_t key[2];         /* rid of the MSDU that dst[k] holds: the
                                native of the other receiver, which
                                dst[k] sent                             */
};

/* Build a CODED frame: common header `hdr` (its dst must be c->dst[0]),
 * the fields of `c` and the XOR of the two native MSDUs, the shorter one
 * padded with zeros. Returns the MPDU length, or 0 if cap is too small. */
size_t fart_coded_build(uint8_t *buf, size_t cap,
                        const struct fart_frame_hdr *hdr,
                        const struct fart_coded *c,
                        const uint8_t *n0, const uint8_t *n1);
/* Parse the CODED fields of an MPDU of `len` bytes (without the callsign
 * field). Returns 0 and fills *c, or -1 if the frame is malformed: too
 * short for the longer native, a length below the relay header, the two
 * receivers the same. */
int  fart_coded_parse(const uint8_t *mpdu, size_t len, struct fart_coded *c);
/* Decode the native MSDU k of a parsed CODED frame with `own`, the MSDU
 * that the receiver k holds (len[1-k] bytes). Writes len[k] bytes to
 * out. Returns 0, or -1 if `own` has the wrong length. */
int  fart_coded_decode(const uint8_t *mpdu, const struct fart_coded *c,
                       unsigned k, const uint8_t *own, size_t own_len,
                       uint8_t *out);

/* Pool of the relayed MSDUs that this station sent (the whole MSDU with
 * its relay header), by relay id. */
struct fart_relay_pool {
    struct {
        bool     used;
        uint16_t rid;
        fart_sample_t t;
        uint16_t len;
        uint8_t *data;
    } e[FART_RELAY_POOL];
    unsigned next;           /* the entry that is overwritten next      */
};

void fart_relay_pool_init(struct fart_relay_pool *p);
void fart_relay_pool_free(struct fart_relay_pool *p);
/* Keep a copy of `msdu` under `rid` (the oldest entry makes room).
 * Returns 0, or -1 without memory. */
int  fart_relay_pool_put(struct fart_relay_pool *p, uint16_t rid,
                         const uint8_t *msdu, size_t len, fart_sample_t t);
/* The MSDU with `rid` that is not older than max_age at `now`, or NULL. */
const uint8_t *fart_relay_pool_get(const struct fart_relay_pool *p,
                                   uint16_t rid, fart_sample_t now,
                                   fart_sample_t max_age, size_t *len);

#endif /* FART_MAC_RELAY_H */
