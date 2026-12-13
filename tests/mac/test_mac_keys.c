/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Strangers and the public key on request: stations that do not know
 * each other's key (hotspot_rig.h, real Ed25519 signatures), the
 * operator who accepts a key, a hotspot and a client it does not know,
 * and the replay state across a restart.
 *
 *   station 0  TESTH  address 1
 *   station 1  TESTA  address 2
 *   station 2         address 3
 */
#include <string.h>

#include "hotspot_rig.h"
#include "test_util.h"

#define EV(s, e) ((s)->ev[FART_MAC_EV_##e])

static void db_add(struct fart_keydb *db, const char *callsign, int idx,
                   uint32_t flags)
{
    struct fart_keypair kp;

    rig_key(&kp, idx);
    CHECK_EQ(fart_keydb_add(db, callsign, kp.pub, flags), 0);
}

static size_t strangers(const struct sta *s, struct fart_mac_stranger *out)
{
    return fart_mac_get_strangers(s->m, out, FART_MAC_STRANGERS_MAX);
}

static size_t neighbours(const struct sta *s)
{
    return fart_mac_get_neighbours(s->m, NULL, 0);
}

static bool has_tlv(const struct sta *s, uint8_t ft, uint8_t tlv)
{
    const uint8_t *v;
    size_t vl;

    return s->last_len[ft] > FART_HELLO_HDR_LEN &&
           fart_mac_tlv_find(s->last[ft] + FART_HELLO_HDR_LEN,
                             s->last_len[ft] - FART_HELLO_HDR_LEN, tlv, &v,
                             &vl) == 0;
}

/* Two peers with the policy "require" and empty databases: no link, each
 * is a stranger with a public key for the other. One operator accepts,
 * then the other: the link is there. */
static void test_peer_tofu(void)
{
    struct fart_mac_config c0 = rig_cfg(FART_MAC_ROLE_PEER, 1, "TESTH",
                                        FART_MAC_AUTH_REQUIRE, true);
    struct fart_mac_config c1 = rig_cfg(FART_MAC_ROLE_PEER, 2, "TESTA",
                                        FART_MAC_AUTH_REQUIRE, true);
    struct fart_mac_stranger sx[FART_MAC_STRANGERS_MAX];
    struct fart_mac_neighbour nb[4];
    struct fart_keydb db0, db1;
    struct net n;
    uint8_t msdu[40] = { 1, 2, 3 };

    memset(&n, 0, sizeof(n));
    fart_keydb_init(&db0);
    fart_keydb_init(&db1);
    struct sta *p0 = net_add_enroll(&n, &c0, &db0);
    struct sta *p1 = net_add_enroll(&n, &c1, &db1);
    net_run(&n, 8000);

    /* nobody is a neighbour, DATA is dropped */
    CHECK_EQ(neighbours(p0), 0);
    CHECK_EQ(neighbours(p1), 0);
    CHECK_EQ(fart_mac_send(p1->m, 1, FART_PT_TEST, msdu, sizeof(msdu)), 0);
    net_run(&n, 3000);
    CHECK_EQ(p0->ndel, 0);
    CHECK(sta_stats(p0).rx_not_partner >= 1);

    /* each has the other as a stranger, with its key and callsign */
    CHECK_EQ(strangers(p0, sx), 1);
    CHECK_EQ(sx[0].addr, 2);
    CHECK_EQ(sx[0].why, FART_STRANGER_UNKNOWN_KEY);
    CHECK(!sx[0].passes && !sx[0].key_changed && !sx[0].is_hotspot);
    CHECK(strcmp(sx[0].callsign, "TESTA") == 0);
    CHECK(sx[0].has_pub);
    CHECK(memcmp(sx[0].pub, p1->kp.pub, 32) == 0);
    CHECK(sx[0].asked_key); /* and it asked for ours: it does not know us */
    CHECK_EQ(strangers(p1, sx), 1);
    CHECK(sx[0].has_pub && memcmp(sx[0].pub, p0->kp.pub, 32) == 0);
    CHECK(EV(p0, STRANGER) >= 2); /* new, then its key */
    /* one request and one answer each were enough */
    CHECK_EQ(sta_stats(p0).key_req_tx, 1);
    CHECK_EQ(sta_stats(p0).pubkey_tx, 1);
    CHECK_EQ(sta_stats(p0).pubkey_rx, 1);
    CHECK_EQ(sta_stats(p1).key_req_rx, 1);
    /* the frames after that carry neither TLV */
    net_run(&n, 5000);
    CHECK(!has_tlv(p0, FART_FT_HELLO, FART_TLV_PUBKEY));
    CHECK(!has_tlv(p0, FART_FT_HELLO, FART_TLV_KEY_REQUEST));
    CHECK_EQ(sta_stats(p0).pubkey_tx, 1);
    /* a station with "require" says so */
    CHECK_EQ(p0->last_len[FART_FT_HELLO], 14 + 7 + 3 + 8 + 4 + 83);

    /* the operator of station 0 accepts TESTA */
    CHECK_EQ(fart_keydb_add(&db0, "TESTA", p1->kp.pub, 0), 0);
    fart_mac_auth_keys_changed(p0->m);
    net_run(&n, 5000);
    CHECK_EQ(strangers(p0, sx), 0);
    CHECK_EQ(fart_mac_get_neighbours(p0->m, nb, 4), 1);
    CHECK_EQ(nb[0].auth, FART_AUTH_VERIFIED);
    CHECK(nb[0].caps & FART_CAP_AUTH_REQ);
    /* one way only: station 1 still refuses station 0 */
    CHECK_EQ(neighbours(p1), 0);
    CHECK_EQ(fart_mac_send(p1->m, 1, FART_PT_TEST, msdu, sizeof(msdu)), 0);
    net_run(&n, 500);
    CHECK_EQ(p0->ndel, 1); /* 0 takes the DATA of 1 ... */
    CHECK_EQ(fart_mac_send(p0->m, 2, FART_PT_TEST, msdu, sizeof(msdu)), 0);
    net_run(&n, 3000);
    CHECK_EQ(p1->ndel, 0); /* ... 1 does not take the DATA of 0 */

    /* the operator of station 1 accepts TESTH */
    CHECK_EQ(fart_keydb_add(&db1, "TESTH", p0->kp.pub, 0), 0);
    fart_mac_auth_keys_changed(p1->m);
    net_run(&n, 5000);
    CHECK_EQ(neighbours(p1), 1);
    CHECK_EQ(fart_mac_send(p0->m, 2, FART_PT_TEST, msdu, sizeof(msdu)), 0);
    net_run(&n, 500);
    CHECK_EQ(p1->ndel, 1);
    net_free(&n);
    fart_keydb_free(&db0);
    fart_keydb_free(&db1);
}

