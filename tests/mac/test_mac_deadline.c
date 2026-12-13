/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The next deadline of the MAC (fart_mac_next_deadline()): a station that
 * skips the ticks before it, by the rules of fart/mac.h, sends and
 * delivers the same frames at the same sample indices as a station that
 * is ticked at every block. Each network runs twice on the perfect
 * channel of hotspot_rig.h, once with every tick and once lazily, and
 * the traces (frames sent, MSDUs delivered, events, with their sample
 * index) must be equal. The lazy run must also leave most ticks out
 * while the network is idle.
 */
#include <string.h>

#include "hotspot_rig.h"
#include "test_util.h"

static const char *const CS[] = { "TESTH", "TESTA", "TESTB", "TESTC" };

struct result {
    uint64_t trace[NSTA];
    unsigned skipped[NSTA];
    unsigned sent;
};

static struct fart_mac_config peer_cfg(fart_addr_t addr, const char *cs)
{
    return rig_cfg(FART_MAC_ROLE_PEER, addr, cs, FART_MAC_AUTH_OFF, false);
}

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
    /* short leases: the renewal runs several times */
    c.lease_time_s = 20;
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

/* Queue a test MSDU of `s` for `dst`, after the tick of the block before
 * (the rule of fart/mac.h for a lazy caller). */
static void send_one(struct net *n, struct sta *s, fart_addr_t dst,
                     unsigned k, struct result *r)
{
    uint8_t msdu[60];

    for (size_t i = 0; i < sizeof(msdu); i++)
        msdu[i] = (uint8_t)(k * 7u + i);
    s->kick = true;
    net_step(n);
    if (fart_mac_send(s->m, dst, FART_PT_TEST, msdu, sizeof(msdu)) == 0)
        r->sent++;
}

static void collect(const struct net *n, struct result *r)
{
    for (int i = 0; i < n->n; i++) {
        r->trace[i] = n->s[i].trace;
        r->skipped[i] = n->s[i].skipped;
    }
}

/* Three peers, 0 sends to 1 every 0.7 s for 10 s, then 20 s idle. */
static void run_peers(bool lazy, struct result *r)
{
    struct net n;

    memset(&n, 0, sizeof(n));
    memset(r, 0, sizeof(*r));
    for (int i = 0; i < 3; i++) {
        struct fart_mac_config c = peer_cfg((fart_addr_t)(i + 1), CS[i]);
        struct sta *s = net_add(&n, &c, NULL);

        s->lazy = lazy;
    }
    net_run(&n, 3000);
    for (unsigned k = 0; k < 14; k++) {
        send_one(&n, &n.s[0], 2, k, r);
        net_run(&n, 700);
    }
    net_run(&n, 20000);
    collect(&n, r);
    net_free(&n);
}

/* A hotspot and two clients with signatures and leases of 20 s: JOIN,
 * ACCEPT, renewals, traffic of a client to the hotspot. */
static void run_hotspot(uint8_t mode, bool lazy, struct result *r)
{
    struct fart_keydb db;
    struct net n;

    memset(&n, 0, sizeof(n));
    memset(r, 0, sizeof(*r));
    rig_db(&db, CS, 3);
    {
        struct fart_mac_config c = hs_cfg(mode);
        net_add(&n, &c, &db)->lazy = lazy;
    }
    for (int i = 1; i < 3; i++) {
        struct fart_mac_config c = cl_cfg((fart_addr_t)(i + 1), CS[i]);
        net_add(&n, &c, &db)->lazy = lazy;
    }
    net_run(&n, 6000);
    for (unsigned k = 0; k < 10; k++) {
        send_one(&n, &n.s[1], 1, k, r);
        net_run(&n, 900);
    }
    net_run(&n, 45000);
    collect(&n, r);
    net_free(&n);
    fart_keydb_free(&db);
}

static void same(const struct result *a, const struct result *b, int nsta,
                 unsigned steps)
{
    CHECK_EQ(a->sent, b->sent);
    CHECK(a->sent > 0);
    for (int i = 0; i < nsta; i++) {
        CHECK(a->trace[i] == b->trace[i]);
        if (a->trace[i] != b->trace[i])
            fprintf(stderr, "station %d: traces differ\n", i);
        CHECK_EQ(a->skipped[i], 0);
        /* the lazy station sleeps through most blocks */
        CHECK(b->skipped[i] > steps / 2);
        printf("  station %d: %u of %u ticks left out\n", i, b->skipped[i],
               steps);
    }
}

static void test_peers(void)
{
    struct result a, b;

    run_peers(false, &a);
    run_peers(true, &b);
    same(&a, &b, 3, 3000 + 14 * 701 + 20000);
}

static void test_hotspot_periodic(void)
{
    struct result a, b;

    run_hotspot(FART_MAC_BEACON_PERIODIC, false, &a);
    run_hotspot(FART_MAC_BEACON_PERIODIC, true, &b);
    same(&a, &b, 3, 6000 + 10 * 901 + 45000);
}

static void test_hotspot_silent(void)
{
    struct result a, b;

    run_hotspot(FART_MAC_BEACON_SILENT_ID, false, &a);
    run_hotspot(FART_MAC_BEACON_SILENT_ID, true, &b);
    same(&a, &b, 3, 6000 + 10 * 901 + 45000);
}

/* While a frame waits for the channel the MAC needs every tick, and an
 * idle MAC at most 250 ms (the housekeeping) ahead. */
static void test_deadline_values(void)
{
    struct net n;
    struct fart_mac_config c = peer_cfg(1, "TESTA");
    struct sta *s;
    uint8_t msdu[10] = { 0 };

    memset(&n, 0, sizeof(n));
    s = net_add(&n, &c, NULL);
    CHECK(fart_mac_next_deadline(s->m) <= n.now); /* no tick yet */
    net_run(&n, 3000);
    unsigned ahead = 0;

    for (unsigned k = 0; k < 2000; k++) {
        fart_sample_t d = fart_mac_next_deadline(s->m);

        ahead += d > n.now + B;
        CHECK(d <= n.now + RATE / 4u + B);
        net_step(&n);
    }
    CHECK(ahead > 1900);
    /* a peer without a partner does not queue: broadcast */
    CHECK_EQ(fart_mac_send(s->m, FART_ADDR_BROADCAST, FART_PT_TEST, msdu,
                           sizeof(msdu)), 0);
    CHECK(fart_mac_next_deadline(s->m) <= n.now);
    net_free(&n);
}

int main(void)
{
    RUN(test_deadline_values);
    RUN(test_peers);
    RUN(test_hotspot_periodic);
    RUN(test_hotspot_silent);
    TEST_END();
}
