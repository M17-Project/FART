/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Traffic class of an IP datagram for the MAC (enum fart_mac_class in
 * fart/mac.h). The IP adapter of fartd calls it for each datagram that
 * it reads from the TUN interface, before the header compression, so a
 * datagram sent with FART-HC has the class of its plain form.
 *
 * The class belongs to a flow, not to a datagram. Inside the queue of a
 * destination the MAC serves a higher class first, so two classes in one
 * flow would let later datagrams overtake earlier ones, and applications
 * that drop datagrams out of order (the netchan of Quake III, RTP
 * jitter buffers) would lose whole messages. A flow is:
 *   - IPv6 with a flow label other than 0: the addresses and the label
 *     (RFC 6437);
 *   - TCP and UDP otherwise: the addresses, the protocol and the ports;
 *   - other protocols (ICMP, ICMPv6, ...): the addresses and the
 *     protocol.
 * The first datagram of a flow decides its class, and the class stays
 * until the flow has been idle for FART_QOS_FLOW_IDLE_MS. The rules for
 * that first datagram, the first that fits wins:
 *   1. DSCP (RFC 4594, RFC 8622):
 *        CS6, CS7                       control
 *        EF, VOICE-ADMIT, CS5, CS4,
 *        AF41..AF43, CS3                interactive
 *        CS1, LE                        bulk
 *        AF11..AF13 (high-throughput)   best effort
 *      other values go on to the next rules.
 *   2. Network control: DHCP and DHCPv6, RIP, Babel, OLSR: control.
 *   3. DTN: TCPCL / UDPCL (port 4556) and LTP (port 1113): bulk.
 *   4. Interactive: ICMP and ICMPv6, DNS, NTP, unicast DNS-SD on the
 *      mDNS port 5353 (fartd drops IPv4 multicast and every IPv6
 *      multicast but all-nodes before the queue, so multicast mDNS
 *      never gets here), TCP to or from port 22 or 23, and UDP whose first
 *      datagram has at most FART_QOS_SMALL_UDP bytes (games, voice,
 *      RTP).
 *   5. Everything else: best effort.
 * Two kinds of datagrams have their own class, because no datagram of
 * their flow can wait in front of them: ICMPv6 neighbour discovery and
 * MLD are control, and a TCP SYN without payload in a best effort flow
 * is interactive (it opens the connection).
 *
 * The airtime share of the interactive class is capped. When it is above
 * qos_inter_share_pct of the MAC and other traffic waits behind it, in
 * the queues of this station or on the medium (fart_mac_qos_get()),
 * the table moves the interactive flow with the most bytes in the last
 * seconds to best effort, at most one flow per FART_QOS_DEMOTE_HOLD_MS.
 * A heavy flow that has the channel to itself keeps its class: the cap
 * protects other traffic, and there is none. Moving down never
 * reorders: the earlier datagrams wait in the higher class and leave
 * first.
 *
 * A demoted flow moves back to interactive when it has become sparse,
 * as a new flow of fq_codel (RFC 8290) gets its priority back: its own
 * airtime share stayed below FART_QOS_PROMOTE_PCT of the cap for
 * FART_QOS_PROMOTE_HOLD_MS. The share of a flow is the airtime of all
 * DATA frames of the station times the part of its bytes in the last
 * seconds. Between the two thresholds a flow keeps its class, so a flow
 * near the cap does not flap. Moving up could reorder, so it waits
 * until no best effort datagram of the flow is left in the MAC: the MAC
 * numbers its MSDUs, and the flow keeps the number of its last one.
 *
 * IP fragments after the first have no ports. They take the class of
 * the flow whose first fragment had the same identification, and are
 * best effort when there is none.
 *
 * The table has FART_QOS_FLOWS entries; a new flow takes a free or idle
 * entry of its set, or else the one used longest ago (counted in
 * `evicted`). It never allocates memory.
 */
#ifndef FART_QOS_H
#define FART_QOS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fart/mac.h"