/* The operator confirms a key and does not wait for the next periodic
 * HELLO of that station (10 s here): the station that confirms asks for
 * the key once more, and the HELLO that answers is verified. */
static void test_trust_is_fast(void)
{
    struct fart_mac_config c0 = rig_cfg(FART_MAC_ROLE_PEER, 1, "TESTH",
                                        FART_MAC_AUTH_REQUIRE, true);
    struct fart_mac_config c1 = rig_cfg(FART_MAC_ROLE_PEER, 2, "TESTA",
                                        FART_MAC_AUTH_REQUIRE, true);
    struct fart_keydb db0, db1;
    struct net n;
    int fast = 0;

    c0.hello_interval_ms = 10000;
    c1.hello_interval_ms = 10000;
    for (int round = 0; round < 4; round++) {
        memset(&n, 0, sizeof(n));
        fart_keydb_init(&db0);
        fart_keydb_init(&db1);
        c0.seed = 50u + (unsigned)round;
        c1.seed = 90u + (unsigned)round;
        struct sta *p0 = net_add_enroll(&n, &c0, &db0);
        struct sta *p1 = net_add_enroll(&n, &c1, &db1);
        net_run(&n, 30000 + 1700u * (unsigned)round);
        CHECK_EQ(neighbours(p0), 0);
        CHECK_EQ(fart_keydb_add(&db0, "TESTA", p1->kp.pub, 0), 0);
        fart_mac_auth_keys_changed(p0->m);
        CHECK_EQ(fart_keydb_add(&db1, "TESTH", p0->kp.pub, 0), 0);
        fart_mac_auth_keys_changed(p1->m);
        /* request within 1 s, answer within 1 s more, and the airtime */
        net_run(&n, 2500);
        fast += neighbours(p0) == 1 && neighbours(p1) == 1;
        net_free(&n);
        fart_keydb_free(&db0);
        fart_keydb_free(&db1);
    }
    /* Without the request a HELLO of both sides falls into 2.5 s of a
     * 10 s interval once in sixteen rounds. */
    CHECK_EQ(fast, 4);
}

