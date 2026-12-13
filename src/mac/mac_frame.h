/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * MAC frame format (MPDU). The PHY adds preamble, PHY header and CRC;
 * the MAC frame has no check sequence of its own.
 *
 * All multi-byte fields are little-endian.
 *
 * Common header, 10 bytes, in every frame:
 *
 *   off len field
 *    0   1  ver_type   bits 7..5 protocol version, bits 4..0 frame type
 *    1   1  flags      FART_FF_*
 *    2   2  network_id
 *    4   2  dst        destination node address (0xFFFF = broadcast)
 *    6   2  src        source node address
 *    8   2  duration   time the medium stays reserved AFTER the end of
 *                      this frame, unit 100 us (virtual carrier sense)
 *
 * DATA (type 0), header 13 bytes:
 *   10   2  seqctl     bits 15..4 sequence number of the MSDU,
 *                      bits 3..0 fragment number
 *   12   1  payload_type
 *   13   n  payload (fragment of the MSDU)
 *
 * ACK (type 1), 13 or 14 bytes:
 *   10   2  seqctl     copy of the seqctl of the acknowledged DATA
 *   12   1  snr        SNR of the acknowledged frame at the receiver,
 *                      signed, 0.5 dB steps, -128 = not known
 *   13   1  ber        optional: bit error rate estimate for the
 *                      acknowledged frame, as in BLOCK_ACK. Only in an
 *                      ACK to a station that announced FART_CAP_ACK_BER,
 *                      from a station that announced it too.
 *
 * RTS (type 2), 10 bytes: common header only.
 *
 * CTS (type 3), 11 bytes:
 *   10   1  snr        SNR of the RTS at the receiver (as in ACK)
 *
 * Management frames: HELLO (type 4), BEACON (5), JOIN (6), ACCEPT (7),
 * LEAVE (8) and REJECT (13), 14 bytes + TLVs:
 *   10   4  uid        random station instance id (address conflicts)
 *   14   n  TLVs       type (1), length (1), value (length)
 *
 * HELLO, BEACON and LEAVE go to the broadcast address. JOIN goes to the
 * hotspot, ACCEPT and REJECT go to the client. No management frame is
 * acknowledged and none sets the duration field.
 *
 * Any frame with the flag CALLSIGN carries 11 more bytes at its end:
 * the callsign of the sender (see FART_CALLSIGN_FIELD_LEN). The offsets
 * above do not change.
 *
 * BLOCK_ACK (type 9), 22 bytes: answer to an aggregate or to a
 * BLOCK_ACK_REQ.
 *   10   2  ssn        bits 15..4: sequence number of the first MSDU
 *                      that the receiver still waits for. All MSDUs
 *                      before it are done. bits 3..0: 0
 *   12   1  snr        SNR of the frame that asked for the BLOCK_ACK
 *                      (as in ACK)
 *   13   1  ber        estimate of the bit error rate before the FEC
 *                      decoder for that frame, for the rate selection
 *                      of the sender: -10 log10(BER) in 0.25 dB steps
 *                      (0 = 1 or worse, 254 = 10^-6.35 or better),
 *                      255 = not known (a PHY without the estimate).
 *   14   8  bitmap     64 bits, little-endian. Bit k: the receiver holds
 *                      the MSDU with the sequence number ssn + k. Bit 0
 *                      is always 0.
 *
 * BLOCK_ACK_REQ (type 10), 12 bytes:
 *   10   2  ssn        bits 15..4: sequence number of the oldest MSDU
 *                      the sender still has for this receiver (or of
 *                      its next new MSDU). The receiver gives up all
 *                      MSDUs before it.
 *                      bits 3..0: 0
 *
 * A DATA frame with the flag AGG is one MPDU of an aggregate: a row of
 * DATA frames of one sender to one receiver, each in its own burst,
 * with no ACK between them. Its fragment number is 0. The last one has
 * the flag BA_REQ and is answered with BLOCK_ACK.
 *
 * CODED (type 14), 24 bytes + payload: COPE, two relayed MSDUs XORed
 * in one burst for two receivers (src/mac/relay.h). Common header: dst
 * is the first receiver, the duration covers both ACKs.
 *   10   2  dst1       second receiver
 *   12   2  seqctl0    sequence number of the native MSDU for dst (the
 *                      queue of the hotspot to dst), fragment 0
 *   14   2  seqctl1    the same for dst1
 *   16   2  len0       length of the native MSDU for dst
 *   18   2  len1       length of the native MSDU for dst1
 *   20   2  key0       relay id of the MSDU that dst holds: the native
 *                      for dst1, which dst sent
 *   22   2  key1       relay id of the native for dst, which dst1 sent
 *   24   n  payload    native0 XOR native1, the shorter one padded with
 *                      zeros, n = max(len0, len1)
 * Both natives are MSDUs with the payload type FART_PT_RELAY. dst
 * answers with the ACK of seqctl0 after SIFS, dst1 with the ACK of
 * seqctl1 one ACK slot later (see "Relay and COPE" in mac.c).
 *
 * Types 11 and 12 are reserved for the polled access and for PHY
 * management. A station that does not know a type still reads the
 * common header and obeys the duration field.
 *
 * ---------------------------------------------------------------------
 * TLVs of the management frames (values, without type and length)
 * ---------------------------------------------------------------------
 *   0x01 CALLSIGN   1..16 characters of A-Z, 0-9, '-', '/', '.' (lower
 *                   case is read as upper case); another byte makes the
 *                   frame malformed
 *   0x02 IPV4       address (4) + prefix length (1). HELLO / BEACON: the
 *                   address of the sender. JOIN: the address the client
 *                   would like to keep. ACCEPT: the assigned address.
 *   0x03 CAPS       capability bits (u32) + largest MPDU (u16)
 *   0x05 IPV6       prefix (16) + prefix length (1) + length of the pool
 *                   (1). ACCEPT only. The sub-prefix 0 of the pool, as a
 *                   /64, is the IPv6 prefix of the radio link.
 *   0x06 HELLO_INT  u16, HELLO or BEACON interval in 100 ms units
 *   0x08 AP_INFO    BEACON only, 17 bytes + network name:
 *                     0  1  flags      bit 0 CLOSED: a JOIN must have a
 *                                      good signature of a known key
 *                                      bit 1 UPLINK: the hotspot forwards
 *                                      IP datagrams of its clients to
 *                                      another network now
 *                                      bits 2 to 7: sent as 0, ignored
 *                     1  2  offer      FART_REQ_* bits the hotspot can
 *                                      assign
 *                     3  2  lifetime   time in seconds a client may use
 *                                      the challenge after this BEACON
 *                     5  4  epoch      random number of this run of the
 *                                      hotspot. A new value = the hotspot
 *                                      restarted and lost its clients.
 *                     9  8  challenge  random, new every `lifetime`
 *                    17  n  name       network name, 0..32 bytes of
 *                                      printable ASCII without the
 *                                      blank (0x21 to 0x7E)
 *   0x09 AUTH       signature, 81 bytes, always the last TLV:
 *                     0  1  alg        1 = Ed25519 (RFC 8032, pure)
 *                     1  8  key_id     first 8 bytes of the public key
 *                     9  8  counter    u64: Unix time of the signer in
 *                                      milliseconds, strictly increasing
 *                                      for each frame of the key
 *                    17 64  signature
 *   0x0A REQUEST    JOIN: u16 FART_REQ_* bits the client asks for
 *   0x0B CHALLENGE  JOIN: 8 bytes, copy of the challenge of the BEACON
 *   0x0C NONCE      JOIN: 8 random bytes of the client. ACCEPT / REJECT:
 *                   copy of the nonce of the JOIN they answer.
 *   0x0D LEASE      ACCEPT: u32, lease time in seconds
 *   0x0E GATEWAY    ACCEPT: IPv4 address of the gateway (4)
 *   0x0F DTN_NODE   ACCEPT: scheme (1) + node id. Scheme 1 (ipn): u64
 *                   node number. Scheme 2 (dtn): the endpoint id, 1..63
 *                   bytes of printable ASCII without the blank (0x21 to
 *                   0x7E), for example "dtn://n0call.example/": the
 *                   callsign in lower case with '_' for a '/'. One TLV
 *                   per scheme.
 *   0x10 REASON     REJECT: reason code (1, enum fart_mac_reject) +
 *                   optional ASCII text
 *   0x11 ADDR       HELLO, BEACON, LEAVE, JOIN: the claim of the source
 *                   address, 1 byte of flags:
 *                     bit 0 FIXED      the address is configured, the
 *                                      station can not move
 *                     bit 1 TENTATIVE  an automatic address that the
 *                                      station took a moment ago
 *                   A frame without it is an established automatic
 *                   claim (flags 0).
 *   0x12 ADDR_CONFLICT  HELLO, BEACON: the sender heard two stations
 *                   with one address. address (2) + UID (4) of the
 *                   station that keeps it. The other station moves, or
 *                   warns its operator. One TLV per address.
 *   0x13 KEY_REQUEST  HELLO, BEACON: 1 to 4 key ids, 8 bytes each. The
 *                   sender heard signed frames of these keys and does
 *                   not have them. The station with such a key id puts
 *                   its PUBKEY in its next HELLO, BEACON or JOIN.
 *   0x14 PUBKEY     HELLO, BEACON, JOIN: the Ed25519 public key of the
 *                   sender, 32 bytes. Only in a signed frame; its first
 *                   8 bytes are the key_id of the AUTH TLV. Also sent
 *                   after a REJECT with the reason unknown-key.
 *   0x15 DNS        ACCEPT: IPv4 addresses of DNS servers, 4 bytes each,
 *                   1 to 3 of them. Only with an IPV4 TLV.
 *   0x16 DNS6       ACCEPT: IPv6 addresses of DNS servers, 16 bytes each,
 *                   1 or 2 of them. Only with an IPV6 TLV.
 * A receiver takes the whole addresses of a DNS or DNS6 TLV up to the
 * count above and ignores the rest of the value.
 * A receiver skips a TLV type it does not know.
 *
 * ---------------------------------------------------------------------
 * Roles
 * ---------------------------------------------------------------------
 * A station has one of three roles. The role that a station announces
 * is read from its last HELLO or BEACON: a hotspot sends BEACON frames
 * (and the capability AP), a client sets the capability CLIENT, and a
 * station with neither is a peer.
 *
 * A station exchanges DATA, CODED, RTS and BLOCK_ACK_REQ frames only
 * with its partners, and drops such a frame from any other source
 * without an answer:
 *   - The partners of a peer are the stations that announce the role
 *     peer. A peer also takes such frames from a station whose HELLO it
 *     has not heard yet. A peer never sends JOIN.
 *   - The partners of a hotspot are the clients that hold a lease of it.
 *   - The partners of a client with a lease are its hotspot and every
 *     station that announces the role client. A client without a lease
 *     has no partner.
 * With the authentication policy require, a peer or a client takes as a
 * partner only a station whose last HELLO had a good signature of a
 * verified key, and a peer takes nothing from a station it has not
 * heard.
 * A client sends a HELLO within 1 s after an ACCEPT that changed its
 * lease or its addresses, so that the hotspot and the other clients
 * learn them soon.
 *
 * The role does not change the channel access. Every station reads the
 * common header of every frame, obeys the duration field, and watches
 * the node addresses of all stations of its network for conflicts.
 *
 * A hotspot in a silent mode answers with a BEACON a HELLO that has the
 * capability SCAN and the first HELLO of a new station that has the
 * capability CLIENT. The HELLO of a peer does not wake it.
 *
 * ---------------------------------------------------------------------
 * Signed bytes
 * ---------------------------------------------------------------------
 * The signature in the AUTH TLV is the Ed25519 signature of
 *
 *   "FART-AUTH-1" + one zero byte            (12 bytes, domain tag)
 *   + the MPDU from its first byte up to the signature field
 *     (common header with all its fields as sent, uid, all TLVs, the
 *     type, length, alg, key_id and counter of the AUTH TLV)
 *   + the bytes of the MPDU after the signature field (only the 11-byte
 *     callsign field, if the flag CALLSIGN is set)
 *
 * The signed data is therefore the domain tag followed by the MPDU as
 * sent on air without the 64 signature bytes, so the signature covers
 * the frame type, the network ID, the source and destination addresses,
 * the challenge and the nonce.
 */
