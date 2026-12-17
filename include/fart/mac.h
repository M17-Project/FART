/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * MAC API. The MAC is a pure state machine: no sockets, no threads, no
 * wall clock. Time is the sample index (fart/iq.h). The daemon calls the
 * MAC once per radio block (tick) and when the PHY decodes a frame. The
 * MAC answers through the callbacks in struct fart_mac_ops.
 *
 * Because the MAC is pure, unit tests and the frame-level simulator can
 * drive N MAC instances in one process, deterministically.
 *
 * The frame format is in src/mac/mac_frame.h. The state machines and the
 * timing derivation are in src/mac/mac.c.
 *
 * Call order in one daemon iteration (one radio block):
 *
 *   1. fart_mac_tx_done()   if the last sample of our burst left in the
 *                           block before
 *   2. fart_mac_rx() / fart_mac_rx_bad()   for each burst the PHY closed
 *   3. fart_mac_tick()      exactly once, now = end of the RX block
 *
 * The MAC calls ops->transmit() only from fart_mac_tick(). The burst
 * starts at the block boundary `now` of that tick. Do not call the MAC
 * from inside a callback.
 */
#ifndef FART_MAC_H
#define FART_MAC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fart/iq.h"

typedef struct fart_mac fart_mac_t;

/* Node address on the link. 0x0000 is reserved, 0xFFFF is broadcast. */
typedef uint16_t fart_addr_t;
#define FART_ADDR_NONE      0x0000u
#define FART_ADDR_BROADCAST 0xFFFFu

/* Largest MSDU the MAC accepts (also limited by 16 fragments). */
#define FART_MAC_MSDU_MAX   2304u
/* Longest callsign, without the NUL. Long enough for a callsign with a
 * prefix and a suffix, for example a visitor's "prefix/call/P". */
#define FART_MAC_CALLSIGN_MAX 16u

/* Events for ops->event(). */
enum fart_mac_event {
    /* Another station uses our address: a frame with our address and
     * another UID was heard, a neighbour reported it, or the hotspot
     * refused the JOIN for it. fart_mac_get_addr_info() has the details. */
    FART_MAC_EV_ADDR_CONFLICT = 1,
    /* The own address changed: the MAC moved after a conflict (only with
     * an automatic address), or fart_mac_set_addr() was called. */
    FART_MAC_EV_ADDR_CHANGED  = 2,
    /* A neighbour was not heard for the neighbour timeout. */
    FART_MAC_EV_NEIGHBOUR_LOST = 3,
    /* --- hotspot mode and signed control frames (see below) --- */
    /* Client: the hotspot `addr` sent ACCEPT. fart_mac_get_assoc() has
     * the assignments (IPv4, gateway, IPv6 prefix, DTN node id, lease).
     * The event comes for the first ACCEPT and for an ACCEPT of a
     * renewal that changed an assignment. */
    FART_MAC_EV_ASSOCIATED = 4,
    /* Client: the hotspot `addr` sent REJECT; the reason is in
     * fart_mac_get_assoc(). The client tries again after a hold-off. */
    FART_MAC_EV_REJECTED = 5,
    /* Client: half of the lease is over, the renewal starts. */
    FART_MAC_EV_LEASE_RENEW = 6,
    /* Client: the association ended: the lease ran out, the hotspot
     * restarted or left, or it rejected the renewal. The assignments
     * are not valid any more. */
    FART_MAC_EV_DISASSOCIATED = 7,
    /* Hotspot: the station `addr` is a new client (fart_mac_get_clients()). */
    FART_MAC_EV_CLIENT_JOINED = 8,
    /* Hotspot: the client `addr` sent LEAVE or its lease ran out. */
    FART_MAC_EV_CLIENT_LEFT = 9,
    /* Hotspot: a JOIN of `addr` was answered with REJECT. */
    FART_MAC_EV_JOIN_REJECTED = 10,
    /* A control frame of `addr` did not pass the authentication policy
     * and was dropped. */
    FART_MAC_EV_AUTH_FAIL = 11,
    /* A station that the policy keeps out, or a station with a key that
     * is not known, is new in the list of strangers, or it showed its
     * public key (fart_mac_get_strangers()). */
    FART_MAC_EV_STRANGER = 12,
    /* A frame of `addr` broke the pin of a verified station and was
     * dropped (fart_mac_get_pin_alert()). The operator should see it. */
    FART_MAC_EV_AUTH_PIN = 13,
};

/*
 * Signed control frames
 * ---------------------
 * HELLO, BEACON, LEAVE, JOIN, ACCEPT and REJECT can carry an AUTH TLV:
 * an Ed25519 signature of the frame. DATA, ACK, RTS and CTS are never
 * signed. Nothing is ever encrypted. The byte layout and the signed
 * bytes are in src/mac/mac_frame.h.
 *
 * The MAC does no cryptography. It calls the four hooks below; the
 * daemon connects them to fart/crypto.h, a test connects stubs.
 */
#define FART_AUTH_KEYID_LEN  8u   /* first 8 bytes of the public key      */
#define FART_AUTH_SIG_LEN    64u
#define FART_AUTH_NONCE_LEN  8u   /* beacon challenge, client nonce       */
#define FART_AUTH_PUBKEY_LEN 32u  /* Ed25519 public key (PUBKEY TLV)      */
#define FART_NET_NAME_MAX    32u  /* network name in the BEACON           */
#define FART_DTN_EID_MAX     63u  /* dtn:// endpoint id, without the NUL  */
#define FART_MAC_CLIENTS_MAX 64u  /* associations of one hotspot          */
#define FART_MAC_DNS4_MAX    3u   /* IPv4 DNS servers in one ACCEPT        */
#define FART_MAC_DNS6_MAX    2u   /* IPv6 DNS servers in one ACCEPT        */

/*
 * Text from the air. Three texts of another station reach the log, the
 * control socket and the screens: its callsign, the network name of a
 * BEACON and the DTN name of an ACCEPT. The answers of the control
 * socket are lines of "column=value" words, so a blank in such a text
 * would add a column, a newline a row, and an escape sequence would
 * reach the terminal of the operator.
 *
 *   callsign       1 to 16 characters of A-Z, 0-9, '-', '/' and '.'
 *                  (the CALLSIGN TLV, and the callsign field, which can
 *                  carry nothing else)
 *   network name   up to FART_NET_NAME_MAX bytes, and
 *   DTN name       up to FART_DTN_EID_MAX bytes of printable ASCII
 *                  without the blank, 0x21 to 0x7E
 *
 * A control frame with another text is malformed. It is dropped in
 * every mode of the policy before it changes a table, and counted in
 * rx_malformed for the callsign and in rx_bad_text for the two names. The own configuration is checked against the same
 * rule (network name, wanted network, DTN domain), so that no station
 * sends what the others drop. fart_mac_text_ok() is the check for the
 * network name and the DTN name.
 */
bool fart_mac_text_ok(const char *text, size_t len);

/* Result of ops->verify(). */
enum fart_mac_verify {
    FART_VERIFY_OK          = 0,
    FART_VERIFY_UNKNOWN_KEY = 1, /* no key with this key id               */
    FART_VERIFY_BAD_SIG     = 2,
    FART_VERIFY_DENIED      = 3, /* good signature, but the key is denied */
};

/* What ops->verify() knows about a key. */
struct fart_mac_key_info {
    char     callsign[17];       /* owner of the key, upper case          */
    uint32_t flags;              /* FART_MAC_KEY_F_*                      */
};
#define FART_MAC_KEY_F_HOTSPOT 0x0001u /* may sign BEACON, ACCEPT, REJECT */

/* Authentication state of a neighbour or a client. */
enum fart_mac_auth_state {
    FART_AUTH_UNSIGNED    = 0,   /* no AUTH TLV, or the policy is "off"   */
    FART_AUTH_UNKNOWN_KEY = 1,   /* signed, but we do not have the key    */
    FART_AUTH_VERIFIED    = 2,   /* good signature of a known key, and
                                    the callsign is the one of the key    */
};

struct fart_mac_ops {
    /* Bytes on air for an MPDU of `len` bytes, in samples (from the PHY). */
    size_t (*airtime)(void *user, size_t len);

    /* Start a burst at the next block boundary. The daemon modulates the
     * MPDU and sends it; it calls fart_mac_tx_done() when the last
     * sample has left. Only one burst at a time. The MPDU buffer stays
     * valid until fart_mac_tx_done(). Return -1 if the radio can not
     * send now (the MAC then does a normal retry). Return 0 for a burst
     * that starts at the block boundary, or the number of samples by
     * which its start is late (a radio that needed more time than its
     * cushion to get the burst ready): the MAC then moves the end of
     * the burst, and with it the response timeout, by this time. */
    int    (*transmit)(void *user, const uint8_t *mpdu, size_t len);

    /* A complete MSDU arrived (after reassembly and duplicate removal). */
    void   (*deliver)(void *user, fart_addr_t src, uint8_t payload_type,
                      const uint8_t *msdu, size_t len);

    /* Optional: a HELLO or BEACON of a partner was heard (see "Roles" in
     * src/mac/mac_frame.h). `tlv` is the TLV area of the frame (see
     * fart_mac_tlv_find()). The IP adapter takes the IPv4 address of the
     * neighbour from it. The frame has passed the authentication policy.
     * A neighbour that becomes a partner later is told with the TLVs
     * CALLSIGN, CAPS and IPV4 rebuilt from the table. `tlv` NULL: the
     * partner left (LEAVE, timeout) or is no partner any more. */
    void   (*neighbour)(void *user, fart_addr_t addr, const uint8_t *tlv,
                        size_t tlv_len);

    /* Optional: enum fart_mac_event. `addr` is the address in question
     * (for ADDR_CHANGED: the new own address). */
    void   (*event)(void *user, int event, fart_addr_t addr);

    /* --- responses on the profile of the frame they answer; optional,
     * both or none (FART_MAC_F_RESP_PROFILE) --- */

    /* Airtime of an MPDU of `len` bytes on the PHY profile `profile`, in
     * samples, as airtime(). 0 = the station cannot send this profile
     * (another group of profiles, or no such profile). */
    size_t (*airtime_profile)(void *user, uint8_t profile, size_t len);
    /* As transmit(), but the backend sends the burst on the PHY profile
     * `profile`.
     * The radio settings (TX power, frequency, DC correction) are those
     * of every other burst of the station. */
    int    (*transmit_profile)(void *user, const uint8_t *mpdu, size_t len,
                               uint8_t profile);

    /* --- signed control frames; all optional --- */

    /* Sign `msg` with the key of this station (auth_key_id in the
     * configuration). Returns 0, or -1 if there is no key. */
    int    (*sign)(void *user, const uint8_t *msg, size_t len,
                   uint8_t sig[FART_AUTH_SIG_LEN]);
    /* Find the key with `key_id` and check the signature of `msg`.
     * Returns enum fart_mac_verify. For FART_VERIFY_OK it fills *info. */
    int    (*verify)(void *user, const uint8_t key_id[FART_AUTH_KEYID_LEN],
                     const uint8_t *msg, size_t len,
                     const uint8_t sig[FART_AUTH_SIG_LEN],
                     struct fart_mac_key_info *info);
    /* Check the signature of `msg` with the public key `pub`, a key
     * that is not in the database (the PUBKEY TLV of a stranger).
     * Returns 0 if the signature is good. Without this hook a PUBKEY
     * TLV is ignored. */
    int    (*verify_pub)(void *user,
                         const uint8_t pub[FART_AUTH_PUBKEY_LEN],
                         const uint8_t *msg, size_t len,
                         const uint8_t sig[FART_AUTH_SIG_LEN]);
    /* Optional: the public key of a key id that the station heard
     * before and nobody has confirmed (a "heard" key). Returns true and
     * fills pub. The station is then a stranger with a public key from
     * its first frame, without a KEY_REQUEST. */
    bool   (*heard_key)(void *user, const uint8_t key_id[FART_AUTH_KEYID_LEN],
                        uint8_t pub[FART_AUTH_PUBKEY_LEN]);
    /* True if a verified key is known for this callsign. Such a
     * callsign must sign its frames with that key, see the pin rules at
     * enum fart_mac_auth_mode. */
    bool   (*callsign_has_key)(void *user, const char *callsign);
    /* Fill `buf` with random bytes that nobody can predict (beacon
     * challenge, client nonce). Without this hook the MAC uses its
     * seeded generator: good for tests, not for a real network. */
    void   (*random)(void *user, uint8_t *buf, size_t len);
    /* Optional: true if the new MSDU makes the waiting MSDU `old` useless
     * (fartd: a newer TCP acknowledgement). Both have the payload type
     * `pt` and the same destination. *flow tells if both belong to one
     * flow. The new one takes the place of `old` in the queue if `old` is
     * the last waiting MSDU of the flow and has the same length and class,
     * so the MSDUs of a flow stay in order. */
    bool   (*replaces)(void *user, uint8_t pt, const uint8_t *msdu, size_t len,
                       const uint8_t *old, size_t old_len, bool *flow);
};

