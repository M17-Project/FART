/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fartd configuration. One "key = value" parser serves the INI file and
 * the command line (-o section.key=value). See configs/node-a.ini for all
 * keys with comments.
 */
#ifndef FARTD_CONFIG_H
#define FARTD_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "fart/mac.h"
#include "profile.h"

#define FD_NAME_MAX  32   /* incl. NUL, same as fart_chan_hello.name */
#define FD_PATH_MAX  108  /* sun_path */
#define FD_PEERS_MAX 32

#define FD_FILE_MAX   256
/* [net] ipv4 = auto: the node address H.L has 10.73.H.L/16 */
#define FD_IPV4_AUTO_NET    0x0A490000u
#define FD_IPV4_AUTO_PREFIX 16u
#define FD_ROUTES_MAX 4
/* the IPv4 route ioctl takes the metric + 1 in a short */
#define FD_ROUTE_METRIC_MAX 32766

/* A route that a client adds through the gateway of its hotspot: IPv4,
 * or IPv6 when v6 is set. prefix 0 = the default route. */
struct fd_route {
    bool     v6;
    uint32_t net;         /* IPv4, host byte order */
    uint8_t  net6[16];    /* IPv6 */
    uint8_t  prefix;
};

/* A static map entry: an IPv4 address or prefix (len4 32 for one
 * address), or an IPv6 prefix (len6 128 for one address) when v6 is
 * set. */
struct fd_peer {
    bool        v6;
    uint32_t    ipv4;     /* host byte order */
    uint8_t     len4;
    uint8_t     ipv6[16];
    uint8_t     len6;
    fart_addr_t addr;
};

/* [lan] default_route */
enum fd_lan_default {
    FD_LAN_DEFAULT_AUTO = 0,  /* when the hotspot gave a prefix and
                                 [client] route has an IPv6 default route */
    FD_LAN_DEFAULT_YES  = 1,
    FD_LAN_DEFAULT_NO   = 2,
};

/* [uplink] ipv4 and ipv6, [lan] ipv4: what the station forwards */
enum fd_fwd_mode {
    FD_FWD_OFF    = 0,    /* nothing                                    */
    FD_FWD_ROUTED = 1,    /* the datagrams keep their addresses         */
    FD_FWD_NAT    = 2,    /* IPv4 from the address of the outer interface
                             ([net] netfilter_cmd sets the NAT)         */
};

/* [net] ipv6 */
enum fd_ipv6_mode {
    FD_IPV6_OFF = 0,      /* IPv6 datagrams are dropped                 */
    FD_IPV6_ON  = 1,      /* link-local address, the prefix if any      */
};

/* [net] hc and [profile N] hc: IP header compression (FART-HC) */
enum fd_hc_mode {
    FD_HC_AUTO = 0,       /* the value of the profile (on for 1 to 6)   */
    FD_HC_OFF  = 1,
    FD_HC_ON   = 2,
};

/* Test traffic generator (payload type FART_PT_TEST). */
struct fd_traffic {
    bool        on;
    fart_addr_t dst;
    double      rate_pps; /* 0 = saturated: one MSDU always waits        */
    uint32_t    size;     /* MSDU bytes, >= FD_TEST_HDR_LEN (testmsdu.h) */
    uint64_t    count;    /* stop after this many MSDUs, 0 = no limit    */
    bool        echo;     /* the receiver sends each MSDU back (RTT)     */
    bool        udp;      /* as UDP/IPv4 datagrams through the IP adapter */
};

/* [mac] relay */
enum fd_relay_mode {
    FD_RELAY_OFF  = 0,         /* no relay                                */
    FD_RELAY_AUTO = 1,         /* hotspot: relay; client: through the
                                  hotspot to the stations it does not hear */
    FD_RELAY_ALL  = 2,         /* client: all unicast to other stations
                                  through the hotspot                     */
};

struct fd_config {
    /* [station] */
    char     name[FD_NAME_MAX];
    char     callsign[FART_MAC_CALLSIGN_MAX + 1];
    uint16_t address;          /* FART_ADDR_NONE = automatic              */
    char     address_file[FD_FILE_MAX]; /* where an automatic address that
                                  is not the hash of the callsign is kept
                                  over a restart, "" = nowhere            */
    uint16_t network_id;
    uint64_t seed;
    int      log_level;
    double   stop_after_s;     /* exit at this station time, 0 = never    */

