/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Silent hotspot and client probing: the state machine of the hotspot
 * (SILENT, AWAKE), its timers (answer, identification, presence), the
 * probe backoff of the client and the HELLO interval of an associated
 * client. Several MAC instances on one perfect channel (hotspot_rig.h),
 * real Ed25519 signatures. 1 ms per step.
 *
 *   station 0  TESTH  hotspot, address 1
 *   station 1  TESTA  client, address 2
 *   station 2  TESTB  client, address 3
 *   ...
 */
#include <string.h>

#include "hotspot_rig.h"
#include "test_util.h"

static const char *const CS[] = { "TESTH", "TESTA", "TESTB", "TESTC",
                                  "TESTD", "TESTE" };

#define EV(s, e) ((s)->ev[FART_MAC_EV_##e])

static struct fart_mac_config hs_cfg(uint8_t mode)
{
    struct fart_mac_config c = rig_cfg(FART_MAC_ROLE_HOTSPOT, 1, "TESTH",
                                       FART_MAC_AUTH_REQUIRE, true);
    static const uint8_t ip[4] = { 10, 73, 0, 1 };
    static const uint8_t first[4] = { 10, 73, 0, 10 };

    c.net_name = "TEST-NET";
    memcpy(c.ipv4, ip, 4);
    c.ipv4_prefix = 24;
    memcpy(c.pool.ipv4_first, first, 4);
    c.pool.ipv4_count = 20;
    c.pool.ipv4_prefix = 24;
    c.beacon_mode = mode;
    /* the signature counter is the clock: a restarted hotspot goes on
     * above its old counter */
    c.auth_time0_ms = 1790000000000ull;
    return c;
}

static struct fart_mac_config cl_cfg(fart_addr_t addr, const char *cs)
{
    struct fart_mac_config c = rig_cfg(FART_MAC_ROLE_CLIENT, addr, cs,
                                       FART_MAC_AUTH_REQUIRE, true);
    c.join_request = FART_REQ_IPV4;
    return c;
}

static int ntx_all(const struct sta *s)
{
    int n = 0;
    for (int i = 0; i < 32; i++)
        n += s->ntx[i];
    return n;
}

static struct fart_mac_wake sta_wake(const struct sta *s)
{
    struct fart_mac_wake w;
    fart_mac_get_wake(s->m, &w);
    return w;
}

/* CAPS of the last HELLO that station `s` sent. */
static uint32_t last_hello_caps(const struct sta *s)
{
    const uint8_t *v;
    size_t vl;
    const uint8_t *f = s->last[FART_FT_HELLO];
    size_t len = s->last_len[FART_FT_HELLO];

    if (len < FART_HELLO_HDR_LEN ||
        fart_mac_tlv_find(f + FART_HELLO_HDR_LEN, len - FART_HELLO_HDR_LEN,
                          FART_TLV_CAPS, &v, &vl) != 0 || vl < 4)
        return 0;
    return fart_get32(v);
}

static uint32_t last_hello_int_ms(const struct sta *s)
{
    const uint8_t *v;
    size_t vl;
    const uint8_t *f = s->last[FART_FT_HELLO];
    size_t len = s->last_len[FART_FT_HELLO];

    if (len < FART_HELLO_HDR_LEN ||
        fart_mac_tlv_find(f + FART_HELLO_HDR_LEN, len - FART_HELLO_HDR_LEN,
                          FART_TLV_HELLO_INT, &v, &vl) != 0 || vl < 2)
        return 0;
    return fart_get16(v) * 100u;
}

/* Hotspot and n clients; the clients start `start_ms` after the hotspot. */
static void setup(struct net *n, struct fart_keydb *db,
                  const struct fart_mac_config *hc, int nc, unsigned start_ms,
                  struct fart_mac_config *cc)
{
    struct fart_mac_config h = *hc;

    memset(n, 0, sizeof(*n));
    rig_db(db, CS, 6);
    net_add(n, &h, db);
    net_run(n, start_ms);
    for (int i = 0; i < nc; i++) {
        struct fart_mac_config c = cc ? *cc : cl_cfg(0, NULL);
        c.addr = (fart_addr_t)(2 + i);
        c.callsign = CS[1 + i];
        c.seed = 1000u + c.addr;
        net_add(n, &c, db);
    }
}

