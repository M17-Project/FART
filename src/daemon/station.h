/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * One FART station: radio backend + PHY + MAC + IP adapter, driven by the
 * radio blocks. See station.c for the loop.
 */
#ifndef FARTD_STATION_H
#define FARTD_STATION_H

#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "burstlog.h"
#include "busy.h"
#include "cca.h"
#include "config.h"
#include "fart/dpd.h"
#include "fart/dsp.h"
#include "fart/fe_proto.h"
#include "fart/frontend.h"
#include "fart/crypto.h"
#include "fart/iphc.h"
#include "fart/iq.h"
#include "fart/mac.h"
#include "fart/monitor.h"
#include "fart/net.h"
#include "fart/phy.h"
#include "fart/qos.h"
#include "fart/radio.h"
#include "rec.h"
#include "txobs.h"
#include "spectrum.h"

#define FD_RXQ_MAX      8   /* bursts the PHY can close in one block */
#define FD_TXPHY_MAX    16  /* profile ids with a modulator (st->txphy) */
#define FD_CTL_CLIENTS  8
#define FD_MON_MAX      4   /* destinations of monitor_udp */
#define FD_TEST_SOURCES 8

struct fd_station;

/*
 * Receiver of the MSDUs of one payload type. The IP adapter (TUN) takes
 * FART_PT_IPV4, the traffic generator takes FART_PT_TEST. A local
 * datagram service (for example for a Bundle Protocol convergence layer)
 * registers its own type in the same way.
 */
typedef void (*fd_pt_handler)(struct fd_station *st, fart_addr_t src,
                              uint8_t pt, const uint8_t *msdu, size_t len);
#define FD_PT_HANDLERS 8
struct fd_pt_entry {
    uint8_t pt;
    fd_pt_handler fn;
};

struct fd_rxframe {
    uint8_t *data;
    size_t len;
    struct fart_phy_rx_meta meta;
};

/* Counters of the daemon itself (the MAC and the PHY have their own). */
struct fd_counters {
    uint64_t blocks, blocks_blanked, blocks_tx, blocks_cca_busy;
    uint64_t bursts_tx, rxq_overflow;
    uint64_t tun_rx_pkts, tun_rx_bytes;     /* kernel -> radio          */
    uint64_t tun_tx_pkts, tun_tx_bytes;     /* radio -> kernel          */
    uint64_t tun_rx_v6, tun_tx_v6;         /* of these: IPv6           */
    uint64_t drop_not_ip, drop_no_route, drop_multicast, drop_too_long;
    uint64_t drop_queue_full, drop_tun_write, drop_no_tun, drop_unknown_pt;
    uint64_t drop_nd;                       /* IPv6 ND and MLD, not sent */
    uint64_t nd_passed;                     /* sent: [net] nd_filter = no */
    uint64_t tun_class[FART_MAC_CLASSES];   /* datagrams per traffic class */
    uint64_t drop_bad_ip;                   /* received MSDU is not the IP
                                               version of its type      */
    uint64_t via_gateway;                   /* sent to the hotspot as gateway */
    /* ipbind.h: claims of an IP address that were refused, received
     * datagrams with the source address of another station */
    uint64_t claim_refused, drop_src;
    uint64_t claim_outside;                 /* claims outside the radio
                                               subnet, not stored       */
    uint64_t accept_overlap;                /* client: IPv4 subnets of an
                                               ACCEPT on another
                                               interface, not taken     */
    /* FART-HC: MSDUs sent compressed, sent plain although the
     * destination takes FART-HC (the format cannot carry it), the
     * header bytes saved; received compressed, rebuilt with a bad
     * transport checksum (dropped), not rebuilt (dropped) */
    uint64_t hc_tx, hc_tx_plain, hc_tx_saved;
    uint64_t hc_rx, hc_bad, hc_err;
    uint64_t wd_refused, wd_trips, idle_inhibits, temp_inhibits;
    uint64_t leave_sent, leave_cut;   /* "tx off": LEAVE frames left,
                                         or the time limit cut them */
    uint64_t txdc_blocked;    /* bursts held: the level has no TX DC
                                 pair yet (txobs.h)                     */
    uint64_t bursts_late;             /* bursts that started late     */
    uint32_t burst_late_max;          /* longest lateness, samples    */
    uint64_t test_tx, test_tx_bytes, test_tx_refused;
    uint64_t test_rx, test_rx_bytes, test_rx_lost, test_rx_reorder;
    uint64_t test_rx_corrupt;         /* payload not that of its seed */
    uint64_t test_echo_rx, test_echo_drop;
    double   test_rtt_sum_s, test_rtt_min_s, test_rtt_max_s;
    double   test_lat_sum_s, test_lat_max_s;
    double   proc_sum_us, proc_max_us;      /* wall time per block      */
    /* "profile N" at run time: changes, refusals, and the changes that
     * reopened the radio stream (another sample rate) */
    uint64_t prof_changes, prof_fails, radio_reopens;
    uint64_t radio_recovers;                /* new set-ups of a broken
                                               stream (fd_radio_recover) */
    /* radio settings that waited for the end of a burst, those that
     * waited in vain, and the longest wait */
    uint64_t ctl_waits, ctl_wait_fails;
    double   ctl_wait_max_ms;
};

#define FD_ECHO_MAX 4
struct fd_echo {
    fart_addr_t dst;
    size_t len;
    uint8_t data[FART_MAC_MSDU_MAX];
};

struct fd_test_source {
    fart_addr_t src;
    uint32_t next_seq;
};

/* The wired network behind the station (lan6.c). */
enum fd_lan6_origin {
    FD_LAN6_ULA       = 0,  /* subnet 1 of the station ULA            */
    FD_LAN6_STATIC    = 1,  /* [lan] prefix                           */
    FD_LAN6_DELEGATED = 2,  /* from the ACCEPT of the hotspot         */
};
#define FD_LAN6_PREFIXES 6u
struct fd_lan6_prefix {
    bool     used;
    uint8_t  origin;
    bool     deprecated;
    uint8_t  prefix[16];              /* the /64                      */
    uint32_t valid_s, preferred_s;    /* advertised while in use      */
    double   until_ms;                /* deprecated: forget it then   */
};
struct fd_lan6 {
    bool     on;
    int      sock;                    /* raw ICMPv6 on the interface  */
    unsigned ifindex;
    bool     has_mac;
    uint8_t  mac[6];
    struct fd_lan6_prefix p[FD_LAN6_PREFIXES];
    bool     def_route;               /* advertise a default route    */
    uint8_t  route[16], route_len;    /* one more route, 0 = none     */
    uint8_t  old_route[16], old_route_len; /* withdrawn, 0 = none     */
    double   old_route_until_ms;
    double   next_ra_ms, last_ra_ms, poll_ms;
    unsigned fast_left;               /* advertisements at the short
                                         interval after a change      */
    bool     fwd_held;                /* holds IPv6 forwarding (ipfwd.c) */
    bool     warned;                  /* "no interface" was logged    */
    uint64_t ra_tx, rs_rx;
};

