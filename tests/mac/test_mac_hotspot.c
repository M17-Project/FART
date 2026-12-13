/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Hotspot mode and signed control frames: several MAC instances on one
 * perfect channel (hotspot_rig.h), real Ed25519 signatures.
 *
 *   station 0  TESTH  hotspot, address 1, IPv4 10.73.0.1/24
 *   station 1  TESTA  client, address 2, key known to the hotspot
 *   station 2  TESTB  client, address 3
 *   station 3  TESTX  address 4, key not known to anybody
 */
#include <string.h>

#include "hotspot_rig.h"
#include "test_util.h"

static const char *const CS[] = { "TESTH", "TESTA", "TESTB" };

#define EV(s, e) ((s)->ev[FART_MAC_EV_##e])

static struct fart_mac_config hs_cfg(uint8_t auth)
{
    struct fart_mac_config c = rig_cfg(FART_MAC_ROLE_HOTSPOT, 1, "TESTH", auth,
                                       auth != FART_MAC_AUTH_OFF);
    static const uint8_t ip[4] = { 10, 73, 0, 1 };
    static const uint8_t first[4] = { 10, 73, 0, 10 };
    static const uint8_t v6[16] = { 0xfd, 0x00, 0x00, 0x73 };

    c.net_name = "TEST-NET";
    memcpy(c.ipv4, ip, 4);
    c.ipv4_prefix = 24;
    memcpy(c.pool.ipv4_first, first, 4);
    c.pool.ipv4_count = 20;
    c.pool.ipv4_prefix = 24;
    memcpy(c.pool.gateway, ip, 4);
    memcpy(c.pool.ipv6_prefix, v6, 16);
    c.pool.ipv6_prefix_len = 48;
    c.pool.ipv6_client_len = 64;
    c.pool.ipn_first = 7300;
    c.pool.ipn_count = 20;
    c.pool.dtn_domain = "fart.test";
    return c;
}

static struct fart_mac_config cl_cfg(fart_addr_t addr, const char *cs,
                                     uint8_t auth)
{
    struct fart_mac_config c = rig_cfg(FART_MAC_ROLE_CLIENT, addr, cs, auth,
                                       auth != FART_MAC_AUTH_OFF);
    c.join_request = FART_REQ_IPV4 | FART_REQ_IPV6 | FART_REQ_DTN_IPN |
                     FART_REQ_DTN_EID;
    return c;
}

/* A closed network: hotspot + client A, both with the database. */
static void closed_net(struct net *n, struct fart_keydb *db, struct sta **h,
                       struct sta **a)
{
    struct fart_mac_config hc = hs_cfg(FART_MAC_AUTH_REQUIRE);
    struct fart_mac_config ac = cl_cfg(2, "TESTA", FART_MAC_AUTH_REQUIRE);

    memset(n, 0, sizeof(*n));
    rig_db(db, CS, 3);
    *h = net_add(n, &hc, db);
    *a = net_add(n, &ac, db);
}

/* A DATA frame of `src` for `dst`, straight into the receiver `to`: the
 * MAC of a station that is not a partner does not send it. */
static void inject_data(struct net *n, struct sta *to, fart_addr_t src,
                        fart_addr_t dst)
{
    struct fart_frame_hdr h = { .version = FART_MAC_VERSION,
        .type = FART_FT_DATA, .network_id = NET, .dst = dst, .src = src };
    uint8_t f[64], msdu[20] = { 0 };
    size_t len = fart_frame_build_data(f, sizeof(f), &h, fart_seqctl(1, 0),
                                       FART_PT_TEST, msdu, sizeof(msdu));

    fart_mac_rx(to->m, f, len, n->now, -40.0f, 20.0f);
}

/* ------------------------------------------------------------ codec */

static void test_auth_tlv_codec(void)
{
    struct fart_frame_hdr h = { .version = FART_MAC_VERSION,
        .type = FART_FT_HELLO, .network_id = NET, .dst = FART_ADDR_BROADCAST,
        .src = 7 };
    static const uint8_t id[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    uint8_t buf[256], msg[300], cs[FART_CALLSIGN_FIELD_LEN];
    struct fart_auth_tlv a;
    size_t len, sig, n;

    len = fart_frame_build_hello(buf, sizeof(buf), &h, 0xAABBCCDD);
    CHECK_EQ(len, FART_MGMT_HDR_LEN);
    CHECK_EQ(fart_auth_tlv_parse(buf, len, &a), 1); /* no TLV at all */
    fart_tlv_put(buf, sizeof(buf), &len, FART_TLV_CALLSIGN,
                 (const uint8_t *)"TESTA", 5);
    CHECK_EQ(fart_auth_tlv_parse(buf, len, &a), 1); /* not signed */
    sig = fart_auth_tlv_put(buf, sizeof(buf), &len, id,
                            0x1122334455667788ull);
    CHECK_EQ(len, FART_MGMT_HDR_LEN + 7 + FART_AUTH_TLV_LEN);
    CHECK_EQ(FART_AUTH_TLV_LEN, 83);
    CHECK_EQ(sig, len - 64);
    CHECK_EQ(fart_auth_tlv_parse(buf, len, &a), 0);
    CHECK_EQ(a.alg, FART_AUTH_ALG_ED25519);
    CHECK(memcmp(a.key_id, id, 8) == 0);
    CHECK(a.counter == 0x1122334455667788ull);
    CHECK_EQ(a.sig_off, sig);
    /* bytes on air: type 9, length 81, alg 1, key id, counter LE */
    CHECK_EQ(buf[21], FART_TLV_AUTH);
    CHECK_EQ(buf[22], 81);
    CHECK_EQ(buf[23], 1);
    CHECK_EQ(buf[32], 0x88);
    CHECK_EQ(buf[39], 0x11);

    /* signed bytes: tag + MPDU without the signature */
    memset(buf + sig, 0xEE, 64);
    n = fart_auth_signed_bytes(msg, buf, len, sig);
    CHECK_EQ(n, FART_AUTH_TAG_LEN + len - 64);
    CHECK(memcmp(msg, "FART-AUTH-1\0", 12) == 0);
    CHECK(memcmp(msg + 12, buf, sig) == 0);
    /* with the callsign field behind the signature */
    fart_callsign_pack("TESTA", cs);
    memcpy(buf + len, cs, sizeof(cs));
    n = fart_auth_signed_bytes(msg, buf, len + sizeof(cs), sig);
    CHECK_EQ(n, FART_AUTH_TAG_LEN + len - 64 + sizeof(cs));
    CHECK(memcmp(msg + 12 + sig, cs, sizeof(cs)) == 0);
    for (size_t i = 0; i < n; i++)
        CHECK(msg[i] != 0xEE);

    /* a TLV behind AUTH, a short AUTH and a cut TLV area are malformed */
    size_t l2 = len;
    fart_tlv_put(buf, sizeof(buf), &l2, FART_TLV_HELLO_INT,
                 (const uint8_t *)"\x14\x00", 2);
    CHECK_EQ(fart_auth_tlv_parse(buf, l2, &a), -1);
    CHECK_EQ(fart_auth_tlv_parse(buf, len - 1, &a), -1);
    buf[22] = 80;
    CHECK_EQ(fart_auth_tlv_parse(buf, len - 1, &a), -1);
    CHECK_EQ(fart_auth_tlv_put(buf, 40, &len, id, 1), 0); /* no room */

    /* the parser accepts the new frame types */
    for (int t = FART_FT_JOIN; t <= FART_FT_REJECT; t++) {
        struct fart_frame_hdr p;
        if (t != FART_FT_JOIN && t != FART_FT_ACCEPT && t != FART_FT_REJECT)
            continue;
        h.type = (uint8_t)t;
        fart_frame_put_hdr(buf, &h);
        CHECK_EQ(fart_frame_parse(buf, FART_MGMT_HDR_LEN, &p), 0);
        CHECK_EQ(fart_frame_parse(buf, FART_MGMT_HDR_LEN - 1, &p), -1);
        CHECK_EQ(p.type, t);
    }
    CHECK(strcmp(fart_mac_reject_name(FART_REJECT_UNKNOWN_KEY),
                 "unknown-key") == 0);
    CHECK(strcmp(fart_mac_reject_name(99), "unknown") == 0);
}

static void test_config_check(void)
{
    struct fart_mac_config c = hs_cfg(FART_MAC_AUTH_REQUIRE);
    const char *err = NULL;
    struct sta dummy;

    CHECK_EQ(fart_mac_config_check(&c, &err), 0);
    c.addr = FART_ADDR_NONE;
    CHECK_EQ(fart_mac_config_check(&c, &err), -1);
    CHECK(err && strstr(err, "fixed node address"));
    c = hs_cfg(FART_MAC_AUTH_REQUIRE);
    c.net_name = "a name that is much longer than 32 characters";
    CHECK_EQ(fart_mac_config_check(&c, &err), -1);
    /* text that goes on the air has no blank ("Text from the air" in
     * fart/mac.h) */
    c.net_name = "TEST NET";
    CHECK_EQ(fart_mac_config_check(&c, &err), -1);
    CHECK(err && strstr(err, "blank"));
    c = hs_cfg(FART_MAC_AUTH_REQUIRE);
    c.pool.dtn_domain = "fart test";
    CHECK_EQ(fart_mac_config_check(&c, &err), -1);
    c = cl_cfg(2, "TESTA", FART_MAC_AUTH_REQUIRE);
    c.net_want = "TEST-NET";
    CHECK_EQ(fart_mac_config_check(&c, &err), 0);
    c.net_want = "TEST\tNET";
    CHECK_EQ(fart_mac_config_check(&c, &err), -1);
    c = hs_cfg(FART_MAC_AUTH_REQUIRE);
    c.pool.ipv6_client_len = 48;
    CHECK_EQ(fart_mac_config_check(&c, &err), -1);
    c = hs_cfg(FART_MAC_AUTH_REQUIRE);
    c.pool.ipv4_prefix = 0;
    CHECK_EQ(fart_mac_config_check(&c, &err), -1);
    /* a hotspot gives only what a client takes (FART_MAC_POOL_*) */
    c.pool.ipv4_prefix = FART_MAC_POOL_IPV4_PREFIX_MIN - 1;
    CHECK_EQ(fart_mac_config_check(&c, &err), -1);
    CHECK(err && strstr(err, "16..32"));
    c.pool.ipv4_prefix = FART_MAC_POOL_IPV4_PREFIX_MIN;
    CHECK_EQ(fart_mac_config_check(&c, &err), 0);
    c.pool.ipv4_first[0] = 224;
    CHECK_EQ(fart_mac_config_check(&c, &err), -1);
    CHECK(err && strstr(err, "unicast"));
    c.pool.ipv4_first[0] = 126;     /* the last address is in 127.x */
    memset(c.pool.ipv4_first + 1, 255, 3);
    CHECK_EQ(fart_mac_config_check(&c, &err), -1);
    /* the gateway in the subnet of the pool, as a client takes it */
    {
        static const uint8_t bad[][4] = {
            { 10, 73, 1, 1 }, { 10, 73, 0, 255 }, { 10, 73, 0, 0 },
            { 224, 0, 0, 1 },
        };

        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            c = hs_cfg(FART_MAC_AUTH_REQUIRE);
            memcpy(c.pool.gateway, bad[i], 4);
            CHECK_EQ(fart_mac_config_check(&c, &err), -1);
            CHECK(err && strstr(err, "gateway"));
        }
        c = hs_cfg(FART_MAC_AUTH_REQUIRE);
        memset(c.pool.gateway, 0, 4);       /* no gateway */
        CHECK_EQ(fart_mac_config_check(&c, &err), 0);
        c.pool.gateway[0] = 10;
        c.pool.gateway[1] = 73;
        c.pool.gateway[3] = 254;
        CHECK_EQ(fart_mac_config_check(&c, &err), 0);
    }
    c = hs_cfg(FART_MAC_AUTH_REQUIRE);
    c.pool.ipv6_prefix_len = FART_MAC_POOL_IPV6_LEN_MIN - 1;
    CHECK_EQ(fart_mac_config_check(&c, &err), -1);
    c.pool.ipv6_prefix_len = FART_MAC_POOL_IPV6_LEN_MIN;
    c.pool.ipv6_client_len = FART_MAC_POOL_IPV6_CLIENT_MIN - 1;
    CHECK_EQ(fart_mac_config_check(&c, &err), -1);
    c.pool.ipv6_client_len = FART_MAC_POOL_IPV6_CLIENT_MIN;
    CHECK_EQ(fart_mac_config_check(&c, &err), 0);
    c.pool.ipv6_prefix[0] = 0xff;
    CHECK_EQ(fart_mac_config_check(&c, &err), -1);
    c = hs_cfg(FART_MAC_AUTH_REQUIRE);
    c.callsign = NULL;
    CHECK_EQ(fart_mac_config_check(&c, &err), -1);
    c = hs_cfg(FART_MAC_AUTH_REQUIRE);
    c.max_mpdu = 100;
    CHECK_EQ(fart_mac_config_check(&c, &err), -1);
    c = hs_cfg(FART_MAC_AUTH_REQUIRE);
    c.role = 3;
    CHECK_EQ(fart_mac_config_check(&c, &err), -1);
    c = hs_cfg(FART_MAC_AUTH_REQUIRE);
    c.auth_mode = 3;
    CHECK_EQ(fart_mac_config_check(&c, &err), -1);
    c = cl_cfg(2, "TESTA", FART_MAC_AUTH_OFF);
    c.flags = FART_MAC_F_NO_HELLO;
    CHECK_EQ(fart_mac_config_check(&c, &err), -1);

    /* the policy and the signer need their hooks */
    struct fart_mac_ops o = rig_ops;
    memset(&dummy, 0, sizeof(dummy));
    c = cl_cfg(2, "TESTA", FART_MAC_AUTH_REQUIRE);
    o.sign = NULL;
    CHECK(fart_mac_create(&c, &o, &dummy) == NULL);
    o = rig_ops;
    o.verify = NULL;
    CHECK(fart_mac_create(&c, &o, &dummy) == NULL);
    /* the old defaults still make a peer without signatures */
    c = rig_cfg(FART_MAC_ROLE_PEER, 9, "TESTP", FART_MAC_AUTH_OFF, false);
    o.sign = NULL;
    fart_mac_t *m = fart_mac_create(&c, &o, &dummy);
    CHECK(m != NULL);
    if (m) {
        struct fart_mac_assoc a;
        fart_mac_get_assoc(m, &a);
        CHECK_EQ(a.state, FART_ASSOC_OFF);
        CHECK_EQ(fart_mac_get_clients(m, NULL, 0), 0);
        fart_mac_destroy(m);
    }
}

