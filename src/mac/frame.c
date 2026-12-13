/* SPDX-License-Identifier: GPL-3.0-or-later */
/* MAC frame encode / decode. See mac_frame.h for the byte layout. */
#include <math.h>
#include <string.h>

#include "mac_frame.h"

void fart_frame_put_hdr(uint8_t *buf, const struct fart_frame_hdr *h)
{
    buf[0] = (uint8_t)(((h->version & 0x07u) << 5) | (h->type & 0x1Fu));
    buf[1] = h->flags;
    fart_put16(buf + 2, h->network_id);
    fart_put16(buf + 4, h->dst);
    fart_put16(buf + 6, h->src);
    fart_put16(buf + 8, h->duration);
}

static size_t min_len(uint8_t type)
{
    switch (type) {
    case FART_FT_DATA:   return FART_DATA_HDR_LEN;
    case FART_FT_ACK:    return FART_ACK_LEN;
    case FART_FT_RTS:    return FART_RTS_LEN;
    case FART_FT_CTS:    return FART_CTS_LEN;
    case FART_FT_BLOCK_ACK:     return FART_BA_LEN;
    case FART_FT_BLOCK_ACK_REQ: return FART_BAR_LEN;
    case FART_FT_CODED:  return 24u; /* FART_CODED_HDR_LEN, relay.h */
    case FART_FT_HELLO:
    case FART_FT_BEACON:
    case FART_FT_JOIN:
    case FART_FT_ACCEPT:
    case FART_FT_REJECT:
    case FART_FT_LEAVE:  return FART_HELLO_HDR_LEN;
    default:             return FART_HDR_LEN;
    }
}

int fart_frame_parse(const uint8_t *buf, size_t len, struct fart_frame_hdr *h)
{
    if (buf == NULL || len < FART_HDR_LEN)
        return -1;
    h->version = buf[0] >> 5;
    h->type = buf[0] & 0x1Fu;
    if (h->version != FART_MAC_VERSION)
        return -2;
    h->flags = buf[1];
    h->network_id = fart_get16(buf + 2);
    h->dst = fart_get16(buf + 4);
    h->src = fart_get16(buf + 6);
    h->duration = fart_get16(buf + 8);
    if (len < min_len(h->type) +
              ((h->flags & FART_FF_CALLSIGN) ? FART_CALLSIGN_FIELD_LEN : 0u))
        return -1;
    return 0;
}

size_t fart_frame_build_data(uint8_t *buf, size_t cap,
                             const struct fart_frame_hdr *h, uint16_t seqctl,
                             uint8_t payload_type, const uint8_t *payload,
                             size_t payload_len)
{
    if (cap < FART_DATA_HDR_LEN + payload_len)
        return 0;
    fart_frame_put_hdr(buf, h);
    fart_put16(buf + 10, seqctl);
    buf[12] = payload_type;
    if (payload_len)
        memcpy(buf + FART_DATA_HDR_LEN, payload, payload_len);
    return FART_DATA_HDR_LEN + payload_len;
}

size_t fart_frame_build_ack(uint8_t *buf, size_t cap,
                            const struct fart_frame_hdr *h, uint16_t seqctl,
                            int8_t snr)
{
    if (cap < FART_ACK_LEN)
        return 0;
    fart_frame_put_hdr(buf, h);
    fart_put16(buf + 10, seqctl);
    buf[12] = (uint8_t)snr;
    return FART_ACK_LEN;
}

size_t fart_frame_build_rts(uint8_t *buf, size_t cap,
                            const struct fart_frame_hdr *h)
{
    if (cap < FART_RTS_LEN)
        return 0;
    fart_frame_put_hdr(buf, h);
    return FART_RTS_LEN;
}

size_t fart_frame_build_cts(uint8_t *buf, size_t cap,
                            const struct fart_frame_hdr *h, int8_t snr)
{
    if (cap < FART_CTS_LEN)
        return 0;
    fart_frame_put_hdr(buf, h);
    buf[10] = (uint8_t)snr;
    return FART_CTS_LEN;
}

size_t fart_frame_build_ack_ber(uint8_t *buf, size_t cap,
                                const struct fart_frame_hdr *h,
                                uint16_t seqctl, int8_t snr, uint8_t ber)
{
    if (cap < FART_ACK_BER_LEN ||
        fart_frame_build_ack(buf, cap, h, seqctl, snr) == 0)
        return 0;
    buf[13] = ber;
    return FART_ACK_BER_LEN;
}