/* What a stranger can not do: show a key that is not its own, and change
 * the callsign of a key that another station showed. */
static void test_stranger_forgery(void)
{
    struct fart_mac_config c0 = rig_cfg(FART_MAC_ROLE_PEER, 1, "TESTH",
                                        FART_MAC_AUTH_REQUIRE, true);
    struct fart_mac_config c1 = rig_cfg(FART_MAC_ROLE_PEER, 2, "TESTA",
                                        FART_MAC_AUTH_REQUIRE, true);
    struct fart_mac_stranger sx[FART_MAC_STRANGERS_MAX];
    struct fart_keydb db0;
    struct net n;
    uint8_t f[512];
    size_t len, k = 0;

    memset(&n, 0, sizeof(n));
    fart_keydb_init(&db0);
    struct sta *p0 = net_add_enroll(&n, &c0, &db0);
    struct sta *p1 = net_add_enroll(&n, &c1, NULL);
    p1->forge = true; /* every signature of station 1 is wrong */
    net_run(&n, 8000);
    /* it showed "its" key, the signature does not fit: no key, and the
     * frames with the key count as bad */
    CHECK(sta_stats(p1).pubkey_tx >= 1);
    CHECK_EQ(sta_stats(p0).pubkey_rx, 0);
    CHECK(sta_stats(p0).auth_bad_sig >= 1);
    size_t ns = strangers(p0, sx);
    for (size_t i = 0; i < ns; i++)
        CHECK(!sx[i].has_pub);

    /* now it signs well and shows the key */
    p1->forge = false;
    net_run(&n, 70000); /* station 0 asks again after a minute */
    ns = strangers(p0, sx);
    for (size_t i = 0; i < ns; i++)
        if (sx[i].has_pub)
            k = i + 1;
    CHECK(k > 0);
    CHECK(strcmp(sx[k - 1].callsign, "TESTA") == 0);

    /* A frame with this key id, another callsign and no valid signature:
     * the entry of the key keeps its callsign. */
    len = p1->last_len[FART_FT_HELLO];
    memcpy(f, p1->last[FART_FT_HELLO], len);
    CHECK(memcmp(f + FART_HELLO_HDR_LEN + 2, "TESTA", 5) == 0);
    memcpy(f + FART_HELLO_HDR_LEN + 2, "TESTX", 5);
    uint64_t bad = sta_stats(p0).auth_bad_sig;
    fart_mac_rx(p0->m, f, len, n.now, -40.0f, 20.0f);
    CHECK_EQ(sta_stats(p0).auth_bad_sig, bad + 1);
    ns = strangers(p0, sx);
    for (size_t i = 0; i < ns; i++)
        if (sx[i].has_pub)
            CHECK(strcmp(sx[i].callsign, "TESTA") == 0);
    net_free(&n);
    fart_keydb_free(&db0);
}

/* A second key for a callsign that has a key: marked, and kept out also
 * with the policy "verify if known". A key without a known callsign
 * passes there as "not verified" and is listed for the operator. */
static void test_key_changed(void)
{
    struct fart_mac_config c0 = rig_cfg(FART_MAC_ROLE_PEER, 1, "TESTH",
                                        FART_MAC_AUTH_IF_KNOWN, true);
    struct fart_mac_config c1 = rig_cfg(FART_MAC_ROLE_PEER, 2, "TESTA",
                                        FART_MAC_AUTH_OFF, true);
    struct fart_mac_config c2 = rig_cfg(FART_MAC_ROLE_PEER, 3, "TESTB",
                                        FART_MAC_AUTH_OFF, true);
    struct fart_mac_stranger sx[FART_MAC_STRANGERS_MAX];
    struct fart_mac_neighbour nb[4];
    struct fart_keydb db0;
    struct net n;
    int seen = 0;

    memset(&n, 0, sizeof(n));
    fart_keydb_init(&db0);
    db_add(&db0, "TESTA", 5, 0); /* TESTA is known with another key */
    struct sta *p0 = net_add_enroll(&n, &c0, &db0);
    net_add_enroll(&n, &c1, NULL);
    net_add_enroll(&n, &c2, NULL);
    net_run(&n, 8000);
    /* TESTB is a neighbour, not verified; TESTA is not */
    CHECK_EQ(fart_mac_get_neighbours(p0->m, nb, 4), 1);
    CHECK_EQ(nb[0].addr, 3);
    CHECK_EQ(nb[0].auth, FART_AUTH_UNKNOWN_KEY);
    size_t ns = strangers(p0, sx);
    CHECK_EQ(ns, 2);
    for (size_t i = 0; i < ns; i++) {
        CHECK_EQ(sx[i].why, FART_STRANGER_UNKNOWN_KEY);
        CHECK(sx[i].has_pub);
        if (sx[i].addr == 2) {
            CHECK(sx[i].key_changed && !sx[i].passes);
            seen |= 1;
        } else {
            CHECK(!sx[i].key_changed && sx[i].passes);
            seen |= 2;
        }
    }
    CHECK_EQ(seen, 3);
    net_free(&n);
    fart_keydb_free(&db0);
}

