/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Station model: the values that the field UI shows, parsed from the
 * fartd control socket reply ("section.key=value" lines and table rows).
 * No I/O here, so the host tests can feed recorded replies.
 */
#ifndef FU_MODEL_H
#define FU_MODEL_H

#include <stdbool.h>
#include <stddef.h>

#define FU_MAX_NB 16
#define FU_MAX_SX 16           /* strangers of "keys" (FART_MAC_STRANGERS_MAX) */
#define FU_MAX_KEYS 32
#define FU_FP_LEN 20           /* fingerprint "7K3M-Q9TX-B2HD-0VNC" + NUL */
#define FU_MAX_CL 16           /* client slots of a hotspot ("client" rows) */
#define FU_MAX_NET 8           /* networks heard ("network" rows,
                                * FART_MAC_NETS_MAX) */
#define FU_NAME_LEN 33         /* network name: 32 characters + NUL */

struct fu_neighbour {
    unsigned addr;
    char callsign[16];
    char ipv4[20];             /* without the prefix, "" if unknown */
    double last_heard_s;
    double rssi_db;
    double snr_db;
    double cfo_hz;
    long long rx_frames;       /* -1 if fartd does not report it */
    long long tx_retry;        /* -1 if fartd does not report it */
    bool has_cfo;
    /* the PHY profile of our last DATA frame to it and of its last DATA
     * frame to us (neighbour.tx_profile, rx_profile); 0 = none yet, or
     * not reported. tx_profile is set by the rate selection only */
    unsigned tx_profile, rx_profile;
    /* signed control frames ("neighbours" of fartd; "" = not reported) */
    char auth[16];             /* verified, unknown-key, unsigned */
    char key_id[17];           /* 16 hex digits, "" = none */
    char fp[FU_FP_LEN];        /* fingerprint, "" = unknown */
    char key_state[10];        /* verified, heard, denied, "" = no key */
    bool auth_req;             /* the station runs require */
    char role[8];              /* announced role: peer, client, hotspot
                                * (neighbour.role; a stranger whose last
                                * frame was a BEACON: hotspot) */
    bool partner;              /* this station exchanges data with it
                                * (neighbour.partner) */
    bool joined;               /* a stranger that asked a hotspot to join
                                * (stranger.joined) */
    double asked_key_age_s;    /* it asked for our key so long ago, -1 */
    /* from the stranger row of the same address ("keys") */
    bool refused;              /* passes=0: not a neighbour, only a
                                * stranger */
    char why[16];              /* unsigned, unknown-key, denied,
                                * bad-signature, clock, not-hotspot, "" */
    bool key_changed;          /* another verified key has its callsign */
};

/* A key of the known-keys file of fartd ("key" rows of "keys"). */
struct fu_known_key {
    char callsign[16];
    char fp[FU_FP_LEN];
    char id[17];
    char state[10];            /* verified, heard, denied */
    bool hotspot;
    bool present;              /* a station with this key is heard */
    long long since;
};

/* The association ("assoc" of fartd): on a client with its hotspot, on a
 * hotspot its own network. Text "" = '-' or not reported, number -1 = not
 * reported. */
struct fu_assoc {
    char state[12];            /* client: off, scan, joining, associated,
                                * rejected */
    unsigned hotspot;          /* client: node address, 0 = none */
    char hotspot_callsign[16];
    char network_name[FU_NAME_LEN];
    char network_want[FU_NAME_LEN];   /* client: any or a name */
    int closed;                /* 0, 1 */
    int open;                  /* hotspot: [hotspot] open */
    char reject_reason[20];    /* client: none, unknown-key, ... */
    double lease_left_s;
    char ipv4[24];             /* with the prefix length */
    char gateway[20];
    char dns[40];
    int uplink;                /* the UPLINK bit of the BEACON */
    int clients;               /* hotspot: clients with a lease */
};

/* A client slot of a hotspot ("client" rows). */
struct fu_client {
    unsigned addr;
    char callsign[16];
    bool active;               /* the lease runs */
    bool present;              /* heard within the presence timeout */
    double lease_left_s;
    char ipv4[24];             /* with the prefix length, "" = none */
    char auth[16];
    char key[17];
};

/* A network heard ("network" rows): the BEACON of a hotspot. */
struct fu_network {
    unsigned addr;
    char callsign[16];
    char name[FU_NAME_LEN];    /* "" = no name */
    bool closed, uplink;
    char offer[24];
    char auth[16];             /* verified, unknown-key, unsigned */
    char key_state[10];        /* verified, heard, denied, "" */
    bool key_hotspot;
    char fp[FU_FP_LEN];
    double rssi_db, snr_db, age_s;
    bool selected;             /* client: the one it joins or joined */
    char reject[20];           /* the last REJECT, "" = none */
};

struct fu_mac {
    unsigned long long msdu_queued, msdu_sent, msdu_delivered, msdu_dropped;
    unsigned long long msdu_bytes_delivered;
    unsigned long long tx_mpdu, rx_mpdu, tx_data, rx_data, tx_retry, tx_fail;
    unsigned long long ack_timeout, rx_bad, rx_dup, queue_full, cca_busy;
    /* channel access: our DATA accesses and their measured wait; the DATA
     * frames of received aggregates and the BLOCK_ACKs we sent (one per
     * aggregate of the other station) */
    unsigned long long access_n, rx_agg_mpdu, tx_ba;
    double access_wait_s;
    double airtime_tx_s, tx_duty;
};