uint8_t fart_ber_encode(float ber)
{
    if (isnan(ber))
        return FART_BER_UNKNOWN;
    if (ber >= 1.0f)
        return 0;
    if (ber <= 0.0f)
        return 254;
    float v = roundf(-40.0f * log10f(ber));
    return (uint8_t)(v > 254.0f ? 254.0f : v < 0.0f ? 0.0f : v);
}

float fart_ber_decode(uint8_t v)
{
    if (v == FART_BER_UNKNOWN)
        return NAN;
    return powf(10.0f, -(float)v / 40.0f);
}

size_t fart_frame_build_ba(uint8_t *buf, size_t cap,
                           const struct fart_frame_hdr *h, uint16_t ssn,
                           int8_t snr, uint8_t ber, uint64_t bitmap)
{
    if (cap < FART_BA_LEN)
        return 0;
    fart_frame_put_hdr(buf, h);
    fart_put16(buf + 10, fart_seqctl(ssn, 0));
    buf[12] = (uint8_t)snr;
    buf[13] = ber;
    fart_put64(buf + 14, bitmap);
    return FART_BA_LEN;
}

size_t fart_frame_build_bar(uint8_t *buf, size_t cap,
                            const struct fart_frame_hdr *h, uint16_t ssn)
{
    if (cap < FART_BAR_LEN)
        return 0;
    fart_frame_put_hdr(buf, h);
    fart_put16(buf + 10, fart_seqctl(ssn, 0));
    return FART_BAR_LEN;
}

size_t fart_frame_build_hello(uint8_t *buf, size_t cap,
                              const struct fart_frame_hdr *h, uint32_t uid)
{
    if (cap < FART_HELLO_HDR_LEN)
        return 0;
    fart_frame_put_hdr(buf, h);
    fart_put32(buf + 10, uid);
    return FART_HELLO_HDR_LEN;
}

int fart_tlv_put(uint8_t *buf, size_t cap, size_t *len, uint8_t type,
                 const uint8_t *value, size_t value_len)
{
    if (value_len > 255 || *len + 2 + value_len > cap)
        return -1;
    buf[*len] = type;
    buf[*len + 1] = (uint8_t)value_len;
    if (value_len)
        memcpy(buf + *len + 2, value, value_len);
    *len += 2 + value_len;
    return 0;
}

int fart_mac_tlv_find(const uint8_t *tlv, size_t tlv_len, uint8_t type,
                      const uint8_t **value, size_t *len)
{
    size_t off = 0;

    if (tlv == NULL)
        return -1;
    while (off + 2 <= tlv_len) {
        uint8_t t = tlv[off];
        size_t l = tlv[off + 1];
        if (off + 2 + l > tlv_len)
            return -1; /* malformed */
        if (t == type) {
            if (value)
                *value = tlv + off + 2;
            if (len)
                *len = l;
            return 0;
        }
        off += 2 + l;
    }
    return -1;
}

int fart_auth_tlv_parse(const uint8_t *mpdu, size_t len,
                        struct fart_auth_tlv *a)
{
    size_t off = FART_MGMT_HDR_LEN;

    if (len < FART_MGMT_HDR_LEN)
        return -1;
    while (off + 2 <= len) {
        uint8_t t = mpdu[off];
        size_t l = mpdu[off + 1];
        if (off + 2 + l > len)
            return -1;
        if (t == FART_TLV_AUTH) {
            const uint8_t *v = mpdu + off + 2;
            if (l != FART_AUTH_VALUE_LEN || off + 2 + l != len)
                return -1; /* wrong size, or not the last TLV */
            a->alg = v[0];
            memcpy(a->key_id, v + 1, FART_AUTH_KEYID_LEN);
            a->counter = fart_get64(v + 1 + FART_AUTH_KEYID_LEN);
            a->sig_off = off + 2 + 1 + FART_AUTH_KEYID_LEN + 8;
            return 0;
        }
        off += 2 + l;
    }
    return off == len ? 1 : -1;
}

size_t fart_auth_tlv_put(uint8_t *buf, size_t cap, size_t *len,
                         const uint8_t key_id[FART_AUTH_KEYID_LEN],
                         uint64_t counter)
{
    uint8_t v[FART_AUTH_VALUE_LEN];
    size_t at = *len;

    memset(v, 0, sizeof(v));
    v[0] = FART_AUTH_ALG_ED25519;
    memcpy(v + 1, key_id, FART_AUTH_KEYID_LEN);
    fart_put64(v + 1 + FART_AUTH_KEYID_LEN, counter);
    if (fart_tlv_put(buf, cap, len, FART_TLV_AUTH, v, sizeof(v)) != 0)
        return 0;
    return at + 2 + 1 + FART_AUTH_KEYID_LEN + 8;
}

