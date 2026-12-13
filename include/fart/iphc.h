/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * FART-HC: stateless compression of the IPv4 and IPv6 headers on one
 * radio hop.
 *
 * IPv6 uses the IPHC encoding of RFC 6282 and its UDP next header
 * compression (Section 4.3.3) without changes: the 16-bit node address is
 * the short link-layer address, so the link-local address of a station is
 * fe80::ff:fe00:NNNN and leaves the frame completely. Context 0 is the
 * IPv6 prefix of the radio link (a /64).
 *
 * Two more contexts (context identifier extension, RFC 6282 Section
 * 3.1.2) belong to the unique local prefix of a callsign (fart/net.h).
 * They are not one prefix for the whole link: in the source field they
 * mean the prefix of the station that sent the frame, in the destination
 * field the prefix of the station that the frame goes to. Both ends
 * know both prefixes from the callsigns in the HELLO frames.
 *   context 1  the address of the station, PREFIX::1, all 128 bits:
 *              mode 11, no byte inline
 *   context 2  its first wired network, PREFIX:1::/64: mode 01, the
 *              interface identifier of the host inline (8 bytes)
 * A station uses them only towards a station that announced
 * FART_CAP_HC_ULA.
 *
 * IPv4 has no standard of this kind. FART_PT_IPV4_HC is a small twin of
 * IPHC, two base bytes and then the fields that are not left out:
 *
 *   byte 0   bit 7     TOS     0: zero, 1: one byte inline
 *            bit 6     ID      0: left out (only with DF, RFC 6864),
 *                              1: two bytes inline
 *            bit 5     DF      the DF flag
 *            bits 4-3  TTL     00 inline, 01 = 1, 10 = 64, 11 = 255
 *            bit 2     NH      1: UDP next header compression follows
 *                              (RFC 6282 Section 4.3.3), 0: protocol
 *                              byte inline
 *            bits 1-0  SRC     00 4 bytes inline, 01 last octet inline
 *                              (the other three of the receiver's
 *                              address), 10 reserved, 11 the address
 *                              that the MAC source announced in its
 *                              HELLO
 *   byte 1   bits 7-6  DST     00 4 bytes inline, 01 last octet inline,
 *                              10 the address of the receiver (the MAC
 *                              destination), 11 255.255.255.255
 *            bits 5-0  0       (a receiver drops other values)
 *
 *   inline, in this order: TOS, ID, TTL, protocol, source, destination,
 *   then the UDP header in the form of RFC 6282 or the rest of the
 *   datagram as it was.
 *
 * Both formats leave out the lengths (the MSDU has them) and the IPv4
 * header checksum (rebuilt). The UDP, TCP and ICMP checksums are always
 * carried: the receiver checks them after the decompression
 * (fart_ip_l4_check()). Datagrams with IPv4 options and IPv4 fragments
 * are not compressed. The compressor never makes a datagram longer: it
 * returns 0 and the caller sends the plain form.
 *
 * No state but the per-peer counter of the left-out IPv4 identification.
 * Everything else comes from the node addresses of the frame and from
 * what both stations already know: the IPv4 address of each neighbour
 * (HELLO) and the radio prefix.
 */
#ifndef FART_IPHC_H
#define FART_IPHC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fart/mac.h"

/* What the station knows about itself. */
struct fart_hc_ctx {
    fart_addr_t node;        /* own node address                          */
    uint32_t ipv4;           /* own IPv4 address, host order, 0 = none    */
    uint8_t  ipv4_prefix;    /* its prefix length                          */
    bool     ipv4_elide;     /* the compressor may leave out the own IPv4
                                source address: the neighbours know it
                                (it was announced long enough ago)        */
    bool     has_prefix6;    /* context 0                                  */
    uint8_t  prefix6[8];     /* upper 64 bits of the radio prefix          */
    /* Contexts 1 and 2. The peer is the other station of the hop: the
     * MAC destination for the compressor, the MAC source for the
     * decompressor. The caller sets its fields for each datagram. */
    bool     has_ula;        /* the prefix of the own callsign             */
    uint8_t  ula[6];
    bool     has_peer_ula;   /* the prefix of the callsign of the peer;
                                compressor: and the peer takes the
                                contexts (FART_CAP_HC_ULA)                 */
    uint8_t  peer_ula[6];
};

/* Errors of the decompressor. */
enum fart_hc_err {
    FART_HC_E_MALFORMED   = -1, /* short, reserved values, bad lengths   */
    FART_HC_E_UNSUPPORTED = -2, /* valid RFC 6282 that FART does not use */
    FART_HC_E_NOADDR      = -3, /* an address that this station can not
                                   rebuild (unknown neighbour, no own
                                   address, no context)                  */
    FART_HC_E_SPACE       = -4, /* the output buffer is too small        */
};

/* Longest header that the decompressor adds: 40 bytes of IPv6 + 8 of UDP
 * against 2 bytes at least of the compressed form. */
#define FART_HC_MAX_GROWTH 46u

/*
 * Compress one IPv4 or IPv6 datagram for the MAC destination dst_node
 * (FART_ADDR_BROADCAST for a broadcast). dst_ipv4 is the IPv4 address
 * that dst_node announced (0 = not known). Writes the compressed form to
 * out (cap >= len is always enough) and its payload type to *pt.
 * Returns its length, or 0 when the format cannot carry the datagram
 * (IPv4 options or fragments, IPv6 extension headers): then send it
 * plain. The compressed form is never longer than the datagram, so there
 * is no size test (worst case IPv6 with every field inline: 40 B = 40 B).
 */
size_t fart_hc_compress(const struct fart_hc_ctx *c, fart_addr_t dst_node,
                        uint32_t dst_ipv4, const uint8_t *pkt, size_t len,
                        uint8_t *out, size_t cap, uint8_t *pt);

/*
 * Rebuild the datagram of an MSDU of payload type pt (FART_PT_IPV4_HC or
 * FART_PT_IPV6_HC) from the MAC source src_node. The MAC destination is
 * this station (c->node). src_ipv4 is the IPv4 address that src_node
 * announced (0 = not known). *id is the counter of the left-out IPv4
 * identification of this neighbour. Returns the length of the datagram
 * in out, or an enum fart_hc_err. Reads only `len` bytes of `in` and
 * writes only `cap` bytes of `out`.
 */
long   fart_hc_decompress(const struct fart_hc_ctx *c, uint8_t pt,
                          fart_addr_t src_node, uint32_t src_ipv4,
                          uint16_t *id, const uint8_t *in, size_t len,
                          uint8_t *out, size_t cap);

/*
 * Transport checksum of a whole IPv4 or IPv6 datagram: UDP and TCP with
 * the pseudo-header, ICMP, ICMPv6. Returns 1 when it is good, 0 when it
 * is bad, -1 when there is nothing to check (another protocol, an IPv6
 * extension header, an IPv4 fragment, UDP over IPv4 without checksum, a
 * malformed datagram).
 */
int    fart_ip_l4_check(const uint8_t *pkt, size_t len);

#endif /* FART_IPHC_H */