    uint8_t  role;             /* enum fart_mac_role                      */

    /* [auth]: signed control frames (never encryption) */
    uint8_t  auth_mode;        /* enum fart_mac_auth_mode                 */
    char     auth_key[FD_FILE_MAX];   /* secret key file, "" = fartd-NAME.key
                                         when signing, else no key     */
    char     known_keys[FD_FILE_MAX]; /* known-keys file, "" =
                                         fartd-NAME.known_keys unless off */
    bool     auth_sign;        /* sign our control frames (default yes)   */
    char     auth_state_file[FD_FILE_MAX]; /* replay state, "" = none    */
    bool     auth_enroll;      /* ask unknown stations for their key      */
    uint32_t auth_max_skew_s;  /* 0 = do not compare the counter of a
                                  signature with the clock                */

    /* [hotspot] */
    char     net_name[FART_NET_NAME_MAX + 1];
    uint32_t beacon_interval_ms, challenge_lifetime_s, lease_time_s;
    uint32_t pool_ipv4_first;  /* host byte order                         */
    uint32_t pool_ipv4_count;  /* 0 = no IPv4 pool                        */
    bool     gateway_set;      /* false: the gateway is the own address   */
    uint32_t gateway;          /* host byte order, 0 = none               */
    uint8_t  pool_ipv6[16];
    uint8_t  pool_ipv6_len, pool_ipv6_client_len; /* client 0 = no pool   */
    uint64_t pool_ipn_first, pool_ipn_count;
    char     dtn_domain[40];
    uint8_t  beacon_mode;      /* enum fart_mac_beacon_mode               */
    uint32_t id_interval_s;    /* silent-id: identification BEACON        */
    uint32_t presence_timeout_ms; /* 0 = 3.5 HELLO intervals of a client  */
    bool     hotspot_open;     /* no: closed, the policy is require       */
    /* DNS servers for the ACCEPT; 0.0.0.0 stands for self, the IPv4
     * address of the hotspot on the radio link */
    uint8_t  dns4[FART_MAC_DNS4_MAX][4];
    uint8_t  dns4_n;
    uint8_t  dns6[FART_MAC_DNS6_MAX][16];
    uint8_t  dns6_n;

    /* [client] */
    char     net_want[FART_NET_NAME_MAX + 1]; /* network to join, "" = any */
    uint16_t join_request;     /* FART_REQ_* bits                         */
    uint32_t join_timeout_ms;
    uint32_t scan_max_ms;      /* longest probe interval, 0 = 30 s        */
    uint32_t assoc_hello_interval_ms; /* default 60 s, 0 = HELLO interval */
    struct fd_route route[FD_ROUTES_MAX]; /* via the gateway of the hotspot */
    unsigned nroutes;
    uint16_t route_metric;     /* kernel metric of these routes, 0..32766 */

