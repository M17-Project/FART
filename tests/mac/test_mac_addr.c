/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Node addresses: the address from the callsign, the claim rules, and
 * the resolution of a conflict between two stations with one address
 * (hotspot_rig.h: several MAC instances on one perfect channel, a link
 * can be cut to make hidden stations).
 */
#include <string.h>

#include "hotspot_rig.h"
#include "test_util.h"

#define EV(s, e) ((s)->ev[FART_MAC_EV_##e])
#define DUP 0x1234u

static struct fart_mac_addr_info info(const struct sta *s)
{
    struct fart_mac_addr_info i;

    fart_mac_get_addr_info(s->m, &i);
    return i;
}

static struct fart_mac_config peer(fart_addr_t addr, bool automatic,
                                   const char *cs, uint64_t seed)
{
    struct fart_mac_config c = rig_cfg(FART_MAC_ROLE_PEER, addr, cs,
                                       FART_MAC_AUTH_OFF, false);

    c.addr_auto = automatic;
    c.seed = seed;
    return c;
}

/* Does `s` have a neighbour `addr` with this callsign? */
static bool knows(const struct sta *s, fart_addr_t addr, const char *cs)
{
    struct fart_mac_neighbour nb[16];
    size_t n = fart_mac_get_neighbours(s->m, nb, 16);

    for (size_t i = 0; i < n && i < 16; i++)
        if (nb[i].addr == addr && strcmp(nb[i].callsign, cs) == 0)
            return true;
    return false;
}

/* ------------------------------------------------------- pure functions */

static void test_hash(void)
{
    /* FNV-1a 32 of the upper case callsign, fmix32, 1 + (h mod 0xFFFE).
     * The values are fixed: they are part of the protocol. */
    CHECK_EQ(fart_mac_addr_from_callsign(NULL), FART_ADDR_NONE);
    CHECK_EQ(fart_mac_addr_from_callsign(""), FART_ADDR_NONE);
    CHECK_EQ(fart_mac_addr_from_callsign("n0call"),
             fart_mac_addr_from_callsign("N0CALL"));
    CHECK(fart_mac_addr_from_callsign("N0CALL") !=
          fart_mac_addr_from_callsign("N0CALL-2"));
    /* reference: FNV-1a("A") = 0xC40BF6CC */
    CHECK_EQ(fart_mac_addr_from_callsign("A"), 0x18E7);
    CHECK_EQ(fart_mac_addr_from_callsign("N0CALL"), 0x16FD);
    CHECK_EQ(fart_mac_addr_from_callsign("N1CALL"), 0x2B6A);
    /* two callsigns with one address (used by tests/daemon/run_addr.sh) */
    CHECK_EQ(fart_mac_addr_from_callsign("N0CABH"), 0x87A9);
    CHECK_EQ(fart_mac_addr_from_callsign("N0CATJ"), 0x87A9);

    /* every result is a usable address, and the hash spreads: 2000
     * callsigns use more than 1900 different addresses */
    static uint8_t seen[65536];
    unsigned distinct = 0;
    char cs[16];

    memset(seen, 0, sizeof(seen));
    for (unsigned i = 0; i < 2000; i++) {
        snprintf(cs, sizeof(cs), "OK%uA%c%c", i % 10,
                 'A' + (i / 10) % 26, 'A' + (i / 260) % 26);
        fart_addr_t a = fart_mac_addr_from_callsign(cs);
        CHECK(a != FART_ADDR_NONE && a != FART_ADDR_BROADCAST);
        if (!seen[a]) {
            seen[a] = 1;
            distinct++;
        }
    }
    CHECK(distinct > 1940); /* expected for a random choice: 1970 */
}