/* ------------------------------------------------- peers, signed HELLO */

static void test_signed_hello_require(void)
{
    struct fart_mac_config c0 = rig_cfg(FART_MAC_ROLE_PEER, 1, "TESTH",
                                        FART_MAC_AUTH_REQUIRE, true);
    struct fart_mac_config c1 = rig_cfg(FART_MAC_ROLE_PEER, 2, "TESTA",
                                        FART_MAC_AUTH_REQUIRE, true);
    struct fart_mac_config c2 = rig_cfg(FART_MAC_ROLE_PEER, 3, "TESTB",
                                        FART_MAC_AUTH_OFF, false);
    struct fart_mac_neighbour nb[4];
    struct fart_keydb db;
    struct net n;
    uint8_t msdu[40] = { 1, 2, 3 };

    memset(&n, 0, sizeof(n));
    rig_db(&db, CS, 3);
    struct sta *p0 = net_add(&n, &c0, &db);
    struct sta *p1 = net_add(&n, &c1, &db);
    struct sta *p2 = net_add(&n, &c2, NULL); /* sends no signature */
    net_run(&n, 6000);

    /* 0 and 1 know each other, verified; 2 is not let in */
    CHECK_EQ(fart_mac_get_neighbours(p0->m, nb, 4), 1);
    CHECK_EQ(nb[0].addr, 2);
    CHECK_EQ(nb[0].auth, FART_AUTH_VERIFIED);
    CHECK(strcmp(nb[0].callsign, "TESTA") == 0);
    CHECK(memcmp(nb[0].key_id, p1->kp.pub, 8) == 0);
    CHECK_EQ(nb[0].role, FART_MAC_ROLE_PEER);
    CHECK_EQ(fart_mac_get_neighbours(p1->m, nb, 4), 1);
    CHECK(sta_stats(p0).auth_ok >= 2);
    CHECK(sta_stats(p0).auth_drop >= 2);
    CHECK(EV(p0, AUTH_FAIL) >= 2);
    CHECK_EQ(p0->ev_addr[FART_MAC_EV_AUTH_FAIL], 3);
    /* a station without policy takes the signed HELLO as a plain one */
    CHECK_EQ(fart_mac_get_neighbours(p2->m, nb, 4), 2);
    CHECK_EQ(nb[0].auth, FART_AUTH_UNSIGNED);
    CHECK_EQ(sta_stats(p2).auth_ok, 0);

    /* the signed HELLO: header 14, CALLSIGN 7, ADDR 3, CAPS 8, HELLO_INT 4,
     * AUTH */
    CHECK_EQ(p0->last_len[FART_FT_HELLO], 14 + 7 + 3 + 8 + 4 + 83);
    CHECK_EQ(p2->last_len[FART_FT_HELLO], 14 + 7 + 3 + 8 + 4);

    /* closed network: DATA of the verified peer arrives, DATA of the
     * station without signature is dropped and gets no ACK */
    CHECK_EQ(fart_mac_send(p1->m, 1, FART_PT_TEST, msdu, sizeof(msdu)), 0);
    net_run(&n, 500);
    CHECK_EQ(p0->ndel, 1);
    CHECK_EQ(p0->del_src, 2);
    CHECK_EQ(fart_mac_send(p2->m, 1, FART_PT_TEST, msdu, sizeof(msdu)), 0);
    net_run(&n, 3000);
    CHECK_EQ(p0->ndel, 1);
    CHECK(sta_stats(p0).rx_not_partner >= 1);
    CHECK_EQ(sta_stats(p2).tx_ack, 0);
    CHECK_EQ(sta_stats(p2).tx_fail, 1);
    net_free(&n);
    fart_keydb_free(&db);
}

static void test_verify_if_known(void)
{
    /* station 0 verifies if known and knows TESTH and TESTA */
    static const char *const known[] = { "TESTH", "TESTA" };
    struct fart_mac_config c0 = rig_cfg(FART_MAC_ROLE_PEER, 1, "TESTH",
                                        FART_MAC_AUTH_IF_KNOWN, true);
    struct fart_mac_config c1 = rig_cfg(FART_MAC_ROLE_PEER, 2, "TESTA",
                                        FART_MAC_AUTH_OFF, true);
    /* signs with a key that station 0 does not have */
    struct fart_mac_config c2 = rig_cfg(FART_MAC_ROLE_PEER, 3, "TESTB",
                                        FART_MAC_AUTH_OFF, true);
    /* no signature, a callsign without a key */
    struct fart_mac_config c3 = rig_cfg(FART_MAC_ROLE_PEER, 4, "TESTX",
                                        FART_MAC_AUTH_OFF, false);
    /* no signature, but the callsign of a station with a key */
    struct fart_mac_config c4 = rig_cfg(FART_MAC_ROLE_PEER, 5, "TESTA",
                                        FART_MAC_AUTH_OFF, false);
    struct fart_mac_neighbour nb[8];
    struct fart_keydb db;
    struct net n;
    int seen = 0;

    memset(&n, 0, sizeof(n));
    rig_db(&db, known, 2);
    struct sta *p0 = net_add(&n, &c0, &db);
    net_add(&n, &c1, NULL);
    net_add(&n, &c2, NULL);
    net_add(&n, &c3, NULL);
    net_add(&n, &c4, NULL);
    net_run(&n, 8000);

    size_t k = fart_mac_get_neighbours(p0->m, nb, 8);
    CHECK_EQ(k, 3);
    for (size_t i = 0; i < k && i < 8; i++) {
        if (nb[i].addr == 2) {
            CHECK_EQ(nb[i].auth, FART_AUTH_VERIFIED);
            seen |= 1;
        } else if (nb[i].addr == 3) {
            CHECK_EQ(nb[i].auth, FART_AUTH_UNKNOWN_KEY);
            seen |= 2;
        } else if (nb[i].addr == 4) {
            CHECK_EQ(nb[i].auth, FART_AUTH_UNSIGNED);
            seen |= 4;
        }
    }
    CHECK_EQ(seen, 7);
    /* the downgrade (TESTA without signature) was dropped */
    CHECK(sta_stats(p0).auth_drop >= 2);
    CHECK_EQ(p0->ev_addr[FART_MAC_EV_AUTH_FAIL], 5);
    CHECK(sta_stats(p0).auth_unknown_key >= 2);
    net_free(&n);
    fart_keydb_free(&db);
}

static void test_hello_replay_and_tamper(void)
{
    struct fart_mac_config c0 = rig_cfg(FART_MAC_ROLE_PEER, 1, "TESTH",
                                        FART_MAC_AUTH_REQUIRE, true);
    struct fart_mac_config c1 = rig_cfg(FART_MAC_ROLE_PEER, 2, "TESTA",
                                        FART_MAC_AUTH_REQUIRE, true);
    struct fart_keydb db;
    struct net n;
    uint8_t old[512], f[512];
    size_t len;

    memset(&n, 0, sizeof(n));
    rig_db(&db, CS, 3);
    struct sta *p0 = net_add(&n, &c0, &db);
    struct sta *p1 = net_add(&n, &c1, &db);
    net_run(&n, 1500);
    len = p1->last_len[FART_FT_HELLO];
    CHECK(len > 0);
    memcpy(old, p1->last[FART_FT_HELLO], len);
    net_run(&n, 4000); /* newer HELLOs of station 1 arrive */

    struct fart_mac_stats s0 = sta_stats(p0);
    /* the old HELLO again: a replay of a frame that the key signed */
    fart_mac_rx(p0->m, old, len, n.now, -40.0f, 20.0f);
    struct fart_mac_stats s1 = sta_stats(p0);
    CHECK_EQ(s1.auth_replay, s0.auth_replay + 1);
    CHECK_EQ(s1.auth_drop, s0.auth_drop + 1);
    CHECK_EQ(s1.auth_ok, s0.auth_ok);
    CHECK_EQ(s1.auth_bad_sig, s0.auth_bad_sig);

    /* the newest HELLO with one changed bit in each part: bad signature.
     * The counter is raised so that the replay check lets it through. */
    net_run(&n, 3000);
    len = p1->last_len[FART_FT_HELLO];
    static const size_t where[] = { 1, 2, 6, 8, 12, 16 /* callsign */,
                                    24 /* caps */ };
    for (size_t i = 0; i < sizeof(where) / sizeof(where[0]); i++) {
        struct fart_auth_tlv a;
        memcpy(f, p1->last[FART_FT_HELLO], len);
        CHECK_EQ(fart_auth_tlv_parse(f, len, &a), 0);
        f[where[i]] ^= 0x01;
        fart_put64(f + a.sig_off - 8, a.counter + 1 + i);
        s0 = sta_stats(p0);
        fart_mac_rx(p0->m, f, len, n.now, -40.0f, 20.0f);
        s1 = sta_stats(p0);
        /* byte 2 is the network id: the frame is not for this network */
        if (where[i] == 2) {
            CHECK_EQ(s1.rx_other_net, s0.rx_other_net + 1);
            continue;
        }
        CHECK_EQ(s1.auth_bad_sig, s0.auth_bad_sig + 1);
        CHECK_EQ(s1.auth_ok, s0.auth_ok);
    }
    /* a changed counter alone also breaks the signature */
    {
        struct fart_auth_tlv a;
        memcpy(f, p1->last[FART_FT_HELLO], len);
        fart_auth_tlv_parse(f, len, &a);
        fart_put64(f + a.sig_off - 8, a.counter + 100);
        s0 = sta_stats(p0);
        fart_mac_rx(p0->m, f, len, n.now, -40.0f, 20.0f);
        CHECK_EQ(sta_stats(p0).auth_bad_sig, s0.auth_bad_sig + 1);
    }
    /* a TLV behind the AUTH TLV: malformed */
    memcpy(f, p1->last[FART_FT_HELLO], len);
    f[len] = FART_TLV_LOCATOR;
    f[len + 1] = 0;
    s0 = sta_stats(p0);
    fart_mac_rx(p0->m, f, len + 2, n.now, -40.0f, 20.0f);
    CHECK_EQ(sta_stats(p0).auth_malformed, s0.auth_malformed + 1);

    /* the neighbour is still there and still verified */
    struct fart_mac_neighbour nb[2];
    CHECK_EQ(fart_mac_get_neighbours(p0->m, nb, 2), 1);
    CHECK_EQ(nb[0].auth, FART_AUTH_VERIFIED);

    /* a forged LEAVE without signature does not remove the neighbour */
    struct fart_frame_hdr h = { .version = FART_MAC_VERSION,
        .type = FART_FT_LEAVE, .network_id = NET,
        .dst = FART_ADDR_BROADCAST, .src = 2 };
    len = fart_frame_build_hello(f, sizeof(f), &h, 0x12345678);
    fart_tlv_put(f, sizeof(f), &len, FART_TLV_CALLSIGN,
                 (const uint8_t *)"TESTA", 5);
    fart_mac_rx(p0->m, f, len, n.now, -40.0f, 20.0f);
    CHECK_EQ(fart_mac_get_neighbours(p0->m, nb, 2), 1);
    /* the real, signed LEAVE does */
    fart_mac_shutdown(p1->m);
    net_run(&n, 500);
    CHECK_EQ(p1->ntx[FART_FT_LEAVE], 3);
    CHECK_EQ(fart_mac_get_neighbours(p0->m, nb, 2), 0);
    net_free(&n);
    fart_keydb_free(&db);
}