/* ------------------------------------------------------------ tests */

static void test_config(void)
{
    struct fart_mac_config c = hs_cfg(FART_MAC_BEACON_SILENT_ID + 1);
    const char *err = NULL;

    CHECK_EQ(fart_mac_config_check(&c, &err), -1);
    CHECK(err && strstr(err, "beacon mode"));
    c.beacon_mode = FART_MAC_BEACON_SILENT_ID;
    CHECK_EQ(fart_mac_config_check(&c, &err), 0);
    CHECK(strcmp(fart_mac_hs_state_name(FART_MAC_HS_SILENT), "silent") == 0);
    CHECK(strcmp(fart_mac_hs_state_name(FART_MAC_HS_AWAKE), "awake") == 0);
    CHECK(strcmp(fart_mac_beacon_mode_name(FART_MAC_BEACON_SILENT_ID),
                 "silent-id") == 0);
}

/* Without clients the silent hotspot sends nothing at all; the periodic
 * one beacons; SILENT_ID identifies at the start and then at its
 * interval exactly. */
static void test_idle_airtime(void)
{
    struct fart_keydb db;
    struct net n;
    struct fart_mac_config hc;

    hc = hs_cfg(FART_MAC_BEACON_SILENT);
    setup(&n, &db, &hc, 0, 0, NULL);
    net_run(&n, 120000);
    CHECK_EQ(ntx_all(&n.s[0]), 0);
    CHECK_EQ(sta_wake(&n.s[0]).hs_state, FART_MAC_HS_SILENT);
    CHECK_EQ(sta_wake(&n.s[0]).mode, FART_MAC_BEACON_SILENT);
    /* nobody to send to: refused and counted, nothing on air */
    uint8_t msdu[20] = { 1 };
    CHECK_EQ(fart_mac_send(n.s[0].m, FART_ADDR_BROADCAST, FART_PT_TEST, msdu,
                           sizeof(msdu)), -1);
    CHECK_EQ(fart_mac_send(n.s[0].m, 2, FART_PT_TEST, msdu, sizeof(msdu)), -1);
    CHECK_EQ(sta_wake(&n.s[0]).silent_drop, 2);
    /* a profile change does not send a BEACON */
    struct fart_mac_phy p = { .max_mpdu = 1600 };
    CHECK_EQ(fart_mac_set_phy(n.s[0].m, &p), 0);
    /* and a silent hotspot leaves without a LEAVE */
    fart_mac_shutdown(n.s[0].m);
    net_run(&n, 2000);
    CHECK_EQ(ntx_all(&n.s[0]), 0);
    CHECK(fart_mac_idle(n.s[0].m));
    net_free(&n);
    fart_keydb_free(&db);

    hc = hs_cfg(FART_MAC_BEACON_PERIODIC);
    setup(&n, &db, &hc, 0, 0, NULL);
    net_run(&n, 120000);
    /* 2 s +/- 25 %: 48 to 80 in 120 s */
    CHECK(n.s[0].ntx[FART_FT_BEACON] >= 48 && n.s[0].ntx[FART_FT_BEACON] <= 80);
    CHECK_EQ(sta_wake(&n.s[0]).hs_state, FART_MAC_HS_PERIODIC);
    CHECK_EQ(sta_wake(&n.s[0]).tx_beacon_periodic,
             (uint64_t)n.s[0].ntx[FART_FT_BEACON]);
    net_free(&n);
    fart_keydb_free(&db);

    hc = hs_cfg(FART_MAC_BEACON_SILENT_ID);
    hc.id_interval_s = 30;
    setup(&n, &db, &hc, 0, 0, NULL);
    net_run(&n, 1000);
    CHECK_EQ(n.s[0].ntx[FART_FT_BEACON], 1); /* at the start */
    net_run(&n, 100000);                       /* 1, 31, 61, 91 s */
    CHECK_EQ(n.s[0].ntx[FART_FT_BEACON], 4);
    CHECK_EQ(sta_wake(&n.s[0]).tx_beacon_id, 4);
    CHECK_EQ(ntx_all(&n.s[0]), 4);
    net_free(&n);
    fart_keydb_free(&db);
}

/* A client that appears wakes the silent hotspot with its first probe
 * and joins in about a second; the hotspot beacons while the client is
 * there and goes silent again at once after its LEAVE. */