static void test_claim_cmp(void)
{
    const uint8_t F = FART_ADDR_F_FIXED, T = FART_ADDR_F_TENTATIVE;

    /* fixed before automatic, whatever the UID */
    CHECK(fart_mac_addr_claim_cmp(F, 1, 0, 9) > 0);
    CHECK(fart_mac_addr_claim_cmp(0, 9, F, 1) < 0);
    /* established before tentative */
    CHECK(fart_mac_addr_claim_cmp(0, 1, T, 9) > 0);
    CHECK(fart_mac_addr_claim_cmp(T, 9, 0, 1) < 0);
    /* fixed before established */
    CHECK(fart_mac_addr_claim_cmp(F, 1, 0, 9) > 0);
    /* a fixed address is never tentative */
    CHECK(fart_mac_addr_claim_cmp(F | T, 9, F, 1) > 0);
    /* then the higher UID */
    CHECK(fart_mac_addr_claim_cmp(0, 2, 0, 1) > 0);
    CHECK(fart_mac_addr_claim_cmp(T, 1, T, 2) < 0);
    CHECK_EQ(fart_mac_addr_claim_cmp(0, 5, 0, 5), 0);
    /* antisymmetric: both stations decide the same */
    for (unsigned fa = 0; fa < 4; fa++)
        for (unsigned fb = 0; fb < 4; fb++)
            CHECK_EQ(fart_mac_addr_claim_cmp((uint8_t)fa, 7, (uint8_t)fb, 8),
                     -fart_mac_addr_claim_cmp((uint8_t)fb, 8, (uint8_t)fa, 7));
}

/* --------------------------------------------------------- the ADDR TLV */

static void test_claim_tlv(void)
{
    struct net n;
    struct fart_mac_config c = peer(DUP, true, "TESTA", 1);
    const uint8_t *v;
    size_t vl;

    memset(&n, 0, sizeof(n));
    struct sta *a = net_add(&n, &c, NULL);
    CHECK(info(a).automatic && info(a).tentative);
    net_run(&n, 1100);
    CHECK_EQ(a->ntx[FART_FT_HELLO], 1);
    /* the first HELLO: tentative */
    CHECK(fart_mac_tlv_find(a->last[FART_FT_HELLO] + 14,
                            a->last_len[FART_FT_HELLO] - 14, FART_TLV_ADDR,
                            &v, &vl) == 0);
    CHECK_EQ(vl, 1);
    CHECK_EQ(v[0], FART_ADDR_F_TENTATIVE);
    CHECK(info(a).tentative);
    /* established addr_probe_ms after it */
    net_run(&n, FART_MAC_DEF_ADDR_PROBE_MS + 100);
    CHECK(!info(a).tentative);
    net_run(&n, 3000);
    CHECK(fart_mac_tlv_find(a->last[FART_FT_HELLO] + 14,
                            a->last_len[FART_FT_HELLO] - 14, FART_TLV_ADDR,
                            &v, &vl) == 0);
    CHECK_EQ(v[0], 0);
    /* a fixed address */
    CHECK_EQ(fart_mac_set_addr(a->m, 77, false), 0);
    CHECK_EQ(fart_mac_get_addr(a->m), 77);
    CHECK(!info(a).automatic && !info(a).tentative);
    CHECK_EQ(EV(a, ADDR_CHANGED), 1);
    int ntx = a->ntx[FART_FT_HELLO];
    net_run(&n, 1100); /* announced soon */
    CHECK_EQ(a->ntx[FART_FT_HELLO], ntx + 1);
    CHECK(fart_mac_tlv_find(a->last[FART_FT_HELLO] + 14,
                            a->last_len[FART_FT_HELLO] - 14, FART_TLV_ADDR,
                            &v, &vl) == 0);
    CHECK_EQ(v[0], FART_ADDR_F_FIXED);
    CHECK_EQ(fart_get16(a->last[FART_FT_HELLO] + 6), 77);
    /* a new random address */
    CHECK_EQ(fart_mac_set_addr(a->m, FART_ADDR_NONE, false), 0);
    CHECK(fart_mac_get_addr(a->m) != 77);
    CHECK(info(a).automatic && info(a).tentative);
    CHECK_EQ(fart_mac_set_addr(a->m, FART_ADDR_BROADCAST, false), -1);
    net_free(&n);
}

/* ------------------------------------------- two stations, in range */

