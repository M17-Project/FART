/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Frame-level multi-station MAC simulator.
 *
 * N MAC instances (the real code from src/mac) share an abstract medium.
 * The medium moves in blocks, like fart-channeld: a burst that a MAC
 * starts in the tick at time T is on air from T and the other stations
 * see it in their next tick. The simulator does not modulate samples.
 * A frame arrives at a receiver if
 *   - the receiver can hear the sender (reachability matrix),
 *   - no other burst that the receiver can hear overlaps it,
 *   - the receiver did not transmit during the frame (half-duplex),
 *   - the random frame loss does not hit.
 * The airtime comes from a symbol-count model of the PHY.
 *
 * Everything is deterministic for a given seed.
 */
#ifndef FART_MACSIM_H
#define FART_MACSIM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fart/mac.h"
#include "flows.h"

#define MACSIM_MAX_STATIONS 32

/* Content of the simulated MSDUs. The first 12 bytes of the test data
 * (enqueue time, sequence number) are the accounting of the simulator;
 * with an IP payload they follow the IP and ICMP / UDP headers. */
enum macsim_payload {
    MACSIM_PAYLOAD_TEST = 0, /* payload type TEST, filler bytes         */
    MACSIM_PAYLOAD_ICMP,     /* IPv4 ICMP echo request, 10.73.0.N       */
    MACSIM_PAYLOAD_UDP,      /* IPv4 UDP datagram to port 9 (discard)   */
};
/* IPv4 and ICMP / UDP header bytes in front of the test data. */
#define MACSIM_IP_HDR_LEN 28u

/* One burst as seen by one station, for a frame monitor (see
 * frame_fn). The simulator works on frames, so it has no RSSI, SNR,
 * EVM or CFO. A bad frame (overlap) carries the bytes that were sent:
 * the simulator has no bit errors. */
struct macsim_frame {
    int      station;           /* index of the station, 0..n-1          */
    bool     tx;                /* true: the station sent it             */
    bool     crc_ok;            /* RX: false = collision or loss         */
    fart_sample_t t0, t1;       /* burst on air in [t0, t1)              */
    fart_sample_t now;          /* TX: t0; RX: time the PHY hands it on  */
    const uint8_t *mpdu;
    size_t   len;
};

enum macsim_traffic {
    MACSIM_TRAFFIC_RING = 0, /* station i sends to station i+1          */
    MACSIM_TRAFFIC_SINK,     /* stations 1..n-1 send to station 0       */
    MACSIM_TRAFFIC_BCAST,    /* all stations send broadcast             */
};