static void test_wake_join_leave(void)
{
    struct fart_mac_config hc = hs_cfg(FART_MAC_BEACON_SILENT);
    struct fart_keydb db;
    struct net n;

    setup(&n, &db, &hc, 1, 30000, NULL);
    struct sta *h = &n.s[0], *a = &n.s[1];
    CHECK_EQ(ntx_all(h), 0);
    CHECK(sta_wake(a).probing);
    fart_sample_t t0 = n.now;
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 5000));
    /* first probe < 1 s, BEACON 0.1 .. 1 s later, the answers of other
     * hotspots collected for 1.5 s, JOIN < 0.5 s, ACCEPT */
    CHECK(n.now - t0 < 9u * RATE / 2u);
    CHECK_EQ(sta_wake(a).probes_tx, 1);
    CHECK_EQ(sta_wake(h).probes_rx, 1);
    CHECK_EQ(sta_wake(h).tx_beacon_reply, 1);
    CHECK_EQ(h->ntx[FART_FT_BEACON], 1);
    CHECK_EQ(sta_wake(h).hs_state, FART_MAC_HS_AWAKE);
    CHECK_EQ(sta_wake(h).wakes, 1);
    CHECK_EQ(sta_wake(h).clients_present, 1);
    CHECK_EQ(EV(a, ASSOCIATED), 1);

    /* awake: periodic BEACON at 2 s; the client stops probing */
    net_run(&n, 20000);
    CHECK(h->ntx[FART_FT_BEACON] >= 8);
    CHECK(!sta_wake(a).probing);
    CHECK(!(last_hello_caps(a) & FART_CAP_SCAN));
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_ASSOCIATED);

    /* DATA works while awake */
    uint8_t msdu[32] = { 7 };
    CHECK_EQ(fart_mac_send(h->m, 2, FART_PT_TEST, msdu, sizeof(msdu)), 0);
    net_run(&n, 500);
    CHECK_EQ(a->ndel, 1);

    /* LEAVE: the hotspot sleeps within one housekeeping period */
    fart_mac_shutdown(a->m);
    net_run(&n, 1000);
    CHECK_EQ(EV(h, CLIENT_LEFT), 1);
    CHECK_EQ(sta_wake(h).hs_state, FART_MAC_HS_SILENT);
    CHECK_EQ(sta_wake(h).sleeps, 1);
    int before = ntx_all(h);
    net_run(&n, 60000);
    CHECK_EQ(ntx_all(h), before);
    net_free(&n);
    fart_keydb_free(&db);
}

/* The probes of a client without a hotspot: HELLO with FART_CAP_SCAN,
 * the first within 1 s, then 2, 4, 8 s ... up to scan_max_ms, each
 * +/- 25 %. */
static void test_probe_backoff(void)
{
    struct fart_mac_config ac = cl_cfg(2, "TESTA");
    struct fart_keydb db;
    struct net n;
    fart_sample_t t[16];
    int k = 0, last = 0;

    ac.scan_max_ms = 16000;
    memset(&n, 0, sizeof(n));
    rig_db(&db, CS, 6);
    struct sta *a = net_add(&n, &ac, &db);
    for (int i = 0; i < 120000 && k < 16; i++) {
        net_step(&n);
        if (a->ntx[FART_FT_HELLO] != last) {
            last = a->ntx[FART_FT_HELLO];
            t[k++] = n.now;
            CHECK(last_hello_caps(a) & FART_CAP_SCAN);
        }
    }
    CHECK(k >= 10);
    CHECK(t[0] <= RATE + 2u * B);
    for (int i = 1; i < k; i++) {
        uint64_t want = 1000u << (i < 5 ? i : 4); /* 2, 4, 8, 16, 16 ... s */
        uint64_t d = (t[i] - t[i - 1]) * 1000u / RATE;
        if (want > 16000)
            want = 16000;
        CHECK(d >= want * 3 / 4 && d <= want * 5 / 4 + 5);
    }
    CHECK_EQ(sta_wake(a).probes_tx, (uint64_t)k);
    CHECK_EQ(sta_wake(a).probe_interval_ms, 16000);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_SCAN);
    net_free(&n);
    fart_keydb_free(&db);
}