/* Defaults for the fields of fart_mac_config that are 0. */
/* Channel access (see "Channel access" in src/mac/mac.c). */
enum fart_mac_access {
    FART_MAC_ACCESS_ORDER = 0, /* the active stations send in their own
                                  slots, in a fixed order; the others
                                  and every repetition in the open slot;
                                  a short idle time after the last frame
                                  of an exchange                        */
    FART_MAC_ACCESS_RANDOM,    /* random backoff from cw_min after DIFS
                                  (CSMA/CA as in IEEE 802.11)           */
};
#define FART_MAC_DEF_ACCESS_ACTIVE_MS 2000u
#define FART_MAC_DEF_ACCESS_OPEN   2u
#define FART_MAC_DEF_CW_MIN        31u
#define FART_MAC_DEF_CW_MAX        255u
#define FART_MAC_DEF_RETRY_LIMIT   7u
#define FART_MAC_DEF_HELLO_MS      10000u
/* The HELLO is the periodic identification of the station. A longer
 * interval than this (10 minutes) is clamped to it. */
#define FART_MAC_HELLO_MAX_MS      600000u
#define FART_MAC_HELLO_MIN_MS      200u
#define FART_MAC_DEF_QUEUE_LIMIT   32u
#define FART_MAC_DEF_MAX_BURST_US  1000000u
/* Block acknowledgement: size of the sequence window and of the bitmap
 * in the BLOCK_ACK frame; the largest number of MPDUs in one aggregate. */
#define FART_MAC_BA_WINDOW         64u
/* Time the receiver keeps MSDUs that wait for an earlier one, from the
 * last frame of the sender. */
#define FART_MAC_DEF_REORDER_MS    10000u
/* Longest aggregate: about the time in which the channel of a handheld
 * station stays the same. */
#define FART_MAC_DEF_AGG_AIRTIME_US 250000u
/* Traffic classes: longest aggregate while interactive MSDUs come. */
#define FART_MAC_DEF_QOS_AGG_CAP_MS 100u
/* longest exchange in which a reverse grant is answered with another */
#define FART_MAC_DEF_RDG_CHAIN_MS  500u
/* Combined decodes for which an aggregate waits longer for its
 * BLOCK_ACK. The receiver decodes the MPDUs as they come, most
 * retransmissions decode without a combination, and the decode of one
 * overlaps the airtime of the next, so the answer does not come later
 * with more retransmitted MPDUs (measured on two LinHT units over a
 * cable: at most two combinations and 35 ms in one answer, also with 5
 * to 16 repeated MPDUs). */
#define FART_MAC_DEF_HARQ_RX_COMBINES 2u
/* Positions of an aggregate with loss counters of their own; the last
 * one counts all later MPDUs. */
#define FART_MAC_AGG_POS           16u

/* Flags in fart_mac_config.flags. All the flags are defined here, one
 * bit each. */
#define FART_MAC_F_NO_HELLO  0x0001u /* do not send HELLO frames          */
#define FART_MAC_F_NO_EIFS   0x0002u /* ignore fart_mac_rx_bad()          */
/* Put the callsign in every frame we send (11 bytes, see mac_frame.h).
 * For administrations that want the callsign in each frame. All
 * stations of a network should use the same setting, because it changes
 * the airtime of the ACK. Frames with the field are always received. */
#define FART_MAC_F_CALLSIGN_ALL 0x0004u
/* Aggregate towards every station, also one that did not announce
 * FART_CAP_BLOCK_ACK in a HELLO (a network without HELLO frames, tests). */
#define FART_MAC_F_AGG_ALL   0x0008u
/* Do not announce FART_CAP_BLOCK_ACK and do not aggregate: the station
 * behaves as one that was built before the block acknowledgement. */
#define FART_MAC_F_NO_BLOCK_ACK 0x0010u
/* Announce FART_CAP_HARQ: the PHY of this station combines a failed
 * burst with its retransmission (fart_phy_set_harq()). */
#define FART_MAC_F_HARQ      0x0020u
/* HARQ with incremental redundancy: announce FART_CAP_HARQ_IR (the PHY
 * combines bursts of any redundancy version, fart_phy_set_harq() with
 * ir), and give each retransmission to a station with that bit a new
 * redundancy version (fart_mac_tx_rv(), policy in src/mac/mac_harq.h). */
#define FART_MAC_F_HARQ_IR   0x2000u
/* Bit error rate in the ACK: announce FART_CAP_ACK_BER, and send the ACK
 * with the BER byte (14 bytes) to a station that announced it. The
 * timing of this station is then the one of the longer ACK. A station
 * without the capability gets the ACK of 13 bytes. */
#define FART_MAC_F_ACK_BER   0x0040u
/* Announce FART_CAP_HC: the IP adapter of this station sends and wants
 * the compressed IP payload types (FART_PT_IPV4_HC, FART_PT_IPV6_HC).
 * The MAC only puts the bit into the CAPS TLV. */
#define FART_MAC_F_HC        0x0080u
/* Responses on the data profile: the ACK, the BLOCK_ACK and the CTS go
 * on the PHY profile of the frame they answer (fart_mac_set_rx_profile()),
 * not on the profile of this station. Announces FART_CAP_RESP_PROFILE.
 * Towards a neighbour without the capability the MAC expects the
 * response on the profile in which it heard that neighbour last, and
 * takes the longer airtime for the timeouts and the duration fields.
 * Needs ops->airtime_profile, ops->transmit_profile and
 * fart_mac_config.phy_profile; without them the flag has no effect and
 * the bit is not announced. */
#define FART_MAC_F_RESP_PROFILE 0x0100u
/* Rate selection towards every station, also one that announced no
 * FART_TLV_PHY_LIST (a network without HELLO frames, tests): such a
 * station is taken to receive every profile of our own list and to
 * answer on the data profile. */
#define FART_MAC_F_RATE_ALL  0x0200u
/* Traffic classes (fart_mac_send_class()): a queue per class inside the
 * queue of each destination, strict priority between the classes with a
 * cap on the airtime of the interactive class, a shorter backoff for the
 * control and interactive classes, a longer one for bulk, CoDel on the
 * best effort and bulk classes, and destinations served by the airtime
 * they used. Without the flag the MAC keeps one FIFO per destination and
 * serves the destinations in turn (the class is ignored). */
#define FART_MAC_F_QOS       0x0400u
/* Reverse direction grant: announce FART_CAP_RDG, and send our own
 * aggregate to a station right after the BLOCK_ACK that answers its
 * aggregate, without a new channel access. See the comment in mac.c. */
#define FART_MAC_F_RDG       0x0800u

/* Traffic classes, highest priority first. The MAC knows nothing about
 * the content of an MSDU: the caller classifies (fartd: src/net/qos.c). */
enum fart_mac_class {
    FART_MAC_CLASS_CONTROL     = 0, /* routing, neighbour discovery, DHCP */
    FART_MAC_CLASS_INTERACTIVE = 1, /* games, voice, ping, DNS, TCP SYN   */
    FART_MAC_CLASS_BEST_EFFORT = 2, /* everything else                    */
    FART_MAC_CLASS_BULK        = 3, /* DSCP LE / CS1, DTN bundles         */
};
#define FART_MAC_CLASSES 4u
/* Announce FART_CAP_HC_ULA: the IP adapter of this station rebuilds the
 * FART-HC contexts of the unique local prefixes of the callsigns. As
 * with FART_MAC_F_HC, the MAC only puts the bit into the CAPS TLV. */
#define FART_MAC_F_HC_ULA    0x1000u
/* Relay through the hotspot (src/mac/relay.h). A hotspot relays unicast
 * MSDUs between its clients and announces FART_CAP_RELAY. A client sends
 * an MSDU for a station that it does not hear to its hotspot, if the
 * hotspot announced FART_CAP_RELAY. */
#define FART_MAC_F_RELAY     0x4000u
/* Client with FART_MAC_F_RELAY: send all unicast MSDUs for other stations
 * through the hotspot, also to the stations it hears. */
#define FART_MAC_F_RELAY_ALL 0x8000u
/* COPE network coding (relay.h). A hotspot with FART_MAC_F_RELAY XORs a
 * relayed MSDU for R1 that came from R2 with one for R2 that came from
 * R1, if both announced FART_CAP_COPE. A client keeps its relayed MSDUs
 * for the decoding and announces FART_CAP_COPE. */
#define FART_MAC_F_COPE      0x10000u

/*
 * Rate selection (src/mac/rate.c)
 * -------------------------------
 * The sender chooses the PHY profile of each DATA frame for each
 * neighbour. The profiles it may choose from are the "ladder": the
 * profiles of struct fart_mac_rate_table, from the most robust to the
 * fastest. All of them belong to one group of profiles, which one
 * receiver decodes. The table is data of the PHY that the daemon hands
 * over; the MAC knows a profile only by its number, its airtime
 * (ops->airtime_profile) and its three curves.
 *
 * Link quality: one number in dB that orders the links, the same scale
 * for every profile of the table. The daemon uses the peak power of the
 * transmitter over the noise power in the sample rate of the PHY.
 */
#define FART_MAC_RATE_PROFILES 8u   /* profiles of one ladder             */
#define FART_MAC_RATE_POINTS   48u  /* points of a curve                  */

/* What a receiver reports, and how often a frame is lost, on one
 * profile against the link quality q0_db + k * step_db. */
struct fart_mac_rate_curve {
    uint8_t profile;                      /* PHY profile id               */
    float per[FART_MAC_RATE_POINTS];      /* loss probability of a long
                                             MPDU, falls with the quality */
    float snr[FART_MAC_RATE_POINTS];      /* mean SNR report, dB; NaN
                                             where no frame decodes       */
    float lber[FART_MAC_RATE_POINTS];     /* mean log10 of the BER report;
                                             NaN where there is none      */
};

struct fart_mac_rate_table {
    float    q0_db, step_db;
    unsigned points;                      /* 2 .. FART_MAC_RATE_POINTS    */
    unsigned n;                           /* 1 .. FART_MAC_RATE_PROFILES  */
    struct fart_mac_rate_curve c[FART_MAC_RATE_PROFILES];
};

enum fart_mac_rate_mode {
    FART_MAC_RATE_FIXED    = 0, /* every frame on the profile of the
                                   station (no selection)                 */
    FART_MAC_RATE_ARF      = 1, /* loss counting: up after 10 good
                                   exchanges, down after 2 bad ones       */
    FART_MAC_RATE_SNR      = 2, /* "snr-v": the SNR byte of the response  */
    FART_MAC_RATE_SOFTRATE = 3, /* "softrate-v": the BER byte of the
                                   response, the SNR byte where there is
                                   no BER byte                            */
};
/* "fixed", "arf", "snr-v", "softrate-v"; -1 for another text. */
int fart_mac_rate_mode_parse(const char *s);
const char *fart_mac_rate_mode_name(int mode);