/* Both start at the same time with the same automatic address (the
 * same callsign hash): exactly one moves, both end with different
 * addresses and know each other. Many seeds. */
static void test_both_start(void)
{
    for (uint64_t seed = 1; seed <= 40; seed++) {
        struct net n;
        struct fart_mac_config ca = peer(DUP, true, "TESTA", seed);
        struct fart_mac_config cb = peer(DUP, true, "TESTB", 1000 + seed);

        memset(&n, 0, sizeof(n));
        struct sta *a = net_add(&n, &ca, NULL);
        struct sta *b = net_add(&n, &cb, NULL);
        net_run(&n, 8000);
        fart_addr_t aa = fart_mac_get_addr(a->m), ab = fart_mac_get_addr(b->m);
        CHECK(aa != ab);
        /* one of them kept the address */
        CHECK((aa == DUP) != (ab == DUP));
        CHECK_EQ(EV(a, ADDR_CHANGED) + EV(b, ADDR_CHANGED), 1);
        CHECK(!info(a).conflict && !info(b).conflict);
        CHECK(knows(a, ab, "TESTB"));
        CHECK(knows(b, aa, "TESTA"));
        net_free(&n);
    }
}

/* A station that is on air for a while keeps its address: the newcomer
 * moves, whatever the UIDs are. */
static void test_newcomer_moves(void)
{
    int seen_defend = 0;

    for (uint64_t seed = 1; seed <= 20; seed++) {
        struct net n;
        struct fart_mac_config ca = peer(DUP, true, "TESTA", seed);
        struct fart_mac_config cb = peer(DUP, true, "TESTB", 500 + seed);

        memset(&n, 0, sizeof(n));
        struct sta *a = net_add(&n, &ca, NULL);
        net_run(&n, 6000);
        CHECK(!info(a).tentative);
        struct sta *b = net_add(&n, &cb, NULL);
        net_run(&n, 3000);
        CHECK_EQ(fart_mac_get_addr(a->m), DUP);
        CHECK(fart_mac_get_addr(b->m) != DUP);
        CHECK_EQ(EV(a, ADDR_CHANGED), 0);
        CHECK_EQ(EV(b, ADDR_CHANGED), 1);
        /* Either B heard a HELLO of A first and moved before it sent
         * one, or A heard the HELLO of B and defended the address. */
        if (sta_stats(a).addr_conflict) {
            CHECK(sta_stats(a).addr_defend >= 1);
            CHECK(strcmp(info(a).conflict_callsign, "TESTB") == 0);
            seen_defend++;
        } else {
            CHECK(sta_stats(b).addr_conflict >= 1);
            CHECK(strcmp(info(b).conflict_callsign, "TESTA") == 0);
        }
        net_free(&n);
    }
    CHECK(seen_defend > 0 && seen_defend < 20); /* both ways were tested */
}

/* Fixed against automatic: the automatic one moves, also when it is the
 * older station with the higher UID. */
static void test_fixed_wins(void)
{
    struct net n;
    struct fart_mac_config ca = peer(DUP, true, "TESTA", 3);
    struct fart_mac_config cb = peer(DUP, false, "TESTB", 4);

    memset(&n, 0, sizeof(n));
    struct sta *a = net_add(&n, &ca, NULL);
    net_run(&n, 6000);
    struct sta *b = net_add(&n, &cb, NULL);
    net_run(&n, 4000);
    CHECK_EQ(fart_mac_get_addr(b->m), DUP);
    CHECK(fart_mac_get_addr(a->m) != DUP);
    CHECK(!info(b).conflict);
    net_free(&n);
}

/* Two fixed addresses: nobody moves, both warn, and the warning ends
 * when one of them takes another address. */