/* Stations that are kept out for other reasons are listed with the
 * reason, and nobody asks them for a key. */
static void test_stranger_reasons(void)
{
    struct fart_mac_config c0 = rig_cfg(FART_MAC_ROLE_PEER, 1, "TESTH",
                                        FART_MAC_AUTH_REQUIRE, true);
    struct fart_mac_config c1 = rig_cfg(FART_MAC_ROLE_PEER, 2, "TESTA",
                                        FART_MAC_AUTH_OFF, false);
    struct fart_mac_config c2 = rig_cfg(FART_MAC_ROLE_PEER, 3, "TESTB",
                                        FART_MAC_AUTH_OFF, true);
    struct fart_mac_stranger sx[FART_MAC_STRANGERS_MAX];
    struct fart_keydb db0;
    struct net n;
    int seen = 0;

    memset(&n, 0, sizeof(n));
    fart_keydb_init(&db0);
    db_add(&db0, "TESTB", 2, FART_KEY_FLAG_DENY);
    struct sta *p0 = net_add_enroll(&n, &c0, &db0);
    net_add_enroll(&n, &c1, NULL); /* does not sign */
    net_add_enroll(&n, &c2, NULL); /* denied */
    net_run(&n, 8000);
    CHECK_EQ(neighbours(p0), 0);
    size_t ns = strangers(p0, sx);
    CHECK_EQ(ns, 2);
    for (size_t i = 0; i < ns; i++) {
        if (sx[i].addr == 2) {
            CHECK_EQ(sx[i].why, FART_STRANGER_UNSIGNED);
            CHECK(!sx[i].has_key_id && !sx[i].has_pub);
            CHECK(strcmp(sx[i].callsign, "TESTA") == 0);
            seen |= 1;
        } else {
            CHECK_EQ(sx[i].why, FART_STRANGER_DENIED);
            CHECK(sx[i].has_key_id);
            seen |= 2;
        }
        CHECK(sx[i].frames >= 2);
    }
    CHECK_EQ(seen, 3);
    CHECK_EQ(sta_stats(p0).key_req_tx, 0);
    CHECK_EQ(strcmp(fart_mac_stranger_why_name(FART_STRANGER_DENIED),
                    "denied"), 0);
    net_free(&n);
    fart_keydb_free(&db0);
}

/* A station that never shows its key is asked three times, then once a
 * minute. A station that does not ask (enroll off) lists the stranger
 * without a key. */
static void test_request_limit(void)
{
    struct fart_mac_config c0 = rig_cfg(FART_MAC_ROLE_PEER, 1, "TESTH",
                                        FART_MAC_AUTH_REQUIRE, true);
    struct fart_mac_config c1 = rig_cfg(FART_MAC_ROLE_PEER, 2, "TESTA",
                                        FART_MAC_AUTH_REQUIRE, true);
    struct fart_mac_stranger sx[FART_MAC_STRANGERS_MAX];
    struct fart_keydb db0;
    struct net n;

    memset(&n, 0, sizeof(n));
    fart_keydb_init(&db0);
    struct sta *p0 = net_add_enroll(&n, &c0, &db0);
    struct sta *p1 = net_add(&n, &c1, &db0); /* no public key to show */
    net_run(&n, 30000);
    CHECK_EQ(sta_stats(p0).key_req_tx, 3);
    CHECK_EQ(sta_stats(p1).pubkey_tx, 0);
    CHECK_EQ(sta_stats(p1).key_req_tx, 0);
    CHECK_EQ(strangers(p1, sx), 1);
    CHECK(sx[0].has_key_id && !sx[0].has_pub);
    net_run(&n, 120000);
    CHECK(sta_stats(p0).key_req_tx >= 4 && sta_stats(p0).key_req_tx <= 6);
    net_free(&n);
    fart_keydb_free(&db0);
}

