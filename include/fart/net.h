/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * IP adapter: the IP -> node address maps. The TUN interface itself
 * belongs to fartd (src/daemon/tun.c).
 *
 * radio0 is a TUN (layer 3) interface. There is no ARP and no neighbour
 * discovery on the radio link. The station learns the IPv4 address of
 * each neighbour from its HELLO frames (MAC neighbour callback) or from
 * a static entry in the config. An IPv6 address of the radio link
 * carries the node address in its interface identifier
 * (0000:00ff:fe00:NNNN, RFC 6282 Section 3.2.2 and RFC 4944 Section 6),
 * so the node address follows from the IPv6 address itself.
 */
#ifndef FART_NET_H
#define FART_NET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fart/mac.h"

/* Destination IPv4 address (host byte order) of an IPv4 packet, 0 if the
 * packet is not a valid IPv4 header. */
uint32_t fart_ipv4_dst(const uint8_t *pkt, size_t len);

/* IPv4 -> node address table: one address (len 32) or a prefix that a
 * node routes (for example the subnet of the hosts behind it). Small,
 * linear, fixed size; the longest prefix wins. */
#define FART_IPMAP_MAX 64

struct fart_ipmap_entry {
    uint32_t    ipv4;     /* host byte order, the host bits are zero */
    uint8_t     len;      /* prefix length, 0..32 */
    fart_addr_t addr;
    uint8_t     is_static;
    uint8_t     is_route; /* added at run time ("route add"): learned,
                             but not from a HELLO */
};

struct fart_ipmap {
    struct fart_ipmap_entry e[FART_IPMAP_MAX];
    size_t n;
};

void        fart_ipmap_init(struct fart_ipmap *m);
/* Insert or update one address (len 32). A static entry is never
 * replaced by a learned one. Returns 0, or -1 when the table is full. */
int         fart_ipmap_set(struct fart_ipmap *m, uint32_t ipv4,
                           fart_addr_t addr, int is_static);
/* The same for a prefix (the host bits of net are cleared). is_route
 * marks a learned entry that was added at run time. Returns 0, or -1
 * when the table is full or len is above 32. */
int         fart_ipmap_set_prefix(struct fart_ipmap *m, uint32_t net,
                                  uint8_t len, fart_addr_t addr,
                                  int is_static, int is_route);
/* Remove the entry of exactly this prefix, if it is not static. Returns
 * 1 when one was removed. */
int         fart_ipmap_del_prefix(struct fart_ipmap *m, uint32_t net,
                                  uint8_t len);
/* Node address for `ipv4`: the entry with the longest prefix that
 * contains it. Returns FART_ADDR_NONE if unknown. Limited
 * broadcast (255.255.255.255) and the subnet broadcast given in
 * `bcast` map to FART_ADDR_BROADCAST. */
fart_addr_t fart_ipmap_lookup(const struct fart_ipmap *m, uint32_t ipv4,
                              uint32_t bcast);
/* Remove the learned entries of a node address (the neighbour left or
 * timed out). Static entries stay. Returns the number removed. */
size_t      fart_ipmap_del_addr(struct fart_ipmap *m, fart_addr_t addr);

/* ------------------------------------------------------------ IPv6 */

/* Destination IPv6 address of an IPv6 packet: copies it to dst and
 * returns 0, or -1 if the packet is not a valid IPv6 header. */
int         fart_ipv6_dst(const uint8_t *pkt, size_t len, uint8_t dst[16]);

/* The interface identifier that a node address gives: the last 64 bits
 * 0000:00ff:fe00:NNNN. fart_ip6_from_node() writes prefix (8 bytes, the
 * upper 64 bits) + that identifier. */
void        fart_ip6_from_node(const uint8_t prefix[8], fart_addr_t node,
                               uint8_t out[16]);
/* The node address in the interface identifier of `a`, or FART_ADDR_NONE
 * when the identifier does not have the form 0000:00ff:fe00:NNNN or NNNN
 * is 0 or 0xFFFF. */
fart_addr_t fart_ip6_iid_node(const uint8_t a[16]);
/* fe80::/64 */
int         fart_ip6_is_linklocal(const uint8_t a[16]);

/* ICMPv6 messages of neighbour discovery and multicast listener
 * discovery (RS, RA, NS, NA, redirect, MLDv1 and MLDv2). On a layer-3
 * radio link without link-layer addresses they have no use and cost
 * airtime: the adapter does not send them. Walks at most one hop-by-hop
 * options header (MLD has one). Returns 1 for such a message. */
int         fart_ip6_is_nd(const uint8_t *pkt, size_t len);

/* Static and learned IPv6 prefixes -> node address: the static entries
 * of the configuration (/128 for one host) and, on a hotspot, the
 * prefixes that it gave to its clients. Longest prefix wins. */
#define FART_IP6MAP_MAX 64
struct fart_ip6map_entry {
    uint8_t     prefix[16];
    uint8_t     len;      /* prefix length, 0..128 */
    fart_addr_t addr;
    uint8_t     is_static;
    uint8_t     is_route; /* added at run time ("route add") */
};
struct fart_ip6map {
    struct fart_ip6map_entry e[FART_IP6MAP_MAX];
    size_t n;
};
void        fart_ip6map_init(struct fart_ip6map *m);
/* Insert or update (same prefix and length). A static entry is never
 * replaced by a learned one. Returns 0, or -1 when the table is full or
 * the length is above 128. */
int         fart_ip6map_set(struct fart_ip6map *m, const uint8_t prefix[16],
                            uint8_t len, fart_addr_t addr, int is_static);