static void test_two_fixed(void)
{
    struct net n;
    struct fart_mac_config ca = peer(DUP, false, "TESTA", 3);
    struct fart_mac_config cb = peer(DUP, false, "TESTB", 4);

    memset(&n, 0, sizeof(n));
    struct sta *a = net_add(&n, &ca, NULL);
    struct sta *b = net_add(&n, &cb, NULL);
    net_run(&n, 6000);
    CHECK_EQ(fart_mac_get_addr(a->m), DUP);
    CHECK_EQ(fart_mac_get_addr(b->m), DUP);
    CHECK(info(a).conflict && info(b).conflict);
    CHECK(strcmp(info(a).conflict_callsign, "TESTB") == 0);
    CHECK(strcmp(info(b).conflict_callsign, "TESTA") == 0);
    CHECK(EV(a, ADDR_CONFLICT) >= 1 && EV(b, ADDR_CONFLICT) >= 1);
    CHECK_EQ(EV(a, ADDR_CHANGED) + EV(b, ADDR_CHANGED), 0);
    /* the warning stays while the conflict lasts */
    net_run(&n, 20000);
    CHECK(info(a).conflict && info(b).conflict);
    /* the operator of B takes a new address */
    CHECK_EQ(fart_mac_set_addr(b->m, FART_ADDR_NONE, true), 0);
    CHECK(!info(b).conflict);
    net_run(&n, 9000); /* 3.5 HELLO intervals of 2 s, and a margin */
    CHECK(!info(a).conflict);
    CHECK(knows(a, fart_mac_get_addr(b->m), "TESTB"));
    net_free(&n);
}

/* A DATA frame with our address as source has no UID and no claim: the
 * station counts it and sends its HELLO soon, but it neither moves nor
 * warns. A frame of another network is no conflict at all. */
static void test_data_frame_with_own_address(void)
{
    for (int automatic = 0; automatic < 2; automatic++) {
        struct net n;
        struct fart_mac_config ca = peer(DUP, automatic, "TESTA", 5);
        struct fart_frame_hdr h = { .version = FART_MAC_VERSION,
            .type = FART_FT_DATA, .network_id = NET, .dst = 9, .src = DUP };
        uint8_t buf[64];
        static const uint8_t pl[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };

        memset(&n, 0, sizeof(n));
        struct sta *a = net_add(&n, &ca, NULL);
        net_run(&n, 6000);
        int hello = a->ntx[FART_FT_HELLO];
        size_t len = fart_frame_build_data(buf, sizeof(buf), &h,
                                           fart_seqctl(1, 0), 0x7E, pl, 8);
        fart_mac_rx(a->m, buf, len, n.now, -40.0f, 20.0f);
        CHECK_EQ(sta_stats(a).addr_conflict, 1);
        CHECK_EQ(EV(a, ADDR_CONFLICT), 1);
        CHECK_EQ(sta_stats(a).addr_defend, 1);
        CHECK(!info(a).conflict);
        CHECK_EQ(fart_mac_get_addr(a->m), DUP);
        /* many such frames: one early HELLO, not one per frame */
        for (int i = 0; i < 20; i++) {
            net_run(&n, 10);
            fart_mac_rx(a->m, buf, len, n.now, -40.0f, 20.0f);
        }
        net_run(&n, 1100);
        CHECK_EQ(a->ntx[FART_FT_HELLO], hello + 1);
        CHECK_EQ(sta_stats(a).addr_defend, 1);
        /* another network may use the same addresses */
        h.network_id = NET + 1;
        len = fart_frame_build_data(buf, sizeof(buf), &h, fart_seqctl(2, 0),
                                    0x7E, pl, 8);
        fart_mac_rx(a->m, buf, len, n.now, -40.0f, 20.0f);
        CHECK_EQ(sta_stats(a).addr_conflict, 21);
        CHECK_EQ(sta_stats(a).rx_other_net, 1);
        net_free(&n);
    }
}

/* ------------------------------------------------ hidden stations */

/* A and B do not hear each other. C hears both, sees one address with
 * two UIDs in turn and reports it. One of the two moves. */