#ifndef FART_MAC_FRAME_H
#define FART_MAC_FRAME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fart/mac.h"

#define FART_MAC_VERSION     0u

enum fart_frame_type {
    FART_FT_DATA           = 0,
    FART_FT_ACK            = 1,
    FART_FT_RTS            = 2,
    FART_FT_CTS            = 3,
    FART_FT_HELLO          = 4,
    FART_FT_BEACON         = 5,  /* the HELLO of a hotspot, with AP_INFO  */
    FART_FT_JOIN           = 6,  /* client -> hotspot: admission request */
    FART_FT_ACCEPT         = 7,  /* hotspot -> client: lease, addresses   */
    FART_FT_LEAVE          = 8,  /* last frame of a station: identification
                                    at the end. Same layout as HELLO.     */
    FART_FT_BLOCK_ACK      = 9,  /* bitmap of the received MSDUs          */
    FART_FT_BLOCK_ACK_REQ  = 10, /* asks for a BLOCK_ACK, moves the window */
    FART_FT_GRANT          = 11, /* reserved: AP poll / reservation       */
    FART_FT_CHANNEL_SWITCH = 12, /* reserved                              */
    FART_FT_REJECT         = 13, /* hotspot -> client: no, and why        */
    FART_FT_CODED          = 14, /* COPE: two relayed MSDUs, XORed       */
};