struct fart_mac_rate_config {
    uint8_t  mode;              /* enum fart_mac_rate_mode                */
    /* The ladder with its curves. ARF uses only the order of the
     * profiles. Copied by fart_mac_create(). NULL = no selection. */
    const struct fart_mac_rate_table *table;
    /* Limits of the selection, as profile ids; 0 = none. */
    uint8_t  min_profile, max_profile;
    /* What the selection minimises: the time per delivered bit
     * (tx_weight 0, the goodput rule) or the energy per delivered bit.
     * tx_weight is the power that the station draws more while it is
     * keyed, over the power it draws all the time, times 100
     * (167 = 3.0 W over 1.8 W). */
    uint16_t tx_weight_pct;
    /* Each missing response in a row lowers the estimate by loss_ddb
     * tenths of a dB. 0 selects 30 (3 dB). */
    uint16_t loss_ddb;
    /* Age of a report. Up to fresh_ms the estimate is used as it is.
     * After that it is lowered, up to stale_ddb tenths of a dB at
     * stale_ms, and at stale_ms it is dropped, so the next frame is sent
     * on the most robust profile. A value of 0 selects 2000 ms for
     * fresh_ms, 10000 ms for stale_ms and 60 (6 dB) for stale_ddb. */
    uint32_t fresh_ms, stale_ms;
    uint16_t stale_ddb;
    /* Outer loop: each lost MPDU beyond the expected losses raises the
     * quality that its profile needs by gain_cdb hundredths of a dB, a
     * delivered one lowers it by the expected share. The correction
     * falls to a half in leak_ms. gain 0 = 25, leak 0 = 20000.
     * no_outer_loop switches it off. */
    uint16_t outer_gain_cdb;
    uint32_t outer_leak_ms;
    bool     no_outer_loop;
    /* Probing, off by default: while the next faster profile is in the
     * uncertain part of its curve (expected loss between 2 and 95
     * percent), every probe_every-th exchange is sent on it, so that the
     * outer loop can measure the loss observed on that profile. 0 =
     * never. */
    uint8_t  probe_every;
    /* A retransmission of an MPDU with an ACK of its own keeps the
     * profile of the first attempt once, so that a receiver with chase
     * combining can add the two bursts. */
    bool     hold_retry;
};

/*
 * What a hotspot may give to a client. The configuration of a hotspot
 * is checked against these limits, and a client takes nothing else
 * from an ACCEPT, so that the answer of a station that only calls
 * itself a hotspot can not put half of the address space on the radio
 * interface or announce it to the wired network behind the client.
 *
 *   IPv4   a unicast address (not 0.x, not 127.x, below 224.x) with a
 *          prefix length of FART_MAC_POOL_IPV4_PREFIX_MIN to 32
 *   IPv6   a pool of FART_MAC_POOL_IPV6_LEN_MIN bits or more, and
 *          inside it a prefix per client of FART_MAC_POOL_IPV6_CLIENT_MIN
 *          to 128 bits. Not multicast, not link-local, not ::/8.
 *
 * A client counts a field outside the limits (accept_out_of_range) and
 * joins without that address.
 */
#define FART_MAC_POOL_IPV4_PREFIX_MIN 16u
#define FART_MAC_POOL_IPV6_LEN_MIN    32u
#define FART_MAC_POOL_IPV6_CLIENT_MIN 48u

struct fart_mac_config {
    fart_addr_t addr;           /* this station; FART_ADDR_NONE = pick a
                                   random address and move on a conflict */
    bool addr_auto;             /* `addr` is the first choice of an
                                   automatic address (for example
                                   fart_mac_addr_from_callsign()): the
                                   station moves when it loses a conflict.
                                   false with an address: fixed          */
    uint32_t addr_probe_ms;     /* an automatic address is tentative for
                                   this time after its first HELLO.
                                   0 = FART_MAC_DEF_ADDR_PROBE_MS        */
    uint16_t network_id;        /* frames from other networks are dropped */
    const char *callsign;       /* sent in HELLO for identification     */
    uint32_t sample_rate;
    size_t max_mpdu;            /* from the PHY                          */
    uint8_t  phy_profile;       /* PHY profile id of the bursts that this
                                   station sends (fart_phy_rx_meta.phy_id);
                                   0 = not known                         */
    uint64_t seed;              /* seed of the random numbers: backoff,
                                   HELLO times, UID. Each station of a
                                   network needs its own: two stations
                                   with one seed draw the same UID (an
                                   address conflict between them is not
                                   seen) and the same times             */
    /* Timing and limits have defaults (0 = default). The defaults come
     * from the block length and the turnaround time; see mac.c for the
     * derivation. */
    uint32_t slot_us;
    uint32_t sifs_us;
    uint32_t difs_us;
    uint32_t turnaround_us;     /* T/R switch + TX and RX pipeline latency
                                   of the radio. 0 for the virtual medium */
    uint16_t cw_min, cw_max;    /* contention window, 2^n - 1            */
    uint8_t  retry_limit;       /* retransmissions of one MPDU           */
    uint8_t  access;            /* enum fart_mac_access                  */
    uint8_t  access_open;       /* the open slot is first after one
                                   exchange in n; 1 = always, 255 = never,
                                   0 = FART_MAC_DEF_ACCESS_OPEN          */
    uint32_t rdg_chain_ms;      /* reverse direction grant: the receiver of
                                   an aggregate that came in a grant grants
                                   back while the exchange is shorter than
                                   this; 0 = FART_MAC_DEF_RDG_CHAIN_MS,
                                   1 = one grant per exchange            */
    uint32_t access_active_ms;  /* a station counts for the access order
                                   at least this long after its last
                                   exchange, and at most ten times as
                                   long; 0 = FART_MAC_DEF_ACCESS_ACTIVE_MS */
    uint32_t hello_interval_ms;
    size_t   queue_limit;       /* MSDUs                               */

    /* --- fields added by the MAC implementation, all 0 = default --- */
    uint32_t block_samples;     /* tick period. 0 = learn it from the
                                   first two ticks                       */
    uint32_t phy_rx_latency_us; /* burst end -> fart_mac_rx(), beyond the
                                   block that holds the burst end        */
    uint32_t harq_rx_latency_us;/* H: the longest time by which the
                                   combined decode of a receiver delays
                                   its response. A retransmission of at
                                   least FART_MAC_HARQ_MIN_LEN bytes
                                   waits H longer for its ACK, an
                                   aggregate H longer for each such MPDU
                                   up to harq_rx_combines, and their
                                   duration fields grow by the same
                                   time. 0 = none                        */
    uint8_t  harq_rx_combines;  /* most combined decodes that delay one
                                   answer: the BLOCK_ACK timeout of an
                                   aggregate grows by at most this many
                                   times H; 0 = FART_MAC_DEF_HARQ_RX_COMBINES */
    uint32_t cca_latency_us;    /* carrier sense: first sample of a burst
                                   at the receiver -> the tick that says
                                   busy, beyond the block that holds that
                                   sample (the blocks that an energy
                                   detector needs to be sure)            */
    uint32_t flags;             /* FART_MAC_F_*                          */
    size_t   frag_threshold;    /* largest MPDU in bytes, 0 = max_mpdu   */
    size_t   rts_threshold;     /* MPDU bytes; 0 = RTS/CTS off           */
    uint32_t max_burst_us;      /* longest time we hold the channel      */
    uint8_t  duty_cycle_pct;    /* 0 or 100 = no limit                   */
    uint32_t duty_window_ms;    /* averaging window of the duty limit    */
    uint32_t msdu_lifetime_ms;  /* drop MSDUs that waited longer         */
    uint32_t reasm_timeout_ms;  /* give up a partial MSDU when its next
                                   fragment is this late; 0 = the MSDU
                                   lifetime plus max_burst_us            */
    uint32_t neighbour_timeout_ms; /* 0 = 3.5 x the neighbour's interval */
    uint8_t  ipv4[4];           /* own IPv4 address for the HELLO TLV    */
    uint8_t  ipv4_prefix;       /* 0 = no IPv4 TLV                       */

    /* --- hotspot mode and signed control frames, all 0 = off --- */
    uint8_t  role;              /* enum fart_mac_role                    */
    uint8_t  auth_mode;         /* enum fart_mac_auth_mode: what we ask
                                   of the control frames we receive      */
    bool     auth_sign;         /* sign our control frames; needs
                                   ops->sign and auth_key_id             */
    uint8_t  auth_key_id[FART_AUTH_KEYID_LEN];
    /* The counter in the AUTH TLV is the wall clock in milliseconds
     * (Unix time), made strictly increasing. auth_time0_ms is the wall
     * clock at sample index 0. A station that restarts then continues
     * above its old counter without storing it. 0 = no wall clock: the
     * counter starts at 1 (tests). */
    uint64_t auth_time0_ms;
    /* Drop a signed frame whose counter is further than this from our
     * wall clock. Needs auth_time0_ms and clocks that agree (NTP, GNSS).
     * 0 = no check. */
    uint32_t auth_max_skew_ms;
    /* Our public key, for the PUBKEY TLV: sent once to a station that
     * asked for it (KEY_REQUEST), or after a REJECT with the reason
     * unknown-key. All zero = never sent. */
    uint8_t  auth_pubkey[FART_AUTH_PUBKEY_LEN];
    /* Ask a station whose key we do not have for its public key
     * (KEY_REQUEST in our HELLO or BEACON), so that the operator can
     * accept it. Needs ops->verify_pub. */
    bool     auth_enroll;

    /* hotspot */
    const char *net_name;         /* in the BEACON, up to 32 characters  */
    uint32_t beacon_interval_ms;  /* 0 = hello_interval_ms               */
    uint32_t challenge_lifetime_s;/* 0 = FART_MAC_DEF_CHALLENGE_S        */
    uint32_t lease_time_s;        /* 0 = FART_MAC_DEF_LEASE_S            */
    /* What a hotspot may give to a client (FART_MAC_POOL_* below). */
    struct fart_mac_pool {
        /* IPv4: client k gets ipv4_first + k. count 0 = no IPv4 pool.  */
        uint8_t  ipv4_first[4];
        uint32_t ipv4_count;
        uint8_t  ipv4_prefix;     /* prefix length the clients get       */
        uint8_t  gateway[4];      /* 0.0.0.0 = no gateway TLV            */
        /* IPv6: client k gets the sub-prefix number k + 1 of length
         * ipv6_client_len inside ipv6_prefix/ipv6_prefix_len.
         * ipv6_client_len 0 = no IPv6 pool.                             */
        uint8_t  ipv6_prefix[16];
        uint8_t  ipv6_prefix_len;
        uint8_t  ipv6_client_len;
        /* DTN: client k gets the node number ipn_first + k.
         * ipn_count 0 = no ipn pool.                                    */
        uint64_t ipn_first;
        uint64_t ipn_count;
        /* DTN: "dtn://<callsign>.<dtn_domain>/". NULL = no dtn names.   */
        const char *dtn_domain;
        /* DNS servers in the ACCEPT: the IPv4 ones with an IPv4 address,
         * the IPv6 ones with an IPv6 prefix. n 0 = none.                */
        uint8_t  dns4[FART_MAC_DNS4_MAX][4];
        uint8_t  dns4_n;
        uint8_t  dns6[FART_MAC_DNS6_MAX][16];
        uint8_t  dns6_n;
    } pool;

    /* client */
    const char *net_want;         /* name of the network to join, as in
                                     the BEACON; NULL = any network
                                     (fart_mac_set_network())            */
    uint16_t join_request;        /* FART_REQ_* bits; 0 = FART_REQ_IPV4  */
    uint32_t join_timeout_ms;     /* wait for ACCEPT / REJECT;
                                     0 = FART_MAC_DEF_JOIN_TIMEOUT_MS    */

    /* --- frame aggregation with block acknowledgement, 0 = default --- */
    uint8_t  agg_max_frames;      /* MPDUs in one aggregate, 1 to
                                     FART_MAC_BA_WINDOW; 0 or 1 = no
                                     aggregation                         */
    uint32_t agg_max_airtime_us;  /* longest aggregate (airtime of its
                                     MPDUs and the gaps between them);
                                     0 = FART_MAC_DEF_AGG_AIRTIME_US;
                                     never more than max_burst_us. One
                                     MPDU always goes, whatever its
                                     airtime. This is the main limit.    */
    uint32_t agg_reorder_ms;      /* receiver: time an MSDU waits for an
                                     earlier one that is missing, from
                                     the last frame of the sender;
                                     0 = FART_MAC_DEF_REORDER_MS         */