static void test_hidden_pair(void)
{
    for (uint64_t seed = 1; seed <= 20; seed++) {
        struct net n;
        struct fart_mac_config ca = peer(DUP, true, "TESTA", seed);
        struct fart_mac_config cb = peer(DUP, true, "TESTB", 300 + seed);
        struct fart_mac_config cc = peer(7, false, "TESTC", 600 + seed);

        memset(&n, 0, sizeof(n));
        struct sta *a = net_add(&n, &ca, NULL);
        struct sta *b = net_add(&n, &cb, NULL);
        struct sta *c = net_add(&n, &cc, NULL);
        n.cut[0][1] = n.cut[1][0] = true;
        net_run(&n, 15000);
        fart_addr_t aa = fart_mac_get_addr(a->m), ab = fart_mac_get_addr(b->m);
        CHECK(aa != ab);
        CHECK((aa == DUP) != (ab == DUP));
        CHECK_EQ(EV(a, ADDR_CHANGED) + EV(b, ADDR_CHANGED), 1);
        CHECK(sta_stats(c).addr_notice_tx >= 1);
        CHECK(sta_stats(a).addr_notice_rx + sta_stats(b).addr_notice_rx >= 1);
        CHECK(knows(c, aa, "TESTA"));
        CHECK(knows(c, ab, "TESTB"));
        /* no more reports after the move */
        uint64_t tx = sta_stats(c).addr_notice_tx;
        net_run(&n, 10000);
        CHECK_EQ(sta_stats(c).addr_notice_tx, tx);
        CHECK_EQ(EV(a, ADDR_CHANGED) + EV(b, ADDR_CHANGED), 1);
        net_free(&n);
    }
}

/* The observer knows the first station only from its first HELLO, which
 * was tentative, and that HELLO is older than the probe time: the first
 * station still keeps the address when a hidden newcomer shows up. */
static void test_hidden_newcomer_long_interval(void)
{
    for (uint64_t seed = 1; seed <= 20; seed++) {
        struct net n;
        struct fart_mac_config ca = peer(DUP, true, "TESTA", seed);
        struct fart_mac_config cb = peer(DUP, true, "TESTB", 300 + seed);
        struct fart_mac_config cc = peer(7, false, "TESTC", 600 + seed);

        ca.hello_interval_ms = cb.hello_interval_ms = 20000;
        cc.hello_interval_ms = 20000;
        memset(&n, 0, sizeof(n));
        struct sta *a = net_add(&n, &ca, NULL);
        struct sta *c = net_add(&n, &cc, NULL);
        net_run(&n, 6000);
        CHECK(a->ntx[FART_FT_HELLO] <= 2 && knows(c, DUP, "TESTA"));
        struct sta *b = net_add(&n, &cb, NULL);
        n.cut[0][2] = n.cut[2][0] = true;
        net_run(&n, 60000);
        CHECK_EQ(fart_mac_get_addr(a->m), DUP);
        CHECK(fart_mac_get_addr(b->m) != DUP);
        CHECK_EQ(EV(a, ADDR_CHANGED), 0);
        net_free(&n);
    }
}

/* Hidden pair, both fixed: both get the warning from the report of C. */
static void test_hidden_fixed(void)
{
    struct net n;
    struct fart_mac_config ca = peer(DUP, false, "TESTA", 1);
    struct fart_mac_config cb = peer(DUP, false, "TESTB", 2);
    struct fart_mac_config cc = peer(7, false, "TESTC", 3);

    memset(&n, 0, sizeof(n));
    struct sta *a = net_add(&n, &ca, NULL);
    struct sta *b = net_add(&n, &cb, NULL);
    struct sta *c = net_add(&n, &cc, NULL);
    n.cut[0][1] = n.cut[1][0] = true;
    net_run(&n, 15000);
    CHECK_EQ(fart_mac_get_addr(a->m), DUP);
    CHECK_EQ(fart_mac_get_addr(b->m), DUP);
    /* the report names one UID: the other station knows that it loses */
    CHECK(info(a).conflict != info(b).conflict);
    CHECK(sta_stats(c).addr_notice_tx >= 1);
    net_free(&n);
}