/* flags */
#define FART_FF_RETRY     0x01u /* this MPDU was sent before             */
#define FART_FF_MORE_FRAG 0x02u /* more fragments of this MSDU follow    */
#define FART_FF_NO_ACK    0x04u /* reserved: unicast without ACK         */
#define FART_FF_RDG       0x08u /* DATA with AGG: sent in a reverse
                                   direction grant, right after our
                                   BLOCK_ACK. The receiver does not grant
                                   back (no chain of grants)             */
#define FART_FF_CALLSIGN  0x10u /* the last 11 bytes of the frame are the
                                   callsign of the sender                */
#define FART_FF_AUTH      0x20u /* reserved: an authentication trailer
                                   follows; not defined yet. A receiver
                                   of this version drops such a frame.
                                   The signed management frames do not
                                   set it: their signature is the AUTH
                                   TLV, which an old receiver skips.     */
#define FART_FF_AGG       0x40u /* DATA: MPDU of an aggregate. No ACK;
                                   the BLOCK_ACK reports it              */
#define FART_FF_BA_REQ    0x80u /* DATA with AGG: last MPDU of the
                                   aggregate, answer with BLOCK_ACK      */

/* Callsign field: up to 16 characters of the alphabet
 *   " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-/."   (values 0..39)
 * packed as one base-40 number, the first character is the least
 * significant digit, stored in 11 bytes little-endian. A space (value
 * 0) ends the callsign. Lower case letters are packed as upper case. */
