/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Responses on the data profile (FART_MAC_F_RESP_PROFILE): the ACK, the
 * BLOCK_ACK and the CTS go on the PHY profile of the frame they answer;
 * the CAPS bit; the timeouts and duration fields towards a neighbour
 * that answers on its own profile (older firmware).
 *
 * One MAC driven by hand: 100 kS/s, block 100 samples. Our own profile
 * is OWN. The profiles of our group have the airtime 100 + k * len with
 * k from kpb(); profile OTHER is of another group (airtime 0).
 */
#include <math.h>
#include <string.h>

#include "fart/mac.h"
#include "mac_frame.h"
#include "test_util.h"

#define RATE  100000u
#define B     100u
#define NET   0x4D17u
#define ME    1u
#define PEER  2u
#define OWN   10u   /* our profile                         */
#define SLOW  7u    /* a slower profile of our group       */
#define FAST  11u   /* a faster profile of our group       */
#define OTHER 1u    /* a profile of another group          */

static unsigned kpb(uint8_t p)
{
    switch (p) {
    case OWN:  return 8;
    case SLOW: return 20;
    case FAST: return 6;
    default:   return 0;
    }
}

static size_t air_p(uint8_t p, size_t len)
{
    unsigned k = kpb(p);
    return k ? 100u + k * len : 0;
}

struct rig {
    fart_mac_t *m;
    fart_sample_t now;
    bool on_air;
    fart_sample_t t0, t1;
    uint8_t frame[2048];    /* the last frame sent */
    size_t len;
    uint8_t prof;           /* its profile; 0 = transmit() (our own) */
    int ntx, ndel;
    bool refuse_profile;    /* transmit_profile() fails */
};

static size_t cb_airtime(void *u, size_t len)
{
    (void)u;
    return air_p(OWN, len);
}

static size_t cb_airtime_profile(void *u, uint8_t p, size_t len)
{
    (void)u;
    return air_p(p, len);
}

static int send_burst(struct rig *r, const uint8_t *mpdu, size_t len,
                      uint8_t p)
{
    if (r->on_air)
        return -1;
    r->on_air = true;
    r->t0 = r->now;
    r->t1 = r->now + air_p(p ? p : OWN, len);
    memcpy(r->frame, mpdu, len);
    r->len = len;
    r->prof = p;
    r->ntx++;
    return 0;
}

static int cb_transmit(void *u, const uint8_t *mpdu, size_t len)
{
    return send_burst(u, mpdu, len, 0);
}

static int cb_transmit_profile(void *u, const uint8_t *mpdu, size_t len,
                               uint8_t p)
{
    struct rig *r = u;

    if (r->refuse_profile || air_p(p, len) == 0)
        return -1;
    return send_burst(r, mpdu, len, p);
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
    .airtime_profile = cb_airtime_profile,
    .transmit_profile = cb_transmit_profile,
};

/* the ops of a station built before the option */
static const struct fart_mac_ops ops_old = {
    .airtime = cb_airtime, .transmit = cb_transmit, .deliver = cb_deliver,
};

static void rig_init_ops(struct rig *r, uint32_t flags,
                         const struct fart_mac_ops *o, uint8_t prof)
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
    c.phy_profile = prof;
    c.rts_threshold = 200;
    memset(r, 0, sizeof(*r));
    r->m = fart_mac_create(&c, o, r);
    CHECK(r->m != NULL);
}