    /* [radio] */
    char     backend[16];      /* an entry of the table, backend.h  */
    char     medium[FD_PATH_MAX];
    double   center_hz;        /* nominal carrier, for the status         */
    double   freq_corr_hz;     /* correction of this unit; "%f" in ctl_cmd
                                  is center_hz + freq_corr_hz             */
    uint32_t radio_rate;       /* 0 = the rate of the PHY profile         */
    /* alsa backend; "" and 0 = default of the backend (fart/radio.h) */
    uint32_t block_len;
    uint32_t tx_tail_us, rx_guard_us;
    char     rx_device[64], tx_device[64];
    uint32_t tx_buffer_us, tx_cushion_us, tx_key_lead_us;
    uint32_t rt_prio;
    double   tx_level, dc_corner_hz;
    bool     rx_conj, tx_conj;
    char     ctl_cmd[400];     /* RF path helper, "" = receive only       */
    bool     rx_sleep;         /* stop the stream while the radio is
                                  idle and nothing needs samples        */
    char     radio_active[8];  /* when the radio counts as in use, for the
                                  helper ("active 0|1"): "tx" = while the
                                  operator transmitter switch is on,
                                  "always" = the whole run (tests that
                                  start their own fartd)                 */
    char     tx_dc[320];       /* TX DC correction per TX power level:
                                  "I:Q, I:Q, ..." (fart/frontend.h); "" =
                                  none                                    */
    char     tx_dpd[256];      /* lookup table predistorter, table file
                                  (fart/dpd.h); "" = off                  */
    /* online TX DC calibration (txobs.h) */
    uint32_t tx_dc_every;      /* observe every Nth burst, 0 = off       */
    uint32_t tx_dc_lo_steps;   /* RX LO above the TX LO, steps           */
    uint32_t tx_dc_boot_shots; /* bursts of one bootstrap                */
    char     tx_dc_store[256]; /* file of the pairs, "" = none           */
    char     tx_dc_log[256];   /* one row per observation, "" = none     */
    double   die_temp_s;       /* SX1255 die temperature every this many
                                  s, 0 = off (txobs.h)                   */
    char     die_temp_ref[48]; /* CODE:CELSIUS, "" = none                */
    double   att1_db, att2_db; /* RX attenuators, < 0 = leave as they are */
    bool     sim_frontend;     /* virtual backend: model of the TX level,
                                  the RX gain and the overload
                                  (fart_radio_virtual_set_gain)          */
    double   sim_tx_ref_dbm;   /* level that leaves at the digital level  */
    bool     sim_helper;       /* virtual backend: start ctl_cmd as the RF
                                  path helper too, for tests of the helper
                                  requests (level, freq, span, rate). It
                                  switches nothing; without the key the
                                  virtual backend ignores ctl_cmd        */
    char     npu_dir[FD_FILE_MAX]; /* linht-m33: NPU networks, "" = none   */
    char     fe_cmd[200];      /* virtual-split: the front end process   */
    uint32_t fe_spectrum_ms;   /* virtual-split: rows of the front end at
                                  most this often, 0 = every window      */

    /* [txpower] */
    char     txpower_levels[400]; /* DBM:PA:MIXER_DB:DAC_DB:CAL, ...      */
    uint32_t txpower_index;    /* level at start                          */
    bool     txpower_last;     /* index = last: the level chosen last
                                  (level_file) at start, and every choice
                                  of "txpower" is stored there            */
    char     level_file[FD_FILE_MAX]; /* the level chosen last, for
                                  index = last                            */
    double   pa_off_loss_db;   /* loss of the TX path with the PA disabled,
                                  for the estimate of the PA-off levels   */
    bool     pa_allow;         /* calibrated levels with PA = 1 may be
                                  used                                    */
    double   pa_max_drive_db;  /* highest drive (mixer + DAC gain, dB) of
                                  a level with the PA                     */

    /* [phy] */
    uint32_t profile;          /* 0 = default profile of the PHY          */
    bool     carrier_cancel;   /* receiver: estimate and remove the carrier
                                  of the transmitter in each burst        */
    bool     warm_start;       /* receiver: header training from the
                                  channel of the last burst               */
    bool     rx_thread;        /* receiver: decoder of the linear profiles
                                  in a thread of its own                  */
    double   capture_db;       /* receiver: capture of a burst this much
                                  stronger than the open one; 0 = off     */
    double   low_if_hz;        /* the PHY works this far from the LO;
                                  0 = zero IF                             */
    char     rx_iq[32];        /* RX I/Q correction: "off", "blind" or
                                  "GAIN_DB:PHASE_DEG"                     */
    bool     cca_auto;         /* threshold = noise floor + cca_margin_db */
    double   cca_threshold_dbfs;
    double   cca_margin_db;
    double   cca_min_busy_us;  /* energy above the threshold this long
                                  before busy; < 0 = auto (cca.h)        */
    bool     cca_floor_min;    /* old noise floor estimator: the lowest
                                  block; for comparison only             */