/* A station that starts again (new UID, same address) is not a conflict. */
static void test_restart_is_no_conflict(void)
{
    struct net n;
    struct fart_mac_config ca = peer(DUP, true, "TESTA", 1);
    struct fart_mac_config cc = peer(7, false, "TESTC", 3);

    memset(&n, 0, sizeof(n));
    struct sta *a = net_add(&n, &ca, NULL);
    struct sta *c = net_add(&n, &cc, NULL);
    net_run(&n, 6000);
    for (int i = 0; i < 3; i++) {
        fart_mac_destroy(a->m);
        ca.seed += 17; /* a new UID */
        a->on_air = false;
        a->m = fart_mac_create(&ca, &rig_ops, a);
        net_run(&n, 7000);
    }
    CHECK_EQ(sta_stats(c).addr_notice_tx, 0);
    CHECK_EQ(fart_mac_get_addr(a->m), DUP);
    CHECK(knows(c, DUP, "TESTA"));
    net_free(&n);
}

/* ----------------------------------------------------------- hotspot */

static struct fart_mac_config hotspot(void)
{
    struct fart_mac_config c = rig_cfg(FART_MAC_ROLE_HOTSPOT, 1, "TESTH",
                                       FART_MAC_AUTH_OFF, false);
    static const uint8_t ip[4] = { 10, 73, 0, 1 };
    static const uint8_t first[4] = { 10, 73, 0, 10 };

    c.net_name = "TEST-NET";
    memcpy(c.ipv4, ip, 4);
    c.ipv4_prefix = 24;
    memcpy(c.pool.ipv4_first, first, 4);
    c.pool.ipv4_count = 20;
    c.pool.ipv4_prefix = 24;
    return c;
}

static struct fart_mac_config client(fart_addr_t addr, bool automatic,
                                     const char *cs, uint64_t seed)
{
    struct fart_mac_config c = rig_cfg(FART_MAC_ROLE_CLIENT, addr, cs,
                                       FART_MAC_AUTH_OFF, false);

    c.addr_auto = automatic;
    c.seed = seed;
    c.join_request = FART_REQ_IPV4;
    return c;
}

/* Two clients that do not hear each other have the same address. The
 * second JOIN gets REJECT "address in use", the client moves and joins
 * with its new address. The first client keeps address and lease. */
static void test_hotspot_join_conflict(void)
{
    struct net n;
    struct fart_mac_config ch = hotspot();
    struct fart_mac_config ca = client(DUP, true, "TESTA", 11);
    struct fart_mac_config cb = client(DUP, true, "TESTB", 12);

    memset(&n, 0, sizeof(n));
    struct sta *h = net_add(&n, &ch, NULL);
    struct sta *a = net_add(&n, &ca, NULL);
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 10000));
    net_run(&n, 4000);
    struct sta *b = net_add(&n, &cb, NULL);
    n.cut[1][2] = n.cut[2][1] = true;
    CHECK(net_until_state(&n, b, FART_ASSOC_ASSOCIATED, 15000));
    CHECK_EQ(fart_mac_get_addr(a->m), DUP);
    CHECK(fart_mac_get_addr(b->m) != DUP);
    CHECK_EQ(EV(a, ADDR_CHANGED), 0);
    CHECK(EV(b, ADDR_CHANGED) >= 1);
    CHECK(sta_assoc(a).state == FART_ASSOC_ASSOCIATED);
    /* two clients, two IPv4 addresses */
    struct fart_mac_client cl[8];
    CHECK_EQ(fart_mac_get_clients(h->m, cl, 8), 2);
    CHECK(memcmp(sta_assoc(a).ipv4, sta_assoc(b).ipv4, 4) != 0);
    net_free(&n);
}

/* A client that takes a new address keeps its lease and its IPv4
 * address: the slot of the hotspot belongs to the callsign. */