static void test_callsign_field_signed(void)
{
    struct fart_mac_config c0 = rig_cfg(FART_MAC_ROLE_PEER, 1, "TESTH",
                                        FART_MAC_AUTH_REQUIRE, true);
    struct fart_mac_config c1 = rig_cfg(FART_MAC_ROLE_PEER, 2, "TESTA",
                                        FART_MAC_AUTH_REQUIRE, true);
    struct fart_keydb db;
    struct net n;
    uint8_t f[512];

    c0.flags = c1.flags = FART_MAC_F_CALLSIGN_ALL;
    memset(&n, 0, sizeof(n));
    rig_db(&db, CS, 3);
    struct sta *p0 = net_add(&n, &c0, &db);
    struct sta *p1 = net_add(&n, &c1, &db);
    net_run(&n, 5000);
    CHECK(sta_stats(p0).auth_ok >= 2);
    CHECK_EQ(sta_stats(p0).auth_bad_sig, 0);
    size_t len = p1->last_len[FART_FT_HELLO];
    CHECK_EQ(len, 14 + 7 + 3 + 8 + 4 + 83 + 11);
    CHECK(p1->last[FART_FT_HELLO][1] & FART_FF_CALLSIGN);
    /* the callsign field behind the signature is signed too */
    struct fart_auth_tlv a;
    memcpy(f, p1->last[FART_FT_HELLO], len);
    CHECK_EQ(fart_auth_tlv_parse(f, len - 11, &a), 0);
    fart_put64(f + a.sig_off - 8, a.counter); /* unchanged */
    f[len - 3] ^= 0x04;
    /* raise the replay state past this frame is not possible without the
     * key: take a new MAC that has not seen the key yet */
    struct fart_mac_config c2 = rig_cfg(FART_MAC_ROLE_PEER, 3, "TESTB",
                                        FART_MAC_AUTH_REQUIRE, true);
    struct sta *p2 = net_add(&n, &c2, &db);
    net_run(&n, 2);
    struct fart_mac_stats s0 = sta_stats(p2);
    fart_mac_rx(p2->m, f, len, n.now, -40.0f, 20.0f);
    CHECK_EQ(sta_stats(p2).auth_bad_sig, s0.auth_bad_sig + 1);
    fart_mac_rx(p2->m, p1->last[FART_FT_HELLO], len, n.now, -40.0f, 20.0f);
    CHECK_EQ(sta_stats(p2).auth_ok, s0.auth_ok + 1);
    net_free(&n);
    fart_keydb_free(&db);
}

static void test_counter_and_clock(void)
{
    struct fart_mac_config c0 = rig_cfg(FART_MAC_ROLE_PEER, 1, "TESTH",
                                        FART_MAC_AUTH_REQUIRE, true);
    struct fart_mac_config c1 = rig_cfg(FART_MAC_ROLE_PEER, 2, "TESTA",
                                        FART_MAC_AUTH_REQUIRE, true);
    struct fart_mac_config c2 = rig_cfg(FART_MAC_ROLE_PEER, 3, "TESTB",
                                        FART_MAC_AUTH_REQUIRE, true);
    const uint64_t t0 = 1790000000000ull; /* a wall clock, ms */
    struct fart_auth_tlv a, b;
    struct fart_mac_neighbour nb[4];
    struct fart_keydb db;
    struct net n;

    c0.auth_time0_ms = c1.auth_time0_ms = t0;
    c0.auth_max_skew_ms = 30000;
    c2.auth_time0_ms = t0 - 600000; /* this clock is 10 minutes late */
    memset(&n, 0, sizeof(n));
    rig_db(&db, CS, 3);
    struct sta *p0 = net_add(&n, &c0, &db);
    struct sta *p1 = net_add(&n, &c1, &db);
    net_add(&n, &c2, &db);
    net_run(&n, 1500);
    CHECK_EQ(fart_auth_tlv_parse(p1->last[FART_FT_HELLO],
                                 p1->last_len[FART_FT_HELLO], &a), 0);
    /* the counter is the wall clock in ms */
    CHECK(a.counter >= t0 && a.counter <= t0 + 1500);
    net_run(&n, 5000);
    CHECK_EQ(fart_auth_tlv_parse(p1->last[FART_FT_HELLO],
                                 p1->last_len[FART_FT_HELLO], &b), 0);
    CHECK(b.counter > a.counter);
    CHECK(b.counter <= t0 + 6500);
    /* station 0 checks the clock: the late station is not let in */
    CHECK_EQ(fart_mac_get_neighbours(p0->m, nb, 4), 1);
    CHECK_EQ(nb[0].addr, 2);
    CHECK(sta_stats(p0).auth_stale >= 2);
    /* station 1 does not check the clock: it takes both */
    CHECK_EQ(fart_mac_get_neighbours(p1->m, nb, 4), 2);
    net_free(&n);
    fart_keydb_free(&db);

    /* without a wall clock the counter starts at 1 and counts frames */
    c1.auth_time0_ms = 0;
    memset(&n, 0, sizeof(n));
    p1 = net_add(&n, &c1, NULL);
    net_run(&n, 1100);
    CHECK_EQ(fart_auth_tlv_parse(p1->last[FART_FT_HELLO],
                                 p1->last_len[FART_FT_HELLO], &a), 0);
    CHECK_EQ(a.counter, 1);
    net_free(&n);
}

/* --------------------------------------------------- JOIN and ACCEPT */

static void test_join_accept(void)
{
    static const uint8_t ip[4] = { 10, 73, 0, 10 }, gw[4] = { 10, 73, 0, 1 };
    static const uint8_t v6[16] = { 0xfd, 0x00, 0x00, 0x73, 0, 0, 0, 1 };
    struct fart_mac_client cl[4];
    struct fart_mac_neighbour nb[4];
    struct fart_keydb db;
    struct net n;
    struct sta *h, *a;

    closed_net(&n, &db, &h, &a);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_SCAN);
    CHECK(!fart_mac_linked(a->m) && !fart_mac_linked(h->m));
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 5000));
    /* a lease on both sides: the client and the hotspot are linked */
    CHECK(fart_mac_linked(a->m) && fart_mac_linked(h->m));

    struct fart_mac_assoc as = sta_assoc(a);
    CHECK_EQ(as.hotspot, 1);
    CHECK(strcmp(as.hotspot_callsign, "TESTH") == 0);
    CHECK_EQ(as.hotspot_auth, FART_AUTH_VERIFIED);
    CHECK(strcmp(as.net_name, "TEST-NET") == 0);
    CHECK(as.closed);
    CHECK_EQ(as.offer, FART_REQ_IPV4 | FART_REQ_IPV6 | FART_REQ_DTN_IPN |
                       FART_REQ_DTN_EID);
    CHECK_EQ(as.join_attempts, 1);
    CHECK_EQ(as.lease_s, FART_MAC_DEF_LEASE_S);
    CHECK(as.has_ipv4 && memcmp(as.ipv4, ip, 4) == 0);
    CHECK_EQ(as.ipv4_prefix, 24);
    CHECK(as.has_gateway && memcmp(as.gateway, gw, 4) == 0);
    CHECK(as.has_ipv6 && memcmp(as.ipv6, v6, 16) == 0);
    CHECK_EQ(as.ipv6_len, 64);
    CHECK_EQ(as.ipv6_net_len, 48); /* the pool: the radio link is its
                                      sub-prefix 0 */
    CHECK(as.has_ipn && as.ipn == 7300);
    CHECK(strcmp(as.dtn_eid, "dtn://testa.fart.test/") == 0);
    CHECK_EQ(EV(a, ASSOCIATED), 1);
    CHECK_EQ(a->ev_addr[FART_MAC_EV_ASSOCIATED], 1);
    CHECK_EQ(EV(a, REJECTED), 0);

    /* the hotspot side */
    CHECK_EQ(EV(h, CLIENT_JOINED), 1);
    CHECK_EQ(h->ev_addr[FART_MAC_EV_CLIENT_JOINED], 2);
    CHECK_EQ(fart_mac_get_clients(h->m, cl, 4), 1);
    CHECK_EQ(cl[0].addr, 2);
    CHECK(strcmp(cl[0].callsign, "TESTA") == 0);
    CHECK_EQ(cl[0].auth, FART_AUTH_VERIFIED);
    CHECK(memcmp(cl[0].key_id, a->kp.pub, 8) == 0);
    CHECK(cl[0].active);
    CHECK(cl[0].has_ipv4 && memcmp(cl[0].ipv4, ip, 4) == 0);
    CHECK(cl[0].has_ipv6 && memcmp(cl[0].ipv6, v6, 16) == 0);
    CHECK(cl[0].has_ipn && cl[0].ipn == 7300);
    CHECK(strcmp(cl[0].dtn_eid, "dtn://testa.fart.test/") == 0);
    CHECK_EQ(sta_stats(h).tx_accept, 1);
    CHECK_EQ(sta_stats(h).tx_reject, 0);
    CHECK_EQ(sta_stats(a).tx_join, 1);
    CHECK_EQ(sta_stats(a).rx_accept, 1);
    CHECK(sta_stats(h).tx_beacon >= 1);
    CHECK_EQ(h->ntx[FART_FT_HELLO], 0); /* a hotspot sends BEACON only */

    /* frame layouts: fixed part 14, CALLSIGN 7, then
     *   BEACON: AP_INFO 2 + 17 + 8, IPV4 7, CAPS 8, HELLO_INT 4, AUTH 83
     *   JOIN:   REQUEST 4, CHALLENGE 10, NONCE 10, AUTH 83
     *   ACCEPT: NONCE 10, LEASE 6, IPV4 7, GATEWAY 6, IPV6 20,
     *           DTN_NODE ipn 11, DTN_NODE dtn 2 + 1 + 22, AUTH 83 */
    CHECK_EQ(h->last_len[FART_FT_BEACON], 14 + 7 + 3 + 27 + 7 + 8 + 4 + 83);
    CHECK_EQ(a->last_len[FART_FT_JOIN], 14 + 7 + 4 + 3 + 10 + 10 + 83);
    CHECK_EQ(h->last_len[FART_FT_ACCEPT],
             14 + 7 + 10 + 6 + 7 + 6 + 20 + 11 + 25 + 83);
    /* JOIN goes to the hotspot, ACCEPT to the client, no duration */
    CHECK_EQ(fart_get16(a->last[FART_FT_JOIN] + 4), 1);
    CHECK_EQ(fart_get16(h->last[FART_FT_ACCEPT] + 4), 2);
    CHECK_EQ(fart_get16(h->last[FART_FT_ACCEPT] + 8), 0);
    CHECK_EQ(a->last[FART_FT_JOIN][1] & FART_FF_AUTH, 0);

    /* the BEACON says "hotspot" in the capabilities */
    CHECK_EQ(fart_mac_get_neighbours(a->m, nb, 4), 1);
    CHECK_EQ(nb[0].role, FART_MAC_ROLE_HOTSPOT);
    CHECK(nb[0].caps & FART_CAP_AP);
    CHECK_EQ(nb[0].auth, FART_AUTH_VERIFIED);

    /* the HELLO of the client now has the assigned IPv4 address */
    net_run(&n, 3000);
    CHECK_EQ(fart_mac_get_neighbours(h->m, nb, 4), 1);
    CHECK(nb[0].has_ipv4 && memcmp(nb[0].ipv4, ip, 4) == 0);
    CHECK_EQ(nb[0].ipv4_prefix, 24);

    /* DATA in both directions */
    uint8_t msdu[32] = { 9, 8, 7 };
    CHECK_EQ(fart_mac_send(a->m, 1, FART_PT_TEST, msdu, sizeof(msdu)), 0);
    CHECK_EQ(fart_mac_send(h->m, 2, FART_PT_TEST, msdu, sizeof(msdu)), 0);
    net_run(&n, 500);
    CHECK_EQ(h->ndel, 1);
    CHECK_EQ(a->ndel, 1);
    CHECK_EQ(sta_stats(h).rx_not_partner, 0);
    net_free(&n);
    fart_keydb_free(&db);
}