    /* [mac]; 0 = default of the MAC */
    uint32_t slot_us, sifs_us, difs_us, turnaround_us, phy_rx_latency_us;
    uint16_t cw_min, cw_max;
    uint8_t  retry_limit;
    uint8_t  access;           /* enum fart_mac_access                    */
    uint32_t access_active_ms;
    uint8_t  access_open;
    uint32_t hello_interval_ms;
    uint32_t queue_limit;
    uint32_t rts_threshold, frag_threshold;
    uint32_t max_burst_ms;
    uint8_t  duty_cycle_pct;
    uint32_t duty_window_ms;
    uint32_t msdu_lifetime_ms;
    uint32_t neighbour_timeout_ms;
    bool     callsign_all;
    bool     ack_ber;          /* bit error rate byte in the ACK          */
    bool     ack_on_data_profile; /* ACK, BLOCK_ACK, CTS on the profile of
                                     the frame they answer                */
    /* [mac] rate selection (src/mac/rate.c) */
    char     rate[16];         /* "fixed", "arf", "snr-v", "softrate-v"   */
    char     rate_metric[16];  /* "goodput" or "energy"                   */
    double   rate_tx_power_ratio; /* energy: power more while keyed over
                                     the power all the time               */
    double   rate_loss_db;     /* estimate down per missing response      */
    uint32_t rate_fresh_ms, rate_stale_ms; /* age of a report             */
    bool     rate_outer_loop;  /* correct the curves by the losses        */
    uint8_t  rate_probe_every; /* try the next profile each N exchanges;
                                  0 = never                               */
    bool     rate_hold_retry;  /* first retransmission on the same profile */
    uint8_t  rate_min_profile, rate_max_profile; /* limits; 0 = none      */
    uint8_t  relay;            /* enum fd_relay_mode: relay through the
                                  hotspot (hotspot and client)            */
    bool     cope;             /* COPE network coding of relayed MSDUs    */
    bool     harq;             /* [phy] Chase combining in the receiver;
                                  [profile N] harq takes precedence       */
    bool     harq_ir;          /* [phy] incremental redundancy: combine
                                  bursts of any RV, send new RVs to
                                  stations that announce it; implies harq */
    bool     hello;
    bool     eifs;
    uint8_t  agg_max_frames;   /* MPDUs per aggregate, 1 = no aggregation;
                                  0 = the value of the profile            */
    uint32_t agg_max_airtime_ms; /* 0 = the value of the profile          */
    uint32_t agg_reorder_ms;   /* receiver: wait for a missing MSDU       */
    bool     qos;              /* traffic classes in the MAC queues       */
    bool     rdg;              /* reverse direction grant                 */
    uint32_t rdg_chain_ms;     /* 0 = default of the MAC                  */
    uint32_t qos_agg_cap_ms;   /* 0 = defaults of the MAC (fart/mac.h)    */
    uint32_t qos_target_ms;
    uint32_t qos_interval_ms;
    bool     ack_filter;       /* a newer TCP ACK replaces a waiting one  */
    uint8_t  eq_ff, eq_fb;     /* [phy] eq_taps; eq_ff 0 = the value of
                                  the profile                             */

    /* [profile N]: parameters of one PHY profile, see profile.h. The
     * general keys above are used for a profile without its own value. */
    struct fd_profile_params profile_params[FD_PROFILE_IDS];

    /* [net] */
    bool     tun;
    char     tun_name[16];
    bool     configure_if;     /* fartd sets address, MTU and link up     */
    uint8_t  ipv4[4];
    uint8_t  ipv4_prefix;      /* 0 = no IPv4 address                     */
    bool     ipv4_auto;        /* ipv4 = auto: 10.73.H.L/16 from the node
                                  address H.L, follows it                 */
    uint8_t  ipv6_mode;        /* enum fd_ipv6_mode                       */
    bool     ipv6_has_prefix;  /* ipv6_prefix is the on-link /64         */
    uint8_t  ipv6_prefix[8];   /* upper 64 bits of the radio prefix       */
    uint16_t ipv6_gateway;     /* node that takes the IPv6 datagrams that
                                  no rule maps; FART_ADDR_NONE = none    */
    uint8_t  hc;               /* enum fd_hc_mode, the general key        */
    uint32_t mtu;              /* 0 = min(1500, largest MSDU)             */
    uint32_t tun_backlog;      /* read the TUN while the MAC holds fewer
                                  MSDUs than this                         */
    uint32_t txqueuelen;       /* queue of the interface, packets; 0 =
                                  about 1.5 s of airtime                  */
    struct fd_peer peer[FD_PEERS_MAX];
    unsigned npeers;
    bool     ula;              /* the unique local prefix of the callsign */
    bool     nd_filter;        /* no neighbour discovery and MLD on air.
                                  "no" is for measurements only           */