struct macsim_config {
    int      n;                 /* stations                              */
    uint32_t sample_rate;       /* samples per second                    */
    uint32_t block;             /* samples per block (tick period)       */
    /* PHY airtime model: (overhead_syms + 8 * len) * sps samples */
    uint32_t sps;               /* samples per symbol, 1 bit per symbol  */
    uint32_t overhead_syms;     /* preamble + PHY header + CRC + tail    */
    size_t   max_mpdu;
    /* Optional: exact airtime of the real PHY (samples for an MPDU of
     * `len` bytes). When set, it replaces the symbol-count model. */
    size_t (*airtime_fn)(void *user, size_t len);
    void    *airtime_user;
    uint64_t seed;
    double   duration_s;        /* simulated time                        */
    double   warmup_s;          /* not counted in the results            */
    size_t   msdu_len;          /* bytes, >= 12                          */
    double   load_pps;          /* MSDUs per second per source, Poisson;
                                   0 = saturated (always one waiting)   */
    enum macsim_traffic traffic;
    double   loss;              /* frame loss probability per receiver   */
    bool     no_rx_bad;         /* do not report bad frames to the MAC   */
    uint32_t rx_latency_blocks; /* extra blocks before fart_mac_rx()     */
    uint32_t tx_delay;          /* samples from the tick in which a MAC
                                   starts a burst to its first sample on
                                   air (the turnaround of a real radio)  */
    uint32_t cca_blocks;        /* the carrier sense of a station reports
                                   a burst this many blocks later (the
                                   whole blocks its energy detector
                                   needs)                                */
    uint32_t cca_tail;          /* samples: the carrier sense of a station
                                   still reports a burst this long after
                                   its end (the transmitter of the sender
                                   stays keyed, its filters ring). Such
                                   a block is busy, and the frame of the
                                   burst may be with the MAC already     */
    double   tx_late;           /* share of the bursts that are on air one
                                   block later than tx_delay (a radio
                                   whose transmitter starts late now and
                                   then)                                 */
    bool     tick_phase;        /* each station has its own block phase,
                                   as radios that are not synchronised;
                                   false: all ticks at the same time     */
    struct fart_mac_config mac; /* template; addr, seed, rate are set by
                                   the simulator                         */
    enum macsim_payload payload;
    /* Optional frame monitor: called for each burst a station sends and
     * for each burst a station receives, good or bad. A burst that a
     * receiver could not even detect (it was locked on another burst or
     * it was transmitting) gives no RX call. */
    void   (*frame_fn)(void *user, const struct macsim_frame *f);
    void    *frame_user;
    /* Hotspot mode: station 1 is a hotspot (network "SIM-NET", IPv4
     * 10.73.0.1/24, pool from 10.73.0.10, IPv6 pool fd00:73::/48 with a
     * /64 per client, ipn nodes from 7300, dtn names in "sim.test"), the
     * other stations are clients that ask for everything. All stations
     * sign their control frames with Ed25519 keys from fixed seeds and
     * the network is closed (FART_MAC_AUTH_REQUIRE). Traffic: each
     * client sends to the hotspot while it has a lease. Station 2 sends
     * LEAVE one second before the end. role, auth_* and pool of `mac`
     * are set by the simulator. */
    bool     hotspot;
    /* Hotspot mode: the key of the last station is not in the known-keys
     * database, so the hotspot answers its JOIN with REJECT. */
    bool     hotspot_outsider;
    /* Stations on different PHY profiles of one group (responses on
     * the data profile, FART_MAC_F_RESP_PROFILE). profile[i] is the
     * profile of station i, 0 = base_profile. airtime_profile_fn gives
     * the airtime of a profile, 0 = not of the group. Without the
     * function all stations use airtime_fn or the model. flags_off[i]:
     * FART_MAC_F_* bits that station i does not have (an older
     * station). */
    uint8_t  base_profile;
    uint8_t  profile[MACSIM_MAX_STATIONS];
    size_t (*airtime_profile_fn)(void *user, uint8_t profile, size_t len);
    void    *airtime_profile_user;
    uint32_t flags_off[MACSIM_MAX_STATIONS];
    /* reach[a][b] != 0: station b hears station a. */
    uint8_t  reach[MACSIM_MAX_STATIONS][MACSIM_MAX_STATIONS];
    /* Flows (flows.h) in place of the traffic above: nflows > 0. The
     * queue of the interface and the backlog of the MAC as in fartd,
     * 0 = the values of fartd. */
    int      nflows;
    struct macsim_flow flow[MACSIM_MAX_FLOWS];
    size_t   host_queue;
    size_t   mac_backlog;
};

struct macsim_station_result {
    uint64_t msdu_delivered;    /* MSDUs of this source that arrived     */
    uint64_t bytes_delivered;
    double   goodput_bps;
    double   latency_mean_ms;
    double   latency_max_ms;
    struct fart_mac_stats mac;  /* counters of the whole run             */
};