static void rig_init(struct rig *r, uint32_t flags)
{
    rig_init_ops(r, flags, &ops, OWN);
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

/* A frame of the peer, sent on profile `p`, arrives now. */
static void rx(struct rig *r, const uint8_t *mpdu, size_t len, uint8_t p)
{
    step(r);
    if (p)
        fart_mac_set_rx_profile(r->m, p);
    fart_mac_rx(r->m, mpdu, len, r->now, -20.0f, 12.0f);
}

static void hdr(struct fart_frame_hdr *h, uint8_t type, uint8_t flags,
                uint16_t dur)
{
    memset(h, 0, sizeof(*h));
    h->version = FART_MAC_VERSION;
    h->type = type;
    h->flags = flags;
    h->network_id = NET;
    h->dst = ME;
    h->src = PEER;
    h->duration = dur;
}

/* HELLO of the peer with the capability bits `caps`, on profile `p`. */
static void rx_hello(struct rig *r, uint32_t caps, uint8_t p)
{
    uint8_t buf[64], v[6];
    struct fart_frame_hdr h;
    size_t len;

    hdr(&h, FART_FT_HELLO, 0, 0);
    h.dst = FART_ADDR_BROADCAST;
    len = fart_frame_build_hello(buf, sizeof(buf), &h, 0x1234u);
    fart_tlv_put(buf, sizeof(buf), &len, FART_TLV_CALLSIGN,
                 (const uint8_t *)"PEER", 4);
    fart_put32(v, caps);
    fart_put16(v + 4, 1600);
    fart_tlv_put(buf, sizeof(buf), &len, FART_TLV_CAPS, v, 6);
    rx(r, buf, len, p);
}

static size_t data(uint8_t *buf, uint8_t flags, uint16_t seq, uint16_t dur)
{
    struct fart_frame_hdr h;
    uint8_t pl[40];

    memset(pl, 0x55, sizeof(pl));
    hdr(&h, FART_FT_DATA, flags, dur);
    return fart_frame_build_data(buf, 256, &h, fart_seqctl(seq, 0),
                                 FART_PT_TEST, pl, sizeof(pl));
}

static uint16_t dur_of(uint64_t samples)
{
    return fart_dur_encode_us(fart_samples_to_us(samples, RATE));
}

static void stats(const struct rig *r, struct fart_mac_stats *s)
{
    fart_mac_get_stats(r->m, s);
}

/* The ACK is sent on the profile of the DATA frame, where it can be. */
static void test_ack_profile(void)
{
    static const struct {
        uint32_t flags;
        uint8_t  rx;     /* profile of the DATA frame */
        uint8_t  want;   /* profile of the ACK, 0 = our own */
    } v[] = {
        { FART_MAC_F_RESP_PROFILE, SLOW, SLOW },
        { FART_MAC_F_RESP_PROFILE, FAST, FAST },
        { FART_MAC_F_RESP_PROFILE, OWN, 0 },    /* our own: transmit() */
        { FART_MAC_F_RESP_PROFILE, 0, 0 },      /* not known */
        { FART_MAC_F_RESP_PROFILE, OTHER, 0 },  /* another group */
        { 0, SLOW, 0 },                         /* option off */
    };
    for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
        struct rig r;
        struct fart_mac_stats s;
        uint8_t buf[256];

        rig_init(&r, FART_MAC_F_NO_HELLO | v[i].flags);
        step(&r);
        step(&r);
        size_t len = data(buf, 0, 3, 0);
        rx(&r, buf, len, v[i].rx);
        CHECK(run_tx(&r, 50));
        CHECK_EQ(r.frame[0] & 0x1F, FART_FT_ACK);
        CHECK_EQ(r.prof, v[i].want);
        stats(&r, &s);
        CHECK_EQ(s.tx_resp_profile, v[i].want ? 1 : 0);
        CHECK_EQ(s.resp_profile_fail, 0);
        CHECK_EQ(r.ndel, 1);
        fart_mac_destroy(r.m);
    }
}

/* A fragment: the ACK reserves the rest of the exchange, less its own
 * airtime on the profile it goes on. */