/* A key that the station heard before (the daemon has it in its file):
 * the stranger has its public key from the first frame, without a
 * request on the air. */
static void test_heard_key(void)
{
    struct fart_mac_config c0 = rig_cfg(FART_MAC_ROLE_PEER, 1, "TESTH",
                                        FART_MAC_AUTH_REQUIRE, true);
    struct fart_mac_config c1 = rig_cfg(FART_MAC_ROLE_PEER, 2, "TESTA",
                                        FART_MAC_AUTH_OFF, true);
    struct fart_mac_stranger sx[FART_MAC_STRANGERS_MAX];
    struct fart_keydb db0, heard;
    struct net n;

    memset(&n, 0, sizeof(n));
    fart_keydb_init(&db0);
    fart_keydb_init(&heard);
    db_add(&heard, "TESTA", 1, 0);
    struct sta *p0 = net_add_enroll(&n, &c0, &db0);
    p0->heard = &heard;
    net_add_enroll(&n, &c1, NULL);
    net_run(&n, 6000);
    CHECK_EQ(strangers(p0, sx), 1);
    CHECK(sx[0].has_pub);
    CHECK_EQ(sta_stats(p0).key_req_tx, 0);
    CHECK_EQ(neighbours(p0), 0); /* heard is not verified */
    net_free(&n);
    fart_keydb_free(&db0);
    fart_keydb_free(&heard);
}

/* A closed hotspot and a client whose key it does not have: REJECT, the
 * client shows its key, the operator of the hotspot accepts it, and the
 * client is in within the short hold time. The client did the same with
 * the key of the hotspot before. */
static void test_hotspot_enroll(void)
{
    struct fart_mac_config hc = rig_cfg(FART_MAC_ROLE_HOTSPOT, 1, "TESTH",
                                        FART_MAC_AUTH_REQUIRE, true);
    struct fart_mac_config cc = rig_cfg(FART_MAC_ROLE_CLIENT, 2, "TESTA",
                                        FART_MAC_AUTH_REQUIRE, true);
    static const uint8_t ip[4] = { 10, 73, 0, 1 }, first[4] = { 10, 73, 0, 10 };
    struct fart_mac_stranger sx[FART_MAC_STRANGERS_MAX];
    struct fart_keydb dbh, dbc;
    struct net n;

    hc.net_name = "TEST-NET";
    memcpy(hc.ipv4, ip, 4);
    hc.ipv4_prefix = 24;
    memcpy(hc.pool.ipv4_first, first, 4);
    hc.pool.ipv4_count = 20;
    hc.pool.ipv4_prefix = 24;
    cc.join_request = FART_REQ_IPV4;
    memset(&n, 0, sizeof(n));
    fart_keydb_init(&dbh);
    fart_keydb_init(&dbc);
    struct sta *h = net_add_enroll(&n, &hc, &dbh);
    struct sta *c = net_add_enroll(&n, &cc, &dbc);
    net_run(&n, 8000);

    /* the client does not know the hotspot: it does not join, and it has
     * the hotspot as a stranger with a key */
    CHECK_EQ(c->ntx[FART_FT_JOIN], 0);
    CHECK_EQ(strangers(c, sx), 1);
    CHECK(sx[0].is_hotspot && sx[0].has_pub);
    CHECK_EQ(sx[0].why, FART_STRANGER_UNKNOWN_KEY);
    /* the operator of the client accepts the hotspot */
    CHECK_EQ(fart_keydb_add(&dbc, "TESTH", h->kp.pub, FART_KEY_FLAG_HOTSPOT),
             0);
    fart_mac_auth_keys_changed(c->m);
    net_run(&n, 8000);
    CHECK(c->ntx[FART_FT_JOIN] >= 1);
    CHECK_EQ(sta_assoc(c).state, FART_ASSOC_REJECTED);
    CHECK_EQ(sta_assoc(c).reject_reason, FART_REJECT_UNKNOWN_KEY);
    CHECK_EQ(strangers(h, sx), 1);
    CHECK(sx[0].joined && sx[0].has_pub);
    CHECK(strcmp(sx[0].callsign, "TESTA") == 0);
    CHECK(memcmp(sx[0].pub, c->kp.pub, 32) == 0);

    /* three more refusals: the client still asks every 30 s */
    net_run(&n, 100000);
    CHECK(c->ntx[FART_FT_JOIN] >= 3);
    /* the operator of the hotspot accepts the client */
    CHECK_EQ(fart_keydb_add(&dbh, "TESTA", c->kp.pub, 0), 0);
    fart_mac_auth_keys_changed(h->m);
    CHECK(net_until_state(&n, c, FART_ASSOC_ASSOCIATED, 45000));
    CHECK_EQ(strangers(h, sx), 0);
    net_free(&n);
    fart_keydb_free(&dbh);
    fart_keydb_free(&dbc);
}