struct macsim_result {
    int      n;
    double   time_s;            /* measured interval                     */
    double   goodput_bps;       /* sum over the sources                  */
    double   jain;              /* Jain fairness index of the goodput    */
    uint64_t attempts;          /* channel accesses: RTS bursts,
                                   BLOCK_ACK_REQ bursts, unicast DATA
                                   bursts without RTS and the first DATA
                                   burst of an aggregate                 */
    uint64_t collisions;        /* of these, lost by overlap or
                                   half-duplex at the destination        */
    double   collision_prob;
    double   latency_mean_ms, latency_p95_ms, latency_max_ms;
    uint64_t msdu_delivered, msdu_dropped, dup_delivered;
    double   airtime_frac;      /* fraction of time with any burst on air */
    struct fart_mac_timing timing;
    uint32_t data_air, ack_air, rts_air, cts_air; /* samples             */
    /* aggregation: aggregates of all stations, their MPDUs (with the
     * repeated ones), BLOCK_ACK timeouts; whole run                     */
    uint64_t aggregates, agg_mpdus, ba_timeouts;
    /* responses sent on the profile of the frame they answer; ACK
     * timeouts; whole run, all stations                                 */
    uint64_t resp_profile, ack_timeouts;
    double   agg_mean;          /* MPDUs per aggregate                   */
    struct macsim_station_result st[MACSIM_MAX_STATIONS];
    /* flows */
    struct macsim_flow_result flow[MACSIM_MAX_FLOWS];
    uint64_t host_drops;        /* queue of an interface full            */
    uint64_t rdg_tx, aqm_drop, pushout; /* all stations                  */
    /* channel access, all stations, whole run: accesses, the time from
     * a frame ready to its first burst, accesses in the own slot of the
     * order, accesses after the short idle time, repetitions            */
    uint64_t access_n, access_turn, access_xifs, tx_retry;
    double   access_wait_s;
};

/* Defaults: 250 kS/s, 2 ms blocks, 62.5 kbit/s, 1500 byte MSDUs, 1800 s, all
 * stations hear each other, saturated ring traffic, HELLO off. */
void macsim_config_default(struct macsim_config *c, int n);
/* Stations a and b do not hear each other. */
void macsim_hide(struct macsim_config *c, int a, int b);

/* Airtime of an MPDU in the model, in samples. */
size_t macsim_airtime(const struct macsim_config *c, size_t len);
/* 11 if the MAC puts the callsign in every frame, else 0. */
size_t macsim_id_len(const struct macsim_config *c);

/* Run one scenario. Returns 0 or -1 on a bad configuration. */
int macsim_run(const struct macsim_config *c, struct macsim_result *r);

/*
 * Analytic saturation model (Bianchi's fixed point with a finite retry
 * limit and with the FART timing). With aggregation (c->mac.
 * agg_max_frames > 1) one access carries an aggregate. With the traffic
 * "sink" the stations 2..n are the senders.
 */
struct macsim_model {
    double tau;        /* probability that a station sends in a slot     */
    double p;          /* conditional collision probability              */
    double ts_s, tc_s; /* time of a good exchange / of a collision       */
    double slot_s;
    double a;          /* slot / DATA airtime: the CSMA parameter "a"    */
    double goodput_bps;
    unsigned agg;      /* MPDUs per aggregate (1 = no aggregation)       */
    double train_s;    /* airtime of the aggregate with its gaps         */
};
/* MPDUs of one aggregate for MSDUs of c->msdu_len: the frame limit and
 * the airtime limit of c->mac, as the MAC applies them. 1 = aggregation
 * is off. */
unsigned macsim_agg_frames(const struct macsim_config *c);
void macsim_model(const struct macsim_config *c, struct macsim_model *out);

/*
 * Estimate (not a simulation) of what one BLOCK_ACK per fragment burst
 * would save against the implemented ACK per fragment. Times on the
 * block grid, without contention:
 *
 *   per-fragment ACK: sum_i ( ceil(A_frag_i) + ceil(A_ack) ) + DIFS
 *   block ACK:        sum_i   ceil(A_frag_i) + ceil(A_ack)   + DIFS
 */
struct macsim_burst_estimate {
    unsigned fragments;
    double ack_each_s;   /* airtime + gaps of the burst, ACK per fragment */
    double block_ack_s;  /* the same with one block ACK                   */
};
void macsim_burst_estimate(const struct macsim_config *c,
                           struct macsim_burst_estimate *out);

#endif /* FART_MACSIM_H */