struct fu_phy {
    unsigned long long detected, crc_ok, crc_fail, header_errors, bursts_tx;
    double raw_bit_rate;
    double noise_floor_dbfs;
};

/*
 * Load of the channel and of the MAC, for the link quality (linkq.h).
 * Counters as doubles; NAN = fartd does not report it.
 */
struct fu_load {
    double blocks;             /* phy.blocks: radio blocks processed */
    double blocks_busy;        /* phy.blocks_cca_busy: carrier sense busy
                                * (frames of others, energy); not our own
                                * TX blocks */
    double msdu_delay_s;       /* mac.msdu_delay_s: summed MAC delay of the
                                * acknowledged unicast MSDUs */
    /* timing of the MAC (us), for the RTT of an idle channel */
    double access_wait_us;     /* mean wait for the medium under contention */
    double sifs_us, ack_air_us, rx_latency_us;
    double data_air_ping_us;   /* a small IP packet (84 bytes) */
};

struct fu_test_counters {
    bool traffic_on;
    unsigned long long tx, tx_bytes, tx_refused;
};

struct fu_station {
    bool valid;                /* the last poll got an "ok" reply */
    char callsign[16];
    char name[16];
    char phy_name[24];
    char backend[16];          /* radio backend of fartd (status.backend),
                                * "" = not reported */
    char ipv4[24];             /* own address with prefix */
    char tun[16];
    char inhibit_reason[16];   /* "none", "operator", "idle", "temp" */
    char txpower[16];          /* TX power level name, "" = unknown */
    int txpower_pa;            /* 1 = external PA on, 0 = off, -1 = unknown */
    int txpower_index;         /* -1 = unknown */
    double txpower_dbm;        /* of the level, NAN = unknown */
    /* RX path ("radio" of fartd): attenuators, LNA and PGA gain (-1 = the
     * default of the helper, -2 = unknown) */
    double att1_db, att2_db;   /* NAN = unknown */
    int rx_lna_db, rx_pga_db;
    char txdc_state[12];       /* TX carrier calibration of the level:
                                * off, none, boot, converge, track;
                                * "" = not reported */
    unsigned addr;
    /* node address of this station ("status.address_*" of fartd) */
    char addr_mode[8];         /* "auto", "fixed"; "" = an older fartd */
    char addr_state[12];       /* "ok", "tentative", "conflict" */
    char addr_with[20];        /* the other station of the last conflict,
                                * "-" = none */
    unsigned long long addr_moved; /* address changes of this fartd */
    unsigned profile;
    /* the profiles that the rate selection of fartd chooses from
     * (mac.rate_profile_lo, _hi); 0 = no selection, every DATA frame
     * goes on `profile` */
    unsigned rate_lo, rate_hi;
    unsigned radio_rate_fixed; /* the only radio rate of the backend, a
                                * profile runs when its sample rate divides
                                * it; 0 = any rate, or not reported */
    double rf_center_hz;       /* 0 = unknown */
    double freq_corr_hz;       /* correction of this unit, Hz */
    double occupied_bw_hz;     /* of the profile in use; 0 = unknown */
    unsigned hello_ms;         /* HELLO interval now; 0 = unknown */
    bool tx_enable;
    bool tx_active;
    unsigned long queue_len;
    unsigned max_msdu;
    double time_s;
    unsigned long pid;         /* process of this fartd: another one after
                                * every start, 0 = none seen */
    /* the busy channel detector ("status.busy_*" of fartd): state
     * "unknown", "clear", "busy" ("" = an older fartd), cause "share",
     * "carrier", "share+carrier" or "-"; NAN = not reported */
    char busy_state[12];
    char busy_cause[16];
    double busy_share_pct;
    double busy_carrier_db;
    bool scan;                 /* the receiver is tuned away (waterfall) */
    /* RX sleep of fartd ([radio] rx_sleep): "awake" or "asleep" ("" = an
     * older fartd), and the seconds in that state (NAN = not reported) */
    char rx_state[8];
    double rx_state_s;
    /* roles: status.role and status.uplink ("" = not reported, "-" = no
     * uplink and no NAT); the uplink section; the silent hotspot */
    char role[8];
    char uplink[10];
    char uplink_if[16];        /* uplink.interface, "" = none */
    char uplink_ipv4[8];       /* routed, nat, off */
    char wake_state[10];       /* hotspot: periodic, silent, awake */
    int wake_clients_present;  /* hotspot: -1 = not reported */
    struct fu_assoc assoc;
    struct fu_client cl[FU_MAX_CL];
    size_t n_cl;
    struct fu_network net[FU_MAX_NET];
    size_t n_net;
    struct fu_mac mac;
    struct fu_phy phy;
    struct fu_test_counters test;
    struct fu_load load;
    struct fu_neighbour nb[FU_MAX_NB];
    size_t n_nb;
    /* signed links: the policy and the own key ("auth" of fartd) */
    char auth_mode[16];        /* off, verify-if-known, require; "" = an
                                * older fartd */
    int auth_sign;             /* 1 = signs, 0 = not, -1 = unknown */
    char auth_fp[FU_FP_LEN];   /* own fingerprint, "-" = no key */
    /* the reply of "keys": known keys and the strangers (both kinds:
     * refused ones and those that pass, which are neighbours too) */
    bool keys_valid;
    struct fu_known_key keys[FU_MAX_KEYS];
    size_t n_keys;
    struct fu_neighbour sx[FU_MAX_SX];
    size_t n_sx;
};

