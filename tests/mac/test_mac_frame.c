/* SPDX-License-Identifier: GPL-3.0-or-later */
/* MAC frame encode / decode: byte layout, TLVs, duration, SNR. */
#include <math.h>
#include <string.h>

#include "mac_frame.h"
#include "test_util.h"

static void test_data_layout(void)
{
    struct fart_frame_hdr h = {
        .version = FART_MAC_VERSION, .type = FART_FT_DATA,
        .flags = FART_FF_RETRY | FART_FF_MORE_FRAG, .network_id = 0x4D17,
        .dst = 0x1234, .src = 0xABCD, .duration = 0x0102,
    };
    const uint8_t pl[3] = { 0xDE, 0xAD, 0x42 };
    uint8_t buf[32];
    size_t n = fart_frame_build_data(buf, sizeof(buf), &h,
                                     fart_seqctl(0xABC, 5), FART_PT_IPV4,
                                     pl, sizeof(pl));
    /* The exact bytes on air (little-endian fields). */
    const uint8_t want[] = {
        0x00,       /* version 0, type 0 */
        0x03,       /* RETRY | MORE_FRAG */
        0x17, 0x4D, /* network_id */
        0x34, 0x12, /* dst */
        0xCD, 0xAB, /* src */
        0x02, 0x01, /* duration */
        0xC5, 0xAB, /* seq 0xABC, frag 5 */
        0x04,       /* payload type */
        0xDE, 0xAD, 0x42,
    };
    CHECK_EQ(n, sizeof(want));
    CHECK(memcmp(buf, want, sizeof(want)) == 0);

    struct fart_frame_hdr g;
    CHECK_EQ(fart_frame_parse(buf, n, &g), 0);
    CHECK_EQ(g.type, FART_FT_DATA);
    CHECK_EQ(g.flags, 3);
    CHECK_EQ(g.network_id, 0x4D17);
    CHECK_EQ(g.dst, 0x1234);
    CHECK_EQ(g.src, 0xABCD);
    CHECK_EQ(g.duration, 0x0102);
    CHECK_EQ(fart_seqctl_seq(fart_get16(buf + 10)), 0xABC);
    CHECK_EQ(fart_seqctl_frag(fart_get16(buf + 10)), 5);

    CHECK_EQ(fart_frame_build_data(buf, 15, &h, 0, 0, pl, 3), 0); /* no room */
}

static void test_control_frames(void)
{
    struct fart_frame_hdr h = {
        .type = FART_FT_ACK, .network_id = 1, .dst = 2, .src = 3,
    };
    uint8_t buf[32];
    struct fart_frame_hdr g;

    CHECK_EQ(fart_frame_build_ack(buf, sizeof(buf), &h, 0x1230, -7),
             FART_ACK_LEN);
    CHECK_EQ(buf[0], 0x01);
    CHECK_EQ(fart_get16(buf + 10), 0x1230);
    CHECK_EQ((int8_t)buf[12], -7);
    CHECK_EQ(fart_frame_parse(buf, FART_ACK_LEN, &g), 0);
    CHECK_EQ(fart_frame_parse(buf, FART_ACK_LEN - 1, &g), -1);

    h.type = FART_FT_RTS;
    CHECK_EQ(fart_frame_build_rts(buf, sizeof(buf), &h), FART_RTS_LEN);
    CHECK_EQ(buf[0], 0x02);
    h.type = FART_FT_CTS;
    CHECK_EQ(fart_frame_build_cts(buf, sizeof(buf), &h, 10), FART_CTS_LEN);
    CHECK_EQ(buf[0], 0x03);
    CHECK_EQ(buf[10], 10);
    CHECK_EQ(fart_frame_parse(buf, FART_CTS_LEN, &g), 0);
    CHECK_EQ(fart_frame_parse(buf, FART_CTS_LEN - 1, &g), -1);
}

static void test_parse_errors(void)
{
    uint8_t buf[16] = { 0 };
    struct fart_frame_hdr g;

    CHECK_EQ(fart_frame_parse(buf, 9, &g), -1);
    CHECK_EQ(fart_frame_parse(NULL, 20, &g), -1);
    buf[0] = 1u << 5; /* version 1 */
    CHECK_EQ(fart_frame_parse(buf, 16, &g), -2);
    /* A reserved type needs only the common header. */
    buf[0] = FART_FT_GRANT;
    CHECK_EQ(fart_frame_parse(buf, 10, &g), 0);
    CHECK_EQ(g.type, FART_FT_GRANT);
    /* Reserved flag bits pass through and do not break the parser. */
    buf[0] = FART_FT_RTS;
    buf[1] = 0xC0;
    CHECK_EQ(fart_frame_parse(buf, 10, &g), 0);
    /* with the callsign flag the frame is 11 bytes longer */
    buf[1] = FART_FF_CALLSIGN;
    CHECK_EQ(fart_frame_parse(buf, 20, &g), -1);
    CHECK_EQ(fart_frame_parse(buf, 21, &g), 0);
}