/* Five clients start at the same time. The hotspot answers the probes
 * that come close together with one BEACON, and all join. */
static void test_many_clients(void)
{
    struct fart_mac_config hc = hs_cfg(FART_MAC_BEACON_SILENT);
    struct fart_keydb db;
    struct net n;

    setup(&n, &db, &hc, 5, 5000, NULL);
    struct sta *h = &n.s[0];
    bool all = false;
    for (int i = 0; i < 15000 && !all; i++) {
        net_step(&n);
        all = true;
        for (int c = 1; c <= 5; c++)
            all = all && sta_assoc(&n.s[c]).state == FART_ASSOC_ASSOCIATED;
    }
    CHECK(all);
    CHECK_EQ(sta_wake(h).clients_active, 5);
    CHECK_EQ(sta_wake(h).clients_present, 5);
    CHECK_EQ(sta_wake(h).hs_state, FART_MAC_HS_AWAKE);
    CHECK_EQ(sta_wake(h).wakes, 1);
    /* at most one answer per probe, at least 1 s apart */
    CHECK(sta_wake(h).tx_beacon_reply <= sta_wake(h).probes_rx);
    CHECK(sta_wake(h).tx_beacon_reply >= 1);
    for (int c = 1; c <= 5; c++)
        for (int d = c + 1; d <= 5; d++)
            CHECK(sta_assoc(&n.s[c]).ipv4[3] != sta_assoc(&n.s[d]).ipv4[3]);
    net_free(&n);
    fart_keydb_free(&db);
}

/* A client disappears without LEAVE. The hotspot goes silent after the
 * presence timeout (3.5 HELLO intervals of the client), long before the
 * lease ends. The client misses the BEACON and probes. When the link
 * comes back the hotspot wakes and the client keeps its lease. */
static void test_vanish_and_return(void)
{
    struct fart_mac_config hc = hs_cfg(FART_MAC_BEACON_SILENT);
    struct fart_keydb db;
    struct net n;

    hc.lease_time_s = 120;
    setup(&n, &db, &hc, 1, 1000, NULL);
    struct sta *h = &n.s[0], *a = &n.s[1];
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 5000));
    net_run(&n, 3000);
    fart_sample_t lease = sta_assoc(a).lease_until;

    n.cut[0][1] = n.cut[1][0] = true;
    net_run(&n, 5000);
    CHECK_EQ(sta_wake(h).hs_state, FART_MAC_HS_AWAKE);
    net_run(&n, 4000); /* 9 s > 3.5 x 2 s + housekeeping */
    CHECK_EQ(sta_wake(h).hs_state, FART_MAC_HS_SILENT);
    CHECK_EQ(sta_wake(h).clients_active, 1);
    CHECK_EQ(sta_wake(h).clients_present, 0);
    CHECK_EQ(EV(h, CLIENT_LEFT), 0);
    /* the client probes: it heard no BEACON for 3.5 intervals */
    CHECK(sta_wake(a).probing);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_ASSOCIATED);
    int before = ntx_all(h);
    net_run(&n, 30000);
    CHECK_EQ(ntx_all(h), before); /* silent although the lease runs */

    /* the link comes back: the next probe wakes the hotspot */
    n.cut[0][1] = n.cut[1][0] = false;
    fart_sample_t t0 = n.now;
    for (int i = 0; i < 40000 && sta_wake(a).probing; i++)
        net_step(&n);
    CHECK(!sta_wake(a).probing);
    CHECK(n.now - t0 < 40u * RATE);
    CHECK_EQ(sta_wake(h).hs_state, FART_MAC_HS_AWAKE);
    CHECK_EQ(sta_wake(h).wakes, 2);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_ASSOCIATED);
    CHECK_EQ(EV(a, DISASSOCIATED), 0);
    CHECK_EQ(sta_assoc(a).ipv4[3], 10);
    CHECK(sta_assoc(a).lease_until >= lease);

    /* the link breaks for longer than the lease: both sides end it, the
     * hotspot stays silent, the client scans */
    n.cut[0][1] = n.cut[1][0] = true;
    net_run(&n, 130000);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_SCAN);
    CHECK_EQ(EV(h, CLIENT_LEFT), 1);
    CHECK_EQ(sta_wake(h).clients_active, 0);
    CHECK_EQ(sta_wake(h).hs_state, FART_MAC_HS_SILENT);
    net_free(&n);
    fart_keydb_free(&db);
}