static void test_reject_unknown_key(void)
{
    /* the hotspot and A know each other; X knows the hotspot, but the
     * hotspot does not know X */
    static const char *const all[] = { "TESTH", "TESTA", NULL, "TESTX" };
    struct fart_mac_config xc = cl_cfg(4, "TESTX", FART_MAC_AUTH_REQUIRE);
    struct fart_keydb db, dbx;
    struct net n;
    struct sta *h, *a;

    closed_net(&n, &db, &h, &a);
    rig_db(&dbx, all, 4);
    net_add(&n, &(struct fart_mac_config){ 0 }, NULL); /* index 2 unused */
    struct sta *x = net_add(&n, &xc, &dbx);
    CHECK(x->m != NULL);
    CHECK(net_until_state(&n, x, FART_ASSOC_REJECTED, 6000));
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 6000));

    struct fart_mac_assoc as = sta_assoc(x);
    CHECK_EQ(as.reject_reason, FART_REJECT_UNKNOWN_KEY);
    CHECK_EQ(as.hotspot, 1);
    CHECK(!as.has_ipv4);
    CHECK_EQ(EV(x, REJECTED), 1);
    CHECK_EQ(EV(x, ASSOCIATED), 0);
    CHECK_EQ(sta_stats(x).rx_reject, 1);
    /* the REJECT is signed by the hotspot and has the nonce of the JOIN:
     * header 14, CALLSIGN 7, NONCE 10, REASON 3, AUTH 83 */
    CHECK_EQ(h->last_len[FART_FT_REJECT], 14 + 7 + 10 + 3 + 83);
    CHECK_EQ(sta_stats(h).tx_reject, 1);
    CHECK_EQ(sta_stats(h).auth_unknown_key, sta_stats(h).auth_drop);
    CHECK_EQ(EV(h, JOIN_REJECTED), 1);
    CHECK_EQ(h->ev_addr[FART_MAC_EV_JOIN_REJECTED], 4);
    /* no slot for X, one for A */
    CHECK_EQ(fart_mac_get_clients(h->m, NULL, 0), 1);

    /* X is not a client: its MAC sends no DATA to the hotspot, and the
     * hotspot does not take DATA of X */
    uint8_t msdu[20] = { 0 };
    CHECK_EQ(fart_mac_send(x->m, 1, FART_PT_TEST, msdu, sizeof(msdu)), -1);
    CHECK_EQ(sta_stats(x).tx_not_partner, 1);
    inject_data(&n, h, 4, 1);
    net_run(&n, 3000);
    CHECK_EQ(h->ndel, 0);
    CHECK_EQ(sta_stats(h).rx_not_partner, 1);
    CHECK_EQ(sta_stats(h).tx_ack, 0);
    /* also broadcast DATA of X is dropped, at the hotspot and at A */
    CHECK_EQ(fart_mac_send(x->m, FART_ADDR_BROADCAST, FART_PT_TEST, msdu,
                           sizeof(msdu)), 0);
    net_run(&n, 500);
    CHECK_EQ(h->ndel, 0);
    CHECK_EQ(a->ndel, 0);
    CHECK(sta_stats(a).rx_not_partner >= 1);

    /* X asks again after the hold-off (30 s) and gets the same answer */
    net_run(&n, 32000);
    CHECK_EQ(sta_stats(x).tx_join, 2);
    CHECK_EQ(EV(x, REJECTED), 2);
    net_free(&n);
    fart_keydb_free(&db);
    fart_keydb_free(&dbx);
}

static void test_reject_forged(void)
{
    struct fart_keydb db;
    struct net n;
    struct sta *h, *a;

    /* 1. the right key id, a wrong signature */
    closed_net(&n, &db, &h, &a);
    a->forge = true;
    CHECK(net_until_state(&n, a, FART_ASSOC_REJECTED, 6000));
    CHECK_EQ(sta_assoc(a).reject_reason, FART_REJECT_BAD_SIGNATURE);
    CHECK_EQ(sta_stats(h).auth_bad_sig, sta_stats(h).auth_drop);
    CHECK(sta_stats(h).auth_bad_sig >= 1);
    CHECK_EQ(fart_mac_get_clients(h->m, NULL, 0), 0);
    CHECK_EQ(EV(h, CLIENT_JOINED), 0);
    net_free(&n);
    fart_keydb_free(&db);

    /* 2. a good signature of a known key (TESTB), but the callsign of
     *    another station (TESTA) */
    struct fart_mac_config hc = hs_cfg(FART_MAC_AUTH_REQUIRE);
    struct fart_mac_config bc = cl_cfg(3, "TESTA", FART_MAC_AUTH_REQUIRE);
    memset(&n, 0, sizeof(n));
    rig_db(&db, CS, 3);
    h = net_add(&n, &hc, &db);
    net_add(&n, &(struct fart_mac_config){ 0 }, NULL);
    struct sta *b = net_add(&n, &bc, &db); /* key of station 2 = TESTB */
    CHECK(net_until_state(&n, b, FART_ASSOC_REJECTED, 6000));
    CHECK_EQ(sta_assoc(b).reject_reason, FART_REJECT_BAD_SIGNATURE);
    CHECK_EQ(fart_mac_get_clients(h->m, NULL, 0), 0);
    net_free(&n);
    fart_keydb_free(&db);

    /* 3. no signature at all */
    struct fart_mac_config uc = cl_cfg(2, "TESTA", FART_MAC_AUTH_OFF);
    memset(&n, 0, sizeof(n));
    rig_db(&db, CS, 3);
    h = net_add(&n, &hc, &db);
    struct sta *u = net_add(&n, &uc, NULL);
    CHECK(net_until_state(&n, u, FART_ASSOC_REJECTED, 6000));
    CHECK_EQ(sta_assoc(u).reject_reason, FART_REJECT_NOT_SIGNED);
    net_free(&n);
    fart_keydb_free(&db);

    /* 4. a key with the deny mark */
    struct fart_keydb dbd;
    struct fart_keypair kp;
    fart_keydb_init(&dbd);
    rig_key(&kp, 0);
    fart_keydb_add(&dbd, "TESTH", kp.pub, FART_KEY_FLAG_HOTSPOT);
    rig_key(&kp, 1);
    fart_keydb_add(&dbd, "TESTA", kp.pub, FART_KEY_FLAG_DENY);
    struct fart_mac_config ac = cl_cfg(2, "TESTA", FART_MAC_AUTH_REQUIRE);
    memset(&n, 0, sizeof(n));
    h = net_add(&n, &hc, &dbd);
    a = net_add(&n, &ac, &dbd);
    CHECK(net_until_state(&n, a, FART_ASSOC_REJECTED, 6000));
    CHECK_EQ(sta_assoc(a).reject_reason, FART_REJECT_POLICY);
    CHECK(sta_stats(h).auth_denied >= 1);
    net_free(&n);
    fart_keydb_free(&dbd);
}

static void test_join_replay(void)
{
    struct fart_keydb db;
    struct net n;
    struct sta *h, *a;
    uint8_t join[512];

    closed_net(&n, &db, &h, &a);
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 5000));
    size_t len = a->last_len[FART_FT_JOIN];
    memcpy(join, a->last[FART_FT_JOIN], len);
    net_run(&n, 1000);

    /* the same JOIN again, while its challenge is still good */
    struct fart_mac_stats s0 = sta_stats(h);
    fart_mac_rx(h->m, join, len, n.now, -40.0f, 20.0f);
    net_run(&n, 1000);
    struct fart_mac_stats s1 = sta_stats(h);
    CHECK_EQ(s1.rx_join, s0.rx_join + 1);
    CHECK_EQ(s1.auth_replay, s0.auth_replay + 1);
    CHECK_EQ(s1.tx_accept, s0.tx_accept);
    CHECK_EQ(s1.tx_reject, s0.tx_reject);
    CHECK_EQ(EV(h, CLIENT_JOINED), 1);
    CHECK_EQ(EV(h, JOIN_REJECTED), 0);

    /* from another address: the address is signed, so this is no frame
     * of the key any more. The signature is checked before the counter,
     * and the sender gets the REJECT of a bad signature. */
    fart_put16(join + 6, 9);
    fart_mac_rx(h->m, join, len, n.now, -40.0f, 20.0f);
    net_run(&n, 500);
    CHECK_EQ(sta_stats(h).auth_replay, s1.auth_replay);
    CHECK_EQ(sta_stats(h).auth_bad_sig, s1.auth_bad_sig + 1);
    CHECK_EQ(sta_stats(h).tx_accept, s0.tx_accept);
    CHECK_EQ(sta_stats(h).tx_reject, s0.tx_reject + 1);
    CHECK_EQ(fart_mac_get_clients(h->m, NULL, 0), 1);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_ASSOCIATED);

    /* an old ACCEPT again at the client: it fits no JOIN */
    uint8_t acc[512];
    size_t alen = h->last_len[FART_FT_ACCEPT];
    memcpy(acc, h->last[FART_FT_ACCEPT], alen);
    while (!fart_mac_idle(a->m))
        net_run(&n, 1); /* a station that transmits hears nothing */
    struct fart_mac_stats c0 = sta_stats(a);
    fart_mac_rx(a->m, acc, alen, n.now, -40.0f, 20.0f);
    CHECK_EQ(sta_stats(a).auth_replay, c0.auth_replay + 1);
    CHECK_EQ(EV(a, ASSOCIATED), 1);
    net_free(&n);
    fart_keydb_free(&db);
}

/* The hotspot of a restarted client has no replay state for the key any
 * more. An old JOIN is then stopped by its challenge. */