    /* [lan]: the wired network behind the station */
    char     lan_if[16];       /* "" = none                               */
    bool     lan_has_prefix;   /* lan_prefix is one more /64 of the LAN   */
    uint8_t  lan_prefix[8];
    uint32_t lan_ra_interval_s;
    bool     lan_forward;      /* fartd switches IPv6 forwarding on       */
    uint8_t  lan_default;      /* enum fd_lan_default                     */
    uint16_t lan_ula_subnet;   /* subnet of the station ULA, 1..0xFFFF    */
    uint8_t  lan_ipv4;         /* enum fd_fwd_mode: off or nat (client)   */

    /* [uplink]: where a hotspot forwards to (uplink.c) */
    char     uplink_if[16];    /* "" = none                               */
    bool     uplink_auto;      /* the interface of the default route      */
    uint8_t  uplink_ipv4;      /* enum fd_fwd_mode                        */
    uint8_t  uplink_ipv6;      /* enum fd_fwd_mode: off or routed         */
    bool     uplink_forward;   /* fartd switches the forwarding on        */
    char     netfilter_cmd[FD_FILE_MAX]; /* [net]: the NAT program, ""=none */

    /* [monitor] */
    char     monitor_udp[128]; /* host:port of the Wireshark monitor, or
                                  up to 4 of them separated by
                                  commas; "" = off                      */

    /* [control] */
    char     control[FD_PATH_MAX]; /* "" = fartd-NAME.ctl, "none" = off  */

    /* [safety] */
    double   max_cpu_temp_c;   /* TX inhibit above this CPU temperature;
                                  0 = no check                            */
    char     cpu_temp_path[FD_PATH_MAX]; /* sysfs file, millidegrees C;
                                  "" = the thermal zone "cpu-thermal"     */
    bool     tx_enable;
    uint32_t tx_watchdog_ms;   /* 0 = longest burst of the MAC + 10 %     */
    uint32_t idle_tx_timeout_s;/* 0 = off                                 */

    /* [test] */
    struct fd_traffic traffic;
    char     burst_log[FD_PATH_MAX]; /* [test] burst_log, "" = off  */
    bool     burst_log_bytes;
    double   burst_log_max_mb;
    uint32_t burst_log_files;
    char     iq_tap[FD_PATH_MAX]; /* file for the RX samples that the PHY
                                     gets (complex float32, blanked blocks
                                     as zeros); "" = off. For debugging    */

    /* [busy] the busy channel detector (busy.h) */
    double   busy_share_pct;   /* busy at this share of foreign blocks    */
    double   busy_clear_pct;   /* clear again at or below this share      */
    uint32_t busy_window_s;    /* window of the share and the carrier     */
    double   busy_carrier_db;  /* carrier test: peak bin above the median */
    bool     busy_snapshot;    /* I/Q snapshot when the state turns busy  */

    /* [rec] I/Q recordings and snapshots (rec.c) */
    char     rec_dir[FD_FILE_MAX]; /* "" = no recordings                  */
    uint32_t rec_budget_mb;    /* SigMF data in rec_dir at most           */
};

/* One TX power level of [txpower] levels. */
#define FD_TXLEVELS_MAX 12
struct fd_txlevel {
    char   name[16];   /* the power, for people: "100mW", "-10dBm*"     */
    double dbm;        /* nominal power on the antenna connector        */
    bool   estimated;  /* dbm comes from the datasheet estimate ("est") */
    bool   pa;         /* external PA on                                */
    double mixer_db;   /* SX1255 TX mixer gain                          */
    int    dac_db;     /* SX1255 TX DAC gain                            */
    bool   calibrated; /* the power was measured on a dummy load        */
};
/* Parse "DBM:PA:MIXER_DB:DAC_DB:CAL, ..." (DBM a number or "est", CAL yes
 * or no). tx_level is the digital level of the radio, for the estimate.
 * Fills the names. Returns the number of levels (0 for an empty string),
 * or -1 for a bad string. */