#define FART_CALLSIGN_FIELD_LEN 11u
#define FART_CALLSIGN_CHARS     16u

#define FART_HDR_LEN        10u
#define FART_DATA_HDR_LEN   13u
#define FART_ACK_LEN        13u
#define FART_ACK_BER_LEN    14u /* ACK with the bit error rate byte */
#define FART_RTS_LEN        10u
#define FART_CTS_LEN        11u
#define FART_BA_LEN         22u
#define FART_BER_UNKNOWN    0xFFu
#define FART_BAR_LEN        12u
#define FART_HELLO_HDR_LEN  14u
#define FART_MGMT_HDR_LEN   FART_HELLO_HDR_LEN

/* AUTH TLV */
#define FART_AUTH_ALG_ED25519   1u
#define FART_AUTH_VALUE_LEN     (1u + FART_AUTH_KEYID_LEN + 8u + FART_AUTH_SIG_LEN)
#define FART_AUTH_TLV_LEN       (2u + FART_AUTH_VALUE_LEN)   /* 83 */
#define FART_AUTH_TAG           "FART-AUTH-1"                /* + NUL */
#define FART_AUTH_TAG_LEN       12u
/* AP_INFO TLV */
#define FART_AP_INFO_FIXED_LEN  17u
#define FART_AP_F_CLOSED        0x01u
#define FART_AP_F_UPLINK        0x02u
/* DTN_NODE TLV */
#define FART_DTN_SCHEME_IPN     1u
#define FART_DTN_SCHEME_DTN     2u