size_t fart_auth_signed_bytes(uint8_t *out, const uint8_t *mpdu, size_t total,
                              size_t sig_off)
{
    size_t n = 0, tail = sig_off + FART_AUTH_SIG_LEN;

    memset(out, 0, FART_AUTH_TAG_LEN);
    memcpy(out, FART_AUTH_TAG, sizeof(FART_AUTH_TAG) - 1);
    n = FART_AUTH_TAG_LEN;
    memcpy(out + n, mpdu, sig_off);
    n += sig_off;
    if (total > tail) {
        memcpy(out + n, mpdu + tail, total - tail);
        n += total - tail;
    }
    return n;
}

const char *fart_mac_reject_name(int reason)
{
    switch (reason) {
    case FART_REJECT_NONE:            return "none";
    case FART_REJECT_UNKNOWN_KEY:     return "unknown-key";
    case FART_REJECT_BAD_SIGNATURE:   return "bad-signature";
    case FART_REJECT_POOL_EXHAUSTED:  return "pool-exhausted";
    case FART_REJECT_POLICY:          return "policy";
    case FART_REJECT_STALE_CHALLENGE: return "stale-challenge";
    case FART_REJECT_NOT_SIGNED:      return "not-signed";
    case FART_REJECT_BAD_REQUEST:     return "bad-request";
    case FART_REJECT_CLOCK:           return "clock";
    case FART_REJECT_ADDR_IN_USE:     return "address-in-use";
    default:                          return "unknown";
    }
}

bool fart_mac_text_ok(const char *text, size_t len)
{
    for (size_t i = 0; i < len; i++)
        if (text[i] < 0x21 || text[i] > 0x7E)
            return false;
    return true;
}

static const char cs_alphabet[] = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-/.";

int fart_callsign_pack(const char *callsign,
                       uint8_t out[FART_CALLSIGN_FIELD_LEN])
{
    size_t n = callsign ? strlen(callsign) : 0;

    memset(out, 0, FART_CALLSIGN_FIELD_LEN);
    if (n == 0 || n > FART_CALLSIGN_CHARS)
        return -1;
    /* Horner, from the last character: out = out * 40 + digit */
    for (size_t i = n; i-- > 0;) {
        char ch = callsign[i];
        if (ch >= 'a' && ch <= 'z')
            ch = (char)(ch - 'a' + 'A');
        const char *pos = ch ? strchr(cs_alphabet, ch) : NULL;
        if (!pos || pos == cs_alphabet)
            return -1; /* not in the alphabet, or a space inside */
        unsigned carry = (unsigned)(pos - cs_alphabet);
        for (size_t b = 0; b < FART_CALLSIGN_FIELD_LEN; b++) {
            unsigned v = out[b] * 40u + carry;
            out[b] = (uint8_t)v;
            carry = v >> 8;
        }
    }
    return 0;
}

void fart_callsign_unpack(const uint8_t in[FART_CALLSIGN_FIELD_LEN],
                          char *out)
{
    uint8_t v[FART_CALLSIGN_FIELD_LEN];
    size_t n = 0;

    memcpy(v, in, sizeof(v));
    while (n < FART_CALLSIGN_CHARS) {
        unsigned rem = 0;
        for (size_t b = FART_CALLSIGN_FIELD_LEN; b-- > 0;) {
            unsigned cur = (rem << 8) | v[b];
            v[b] = (uint8_t)(cur / 40u);
            rem = cur % 40u;
        }
        if (rem == 0)
            break;
        out[n++] = cs_alphabet[rem];
    }
    out[n] = '\0';
}

uint16_t fart_dur_encode_us(uint64_t us)
{
    uint64_t d = (us + FART_DUR_UNIT_US - 1) / FART_DUR_UNIT_US;
    return d > 0xFFFFu ? 0xFFFFu : (uint16_t)d;
}

int8_t fart_snr_encode(float snr_db)
{
    if (isnan(snr_db))
        return FART_SNR_UNKNOWN;
    float v = roundf(snr_db * 2.0f);
    if (v > 127.0f)
        v = 127.0f;
    if (v < -127.0f)
        v = -127.0f;
    return (int8_t)v;
}

float fart_snr_decode(int8_t v)
{
    return v == FART_SNR_UNKNOWN ? NAN : (float)v * 0.5f;
}