/*
 * Parse one reply of the "all" command (or of any subset) into st.
 * Values that the reply does not contain keep their old value, except the
 * tables: the neighbour table is replaced when the reply has neighbour
 * rows or a status section, the client and network tables when it has
 * their rows or an assoc section. Returns 0 for an "ok" reply, -1 for an
 * error reply.
 */
int fu_model_parse(struct fu_station *st, const char *reply);

/*
 * Parse the reply of "keys" (also the reply of trust, deny and forget):
 * the key and stranger rows replace st->keys and st->sx. The neighbours
 * get the reason and key_changed of their stranger row and a missing
 * fingerprint from the key list (fu_model_parse() does the same with the
 * last keys). Returns 0, or -1 for an error reply (nothing changes).
 */
int fu_model_parse_keys(struct fu_station *st, const char *reply);

/* A station by its node address: a neighbour, else a refused stranger
 * (st->sx with refused set). NULL when neither has it. */
const struct fu_neighbour *fu_station_find(const struct fu_station *st,
                                           unsigned addr);

/* The client slot of a node address, NULL when there is none. */
const struct fu_client *fu_client_find(const struct fu_station *st,
                                       unsigned addr);

/* True while the rate selection of fartd runs: the profile of a DATA
 * frame is chosen for each neighbour, st->profile is where it starts. */
bool fu_rate_auto(const struct fu_station *st);

/* Set the fields that a reply only sometimes has to "unknown". */
void fu_model_init(struct fu_station *st);
void fu_load_init(struct fu_load *l);

/*
 * RX gain reduction R in dB, as the field test counts it: both
 * attenuators plus the LNA and PGA gain below their base of 48 and 24 dB
 * (the gains of the helper command; -1 = that base). NAN when fartd did
 * not report the attenuators.
 */
#define FU_RX_LNA_BASE 48
#define FU_RX_PGA_BASE 24
double fu_rx_reduction(const struct fu_station *st);

/* Answer of "txpower ..." (also accepted inside "all"). */
struct fu_txpower {
    bool ok;                   /* "ok" reply with a level name */
    char name[16];
    int index;                 /* -1 = unknown */
    int pa;                    /* -1 = unknown */
    char error[48];            /* fartd error text, "" if ok */
    bool unsupported;          /* fartd does not know the command */
};

void fu_txpower_parse(struct fu_txpower *t, const char *reply);

/* The answer of "busy": the busy channel detector. */
struct fu_busy {
    bool valid;
    char state[12];            /* unknown, clear, busy */
    char cause[16];            /* share, carrier, share+carrier, - */
    double share_pct, fart_pct, window_s;
    double peak_dbfs, floor_dbfs;
    double carrier_db, carrier_hz;
};
/* 0, or -1 when the answer is not "ok" or has no busy.state. */
int fu_busy_parse(struct fu_busy *b, const char *reply);

/* The answer of "rec": the I/Q recording of fartd. */
struct fu_rec {
    bool valid;
    bool active;
    bool has_dir;              /* [rec] dir is set: recording possible */
    double seconds;            /* of the recording now */
    double left_s;             /* recording time left (budget, disk) */
    double used_mb, budget_mb;
    char path[200];            /* of the recording now, "" = none */
};
int fu_rec_parse(struct fu_rec *r, const char *reply);

/*
 * Transmitter state line: "TX ON", or "TX INH <reason>" with the fartd
 * status.tx_inhibit_reason ("operator", "idle", "temp" = over-temperature).
 */
void fu_fmt_tx_state(char *buf, size_t len, const struct fu_station *st);

/*
 * True when fartd itself holds the transmitter off (idle timeout or
 * over-temperature): "tx on" from the operator does not lift that.
 */
bool fu_tx_auto_inhibit(const struct fu_station *st);

/* Format helpers shared by the UI and the event log. */
void fu_fmt_freq(char *buf, size_t len, double hz);
void fu_fmt_rate(char *buf, size_t len, double bit_s);
void fu_fmt_age(char *buf, size_t len, double s);
/* A byte count in short human units: "512B", "12.3k", "4.5M", "1.2G". */
void fu_fmt_bytes(char *buf, size_t len, double bytes);
/* Date and time for STA: "2026-11-20 09:15 CET" with the zone of the
 * system, or "2026-11-20 08:15Z" when the zone is UTC (or unknown). */
void fu_fmt_clock(char *buf, size_t len, long t, bool utc_only);

#endif