#define FART_SEQ_MOD        4096u
#define FART_FRAG_MAX       16u
#define FART_DUR_UNIT_US    100u
#define FART_SNR_UNKNOWN    (-128)

struct fart_frame_hdr {
    uint8_t  version;
    uint8_t  type;
    uint8_t  flags;
    uint16_t network_id;
    fart_addr_t dst, src;
    uint16_t duration;      /* 100 us units */
};

static inline uint16_t fart_get16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}
static inline void fart_put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}
static inline uint32_t fart_get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}
static inline uint64_t fart_get64(const uint8_t *p)
{
    return (uint64_t)fart_get32(p) | ((uint64_t)fart_get32(p + 4) << 32);
}
static inline void fart_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static inline void fart_put64(uint8_t *p, uint64_t v)
{
    fart_put32(p, (uint32_t)v);
    fart_put32(p + 4, (uint32_t)(v >> 32));
}

static inline uint16_t fart_seqctl(uint16_t seq, uint8_t frag)
{
    return (uint16_t)(((seq & 0x0FFFu) << 4) | (frag & 0x0Fu));
}
static inline uint16_t fart_seqctl_seq(uint16_t sc)  { return sc >> 4; }
static inline uint8_t  fart_seqctl_frag(uint16_t sc) { return sc & 0x0Fu; }

/* Write the common header. `buf` has at least FART_HDR_LEN bytes. */
void fart_frame_put_hdr(uint8_t *buf, const struct fart_frame_hdr *h);

/* Parse the common header and check the minimum length of the frame
 * type. Returns 0, -1 if the frame is too short, -2 if the version is
 * not ours (the header fields are then not valid). */
int  fart_frame_parse(const uint8_t *buf, size_t len,
                      struct fart_frame_hdr *h);

/* Builders. Each returns the MPDU length, or 0 if `cap` is too small. */
size_t fart_frame_build_data(uint8_t *buf, size_t cap,
                             const struct fart_frame_hdr *h, uint16_t seqctl,
                             uint8_t payload_type, const uint8_t *payload,
                             size_t payload_len);
size_t fart_frame_build_ack(uint8_t *buf, size_t cap,
                            const struct fart_frame_hdr *h, uint16_t seqctl,
                            int8_t snr);
/* ACK with the bit error rate byte (FART_ACK_BER_LEN). */
size_t fart_frame_build_ack_ber(uint8_t *buf, size_t cap,
                                const struct fart_frame_hdr *h,
                                uint16_t seqctl, int8_t snr, uint8_t ber);