/* A setting of the kernel that fartd changed (ipfwd.c). */
struct fd_sysctl {
    char path[160];
    char old;                         /* the value before fartd wrote it */
    bool set;                         /* fartd wrote it                  */
};

/* The uplink of a hotspot or the NAT of a client (uplink.c). */
enum fd_uplink_state {
    FD_UPLINK_OFF      = 0,   /* not configured                       */
    FD_UPLINK_WAITING  = 1,   /* an interface or the address is missing */
    FD_UPLINK_STARTING = 2,   /* netfilter_cmd start runs             */
    FD_UPLINK_UP       = 3,   /* forwarding                           */
    FD_UPLINK_FAILED   = 4,   /* the start failed, next try at next_ms */
};
#define FD_UPLINK_CMD_MS   10000.0  /* longest run of netfilter_cmd   */
#define FD_UPLINK_RETRY_MS 30000.0  /* after a failed start           */
struct fd_uplink {
    bool     on;                      /* configured                   */
    uint8_t  state;                   /* enum fd_uplink_state         */
    uint8_t  ipv4, ipv6;              /* enum fd_fwd_mode             */
    double   state_ms;                /* fd_mono_ms of the last change */
    char     in_if[16], out_if[16];   /* of the run now or the last one */
    char     auto_if[16];             /* interface of the default route */
    double   poll_ms, auto_ms, next_ms;
    double   cmd_ms, retry_ms;        /* FD_UPLINK_*_MS (the tests
                                         shorten them)                */
    pid_t    pid;                     /* netfilter_cmd that runs, 0 = none */
    bool     pid_stop;                /* it runs "stop"               */
    double   pid_deadline_ms;
    bool     nat_set;                 /* "start" ran: "stop" is due   */
    bool     cmd_missing;             /* exit status 3 was logged     */
    struct fd_sysctl fwd_in, fwd_out, accept_ra;
    bool     ip6_held;                /* holds IPv6 forwarding        */
    uint64_t cmd_runs, cmd_fails;
    int      cmd_status;              /* of the last run, -1 = none   */
};

/* What the IP adapter knows of a neighbour: the IPv4 address and the
 * capability bits of its HELLO, the counter of the IPv4 identification
 * for FART-HC, and the unique local prefix of its callsign. */
#define FD_NB_MAX 64
struct fd_nb {
    fart_addr_t addr;     /* FART_ADDR_NONE = free                    */
    uint32_t    ipv4;     /* announced, 0 = none                      */
    uint32_t    caps;     /* FART_CAP_*                               */
    uint16_t    hc_id;    /* next left-out IPv4 identification        */
    bool        has_ula;  /* ula: the /48 of its callsign             */
    uint8_t     ula[6];
};

/* Link numbers per source address, for "fartctl neighbours". */
#define FD_NBSTAT_MAX 32
struct fd_nbstat {
    bool     used;
    uint16_t addr;
    fart_sample_t last;
    uint64_t rx_frames;   /* frames with a good CRC from this address  */
    uint64_t tx_retry;    /* retransmissions to this address           */
    float    cfo_hz, rssi_db, snr_db; /* of the last frame             */
    /* Carrier of this transmitter (fart_phy_rx_meta.carrier_*): sum and
     * count of the frames since "carrier reset", for the TX DC
     * calibration. */
    double   car_i, car_q;
    uint32_t car_n;
};

/* A state of the station that an optional request of the helper
 * protocol tells the owner of the RF path ("active", "link"): sent after
 * the start and at each change, never while a burst goes out, again a
 * second later after a failure, and never again to a helper that answers
 * "err unknown request". */
struct fd_hint {
    int    sent;                      /* last state the helper took,
                                         -1 = not told yet            */
    bool   unsupported;               /* a helper without the request */
    double retry_ms;                  /* after a failed request       */
};