/* The same with the run time mark (see fart_ipmap_set_prefix). */
int         fart_ip6map_set_route(struct fart_ip6map *m,
                                  const uint8_t prefix[16], uint8_t len,
                                  fart_addr_t addr, int is_static,
                                  int is_route);
/* Remove the entry of exactly this prefix, if it is not static. Returns
 * 1 when one was removed. */
int         fart_ip6map_del_prefix(struct fart_ip6map *m,
                                   const uint8_t prefix[16], uint8_t len);
size_t      fart_ip6map_del_addr(struct fart_ip6map *m, fart_addr_t addr);

/* Where an IPv6 datagram goes on the radio link. */
enum fart_ip6_route {
    FART_IP6_NODE,       /* *node is the node address                    */
    FART_IP6_BROADCAST,  /* all-nodes multicast: MAC broadcast           */
    FART_IP6_MULTICAST,  /* other multicast: not sent                    */
    FART_IP6_UNKNOWN,    /* no rule: the caller tries its gateway        */
};
/*
 * Map an IPv6 destination to a node address. In this order:
 *   1. the all-nodes addresses ff01::1 and ff02::1 -> broadcast, any
 *      other multicast -> FART_IP6_MULTICAST;
 *   2. the map m (static entries, prefixes of hotspot clients);
 *   3. a link-local address, or an address in the on-link prefix
 *      `prefix64` (NULL = none), with the identifier of a node address
 *      -> that node.
 * Anything else is FART_IP6_UNKNOWN. m may be NULL.
 */
enum fart_ip6_route fart_ip6_route(const struct fart_ip6map *m,
                                   const uint8_t *prefix64,
                                   const uint8_t dst[16], fart_addr_t *node);

/* ------------------------------------------- station ULA (RFC 4193) */

/* SHA-256 (FIPS 180-4) of msg. */
void        fart_sha256(const uint8_t *msg, size_t len, uint8_t out[32]);

/*
 * The unique local prefix of a station: fdGG:GGGG:GGGG::/48, where the
 * 40-bit global ID GG is the start of
 *     SHA-256("FART-ULA-1:" + callsign)
 * with the callsign in upper case, with its SSID, without blanks
 * ("N0CALL-1"). Every station that hears the callsign of a neighbour
 * (HELLO, BEACON, JOIN) computes the same prefix, so it never goes on
 * air. Writes the /48 (the other 80 bits zero) to prefix. Returns 0, or
 * -1 for an empty or too long callsign and for a character outside
 * A-Z, 0-9, '-', '/' and '.' (lower case counts as upper case): a blank
 * is refused and not skipped, so no second spelling of a callsign gives
 * the prefix of another station.
 *
 * Inside the /48: subnet 0 holds the station itself (interface
 * identifier 1), the subnets 1.. are the networks behind it (the first
 * wired network is subnet 1, the station is ::1 there too).
 */
#define FART_ULA_TAG          "FART-ULA-1:"
#define FART_ULA_CALLSIGN_MAX 16u
#define FART_ULA_LEN          48u
#define FART_ULA_SUBNET_SELF  0u
#define FART_ULA_SUBNET_LAN   1u
int         fart_ula_from_callsign(const char *callsign, uint8_t prefix[16]);
/* The address with this subnet and interface identifier in the /48. */
void        fart_ula_subnet(const uint8_t ula[16], uint16_t subnet,
                            uint64_t iid, uint8_t out[16]);
/* fc00::/7 */
int         fart_ip6_is_ula(const uint8_t a[16]);

/* ------------------------------- router advertisement (RFC 4861) */

/*
 * The router advertisement that a station sends to the wired network
 * behind it (never to the radio link). Prefix information options for
 * address autoconfiguration, route information options (RFC 4191) for
 * the prefixes that are reached through the station, the MTU and the
 * link-layer address of the station.
 */
#define FART_RA_PREFIX_MAX 4u
#define FART_RA_ROUTE_MAX  4u
#define FART_RA_MAX_LEN    (16u + 8u + 8u + 32u * FART_RA_PREFIX_MAX + \
                            24u * FART_RA_ROUTE_MAX)
struct fart_ra_prefix {
    uint8_t  prefix[16];
    uint8_t  len;
    uint32_t valid_s, preferred_s;   /* preferred 0: deprecated */
};
struct fart_ra_route {
    uint8_t  prefix[16];
    uint8_t  len;
    uint32_t lifetime_s;             /* 0: the route is withdrawn */
    bool     low_preference;
};
struct fart_ra {
    uint8_t  hop_limit;
    uint16_t router_lifetime_s;      /* 0: not a default router */
    bool     low_preference;         /* of the default route */
    bool     has_lladdr;
    uint8_t  lladdr[6];
    uint32_t mtu;                    /* 0: no MTU option */
    unsigned nprefix, nroute;
    struct fart_ra_prefix prefix[FART_RA_PREFIX_MAX];
    struct fart_ra_route route[FART_RA_ROUTE_MAX];
};
/* Build the ICMPv6 message (type 134, checksum field 0: the kernel
 * fills it in on a raw ICMPv6 socket). cap must be FART_RA_MAX_LEN or
 * more. Returns the length, or 0 for too many options or a small
 * buffer. */
size_t      fart_ra_build(const struct fart_ra *ra, uint8_t *out, size_t cap);
/* Read such a message back (tests, monitoring). 0, or -1 if malformed. */
int         fart_ra_parse(const uint8_t *msg, size_t len, struct fart_ra *ra);
/* The ICMPv6 message is a router solicitation. */
int         fart_icmp6_is_rs(const uint8_t *msg, size_t len);

#endif /* FART_NET_H */