/* Associated clients send HELLO at assoc_hello_interval_ms and announce
 * it; the presence timeout of the hotspot follows the announced value. */
static void test_assoc_hello_interval(void)
{
    struct fart_mac_config hc = hs_cfg(FART_MAC_BEACON_SILENT);
    struct fart_mac_config ac = cl_cfg(0, NULL);
    struct fart_keydb db;
    struct net n;

    ac.assoc_hello_interval_ms = 20000;
    hc.lease_time_s = 600;
    setup(&n, &db, &hc, 1, 1000, &ac);
    struct sta *h = &n.s[0], *a = &n.s[1];
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 5000));
    net_run(&n, 2000); /* the HELLO after the ACCEPT */
    CHECK_EQ(last_hello_int_ms(a), 20000);
    int h0 = a->ntx[FART_FT_HELLO];
    net_run(&n, 100000);
    /* 20 s +/- 25 %: 4 to 7 in 100 s */
    int nh = a->ntx[FART_FT_HELLO] - h0;
    CHECK(nh >= 4 && nh <= 7);
    /* 3.5 x 20 s = 70 s: the hotspot stays awake between the HELLOs */
    CHECK_EQ(sta_wake(h).hs_state, FART_MAC_HS_AWAKE);
    CHECK_EQ(sta_wake(h).sleeps, 0);
    /* the client vanishes: silent after 70 s, not after 7 s */
    n.cut[1][0] = true;
    net_run(&n, 30000);
    CHECK_EQ(sta_wake(h).hs_state, FART_MAC_HS_AWAKE);
    net_run(&n, 50000);
    CHECK_EQ(sta_wake(h).hs_state, FART_MAC_HS_SILENT);
    net_free(&n);
    fart_keydb_free(&db);
}

/* A short presence timeout (the hotspot transmits only shortly after it
 * heard a client) with a short challenge lifetime: the client renews by
 * a probe, gets the BEACON it needs, and keeps the association over
 * several leases. */
static void test_short_presence_renewal(void)
{
    struct fart_mac_config hc = hs_cfg(FART_MAC_BEACON_SILENT);
    struct fart_mac_config ac = cl_cfg(0, NULL);
    struct fart_keydb db;
    struct net n;

    hc.presence_timeout_ms = 3000;
    hc.challenge_lifetime_s = 4;
    hc.lease_time_s = 20;
    ac.assoc_hello_interval_ms = 30000;
    setup(&n, &db, &hc, 1, 1000, &ac);
    struct sta *h = &n.s[0], *a = &n.s[1];
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 5000));
    int silent_seen = 0;
    for (int i = 0; i < 100000; i++) {
        net_step(&n);
        if (i % 1000 == 0 && sta_wake(h).hs_state == FART_MAC_HS_SILENT)
            silent_seen++;
    }
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_ASSOCIATED);
    CHECK_EQ(EV(a, DISASSOCIATED), 0);
    CHECK(EV(a, LEASE_RENEW) >= 4);
    CHECK(sta_stats(a).tx_join >= 5);
    CHECK(silent_seen > 40); /* mostly silent */
    CHECK(sta_wake(h).wakes >= 4);
    net_free(&n);
    fart_keydb_free(&db);
}

/* A closed silent hotspot does not answer the probe of a station whose
 * key it does not know: it stays silent. */
static void test_outsider_probe(void)
{
    static const char *const known[] = { "TESTH" };
    struct fart_mac_config hc = hs_cfg(FART_MAC_BEACON_SILENT);
    struct fart_mac_config xc = cl_cfg(4, "TESTX");
    struct fart_keydb db, dbx;
    struct net n;

    memset(&n, 0, sizeof(n));
    rig_db(&db, known, 1);   /* the hotspot knows only itself */
    rig_db(&dbx, CS, 2);     /* X knows the hotspot */
    struct sta *h = net_add(&n, &hc, &db);
    struct sta *x = net_add(&n, &xc, &dbx);
    net_run(&n, 60000);
    CHECK(x->ntx[FART_FT_HELLO] >= 4);
    CHECK_EQ(ntx_all(h), 0);
    CHECK_EQ(sta_assoc(x).state, FART_ASSOC_SCAN);
    CHECK(sta_stats(h).auth_drop >= 4);
    net_free(&n);
    fart_keydb_free(&db);
    fart_keydb_free(&dbx);
}

