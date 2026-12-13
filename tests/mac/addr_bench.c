/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * How long two stations share one node address: the time from the start
 * of the second station to the moment both have different addresses, on
 * the perfect channel of hotspot_rig.h, for many seeds. Prints one CSV
 * row per run and a summary per scenario.
 *
 *   addr_bench [RUNS] [HELLO_MS] [CSV_FILE]
 *
 *   start     both stations start within one second (the same callsign
 *             hash on two units that are switched on together)
 *   newcomer  one station runs for 60 s (or 2.5 HELLO intervals), then
 *             the second starts
 *   hidden    as newcomer, but the two do not hear each other: a third
 *             station hears both and reports the conflict
 *   hotspot   as hidden, the third station is a hotspot and both are
 *             its clients: the JOIN is refused
 */
#include <stdlib.h>
#include <string.h>

#include "hotspot_rig.h"
#include "test_util.h"

#define DUP 0x1234u

enum scen { S_START, S_NEWCOMER, S_HIDDEN, S_HOTSPOT, S_N };
static const char *const scen_name[S_N] = { "start", "newcomer", "hidden",
                                            "hotspot" };

struct result {
    double t_s;        /* second station started -> two addresses */
    int moved_a, moved_b;
};

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static struct fart_mac_config sta_cfg(uint8_t role, fart_addr_t addr,
                                      bool automatic, const char *cs,
                                      uint64_t seed, uint32_t hello_ms)
{
    struct fart_mac_config c = rig_cfg(role, addr, cs, FART_MAC_AUTH_OFF,
                                       false);

    c.addr_auto = automatic;
    c.seed = seed;
    c.hello_interval_ms = hello_ms;
    if (role == FART_MAC_ROLE_CLIENT)
        c.join_request = FART_REQ_IPV4;
    if (role == FART_MAC_ROLE_HOTSPOT) {
        static const uint8_t ip[4] = { 10, 73, 0, 1 };
        static const uint8_t first[4] = { 10, 73, 0, 10 };

        c.net_name = "BENCH";
        memcpy(c.ipv4, ip, 4);
        c.ipv4_prefix = 24;
        memcpy(c.pool.ipv4_first, first, 4);
        c.pool.ipv4_count = 20;
        c.pool.ipv4_prefix = 24;
    }
    return c;
}

static bool run(enum scen sc, uint64_t seed, uint32_t hello_ms,
                struct result *r)
{
    struct net n;
    uint8_t role = sc == S_HOTSPOT ? FART_MAC_ROLE_CLIENT : FART_MAC_ROLE_PEER;
    struct fart_mac_config ca = sta_cfg(role, DUP, true, "TESTA", seed,
                                        hello_ms);
    struct fart_mac_config cb = sta_cfg(role, DUP, true, "TESTB",
                                        7000 + seed, hello_ms);
    struct fart_mac_config cc =
        sta_cfg(sc == S_HOTSPOT ? FART_MAC_ROLE_HOTSPOT : FART_MAC_ROLE_PEER,
                1, false, "TESTC", 9000 + seed, hello_ms);
    struct sta *a, *b, *c = NULL;
    unsigned limit_ms = 20u * hello_ms, t = 0;
    bool ok = false;

    memset(&n, 0, sizeof(n));
    if (sc == S_HIDDEN || sc == S_HOTSPOT)
        c = net_add(&n, &cc, NULL);
    a = net_add(&n, &ca, NULL);
    /* long enough for the first station to be known: its HELLO heard,
     * and as a client its association done (it waits for a BEACON) */
    if (sc != S_START)
        net_run(&n, hello_ms * 5u / 2u > 60000u ? hello_ms * 5u / 2u : 60000u);
    b = net_add(&n, &cb, NULL);
    if (c)
        n.cut[a->idx][b->idx] = n.cut[b->idx][a->idx] = true;
    for (t = 0; t < limit_ms; t++) {
        net_step(&n);
        if (fart_mac_get_addr(a->m) != fart_mac_get_addr(b->m)) {
            ok = true;
            break;
        }
    }
    /* The hotspot case is over when the second client is associated. */
    if (ok && sc == S_HOTSPOT)
        for (; t < limit_ms && sta_assoc(b).state != FART_ASSOC_ASSOCIATED; t++)
            net_step(&n);
    r->t_s = (t + 1) / 1000.0;
    r->moved_a = a->ev[FART_MAC_EV_ADDR_CHANGED];
    r->moved_b = b->ev[FART_MAC_EV_ADDR_CHANGED];
    /* nobody moves again */
    net_run(&n, 3u * hello_ms);
    if (a->ev[FART_MAC_EV_ADDR_CHANGED] + b->ev[FART_MAC_EV_ADDR_CHANGED] !=
        r->moved_a + r->moved_b ||
        fart_mac_get_addr(a->m) == fart_mac_get_addr(b->m))
        ok = false;
    net_free(&n);
    return ok;
}

int main(int argc, char **argv)
{
    int runs = argc > 1 ? atoi(argv[1]) : 200;
    uint32_t hello_ms = argc > 2 ? (uint32_t)atoi(argv[2]) : 10000u;
    FILE *csv = argc > 3 ? fopen(argv[3], "w") : NULL;
    double *t = malloc((size_t)runs * sizeof(*t));

    (void)rig_db;
    (void)net_until_state;
    (void)sta_stats;
    if (csv)
        fprintf(csv, "scenario,hello_ms,seed,resolved,t_s,moved_a,moved_b\n");
    printf("HELLO interval %u ms, %d runs per scenario (simulated, perfect "
           "channel)\n", hello_ms, runs);
    printf("%-9s %8s %8s %8s %8s  %s\n", "scenario", "median_s", "p95_s",
           "max_s", "failed", "who moved (first / second / both)");
    for (int sc = 0; sc < S_N; sc++) {
        int fail = 0, ma = 0, mb = 0, both = 0;

        for (int i = 0; i < runs; i++) {
            struct result r;
            bool ok = run((enum scen)sc, (uint64_t)i + 1, hello_ms, &r);

            t[i] = r.t_s;
            fail += !ok;
            both += r.moved_a && r.moved_b;
            ma += r.moved_a && !r.moved_b;
            mb += r.moved_b && !r.moved_a;
            if (csv)
                fprintf(csv, "%s,%u,%d,%d,%.3f,%d,%d\n", scen_name[sc],
                        hello_ms, i + 1, ok, r.t_s, r.moved_a, r.moved_b);
        }
        qsort(t, (size_t)runs, sizeof(*t), cmp_double);
        printf("%-9s %8.2f %8.2f %8.2f %8d  %d / %d / %d\n", scen_name[sc],
               t[runs / 2], t[(runs * 95) / 100 < runs ? (runs * 95) / 100
                                                       : runs - 1],
               t[runs - 1], fail, ma, mb, both);
        CHECK_EQ(fail, 0);
        /* a station that is on air for a minute never moves for a
         * newcomer */
        if (sc != S_START)
            CHECK_EQ(ma + both, 0);
    }
    if (csv)
        fclose(csv);
    free(t);
    TEST_END();
}