    /* --- silent hotspot and client probing, 0 = default --- */
    uint8_t  beacon_mode;         /* hotspot: enum fart_mac_beacon_mode  */
    uint32_t id_interval_s;       /* hotspot, FART_MAC_BEACON_SILENT_ID:
                                     identification BEACON while silent;
                                     0 = FART_MAC_DEF_ID_INTERVAL_S, at
                                     most 600                            */
    uint32_t presence_timeout_ms; /* hotspot: a client with a lease is
                                     present for this time after its last
                                     frame; 0 = 3.5 x its HELLO interval */
    uint32_t scan_max_ms;         /* client: longest interval between two
                                     probes; 0 = FART_MAC_DEF_SCAN_MAX_MS */
    uint32_t assoc_hello_interval_ms; /* client: HELLO interval while it
                                     is associated; 0 = hello_interval_ms */
    /* --- traffic classes (FART_MAC_F_QOS), 0 = derived from the timing,
     * see the comment "Traffic classes" in mac.c --- */
    uint32_t qos_target_ms;       /* CoDel target sojourn time           */
    uint32_t qos_interval_ms;     /* CoDel interval                      */
    uint32_t qos_agg_cap_ms;      /* longest aggregate while interactive
                                     MSDUs come (qos_agg_hold_ms); 0 =
                                     FART_MAC_DEF_QOS_AGG_CAP_MS         */
    uint32_t qos_agg_hold_ms;     /* qos_agg_cap_ms applies this long
                                     after an interactive MSDU; 0 = 250  */
    uint8_t  qos_inter_share_pct; /* airtime share of the control and
                                     interactive classes above which the
                                     caller may move a flow down
                                     (fart_mac_qos_get()); 0 = 50       */
    /* --- PHY profiles of this station and rate selection --- */
    /* The profiles that the receiver of this station decodes, in the
     * order of their ids. With phy_list_n > 0 the HELLO carries them in
     * FART_TLV_PHY_LIST. */
    uint8_t  phy_list[FART_MAC_RATE_PROFILES];
    uint8_t  phy_list_n;
    /* Needs FART_MAC_F_RESP_PROFILE with its two callbacks, phy_profile
     * and a table; without them the mode is "fixed". */
    struct fart_mac_rate_config rate;
};

/*
 * Parameters that can change while the MAC runs. They are the part of
 * the configuration that depends on the PHY profile (the "profile
 * parameter set" of the daemon), so that a station that changes the
 * profile, or later selects a rate for each frame, gives the MAC the set
 * of that profile. A new set is used from the next channel access; the
 * MSDU or the aggregate in service ends with the old one. A field with
 * the value 0 means the default, as in fart_mac_config.
 */
struct fart_mac_params {
    uint16_t cw_min, cw_max;
    uint8_t  retry_limit;
    size_t   frag_threshold;
    size_t   rts_threshold;       /* MPDU bytes, or the sum of the MPDU
                                     bytes of an aggregate               */
    uint8_t  agg_max_frames;
    uint32_t agg_max_airtime_us;
    uint32_t msdu_lifetime_ms;    /* as fart_mac_config                  */
};

/* Role of the station. */
enum fart_mac_role {
    FART_MAC_ROLE_PEER    = 0, /* no hotspot: HELLO discovery only        */
    FART_MAC_ROLE_CLIENT  = 1, /* joins a hotspot, gets its addresses     */
    FART_MAC_ROLE_HOTSPOT = 2, /* sends BEACON, answers JOIN, has leases  */
};

/*
 * What a station asks of the control frames of the others.
 *
 * In the modes IF_KNOWN and REQUIRE a verified station is pinned: its
 * callsign, its key and, while the station is in a table of the MAC, its
 * node address belong together. A frame that claims the callsign of a
 * verified key without a good signature of that key, a frame that is
 * signed with a verified key and claims another callsign, and a control
 * frame from the address of a verified station that this station did
 * not sign are dropped and reported (FART_MAC_EV_AUTH_PIN). The rules
 * are with the policy in src/mac/mac.c.
 */
enum fart_mac_auth_mode {
    /* Signatures are not checked. An AUTH TLV is ignored. No station is
     * verified, so there is no pin. */
    FART_MAC_AUTH_OFF      = 0,
    /* Verify if known: a station without a signature or with a key that
     * is not known passes as "not verified", as long as it does not
     * break a pin: it can not use the callsign or the address of a
     * verified station. */
    FART_MAC_AUTH_IF_KNOWN = 1,
    /* Closed network: only frames with a good signature of a known key
     * pass. A hotspot serves only such stations; a client or a peer
     * takes as a partner only a verified neighbour. */
    FART_MAC_AUTH_REQUIRE  = 2,
};

/*
 * Silent hotspot. In the modes SILENT and SILENT_ID a hotspot sends no
 * periodic BEACON while no client is present. It answers a probe (a
 * HELLO with FART_CAP_SCAN, or the first HELLO of a new neighbour) with
 * one BEACON, serves JOIN as always, and beacons at beacon_interval_ms
 * while at least one client is present. A client is present while its
 * lease runs and the hotspot heard a frame of it within the presence
 * timeout. While silent the hotspot takes no MSDU (fart_mac_send()
 * returns -1) and sends no LEAVE at shutdown.
 *
 * A client probes while it scans, while it hears no BEACON of its
 * hotspot (3.5 beacon intervals), and when its renewal is due without a
 * fresh challenge. A probe is a HELLO with FART_CAP_SCAN. The first one
 * goes within 1 s, the next ones after 2, 4, 8 ... s up to scan_max_ms,
 * each +/- 25 %.
 */
enum fart_mac_beacon_mode {
    FART_MAC_BEACON_PERIODIC  = 0, /* BEACON every beacon_interval_ms     */
    FART_MAC_BEACON_SILENT    = 1, /* no BEACON without a present client  */
    FART_MAC_BEACON_SILENT_ID = 2, /* silent, plus an identification
                                      BEACON every id_interval_s          */
};
#define FART_MAC_DEF_SCAN_MAX_MS     30000u
#define FART_MAC_DEF_ID_INTERVAL_S   600u

enum fart_mac_hs_state {
    FART_MAC_HS_OFF      = 0, /* not a hotspot                            */
    FART_MAC_HS_PERIODIC = 1, /* mode PERIODIC: beacons all the time      */
    FART_MAC_HS_SILENT   = 2, /* no client present: no periodic BEACON    */
    FART_MAC_HS_AWAKE    = 3, /* a client present: periodic BEACON        */
};

/* State of the silent hotspot and of the client probing. */
struct fart_mac_wake {
    /* hotspot */
    uint8_t  hs_state;          /* enum fart_mac_hs_state                */
    uint8_t  mode;              /* enum fart_mac_beacon_mode             */
    unsigned clients_active;    /* leases that run                       */
    unsigned clients_present;   /* of them heard within the timeout      */
    fart_sample_t since;        /* time of the last change of hs_state   */
    uint64_t wakes, sleeps;     /* SILENT -> AWAKE, AWAKE -> SILENT      */
    uint64_t probes_rx;         /* HELLO frames with FART_CAP_SCAN heard  */
    uint64_t tx_beacon_periodic;/* BEACON frames by their reason         */
    uint64_t tx_beacon_reply;
    uint64_t tx_beacon_id;
    uint64_t silent_drop;       /* MSDUs refused while silent            */
    /* client */
    bool     probing;           /* our HELLO frames carry FART_CAP_SCAN  */
    uint32_t probe_interval_ms; /* the interval after the last probe     */
    uint64_t probes_tx;
};
void fart_mac_get_wake(const fart_mac_t *m, struct fart_mac_wake *out);
/* Text for enum fart_mac_hs_state and enum fart_mac_beacon_mode. */
const char *fart_mac_hs_state_name(int state);
const char *fart_mac_beacon_mode_name(int mode);

#define FART_MAC_DEF_CHALLENGE_S     60u
#define FART_MAC_DEF_LEASE_S         600u
#define FART_MAC_DEF_JOIN_TIMEOUT_MS 3000u

/* Resources in a JOIN request and in the offer of a BEACON. */
#define FART_REQ_IPV4    0x0001u /* an IPv4 address                      */
#define FART_REQ_IPV6    0x0002u /* an IPv6 prefix                       */
#define FART_REQ_DTN_IPN 0x0004u /* a DTN node number (ipn:N.0)          */
#define FART_REQ_DTN_EID 0x0008u /* a DTN name (dtn://name/)             */

/* Reason codes of a REJECT frame. */
enum fart_mac_reject {
    FART_REJECT_NONE            = 0,
    FART_REJECT_UNKNOWN_KEY     = 1, /* the key is not in the database    */
    FART_REJECT_BAD_SIGNATURE   = 2, /* wrong signature, or the callsign
                                        is not the one of the key         */
    FART_REJECT_POOL_EXHAUSTED  = 3, /* no free address / client slot     */
    FART_REJECT_POLICY          = 4, /* the key is denied                 */
    FART_REJECT_STALE_CHALLENGE = 5, /* not a challenge of a recent
                                        BEACON: wait for the next one     */
    FART_REJECT_NOT_SIGNED      = 6, /* this hotspot wants a signed JOIN  */
    FART_REJECT_BAD_REQUEST     = 7, /* a TLV is missing or malformed     */
    FART_REJECT_CLOCK           = 8, /* the counter (time) of the signature
                                        is too far from the hotspot clock */
    FART_REJECT_ADDR_IN_USE     = 9, /* another client of the hotspot has
                                        the node address of the JOIN      */
};
/* Text for a reason code (for logs and fartctl). */
const char *fart_mac_reject_name(int reason);

/*
 * Identification. The callsign is sent in control frames:
 *   - the first frame a station sends after fart_mac_create() is a HELLO,
 *   - a HELLO every hello_interval_ms (at most 10 minutes),
 *   - LEAVE frames with the callsign after fart_mac_shutdown().
 * DATA frames carry no callsign, unless FART_MAC_F_CALLSIGN_ALL is set.
 * The callsign has 1..16 characters of: A-Z, 0-9, '-', '/', '.'. Lower
 * case letters are sent as upper case.
 */

/* Check a configuration. Returns 0, or -1 and a text in *err (if err is
 * not NULL) that says what is wrong, for example a callsign with a
 * character outside the alphabet. fart_mac_create() returns NULL for a
 * configuration that does not pass this check. */
int fart_mac_config_check(const struct fart_mac_config *cfg,
                          const char **err);

fart_mac_t *fart_mac_create(const struct fart_mac_config *cfg,
                            const struct fart_mac_ops *ops, void *user);

/* Identification at the end. The MAC drops the queued MSDUs, sends the
 * LEAVE frame (callsign) three times, the first as soon as the channel
 * allows and each further copy after a random backoff, because a LEAVE
 * has no ACK, and then stays silent. The daemon calls this on exit and continues to run the block
 * loop until fart_mac_idle() is true or a short time limit is over.
 * Returns 0, or -1 if it was called before. */
int  fart_mac_shutdown(fart_mac_t *m);
/* True when the MAC has nothing on air and nothing left to send. After
 * fart_mac_shutdown(): true when the last LEAVE frame has left. */
bool fart_mac_idle(const fart_mac_t *m);

/* A partner is associated, so that an answer to it must come within the
 * turnaround of the MAC: a client with a lease, a hotspot with at least
 * one client, or a peer with at least one partner in its neighbour table.
 * The station tells the owner of the RF path ("link 0|1", fart/radio.h),
 * which may then keep the host out of a deep idle state. */
bool fart_mac_linked(const fart_mac_t *m);

/* Leave the hotspot before the transmitter goes off, for a station that
 * stays running (the operator switches the link off). Only a client that
 * is associated leaves: the MAC drops the queued MSDUs, ends the
 * association (event FART_MAC_EV_DISASSOCIATED) and sends its LEAVE
 * frame three times, as fart_mac_shutdown() does, ahead of every other
 * frame. A LEAVE has no ACK, so "sent" means that the last copy has left.
 * The caller keeps the transmitter enabled while fart_mac_leaving() is
 * true, at most fart_mac_leave_time_us(), and then disables it. No JOIN
 * goes out before the copies have left or fart_mac_leave_end().
 * Returns 0, or -1 when there is nothing to leave (not a client, not
 * associated, transmitter off, LEAVE frames already on their way). */
int  fart_mac_leave(fart_mac_t *m);
/* True while LEAVE frames of fart_mac_leave() or fart_mac_shutdown() are
 * still to send. */
bool fart_mac_leaving(const fart_mac_t *m);
/* Give up the LEAVE copies of fart_mac_leave() that have not left yet
 * (counted in leave_cut); a copy on air ends normally. The caller does it
 * when the operator switches the transmitter on again before the end, so
 * that no late copy ends the next association. fart_mac_set_tx_enable()
 * with false does it too. */
void fart_mac_leave_end(fart_mac_t *m);
/* Upper bound of the time that the LEAVE frames of fart_mac_leave() need
 * on a medium that lets them out: the longest exchange of another station
 * that may be on air at the start, then each of the three copies with
 * DIFS, its largest backoff and its airtime. 0 while the block length is
 * unknown. */
uint32_t fart_mac_leave_time_us(const fart_mac_t *m);
void        fart_mac_destroy(fart_mac_t *m);