static void test_join_stale_challenge(void)
{
    struct fart_mac_config hc = hs_cfg(FART_MAC_AUTH_REQUIRE);
    struct fart_keydb db;
    struct net n;
    struct sta *h, *a;
    uint8_t join[512];

    hc.challenge_lifetime_s = 5;
    struct fart_mac_config ac = cl_cfg(2, "TESTA", FART_MAC_AUTH_REQUIRE);
    memset(&n, 0, sizeof(n));
    rig_db(&db, CS, 3);
    h = net_add(&n, &hc, &db);
    a = net_add(&n, &ac, &db);
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 5000));
    size_t len = a->last_len[FART_FT_JOIN];
    memcpy(join, a->last[FART_FT_JOIN], len);

    /* a second hotspot instance with the same key and database, as after
     * a restart: no replay state. It has other challenges. */
    struct net n2;
    memset(&n2, 0, sizeof(n2));
    struct sta *h2 = net_add(&n2, &hc, &db);
    h2->rnd = 0x9999; /* other random numbers than the first run */
    fart_mac_destroy(h2->m);
    h2->m = fart_mac_create(&hc, &rig_ops, h2);
    net_run(&n2, 100);
    fart_mac_rx(h2->m, join, len, n2.now, -40.0f, 20.0f);
    net_run(&n2, 500);
    CHECK_EQ(sta_stats(h2).auth_ok, 1); /* the signature itself is good */
    CHECK_EQ(sta_stats(h2).tx_accept, 0);
    CHECK_EQ(sta_stats(h2).tx_reject, 1);
    CHECK_EQ(h2->last[FART_FT_REJECT][14 + 7 + 10 + 2],
             FART_REJECT_STALE_CHALLENGE);
    CHECK_EQ(fart_mac_get_clients(h2->m, NULL, 0), 0);
    net_free(&n2);

    /* the first hotspot: the challenge of the JOIN is good for the
     * current and the next period (5 s each), then it is stale. A JOIN
     * with a new counter needs the key, so use the replay-free path:
     * cut the BEACONs to the client and let it renew with its old
     * challenge. */
    net_free(&n);
    hc.lease_time_s = 8; /* renew after 4 s */
    memset(&n, 0, sizeof(n));
    h = net_add(&n, &hc, &db);
    a = net_add(&n, &ac, &db);
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 5000));
    net_run(&n, 2500); /* a BEACON after the ACCEPT refreshes the challenge */
    n.cut[0][1] = true; /* the client hears nothing from the hotspot */
    net_run(&n, 5000);
    /* the renewal started with the last challenge; the answer is lost */
    CHECK(sta_stats(a).tx_join >= 2);
    CHECK(sta_stats(h).tx_accept >= 2);
    CHECK_EQ(EV(a, LEASE_RENEW), 1);
    /* later the challenge of the client is too old: it does not send */
    net_run(&n, 6000);
    uint64_t joins = sta_stats(a).tx_join;
    net_run(&n, 3000);
    CHECK_EQ(sta_stats(a).tx_join, joins);
    net_free(&n);
    fart_keydb_free(&db);
}

static void test_lease_renew_and_expiry(void)
{
    struct fart_mac_config hc = hs_cfg(FART_MAC_AUTH_REQUIRE);
    struct fart_mac_config ac = cl_cfg(2, "TESTA", FART_MAC_AUTH_REQUIRE);
    struct fart_mac_client cl[2];
    struct fart_keydb db;
    struct net n;

    hc.lease_time_s = 10;
    memset(&n, 0, sizeof(n));
    rig_db(&db, CS, 3);
    struct sta *h = net_add(&n, &hc, &db);
    struct sta *a = net_add(&n, &ac, &db);
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 5000));
    fart_sample_t first = sta_assoc(a).lease_until;
    CHECK_EQ(sta_assoc(a).lease_s, 10);

    /* renewal at half of the lease: a new JOIN, a new ACCEPT, the lease
     * moves, the addresses stay, no second ASSOCIATED event */
    net_run(&n, 7000);
    CHECK_EQ(EV(a, LEASE_RENEW), 1);
    CHECK_EQ(sta_stats(a).tx_join, 2);
    CHECK_EQ(sta_stats(h).tx_accept, 2);
    CHECK(sta_assoc(a).lease_until > first);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_ASSOCIATED);
    CHECK_EQ(EV(a, ASSOCIATED), 1);
    CHECK_EQ(EV(h, CLIENT_JOINED), 1);
    CHECK_EQ(sta_assoc(a).ipv4[3], 10);
    net_run(&n, 20000);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_ASSOCIATED);
    CHECK(EV(a, LEASE_RENEW) >= 3);
    CHECK_EQ(EV(a, DISASSOCIATED), 0);
    CHECK_EQ(EV(h, CLIENT_LEFT), 0);

    /* the link breaks in both directions: both sides let the lease end */
    n.cut[0][1] = n.cut[1][0] = true;
    net_run(&n, 12000);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_SCAN);
    CHECK_EQ(EV(a, DISASSOCIATED), 1);
    CHECK(!sta_assoc(a).has_ipv4);
    CHECK(sta_stats(a).lease_expired == 1);
    CHECK_EQ(EV(h, CLIENT_LEFT), 1);
    CHECK_EQ(fart_mac_get_clients(h->m, cl, 2), 1);
    CHECK(!cl[0].active); /* the slot keeps the addresses for a return */
    CHECK_EQ(sta_stats(h).lease_expired, 1);
    /* the HELLO of the client has no IPv4 address any more:
     * header 14, CALLSIGN 7, CAPS 8, HELLO_INT 4, AUTH 83 */
    net_run(&n, 3000);
    CHECK_EQ(a->last_len[FART_FT_HELLO], 14 + 7 + 3 + 8 + 4 + 83);
    /* the old client sends no DATA, and the hotspot drops it */
    n.cut[1][0] = false;
    uint8_t msdu[20] = { 0 };
    uint64_t na = sta_stats(h).rx_not_partner;
    CHECK_EQ(fart_mac_send(a->m, 1, FART_PT_TEST, msdu, sizeof(msdu)), -1);
    inject_data(&n, h, 2, 1);
    CHECK_EQ(sta_stats(h).rx_not_partner, na + 1);

    /* the link comes back: the client joins again and gets its slot */
    n.cut[0][1] = false;
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 8000));
    CHECK_EQ(sta_assoc(a).ipv4[3], 10);
    CHECK_EQ(EV(a, ASSOCIATED), 2);
    CHECK_EQ(EV(h, CLIENT_JOINED), 2);
    net_free(&n);
    fart_keydb_free(&db);
}

static void test_leave(void)
{
    struct fart_keydb db;
    struct net n;
    struct sta *h, *a;
    struct fart_mac_client cl[2];
    uint8_t f[256];

    closed_net(&n, &db, &h, &a);
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 5000));

    /* a forged LEAVE with the address of the client, no signature */
    struct fart_frame_hdr hd = { .version = FART_MAC_VERSION,
        .type = FART_FT_LEAVE, .network_id = NET,
        .dst = FART_ADDR_BROADCAST, .src = 2 };
    size_t len = fart_frame_build_hello(f, sizeof(f), &hd, 0x55667788);
    fart_tlv_put(f, sizeof(f), &len, FART_TLV_CALLSIGN,
                 (const uint8_t *)"TESTA", 5);
    fart_mac_rx(h->m, f, len, n.now, -40.0f, 20.0f);
    CHECK_EQ(fart_mac_get_clients(h->m, cl, 2), 1);
    CHECK(cl[0].active);
    CHECK_EQ(EV(h, CLIENT_LEFT), 0);

    /* the real LEAVE of the client ends the lease at once */
    fart_mac_shutdown(a->m);
    net_run(&n, 500);
    CHECK_EQ(a->ntx[FART_FT_LEAVE], 3);
    CHECK_EQ(EV(h, CLIENT_LEFT), 1);
    CHECK_EQ(h->ev_addr[FART_MAC_EV_CLIENT_LEFT], 2);
    CHECK_EQ(fart_mac_get_clients(h->m, cl, 2), 1);
    CHECK(!cl[0].active);
    net_free(&n);
    fart_keydb_free(&db);

    /* the hotspot leaves: the client scans again */
    closed_net(&n, &db, &h, &a);
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 5000));
    fart_mac_shutdown(h->m);
    net_run(&n, 500);
    CHECK_EQ(h->ntx[FART_FT_LEAVE], 3);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_SCAN);
    CHECK_EQ(EV(a, DISASSOCIATED), 1);
    net_free(&n);
    fart_keydb_free(&db);
}

static void test_hotspot_restart(void)
{
    struct fart_mac_config hc = hs_cfg(FART_MAC_AUTH_REQUIRE);
    struct fart_mac_config ac = cl_cfg(2, "TESTA", FART_MAC_AUTH_REQUIRE);
    struct fart_mac_config bc = cl_cfg(3, "TESTB", FART_MAC_AUTH_REQUIRE);
    const uint64_t t0 = 1790000000000ull;
    struct fart_keydb db;
    struct net n;

    hc.auth_time0_ms = ac.auth_time0_ms = bc.auth_time0_ms = t0;
    memset(&n, 0, sizeof(n));
    rig_db(&db, CS, 3);
    struct sta *h = net_add(&n, &hc, &db);
    struct sta *a = net_add(&n, &ac, &db);
    struct sta *b = net_add(&n, &bc, &db);
    n.cut[0][1] = true; /* B joins first: slot 0; then A: slot 1 */
    CHECK(net_until_state(&n, b, FART_ASSOC_ASSOCIATED, 5000));
    n.cut[0][1] = false;
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 5000));
    CHECK_EQ(sta_assoc(b).ipv4[3], 10);
    CHECK_EQ(sta_assoc(a).ipv4[3], 11);

    /* The hotspot restarts 20 s later: new MAC, same key, clock goes on.
     * Its counter continues above the old one (wall clock), so the
     * clients do not see its frames as replays. */
    net_run(&n, 2000);
    fart_mac_destroy(h->m);
    h->on_air = false;
    hc.auth_time0_ms = t0 + n.now * 1000u / RATE + 20000u;
    /* the stations keep their sample clocks; the new MAC starts at 0, so
     * give the rig a fresh hotspot station on the same medium */
    h->m = NULL;
    struct sta *h2 = net_add(&n, &hc, &db);
    h2->kp = h->kp;                 /* same key ... */
    hc.auth_key_id[0] = h->kp.pub[0];
    fart_mac_destroy(h2->m);
    fart_key_id(h->kp.pub, hc.auth_key_id);
    hc.auth_time0_ms = t0 + 20000u; /* ... its sample clock is the rig's */
    h2->m = fart_mac_create(&hc, &rig_ops, h2);
    CHECK(h2->m != NULL);

    /* both clients see the new epoch, drop the association, join again
     * and ask for the address they had: A gets .11 again although it is
     * not the first free slot */
    net_run(&n, 6000);
    CHECK_EQ(EV(a, DISASSOCIATED), 1);
    CHECK_EQ(EV(b, DISASSOCIATED), 1);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_ASSOCIATED);
    CHECK_EQ(sta_assoc(b).state, FART_ASSOC_ASSOCIATED);
    CHECK_EQ(sta_assoc(a).ipv4[3], 11);
    CHECK_EQ(sta_assoc(b).ipv4[3], 10);
    CHECK_EQ(EV(a, ASSOCIATED), 2);
    CHECK_EQ(sta_stats(a).auth_replay, 0);
    CHECK_EQ(fart_mac_get_clients(h2->m, NULL, 0), 2);
    net_free(&n);
    fart_keydb_free(&db);
}

