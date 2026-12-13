/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * IP addresses and the stations that may use them.
 *
 * The IP adapter maps an IP address to a node address (fart/net.h), and
 * most of the map comes from the air: the IPv4 address of a neighbour
 * from the IPV4 TLV of its HELLO, the unique local /48 from its
 * callsign. A received datagram goes to the kernel with the source
 * address that its sender wrote. The rules below say who may claim an
 * address and which source addresses a station may send, so that the
 * pin of a verified station (trust model in src/mac/mac.c) also covers
 * its IP addresses.
 *
 * Claims. A station claims an IPv4 address with the TLV of its HELLO.
 *
 *  1. Place. A claim is taken only for a unicast address in the IPv4
 *     subnet of the radio link of this station, or for one that a
 *     static entry or a route of the operator through the claimant
 *     covers. A station without an IPv4 address takes no claim. So no
 *     HELLO can draw the datagrams for an address behind the gateway
 *     (a DNS server, any host of the Internet) to its sender.
 *  2. What the operator or the hotspot assigned is not open to a claim,
 *     whatever the keys are: a static entry and a route of the
 *     operator with every address inside them, the address that this
 *     hotspot gave to a client and, at a client, the gateway that the
 *     ACCEPT named.
 *  3. An address that a verified station holds stays with it while its
 *     pin lives, that is while it is a neighbour, a client or the
 *     hotspot of this station. The claim of any other node address is
 *     refused, counted and logged.
 *     The station itself changes its address with its next signed
 *     HELLO, because rule 3 of the trust model lets only its own
 *     control frames come from its node address, and it keeps the
 *     address when it comes back with a new node address and the same
 *     key.
 *  4. A station that is not verified gets the address when nobody of
 *     rule 2 or 3 holds it, also from another station that is not
 *     verified. This is the open operation: without keys the last
 *     HELLO wins, and a verified station takes its address back from a
 *     station without a key with its next HELLO.
 *  5. A station has one announced IPv4 address. A new claim removes the
 *     entry of the old one.
 *
 * The unique local /48 follows from the callsign, and rule 1 of the
 * trust model already refuses the callsign of a verified key without
 * its signature. fd_ula_claim() keeps the same order in the map: the
 * prefix of a verified station moves only to a node address with the
 * pin of the same key.
 *
 * Source addresses. A datagram from the radio is dropped and counted
 * when its source address
 *
 *  - is an address of this station itself, or
 *  - is protected, no entry that contains it names the sender, and the
 *    sender is not the gateway of this station.
 *
 * A source address is protected when it belongs to a verified station
 * (its announced address, a prefix routed through it, its node address
 * inside an IPv6 address of the radio link), when a static entry or a
 * route of the operator covers it, or when this hotspot gave it to a
 * client or the ACCEPT named it as the gateway. A station through which
 * the operator routes a prefix may send every source address of that
 * prefix. The gateway forwards for others, so it may send any source
 * address but ours: this is the hotspot of a client and, for IPv6, the
 * node of [net] ipv6_gateway. A default route (length 0) owns no
 * address.
 *
 * An address that only a station without a pin announced is not
 * protected, so between stations without keys every datagram passes as
 * without these rules, also one that a third station forwards.
 *
 * What this does not give: DATA frames are not signed, so the check is
 * on the node address of the sender, and a forged DATA frame with the
 * node address of a verified station passes it as it passes the MAC.
 * The claim rules keep the datagrams for a verified station on their
 * way to it. The source check only stops a station that sends from its
 * own node address with the IP address of a protected one.
 *
 * A hotspot is stricter, because it knows what each of its clients may
 * send and forwards their datagrams to the uplink: a client sends only
 * an address that an entry gives to it (its lease, the address of its
 * HELLO, the /48 of its callsign, the prefix that the hotspot gave to
 * it, a static entry or a route of the operator through it), or an
 * IPv6 address of the radio link with its own node address. Every
 * other source is dropped, also one that nobody holds. A client that
 * routes a network of its own needs a static entry ([net] peer) for it
 * at the hotspot, and for the way back a kernel route into the radio
 * interface, which the static entry does not add. A route of fartctl
 * route add ends with the neighbour entry of its station, a static
 * entry stays for the return of the client. The entry names a node
 * address, not a key, so at an open hotspot a station that joins on
 * that node address while the client is away may send from it.
 *
 * No station code here, so that the tests can use it.
 */