static void test_ack_duration(void)
{
    for (int on = 0; on < 2; on++) {
        struct rig r;
        struct fart_mac_timing t;
        struct fart_frame_hdr h;
        uint8_t buf[256];
        const uint64_t d = 5000;    /* samples, from the DATA frame */

        rig_init(&r, FART_MAC_F_NO_HELLO |
                         (on ? FART_MAC_F_RESP_PROFILE : 0));
        step(&r);
        step(&r);
        CHECK_EQ(fart_mac_get_timing(r.m, &t), 0);
        size_t len = data(buf, FART_FF_MORE_FRAG, 4, dur_of(d));
        rx(&r, buf, len, SLOW);
        CHECK(run_tx(&r, 50));
        CHECK_EQ(fart_frame_parse(r.frame, r.len, &h), 0);
        CHECK_EQ(h.type, FART_FT_ACK);
        uint64_t got = fart_us_to_samples(fart_dur_decode_us(dur_of(d)), RATE);
        uint64_t used = t.resp_gap + (on ? air_p(SLOW, FART_ACK_LEN)
                                         : t.ack_air);
        CHECK_EQ(h.duration, dur_of(got - used));
        fart_mac_destroy(r.m);
    }
}

/* BLOCK_ACK to a BLOCK_ACK_REQ and to the last frame of an aggregate,
 * CTS to an RTS: on the profile of that frame. */
static void test_ba_cts_profile(void)
{
    struct rig r;
    struct fart_mac_stats s;
    struct fart_frame_hdr h;
    uint8_t buf[256];
    size_t len;

    rig_init(&r, FART_MAC_F_NO_HELLO | FART_MAC_F_RESP_PROFILE);
    step(&r);
    step(&r);
    hdr(&h, FART_FT_BLOCK_ACK_REQ, 0, dur_of(3000));
    len = fart_frame_build_bar(buf, sizeof(buf), &h, 0);
    rx(&r, buf, len, SLOW);
    CHECK(run_tx(&r, 50));
    CHECK_EQ(r.frame[0] & 0x1F, FART_FT_BLOCK_ACK);
    CHECK_EQ(r.prof, SLOW);

    len = data(buf, FART_FF_AGG | FART_FF_BA_REQ, 0, 0);
    rx(&r, buf, len, FAST);
    CHECK(run_tx(&r, 50));
    CHECK_EQ(r.frame[0] & 0x1F, FART_FT_BLOCK_ACK);
    CHECK_EQ(r.prof, FAST);

    hdr(&h, FART_FT_RTS, 0, dur_of(8000));
    len = fart_frame_build_rts(buf, sizeof(buf), &h);
    rx(&r, buf, len, SLOW);
    CHECK(run_tx(&r, 50));
    CHECK_EQ(r.frame[0] & 0x1F, FART_FT_CTS);
    CHECK_EQ(r.prof, SLOW);
    stats(&r, &s);
    CHECK_EQ(s.tx_resp_profile, 3);
    fart_mac_destroy(r.m);
}

/* The radio refuses the other profile, so the response is sent on the
 * profile of this station. */
static void test_fallback(void)
{
    struct rig r;
    struct fart_mac_stats s;
    uint8_t buf[256];

    rig_init(&r, FART_MAC_F_NO_HELLO | FART_MAC_F_RESP_PROFILE);
    r.refuse_profile = true;
    step(&r);
    step(&r);
    size_t len = data(buf, 0, 1, 0);
    rx(&r, buf, len, SLOW);
    CHECK(run_tx(&r, 50));
    CHECK_EQ(r.frame[0] & 0x1F, FART_FT_ACK);
    CHECK_EQ(r.prof, 0);
    stats(&r, &s);
    CHECK_EQ(s.resp_profile_fail, 1);
    CHECK_EQ(s.tx_resp_profile, 0);
    CHECK_EQ(s.tx_error, 0);
    fart_mac_destroy(r.m);
}

/* The HELLO announces the bit only with the option, the ops and the
 * profile; HELLO and the other management frames go on our profile. */
static void test_caps(void)
{
    static const struct {
        uint32_t flags;
        const struct fart_mac_ops *o;
        uint8_t prof;
        bool bit;
    } v[] = {
        { FART_MAC_F_RESP_PROFILE, &ops, OWN, true },
        { 0, &ops, OWN, false },
        { FART_MAC_F_RESP_PROFILE, &ops_old, OWN, false },
        { FART_MAC_F_RESP_PROFILE, &ops, 0, false },
    };
    for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
        struct rig r;
        const uint8_t *tv;
        size_t vl;

        rig_init_ops(&r, v[i].flags, v[i].o, v[i].prof);
        CHECK(run_tx(&r, 2000));
        CHECK_EQ(r.frame[0] & 0x1F, FART_FT_HELLO);
        CHECK_EQ(r.prof, 0);
        CHECK_EQ(fart_mac_tlv_find(r.frame + FART_HELLO_HDR_LEN,
                                   r.len - FART_HELLO_HDR_LEN, FART_TLV_CAPS,
                                   &tv, &vl), 0);
        CHECK_EQ(!!(fart_get32(tv) & FART_CAP_RESP_PROFILE), v[i].bit);
        fart_mac_destroy(r.m);
    }
}