/* A periodic hotspot also answers a probe at once, so a client does not
 * wait for the next periodic BEACON. */
static void test_periodic_answers_probe(void)
{
    struct fart_mac_config hc = hs_cfg(FART_MAC_BEACON_PERIODIC);
    struct fart_keydb db;
    struct net n;

    hc.hello_interval_ms = 60000;
    setup(&n, &db, &hc, 0, 0, NULL);
    net_run(&n, 5000); /* the first BEACON is over */
    struct fart_mac_config ac = cl_cfg(2, "TESTA");
    struct sta *a = net_add(&n, &ac, &db);
    fart_sample_t t0 = n.now;
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 5000));
    CHECK(n.now - t0 < 3u * RATE);
    CHECK(sta_wake(&n.s[0]).tx_beacon_reply >= 1);
    net_free(&n);
    fart_keydb_free(&db);
}

/* The hotspot restarts while silent clients hold leases: the clients
 * hear nothing, probe, get the new epoch and join again. */
static void test_restart_recovery(void)
{
    struct fart_mac_config hc = hs_cfg(FART_MAC_BEACON_SILENT);
    struct fart_keydb db;
    struct net n;

    setup(&n, &db, &hc, 2, 1000, NULL);
    struct sta *h = &n.s[0], *a = &n.s[1], *b = &n.s[2];
    net_run(&n, 10000); /* a JOIN can collide with the ACCEPT of the other */
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_ASSOCIATED);
    CHECK_EQ(sta_assoc(b).state, FART_ASSOC_ASSOCIATED);
    /* restart: a new MAC with the same key and configuration */
    fart_mac_destroy(h->m);
    h->on_air = false;
    hc.seed = 4242;
    fart_key_id(h->kp.pub, hc.auth_key_id);
    h->m = fart_mac_create(&hc, &rig_ops, h);
    CHECK(h->m != NULL);
    net_run(&n, 40000);
    CHECK_EQ(EV(a, DISASSOCIATED), 1);
    CHECK_EQ(EV(b, DISASSOCIATED), 1);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_ASSOCIATED);
    CHECK_EQ(sta_assoc(b).state, FART_ASSOC_ASSOCIATED);
    CHECK_EQ(sta_wake(h).hs_state, FART_MAC_HS_AWAKE);
    net_free(&n);
    fart_keydb_free(&db);
}

/* Found on two LinHT units: the client stops while the
 * hotspot starts a frame to it in the same block. On the units both went
 * out at once and collided, so the first LEAVE was lost. A LEAVE now
 * waits for a random backoff, so the test loses the first copy on the
 * link instead. A further copy reaches the hotspot, which goes silent at
 * once and not after the presence timeout. The later copies neither count
 * as a second leave nor wake the hotspot again. */