static void test_fake_hotspot(void)
{
    /* TESTB has a known key, but not the hotspot mark. It runs as a
     * hotspot. The client must not join it. */
    struct fart_mac_config fc = hs_cfg(FART_MAC_AUTH_OFF);
    struct fart_mac_config ac = cl_cfg(2, "TESTA", FART_MAC_AUTH_REQUIRE);
    struct fart_keydb db;
    struct net n;

    fc.callsign = "TESTB";
    fc.addr = 3;
    fc.auth_sign = true;
    memset(&n, 0, sizeof(n));
    rig_db(&db, CS, 3);
    net_add(&n, &(struct fart_mac_config){ 0 }, NULL);
    struct sta *a = net_add(&n, &ac, &db);
    struct sta *f = net_add(&n, &fc, NULL);
    net_run(&n, 8000);
    CHECK(sta_stats(f).tx_beacon >= 3);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_SCAN);
    CHECK_EQ(sta_stats(a).tx_join, 0);
    CHECK(sta_stats(a).auth_drop >= 3);
    CHECK_EQ(sta_stats(a).auth_bad_sig, 0); /* the signature is good ... */
    CHECK(sta_stats(a).auth_ok >= 3);       /* ... the role is not */
    net_free(&n);

    /* A hotspot with the callsign of the real one but another key
     * (unknown): also no JOIN. And one without any signature. */
    fc = hs_cfg(FART_MAC_AUTH_OFF);
    fc.auth_sign = true;
    memset(&n, 0, sizeof(n));
    net_add(&n, &(struct fart_mac_config){ 0 }, NULL);
    a = net_add(&n, &ac, &db);
    net_add(&n, &(struct fart_mac_config){ 0 }, NULL);
    f = net_add(&n, &fc, NULL); /* key of station 3: not in the database */
    net_run(&n, 6000);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_SCAN);
    CHECK(sta_stats(a).auth_unknown_key >= 2);
    net_free(&n);
    fc.auth_sign = false;
    memset(&n, 0, sizeof(n));
    net_add(&n, &(struct fart_mac_config){ 0 }, NULL);
    a = net_add(&n, &ac, &db);
    f = net_add(&n, &fc, NULL);
    net_run(&n, 6000);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_SCAN);
    CHECK_EQ(sta_stats(a).tx_join, 0);
    net_free(&n);

    /* With "verify if known" the same client joins the open hotspot of a
     * callsign that has no key, and still refuses the unsigned BEACON of
     * a callsign that has one. */
    ac.auth_mode = FART_MAC_AUTH_IF_KNOWN;
    memset(&n, 0, sizeof(n));
    net_add(&n, &(struct fart_mac_config){ 0 }, NULL);
    a = net_add(&n, &ac, &db);
    f = net_add(&n, &fc, NULL); /* unsigned, callsign TESTH: has a key */
    net_run(&n, 6000);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_SCAN);
    net_free(&n);
    fc.callsign = "TESTO";
    memset(&n, 0, sizeof(n));
    net_add(&n, &(struct fart_mac_config){ 0 }, NULL);
    a = net_add(&n, &ac, &db);
    f = net_add(&n, &fc, NULL);
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 6000));
    CHECK_EQ(sta_assoc(a).hotspot_auth, FART_AUTH_UNSIGNED);
    CHECK(!sta_assoc(a).closed);
    struct fart_mac_client cl[2];
    CHECK_EQ(fart_mac_get_clients(f->m, cl, 2), 1);
    CHECK_EQ(cl[0].auth, FART_AUTH_UNSIGNED);
    net_free(&n);
    fart_keydb_free(&db);
}

static void test_open_hotspot_and_pool(void)
{
    struct fart_mac_config hc = hs_cfg(FART_MAC_AUTH_OFF);
    struct fart_mac_config ac = cl_cfg(2, "TESTA", FART_MAC_AUTH_OFF);
    struct fart_mac_config bc = cl_cfg(3, "TESTB", FART_MAC_AUTH_OFF);
    struct fart_mac_config cc = cl_cfg(4, "TESTC", FART_MAC_AUTH_OFF);
    struct net n;

    /* a pool of two addresses, the second one is the gateway: one slot */
    hc.pool.ipv4_first[3] = 0; /* 10.73.0.0 is the first, .1 the gateway */
    hc.pool.ipv4_count = 3;    /* .0, .1 (not usable), .2 */
    hc.lease_time_s = 6;
    ac.join_request = 0;       /* default: IPv4 only */
    memset(&n, 0, sizeof(n));
    struct sta *h = net_add(&n, &hc, NULL);
    struct sta *a = net_add(&n, &ac, NULL);
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 5000));
    struct fart_mac_assoc as = sta_assoc(a);
    CHECK_EQ(as.ipv4[3], 0);
    CHECK(!as.has_ipv6 && !as.has_ipn && as.dtn_eid[0] == '\0');
    CHECK(!as.closed);
    /* unsigned frames: BEACON and JOIN are 83 bytes shorter */
    CHECK_EQ(h->last_len[FART_FT_BEACON], 14 + 7 + 3 + 27 + 7 + 8 + 4);
    CHECK_EQ(a->last_len[FART_FT_JOIN], 14 + 7 + 4 + 3 + 10 + 10);
    CHECK_EQ(h->last_len[FART_FT_ACCEPT], 14 + 7 + 10 + 6 + 7 + 6);

    struct sta *b = net_add(&n, &bc, NULL);
    CHECK(net_until_state(&n, b, FART_ASSOC_ASSOCIATED, 5000));
    CHECK_EQ(sta_assoc(b).ipv4[3], 2); /* .1 is skipped */
    CHECK(sta_assoc(b).has_ipv6);
    CHECK_EQ(sta_assoc(b).ipv6[7], 3); /* slot 2 -> sub-prefix 3 */
    CHECK(sta_assoc(b).ipn == 7302);

    /* the pool is full */
    struct sta *c = net_add(&n, &cc, NULL);
    CHECK(net_until_state(&n, c, FART_ASSOC_REJECTED, 5000));
    CHECK_EQ(sta_assoc(c).reject_reason, FART_REJECT_POOL_EXHAUSTED);

    /* A leaves; its slot is free for C after the hold-off */
    fart_mac_shutdown(a->m);
    net_run(&n, 1000);
    CHECK(net_until_state(&n, c, FART_ASSOC_ASSOCIATED, 35000));
    CHECK_EQ(sta_assoc(c).ipv4[3], 0);
    CHECK_EQ(sta_assoc(b).state, FART_ASSOC_ASSOCIATED); /* renewed */
    net_free(&n);
}

/* The DTN name of a client: its callsign in lower case with '_' for a
 * '/', so that two callsigns never get one name. With '-' for the '/'
 * the station TESTA-P got the name of TESTA/P. */
static void test_dtn_name(void)
{
    struct fart_mac_config hc = hs_cfg(FART_MAC_AUTH_OFF);
    struct fart_mac_config ac = cl_cfg(2, "TESTA/P", FART_MAC_AUTH_OFF);
    struct fart_mac_config bc = cl_cfg(3, "TESTA-P", FART_MAC_AUTH_OFF);
    struct fart_mac_client cl[4];
    struct net n;

    memset(&n, 0, sizeof(n));
    struct sta *h = net_add(&n, &hc, NULL);
    struct sta *a = net_add(&n, &ac, NULL);
    struct sta *b = net_add(&n, &bc, NULL);
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 8000));
    CHECK(net_until_state(&n, b, FART_ASSOC_ASSOCIATED, 8000));
    CHECK(!strcmp(sta_assoc(a).dtn_eid, "dtn://testa_p.fart.test/"));
    CHECK(!strcmp(sta_assoc(b).dtn_eid, "dtn://testa-p.fart.test/"));
    CHECK_EQ(fart_mac_get_clients(h->m, cl, 4), 2);
    CHECK(strcmp(cl[0].dtn_eid, cl[1].dtn_eid) != 0);
    net_free(&n);
}

/* DNS servers in the ACCEPT and the flag UPLINK of the BEACON. */
static void test_dns_and_uplink(void)
{
    static const uint8_t d4[2][4] = { { 44, 1, 1, 1 }, { 10, 73, 0, 1 } };
    static const uint8_t d6[16] = { 0xfd, 0x00, 0x00, 0x73, [15] = 0x53 };
    struct fart_mac_config hc = hs_cfg(FART_MAC_AUTH_OFF);
    struct fart_mac_config ac = cl_cfg(2, "TESTA", FART_MAC_AUTH_OFF);
    struct fart_mac_config bc = cl_cfg(3, "TESTB", FART_MAC_AUTH_OFF);
    struct net n;

    memcpy(hc.pool.dns4, d4, sizeof(d4));
    hc.pool.dns4_n = 2;
    memcpy(hc.pool.dns6[0], d6, 16);
    hc.pool.dns6_n = 1;
    bc.join_request = FART_REQ_IPV6; /* no IPv4: no IPv4 DNS server */
    memset(&n, 0, sizeof(n));
    struct sta *h = net_add(&n, &hc, NULL);
    struct sta *a = net_add(&n, &ac, NULL);
    struct sta *b = net_add(&n, &bc, NULL);
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 5000));
    CHECK(net_until_state(&n, b, FART_ASSOC_ASSOCIATED, 5000));
    struct fart_mac_assoc as = sta_assoc(a);
    CHECK_EQ(as.dns4_n, 2);
    CHECK(memcmp(as.dns4, d4, sizeof(d4)) == 0);
    CHECK_EQ(as.dns6_n, 1);
    CHECK(memcmp(as.dns6[0], d6, 16) == 0);
    CHECK(!as.uplink);
    as = sta_assoc(b);
    CHECK_EQ(as.dns4_n, 0);
    CHECK_EQ(as.dns6_n, 1);

    /* the flag goes up and down with the next BEACON */
    CHECK_EQ(fart_mac_set_uplink(a->m, true), -1); /* not a hotspot */
    CHECK_EQ(fart_mac_set_uplink(h->m, true), 0);
    net_run(&n, 3000);
    CHECK(sta_assoc(a).uplink);
    CHECK(h->last[FART_FT_BEACON][FART_MGMT_HDR_LEN + 7 + 3 + 2] &
          FART_AP_F_UPLINK);
    CHECK_EQ(fart_mac_set_uplink(h->m, false), 0);
    net_run(&n, 3000);
    CHECK(!sta_assoc(a).uplink);
    net_free(&n);
}

/* ------------------------------------------------ choice of the network */

/* Two open hotspots: H1 (station 0, address 1, NET-A) and H2 (station 1,
 * address 5, NET-B), and a client (station 2, address 2) that wants
 * `want`. `sign2`: H2 signs. */
/* The link goes off on a client that stays running (fartd "tx off"):
 * LEAVE frames first, the hotspot ends the lease at once. */
static void test_link_off_leave(void)
{
    struct fart_keydb db;
    struct net n;
    struct sta *h, *a;
    struct fart_mac_client cl[2];
    struct fart_mac_stats st;
    uint8_t msdu[20] = { 0 };

    closed_net(&n, &db, &h, &a);
    CHECK_EQ(fart_mac_leave(a->m), -1); /* not associated yet */
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 5000));
    CHECK_EQ(fart_mac_leave(h->m), -1); /* a hotspot has nobody to leave */
    CHECK(!fart_mac_leaving(h->m));

    /* an MSDU waits in the queue: the LEAVE goes ahead, the MSDU is
     * dropped */
    CHECK_EQ(fart_mac_send(a->m, 1, FART_PT_TEST, msdu, sizeof(msdu)), 0);
    uint32_t lim_us = fart_mac_leave_time_us(a->m);
    CHECK(lim_us > 0);
    fart_sample_t t0 = n.now;
    int data0 = a->ntx[FART_FT_DATA];
    CHECK_EQ(fart_mac_leave(a->m), 0);
    CHECK_EQ(fart_mac_leave(a->m), -1); /* on its way already */
    CHECK(fart_mac_leaving(a->m));
    /* the association ends at once, the copies follow */
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_SCAN);
    CHECK_EQ(EV(a, DISASSOCIATED), 1);
    CHECK_EQ(fart_mac_queue_len(a->m), 0);
    CHECK_EQ(fart_mac_send(a->m, 1, FART_PT_TEST, msdu, sizeof(msdu)), -1);
    while (fart_mac_leaving(a->m) && n.now - t0 < 10u * RATE)
        net_step(&n);
    CHECK(!fart_mac_leaving(a->m));
    CHECK((n.now - t0) * 1000000ull / RATE <= lim_us);
    CHECK_EQ(a->ntx[FART_FT_LEAVE], 3);
    CHECK_EQ(a->ntx[FART_FT_DATA], data0);
    CHECK_EQ(EV(h, CLIENT_LEFT), 1);
    CHECK_EQ(h->ev_addr[FART_MAC_EV_CLIENT_LEFT], 2);
    CHECK_EQ(fart_mac_get_clients(h->m, cl, 2), 1);
    CHECK(!cl[0].active);
    st = sta_stats(a);
    CHECK_EQ(st.leave_start, 1);
    CHECK_EQ(st.leave_cut, 0);
    /* the station runs on: with the transmitter on it joins again */
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 10000));
    CHECK_EQ(EV(a, ASSOCIATED), 2);
    CHECK_EQ(fart_mac_get_clients(h->m, cl, 2), 1);
    CHECK(cl[0].active);
    CHECK_EQ(a->ntx[FART_FT_LEAVE], 3);
    net_free(&n);
    fart_keydb_free(&db);

    /* the transmitter goes off before a copy left: none goes out later */
    closed_net(&n, &db, &h, &a);
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 5000));
    CHECK_EQ(fart_mac_leave(a->m), 0);
    fart_mac_set_tx_enable(a->m, false);
    CHECK(!fart_mac_leaving(a->m));
    CHECK_EQ(sta_stats(a).leave_cut, 1);
    net_run(&n, 2000);
    fart_mac_set_tx_enable(a->m, true);
    net_run(&n, 500);
    CHECK_EQ(a->ntx[FART_FT_LEAVE], 0);
    CHECK_EQ(EV(h, CLIENT_LEFT), 0);
    net_free(&n);
    fart_keydb_free(&db);

    /* on again before the end: the rest is given up, and the next
     * association is not ended by a late copy */
    closed_net(&n, &db, &h, &a);
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 5000));
    CHECK_EQ(fart_mac_leave(a->m), 0);
    while (a->ntx[FART_FT_LEAVE] < 1 && fart_mac_leaving(a->m))
        net_step(&n);
    CHECK_EQ(a->ntx[FART_FT_LEAVE], 1);
    fart_mac_leave_end(a->m);
    CHECK(!fart_mac_leaving(a->m));
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 10000));
    net_run(&n, 3000);
    CHECK(a->ntx[FART_FT_LEAVE] <= 2); /* at most the one on air */
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_ASSOCIATED);
    CHECK_EQ(fart_mac_get_clients(h->m, cl, 2), 1);
    CHECK(cl[0].active);
    CHECK_EQ(sta_stats(a).leave_cut, 1);
    net_free(&n);
    fart_keydb_free(&db);

    /* shutdown during the copies: the copies of shutdown go out */
    closed_net(&n, &db, &h, &a);
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 5000));
    CHECK_EQ(fart_mac_leave(a->m), 0);
    CHECK_EQ(fart_mac_shutdown(a->m), 0);
    CHECK(fart_mac_leaving(a->m));
    net_run(&n, 2000);
    CHECK(!fart_mac_leaving(a->m));
    CHECK(fart_mac_idle(a->m));
    CHECK(a->ntx[FART_FT_LEAVE] >= 3);
    CHECK_EQ(EV(h, CLIENT_LEFT), 1);
    net_free(&n);
    fart_keydb_free(&db);
}