static void test_hello_tlv(void)
{
    struct fart_frame_hdr h = {
        .type = FART_FT_HELLO, .network_id = 7, .dst = FART_ADDR_BROADCAST,
        .src = 9,
    };
    uint8_t buf[64];
    const uint8_t ip[5] = { 10, 73, 0, 2, 24 };
    const uint8_t *v;
    size_t vl;

    size_t n = fart_frame_build_hello(buf, sizeof(buf), &h, 0xA1B2C3D4u);
    CHECK_EQ(n, FART_HELLO_HDR_LEN);
    CHECK_EQ(fart_get32(buf + 10), 0xA1B2C3D4u);
    CHECK_EQ(buf[10], 0xD4);
    CHECK_EQ(fart_tlv_put(buf, sizeof(buf), &n, FART_TLV_CALLSIGN,
                          (const uint8_t *)"TEST", 4), 0);
    CHECK_EQ(fart_tlv_put(buf, sizeof(buf), &n, FART_TLV_IPV4, ip, 5), 0);
    CHECK_EQ(n, FART_HELLO_HDR_LEN + 6 + 7);

    const uint8_t *tlv = buf + FART_HELLO_HDR_LEN;
    size_t tl = n - FART_HELLO_HDR_LEN;
    CHECK_EQ(fart_mac_tlv_find(tlv, tl, FART_TLV_IPV4, &v, &vl), 0);
    CHECK_EQ(vl, 5);
    CHECK(memcmp(v, ip, 5) == 0);
    CHECK_EQ(fart_mac_tlv_find(tlv, tl, FART_TLV_CALLSIGN, &v, &vl), 0);
    CHECK_EQ(vl, 4);
    CHECK(memcmp(v, "TEST", 4) == 0);
    CHECK_EQ(fart_mac_tlv_find(tlv, tl, FART_TLV_CAPS, &v, &vl), -1);
    /* truncated TLV area */
    CHECK_EQ(fart_mac_tlv_find(tlv, tl - 1, FART_TLV_IPV4, &v, &vl), -1);
    /* no room: buffer and length stay as they were */
    size_t n2 = n;
    CHECK_EQ(fart_tlv_put(buf, n + 3, &n2, 0x55, ip, 5), -1);
    CHECK_EQ(n2, n);
}

static void test_dns_tlvs(void)
{
    struct fart_frame_hdr h = {
        .type = FART_FT_ACCEPT, .network_id = 7, .dst = 3, .src = 9,
    };
    uint8_t buf[96];
    const uint8_t dns[8] = { 44, 1, 1, 1, 10, 73, 0, 1 };
    const uint8_t dns6[16] = { 0xfd, 0x00, 0x00, 0x73, [15] = 0x53 };
    const uint8_t lease[4] = { 0x58, 0x02, 0, 0 };
    const uint8_t *v;
    size_t vl;

    /* the numbers on air */
    CHECK_EQ(FART_TLV_DNS, 0x15);
    CHECK_EQ(FART_TLV_DNS6, 0x16);
    CHECK_EQ(FART_CAP_CLIENT, 0x00020000u);
    CHECK_EQ(FART_AP_F_UPLINK, 0x02);
    size_t n = fart_frame_build_hello(buf, sizeof(buf), &h, 1);
    CHECK_EQ(fart_tlv_put(buf, sizeof(buf), &n, FART_TLV_DNS, dns, 8), 0);
    CHECK_EQ(fart_tlv_put(buf, sizeof(buf), &n, FART_TLV_DNS6, dns6, 16), 0);
    CHECK_EQ(fart_tlv_put(buf, sizeof(buf), &n, FART_TLV_LEASE, lease, 4), 0);
    CHECK_EQ(n, FART_MGMT_HDR_LEN + 10 + 18 + 6);
    CHECK_EQ(buf[FART_MGMT_HDR_LEN], 0x15);
    CHECK_EQ(buf[FART_MGMT_HDR_LEN + 1], 8);
    CHECK_EQ(buf[FART_MGMT_HDR_LEN + 10], 0x16);
    /* a receiver that looks for another TLV walks over them */
    const uint8_t *tlv = buf + FART_MGMT_HDR_LEN;
    size_t tl = n - FART_MGMT_HDR_LEN;
    CHECK_EQ(fart_mac_tlv_find(tlv, tl, FART_TLV_LEASE, &v, &vl), 0);
    CHECK_EQ(fart_get32(v), 600);
    CHECK_EQ(fart_mac_tlv_find(tlv, tl, FART_TLV_DNS6, &v, &vl), 0);
    CHECK_EQ(vl, 16);
    CHECK(memcmp(v, dns6, 16) == 0);
}