static void test_client_renumber_keeps_lease(void)
{
    struct net n;
    struct fart_mac_config ch = hotspot();
    struct fart_mac_config ca = client(DUP, true, "TESTA", 11);

    memset(&n, 0, sizeof(n));
    struct sta *h = net_add(&n, &ch, NULL);
    struct sta *a = net_add(&n, &ca, NULL);
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 10000));
    uint8_t ip[4];
    memcpy(ip, sta_assoc(a).ipv4, 4);
    int dis = EV(a, DISASSOCIATED);

    CHECK_EQ(fart_mac_set_addr(a->m, FART_ADDR_NONE, true), 0);
    fart_addr_t na = fart_mac_get_addr(a->m);
    CHECK(na != DUP);
    net_run(&n, 6000);
    CHECK(sta_assoc(a).state == FART_ASSOC_ASSOCIATED);
    CHECK_EQ(EV(a, DISASSOCIATED), dis);
    CHECK(memcmp(ip, sta_assoc(a).ipv4, 4) == 0);
    struct fart_mac_client cl[8];
    size_t nc = fart_mac_get_clients(h->m, cl, 8);
    int active = 0;
    for (size_t i = 0; i < nc; i++)
        if (cl[i].active) {
            active++;
            CHECK_EQ(cl[i].addr, na);
            CHECK(memcmp(cl[i].ipv4, ip, 4) == 0);
        }
    CHECK_EQ(active, 1);
    net_free(&n);
}

/* A client with a fixed address that is in use: it does not move, it
 * shows the conflict, and it does not get in. */
static void test_hotspot_join_fixed(void)
{
    struct net n;
    struct fart_mac_config ch = hotspot();
    struct fart_mac_config ca = client(DUP, false, "TESTA", 11);
    struct fart_mac_config cb = client(DUP, false, "TESTB", 12);

    memset(&n, 0, sizeof(n));
    net_add(&n, &ch, NULL);
    struct sta *a = net_add(&n, &ca, NULL);
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 10000));
    struct sta *b = net_add(&n, &cb, NULL);
    n.cut[1][2] = n.cut[2][1] = true;
    CHECK(net_until_state(&n, b, FART_ASSOC_REJECTED, 15000));
    CHECK_EQ(sta_assoc(b).reject_reason, FART_REJECT_ADDR_IN_USE);
    CHECK_EQ(fart_mac_get_addr(b->m), DUP);
    CHECK(info(b).conflict);
    CHECK(sta_assoc(a).state == FART_ASSOC_ASSOCIATED);
    net_free(&n);
}

/* A station takes the address of the hotspot: the hotspot never moves. */
static void test_hotspot_address_taken(void)
{
    struct net n;
    struct fart_mac_config ch = hotspot();
    struct fart_mac_config ca = client(1, true, "TESTA", 11);

    memset(&n, 0, sizeof(n));
    struct sta *h = net_add(&n, &ch, NULL);
    net_run(&n, 5000);
    struct sta *a = net_add(&n, &ca, NULL);
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 15000));
    CHECK_EQ(fart_mac_get_addr(h->m), 1);
    CHECK(fart_mac_get_addr(a->m) != 1);
    CHECK_EQ(sta_assoc(a).hotspot, 1);
    /* a hotspot can not have an automatic address */
    ch.addr_auto = true;
    CHECK(fart_mac_config_check(&ch, NULL) != 0);
    CHECK_EQ(fart_mac_set_addr(h->m, FART_ADDR_NONE, true), -1);
    CHECK_EQ(fart_mac_set_addr(h->m, 5, true), -1);
    net_free(&n);
}

/* ---------------------------------------------------- silent hotspot */

static struct fart_mac_wake wake(const struct sta *s)
{
    struct fart_mac_wake w;

    fart_mac_get_wake(s->m, &w);
    return w;
}

/* A silent hotspot hears two stations with one address that do not hear
 * each other. Neither is its client, so no periodic BEACON runs: the
 * report must leave in a BEACON of its own, and the hotspot is silent
 * again after it. */