static void two_nets(struct net *n, const char *want, bool sign2,
                     const struct fart_keydb *cdb, uint8_t cauth)
{
    struct fart_mac_config h1 = hs_cfg(FART_MAC_AUTH_OFF);
    struct fart_mac_config h2 = hs_cfg(FART_MAC_AUTH_OFF);
    struct fart_mac_config c = cl_cfg(2, "TESTA", cauth);

    h1.net_name = "NET-A";
    h2.addr = 5;
    h2.callsign = "TESTB";
    h2.net_name = "NET-B";
    h2.auth_sign = sign2;
    h2.seed = 77;
    c.auth_sign = false;
    c.net_want = want;
    c.join_request = FART_REQ_IPV4;
    memset(n, 0, sizeof(*n));
    net_add(n, &h1, NULL);
    net_add(n, &h2, NULL);
    net_add(n, &c, cdb);
}

static fart_addr_t joined(struct net *n, unsigned ms)
{
    struct sta *c = &n->s[2];

    return net_until_state(n, c, FART_ASSOC_ASSOCIATED, ms)
               ? sta_assoc(c).hotspot : FART_ADDR_NONE;
}

static void test_network_by_name(void)
{
    struct fart_mac_network nw[4];
    struct net n;

    /* NET-A is better heard, the client wants NET-B */
    two_nets(&n, "NET-B", false, NULL, FART_MAC_AUTH_OFF);
    n.snr[0][2] = 30.0f;
    CHECK_EQ(joined(&n, 10000), 5);
    CHECK(strcmp(sta_assoc(&n.s[2]).net_name, "NET-B") == 0);
    CHECK(strcmp(sta_assoc(&n.s[2]).want, "NET-B") == 0);
    CHECK(!sta_assoc(&n.s[2]).want_any);
    net_run(&n, 3000);
    size_t k = fart_mac_get_networks(n.s[2].m, nw, 4);
    CHECK_EQ(k, 2);
    for (size_t i = 0; i < k && i < 4; i++) {
        CHECK_EQ(nw[i].selected, nw[i].addr == 5);
        CHECK(strcmp(nw[i].net_name, nw[i].addr == 5 ? "NET-B" : "NET-A") == 0);
        CHECK(strcmp(nw[i].callsign, nw[i].addr == 5 ? "TESTB" : "TESTH") == 0);
        CHECK_EQ(nw[i].offer, FART_REQ_IPV4 | FART_REQ_IPV6 |
                              FART_REQ_DTN_IPN | FART_REQ_DTN_EID);
        CHECK(!nw[i].closed);
    }
    /* a hotspot keeps the table too, and selects nothing */
    CHECK_EQ(fart_mac_get_networks(n.s[0].m, nw, 4), 1);
    CHECK_EQ(nw[0].addr, 5);
    CHECK(!nw[0].selected);

    /* the wish changes at run time: the client leaves NET-B with its
     * LEAVE frames, so that hotspot ends the lease at once, and joins the
     * other network after them */
    int leave = n.s[2].ntx[FART_FT_LEAVE];
    CHECK_EQ(fart_mac_set_network(n.s[2].m, "NET-A"), 0);
    CHECK_EQ(sta_assoc(&n.s[2]).state, FART_ASSOC_SCAN);
    CHECK_EQ(n.s[2].ev[FART_MAC_EV_DISASSOCIATED], 1);
    CHECK_EQ(joined(&n, 10000), 1);
    CHECK_EQ(n.s[2].ntx[FART_FT_LEAVE], leave + 3);
    CHECK_EQ(n.s[1].ev[FART_MAC_EV_CLIENT_LEFT], 1);
    CHECK_EQ(n.s[0].ev[FART_MAC_EV_CLIENT_LEFT], 0);
    /* any keeps the network it has */
    CHECK_EQ(fart_mac_set_network(n.s[2].m, NULL), 0);
    CHECK_EQ(sta_assoc(&n.s[2]).state, FART_ASSOC_ASSOCIATED);
    CHECK(sta_assoc(&n.s[2]).want_any);
    char longname[FART_NET_NAME_MAX + 2];
    memset(longname, 'X', sizeof(longname) - 1);
    longname[sizeof(longname) - 1] = '\0';
    CHECK_EQ(fart_mac_set_network(n.s[2].m, longname), -1);
    CHECK_EQ(fart_mac_set_network(n.s[2].m, "NET A"), -1);
    net_free(&n);

    /* a name that nobody sends: the client keeps scanning */
    two_nets(&n, "NET-C", false, NULL, FART_MAC_AUTH_OFF);
    CHECK_EQ(joined(&n, 10000), FART_ADDR_NONE);
    CHECK_EQ(sta_stats(&n.s[2]).tx_join, 0);
    net_free(&n);
}

static void test_network_best(void)
{
    static const char *const cs[] = { NULL, "TESTB" };
    struct fart_keydb db;
    struct fart_keypair kp;
    struct net n;

    /* any: the higher SNR wins ... */
    two_nets(&n, NULL, false, NULL, FART_MAC_AUTH_OFF);
    n.snr[1][2] = 25.0f;
    CHECK_EQ(joined(&n, 10000), 5);
    CHECK(sta_assoc(&n.s[2]).want_any);
    net_free(&n);
    /* ... with the same SNR the lower address */
    two_nets(&n, NULL, false, NULL, FART_MAC_AUTH_OFF);
    CHECK_EQ(joined(&n, 10000), 1);
    net_free(&n);
    /* ... a network that offers all of the request before the SNR */
    two_nets(&n, NULL, false, NULL, FART_MAC_AUTH_OFF);
    n.snr[1][2] = 25.0f;
    fart_mac_destroy(n.s[1].m);
    {
        struct fart_mac_config h2 = hs_cfg(FART_MAC_AUTH_OFF);
        h2.addr = 5;
        h2.callsign = "TESTB";
        h2.seed = 77;
        h2.pool.ipv4_count = 0; /* no IPv4 for the client */
        n.s[1].m = fart_mac_create(&h2, &rig_ops, &n.s[1]);
    }
    CHECK_EQ(joined(&n, 10000), 1);
    net_free(&n);

    /* a verified key with the hotspot mark before the SNR: the client
     * knows the key of H2 (station 1) as a hotspot key */
    fart_keydb_init(&db);
    rig_key(&kp, 1);
    fart_keydb_add(&db, cs[1], kp.pub, FART_KEY_FLAG_HOTSPOT);
    two_nets(&n, NULL, true, &db, FART_MAC_AUTH_IF_KNOWN);
    n.snr[0][2] = 30.0f;
    CHECK_EQ(joined(&n, 10000), 5);
    CHECK_EQ(sta_assoc(&n.s[2]).hotspot_auth, FART_AUTH_VERIFIED);
    struct fart_mac_network nw[4];
    size_t k = fart_mac_get_networks(n.s[2].m, nw, 4);
    for (size_t i = 0; i < k && i < 4; i++)
        CHECK_EQ(nw[i].key_hotspot, nw[i].addr == 5);
    net_free(&n);
    fart_keydb_free(&db);
}

/* The better network refuses the client: it tries the other one and
 * skips the first for NET_REJECT_HOLD_S. */
static void test_network_skip_rejected(void)
{
    struct fart_mac_network nw[4];
    struct net n;

    two_nets(&n, NULL, false, NULL, FART_MAC_AUTH_OFF);
    n.snr[0][2] = 30.0f;
    /* H1 is closed and does not know the client */
    fart_mac_destroy(n.s[0].m);
    {
        struct fart_mac_config h1 = hs_cfg(FART_MAC_AUTH_REQUIRE);
        h1.net_name = "NET-A";
        n.s[0].m = fart_mac_create(&h1, &rig_ops, &n.s[0]);
    }
    CHECK_EQ(joined(&n, 15000), 5);
    CHECK_EQ(sta_stats(&n.s[2]).rx_reject, 1);
    size_t k = fart_mac_get_networks(n.s[2].m, nw, 4);
    CHECK_EQ(k, 2);
    for (size_t i = 0; i < k && i < 4; i++) {
        if (nw[i].addr != 1)
            continue;
        CHECK(nw[i].closed);
        CHECK_EQ(nw[i].reject_reason, FART_REJECT_NOT_SIGNED);
    }
    net_free(&n);
}

/* The hotspot gets another IPv6 pool at run time (a prefix that the
 * upstream network delegated): new epoch, the clients join again, keep
 * their slot and IPv4 address, and get the prefix of the new pool. */