struct fd_station {
    struct fd_config cfg;
    struct fd_nbstat nbstat[FD_NBSTAT_MAX];
    /* TX power levels and the RF path owner (NULL: no hardware control) */
    fart_radio_ctl_t *radio_ctl;
    struct fd_txlevel txlevel[FD_TXLEVELS_MAX];
    unsigned ntxlevel, txidx;
    const char *txstart_source;   /* the start level: config, stored,
                                     limited (stored, not allowed now:
                                     a lower one), default (index = last,
                                     nothing stored)                     */
    struct fart_rf_txdc txdc;     /* [radio] tx_dc; "txdc I Q" changes it */
    double burst_peak;            /* largest |I| or |Q| of a burst of the
                                     profile, PHY full scale; 0 = not
                                     known (taken as 1.0)                 */
    double burst_peak_phy;        /* the same without the predistorter  */
    /* [radio] tx_dpd (txdpd.c): lookup table predistorter, NULL = off */
    struct fart_dpd_set *dpd;
    bool dpd_enable;              /* "dpd off" clears it                 */
    char dpd_path[256];
    bool tx_gain_readback;            /* the helper reported the gains  */
    double tx_mixer_db;               /* TX gains that the radio has    */
    int tx_dac_db;
    double att_db[2];                 /* RX attenuators, < 0 = not set */
    int rx_lna_db, rx_pga_db;         /* RX gains set by "rxgain", < 0 = as
                                       * the helper started            */
    fart_radio_t *radio;
    struct fart_radio_info info;      /* of the stream now              */
    bool ctl_owned;                   /* radio_ctl belongs to the station
                                         (virtual radio), not the radio */
    /*
     * Station clock. st->now and every time of the MAC, of the monitor
     * and of the control socket count samples at clk_rate: the sample
     * rate of the profile at the start, for the whole life of fartd. The
     * radio counts samples at info.sample_rate from 0 after each reopen;
     * fd_clk() maps its index to the station clock, so a profile of
     * another rate changes no timer of the MAC.
     */
    uint32_t clk_rate;
    fart_sample_t clk_base;           /* station time at idx_base       */
    fart_sample_t idx_base;           /* radio index at clk_base        */
    fart_sample_t idx_end;            /* radio index after the last block */
    double medium0_us;                /* medium time at station time 0  */
    uint64_t wd_us;                   /* TX watchdog, microseconds      */
    /* "profile N" at run time (switch.c) */
    uint32_t prof_want;               /* profile asked for, 0 = none    */
    int prof_client;                  /* control client that waits for
                                         the answer, -1 = none          */
    double prof_deadline_ms;          /* fd_mono_ms() limit of the wait */
    double prof_t0_ms;
    char prof_err[200];               /* why the last change failed     */
    double span_hz;                   /* signal width the helper checks */
    uint32_t idle_blocks;             /* idle TX blocks since the last
                                         active one                     */
    double recover_t0_ms;             /* fd_radio_recover(): a minute   */
    unsigned recover_n;               /* and the recoveries in it       */
    fart_phy_t *phy;
    struct fart_phy_info phy_info;
    /* ack_on_data_profile: a modulator for each other profile of the
     * group of st->phy (same framing and rate), for the responses on
     * the profile of the frame they answer; index = profile id. NULL =
     * not of the group. Made by fd_phy_buffers(). */
    fart_phy_t *txphy[FD_TXPHY_MAX];
    struct fd_profile_params pp;      /* parameter set of the profile   */
    fart_fe_energy_t *energy;
    fart_mac_t *mac;
    struct fart_qos_flows qos_flows;  /* traffic class of each flow */
    fart_monitor_t *mon[FD_MON_MAX];  /* monitor destinations       */
    unsigned nmon;                    /* 0 = no monitor             */
    FILE *iq_tap;                     /* [test] iq_tap or "iqtap", or NULL */
    /* I/Q tap limits ("iqtap PATH MAX_BYTES [cf32|sc16]"): 0 = none. */
    unsigned long long iq_tap_max, iq_tap_bytes;
    bool iq_tap_sc16;                 /* int16 I/Q pairs, else cf32 */
    char iq_tap_path[256];
    struct fd_blog blog;              /* burst log, burstlog.c      */
    int tun_fd;
    uint32_t mtu;
    uint32_t txqueuelen;
    struct fart_ipmap ipmap;
    struct fart_ip6map ip6map;        /* static IPv6 entries, prefixes of
                                         the clients of a hotspot       */
    struct fd_nb nb[FD_NB_MAX];       /* neighbours of the IP adapter   */
    struct fd_pt_entry pt[FD_PT_HANDLERS]; /* payload type dispatch */
    unsigned npt;
    uint32_t own_ip, bcast_ip;        /* host byte order, 0 if none */
    uint8_t own_prefix;               /* 0 = no IPv4 address        */
    fart_sample_t own_ip_since;       /* when own_ip was set         */

    /* IPv6 on radio0 */
    bool ip6_on;                      /* net.ipv6 is not off         */
    bool has_prefix6;                 /* prefix6 is the radio prefix */
    uint8_t prefix6[8];
    bool ip6_dirty;                   /* addresses to (re)apply      */
    bool ip6_ll_set, ip6_gl_set;      /* addresses fartd put on radio0 */
    uint8_t ip6_ll[16], ip6_gl[16];
    uint8_t ip6_gw_ll[16];            /* client: link-local of the
                                         hotspot of the IPv6 routes  */
    bool ip6_routes_set;
    fart_addr_t ip6_gw;               /* node for unmapped IPv6      */

    /* The unique local prefix of the station (from its callsign) */
    bool ula_on;
    uint8_t ula[16];                  /* the /48                     */
    bool ula_set;                     /* its address is on radio0    */
    unsigned ula_metric;              /* of its "no route" route on lo */
    bool ula_gw_set;                  /* client: fc00::/7 and the pool
                                         go through the hotspot      */
    uint8_t pool6[16];                /* client: pool of the hotspot */
    uint8_t pool6_len;                /* 0 = none                    */
    bool deleg_set;                   /* client: the delegated prefix */
    uint8_t deleg[16], deleg_len;
    struct fd_lan6 lan;
    double lan_retry_ms;              /* next try to open the LAN    */
    struct fd_uplink uplink;

    /* FART-HC */
    bool hc_on;                       /* send compressed (profile)   */
    /* signed control frames */
    bool have_key;
    struct fart_keypair key;
    struct fart_keydb keydb;
    bool sign;
    bool strangers_dirty;             /* the MAC has news of a stranger */
    double auth_save_ms;              /* next save of the replay state  */
    double heard_next_ms;             /* no new heard key before this   */
    double pin_log_next_ms;           /* no pin warning in the log before
                                         this                           */
    uint64_t pin_unlogged;            /* frames that broke a pin since
                                         the last warning in the log    */
    double claim_log_next_ms;         /* the same gap for a refused IP
                                         claim (ipbind.h)               */
    double src_log_next_ms;           /* and for a refused source address */
    bool auth_save_warned;

    /* node address (nodeaddr.c) */
    const char *addr_source;          /* config, callsign, stored, random,
                                         moved, ctl                   */
    bool addr_dirty;                  /* this station's address moved */
    bool addr_conf_dirty;             /* the MAC reported a conflict */
    bool addr_conf_shown;             /* the warning is in the log   */
    fart_sample_t addr_conf_shown_t;  /* since when                  */
    bool addr_conf_logged;            /* addr_conf_log_t is valid    */
    fart_sample_t addr_conf_log_t;    /* last log line of a conflict */

    /* hotspot / client. The MAC events only set the flags; the block
     * loop does the work after fart_mac_tick(). */
    bool assoc_dirty, clients_dirty;
    uint8_t wake_state;               /* last logged fart_mac_hs_state  */
    bool wake_probing;                /* client: last logged probing    */
    bool if_has_addr;                 /* fartd put an address on radio0 */
    uint32_t gw_ip;                   /* client: gateway, 0 = none  */
    fart_addr_t gw_addr;              /* node address of the hotspot */
    uint8_t last_reject;              /* enum fart_mac_reject       */
    uint64_t n_assoc, n_disassoc, n_reject, n_auth_fail;
    fart_addr_t last_auth_fail;