/* The neighbour table keeps the profile of the last frame. */
static void test_neighbour_profile(void)
{
    struct rig r;
    struct fart_mac_neighbour nb[4];
    uint8_t buf[256];

    rig_init(&r, FART_MAC_F_NO_HELLO | FART_MAC_F_RESP_PROFILE);
    step(&r);
    step(&r);
    rx_hello(&r, FART_CAP_FRAG, SLOW);
    CHECK_EQ(fart_mac_get_neighbours(r.m, nb, 4), 1);
    CHECK_EQ(nb[0].phy_id, SLOW);
    size_t len = data(buf, 0, 1, 0);
    rx(&r, buf, len, FAST);
    CHECK(run_tx(&r, 50));
    CHECK_EQ(fart_mac_get_neighbours(r.m, nb, 4), 1);
    CHECK_EQ(nb[0].phy_id, FAST);
    /* a frame without a profile keeps the last one */
    len = data(buf, 0, 2, 0);
    rx(&r, buf, len, 0);
    CHECK(run_tx(&r, 50));
    CHECK_EQ(fart_mac_get_neighbours(r.m, nb, 4), 1);
    CHECK_EQ(nb[0].phy_id, FAST);
    fart_mac_destroy(r.m);
}

/*
 * Our DATA frame to the peer: the time from the end of the burst to the
 * ACK timeout, and the duration field. The peer was heard on SLOW.
 *   - with the bit, it answers on our profile: our timing;
 *   - without the bit (older firmware), it answers on SLOW: the timing
 *     of the longer ACK;
 *   - the option off: our timing, as before.
 */
static void test_timeout(void)
{
    static const struct {
        uint32_t flags, caps;
        uint8_t heard;
        bool slow;      /* the timing of an ACK on SLOW */
    } v[] = {
        { FART_MAC_F_RESP_PROFILE, FART_CAP_RESP_PROFILE, SLOW, false },
        { FART_MAC_F_RESP_PROFILE, 0, SLOW, true },
        { FART_MAC_F_RESP_PROFILE, 0, FAST, false }, /* faster: ours */
        { FART_MAC_F_RESP_PROFILE, 0, OTHER, false },
        { 0, 0, SLOW, false },
    };
    for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
        struct rig r;
        struct fart_mac_timing t, w;
        struct fart_mac_stats s;
        struct fart_mac_config c;
        struct fart_frame_hdr h;
        uint8_t msdu[50];

        rig_init(&r, FART_MAC_F_NO_HELLO | v[i].flags);
        step(&r);
        step(&r);
        CHECK_EQ(fart_mac_get_timing(r.m, &t), 0);
        rx_hello(&r, FART_CAP_FRAG | v[i].caps, v[i].heard);
        memset(msdu, 0xAA, sizeof(msdu));
        CHECK_EQ(fart_mac_send(r.m, PEER, FART_PT_TEST, msdu, sizeof(msdu)),
                 0);
        CHECK(run_tx(&r, 400));
        CHECK_EQ(r.frame[0] & 0x1F, FART_FT_DATA);
        fart_sample_t end = r.t1;

        /* the expected timing */
        memset(&c, 0, sizeof(c));
        c.sample_rate = RATE;
        if (v[i].slow) {
            fart_mac_derive_timing(&c, B, air_p(SLOW, FART_ACK_LEN),
                                   air_p(SLOW, FART_CTS_LEN), &w);
            fart_mac_timing_block_ack(&w, air_p(SLOW, FART_BA_LEN));
            CHECK(w.ack_timeout > t.ack_timeout);
        } else {
            w = t;
        }
        CHECK_EQ(fart_frame_parse(r.frame, r.len, &h), 0);
        CHECK_EQ(h.duration, dur_of(w.resp_gap + w.ack_air));

        /* no ACK: the timeout */
        fart_sample_t at = 0;
        for (int k = 0; k < 400 && !at; k++) {
            step(&r);
            stats(&r, &s);
            if (s.ack_timeout)
                at = r.now;
        }
        fart_sample_t due = end + w.ack_timeout;
        CHECK_EQ(at, (due + B - 1) / B * B);
        fart_mac_destroy(r.m);
    }
}