/* The replay state survives a restart: an old frame of a key that the
 * station heard before the restart is a replay, and the own counter
 * continues above the old one with a clock that went back. */
static void test_replay_state(void)
{
    static const char *const cs[] = { "TESTH", "TESTA" };
    struct fart_mac_config c0 = rig_cfg(FART_MAC_ROLE_PEER, 1, "TESTH",
                                        FART_MAC_AUTH_REQUIRE, true);
    struct fart_mac_config c1 = rig_cfg(FART_MAC_ROLE_PEER, 2, "TESTA",
                                        FART_MAC_AUTH_REQUIRE, true);
    struct fart_mac_auth_ctr ctr[FART_MAC_AUTH_CTR_MAX];
    struct fart_keydb db;
    struct net n;
    uint8_t old[512];
    uint64_t own, own2;
    size_t len, nc;

    memset(&n, 0, sizeof(n));
    rig_db(&db, cs, 2);
    c0.auth_time0_ms = 1700000000000ull;
    c1.auth_time0_ms = 1700000000000ull;
    struct sta *p0 = net_add(&n, &c0, &db);
    struct sta *p1 = net_add(&n, &c1, &db);
    net_run(&n, 6000);
    len = p1->last_len[FART_FT_HELLO];
    memcpy(old, p1->last[FART_FT_HELLO], len);
    nc = fart_mac_auth_counters(p0->m, &own, ctr, FART_MAC_AUTH_CTR_MAX);
    CHECK_EQ(nc, 1);
    CHECK(memcmp(ctr[0].key_id, p1->kp.pub, 8) == 0);
    CHECK(own > 1700000000000ull && ctr[0].counter > 1700000000000ull);

    /* Station 0 starts again, and its clock is a day behind. Without
     * the state it takes the old HELLO and signs below its old counter. */
    fart_mac_destroy(p0->m);
    c0.auth_time0_ms = 1700000000000ull - 86400000ull;
    p0->m = fart_mac_create(&c0, &rig_ops, p0);
    fart_mac_rx(p0->m, old, len, n.now, -40.0f, 20.0f);
    CHECK_EQ(sta_stats(p0).auth_replay, 0);
    CHECK_EQ(sta_stats(p0).auth_ok, 1);

    /* The same with the state */
    fart_mac_destroy(p0->m);
    p0->m = fart_mac_create(&c0, &rig_ops, p0);
    fart_mac_auth_restore(p0->m, own, ctr, nc);
    fart_mac_rx(p0->m, old, len, n.now, -40.0f, 20.0f);
    CHECK_EQ(sta_stats(p0).auth_replay, 1);
    CHECK_EQ(sta_stats(p0).auth_ok, 0);
    uint64_t ok1 = sta_stats(p1).auth_ok;
    net_run(&n, 6000);
    /* station 1 still takes the frames of station 0 */
    CHECK(sta_stats(p1).auth_ok > ok1);
    CHECK_EQ(sta_stats(p1).auth_replay, 0);
    fart_mac_auth_counters(p0->m, &own2, NULL, 0);
    CHECK(own2 > own);

    /* the clock is set (GNSS): the counter follows it, never back */
    fart_mac_set_wall_clock(p0->m, 1800000000000ull);
    net_run(&n, 6000);
    fart_mac_auth_counters(p0->m, &own, NULL, 0);
    CHECK(own >= 1800000000000ull);
    fart_mac_set_wall_clock(p0->m, 1700000000000ull);
    net_run(&n, 6000);
    fart_mac_auth_counters(p0->m, &own2, NULL, 0);
    CHECK(own2 > own);
    net_free(&n);
    fart_keydb_free(&db);
}

int main(void)
{
    RUN(test_peer_tofu);
    RUN(test_trust_is_fast);
    RUN(test_stranger_forgery);
    RUN(test_key_changed);
    RUN(test_stranger_reasons);
    RUN(test_request_limit);
    RUN(test_heard_key);
    RUN(test_hotspot_enroll);
    RUN(test_replay_state);
    TEST_END();
}
