/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Link quality feedback of the MAC: the bit error rate byte of BLOCK_ACK
 * and of the ACK with FART_CAP_ACK_BER, the capability bits, the
 * neighbour table, the mask for the Chase combining of the PHY.
 * One MAC driven by hand: 100 kS/s, block 100 samples, airtime
 * 100 + 8 * len.
 */
#include <math.h>
#include <string.h>

#include "fart/mac.h"
#include "mac_frame.h"
#include "test_util.h"

#define RATE 100000u
#define B    100u
#define NET  0x4D17u
#define ME   1u
#define PEER 2u
#define AIR(len) (100u + 8u * (len))

struct rig {
    fart_mac_t *m;
    fart_sample_t now;
    bool on_air;
    fart_sample_t t1;
    uint8_t frame[2048];    /* the last frame sent */
    size_t len;
    int ntx, ndel;
};

static size_t cb_airtime(void *u, size_t len)
{
    (void)u;
    return AIR(len);
}

static int cb_transmit(void *u, const uint8_t *mpdu, size_t len)
{
    struct rig *r = u;

    if (r->on_air)
        return -1;
    r->on_air = true;
    r->t1 = r->now + AIR(len);
    memcpy(r->frame, mpdu, len);
    r->len = len;
    r->ntx++;
    return 0;
}

static void cb_deliver(void *u, fart_addr_t src, uint8_t pt,
                       const uint8_t *msdu, size_t len)
{
    struct rig *r = u;

    (void)src;
    (void)pt;
    (void)msdu;
    (void)len;
    r->ndel++;
}

static const struct fart_mac_ops ops = {
    .airtime = cb_airtime, .transmit = cb_transmit, .deliver = cb_deliver,
};

static void rig_init(struct rig *r, uint32_t flags)
{
    struct fart_mac_config c;

    memset(&c, 0, sizeof(c));
    c.addr = ME;
    c.network_id = NET;
    c.callsign = "TEST1";
    c.sample_rate = RATE;
    c.max_mpdu = 1600;
    c.seed = 7;
    c.block_samples = B;
    c.flags = flags;
    memset(r, 0, sizeof(*r));
    r->m = fart_mac_create(&c, &ops, r);
}

static void step(struct rig *r)
{
    r->now += B;
    if (r->on_air && r->t1 <= r->now) {
        r->on_air = false;
        fart_mac_tx_done(r->m, r->now);
    }
    fart_mac_tick(r->m, r->now, false, -100.0f);
}

/* Run until the MAC has sent one more frame and the frame has left. */
static bool run_tx(struct rig *r, int max_steps)
{
    int before = r->ntx;

    for (int i = 0; i < max_steps; i++) {
        step(r);
        if (r->ntx > before && !r->on_air)
            return true;
    }
    return false;
}

/* A frame of the peer arrives now, with a bit error rate estimate. */
static void rx(struct rig *r, const uint8_t *mpdu, size_t len, float ber)
{
    step(r);
    if (!isnan(ber))
        fart_mac_set_rx_ber(r->m, ber);
    fart_mac_rx(r->m, mpdu, len, r->now, -20.0f, 12.0f);
}

static void hdr(struct fart_frame_hdr *h, uint8_t type, uint8_t flags)
{
    memset(h, 0, sizeof(*h));
    h->version = FART_MAC_VERSION;
    h->type = type;
    h->flags = flags;
    h->network_id = NET;
    h->dst = ME;
    h->src = PEER;
}

/* HELLO of the peer with the capability bits `caps`. */
static void rx_hello(struct rig *r, uint32_t caps)
{
    uint8_t buf[64], v[6];
    struct fart_frame_hdr h;
    size_t len;

    hdr(&h, FART_FT_HELLO, 0);
    h.dst = FART_ADDR_BROADCAST;
    len = fart_frame_build_hello(buf, sizeof(buf), &h, 0x1234u);
    fart_tlv_put(buf, sizeof(buf), &len, FART_TLV_CALLSIGN,
                 (const uint8_t *)"PEER", 4);
    fart_put32(v, caps);
    fart_put16(v + 4, 1600);
    fart_tlv_put(buf, sizeof(buf), &len, FART_TLV_CAPS, v, 6);
    rx(r, buf, len, NAN);
}

static size_t data(uint8_t *buf, uint8_t flags, uint16_t seq)
{
    struct fart_frame_hdr h;
    uint8_t pl[40];

    memset(pl, 0x55, sizeof(pl));
    hdr(&h, FART_FT_DATA, flags);
    return fart_frame_build_data(buf, 256, &h, fart_seqctl(seq, 0),
                                 FART_PT_TEST, pl, sizeof(pl));
}