#ifndef FARTD_IPBIND_H
#define FARTD_IPBIND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fart/net.h"

/* What the rules need to know of the station. */
struct fd_ipbind {
    struct fart_ipmap  *ip4;
    struct fart_ip6map *ip6;
    const uint8_t *prefix6;     /* /64 of the radio link, NULL = none     */
    fart_addr_t    own_addr;    /* node address of this station           */
    uint32_t       own_ip;      /* its IPv4 address, 0 = none             */
    uint8_t        own_prefix;  /* prefix length of the radio subnet      */
    const uint8_t *own_ula;     /* its unique local /48, NULL = none      */
    /* The gateway forwards for others: the hotspot of this client and,
     * for IPv6, the node of [net] ipv6_gateway. FART_ADDR_NONE = none. */
    fart_addr_t    gateway4, gateway6;
    /* This station is a hotspot, and every sender is one of its
     * clients. */
    bool           hotspot;
    /* The node address holds the pin of a verified station. */
    bool        (*verified)(void *user, fart_addr_t addr);
    /* Both node addresses hold the pin of one key: one station. */
    bool        (*same_key)(void *user, fart_addr_t a, fart_addr_t b);
    /* The station that this hotspot gave the IPv4 address to, at a
     * client the hotspot for the address of the gateway, or
     * FART_ADDR_NONE. */
    fart_addr_t (*assigned)(void *user, uint32_t ip);
    /* At a hotspot the client whose delegated IPv6 prefix holds the
     * address, else FART_ADDR_NONE. */
    fart_addr_t (*assigned6)(void *user, const uint8_t a[16]);
    void *user;
};

enum fd_ip_claim {
    FD_CLAIM_KNOWN,     /* the map has it already                         */
    FD_CLAIM_STORED,    /* new entry, or taken from a station that is
                           not verified (*holder, else FART_ADDR_NONE)    */
    FD_CLAIM_FULL,      /* allowed, but the map is full                   */
    /* refused, the map did not change: */
    FD_CLAIM_NONE,      /* 0.0.0.0 is no address                          */
    FD_CLAIM_OUTSIDE,   /* not a unicast address of the radio subnet, and
                           no route of the operator through the claimant  */
    FD_CLAIM_OWN,       /* the address of this station                    */
    FD_CLAIM_FIXED,     /* a static entry or a route of the operator has
                           the address, or a prefix around it through
                           another station                                */
    FD_CLAIM_ASSIGNED,  /* lease of another client, or the gateway        */
    FD_CLAIM_VERIFIED,  /* a verified station holds it                    */
};

/* The station `addr` announces the IPv4 address `ip` (host byte order).
 * *holder is the station that had or keeps the address. */
enum fd_ip_claim fd_ip4_claim(const struct fd_ipbind *b, uint32_t ip,
                              fart_addr_t addr, fart_addr_t *holder);
static inline bool fd_ip_claim_ok(enum fd_ip_claim c)
{
    return c == FD_CLAIM_KNOWN || c == FD_CLAIM_STORED;
}

/* The station `addr` has the callsign of the unique local /48 `ula`.
 * Returns the same values. FD_CLAIM_STORED with *holder FART_ADDR_NONE
 * is a new prefix: the caller adds the kernel route. */
enum fd_ip_claim fd_ula_claim(const struct fd_ipbind *b,
                              const uint8_t ula[16], fart_addr_t addr,
                              fart_addr_t *holder);

/* May the IPv4 or IPv6 datagram that came from the node address `src`
 * go to the kernel with its source address? */
bool fd_ip_src_ok(const struct fd_ipbind *b, fart_addr_t src,
                  const uint8_t *pkt, size_t len);

/* Do the IPv4 subnets a/la and b/lb (host byte order, prefix lengths
 * 0..32) have an address in common? */
static inline bool fd_ip4_overlap(uint32_t a, uint8_t la, uint32_t b,
                                  uint8_t lb)
{
    uint8_t l = la < lb ? la : lb;

    return l == 0 || ((a ^ b) >> (32 - l)) == 0;
}

#endif /* FARTD_IPBIND_H */