/* The ACK of an older peer on its own (slower) profile arrives after
 * our ACK timeout would have ended, but before the longer one. */
static void test_old_peer_late_ack(void)
{
    for (int on = 0; on < 2; on++) {
        struct rig r;
        struct fart_mac_timing t;
        struct fart_mac_stats s;
        struct fart_frame_hdr h;
        uint8_t msdu[50], ack[32];

        rig_init(&r, FART_MAC_F_NO_HELLO |
                         (on ? FART_MAC_F_RESP_PROFILE : 0));
        step(&r);
        step(&r);
        CHECK_EQ(fart_mac_get_timing(r.m, &t), 0);
        rx_hello(&r, FART_CAP_FRAG, SLOW);
        memset(msdu, 0xAA, sizeof(msdu));
        CHECK_EQ(fart_mac_send(r.m, PEER, FART_PT_TEST, msdu, sizeof(msdu)),
                 0);
        CHECK(run_tx(&r, 400));
        /* the latest end of an ACK on SLOW that the formula allows, at
         * a tick: just after our own timeout */
        fart_sample_t end = r.t1;
        fart_sample_t ours = (end + t.ack_timeout + B - 1) / B * B;
        while (r.now + B < ours)
            step(&r);
        stats(&r, &s);
        CHECK_EQ(s.ack_timeout, 0);
        step(&r); /* the tick of our own timeout */
        hdr(&h, FART_FT_ACK, 0, 0);
        size_t len = fart_frame_build_ack(ack, sizeof(ack), &h,
                                          fart_get16(r.frame + 10), 20);
        fart_mac_set_rx_profile(r.m, SLOW);
        fart_mac_rx(r.m, ack, len, r.now, -20.0f, 12.0f);
        stats(&r, &s);
        /* off: the timeout came first, the ACK is unexpected; on: the
         * ACK counts */
        CHECK_EQ(s.ack_timeout, on ? 0 : 1);
        CHECK_EQ(s.msdu_delivered, on ? 1 : 0);
        fart_mac_destroy(r.m);
    }
}

/* fart_mac_set_phy() takes the new own profile: a response on that
 * profile now goes through transmit(). */
static void test_set_phy(void)
{
    struct rig r;
    struct fart_mac_phy p;
    uint8_t buf[256];

    rig_init(&r, FART_MAC_F_NO_HELLO | FART_MAC_F_RESP_PROFILE);
    step(&r);
    step(&r);
    memset(&p, 0, sizeof(p));
    p.max_mpdu = 1600;
    p.phy_profile = SLOW;
    CHECK_EQ(fart_mac_set_phy(r.m, &p), 0);
    size_t len = data(buf, 0, 1, 0);
    rx(&r, buf, len, SLOW);
    CHECK(run_tx(&r, 50));
    CHECK_EQ(r.frame[0] & 0x1F, FART_FT_ACK);
    CHECK_EQ(r.prof, 0);
    fart_mac_destroy(r.m);
}

int main(void)
{
    RUN(test_ack_profile);
    RUN(test_ack_duration);
    RUN(test_ba_cts_profile);
    RUN(test_fallback);
    RUN(test_caps);
    RUN(test_neighbour_profile);
    RUN(test_timeout);
    RUN(test_old_peer_late_ack);
    RUN(test_set_phy);
    TEST_END();
}