static bool neighbour(struct rig *r, struct fart_mac_neighbour *out)
{
    struct fart_mac_neighbour nb[8];
    size_t n = fart_mac_get_neighbours(r->m, nb, 8);

    for (size_t i = 0; i < n && i < 8; i++)
        if (nb[i].addr == PEER) {
            *out = nb[i];
            return true;
        }
    return false;
}

static void test_ber_byte(void)
{
    CHECK_EQ(fart_ber_encode(NAN), FART_BER_UNKNOWN);
    CHECK_EQ(fart_ber_encode(1.0f), 0);
    CHECK_EQ(fart_ber_encode(2.0f), 0);
    CHECK_EQ(fart_ber_encode(0.1f), 40);
    CHECK_EQ(fart_ber_encode(1e-2f), 80);
    CHECK_EQ(fart_ber_encode(1e-6f), 240);
    CHECK_EQ(fart_ber_encode(0.0f), 254);
    CHECK_EQ(fart_ber_encode(1e-9f), 254);
    CHECK(isnan(fart_ber_decode(FART_BER_UNKNOWN)));
    CHECK(fart_ber_decode(0) == 1.0f);
    for (unsigned v = 0; v < 255; v++)
        CHECK_EQ(fart_ber_encode(fart_ber_decode((uint8_t)v)), v);

    uint8_t buf[32];
    struct fart_frame_hdr h, p;
    hdr(&h, FART_FT_ACK, 0);
    CHECK_EQ(fart_frame_build_ack_ber(buf, 13, &h, 0x0120, 10, 80), 0);
    CHECK_EQ(fart_frame_build_ack_ber(buf, sizeof(buf), &h, 0x0120, 10, 80),
             FART_ACK_BER_LEN);
    CHECK_EQ(buf[12], 10);
    CHECK_EQ(buf[13], 80);
    /* a station that knows only the ACK of 13 bytes reads it too */
    CHECK_EQ(fart_frame_parse(buf, FART_ACK_BER_LEN, &p), 0);
    CHECK_EQ(fart_get16(buf + 10), 0x0120);

    uint8_t mask[16];
    CHECK_EQ(fart_mac_harq_mask(mask, 9), 0);
    CHECK_EQ(fart_mac_harq_mask(mask, sizeof(mask)), FART_HDR_LEN);
    for (unsigned i = 0; i < FART_HDR_LEN; i++)
        CHECK_EQ(mask[i], i == 1 ? (FART_FF_RETRY | FART_FF_BA_REQ)
                                 : i >= 8 ? 0xFF : 0);
}

/* BLOCK_ACK: the byte has the estimate of the frame that asked for it. */
static void test_block_ack(void)
{
    struct rig r;
    uint8_t buf[256];
    size_t len;

    rig_init(&r, FART_MAC_F_NO_HELLO);
    step(&r);
    step(&r);
    len = data(buf, FART_FF_AGG | FART_FF_BA_REQ, 0);
    rx(&r, buf, len, 1e-2f);
    CHECK(run_tx(&r, 50));
    CHECK_EQ(r.frame[0] & 0x1F, FART_FT_BLOCK_ACK);
    CHECK_EQ(r.len, FART_BA_LEN);
    CHECK_EQ(r.frame[13], 80);
    /* the next frame without an estimate: not known, not the old value */
    len = data(buf, FART_FF_AGG | FART_FF_BA_REQ, 1);
    rx(&r, buf, len, NAN);
    CHECK(run_tx(&r, 50));
    CHECK_EQ(r.frame[0] & 0x1F, FART_FT_BLOCK_ACK);
    CHECK_EQ(r.frame[13], FART_BER_UNKNOWN);
    CHECK_EQ(r.ndel, 2);
    fart_mac_destroy(r.m);
}