static void test_leave_collision(void)
{
    struct fart_mac_config hc = hs_cfg(FART_MAC_BEACON_SILENT);
    struct fart_keydb db;
    struct net n;

    setup(&n, &db, &hc, 1, 1000, NULL);
    struct sta *h = &n.s[0], *a = &n.s[1];
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 5000));
    net_run(&n, 5000);
    CHECK_EQ(sta_wake(h).hs_state, FART_MAC_HS_AWAKE);
    /* wait for a quiet medium, then both start in the same block */
    for (int i = 0; i < 5000 && (h->on_air || a->on_air ||
                                 !fart_mac_idle(h->m) || !fart_mac_idle(a->m));
         i++)
        net_step(&n);
    net_run(&n, 50);
    uint8_t msdu[32] = { 7 };
    int dt = h->ntx[FART_FT_DATA];
    CHECK_EQ(fart_mac_send(h->m, 2, FART_PT_TEST, msdu, sizeof(msdu)), 0);
    fart_mac_shutdown(a->m);
    n.cut[1][0] = true; /* the hotspot does not hear the first LEAVE */
    for (int i = 0; i < 3000 && a->ntx[FART_FT_LEAVE] == 0; i++)
        net_step(&n);
    CHECK_EQ(a->ntx[FART_FT_LEAVE], 1);
    CHECK(h->ntx[FART_FT_DATA] > dt);
    while (a->on_air)
        net_step(&n);
    net_step(&n);
    n.cut[1][0] = false;
    CHECK_EQ(EV(h, CLIENT_LEFT), 0);

    fart_sample_t t0 = n.now;
    for (int i = 0; i < 3000 && sta_wake(h).hs_state != FART_MAC_HS_SILENT;
         i++)
        net_step(&n);
    CHECK_EQ(sta_wake(h).hs_state, FART_MAC_HS_SILENT);
    CHECK(n.now - t0 < 2u * RATE); /* not the presence timeout */
    CHECK_EQ(EV(h, CLIENT_LEFT), 1);
    net_run(&n, 3000);
    CHECK(fart_mac_idle(a->m));
    CHECK_EQ(a->ntx[FART_FT_LEAVE], 3);
    CHECK_EQ(EV(h, CLIENT_LEFT), 1);
    /* silent: the DATA retries end, no answer BEACON to a LEAVE */
    int before = ntx_all(h);
    uint64_t replies = sta_wake(h).tx_beacon_reply;
    net_run(&n, 60000);
    CHECK_EQ(ntx_all(h), before);
    CHECK_EQ(sta_wake(h).tx_beacon_reply, replies);
    net_free(&n);
    fart_keydb_free(&db);
}

/* Found on two LinHT units: a peer with the fixed address
 * of the silent hotspot. Both addresses are fixed, so nobody can move.
 * The hotspot keeps its address and answers the conflict with one BEACON,
 * which shows the conflict to the peer, and then stays silent although
 * the peer goes on with its HELLO and DATA frames. On the units it sent
 * an answer BEACON for every HELLO (27 in 75 s). */
static void test_conflict_one_beacon(void)
{
    struct fart_mac_config hc = hs_cfg(FART_MAC_BEACON_SILENT);
    struct fart_keydb db;
    struct net n;

    hc.auth_mode = FART_MAC_AUTH_OFF;
    hc.auth_sign = false;
    setup(&n, &db, &hc, 0, 5000, NULL);
    struct sta *h = &n.s[0];
    struct fart_mac_config pc = rig_cfg(FART_MAC_ROLE_PEER, 1, "TESTA",
                                        FART_MAC_AUTH_OFF, false);
    /* a seed with a lower UID than the hotspot: the hotspot keeps it */
    pc.seed = 7;
    struct sta *a = net_add(&n, &pc, &db);
    CHECK(fart_mac_get_addr(a->m) == 1);
    uint8_t msdu[32] = { 7 };
    for (int s = 0; s < 75; s++) {
        fart_mac_send(a->m, FART_ADDR_BROADCAST, FART_PT_TEST, msdu,
                      sizeof(msdu));
        net_run(&n, 1000);
        CHECK_EQ(sta_wake(h).hs_state, FART_MAC_HS_SILENT);
    }
    CHECK(a->ntx[FART_FT_HELLO] >= 30);
    CHECK(a->ntx[FART_FT_DATA] >= 70);
    struct fart_mac_addr_info ia, ih;
    fart_mac_get_addr_info(a->m, &ia);
    fart_mac_get_addr_info(h->m, &ih);
    CHECK(ih.conflict);
    CHECK(ia.conflicts >= 1);
    CHECK(strcmp(ia.conflict_callsign, "TESTH") == 0);
    CHECK_EQ(fart_mac_get_addr(h->m), 1);
    /* one answer for the whole standoff */
    CHECK_EQ(h->ntx[FART_FT_BEACON], 1);
    CHECK_EQ(ntx_all(h), 1);
    net_free(&n);
    fart_keydb_free(&db);
}

int main(void)
{
    RUN(test_config);
    RUN(test_idle_airtime);
    RUN(test_wake_join_leave);
    RUN(test_probe_backoff);
    RUN(test_many_clients);
    RUN(test_vanish_and_return);
    RUN(test_assoc_hello_interval);
    RUN(test_short_presence_renewal);
    RUN(test_outsider_probe);
    RUN(test_periodic_answers_probe);
    RUN(test_restart_recovery);
    RUN(test_leave_collision);
    RUN(test_conflict_one_beacon);
    TEST_END();
}