    fart_sample_t now;                /* end of the last RX block   */

    /* RX: frames closed by the PHY in the current block */
    struct fd_rxframe rxq[FD_RXQ_MAX];
    unsigned rxn;

    /* TX: the burst on its way out */
    fart_cf32_t *burst;
    size_t burst_cap, burst_len, burst_pos;
    bool burst_active;
    bool burst_cal;                   /* the burst is a bootstrap burst of
                                         txobs.c: no fart_mac_tx_done()  */
    /* Monotonic ms (fd_mono_ms) of the start and the end of the last
     * burst that the station loop sent to the radio, 0 = none yet. For
     * the control socket ("tx"): a UI on the same board that ignores
     * keys while the transmitter is on. */
    double tx_start_ms, tx_end_ms;
    bool tx_done_pending;
    uint32_t burst_late;              /* start of the burst on air, samples
                                         after the block boundary        */
    uint32_t tx_done_wait;            /* blocks until tx_done of a late
                                         burst                           */
    fart_cf32_t *txblock;
    fart_cf32_t *zeros;               /* one block of silence       */
    uint64_t tx_run;                  /* consecutive keyed samples  */
    uint64_t wd_samples;

    /* carrier sense */
    float power_db;                   /* last block                 */
    struct fd_cca cca;                /* noise floor, energy CCA    */
    bool busy;
    bool prev_blanked;
    /* The front end runs elsewhere (FD_BACKEND_SPLIT): the PHY gets the
     * events of the backend, the block power and the busy flag come from
     * there, and samples only while fd_fe_sync() asks for them. */
    bool fe_remote;

    /* Spectrum of the received samples (spectrum.h): rows while a client
     * asks ("spectrum"), the carrier feed of the busy detector always. */
    struct fd_spec spec;
    double spec_req_ms;               /* fd_mono_ms of the last request */
    float spec_psd[FD_SPEC_N];
    /* busy channel detector (busy.h) */
    struct fd_busy busyd;
    double snap_ms;                   /* last automatic snapshot, mono ms,
                                         0 = none                       */
    /* I/Q recordings and snapshots (rec.h) */
    struct fd_rec rec;
    /* the online TX DC calibration and the die temperature (txobs.h) */
    struct fd_txobs txobs;
    /* Scan: the receiver looks at scan_hz instead of the carrier of the
     * configuration; the transmitter is inhibited and the PHY gets
     * silence. Back home after "scan off" or FD_SCAN_TIMEOUT_MS without
     * a "scan" or "spectrum" command. */
    bool scan_on;
    double scan_hz;
    double scan_req_ms;

    /* safety */
    bool tx_enable;                   /* operator switch            */
    /* "tx off" of an associated client: the MAC sends its LEAVE frames
     * first (fart_mac_leave()), the transmitter stays enabled for them
     * until this time at most. 0 = no LEAVE on its way. */
    fart_sample_t leave_until;
    fart_sample_t leave_t0;           /* when it started            */
    bool idle_inhibit;
    fart_sample_t last_activity;
    bool temp_inhibit;                /* CPU above max_cpu_temp_c   */
    /* "active 0|1" to the RF path helper ([radio] active): the radio is
     * in use or idle. The LinHT helper disables charging (charger in its
     * high-impedance state, HIZ) only while it is in use. */
    struct fd_hint active;
    /* "link 0|1": a partner is associated (fart_mac_linked()), so an
     * answer must come within the turnaround. The platform decides what
     * that means for the idle states of the host. */
    struct fd_hint link;
    /* RX sleep ([radio] rx_sleep, rxsleep.c): the stream of the radio
     * stops and the helper switches the receiver off while nothing
     * needs samples (fd_rx_holds()). */
    bool rx_asleep;
    bool rx_unsupported;              /* the backend cannot stop        */
    int rx_mute;                      /* the helper took "mute" (1) or
                                         "unmute" (0); -1 not asked, or
                                         a helper without the request  */
    bool rx_mute_unsupported;
    double rx_free_ms;                /* mono ms since nothing holds the
                                         receiver, 0 = held             */
    double rx_listen_ms;              /* "rx listen": held until then   */
    double rx_since_ms;               /* mono ms of the start, the last
                                         sleep or wake                  */
    fart_sample_t rx_clk0;            /* station clock at the sleep     */
    uint64_t rx_sleeps;
    double rx_asleep_ms;              /* sum of the ended sleeps        */
    double cpu_temp_c;                /* last reading, NaN = none   */
    char cpu_temp_path[160];          /* "" = no sensor, no check   */
    fart_sample_t temp_next;          /* next reading               */
    double overrun_next_ms;           /* mono ms of the next check of
                                         the fault "overrun"            */
    double overrun_log_ms;            /* mono ms of its last warning    */
    uint64_t overruns_logged;         /* its count at that warning      */

    /* test traffic */
    struct fd_traffic traffic;
    uint64_t traffic_sent;
    double traffic_next;              /* sample index of the next MSDU */
    uint32_t traffic_seq;
    struct fd_test_source tsrc[FD_TEST_SOURCES];
    unsigned ntsrc;
    struct fd_echo echo[FD_ECHO_MAX]; /* answers that wait for the MAC */
    unsigned necho;

    /* control socket */
    int ctl_fd;
    int ctl_client[FD_CTL_CLIENTS];
    /* A radio setting that came while a burst was on air waits for the
     * end of the burst (fd_ctl_step); its client gets the answer then.
     * t0: station time (st->now) of the command. */
    struct fd_ctl_wait {
        bool on;
        fart_sample_t t0;
        char cmd[512];
    } ctl_wait[FD_CTL_CLIENTS];

    struct fd_counters c;
    bool quit;                        /* from the control socket    */
    volatile sig_atomic_t *want_stats; /* SIGUSR1: log the counters */
};

/* Radio sample index -> station clock (see clk_rate). */
static inline fart_sample_t fd_clk(const struct fd_station *st,
                                   fart_sample_t idx)
{
    int64_t d = (int64_t)(idx - st->idx_base);

    return (fart_sample_t)((int64_t)st->clk_base +
                           d * (int64_t)st->clk_rate /
                           (int64_t)st->info.sample_rate);
}