static void test_pool6_change(void)
{
    static const uint8_t p2[16] = { 0x20, 0x01, 0x0d, 0xb8, 0x74, 0x00, 0, 0xff };
    static const uint8_t a2[16] = { 0x20, 0x01, 0x0d, 0xb8, 0x74, 0x00, 0, 2 };
    struct fart_mac_config hc = hs_cfg(FART_MAC_AUTH_OFF);
    struct fart_mac_config ac = cl_cfg(2, "TESTA", FART_MAC_AUTH_OFF);
    struct fart_mac_config bc = cl_cfg(3, "TESTB", FART_MAC_AUTH_OFF);
    struct fart_mac_client cl[4];
    struct net n;

    memset(&n, 0, sizeof(n));
    struct sta *h = net_add(&n, &hc, NULL);
    struct sta *a = net_add(&n, &ac, NULL);
    struct sta *b = net_add(&n, &bc, NULL);
    n.cut[0][1] = true; /* B joins first: slot 0; then A: slot 1 */
    CHECK(net_until_state(&n, b, FART_ASSOC_ASSOCIATED, 5000));
    n.cut[0][1] = false;
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 5000));
    CHECK_EQ(sta_assoc(a).ipv6[3], 0x73);
    CHECK_EQ(sta_assoc(a).ipv6[7], 2);
    CHECK_EQ(sta_assoc(a).ipv4[3], 11);

    /* not on a client, not with bad lengths */
    CHECK_EQ(fart_mac_set_pool6(a->m, p2, 56, 64), -1);
    CHECK_EQ(fart_mac_set_pool6(h->m, p2, 64, 64), -1);
    CHECK_EQ(fart_mac_set_pool6(h->m, p2, 56, 129), -1);
    CHECK_EQ(fart_mac_set_pool6(h->m, NULL, 56, 64), -1);
    CHECK_EQ(EV(a, DISASSOCIATED), 0);

    /* 2001:db8:7400:ff::/56: the bits behind the /56 do not count */
    CHECK_EQ(fart_mac_set_pool6(h->m, p2, 56, 64), 0);
    CHECK_EQ(fart_mac_get_clients(h->m, cl, 4), 2);
    CHECK(cl[1].has_ipv6 && memcmp(cl[1].ipv6, a2, 16) == 0);
    net_run(&n, 6000);
    CHECK_EQ(EV(a, DISASSOCIATED), 1);
    CHECK_EQ(EV(b, DISASSOCIATED), 1);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_ASSOCIATED);
    CHECK_EQ(sta_assoc(b).state, FART_ASSOC_ASSOCIATED);
    CHECK(sta_assoc(a).has_ipv6 && memcmp(sta_assoc(a).ipv6, a2, 16) == 0);
    CHECK_EQ(sta_assoc(a).ipv6_len, 64);
    CHECK_EQ(sta_assoc(a).ipv6_net_len, 56);
    CHECK_EQ(sta_assoc(b).ipv6[7], 1);
    CHECK_EQ(sta_assoc(a).ipv4[3], 11); /* the slot stayed */
    CHECK_EQ(sta_assoc(b).ipv4[3], 10);

    /* a /63 has one client prefix: slot 0 keeps IPv6, slot 1 has none */
    CHECK_EQ(fart_mac_set_pool6(h->m, p2, 63, 64), 0);
    net_run(&n, 6000);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_ASSOCIATED);
    CHECK(sta_assoc(b).has_ipv6);
    CHECK(!sta_assoc(a).has_ipv6);
    CHECK_EQ(sta_assoc(a).ipv4[3], 11);

    /* no pool: the BEACON does not offer IPv6 any more */
    CHECK_EQ(fart_mac_set_pool6(h->m, NULL, 0, 0), 0);
    net_run(&n, 6000);
    CHECK_EQ(sta_assoc(b).state, FART_ASSOC_ASSOCIATED);
    CHECK(!sta_assoc(b).has_ipv6);
    CHECK_EQ(sta_assoc(b).offer & FART_REQ_IPV6, 0);
    net_free(&n);
}

static void test_reject_rate_limit(void)
{
    struct fart_keydb db;
    struct net n;
    struct sta *h, *a;
    uint8_t f[256];

    closed_net(&n, &db, &h, &a);
    n.cut[0][1] = true; /* keep the client quiet */
    net_run(&n, 1000);
    /* 40 JOIN frames without signature in one second, each from another
     * address */
    for (int i = 0; i < 40; i++) {
        struct fart_frame_hdr hd = { .version = FART_MAC_VERSION,
            .type = FART_FT_JOIN, .network_id = NET, .dst = 1,
            .src = (fart_addr_t)(100 + i) };
        size_t len = fart_frame_build_hello(f, sizeof(f), &hd, 7);
        fart_tlv_put(f, sizeof(f), &len, FART_TLV_CALLSIGN,
                     (const uint8_t *)"TESTX", 5);
        fart_tlv_put(f, sizeof(f), &len, FART_TLV_NONCE,
                     (const uint8_t *)"12345678", 8);
        fart_mac_rx(h->m, f, len, n.now, -40.0f, 20.0f);
        net_run(&n, 25);
    }
    net_run(&n, 1000);
    struct fart_mac_stats s = sta_stats(h);
    /* the hotspot is deaf while it sends a REJECT: a JOIN can be lost */
    CHECK(s.rx_join >= 36 && s.rx_join <= 40);
    CHECK(s.tx_reject >= 4 && s.tx_reject <= 5); /* burst 4 + refill */
    CHECK_EQ(s.tx_reject + s.join_rate_limited, s.rx_join);
    CHECK_EQ(EV(h, JOIN_REJECTED), s.rx_join);
    CHECK_EQ(fart_mac_get_clients(h->m, NULL, 0), 0);
    /* the JOIN had no CHALLENGE TLV: bad request */
    CHECK_EQ(h->last[FART_FT_REJECT][14 + 7 + 10 + 2],
             FART_REJECT_BAD_REQUEST);
    /* the budget comes back: 2 s later one more REJECT is possible */
    net_run(&n, 2500);
    fart_mac_rx(h->m, f, 14 + 7 + 10, n.now, -40.0f, 20.0f);
    net_run(&n, 500);
    CHECK_EQ(sta_stats(h).tx_reject, s.tx_reject + 1);
    /* a real client is still served */
    n.cut[0][1] = false;
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 8000));
    net_free(&n);
    fart_keydb_free(&db);
}

/* A JOIN that gets no answer is sent again with a growing wait. */
static void test_join_retry_backoff(void)
{
    struct fart_keydb db;
    struct net n;
    struct sta *h, *a;

    closed_net(&n, &db, &h, &a);
    n.cut[1][0] = true; /* the hotspot does not hear the client */
    net_run(&n, 30000);
    /* timeout 3 s + wait 1, 2, 4, 8 ... s (each +/- 50 %): 30 s give
     * 3 to 6 JOIN frames, not one per BEACON */
    uint64_t j = sta_stats(a).tx_join;
    CHECK(j >= 3 && j <= 6);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_JOINING);
    CHECK_EQ(sta_assoc(a).join_attempts, j);
    CHECK_EQ(sta_stats(h).rx_join, 0);
    n.cut[1][0] = false;
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 40000));
    net_free(&n);
    fart_keydb_free(&db);
}

/* A station that repeats DATA to the hotspot gets no ACK, so it is not
 * in the order of the channel access, neither in its own view nor in that
 * of the hotspot and of the other client. X is a peer that does not know
 * the key of the hotspot: the BEACON does not pass its policy, so the
 * hotspot is a station it has not heard, to which a peer sends. With different views
 * its frames in the open slot met the own slots of the others: a few
 * percent of the JOIN and ACCEPT frames of A were lost, and with a short
 * lease two in a row ended the association of A. */
static void test_rejected_client_keeps_out(void)
{
    static const char *const own[] = { NULL, NULL, NULL, "TESTX" };
    struct fart_mac_config hc = hs_cfg(FART_MAC_AUTH_REQUIRE);
    struct fart_mac_config ac = cl_cfg(2, "TESTA", FART_MAC_AUTH_REQUIRE);
    struct fart_mac_config xc = rig_cfg(FART_MAC_ROLE_PEER, 4, "TESTX",
                                        FART_MAC_AUTH_REQUIRE, true);
    struct fart_keydb db, dbx;
    struct net n;
    uint8_t msdu[84] = { 0 };

    hc.lease_time_s = 12;
    memset(&n, 0, sizeof(n));
    rig_db(&db, CS, 3);
    rig_db(&dbx, own, 4);
    struct sta *h = net_add(&n, &hc, &db);
    struct sta *a = net_add(&n, &ac, &db);
    net_add(&n, &(struct fart_mac_config){ 0 }, NULL); /* index 2 unused */
    struct sta *x = net_add(&n, &xc, &dbx);
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 6000));
    net_run(&n, 1000);
    CHECK_EQ(fart_mac_get_neighbours(x->m, NULL, 0), 0);
    struct fart_mac_stats a0 = sta_stats(a);
    int hc0 = h->ncollided, ac0 = a->ncollided;

    /* A and the hotspot exchange DATA, X sends DATA to the hotspot: four
     * MSDUs per second each, 120 s */
    for (unsigned ms = 0; ms < 120000; ms++) {
        if (ms % 250 == 0)
            fart_mac_send(a->m, 1, FART_PT_TEST, msdu, sizeof(msdu));
        if (ms % 250 == 97)
            fart_mac_send(h->m, 2, FART_PT_TEST, msdu, sizeof(msdu));
        if (ms % 250 == 181)
            fart_mac_send(x->m, 1, FART_PT_TEST, msdu, sizeof(msdu));
        net_step(&n);
    }
    struct fart_mac_stats as = sta_stats(a);
    CHECK(sta_stats(x).tx_data > 1000);
    CHECK_EQ(sta_stats(x).rx_ack, 0);
    CHECK_EQ(h->ncollided - hc0, 0);
    CHECK_EQ(a->ncollided - ac0, 0);
    /* every renewal took one JOIN and one ACCEPT */
    CHECK(as.tx_join - a0.tx_join >= 19);
    CHECK_EQ(as.rx_accept - a0.rx_accept, as.tx_join - a0.tx_join);
    CHECK_EQ(as.lease_expired, 0);
    CHECK_EQ(EV(a, DISASSOCIATED), 0);
    net_free(&n);
    fart_keydb_free(&db);
    fart_keydb_free(&dbx);
}

/* A HELLO with our node address and a higher UID makes a station with
 * an automatic address move. In a closed network only a HELLO that
 * passes the policy can do that. */
static void test_forged_address_conflict(void)
{
    struct fart_mac_config c = rig_cfg(FART_MAC_ROLE_PEER, FART_ADDR_NONE,
                                       "TESTA", FART_MAC_AUTH_REQUIRE, true);
    struct fart_keydb db;
    struct net n;
    uint8_t f[256];

    memset(&n, 0, sizeof(n));
    rig_db(&db, CS, 3);
    net_add(&n, &(struct fart_mac_config){ 0 }, NULL);
    struct sta *a = net_add(&n, &c, &db);
    net_run(&n, 100);
    fart_addr_t addr = fart_mac_get_addr(a->m);
    struct fart_frame_hdr hd = { .version = FART_MAC_VERSION,
        .type = FART_FT_HELLO, .network_id = NET,
        .dst = FART_ADDR_BROADCAST, .src = addr };
    size_t len = fart_frame_build_hello(f, sizeof(f), &hd, 0xFFFFFFFFu);
    fart_tlv_put(f, sizeof(f), &len, FART_TLV_CALLSIGN,
                 (const uint8_t *)"TESTB", 5);
    fart_mac_rx(a->m, f, len, n.now, -40.0f, 20.0f);
    CHECK_EQ(EV(a, ADDR_CONFLICT), 1);
    CHECK_EQ(EV(a, ADDR_CHANGED), 0);
    CHECK_EQ(fart_mac_get_addr(a->m), addr);
    CHECK_EQ(sta_stats(a).auth_drop, 1);
    net_free(&n);

    /* without a policy the same frame moves the station */
    c.auth_mode = FART_MAC_AUTH_OFF;
    memset(&n, 0, sizeof(n));
    net_add(&n, &(struct fart_mac_config){ 0 }, NULL);
    a = net_add(&n, &c, &db);
    net_run(&n, 100);
    addr = fart_mac_get_addr(a->m);
    fart_put16(f + 6, addr);
    fart_mac_rx(a->m, f, len, n.now, -40.0f, 20.0f);
    CHECK_EQ(EV(a, ADDR_CHANGED), 1);
    CHECK(fart_mac_get_addr(a->m) != addr);
    net_free(&n);
    fart_keydb_free(&db);
}

int main(void)
{
    RUN(test_auth_tlv_codec);
    RUN(test_config_check);
    RUN(test_signed_hello_require);
    RUN(test_verify_if_known);
    RUN(test_hello_replay_and_tamper);
    RUN(test_callsign_field_signed);
    RUN(test_counter_and_clock);
    RUN(test_join_accept);
    RUN(test_reject_unknown_key);
    RUN(test_reject_forged);
    RUN(test_join_replay);
    RUN(test_join_stale_challenge);
    RUN(test_lease_renew_and_expiry);
    RUN(test_leave);
    RUN(test_link_off_leave);
    RUN(test_hotspot_restart);
    RUN(test_fake_hotspot);
    RUN(test_open_hotspot_and_pool);
    RUN(test_pool6_change);
    RUN(test_dtn_name);
    RUN(test_dns_and_uplink);
    RUN(test_network_by_name);
    RUN(test_network_best);
    RUN(test_network_skip_rejected);
    RUN(test_reject_rate_limit);
    RUN(test_join_retry_backoff);
    RUN(test_rejected_client_keeps_out);
    RUN(test_forged_address_conflict);
    TEST_END();
}