static void test_silent_hotspot_reports(void)
{
    for (uint64_t seed = 1; seed <= 20; seed++) {
        struct net n;
        struct fart_mac_config ch = hotspot();
        struct fart_mac_config ca = peer(DUP, true, "TESTA", seed);
        struct fart_mac_config cb = peer(DUP, true, "TESTB", 300 + seed);

        ch.beacon_mode = FART_MAC_BEACON_SILENT;
        ch.seed = 600 + seed;
        memset(&n, 0, sizeof(n));
        struct sta *h = net_add(&n, &ch, NULL);
        net_run(&n, 3000);
        CHECK_EQ(sta_stats(h).tx_mpdu, 0);
        struct sta *a = net_add(&n, &ca, NULL);
        net_run(&n, 5000);
        struct sta *b = net_add(&n, &cb, NULL);
        n.cut[1][2] = n.cut[2][1] = true;
        net_run(&n, 15000);
        fart_addr_t aa = fart_mac_get_addr(a->m), ab = fart_mac_get_addr(b->m);
        CHECK(aa != ab);
        CHECK((aa == DUP) != (ab == DUP));
        CHECK_EQ(EV(a, ADDR_CHANGED) + EV(b, ADDR_CHANGED), 1);
        CHECK(sta_stats(h).addr_notice_tx >= 1);
        CHECK(sta_stats(a).addr_notice_rx + sta_stats(b).addr_notice_rx >= 1);
        /* the report was an answer, not a periodic BEACON, and the
         * hotspot never woke up */
        CHECK_EQ(wake(h).hs_state, FART_MAC_HS_SILENT);
        CHECK_EQ(wake(h).wakes, 0);
        CHECK_EQ(wake(h).tx_beacon_periodic, 0);
        CHECK_EQ(wake(h).tx_beacon_id, 0);
        CHECK(wake(h).tx_beacon_reply >= 1);
        /* and it is silent again */
        net_run(&n, 3000);
        uint64_t tx = sta_stats(h).tx_mpdu;
        net_run(&n, 30000);
        CHECK_EQ(sta_stats(h).tx_mpdu, tx);
        net_free(&n);
    }
}

/* A station that is not a client comes with the address of a silent
 * hotspot. The hotspot defends its address with a BEACON and goes
 * silent again. The station moves. */
static void test_silent_hotspot_defends(void)
{
    for (uint64_t seed = 1; seed <= 20; seed++) {
        struct net n;
        struct fart_mac_config ch = hotspot();
        struct fart_mac_config ca = peer(1, true, "TESTA", seed);

        ch.beacon_mode = FART_MAC_BEACON_SILENT;
        ch.seed = 600 + seed;
        memset(&n, 0, sizeof(n));
        struct sta *h = net_add(&n, &ch, NULL);
        net_run(&n, 3000);
        struct sta *a = net_add(&n, &ca, NULL);
        net_run(&n, 6000);
        CHECK_EQ(fart_mac_get_addr(h->m), 1);
        CHECK(fart_mac_get_addr(a->m) != 1);
        CHECK_EQ(EV(a, ADDR_CHANGED), 1);
        CHECK(sta_stats(h).addr_defend >= 1);
        CHECK_EQ(wake(h).hs_state, FART_MAC_HS_SILENT);
        CHECK_EQ(wake(h).tx_beacon_periodic, 0);
        CHECK_EQ(wake(h).tx_beacon_id, 0);
        CHECK(wake(h).tx_beacon_reply >= 1);
        net_run(&n, 3000);
        uint64_t tx = sta_stats(h).tx_mpdu;
        net_run(&n, 30000);
        CHECK_EQ(sta_stats(h).tx_mpdu, tx);
        net_free(&n);
    }
}

int main(void)
{
    (void)rig_db;
    RUN(test_hash);
    RUN(test_claim_cmp);
    RUN(test_claim_tlv);
    RUN(test_both_start);
    RUN(test_newcomer_moves);
    RUN(test_fixed_wins);
    RUN(test_two_fixed);
    RUN(test_data_frame_with_own_address);
    RUN(test_hidden_pair);
    RUN(test_hidden_newcomer_long_interval);
    RUN(test_hidden_fixed);
    RUN(test_restart_is_no_conflict);
    RUN(test_hotspot_join_conflict);
    RUN(test_client_renumber_keeps_lease);
    RUN(test_hotspot_join_fixed);
    RUN(test_hotspot_address_taken);
    RUN(test_silent_hotspot_reports);
    RUN(test_silent_hotspot_defends);
    TEST_END();
}