/* A length of n radio samples on the station clock, rounded up. */
static inline uint64_t fd_clk_len(const struct fd_station *st, uint64_t n)
{
    return (n * st->clk_rate + st->info.sample_rate - 1) /
           st->info.sample_rate;
}

/* Time of the medium (virtual radio: the clock of fart-channeld; a
 * hardware radio: the time since the start), microseconds. For the test
 * traffic, whose time stamps the other station compares. */
static inline uint64_t fd_medium_us(const struct fd_station *st)
{
    double t = st->medium0_us + (double)st->now * 1e6 / st->clk_rate;

    return t > 0 ? (uint64_t)t : 0;
}

/* The station clock in milliseconds. */
static inline uint64_t fd_station_ms(const struct fd_station *st)
{
    return st->clk_rate ? st->now * 1000u / st->clk_rate : 0;
}

/* Set by the signal handlers of main.c. */
extern volatile sig_atomic_t fd_stop;
/* The version of fartd, set by main.c (for the recordings). */
extern const char *fd_version;

/* The seed of the MAC: the configured (or drawn) seed, the name, the
 * callsign and the first node address. A configuration that was copied
 * to a second station has the same seed there, so the other inputs give
 * that station its own UID and its own times. */
uint64_t fd_mac_seed(uint64_t seed, const char *name, const char *callsign,
                     uint16_t addr);
/* Open the radio, the PHY, the MAC, the TUN and the control socket.
 * Returns NULL after a log line that names the reason. */
struct fd_station *fd_station_open(const struct fd_config *cfg);
/* Run until a signal, `quit`, stop_after_s or a radio error.
 * Returns the process exit code. */
int  fd_station_run(struct fd_station *st);
void fd_station_close(struct fd_station *st);
/* Log a one-line summary of the counters. */
void fd_station_log_stats(struct fd_station *st);

/* The PHY of a profile for this station (code, HARQ, streaming, front
 * end of the configuration). NULL with a text in err. */
fart_phy_t *fd_phy_make(struct fd_station *st,
                        const struct fart_phy_profile *prof,
                        const struct fd_profile_params *pp, char *err,
                        size_t errlen);
/* The same for a modulator of st->txphy: no log lines and no Chase
 * combining, because it only transmits. */
fart_phy_t *fd_phy_make_tx(struct fd_station *st,
                           const struct fart_phy_profile *prof,
                           const struct fd_profile_params *pp, char *err,
                           size_t errlen);
/* The buffers of st->phy and st->info (burst, blocks, energy detector,
 * RX frames), the peak of a burst, the carrier sense. 0 or -1 (memory). */
int fd_phy_buffers(struct fd_station *st);
/* The rate selection of the configuration for the group of st->phy:
 * the profiles that the station receives (list, at most
 * FART_MAC_RATE_PROFILES, returns their number) and the configuration
 * for the MAC with the curves of the PHY. tab is storage for the table
 * and must live until the MAC has copied it. */
unsigned fd_rate_config(struct fd_station *st, uint8_t *list,
                        struct fart_mac_rate_config *rc,
                        struct fart_mac_rate_table *tab);

/* switch.c: "profile N" at run time. fd_profile_request() checks the
 * request and starts it (0), or writes the refusal to err (-1). The
 * station loop calls fd_profile_step() between blocks until the change
 * is done or has failed; it answers the waiting control client. It
 * returns -1 only when the radio is gone (the station must stop). */
int fd_profile_request(struct fd_station *st, unsigned profile, char *err,
                       size_t errlen);
int fd_profile_step(struct fd_station *st, bool leaving);
/* The stream of a profile: the [profile N] radio keys, else the [radio]
 * keys for a profile of the start rate, else 0 (the rules of
 * fart_radio_reopen()). */
void fd_profile_stream(const struct fd_station *st,
                       const struct fart_phy_profile *prof,
                       const struct fd_profile_params *pp,
                       struct fart_radio_stream *s);
/* fart_radio_recv() failed with EPROTO: set the transceiver up again
 * and start the same stream. 0, or -1 (the station stops). */
int fd_radio_recover(struct fd_station *st);
/* The radio started a new stream (sample index 0 again): the station
 * clock goes on from it, the TX watchdog follows the rate. changed: the
 * transceiver was set up again (another rate, or a recovery), so an I/Q
 * tap stops. */
void fd_stream_restarted(struct fd_station *st, bool changed);
/* A new PHY of the profile in use, for a stream that counts from 0
 * again. 0, or -1 when out of memory (the station stops). */
int fd_phy_restart(struct fd_station *st);
/* Answer the control client that waits for "profile N". */
void fd_ctl_answer(struct fd_station *st, const char *text);

/* authkeys.c: the keys of the other stations at run time. Each returns
 * 0, or -1 with a text in err. `who` is a fingerprint, a key id (16 hex
 * digits) or a callsign with one key. */
int  fd_auth_reload(struct fd_station *st, char *err, size_t errlen);
int  fd_auth_trust(struct fd_station *st, const char *who, bool hotspot,
                   char *err, size_t errlen);
/* The key `who` (fingerprint or key id) takes the place of the verified
 * key of `callsign`, with its hotspot mark, and the old key gets the
 * deny mark. */
int  fd_auth_replace(struct fd_station *st, const char *callsign,
                     const char *who, char *err, size_t errlen);
int  fd_auth_deny(struct fd_station *st, const char *who, char *err,
                  size_t errlen);
int  fd_auth_forget(struct fd_station *st, const char *who, char *err,
                    size_t errlen);
int  fd_auth_add(struct fd_station *st, const char *callsign,
                 const char *pubhex, bool hotspot, char *err, size_t errlen);
/* "verified", "heard" or "denied". */
const char *fd_auth_key_state(const struct fart_known_key *k);
/* Keys that strangers showed go into the known-keys file as "heard". */
void fd_auth_strangers_apply(struct fd_station *st);
/* Replay state file ([auth] state_file). */
void fd_auth_state_load(struct fd_station *st);
void fd_auth_state_save(struct fd_station *st, bool final);
/* Once per block: strangers, and every minute the clock and the state. */
void fd_auth_step(struct fd_station *st);

