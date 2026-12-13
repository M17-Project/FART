/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Traffic flows of fart-macsim: games, ping, TCP bulk and mixes of
 * them, with the queue of the interface in front of each MAC as in
 * fartd (TUN queue of txqueuelen packets, the MAC holds tun_backlog).
 *
 * Every flow has a source and a destination station and a traffic
 * class (enum fart_mac_class). The MSDUs carry payload type TEST; their
 * first 32 bytes are the accounting of the simulator:
 *
 *    0  8  time the application made the packet (samples)
 *    8  4  sequence number of the flow
 *   12  1  flow index
 *   13  1  0 = data / echo request, 1 = TCP ACK / echo reply
 *   16  4  TCP ACK: highest sequence number received
 *   20  4  TCP ACK: loss events seen by the receiver
 *   24  8  TCP ACK: time of the segment that caused the ACK
 *
 * TCP is a model with the behaviour that matters on a slow link: a
 * window (slow start, then one segment per round trip), half the window
 * at a loss event (a gap in the sequence numbers at the receiver), a
 * retransmission timeout of max(1 s, SRTT + 4 RTTVAR), delayed ACKs
 * (every second segment or after 40 ms). Lost segments are not sent
 * again: the goodput counts the segments that arrived.
 */
#ifndef FART_MACSIM_FLOWS_H
#define FART_MACSIM_FLOWS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fart/mac.h"

#define MACSIM_MAX_FLOWS 16
#define MACSIM_FLOW_HDR  32u

enum macsim_flow_kind {
    MACSIM_FLOW_CBR = 0,   /* periodic, rate packets/s, +/- 5 % jitter */
    MACSIM_FLOW_POISSON,   /* Poisson, rate packets/s                  */
    MACSIM_FLOW_SAT,       /* saturated: 16 packets on the way         */
    MACSIM_FLOW_PING,      /* echo request every 1/rate s, the
                              destination answers; latency = RTT       */
    MACSIM_FLOW_TCP,       /* bulk TCP, rate = largest window (segments)*/
};

struct macsim_flow {
    char     name[24];
    enum macsim_flow_kind kind;
    int      src, dst;     /* station indices 0..n-1                  */
    size_t   len;          /* IP packet bytes (TCP: segment)          */
    double   rate;
    unsigned cls;          /* class of the data                       */
    unsigned ack_cls;      /* TCP ACK, echo reply                     */
    size_t   ack_len;      /* TCP ACK bytes (52), echo reply = len    */
    double   start_s, stop_s; /* stop 0 = to the end                  */
};

struct macsim_flow_result {
    uint64_t sent, delivered, lost_host; /* lost_host: TUN queue full  */
    double   goodput_bps;
    double   lat_mean_ms, lat_p50_ms, lat_p95_ms, lat_p99_ms, lat_max_ms;
    /* TCP */
    double   cwnd_mean;
    uint64_t rto, loss_events;
};

/* Parse "NAME:SRC>DST:KIND:LEN:RATE[:CLASS[:ACKCLASS]]", stations
 * numbered from 1, KIND cbr|poisson|sat|ping|tcp, CLASS c|i|e|b (control,
 * interactive, best effort, bulk). Returns 0 or -1. */
int macsim_flow_parse(const char *s, struct macsim_flow *f);

struct flowsim;
struct macsim_config;

/* host_queue: packets in the queue of the interface (0 = as fartd:
 * 1.5 s of full frames, 4 to 100). backlog: MSDUs the MAC holds
 * (0 = as fartd: max(2, agg_max_frames)). */
struct flowsim *flowsim_create(const struct macsim_config *c,
                               fart_mac_t *const *macs);
void flowsim_destroy(struct flowsim *f);
/* New packets up to `now`, and the queues of the interfaces to the MACs. */
void flowsim_tick(struct flowsim *f, fart_sample_t now);
/* An MSDU that station `rx` received. */
void flowsim_deliver(struct flowsim *f, int rx, fart_addr_t src, uint8_t pt,
                     const uint8_t *msdu, size_t len, fart_sample_t now);
void flowsim_results(const struct flowsim *f, double time_s,
                     struct macsim_flow_result *out);
uint64_t flowsim_host_drops(const struct flowsim *f);

#endif /* FART_MACSIM_FLOWS_H */