/* Once per radio block, after the PHY has seen the block.
 *   now        sample index at the END of the block
 *   busy       carrier sense (PHY rx_busy or energy over threshold)
 *   power_db   energy detector output, dBFS */
void fart_mac_tick(fart_mac_t *m, fart_sample_t now, bool busy,
                   float power_db);

/*
 * The sample index of the first block end at which fart_mac_tick() has
 * something to do (a timer of an exchange, a response, a HELLO or
 * BEACON, the housekeeping every 250 ms, a timer of the client), while
 * no input comes. A value at or before the last `now` means the next
 * block: the MAC needs every tick while a frame waits for the channel.
 *
 * A caller whose host sleeps between blocks (a front end on another
 * core) may skip the ticks of the blocks before it and keeps the same
 * behaviour, if it still ticks every block in which `busy` is true, the
 * block of each input (fart_mac_rx(), fart_mac_rx_bad(),
 * fart_mac_tx_done()) and the block before it, and the block before
 * fart_mac_send() and the other calls that change the MAC. The HEADER
 * event of the front end comes long before the end of a burst, so the
 * host has the time to wake for that.
 */
fart_sample_t fart_mac_next_deadline(const fart_mac_t *m);

/* The PHY decoded an MPDU that passed the CRC check (only such frames
 * come here). `end` is the sample index just after the burst end. */
void fart_mac_rx(fart_mac_t *m, const uint8_t *mpdu, size_t len,
                 fart_sample_t end, float rssi_db, float snr_db);

/* Bit error rate estimate of the PHY (before the decoder) for the frame
 * of the next fart_mac_rx() call; NaN = not known. Without this call the
 * MAC reports "not known". The value goes into the BLOCK_ACK and, with
 * FART_MAC_F_ACK_BER, into the ACK, and into the neighbour table. */
void fart_mac_set_rx_ber(fart_mac_t *m, float ber);

/* PHY profile of the frame of the next fart_mac_rx() call
 * (fart_phy_rx_meta.phy_id); 0 = not known. With FART_MAC_F_RESP_PROFILE
 * the response to this frame goes on this profile. */
void fart_mac_set_rx_profile(fart_mac_t *m, uint8_t profile);

/* The PHY found a burst but the CRC failed. The MAC then waits EIFS in
 * place of DIFS, because it could not read the duration field. */
void fart_mac_rx_bad(fart_mac_t *m, fart_sample_t end);

/* Redundancy version (0 to 3) of the MPDU of the ops->transmit() call
 * that runs now; valid inside the callback. The daemon gives it to the
 * PHY (fart_phy_set_tx_rv()) before it modulates. 0 for every frame
 * that is not a retransmission to a station with FART_CAP_HARQ_IR. */
unsigned fart_mac_tx_rv(const fart_mac_t *m);

/* The burst asked by ops->transmit() has left the antenna. */
void fart_mac_tx_done(fart_mac_t *m, fart_sample_t now);

/* Queue an MSDU. Returns 0, or -1 if the queue is full, the MSDU is
 * too long, or the destination is a station that is not a partner of
 * this one (stats.tx_not_partner): a peer sends to a station it has not
 * heard, a hotspot only to its clients, a client to its hotspot, to the
 * other clients, and through the relay of its hotspot. The caller drops. */
int  fart_mac_send(fart_mac_t *m, fart_addr_t dst, uint8_t payload_type,
                   const uint8_t *msdu, size_t len);

/* Queue an MSDU in a traffic class (enum fart_mac_class). Without
 * FART_MAC_F_QOS the class is ignored. fart_mac_send() is this call with
 * FART_MAC_CLASS_BEST_EFFORT. */
int  fart_mac_send_class(fart_mac_t *m, fart_addr_t dst, uint8_t payload_type,
                         const uint8_t *msdu, size_t len, unsigned cls);

/* What the caller that gives the MSDUs their class needs to move whole
 * flows between classes (fartd: fart_qos_flows_class()). Shares are
 * fractions of the time in the last seconds; all fields are 0 without
 * FART_MAC_F_QOS. */
struct fart_mac_qos_info {
    double   inter_share; /* airtime of the control and interactive
                             classes                                   */
    double   tx_share;    /* airtime of all DATA frames of this station */
    double   share_max;   /* qos_inter_share_pct / 100                 */
    /* Other traffic waits: an MSDU of a class below interactive waited
     * longer than the CoDel target, or one was refused or dropped (full
     * queue, CoDel) in the last seconds, or another station started an
     * exchange in the time of the access order (access_active_ms). */
    bool     contended;
    /* The MAC numbers the MSDUs that it accepts: `next` is the number of
     * the next one, `lower_first` the number of the oldest MSDU of a
     * class below interactive that is still in the MAC (`next` when
     * there is none). An MSDU numbered below `lower_first` has left. */
    uint64_t next, lower_first;
};
void fart_mac_qos_get(const fart_mac_t *m, struct fart_mac_qos_info *out);

/* MSDUs in the MAC: queued plus the one in service. */
size_t fart_mac_queue_len(const fart_mac_t *m);
/* Most MSDUs in the queues ([mac] queue_limit). */
size_t fart_mac_queue_limit(const fart_mac_t *m);
/* Largest MSDU for fart_mac_send() with the current PHY and thresholds. */
size_t fart_mac_max_msdu(const fart_mac_t *m);
/* Own address (it can change when the address is automatic). */
fart_addr_t fart_mac_get_addr(const fart_mac_t *m);

/*
 * Node address management. A station claims its address with every
 * HELLO or BEACON (ADDR TLV: FART_ADDR_F_*). Two stations with the same
 * address and different UIDs are in conflict. Every station that sees
 * the two claims decides in the same way who keeps the address
 * (fart_mac_addr_claim_cmp()): a fixed address before an automatic one,
 * an established claim before a tentative one, then the higher UID.
 * The loser with an automatic address moves to a random address that is
 * not in its neighbour table. A loser with a fixed address stays and
 * reports the conflict (addr_info.conflict).
 */
#define FART_ADDR_F_FIXED     0x01u /* configured, the station can not move */
#define FART_ADDR_F_TENTATIVE 0x02u /* automatic and new: the station took
                                       the address a moment ago           */
#define FART_MAC_DEF_ADDR_PROBE_MS 3000u

struct fart_mac_addr_info {
    fart_addr_t addr;
    bool     automatic;         /* the station moves when it loses       */
    bool     tentative;         /* the claim is not established yet      */
    bool     conflict;          /* a conflict that this station can not
                                   solve is on: the operator must act    */
    /* the last conflict (valid if conflicts > 0) */
    uint32_t conflict_uid;      /* 0 = not known (a frame without UID)   */
    char     conflict_callsign[FART_MAC_CALLSIGN_MAX + 1]; /* "" = unknown */
    fart_sample_t conflict_last;
    uint64_t conflicts;         /* = stats.addr_conflict                 */
    uint64_t moved;             /* = stats.addr_moved                    */
};
void fart_mac_get_addr_info(const fart_mac_t *m, struct fart_mac_addr_info *out);

/* Change the own address while the MAC runs. `addr` FART_ADDR_NONE draws
 * a random address that is not in the neighbour table (always
 * automatic). `automatic` false makes `addr` a fixed address. The MAC
 * reports FART_MAC_EV_ADDR_CHANGED and announces the address with a
 * HELLO soon; a client asks its hotspot again. Returns 0, or -1 for the
 * broadcast address, or for a hotspot without a fixed address. */
int fart_mac_set_addr(fart_mac_t *m, fart_addr_t addr, bool automatic);

/* First choice of the automatic address of a callsign: the 32-bit
 * FNV-1a hash of its upper case characters, mixed with the finalizer of
 * MurmurHash3 (fmix32), then 1 + (hash mod 0xFFFE). The
 * same callsign gives the same address on every station. Returns
 * FART_ADDR_NONE for NULL or "". */
fart_addr_t fart_mac_addr_from_callsign(const char *callsign);

/* Compare two claims of one address (flags FART_ADDR_F_*, UID).
 * > 0: a keeps the address, < 0: b keeps it, 0: the same claim. Two
 * fixed claims are compared by the UID too, but neither station moves. */
int fart_mac_addr_claim_cmp(uint8_t flags_a, uint32_t uid_a,
                            uint8_t flags_b, uint32_t uid_b);
/* Change the parameters of struct fart_mac_params. Returns 0, or -1 for
 * a fragmentation threshold that is too small for the MSDUs the MAC
 * accepted before (fart_mac_max_msdu() does not change). */
int  fart_mac_set_params(fart_mac_t *m, const struct fart_mac_params *p);
/* The parameters in use, with the defaults filled in. */
void fart_mac_get_params(const fart_mac_t *m, struct fart_mac_params *p);
/* Nothing of this station is on air, waits for an answer (ACK, CTS,
 * BLOCK_ACK) or is owed to another station (a response): a safe point to
 * change the PHY. */
bool fart_mac_quiet(const fart_mac_t *m);
/* The end of the time that the duration fields reserve on the medium, in
 * the samples of fart_mac_tick(): the NAV from a frame of another
 * exchange, or the time that our last frame reserved for its answer while
 * the answer has not come. A station is then known to transmit before it.
 * A value at or before now: nothing is reserved. */
fart_sample_t fart_mac_reserved_until(const fart_mac_t *m);
/* The PHY of the station changes at run time (another profile). The
 * time base of the MAC (cfg.sample_rate) stays: the station gives the
 * MAC its times in the same unit as before. */
struct fart_mac_phy {
    size_t   max_mpdu;          /* largest MPDU of the new PHY            */
    uint32_t block_samples;     /* tick period; 0 = keep                  */
    uint32_t phy_rx_latency_us; /* as fart_mac_config                     */
    uint32_t harq_rx_latency_us;/* as fart_mac_config                     */
    uint8_t  harq_rx_combines;  /* as fart_mac_config                     */
    bool     harq;              /* the PHY of the new profile combines:
                                   FART_MAC_F_HARQ (announced in the
                                   next HELLO); kept with FART_MAC_F_HARQ_IR */
    uint8_t  phy_profile;       /* as fart_mac_config; 0 = keep           */
};
/*
 * Take a new PHY, only while fart_mac_quiet(). The frame that waits for
 * the channel goes back: an MSDU to the head of its queue (it starts
 * again with its first fragment), a management frame is made again. The
 * queued MSDUs stay and go out with the new PHY. The timing is derived
 * again with ops->airtime() of the new PHY, the fragment size follows
 * max_mpdu, and the next HELLO goes out at once (it has the new largest
 * MPDU). Call fart_mac_set_params() after it for the parameter set of
 * the new profile. Returns 0, or -1: errno EBUSY when the MAC is not
 * quiet or shuts down, EINVAL when max_mpdu is too small for the largest
 * MSDU (fart_mac_max_msdu() does not change) or for the management
 * frames, ENOMEM.
 */
int  fart_mac_set_phy(fart_mac_t *m, const struct fart_mac_phy *p);
/* A new rate selection and a new list of the profiles that the station
 * receives (fart_mac_config.rate, phy_list), after fart_mac_set_phy()
 * moved the station to another group of profiles. Only while
 * fart_mac_quiet(). What the selection learned about the neighbours is
 * dropped. Returns 0, or -1 with errno EBUSY. */
int  fart_mac_set_rate(fart_mac_t *m, const struct fart_mac_rate_config *rc,
                       const uint8_t *phy_list, size_t n);
/* Transmitter inhibit (remote shutdown, operator absent). While it is
 * off the MAC sends nothing, not even an ACK; it still receives. Off
 * also gives up the LEAVE copies of fart_mac_leave() still to send. */
void fart_mac_set_tx_enable(fart_mac_t *m, bool enable);
/* Change the HELLO interval at run time (FART_MAC_HELLO_MIN_MS ..
 * FART_MAC_HELLO_MAX_MS; -1 outside). The next HELLO goes out soon and
 * carries the new interval. For a short time of fast HELLOs, for example
 * while an operator aims an antenna at a neighbour. */
int  fart_mac_set_hello_interval(fart_mac_t *m, uint32_t ms);
uint32_t fart_mac_get_hello_interval(const fart_mac_t *m);
/* Set or change the IPv4 address in the HELLO. prefix 0 removes it. */
void fart_mac_set_ipv4(fart_mac_t *m, const uint8_t ipv4[4], uint8_t prefix);