/* ctl.c */
int  fd_ctl_open(struct fd_station *st);
void fd_ctl_close(struct fd_station *st);
/* Add the control descriptors to pfd; returns the count. */
struct pollfd;
unsigned fd_ctl_pollfds(struct fd_station *st, struct pollfd *pfd);
void fd_ctl_service(struct fd_station *st, const struct pollfd *pfd,
                    unsigned n);
/* Run one command; the answer starts with "ok" or "error". 0, or FD_BUSY
 * with an empty answer for a radio setting that must wait for the end of
 * a burst. */
#define FD_CTL_WAIT_MS 1000.0
int  fd_ctl_exec(struct fd_station *st, char *cmd, char *out, size_t outlen);
/* The answer to "profile N" after the change: the new profile, whether
 * the stream was opened again, and the time the change took. */
void fd_ctl_profile_done(struct fd_station *st, unsigned id, const char *name,
                         bool reopened, double ms, char *out, size_t outlen);
/* Once per loop: the radio settings that wait for the end of a burst are
 * done now, or get their error after FD_CTL_WAIT_MS of station time. */
void fd_ctl_step(struct fd_station *st, bool leaving);

/* tun.c: open the TUN device `name` (e.g. "radio0"); the kernel name is
 * written back to `name` (size IFNAMSIZ). Returns the fd or -1. */
int fd_tun_open(char *name, size_t name_size);

/* ipnet.c: IPv6 on radio0 */
void fd_if6_prepare(struct fd_station *st);
int  fd_if6_addr(struct fd_station *st, bool add, const uint8_t a[16],
                 unsigned plen);
int  fd_if6_route(struct fd_station *st, bool add, const uint8_t net[16],
                  unsigned plen, const uint8_t gw[16]);
void fd_if6_flush_foreign_ll(struct fd_station *st);
/* The same for any interface. metric: of the kernel route. reject: a
 * route that answers "no route" (ifname "lo"). */
int  fd_if6_addr_dev(const char *ifname, bool add, const uint8_t a[16],
                     unsigned plen);
int  fd_if6_addr_ensure(const char *ifname, const uint8_t a[16],
                        unsigned plen);
int  fd_if6_route_dev(const char *ifname, bool add, const uint8_t net[16],
                      unsigned plen, const uint8_t gw[16], unsigned metric,
                      bool reject);

/* lan6.c: the wired network behind the station ([lan]). The station is
 * its IPv6 router: an address in each prefix and router advertisements
 * with the prefixes and the routes. Nothing of this goes to radio0. */
int  fd_lan6_open(struct fd_station *st);
void fd_lan6_close(struct fd_station *st);
/* Every block: answer router solicitations, send the periodic
 * advertisement, drop the prefixes whose time is over. */
void fd_lan6_step(struct fd_station *st);
/* The /64 of one origin (enum fd_lan6_origin), or NULL to withdraw it.
 * A prefix that is replaced or withdrawn is advertised as deprecated
 * (preferred lifetime 0) for the rest of its valid lifetime. */
void fd_lan6_prefix(struct fd_station *st, unsigned origin,
                    const uint8_t *prefix64, uint32_t valid_s,
                    uint32_t preferred_s);
/* The station has a default route for the hosts of the LAN. */
void fd_lan6_default(struct fd_station *st, bool on);
/* One more prefix that is reached through the station (the pool of the
 * hotspot); len 0 = none. */
void fd_lan6_route(struct fd_station *st, const uint8_t *prefix,
                   unsigned len);
/* Build the advertisement that would go out now (final: the last one,
 * everything withdrawn). For the control socket and the tests. */
void fd_lan6_ra(struct fd_station *st, bool final, struct fart_ra *ra);

/* ipfwd.c: the forwarding settings of the kernel. A setting is read
 * before it is written, and only a value that fartd changed is put back.
 * fd_sysctl_root is "/proc/sys" (another directory for the tests). One
 * struct fd_sysctl (above) is one setting. */
extern const char *fd_sysctl_root;
/* The first character of the setting key, or -1. */
int  fd_sysctl_get(const char *key);
/* Write val to the setting key (a path below fd_sysctl_root). 1 changed,
 * 0 it had the value already (or s holds a change), -1 error (errno). */
int  fd_sysctl_set(struct fd_sysctl *s, const char *key, char val);
/* Put back the value of a setting that fd_sysctl_set() changed. */
void fd_sysctl_restore(struct fd_sysctl *s);
/* net.ipv6.conf.all.forwarding on while one user of this process holds
 * it. 0, or -1 (logged): the setting is not held. */
int  fd_ip6fwd_get(void);
void fd_ip6fwd_put(void);
/* net.ipv4.conf.IFNAME.forwarding on; the return value of
 * fd_sysctl_set(), an error is logged. */
int  fd_ip4fwd_set(struct fd_sysctl *s, const char *ifname);

/* uplink.c: the uplink of a hotspot ([uplink]) and the NAT of the
 * wired network of a client ([lan] ipv4 = nat). open after the TUN,
 * step every block, close before the TUN. */
void fd_uplink_open(struct fd_station *st);
void fd_uplink_step(struct fd_station *st);
void fd_uplink_close(struct fd_station *st);
const char *fd_uplink_state_name(unsigned state);
const char *fd_fwd_mode_name(unsigned mode);   /* enum fd_fwd_mode */

/* Register the receiver of a payload type. Returns 0, or -1 if the type
 * is taken or the table is full. */
int  fd_station_register_pt(struct fd_station *st, uint8_t pt,
                            fd_pt_handler fn);

/* nodeaddr.c: the node address of the station */
/* The address the station starts with, and whether it may move. */
void fd_addr_start(const struct fd_config *cfg, fart_addr_t *addr,
                   bool *automatic, const char **source);
uint32_t fd_addr_ipv4(fart_addr_t node);   /* [net] ipv4 = auto */
int  fd_addr_file_read(const char *path, const char *callsign,
                       fart_addr_t *addr);
int  fd_addr_file_write(const char *path, const char *callsign,
                        fart_addr_t addr);
void fd_addr_apply(struct fd_station *st);
void fd_addr_conflict_log(struct fd_station *st);
/* "address auto | new | N" of the control socket. 0, or -1 and err. */
int  fd_addr_cmd(struct fd_station *st, const char *arg, char *err,
                 size_t errlen);
/* The IPv4 address of radio0: the IP adapter, the interface (with
 * configure_if) and the HELLO. prefix 0 = none. */