int fd_txpower_parse(const char *s, double tx_level, double pa_off_loss_db,
                     struct fd_txlevel *out);
/* Estimate of the power on the antenna connector of a level without the
 * PA, in dBm:
 *   P = 5 + (MIXER_DB + 7.5) + DAC_DB + 20 log10(tx_level) - pa_off_loss_db
 * 5 dBm is the typical 1 dB compression point of the SX1255 output at the
 * highest mixer gain (-7.5 dB) and a DAC gain of 0 dB with a full-scale
 * signal; the mixer and DAC gains and the digital level lower it dB for
 * dB. pa_off_loss_db ([txpower] pa_off_loss_db) is the loss of the path
 * from the transceiver to the antenna when the PA is disabled: 0 for a
 * board without a PA stage, about 53 dB on the LinHT, where the signal
 * has to pass the switched-off PA. It is an estimate, not a measurement:
 * such a level has a "*" in its name. */
double fd_txpower_estimate_dbm(double mixer_db, int dac_db, double tx_level,
                               double pa_off_loss_db);
/* Make the name of a level from its power ("-10dBm*", "100mW"). */
void fd_txlevel_name(struct fd_txlevel *l);
/* A level may be used: PA-off levels always, PA levels only when the PA
 * is allowed, the level is calibrated and its drive (MIXER_DB + DAC_DB)
 * is not above [txpower] pa_max_drive_db. */
bool fd_txpower_allowed(const struct fd_txlevel *l, const struct fd_config *c);
/* Why a level may not be used, or NULL when it may. */
const char *fd_txpower_refusal(const struct fd_txlevel *l,
                               const struct fd_config *c);
/*
 * The level at start with [txpower] index = last. The stored level is
 * index sidx, name sname and power sdbm (the content of level_file; sidx
 * -1, sname "" and sdbm NAN when not known; no file: all three unknown).
 * It is found by index and name, else by name, else by its power. When
 * it may not be used now (fd_txpower_allowed()), the start level is the
 * highest allowed level at or below its power, else the lowest allowed
 * level. No stored level: level 0 if it is allowed, else the lowest
 * allowed one. Returns the index, or -1 when no level is allowed. why
 * (optional) gets the decision for the log; *limited is set when the
 * stored level was replaced by a lower one.
 */
int fd_txpower_pick_start(const struct fd_txlevel *lv, int n,
                          const struct fd_config *c, int sidx,
                          const char *sname, double sdbm, char *why,
                          size_t whylen, bool *limited);
/* Default of [txpower] pa_max_drive_db: the highest drive of a PA level.
 * Above it the bursts of the LinHT Rev C make false key presses. */
#define FD_PA_MAX_DRIVE_DB (-20.5)

void fd_config_defaults(struct fd_config *c);

/* The text of "fartd --help-config": every key with its default, its
 * values and its meaning, from config_keys.def and profile_keys.def. */
void fd_config_help(FILE *f);

/* Load an INI file on top of the current values. On error writes
 * "file:line: ..." to err and returns -1. */
int fd_config_load(struct fd_config *c, const char *path, char *err,
                   size_t errlen);

/* Set one key. `section` can be NULL when `key` is "section.key" or when
 * the key name is unique. Returns 0 or -1 (message in err). */
int fd_config_set(struct fd_config *c, const char *section, const char *key,
                  const char *val, char *err, size_t errlen);

/* Check ranges and fill derived values. */
int fd_config_finish(struct fd_config *c, char *err, size_t errlen);

/* Value helpers, also for the control socket. */
int fd_parse_addr(const char *s, uint16_t *out);       /* hex/dec or "auto" */
int fd_parse_ipv4(const char *s, uint32_t *out);       /* host byte order   */
/* "A.B.C.D[/LEN]" (LEN 32 without it; the host bits are cleared) and
 * "IPV6[/LEN]" (128 without it). 0 or -1. */
int fd_parse_ipv4_net(const char *s, uint32_t *net, uint8_t *len);
int fd_parse_ipv6_net(const char *s, uint8_t net[16], uint8_t *len);
int fd_parse_traffic(const char *s, struct fd_traffic *t); /* dst,rate,size[,count[,echo|udp]] */

#endif /* FARTD_CONFIG_H */