/* Hotspot: replace the IPv6 pool at run time, for example with a
 * prefix that the upstream network delegated (DHCPv6-PD) or that it
 * changed. client_len 0 switches the pool off. The BEACON gets a new
 * epoch: every client asks again within seconds and gets its prefix of
 * the new pool. The client slots stay, so the other addresses do not
 * change. A slot whose number does not fit into the new pool gets no
 * IPv6 prefix. Returns 0, or -1 (not a hotspot, a pool outside
 * FART_MAC_POOL_*). */
int  fart_mac_set_pool6(fart_mac_t *m, const uint8_t prefix[16],
                        uint8_t prefix_len, uint8_t client_len);

/* Hotspot: the flag UPLINK of the BEACON (AP_INFO): the hotspot forwards
 * the IP datagrams of its clients to another network now. The next
 * BEACON carries the new value. Returns 0, or -1 for a station that is
 * not a hotspot. */
int  fart_mac_set_uplink(fart_mac_t *m, bool on);

/* State of a client (role FART_MAC_ROLE_CLIENT). */
enum fart_mac_assoc_state {
    FART_ASSOC_OFF        = 0, /* the station is not a client             */
    FART_ASSOC_SCAN       = 1, /* waits for a BEACON it accepts           */
    FART_ASSOC_JOINING    = 2, /* JOIN sent or due, no answer yet         */
    FART_ASSOC_ASSOCIATED = 3, /* has a lease                             */
    FART_ASSOC_REJECTED   = 4, /* got REJECT; tries again after a wait    */
};

/* The association of a client with its hotspot, and what it got. */
struct fart_mac_assoc {
    uint8_t  state;              /* enum fart_mac_assoc_state             */
    fart_addr_t hotspot;         /* FART_ADDR_NONE while scanning         */
    char     hotspot_callsign[FART_MAC_CALLSIGN_MAX + 1];
    uint8_t  hotspot_auth;       /* enum fart_mac_auth_state              */
    char     net_name[FART_NET_NAME_MAX + 1];
    uint16_t offer;              /* FART_REQ_* bits of the BEACON         */
    bool     closed;             /* the hotspot wants a signed JOIN       */
    bool     uplink;             /* flag UPLINK of the last BEACON; on a
                                    hotspot, of its own BEACON            */
    bool     want_any;           /* the client joins any network ...      */
    char     want[FART_NET_NAME_MAX + 1]; /* ... or the one of this name  */
    uint32_t join_attempts;      /* JOIN frames sent since the last scan  */
    uint8_t  reject_reason;      /* enum fart_mac_reject of the last
                                    REJECT                                */
    /* valid in the state ASSOCIATED: */
    fart_sample_t lease_until;
    uint32_t lease_s;            /* lease time of the last ACCEPT         */
    bool     has_ipv4;
    uint8_t  ipv4[4], ipv4_prefix;
    bool     has_gateway;
    uint8_t  gateway[4];
    bool     has_ipv6;
    uint8_t  ipv6[16], ipv6_len;
    uint8_t  ipv6_net_len;       /* length of the IPv6 pool of the hotspot,
                                  0 = not sent. Its sub-prefix 0, as a
                                  /64, is the prefix of the radio link   */
    bool     has_ipn;
    uint64_t ipn;                /* DTN node number                       */
    char     dtn_eid[FART_DTN_EID_MAX + 1]; /* "" = none                  */
    uint8_t  dns4[FART_MAC_DNS4_MAX][4]; /* DNS servers of the ACCEPT     */
    uint8_t  dns4_n;
    uint8_t  dns6[FART_MAC_DNS6_MAX][16];
    uint8_t  dns6_n;
};
void fart_mac_get_assoc(const fart_mac_t *m, struct fart_mac_assoc *out);

/* Client: the network to join from now on (as fart_mac_config.net_want,
 * NULL or "" = any). When the hotspot of the client is not of that
 * network, the client ends the association here with its LEAVE frames
 * (fart_mac_leave(); with the transmitter off without a frame, and the
 * lease on the hotspot runs out), and scans again. Returns 0, or -1 for
 * a station that is not a client and for a name that no hotspot can
 * have (longer than FART_NET_NAME_MAX, or not fart_mac_text_ok()). */
int  fart_mac_set_network(fart_mac_t *m, const char *name);

/*
 * Networks heard: the hotspots whose BEACON passed the authentication
 * policy within the neighbour timeout, in every role. A client chooses
 * from them (see "Choice of the network" in src/mac/mac.c).
 */
#define FART_MAC_NETS_MAX 8u
struct fart_mac_network {
    fart_addr_t addr;            /* the hotspot                            */
    char     callsign[FART_MAC_CALLSIGN_MAX + 1];
    char     net_name[FART_NET_NAME_MAX + 1];
    bool     closed;             /* flag CLOSED of the BEACON              */
    bool     uplink;             /* flag UPLINK of the BEACON              */
    uint16_t offer;              /* FART_REQ_* bits                        */
    uint8_t  auth;               /* enum fart_mac_auth_state of the BEACON */
    uint8_t  key_id[FART_AUTH_KEYID_LEN]; /* if auth is not UNSIGNED       */
    bool     key_hotspot;        /* verified key with FART_MAC_KEY_F_HOTSPOT */
    float    rssi_db, snr_db;    /* of the last BEACON                     */
    fart_sample_t last_heard;
    uint32_t epoch;
    bool     selected;           /* client: the network it joins or joined */
    uint8_t  reject_reason;      /* enum fart_mac_reject of its last REJECT */
};
/* Copies up to `cap` entries, returns the number of networks. */
size_t fart_mac_get_networks(const fart_mac_t *m, struct fart_mac_network *out,
                             size_t cap);

/* One client of a hotspot (role FART_MAC_ROLE_HOTSPOT). */
struct fart_mac_client {
    fart_addr_t addr;
    char     callsign[FART_MAC_CALLSIGN_MAX + 1];
    uint8_t  auth;               /* enum fart_mac_auth_state              */
    uint8_t  key_id[FART_AUTH_KEYID_LEN]; /* valid if auth is VERIFIED    */
    bool     active;             /* false: the lease is over; the slot
                                    keeps the addresses for a return      */
    bool     present;            /* active, and heard within the presence
                                    timeout (see "Silent hotspot")        */
    fart_sample_t lease_until;
    bool     has_ipv4;
    uint8_t  ipv4[4], ipv4_prefix;
    bool     has_ipv6;
    uint8_t  ipv6[16], ipv6_len;
    bool     has_ipn;
    uint64_t ipn;
    char     dtn_eid[FART_DTN_EID_MAX + 1];
};
/* Copies up to `cap` entries, returns the number of client slots in use. */
size_t fart_mac_get_clients(const fart_mac_t *m, struct fart_mac_client *out,
                            size_t cap);

/* Counters for fartctl and tests.
 *
 * MSDU counters. The sender side:
 *   msdu_queued     accepted by fart_mac_send()
 *   msdu_sent       exchange complete: acknowledged (unicast) or sent
 *                   (broadcast, which has no acknowledgement)
 *   msdu_delivered  unicast MSDUs that the destination acknowledged in
 *                   full; msdu_bytes_delivered are their payload bytes.
 *                   The goodput of a sender is the rate of these bytes
 *   msdu_dropped    given up (retry limit, lifetime, queue)
 * The receiver side:
 *   msdu_received   MSDUs given to the upper layer (ops->deliver), unicast
 *                   and broadcast; msdu_bytes_received are their bytes
 */
struct fart_mac_stats {
    uint64_t tx_mpdu, tx_bytes, tx_retry, tx_fail, tx_ack;
    uint64_t rx_mpdu, rx_bytes, rx_dup, rx_ack, rx_other_net;
    uint64_t msdu_sent, msdu_delivered, msdu_dropped;
    uint64_t cca_busy, backoff_slots, airtime_tx_samples;
    /* --- added --- */
    uint64_t access_turn;       /* accesses in the own slot of the order */
    uint64_t access_backoff;    /* accesses after a random backoff       */
    uint64_t access_xifs;       /* accesses after the short idle time    */
    uint64_t access_wait_samples; /* job ready -> first frame, summed    */
    uint64_t access_n;          /* accesses counted in access_wait       */
    uint64_t tx_data, tx_rts, tx_cts, tx_hello, tx_bcast;
    uint64_t tx_error;          /* ops->transmit failed or no tx_done   */
    uint64_t ack_timeout, cts_timeout;
    uint64_t resp_late;         /* ACK/CTS not sent: decode came too late */
    uint64_t rx_data, rx_rts, rx_cts, rx_hello;
    uint64_t rx_bad;            /* fart_mac_rx_bad() calls              */
    uint64_t rx_malformed, rx_bad_version, rx_unsupported;
    uint64_t rx_bad_text;       /* control frame with a network name or a
                                   DTN name that is too long or outside
                                   the alphabet ("Text from the air")  */
    uint64_t rx_ack_unexpected;
    uint64_t rx_frag_drop;      /* fragment out of order / no memory    */
    uint64_t reasm_timeout;
    uint64_t nav_set, nav_reset;
    uint64_t queue_full, msdu_expired;
    uint64_t addr_conflict;
    uint64_t addr_moved;        /* own address changes                   */
    uint64_t addr_defend;       /* early HELLOs that defend the address  */
    uint64_t addr_notice_tx;    /* conflicts of two neighbours reported  */
    uint64_t addr_notice_rx;    /* reports about the own address         */
    uint64_t duty_defer;        /* ticks an access waited for the duty limit */
    uint64_t msdu_queued, msdu_bytes_sent, msdu_bytes_delivered;
    uint64_t msdu_received, msdu_bytes_received;
    /* --- hotspot mode and signed control frames --- */
    uint64_t tx_beacon, tx_join, tx_accept, tx_reject;
    uint64_t rx_beacon, rx_join, rx_accept, rx_reject;
    uint64_t auth_ok;           /* signatures that were good             */
    uint64_t auth_bad_sig;      /* wrong signature or wrong callsign     */
    uint64_t auth_unknown_key;
    uint64_t auth_denied;       /* key with the deny mark                */
    uint64_t auth_replay;       /* counter not above the last one of the
                                   key                                   */
    uint64_t auth_stale;        /* counter too far from our wall clock   */
    uint64_t auth_malformed;    /* AUTH TLV broken or not the last TLV   */
    uint64_t auth_drop;         /* control frames dropped by the policy  */
    /* frames that broke a pin (enum fart_mac_pin_why), all dropped */
    uint64_t auth_pin_callsign;
    uint64_t auth_pin_key;
    uint64_t auth_pin_addr;
    uint64_t sign_fail;         /* ops->sign failed: frame not sent      */
    uint64_t key_req_tx;        /* key ids we asked for (KEY_REQUEST)    */
    uint64_t key_req_rx;        /* requests for our public key           */
    uint64_t pubkey_tx;         /* frames with our PUBKEY                */
    uint64_t pubkey_rx;         /* public keys of strangers that fit the
                                   signature of their frame              */
    uint64_t rx_not_partner;    /* DATA, CODED, RTS or BLOCK_ACK_REQ of a
                                   station that is not a partner         */
    uint64_t tx_not_partner;    /* MSDUs refused because the destination
                                   is not a partner                      */
    uint64_t join_rate_limited; /* JOIN not processed or REJECT not sent */
    uint64_t join_ignored;      /* ACCEPT / REJECT that fit no JOIN      */
    uint64_t accept_out_of_range; /* address fields of an ACCEPT outside
                                   FART_MAC_POOL_*, not taken            */
    uint64_t lease_expired;
    uint64_t leave_start;       /* fart_mac_leave(): LEAVE before TX off */
    uint64_t leave_cut;         /* ... ended before its last copy left   */
    /* --- frame aggregation with block acknowledgement --- */
    uint64_t tx_agg;            /* aggregates started                    */
    uint64_t tx_agg_mpdu;       /* DATA frames sent in aggregates        */
    uint64_t tx_bar, tx_ba;     /* BLOCK_ACK_REQ, BLOCK_ACK sent         */
    uint64_t rx_agg_mpdu;       /* DATA frames of aggregates received    */
    uint64_t rx_bar, rx_ba;
    uint64_t rx_ba_unexpected;
    uint64_t ba_timeout;        /* no BLOCK_ACK after an aggregate or a
                                   BLOCK_ACK_REQ                         */
    uint64_t agg_resync;        /* DATA frames with their own ACK that put
                                   a queue out of step in step again     */
    uint64_t rx_reorder_held;   /* MSDUs that waited for an earlier one  */
    uint64_t rx_reorder_timeout;/* waits that ended by the timer         */
    uint64_t rx_reorder_skip;   /* MSDUs given up by the receiver: the
                                   sender moved its window, or the timer */
    /* MPDUs sent at position k of an aggregate (0 = first; the last
     * entry is for all later ones) and how many of them the BLOCK_ACK
     * reported missing */
    uint64_t agg_pos_tx[FART_MAC_AGG_POS], agg_pos_lost[FART_MAC_AGG_POS];
    /* --- load --- */
    uint64_t msdu_delay_samples; /* sum over the delivered unicast MSDUs of
                                    the time from fart_mac_send() to the
                                    acknowledgement of the last part: the
                                    mean MAC delay is its growth over the
                                    growth of msdu_delivered            */
    /* --- traffic classes and reverse direction grant --- */
    uint64_t qos_queued[FART_MAC_CLASSES]; /* MSDUs accepted per class   */
    uint64_t qos_aqm_drop;      /* MSDUs dropped by CoDel                */
    uint64_t qos_replaced;      /* waiting MSDUs replaced by a newer one */
    uint64_t qos_pushout;       /* MSDUs of a lower class dropped for a
                                   higher one on a full queue            */
    uint64_t qos_preempt;       /* jobs given back for a higher class    */
    uint64_t rdg_tx;            /* aggregates sent in a reverse grant    */
    uint64_t rdg_rx;            /* aggregates received in our grant      */
    /* --- responses on the data profile --- */
    uint64_t tx_resp_profile;   /* responses sent on the profile of the
                                   frame they answer, not on our own     */
    uint64_t resp_profile_fail; /* transmit_profile() refused: the
                                   response went on our own profile      */
    /* --- rate selection --- */
    /* DATA frames sent on the PHY profile k (index = profile id, 0 for
     * an id above 15), their airtime in samples, and how many of them
     * got no acknowledgement */
    uint64_t rate_tx[16], rate_air[16], rate_lost[16];
    uint64_t rate_select;       /* selections made                       */
    uint64_t rate_change;       /* selections that changed the profile
                                   towards a neighbour                   */
    uint64_t rate_report;       /* reports used (ACK, BLOCK_ACK, CTS)    */
    uint64_t rate_probe;        /* exchanges that tried the next faster
                                   profile                               */
    uint64_t rate_stale;        /* selections without a usable estimate:
                                   none yet, or older than stale_ms      */
    uint64_t rate_rev_limit;    /* selections of a lower profile than
                                   the forward link alone would choose,
                                   because the response on that one would
                                   not come back over the reverse link   */
    uint64_t tx_bcast_profile;  /* management and broadcast frames sent
                                   on the broadcast profile, not on our
                                   own                                   */
    /* --- relay through the hotspot and COPE --- */
    uint64_t relay_tx;          /* client: MSDUs sent to the hotspot for
                                   relaying                              */
    uint64_t relay_fwd;         /* hotspot: relayed MSDUs queued for the
                                   final destination                     */
    uint64_t relay_rx;          /* relayed MSDUs delivered here          */
    uint64_t relay_drop;        /* hotspot: relayed MSDUs not forwarded
                                   (not a client, wrong source, queue)   */
    uint64_t cope_tx;           /* hotspot: CODED bursts                 */
    uint64_t cope_tx_native;    /* native MSDUs in the CODED bursts      */
    uint64_t cope_ack_split;    /* CODED bursts that only one receiver
                                   acknowledged                          */
    uint64_t cope_rx;           /* CODED frames for this station         */
    uint64_t cope_rx_decoded;   /* of these, decoded                     */
    uint64_t cope_rx_nokey;     /* own MSDU not in the pool: no ACK      */
};
void fart_mac_get_stats(const fart_mac_t *m, struct fart_mac_stats *s);