void fd_station_set_ipv4(struct fd_station *st, uint32_t ip, uint8_t prefix);

/* station.c helpers used by the control socket */
/* "route add PREFIX ADDR" (add) and "route del PREFIX": the datagrams
 * for PREFIX (IPv4 or IPv6) go to the node ADDR, for example the
 * subnet of the hosts behind a neighbour. Also the kernel route on the
 * interface (with configure_if). Such a route ends with "route del" or
 * when the node leaves or times out. 0, or -1 with the reason in err. */
int fd_route_set(struct fd_station *st, bool add, const char *prefix,
                 fart_addr_t addr, char *err, size_t errlen);
/* "pool6 PREFIX/LEN [CLIENT_LEN]" and "pool6 off" (prefix NULL): the
 * IPv6 pool of a hotspot at run time, for a prefix that the upstream
 * network delegated or changed. The clients join again and get their
 * prefix of the new pool. 0, or -1 with the reason in err. */
int fd_pool6_set(struct fd_station *st, const char *prefix,
                 unsigned client_len, char *err, size_t errlen);
void fd_station_set_tx_enable(struct fd_station *st, bool on);
/* In the station loop: ends the LEAVE of "tx off" when its frames have
 * left or its time is over, and disables the transmitter then. */
void fd_station_leave_step(struct fd_station *st);
/* Give the MAC the state of the inhibits (after a change of one). */
void fd_station_tx_gate(struct fd_station *st);
/* Why the transmitter is inhibited: "none", "scan", "operator", "temp" or
 * "idle". */
const char *fd_station_tx_inhibit_reason(const struct fd_station *st);

/* A burst that is not a burst of the MAC (a bootstrap shot of the online
 * TX DC calibration, txobs.h): the n samples of st->burst go to the radio
 * as one burst at the next index, and no fart_mac_tx_done() follows. The
 * samples by which it is late (fart_radio_send_burst()). */
int fd_burst_cal(struct fd_station *st, size_t n);
/* A TX DC correction fits in the DAC with a burst on top: the DAC limits
 * I and Q each, so (burst_peak + max(|I|, |Q|)) x tx_level must not be
 * above 1. When it does not fit, `why` gets the reason. */
bool fd_txdc_fits(const struct fd_station *st, fart_cf32_t dc, char *why,
                  size_t whylen);

/* txdpd.c: [radio] tx_dpd. fd_dpd_load() reads the table file ("" =
 * off); n tables or -1 with err. fd_dpd_apply() predistorts a burst (or
 * a part of it) of the current level, for a linear profile only.
 * fd_dpd_state(): "off", "disabled", "idle" (profile 1),
 * "no-table" (no table for the current level) or "on". fd_dpd_update_peak() sets
 * burst_peak from burst_peak_phy and the tables. */
int fd_dpd_load(struct fd_station *st, const char *path, char *err,
                size_t errlen);
void fd_dpd_apply(const struct fd_station *st, fart_cf32_t *x, size_t n);
const char *fd_dpd_state(const struct fd_station *st);
void fd_dpd_update_peak(struct fd_station *st);

/* The settings of a front end elsewhere for the profile prof with its
 * parameters (fart/fe_proto.h): the receiver as phy_make() sets up its
 * own, spectrum rows for the carrier test, and the samples of each
 * block when `samples` is set. The rate and the block length are 0 (the
 * stream as it runs). */
struct fd_profile_params;
void fd_fe_settings(const struct fd_config *cfg,
                    const struct fart_phy_profile *prof,
                    const struct fd_profile_params *pp, bool samples,
                    struct fart_fe_settings *s);
/* A front end elsewhere: send it the settings of the PHY now and the
 * samples that the station needs now (a waterfall, a recording, the I/Q
 * tap). Nothing when they did not change, or with the front end here. */
void fd_fe_sync(struct fd_station *st);

/* backend.c: open the backend of cfg->backend, its control first and
 * then its sample path (logs the error). *ctl is the RF path owner for
 * the level and attenuator requests, or NULL. It belongs to the radio,
 * or to the station for the simulated medium (FD_BACKEND_MEDIUM). */
fart_radio_t *fd_radio_open(const struct fd_config *cfg,
                            fart_radio_ctl_t **ctl,
                            const struct fart_fe_sink *sink);
/* LO frequency of the configuration: center_hz + freq_corr_hz - low_if_hz
 * ("%f" in ctl_cmd). */
double fd_lo_hz(const struct fd_config *cfg);
/* Width around the LO that the signal of the profile occupies: the 99 %
 * bandwidth plus twice the low IF ("%b" in ctl_cmd), Hz. */
double fd_ctl_span_hz(const struct fd_config *cfg);
/* The helper command of [radio] ctl_cmd with "%f" and "%b" replaced, and
 * " --pa-allow --pa-max-drive DB" added when [txpower] pa_allow = yes.
 * 0, or -1 when it does not fit in len. */
int fd_ctl_cmd_expand(const struct fd_config *cfg, char *out, size_t len);
/* The radio settings below cannot change while a burst is on air. They
 * return FD_BUSY then (also when the RF path helper is still keyed), and
 * the control socket asks again after the burst (fd_ctl_step). */
#define FD_BUSY (-2)
/* A burst is on air or its end is not yet handed to the MAC. */
bool fd_radio_busy(const struct fd_station *st);
/* Change the carrier and the correction at run time ("freq HZ" to the
 * helper; the virtual radio only stores them). 0, FD_BUSY, or -1 with a
 * text in err. */
int fd_freq_set(struct fd_station *st, double center_hz, double corr_hz,
                char *err, size_t errlen);
/* The receiver moved or its gain changed: the busy detector starts
 * again, the spectrum gets a new epoch, a recording a new segment. */
void fd_rx_changed(struct fd_station *st);
/* The RF frequency at the centre of the received samples now (the scan
 * frequency or the carrier, less the low IF). */
double fd_rx_center_hz(const struct fd_station *st);
/* The description of a recording now (rec.h). */
void fd_rec_meta_fill(const struct fd_station *st, struct fd_rec_meta *m);
/* radio_sel.c: the scan. fd_scan_set() tunes the receiver to hz (the
 * transmitter switch must be off), fd_scan_off() back to the carrier of
 * the configuration, fd_scan_step() is the watchdog of the station loop.
 * 0, FD_BUSY, or -1 with a text in err. */