size_t fart_frame_build_rts(uint8_t *buf, size_t cap,
                            const struct fart_frame_hdr *h);
size_t fart_frame_build_cts(uint8_t *buf, size_t cap,
                            const struct fart_frame_hdr *h, int8_t snr);
/* `ssn` is a sequence number (0..4095), `bitmap` bit k = ssn + k. */
size_t fart_frame_build_ba(uint8_t *buf, size_t cap,
                           const struct fart_frame_hdr *h, uint16_t ssn,
                           int8_t snr, uint8_t ber, uint64_t bitmap);
size_t fart_frame_build_bar(uint8_t *buf, size_t cap,
                            const struct fart_frame_hdr *h, uint16_t ssn);
/* Management frame (HELLO, BEACON, JOIN, ...): header + uid; TLVs are
 * appended with fart_tlv_put(). */
size_t fart_frame_build_hello(uint8_t *buf, size_t cap,
                              const struct fart_frame_hdr *h, uint32_t uid);

/* A parsed AUTH TLV. `sig_off` is the offset of the signature field
 * from the start of the MPDU. */
struct fart_auth_tlv {
    uint8_t  alg;
    uint8_t  key_id[FART_AUTH_KEYID_LEN];
    uint64_t counter;
    size_t   sig_off;
};

/* Find the AUTH TLV of a management frame. `len` is the MPDU length
 * without the callsign field. Returns 0 and fills *a; 1 if the frame
 * has no AUTH TLV; -1 if the TLV area or the AUTH TLV is malformed, or
 * the AUTH TLV is not the last TLV. */
int fart_auth_tlv_parse(const uint8_t *mpdu, size_t len,
                        struct fart_auth_tlv *a);

/* Append an AUTH TLV with a zero signature at offset *len. Returns the
 * offset of the signature field, or 0 if it does not fit. */
size_t fart_auth_tlv_put(uint8_t *buf, size_t cap, size_t *len,
                         const uint8_t key_id[FART_AUTH_KEYID_LEN],
                         uint64_t counter);

/* Build the signed bytes of a management frame into `out` (capacity
 * FART_AUTH_TAG_LEN + total - 64). `total` is the whole MPDU length
 * with the callsign field, `sig_off` the offset of the signature.
 * Returns the number of bytes. */
size_t fart_auth_signed_bytes(uint8_t *out, const uint8_t *mpdu, size_t total,
                              size_t sig_off);

/* Append one TLV at offset *len. Returns 0, or -1 if it does not fit
 * (the buffer is then not changed). */
int fart_tlv_put(uint8_t *buf, size_t cap, size_t *len, uint8_t type,
                 const uint8_t *value, size_t value_len);

/* Pack / unpack the 11-byte callsign field. Pack returns -1 for an empty
 * or too long callsign or a character outside the alphabet. `out` of
 * unpack has room for FART_CALLSIGN_CHARS + 1 bytes. */
int  fart_callsign_pack(const char *callsign,
                        uint8_t out[FART_CALLSIGN_FIELD_LEN]);
void fart_callsign_unpack(const uint8_t in[FART_CALLSIGN_FIELD_LEN],
                          char *out);

/* Duration field <-> microseconds. Encoding rounds up and saturates. */
uint16_t fart_dur_encode_us(uint64_t us);
static inline uint64_t fart_dur_decode_us(uint16_t d)
{
    return (uint64_t)d * FART_DUR_UNIT_US;
}

/* SNR byte of ACK / CTS. */
int8_t fart_snr_encode(float snr_db);
float  fart_snr_decode(int8_t v); /* NaN if not known */

/* Bit error rate byte of BLOCK_ACK / ACK: -10 log10(BER) in 0.25 dB
 * steps, 0 to 254; FART_BER_UNKNOWN for NaN. */
uint8_t fart_ber_encode(float ber);
float   fart_ber_decode(uint8_t v); /* NaN if not known */

#endif /* FART_MAC_FRAME_H */