static void test_duration_snr(void)
{
    CHECK_EQ(fart_dur_encode_us(0), 0);
    CHECK_EQ(fart_dur_encode_us(1), 1);      /* rounds up */
    CHECK_EQ(fart_dur_encode_us(100), 1);
    CHECK_EQ(fart_dur_encode_us(101), 2);
    CHECK_EQ(fart_dur_encode_us(6553500), 0xFFFF);
    CHECK_EQ(fart_dur_encode_us(99999999), 0xFFFF); /* saturates */
    CHECK_EQ(fart_dur_decode_us(25), 2500);

    CHECK_EQ(fart_snr_encode(12.5f), 25);
    CHECK_EQ(fart_snr_encode(-3.0f), -6);
    CHECK_EQ(fart_snr_encode(500.0f), 127);
    CHECK_EQ(fart_snr_encode(NAN), FART_SNR_UNKNOWN);
    CHECK(fart_snr_decode(25) == 12.5f);
    CHECK(isnan(fart_snr_decode(FART_SNR_UNKNOWN)));
}

static void test_callsign_field(void)
{
    static const char *const ok[] = {
        "A", "TEST1", "N1/N0CALL/P", "AB1CDE-15", "ABCDEFGHIJ012345",
        "////////////////", "................", "N0CALL.TEST/9-Z",
    };
    uint8_t f[FART_CALLSIGN_FIELD_LEN];
    char out[FART_CALLSIGN_CHARS + 1];

    for (size_t i = 0; i < sizeof(ok) / sizeof(ok[0]); i++) {
        CHECK_EQ(fart_callsign_pack(ok[i], f), 0);
        fart_callsign_unpack(f, out);
        CHECK(strcmp(out, ok[i]) == 0);
    }
    /* callsigns with a suffix; lower case goes out as upper case */
    static const char *const pairs[][2] = {
        { "N0CALL", "N0CALL" }, { "N0ABC/p", "N0ABC/P" },
        { "N1CALL-4", "N1CALL-4" },
    };
    for (size_t i = 0; i < 3; i++) {
        CHECK_EQ(fart_callsign_pack(pairs[i][0], f), 0);
        fart_callsign_unpack(f, out);
        CHECK(strcmp(out, pairs[i][1]) == 0);
    }
    /* Whatever the 11 bytes are, the callsign that comes out has only
     * the characters of the alphabet and no blank: it goes into the log
     * and the answers of the control socket as one word. */
    uint32_t x = 12345;
    for (unsigned k = 0; k < 20000; k++) {
        for (size_t i = 0; i < sizeof(f); i++) {
            x = x * 1664525u + 1013904223u;
            f[i] = (uint8_t)(x >> 24);
        }
        if (k % 3 == 0)
            memset(f + k % 11, 0, 11 - k % 11); /* short callsigns too */
        fart_callsign_unpack(f, out);
        CHECK(strlen(out) <= FART_CALLSIGN_CHARS);
        CHECK(strspn(out, "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-/.") ==
              strlen(out));
    }
    /* lower case is sent as upper case */
    CHECK_EQ(fart_callsign_pack("test1", f), 0);
    fart_callsign_unpack(f, out);
    CHECK(strcmp(out, "TEST1") == 0);
    /* known bytes: "A" = 1, "BA" = 2 + 1 * 40 = 42 */
    CHECK_EQ(fart_callsign_pack("A", f), 0);
    CHECK(f[0] == 1 && f[1] == 0 && f[10] == 0);
    CHECK_EQ(fart_callsign_pack("BA", f), 0);
    CHECK(f[0] == 42 && f[1] == 0);
    /* 16 x '.' is the largest value, 40^16 - 1, and fits in 88 bits */
    CHECK_EQ(fart_callsign_pack("................", f), 0);
    CHECK(f[10] != 0 && f[10] < 0x40);
    /* errors */
    CHECK_EQ(fart_callsign_pack("", f), -1);
    CHECK_EQ(fart_callsign_pack(NULL, f), -1);
    CHECK_EQ(fart_callsign_pack("ABCDEFGHIJ0123456", f), -1); /* 17 */
    CHECK_EQ(fart_callsign_pack("AB CD", f), -1);
    CHECK_EQ(fart_callsign_pack("AB_CD", f), -1);
    /* all-zero field is an empty callsign */
    memset(f, 0, sizeof(f));
    fart_callsign_unpack(f, out);
    CHECK_EQ(out[0], 0);
}

int main(void)
{
    RUN(test_callsign_field);
    RUN(test_data_layout);
    RUN(test_control_frames);
    RUN(test_parse_errors);
    RUN(test_hello_tlv);
    RUN(test_dns_tlvs);
    RUN(test_duration_snr);
    TEST_END();
}