#define FD_SCAN_TIMEOUT_MS 10000.0
#define FD_SPEC_ARM_MS     3000.0
#define FD_SNAP_GAP_MS     600000.0 /* automatic snapshots at most this often */
int  fd_scan_set(struct fd_station *st, double hz, char *err, size_t errlen);
int  fd_scan_off(struct fd_station *st, const char *why, char *err,
                 size_t errlen);
void fd_scan_step(struct fd_station *st);
/* radio_sel.c: TX power levels and RX attenuators. 0, FD_BUSY, or -1
 * with a text in err. `next` steps to the next allowed level. */
int fd_txpower_init(struct fd_station *st, char *err, size_t errlen);
int fd_txpower_set(struct fd_station *st, unsigned idx, char *err,
                   size_t errlen);
int fd_txpower_next(struct fd_station *st, char *err, size_t errlen);
/* txlevel.c: the TX level over a restart ([txpower] index = last). */
int fd_level_file_read(const char *path, int *idx, char *name,
                       size_t namelen, double *dbm);
int fd_level_file_write(const char *path, unsigned idx,
                        const struct fd_txlevel *l);
/* The level to start with (index, or the stored level within what the
 * configuration allows), logged. */
unsigned fd_txlevel_start(struct fd_station *st);
/* The operator chose the current level: keep it in level_file. */
void fd_txlevel_store(struct fd_station *st);
/* RX LNA and PGA gain through the RF path helper ("rxgain LNA PGA"). */
int fd_rxgain_set(struct fd_station *st, int lna, int pga, char *err,
                  size_t errlen);
/* Start an I/Q tap of the samples that the PHY gets, at run time:
 * contiguous blocks (zeros while blanked) until max_bytes (0 = no limit)
 * or fd_iqtap_stop(). sc16: int16 I/Q pairs, full scale 1.0 = 32767,
 * clipped; else complex float32. Replaces a tap that runs. */
int fd_iqtap_start(struct fd_station *st, const char *path,
                   unsigned long long max_bytes, bool sc16, char *err,
                   size_t errlen);
void fd_iqtap_stop(struct fd_station *st);
/* One block for the tap (no-op without a tap); closes it at its limit. */
void fd_iqtap_write(struct fd_station *st, const fart_cf32_t *x, size_t n);
/* burstlog.c: the burst log to the file path (bytes: with the MPDU in
 * hex). Replaces a log that runs. 0, or -1 with err. */
int fd_blog_start(struct fd_station *st, const char *path, bool bytes,
                  char *err, size_t errlen);
void fd_blog_stop(struct fd_station *st);
/* A burst of the MPDU handed to the radio, modulated by phy. */
void fd_blog_tx(struct fd_station *st, fart_phy_t *phy, const uint8_t *mpdu,
                size_t len, fart_sample_t start, size_t nsamples, uint8_t phy_id);
/* The event tap of the receiving PHY (fart_phy_set_event_tap(), user st). */
void fd_blog_event(void *user, const struct fart_fe_event *ev);
/* The rx_cb of the PHY, with the indices of the PHY. */
void fd_blog_rx(struct fd_station *st, const uint8_t *frame, size_t len,
                const struct fart_phy_rx_meta *m);
/* The PHY of the receiver goes (a new profile): its open burst ends. */
void fd_blog_phy_gone(struct fd_station *st);
/* After the PHY got the block from index i0 to i1 (station clock). */
void fd_blog_block(struct fd_station *st, fart_sample_t i0, fart_sample_t i1);
int fd_atten_set(struct fd_station *st, double a1, double a2, char *err,
                 size_t errlen);
/* radio_sel.c: whether the radio is in use ([radio] active: tx = while
 * the operator transmitter switch is on, always = the whole run), and
 * the step that tells the RF path helper each change ("active 0|1").
 * The step sends nothing while a burst is on its way out. */
bool fd_radio_active(const struct fd_station *st);
/* "active" and "link" to the helper when their state changed. */
void fd_radio_active_step(struct fd_station *st);
/* rxsleep.c: RX sleep ([radio] rx_sleep). What holds the receiver awake
 * now (FD_RXH_*), and the names of the bits ("tx+spectrum", "-" for
 * none). fd_rx_step() runs in the station loop between blocks: the
 * station clock goes on while the radio sleeps, a hold wakes it, and
 * FD_RX_SLEEP_AFTER_MS without a hold puts it to sleep. fd_rx_wake()
 * wakes it now. Both return -1 only when the radio did not start again
 * (the station must stop). */
enum {
    FD_RXH_TX       = 1u << 0,  /* the transmitter switch is on        */
    FD_RXH_ALWAYS   = 1u << 1,  /* [radio] active = always             */
    FD_RXH_SPECTRUM = 1u << 2,  /* a client reads the spectrum         */
    FD_RXH_SCAN     = 1u << 3,
    FD_RXH_REC      = 1u << 4,  /* an I/Q recording                    */
    FD_RXH_IQTAP    = 1u << 5,
    FD_RXH_LISTEN   = 1u << 6,  /* "rx listen"                         */
    FD_RXH_PROFILE  = 1u << 7,  /* a profile change waits              */
    FD_RXH_LEAVE    = 1u << 8,  /* LEAVE frames after "tx off"         */
};
#define FD_RX_SLEEP_AFTER_MS 2000.0
#define FD_RX_LISTEN_MAX_S   60u
unsigned fd_rx_holds(const struct fd_station *st, double now_ms);
const char *fd_rx_hold_names(unsigned holds, char *buf, size_t len);
int fd_rx_step(struct fd_station *st, bool leaving);
int fd_rx_wake(struct fd_station *st, const char *why);
/* Seconds in the state now (awake or asleep). */
double fd_rx_state_s(const struct fd_station *st);
/* radio_sel.c: per-neighbour link numbers. */
struct fd_rxframe;
void fd_nbstat_rx(struct fd_station *st, const struct fd_rxframe *f);
void fd_nbstat_tx(struct fd_station *st, const uint8_t *mpdu, size_t len);
const struct fd_nbstat *fd_nbstat_find(struct fd_station *st, uint16_t addr);
void fd_station_set_traffic(struct fd_station *st, const struct fd_traffic *t);

/* CLOCK_MONOTONIC in ms. */
double fd_mono_ms(void);

#endif /* FARTD_STATION_H */