/* Derived timing, in samples. The formulas are in src/mac/mac.c. */
struct fart_mac_timing {
    uint32_t block;       /* tick period T_B                             */
    uint32_t turnaround;  /* T_ta                                        */
    uint32_t rx_latency;  /* T_rx                                        */
    uint32_t cca;         /* T_cca                                       */
    uint32_t slot;        /* backoff slot                                */
    uint32_t sifs;        /* frame end -> earliest response              */
    uint32_t resp_gap;    /* G: longest frame end -> response start      */
    uint32_t pifs;        /* DIFS - slot: reserved for the access point  */
    uint32_t difs;        /* idle time before backoff counts             */
    uint32_t xifs;        /* the same after the last frame of an exchange */
    uint32_t eifs;        /* idle time after a bad frame                 */
    uint32_t ack_air, cts_air; /* airtime of ACK and CTS                 */
    uint32_t ack_timeout, cts_timeout; /* from the end of our burst      */
    /* block acknowledgement; 0 until fart_mac_timing_block_ack()        */
    uint32_t ba_air;      /* airtime of BLOCK_ACK                        */
    uint32_t ba_timeout;  /* from the end of the aggregate or of the
                             BLOCK_ACK_REQ                               */
    uint32_t agg_gap;     /* longest gap between two MPDUs of an
                             aggregate: one block                        */
};

/* Pure helper: derive the timing from a configuration. The analytic
 * model and the simulator use the same function as the MAC. */
void fart_mac_derive_timing(const struct fart_mac_config *cfg,
                            uint32_t block_samples, size_t ack_air,
                            size_t cts_air, struct fart_mac_timing *t);
/* Add the block acknowledgement times to a derived timing. `ba_air` is
 * the airtime of a BLOCK_ACK frame (22 bytes, 33 with the callsign). */
void fart_mac_timing_block_ack(struct fart_mac_timing *t, size_t ba_air);
/* Timing of a running MAC. Returns -1 while the block length is unknown. */
int  fart_mac_get_timing(const fart_mac_t *m, struct fart_mac_timing *t);

/* Mean time that a new frame waits for the medium while other stations
 * contend, in samples: the idle time and the mean number of slots.
 * Random access: DIFS and cw_min / 2 slots. Ordered access: XIFS and
 * half a round of the stations that are active now. 0 while the block
 * length is unknown. */
uint32_t fart_mac_access_wait(const fart_mac_t *m);

/* Neighbour table (from HELLO / BEACON frames). */
struct fart_mac_neighbour {
    fart_addr_t addr;
    uint32_t uid;
    char     callsign[FART_MAC_CALLSIGN_MAX + 1];
    bool     has_ipv4;
    uint8_t  ipv4[4];
    uint8_t  ipv4_prefix;
    uint32_t caps;
    uint16_t max_mpdu;
    fart_sample_t last_heard;
    float    rssi_db, snr_db;
    /* --- added --- */
    uint8_t  auth;              /* enum fart_mac_auth_state of the last
                                   HELLO / BEACON                        */
    uint8_t  key_id[FART_AUTH_KEYID_LEN]; /* if auth is not UNSIGNED     */
    uint8_t  role;              /* enum fart_mac_role that its last HELLO
                                   or BEACON announced                   */
    bool     partner;           /* this station exchanges data with it
                                   (see "Roles" in src/mac/mac_frame.h)  */
    bool     asked_key;         /* it asked for our public key: it does
                                   not know us (asked_key_at)            */
    fart_sample_t asked_key_at;
    /* Bit error rate before the decoder (fart_mac_set_rx_ber()). */
    bool     has_ber_rx;        /* ber_rx holds a value                  */
    float    ber_rx;            /* of the last frame of the neighbour at
                                   this station                          */
    bool     has_ber_tx;        /* ber_tx holds a value                  */
    float    ber_tx;            /* of our last frame at the neighbour,
                                   from its ACK or BLOCK_ACK             */
    uint8_t  phy_id;            /* PHY profile of its last frame
                                   (fart_mac_set_rx_profile()); 0 = not
                                   known                                 */
    /* --- rate selection --- */
    uint16_t phy_mask;          /* profiles it receives (bit k = profile
                                   k, 1..15), from FART_TLV_PHY_LIST;
                                   0 = it sent no list                   */
    uint8_t  tx_profile;        /* profile of our last DATA frame to it;
                                   0 = none yet                          */
    uint8_t  rx_profile;        /* profile of its last DATA frame to this
                                   station; 0 = none yet                 */
    bool     has_snr_tx;        /* snr_tx holds a value                  */
    float    snr_tx;            /* SNR of our last frame at the
                                   neighbour, from its response          */
    float    rate_q_db;         /* link quality that the rate selection
                                   uses now; NaN = none                  */
};
/* The profile for management and broadcast frames now: with a rate
 * selection the most robust profile that this station sends and every
 * neighbour receives, else the profile of the station
 * (fart_mac_config.phy_profile). */
uint8_t fart_mac_bcast_profile(const fart_mac_t *m);
/* The profiles that the rate selection chooses from now: the most
 * robust one in *lo and the fastest one in *hi. False without a rate
 * selection, and both are 0 then. */
bool fart_mac_rate_span(const fart_mac_t *m, uint8_t *lo, uint8_t *hi);
/*
 * Strangers: stations that the authentication policy keeps out, and
 * stations that sign with a key that is not in the database. The list
 * is for the operator: who is there, why it is not a neighbour, and its
 * public key if it showed one (PUBKEY TLV, checked against the
 * signature of the frame). An entry leaves the list when the station
 * was silent for FART_MAC_STRANGER_TIMEOUT_S, when its frame passes the
 * check, or with fart_mac_auth_keys_changed().
 */
#define FART_MAC_STRANGERS_MAX      16u
#define FART_MAC_STRANGER_TIMEOUT_S 600u
enum fart_mac_stranger_why {
    FART_STRANGER_UNSIGNED    = 0, /* no signature                       */
    FART_STRANGER_UNKNOWN_KEY = 1, /* signed, the key is not known       */
    FART_STRANGER_DENIED      = 2, /* the key has the deny mark          */
    FART_STRANGER_BAD_SIG     = 3, /* wrong signature, or the callsign is
                                      not the one of the key             */
    FART_STRANGER_CLOCK       = 4, /* counter too far from our clock     */
    FART_STRANGER_NOT_HOTSPOT = 5, /* BEACON of a known key without the
                                      hotspot mark                       */
};
struct fart_mac_stranger {
    fart_addr_t addr;
    char     callsign[FART_MAC_CALLSIGN_MAX + 1]; /* as in its frame      */
    uint8_t  why;               /* enum fart_mac_stranger_why            */
    bool     passes;            /* its frames pass the policy (verify if
                                   known): it is a neighbour too         */
    bool     has_key_id;        /* the frame had an AUTH TLV             */
    uint8_t  key_id[FART_AUTH_KEYID_LEN];
    bool     has_pub;           /* it showed its public key and the
                                   signature of that frame was good      */
    uint8_t  pub[FART_AUTH_PUBKEY_LEN];
    bool     key_changed;       /* another key is known for its callsign */
    bool     is_hotspot;        /* the last frame was a BEACON           */
    bool     joined;            /* hotspot: it sent a JOIN               */
    bool     asked_key;         /* it asked for our public key           */
    fart_sample_t asked_key_at;
    fart_sample_t first_heard, last_heard;
    float    rssi_db, snr_db;
    uint32_t frames;
};
/* Copies up to `cap` entries, returns the number of strangers. */
size_t fart_mac_get_strangers(const fart_mac_t *m,
                              struct fart_mac_stranger *out, size_t cap);
/* Text for enum fart_mac_stranger_why. */
const char *fart_mac_stranger_why_name(int why);
/* The key database of ops->verify changed (a key was added, denied or
 * removed): forget the strangers. The next frame of each station is
 * judged with the new database, and our next HELLO asks the strangers
 * with a key for it once more, so that this frame comes now. The pins
 * stay: call fart_mac_auth_drop_key() for every key that is not
 * verified any more. */
void fart_mac_auth_keys_changed(fart_mac_t *m);
/* The key with this id is not verified any more (denied, removed, or
 * it lost its callsign or its hotspot mark): its pins end. A neighbour
 * with it leaves the neighbour table now, the lease of a client of the
 * hotspot with it ends, and a client of a hotspot with it scans again. */
void fart_mac_auth_drop_key(fart_mac_t *m,
                            const uint8_t key_id[FART_AUTH_KEYID_LEN]);

/* The node address holds the pin of a verified station now (trust model
 * in src/mac/mac.c): a neighbour, a client of this hotspot or the
 * hotspot of this client that is verified. The IP adapter asks this
 * before it lets another station take an IP address. */