/* IP datagram bytes up to which the first datagram of a UDP flow makes
 * it interactive */
#define FART_QOS_SMALL_UDP 300u
/* entries of the flow table, in sets of FART_QOS_FLOW_WAYS */
#define FART_QOS_FLOWS 256u
#define FART_QOS_FLOW_WAYS 8u
/* a flow without a datagram for this long ends */
#define FART_QOS_FLOW_IDLE_MS 30000u
/* at most one demotion per this time: the time constant of the airtime
 * share of the MAC, so that the share can follow the last one */
#define FART_QOS_DEMOTE_HOLD_MS 2000u
/* a demoted flow moves back after its airtime share stayed below this
 * percentage of the cap (qos_inter_share_pct) for this time: half of
 * the cap, for 2.5 time constants of the share */
#define FART_QOS_PROMOTE_PCT 50u
#define FART_QOS_PROMOTE_HOLD_MS 5000u

struct fart_qos_flow {
    uint8_t  src[16], dst[16];  /* IPv4: the first 4 bytes            */
    uint32_t id;                /* ports (source << 16 | destination),
                                   the IPv6 flow label, or 0          */
    uint32_t frag_id;           /* identification of the last
                                   fragmented datagram (frag)         */
    uint64_t seen_ms;           /* last datagram                      */
    double   bytes;             /* bytes, decayed with
                                   FART_QOS_DEMOTE_HOLD_MS            */
    uint64_t n;                 /* MSDU number of the last datagram
                                   (fart_mac_qos_info.next)           */
    uint64_t under_ms;          /* demoted: below the promotion share
                                   since then (under)                 */
    uint8_t  proto;             /* 0 for a flow label                 */
    uint8_t  kind;              /* what `id` is (qos.c)               */
    uint8_t  cls;
    bool     used, frag, v6;
    bool     demoted, under;
};

struct fart_qos_flows {
    struct fart_qos_flow f[FART_QOS_FLOWS];
    uint64_t demote_ms;         /* time of the last demotion          */
    bool     demoted_any;
    double   bytes;             /* of all flows, as fart_qos_flow.bytes */
    uint64_t bytes_ms;
    uint64_t created;           /* flows started                      */
    uint64_t evicted;           /* live flows pushed out of a full set */
    uint64_t demoted;           /* flows moved to best effort         */
    uint64_t promoted;          /* demoted flows moved back           */
};

/* Empty table. A zeroed struct is an empty table as well. */
void fart_qos_flows_init(struct fart_qos_flows *t);

/* True if the datagram `pkt` makes the queued datagram `old` useless: both
 * are plain TCP acknowledgements of one connection and `pkt` acknowledges
 * more. Plain: no data, no flag but ACK and PSH, no SACK, no IP fragment
 * and no ECN mark. A repeated acknowledgement is never useless, the sender
 * counts them. *flow is set if both belong to one TCP connection. */
bool fart_qos_ack_replaces(const uint8_t *pkt, size_t len,
                           const uint8_t *old, size_t old_len, bool *flow);

/* Class (enum fart_mac_class) of the IPv4 or IPv6 datagram `pkt` at the
 * time `now_ms` (any monotonic clock in ms). `mac`: the state of the
 * classes in the MAC (fart_mac_qos_get()), read right before the call;
 * NULL moves no flow. A datagram that is not IP, or too short, is best
 * effort. */
unsigned fart_qos_flows_class(struct fart_qos_flows *t, const uint8_t *pkt,
                              size_t len, uint64_t now_ms,
                              const struct fart_mac_qos_info *mac);

/* Flows that had a datagram in the last FART_QOS_FLOW_IDLE_MS. */
unsigned fart_qos_flows_active(const struct fart_qos_flows *t,
                               uint64_t now_ms);

/* Short name of a class: "control", "interactive", "best-effort",
 * "bulk". */
const char *fart_qos_class_name(unsigned cls);

#endif /* FART_QOS_H */