/* ACK: 14 bytes only with the flag and for a station with the bit. */
static void test_ack(void)
{
    static const struct {
        uint32_t flags, caps;
        size_t len;
    } v[] = {
        { 0, FART_CAP_ACK_BER, FART_ACK_LEN },
        { FART_MAC_F_ACK_BER, 0, FART_ACK_LEN },
        { FART_MAC_F_ACK_BER, FART_CAP_ACK_BER, FART_ACK_BER_LEN },
    };
    for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
        struct rig r;
        struct fart_mac_timing t;
        struct fart_mac_neighbour n;
        uint8_t buf[256];

        rig_init(&r, FART_MAC_F_NO_HELLO | v[i].flags);
        step(&r);
        step(&r);
        CHECK_EQ(fart_mac_get_timing(r.m, &t), 0);
        CHECK_EQ(t.ack_air, AIR(v[i].flags ? FART_ACK_BER_LEN : FART_ACK_LEN));
        rx_hello(&r, FART_CAP_FRAG | v[i].caps);
        size_t len = data(buf, 0, 5);
        rx(&r, buf, len, 3e-3f);
        CHECK(run_tx(&r, 50));
        CHECK_EQ(r.frame[0] & 0x1F, FART_FT_ACK);
        CHECK_EQ(r.len, v[i].len);
        CHECK_EQ(fart_get16(r.frame + 10), fart_seqctl(5, 0));
        if (r.len == FART_ACK_BER_LEN)
            CHECK_EQ(r.frame[13], fart_ber_encode(3e-3f));
        /* our estimate of the frames of the neighbour */
        CHECK(neighbour(&r, &n) && n.has_ber_rx && n.ber_rx == 3e-3f &&
              !n.has_ber_tx);
        fart_mac_destroy(r.m);
    }
    /* a station that was not heard before gets the ACK of 13 bytes */
    struct rig r;
    uint8_t buf[256];
    rig_init(&r, FART_MAC_F_NO_HELLO | FART_MAC_F_ACK_BER);
    step(&r);
    step(&r);
    size_t len = data(buf, 0, 9);
    rx(&r, buf, len, 3e-3f);
    CHECK(run_tx(&r, 50));
    CHECK_EQ(r.len, FART_ACK_LEN);
    fart_mac_destroy(r.m);
}

/* The sender reads the report in the ACK of 13 and of 14 bytes. */
static void test_report(void)
{
    for (int with = 0; with < 2; with++) {
        struct rig r;
        struct fart_mac_neighbour n;
        struct fart_mac_stats st;
        struct fart_frame_hdr h;
        uint8_t msdu[50], ack[32];

        rig_init(&r, FART_MAC_F_NO_HELLO | (with ? FART_MAC_F_ACK_BER : 0));
        step(&r);
        step(&r);
        rx_hello(&r, FART_CAP_FRAG | FART_CAP_ACK_BER);
        memset(msdu, 0xAA, sizeof(msdu));
        fart_sample_t t_send = r.now;
        CHECK_EQ(fart_mac_send(r.m, PEER, FART_PT_TEST, msdu, sizeof(msdu)), 0);
        CHECK(run_tx(&r, 400));
        CHECK_EQ(r.frame[0] & 0x1F, FART_FT_DATA);
        hdr(&h, FART_FT_ACK, 0);
        size_t len = with
            ? fart_frame_build_ack_ber(ack, sizeof(ack), &h,
                                       fart_get16(r.frame + 10), 20, 100)
            : fart_frame_build_ack(ack, sizeof(ack), &h,
                                   fart_get16(r.frame + 10), 20);
        rx(&r, ack, len, NAN);
        fart_mac_get_stats(r.m, &st);
        CHECK_EQ(st.msdu_delivered, 1);
        /* the MAC delay of the MSDU: from the send to its ACK */
        CHECK_EQ(st.msdu_delay_samples, (uint64_t)(r.now - t_send));
        CHECK(st.msdu_delay_samples > 0);
        CHECK_EQ(st.rx_ack_unexpected, 0);
        CHECK(neighbour(&r, &n));
        CHECK_EQ(n.has_ber_tx, with);
        if (with)
            CHECK(fabsf(n.ber_tx - fart_ber_decode(100)) < 1e-9f);
        CHECK(!n.has_ber_rx);
        fart_mac_destroy(r.m);
    }
}

/* The HELLO announces the two functions. */
static void test_caps(void)
{
    static const uint32_t flags[] = { 0, FART_MAC_F_HARQ, FART_MAC_F_ACK_BER,
                                      FART_MAC_F_HARQ | FART_MAC_F_ACK_BER };
    for (size_t i = 0; i < 4; i++) {
        struct rig r;
        const uint8_t *v;
        size_t vl;

        rig_init(&r, flags[i]);
        CHECK(run_tx(&r, 2000));
        CHECK_EQ(r.frame[0] & 0x1F, FART_FT_HELLO);
        CHECK_EQ(fart_mac_tlv_find(r.frame + FART_HELLO_HDR_LEN,
                                   r.len - FART_HELLO_HDR_LEN, FART_TLV_CAPS,
                                   &v, &vl), 0);
        uint32_t caps = fart_get32(v);
        CHECK_EQ(!!(caps & FART_CAP_HARQ), !!(flags[i] & FART_MAC_F_HARQ));
        CHECK_EQ(!!(caps & FART_CAP_ACK_BER),
                 !!(flags[i] & FART_MAC_F_ACK_BER));
        fart_mac_destroy(r.m);
    }
}

int main(void)
{
    RUN(test_ber_byte);
    RUN(test_block_ack);
    RUN(test_ack);
    RUN(test_report);
    RUN(test_caps);
    TEST_END();
}