bool fart_mac_pinned(const fart_mac_t *m, fart_addr_t addr);
/* Both node addresses hold the pin of the same key: one verified
 * station, for example on a new node address while its old entry has
 * not timed out yet. */
bool fart_mac_same_pin(const fart_mac_t *m, fart_addr_t a, fart_addr_t b);

/*
 * The last frame that broke a pin, for the log and the operator. The
 * frame was dropped. Returns false while there was none.
 */
enum fart_mac_pin_why {
    /* It claims the callsign of a verified key and has no good
     * signature of that key: no signature, or another key. */
    FART_PIN_CALLSIGN = 1,
    /* It has a good signature of a verified key and claims another
     * callsign than the one of the key. */
    FART_PIN_KEY      = 2,
    /* It comes from the node address of a verified station, and that
     * station did not sign it, or its callsign field names another
     * station. */
    FART_PIN_ADDR     = 3,
};
struct fart_mac_pin_alert {
    uint8_t  why;               /* enum fart_mac_pin_why                 */
    uint8_t  type;              /* frame type, FART_FT_*                 */
    fart_addr_t addr;           /* source address of the frame           */
    char     callsign[FART_MAC_CALLSIGN_MAX + 1]; /* as the frame claims
                                   it; empty = none                      */
    char     pinned[FART_MAC_CALLSIGN_MAX + 1];   /* the verified
                                   callsign that the frame ran into      */
    bool     has_key_id;        /* the frame had an AUTH TLV             */
    uint8_t  key_id[FART_AUTH_KEYID_LEN];
    fart_sample_t at;
};
bool fart_mac_get_pin_alert(const fart_mac_t *m,
                            struct fart_mac_pin_alert *out);
/* Text for enum fart_mac_pin_why. */
const char *fart_mac_pin_why_name(int why);

/* What the signature check said about the last frame given to
 * fart_mac_rx(), for the monitor. */
enum fart_mac_rx_auth {
    FART_RX_AUTH_NONE        = 0, /* not checked: no management frame, not
                                     for this station, or policy "off"   */
    FART_RX_AUTH_VERIFIED    = 1, /* good signature of a verified key     */
    FART_RX_AUTH_UNKNOWN_KEY = 2, /* signed, key not known: not checked   */
    FART_RX_AUTH_HEARD_KEY   = 3, /* key not verified, the signature fits
                                     the public key the station showed    */
    FART_RX_AUTH_BAD_SIG     = 4,
    FART_RX_AUTH_DENIED      = 5,
    FART_RX_AUTH_REPLAY      = 6,
    FART_RX_AUTH_CLOCK       = 7,
    FART_RX_AUTH_UNSIGNED    = 8, /* management frame without a signature */
};
int fart_mac_rx_auth(const fart_mac_t *m);

/*
 * Replay state: the counter of our last signed frame and the last
 * counter of each key we verified. The daemon stores it in a file and
 * gives it back after a restart. Then our counter never goes back, also
 * when the clock does, and a recorded frame of a key we heard before
 * the restart is still a replay.
 */
struct fart_mac_auth_ctr {
    uint8_t  key_id[FART_AUTH_KEYID_LEN];
    uint64_t counter;
};
#define FART_MAC_AUTH_CTR_MAX 64u
/* Copies up to `cap` entries, returns their number. *own gets our last
 * counter (0 = we signed nothing yet). */
size_t fart_mac_auth_counters(const fart_mac_t *m, uint64_t *own,
                              struct fart_mac_auth_ctr *out, size_t cap);
/* Our next counter is above `own`; each key continues above its entry. */
void fart_mac_auth_restore(fart_mac_t *m, uint64_t own,
                           const struct fart_mac_auth_ctr *in, size_t n);
/* The wall clock now (Unix time in ms), for a clock that was set after
 * the start (GNSS). The counter still only grows. 0 = no change. */
void fart_mac_set_wall_clock(fart_mac_t *m, uint64_t unix_ms);

/* Copies up to `cap` entries, returns the number of neighbours. */
size_t fart_mac_get_neighbours(const fart_mac_t *m,
                               struct fart_mac_neighbour *out, size_t cap);

/* Find the first TLV of `type` in a TLV area. Returns 0 and sets
 * value/len, or -1 if it is not there or the area is malformed. */
int fart_mac_tlv_find(const uint8_t *tlv, size_t tlv_len, uint8_t type,
                      const uint8_t **value, size_t *len);

/* TLV types in HELLO / BEACON. */
enum fart_mac_tlv {
    FART_TLV_CALLSIGN  = 0x01, /* 1..16 of A-Z 0-9 - / . (mac_frame.h)  */
    FART_TLV_IPV4      = 0x02, /* 4 bytes address + 1 byte prefix length */
    FART_TLV_CAPS      = 0x03, /* u32 capability bits + u16 max MPDU     */
    FART_TLV_PHY_LIST  = 0x04, /* PHY profile ids that the station
                                  receives, one byte each, from the most
                                  robust to the fastest                  */
    FART_TLV_IPV6      = 0x05, /* 16 bytes prefix + 1 byte prefix length
                                  + 1 byte length of the pool: the IPv6
                                  prefix of a client (ACCEPT)            */
    FART_TLV_HELLO_INT = 0x06, /* u16, HELLO interval in 100 ms units    */
    FART_TLV_LOCATOR   = 0x07, /* reserved: Maidenhead locator, ASCII    */
    FART_TLV_AP_INFO   = 0x08, /* BEACON: flags, offer, challenge
                                  lifetime, epoch, challenge, network
                                  name                                   */
    FART_TLV_AUTH      = 0x09, /* signature of the frame; always the last
                                  TLV. Nothing is ever encrypted.        */
    FART_TLV_REQUEST   = 0x0A, /* JOIN: u16 FART_REQ_* bits              */
    FART_TLV_CHALLENGE = 0x0B, /* JOIN: the challenge of the BEACON      */
    FART_TLV_NONCE     = 0x0C, /* JOIN: nonce of the client; ACCEPT and
                                  REJECT: the same nonce                 */
    FART_TLV_LEASE     = 0x0D, /* ACCEPT: u32 lease time in seconds      */
    FART_TLV_GATEWAY   = 0x0E, /* ACCEPT: IPv4 address of the gateway    */
    FART_TLV_DTN_NODE  = 0x0F, /* ACCEPT: scheme (1) + node id           */
    FART_TLV_REASON    = 0x10, /* REJECT: u8 enum fart_mac_reject, then
                                  optional ASCII text                    */
    FART_TLV_ADDR      = 0x11, /* HELLO / BEACON / JOIN: u8 FART_ADDR_F_*,
                                  the claim of the source address        */
    FART_TLV_ADDR_CONFLICT = 0x12, /* HELLO / BEACON: two neighbours use
                                  one address: address (u16) + UID of the
                                  station that keeps it (u32). Can repeat */
    FART_TLV_KEY_REQUEST = 0x13, /* HELLO / BEACON: key ids (8 bytes
                                  each, up to 4) of stations whose public
                                  key the sender wants to see             */
    FART_TLV_PUBKEY    = 0x14, /* HELLO / BEACON / JOIN: the 32-byte
                                  public key of the sender. Its first 8
                                  bytes are the key id of the AUTH TLV   */
    FART_TLV_DNS       = 0x15, /* ACCEPT: IPv4 addresses of DNS servers,
                                  4 bytes each, 1 to 3 of them           */
    FART_TLV_DNS6      = 0x16, /* ACCEPT: IPv6 addresses of DNS servers,
                                  16 bytes each, 1 or 2 of them          */
};
/* The byte layouts of the TLVs are in src/mac/mac_frame.h. */

/* Capability bits in FART_TLV_CAPS. All the bits are defined here, and
 * tools/wireshark/fart.lua names the same ones. */
#define FART_CAP_FRAG      0x00000001u /* reassembly                    */
#define FART_CAP_RTS_CTS   0x00000002u /* answers RTS with CTS          */
#define FART_CAP_AP        0x00000004u /* hotspot (sends BEACON)        */
#define FART_CAP_BLOCK_ACK 0x00000008u /* receives aggregates, answers
                                          with BLOCK_ACK                */
#define FART_CAP_RATE      0x00000010u /* selects the PHY profile of each
                                          DATA frame: its frames come on
                                          any profile of our PHY_LIST, its
                                          management frames on the most
                                          robust common one             */
#define FART_CAP_HARQ      0x00000020u /* the receiver combines a failed
                                          burst with its retransmission
                                          (Chase combining)             */
/* The shortest frame that a receiver keeps for Chase combining. Shorter
 * frames (ACK, CTS, BLOCK_ACK, BLOCK_ACK_REQ) are never combined: their
 * coded bits are too few for the pairing test of the PHY. */
#define FART_MAC_HARQ_MIN_LEN 32u
#define FART_CAP_HARQ_IR   0x00002000u /* the receiver combines bursts of
                                          any redundancy version (PHY
                                          header RV bits, incremental
                                          redundancy); with FART_CAP_HARQ */
#define FART_CAP_ACK_BER   0x00000040u /* reads, and sends to a station
                                          with this bit, the ACK with the
                                          bit error rate byte           */
#define FART_CAP_HC        0x00000080u /* IP adapter: receives and wants
                                          FART-HC, the payload types
                                          FART_PT_IPV4_HC and
                                          FART_PT_IPV6_HC               */
#define FART_CAP_RESP_PROFILE 0x00000100u /* sends ACK, BLOCK_ACK and CTS
                                          on the PHY profile of the frame
                                          they answer                   */
#define FART_CAP_SCAN      0x00000200u /* in a HELLO: the station looks
                                          for a hotspot (probe); a
                                          hotspot answers with a BEACON */
#define FART_CAP_RDG       0x00000400u /* takes a reverse direction
                                          grant: an aggregate right after
                                          the BLOCK_ACK to its own one   */
#define FART_CAP_HC_ULA    0x00000800u /* IP adapter: rebuilds the FART-HC
                                          contexts 1 and 2, the unique
                                          local prefix of the callsign
                                          of each end of the hop        */
#define FART_CAP_ADDR      0x00001000u /* sends the ADDR TLV, reads and
                                          sends ADDR_CONFLICT reports   */
#define FART_CAP_RELAY     0x00004000u /* hotspot: relays unicast MSDUs
                                          between its clients            */
#define FART_CAP_COPE      0x00008000u /* hotspot: sends CODED frames;
                                          client: keeps its relayed
                                          MSDUs and decodes CODED frames */

#define FART_CAP_AUTH_REQ  0x00010000u /* policy "require": takes DATA
                                          only from stations whose key
                                          it knows                      */
#define FART_CAP_CLIENT    0x00020000u /* the station has the role client:
                                          in every HELLO and LEAVE of a
                                          client, with or without a lease */

/*
 * The bits of an MPDU that differ between a transmission and a
 * retransmission of the same MPDU (the retry flag, the BA_REQ flag, the
 * duration field), as a mask for fart_phy_set_harq(): a 1 marks a bit
 * that can change. Writes the mask of the first bytes of the MPDU and
 * returns its length (10), or 0 if cap is too small.
 */
size_t fart_mac_harq_mask(uint8_t *mask, size_t cap);

/*
 * Fragmentation: an MSDU of msdu_len bytes that does not fit in one MPDU
 * (more than frag_payload bytes, the payload of the fragment threshold)
 * goes in N = ceil(msdu_len / frag_payload) fragments of equal size, the
 * first msdu_len mod N of them one byte longer. No fragment is a short
 * tail: a frame below FART_MAC_HARQ_MIN_LEN is never combined, and a
 * 1600 byte MSDU on profile 1 lost its tail of 26 bytes at the edge
 * although its first fragment was recovered every time (measured over a
 * cable). Returns the payload bytes of the fragment that starts at
 * `off` (a fragment boundary), 0 when off >= msdu_len.
 */
size_t fart_mac_frag_len(size_t msdu_len, size_t frag_payload, size_t off);

/* Payload types (MSDU). */
enum fart_payload_type {
    FART_PT_IPV4 = 0x04,
    FART_PT_IPV6 = 0x06,
    FART_PT_IPV4_HC = 0x44, /* IPv4 with FART-HC header compression    */
    FART_PT_IPV6_HC = 0x46, /* IPv6 with RFC 6282 IPHC compression     */
    FART_PT_RELAY = 0x52, /* relay header + MSDU (src/mac/relay.h). The
                             MAC handles it: never given to ops->deliver */
    FART_PT_TEST = 0x7E, /* traffic generator */
};

#endif /* FART_MAC_H */
