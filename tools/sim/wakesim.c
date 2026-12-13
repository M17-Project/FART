/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fart-wakesim: simulation of the silent hotspot and of the client
 * probing. One hotspot and up to 24 clients, the real MAC code, real
 * Ed25519 signatures, the exact airtime of the PHY profile. The medium
 * is ideal except for collisions: two bursts that overlap are lost for
 * everybody (no capture). A station can be cut off the medium (out of
 * range) in both directions. One step is one block of about 1 ms.
 *
 *   fart-wakesim [options] SCENARIO
 *
 *   idle     the hotspot alone for --duration s: airtime and BEACON count
 *   join     a client starts 20 to 30 s after the hotspot: time from its
 *            start to ACCEPT, over --seeds seeds
 *   walkin   a client scans out of range for 300 to 360 s, then comes in
 *            range: time from then to ACCEPT
 *   multi    --clients clients start at the same moment: time until the
 *            last one has its ACCEPT
 *   vanish   an associated client disappears without LEAVE: time until
 *            the hotspot is silent, BEACON frames after the loss
 *   hello    --clients associated clients for --duration s: airtime of
 *            BEACON, HELLO and JOIN / ACCEPT
 *
 * Options:
 *   --mode periodic|silent|silent-id   beacon mode (default silent)
 *   --profile N         PHY profile for the airtime (default 1)
 *   --seeds N           seeds 1..N (default 200; idle and hello: 1)
 *   --seed S            first seed (default 1)
 *   --clients N         clients (multi: default 4, hello: default 10)
 *   --duration S        idle / hello: simulated seconds (default 3600)
 *   --hello-ms MS       mac.hello_interval_ms of all stations (10000)
 *   --assoc-hello-ms MS client: HELLO interval while associated (0 = same)
 *   --scan-max-ms MS    client: longest probe interval (0 = 30000)
 *   --presence-ms MS    hotspot: presence timeout (0 = 3.5 HELLO intervals)
 *   --unsigned          control frames without signature
 *   --csv FILE          one row per seed: scenario,mode,seed,metric,value
 *   --check             exit 1 if a result is outside the expected range
 *                       (used by ctest with a few seeds)
 *
 * The summary on stdout has median, 95th percentile and maximum.
 */
#include <getopt.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fart/crypto.h"
#include "fart/mac.h"
#include "fart/phy.h"
#include "mac_frame.h"

#define NMAX 25
#define NET  0x4D17u

static const char *const CALLS[NMAX] = {
    "N0CALL-1", "N0CALL-A", "N0CALL-B", "N0CALL-C", "N0CALL-D", "N0CALL-E",
    "N0CALL-F", "N0CALL-G", "N0CALL-H", "N0CALL-I", "N0CALL-J", "N0CALL-K",
    "N0CALL-L", "N0CALL-M", "N0CALL-N", "N0CALL-O", "N0CALL-P", "N0CALL-Q",
    "N0CALL-R", "N0CALL-S", "N0CALL-T", "N0CALL-U", "N0CALL-V", "N0CALL-W",
    "N0CALL-X" };

struct opts {
    const char *scen;
    uint8_t mode;
    unsigned profile;
    unsigned seeds;
    uint64_t seed0;
    int clients;
    double duration;
    uint32_t hello_ms, assoc_hello_ms, scan_max_ms, presence_ms;
    bool unsigned_;
    FILE *csv;
    bool check;
};

struct sim;

static uint64_t splitmix_seed(uint64_t seed, int i);

static void no_rx(void *user, const uint8_t *frame, size_t len,
                  const struct fart_phy_rx_meta *meta)
{
    (void)user; (void)frame; (void)len; (void)meta;
}

struct sta {
    struct sim *sim;
    int idx;
    fart_mac_t *m;
    struct fart_keypair kp;
    uint64_t rnd;
    bool started;
    bool on_air, collided;
    fart_sample_t t1;
    uint8_t frame[2048];
    size_t len;
    uint64_t air[32];          /* airtime by frame type, samples */
    unsigned ntx[32];
    fart_sample_t assoc_at;    /* first ASSOCIATED event, 0 = none */
};

struct sim {
    const struct opts *o;
    uint32_t rate, block;
    fart_phy_t *phy;
    struct fart_keydb db;
    struct sta s[NMAX];
    int n;
    fart_sample_t now;
    bool cut[NMAX];            /* station i is off the medium */
};

static size_t cb_airtime(void *u, size_t len)
{
    struct sta *s = u;
    return s->sim->phy->ops->airtime(s->sim->phy, len);
}

static int cb_transmit(void *u, const uint8_t *mpdu, size_t len)
{
    struct sta *s = u;
    struct sim *sim = s->sim;
    uint8_t type = mpdu[0] & 0x1F;
    size_t air = cb_airtime(u, len);

    if (s->on_air || len > sizeof(s->frame))
        return -1;
    s->on_air = true;
    s->collided = false;
    s->t1 = sim->now + air;
    memcpy(s->frame, mpdu, len);
    s->len = len;
    s->air[type] += air;
    s->ntx[type]++;
    for (int i = 0; i < sim->n; i++) {
        struct sta *o = &sim->s[i];
        if (o != s && o->on_air && !sim->cut[i] && !sim->cut[s->idx]) {
            o->collided = true;
            s->collided = true;
        }
    }
    return 0;
}

static void cb_deliver(void *u, fart_addr_t src, uint8_t pt,
                       const uint8_t *msdu, size_t len)
{
    (void)u; (void)src; (void)pt; (void)msdu; (void)len;
}

static void cb_event(void *u, int ev, fart_addr_t a)
{
    struct sta *s = u;

    (void)a;
    if (ev == FART_MAC_EV_ASSOCIATED && !s->assoc_at)
        s->assoc_at = s->sim->now;
}

static int cb_sign(void *u, const uint8_t *msg, size_t len, uint8_t sig[64])
{
    struct sta *s = u;
    fart_sign(&s->kp, msg, len, sig);
    return 0;
}

static int cb_verify(void *u, const uint8_t key_id[8], const uint8_t *msg,
                     size_t len, const uint8_t sig[64],
                     struct fart_mac_key_info *info)
{
    struct sta *s = u;
    const struct fart_known_key *k = fart_keydb_find_id(&s->sim->db, key_id);

    if (!k)
        return FART_VERIFY_UNKNOWN_KEY;
    if (fart_verify(k->pub, msg, len, sig) != 0)
        return FART_VERIFY_BAD_SIG;
    snprintf(info->callsign, sizeof(info->callsign), "%s", k->callsign);
    info->flags = (k->flags & FART_KEY_FLAG_HOTSPOT) ? FART_MAC_KEY_F_HOTSPOT
                                                     : 0;
    return FART_VERIFY_OK;
}

static bool cb_has_key(void *u, const char *callsign)
{
    struct sta *s = u;
    return fart_keydb_has_callsign(&s->sim->db, callsign);
}

static void cb_random(void *u, uint8_t *buf, size_t len)
{
    struct sta *s = u;

    for (size_t i = 0; i < len; i++) {
        s->rnd = s->rnd * 6364136223846793005ull + 1442695040888963407ull;
        buf[i] = (uint8_t)(s->rnd >> 56);
    }
}

static const struct fart_mac_ops ops = {
    .airtime = cb_airtime, .transmit = cb_transmit, .deliver = cb_deliver,
    .event = cb_event, .sign = cb_sign, .verify = cb_verify,
    .callsign_has_key = cb_has_key, .random = cb_random,
};

static void key_of(struct fart_keypair *kp, int idx)
{
    uint8_t seed[FART_SEED_LEN];

    for (size_t i = 0; i < sizeof(seed); i++)
        seed[i] = (uint8_t)(0x50 + 11 * idx + i);
    fart_key_from_seed(kp, seed);
}

/* Station i: 0 is the hotspot, the others are clients. Not started. */
static void sim_init(struct sim *sim, const struct opts *o, int nclients,
                     uint64_t seed)
{
    const struct fart_phy_profile *pr =
        fart_phy_profile_get(o->profile);
    static const uint8_t ip[4] = { 10, 73, 0, 1 }, first[4] = { 10, 73, 0, 10 };

    memset(sim, 0, sizeof(*sim));
    sim->o = o;
    sim->rate = pr->sample_rate;
    sim->block = pr->sample_rate / 1000u;
    struct fart_phy_config pc = { .sample_rate = pr->sample_rate,
                                  .profile = o->profile, .rx_cb = no_rx };
    sim->phy = fart_phy_create(&pc);
    if (!sim->phy) {
        fprintf(stderr, "fart-wakesim: no PHY profile %u\n", o->profile);
        exit(2);
    }
    sim->n = 1 + nclients;
    fart_keydb_init(&sim->db);
    for (int i = 0; i < sim->n; i++) {
        struct sta *s = &sim->s[i];
        struct fart_mac_config c;

        s->sim = sim;
        s->idx = i;
        s->rnd = splitmix_seed(seed, i);
        key_of(&s->kp, i);
        fart_keydb_add(&sim->db, CALLS[i], s->kp.pub,
                       i == 0 ? FART_KEY_FLAG_HOTSPOT : 0);
        memset(&c, 0, sizeof(c));
        c.addr = (fart_addr_t)(1 + i);
        c.network_id = NET;
        c.callsign = CALLS[i];
        c.sample_rate = sim->rate;
        c.max_mpdu = 1600;
        c.seed = seed * 1000003u + (uint64_t)i;
        c.block_samples = sim->block;
        c.hello_interval_ms = o->hello_ms;
        c.auth_mode = o->unsigned_ ? FART_MAC_AUTH_OFF : FART_MAC_AUTH_REQUIRE;
        c.auth_sign = !o->unsigned_;
        c.auth_time0_ms = 1790000000000ull;
        fart_key_id(s->kp.pub, c.auth_key_id);
        if (i == 0) {
            c.role = FART_MAC_ROLE_HOTSPOT;
            c.net_name = "FART-NET";
            memcpy(c.ipv4, ip, 4);
            c.ipv4_prefix = 24;
            memcpy(c.pool.ipv4_first, first, 4);
            c.pool.ipv4_count = 50;
            c.pool.ipv4_prefix = 24;
            c.beacon_mode = o->mode;
            c.presence_timeout_ms = o->presence_ms;
        } else {
            c.role = FART_MAC_ROLE_CLIENT;
            c.join_request = FART_REQ_IPV4;
            c.scan_max_ms = o->scan_max_ms;
            c.assoc_hello_interval_ms = o->assoc_hello_ms;
        }
        s->m = fart_mac_create(&c, &ops, s);
        if (!s->m) {
            fprintf(stderr, "fart-wakesim: MAC configuration refused\n");
            exit(2);
        }
    }
}

static void sim_free(struct sim *sim)
{
    for (int i = 0; i < sim->n; i++)
        fart_mac_destroy(sim->s[i].m);
    sim->phy->ops->destroy(sim->phy);
    fart_keydb_free(&sim->db);
}

/* One block for all started stations. */
static void sim_step(struct sim *sim)
{
    bool air[NMAX];

    sim->now += sim->block;
    for (int i = 0; i < sim->n; i++) {
        struct sta *s = &sim->s[i];
        if (!s->on_air || s->t1 > sim->now)
            continue;
        s->on_air = false;
        fart_mac_tx_done(s->m, sim->now);
        if (sim->cut[i])
            continue;
        for (int k = 0; k < sim->n; k++) {
            struct sta *o = &sim->s[k];
            if (o == s || !o->started || sim->cut[k])
                continue;
            if (s->collided)
                fart_mac_rx_bad(o->m, s->t1);
            else
                fart_mac_rx(o->m, s->frame, s->len, s->t1, -60.0f, 20.0f);
        }
    }
    for (int i = 0; i < sim->n; i++)
        air[i] = sim->s[i].on_air && !sim->cut[i];
    for (int i = 0; i < sim->n; i++) {
        bool busy = false;
        if (!sim->s[i].started)
            continue;
        for (int k = 0; k < sim->n; k++)
            if (k != i && air[k] && !sim->cut[i])
                busy = true;
        fart_mac_tick(sim->s[i].m, sim->now, busy, 0.0f);
    }
}

static void sim_run(struct sim *sim, double secs)
{
    fart_sample_t end = sim->now + (fart_sample_t)(secs * sim->rate);
    while (sim->now < end)
        sim_step(sim);
}

static struct fart_mac_wake wake_of(const struct sta *s)
{
    struct fart_mac_wake w;
    fart_mac_get_wake(s->m, &w);
    return w;
}

static int assoc_state(const struct sta *s)
{
    struct fart_mac_assoc a;
    fart_mac_get_assoc(s->m, &a);
    return a.state;
}

/* Run until station s is associated, at most `secs`. Seconds or -1. */
static double until_assoc(struct sim *sim, struct sta *s, double secs)
{
    fart_sample_t t0 = sim->now;
    fart_sample_t end = sim->now + (fart_sample_t)(secs * sim->rate);

    while (sim->now < end) {
        if (assoc_state(s) == FART_ASSOC_ASSOCIATED)
            return (double)(sim->now - t0) / sim->rate;
        sim_step(sim);
    }
    return -1.0;
}

/* deterministic per seed and station */
static uint64_t splitmix_seed(uint64_t seed, int i)
{
    uint64_t z = seed * 0x9E3779B97F4A7C15ull + (uint64_t)i * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

static double urand(uint64_t *st)
{
    *st = *st * 6364136223846793005ull + 1442695040888963407ull;
    return (double)(*st >> 11) * (1.0 / 9007199254740992.0);
}

/* ------------------------------------------------------------ results */

struct series {
    const char *name, *unit;
    double *v;
    unsigned n, fail;
};

static void series_add(struct series *s, double x)
{
    if (x < 0) {
        s->fail++;
        return;
    }
    s->v = realloc(s->v, (s->n + 1) * sizeof(double));
    s->v[s->n++] = x;
}

static int cmpd(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static double quant(const struct series *s, double q)
{
    if (!s->n)
        return NAN;
    double *t = malloc(s->n * sizeof(double));
    memcpy(t, s->v, s->n * sizeof(double));
    qsort(t, s->n, sizeof(double), cmpd);
    double pos = q * (s->n - 1);
    unsigned i = (unsigned)pos;
    double r = i + 1 < s->n ? t[i] + (pos - i) * (t[i + 1] - t[i]) : t[i];
    free(t);
    return r;
}

static void series_print(const struct opts *o, const struct series *s)
{
    printf("%-8s %-9s %-34s n=%-4u median %8.3f  p95 %8.3f  max %8.3f %s",
           o->scen, fart_mac_beacon_mode_name(o->mode), s->name, s->n,
           quant(s, 0.5), quant(s, 0.95), quant(s, 1.0), s->unit);
    if (s->fail)
        printf("  (%u failed)", s->fail);
    printf("\n");
}

static void csv_row(const struct opts *o, uint64_t seed, const char *metric,
                    double v)
{
    if (o->csv)
        fprintf(o->csv, "%s,%s,%u,%u,%u,%u,%d,%llu,%s,%.6f\n", o->scen,
                fart_mac_beacon_mode_name(o->mode), o->profile,
                o->assoc_hello_ms, o->scan_max_ms, o->presence_ms,
                o->clients, (unsigned long long)seed, metric, v);
}

static int bad;

static void expect(const struct opts *o, const char *what, bool ok)
{
    if (o->check && !ok) {
        fprintf(stderr, "fart-wakesim: CHECK FAILED: %s\n", what);
        bad = 1;
    }
}

/* ----------------------------------------------------------- scenarios */

static void sc_idle(const struct opts *o)
{
    struct sim sim;

    sim_init(&sim, o, 0, o->seed0);
    sim.s[0].started = true;
    sim_run(&sim, o->duration);
    struct sta *h = &sim.s[0];
    double air = 0;
    for (int t = 0; t < 32; t++)
        air += (double)h->air[t];
    double pct = 100.0 * air / ((double)o->duration * sim.rate);
    struct fart_mac_wake w = wake_of(h);
    printf("%-8s %-9s duration %.0f s: %u BEACON (%llu periodic, %llu id), "
           "airtime %.3f s = %.4f %%\n", o->scen,
           fart_mac_beacon_mode_name(o->mode), o->duration,
           h->ntx[FART_FT_BEACON], (unsigned long long)w.tx_beacon_periodic,
           (unsigned long long)w.tx_beacon_id, air / sim.rate, pct);
    csv_row(o, o->seed0, "beacons", h->ntx[FART_FT_BEACON]);
    csv_row(o, o->seed0, "airtime_pct", pct);
    if (o->mode == FART_MAC_BEACON_SILENT)
        expect(o, "a silent hotspot alone sends nothing", air == 0);
    sim_free(&sim);
}

static void sc_join(const struct opts *o)
{
    struct series lat = { "join latency from client start", "s", NULL, 0, 0 };
    struct series bc = { "BEACON frames of the hotspot", "", NULL, 0, 0 };

    for (unsigned k = 0; k < o->seeds; k++) {
        uint64_t seed = o->seed0 + k, r = splitmix_seed(seed, 99);
        struct sim sim;

        sim_init(&sim, o, 1, seed);
        sim.s[0].started = true;
        sim_run(&sim, 20.0 + 10.0 * urand(&r));
        unsigned b0 = sim.s[0].ntx[FART_FT_BEACON];
        sim.s[1].started = true;
        double t = until_assoc(&sim, &sim.s[1], 120.0);
        series_add(&lat, t);
        series_add(&bc, sim.s[0].ntx[FART_FT_BEACON] - b0);
        csv_row(o, seed, "join_s", t);
        sim_free(&sim);
    }
    series_print(o, &lat);
    series_print(o, &bc);
    expect(o, "every client joined", lat.fail == 0);
    /* probe, answer, 1.5 s for the answers of other hotspots, JOIN */
    expect(o, "join p95 below 4.5 s", quant(&lat, 0.95) < 4.5);
    free(lat.v);
    free(bc.v);
}

static void sc_walkin(const struct opts *o)
{
    struct series lat = { "join latency after coming in range", "s", NULL,
                          0, 0 };

    for (unsigned k = 0; k < o->seeds; k++) {
        uint64_t seed = o->seed0 + k, r = splitmix_seed(seed, 98);
        struct sim sim;

        sim_init(&sim, o, 1, seed);
        sim.s[0].started = sim.s[1].started = true;
        sim.cut[1] = true;
        sim_run(&sim, 300.0 + 60.0 * urand(&r));
        sim.cut[1] = false;
        double t = until_assoc(&sim, &sim.s[1], 300.0);
        series_add(&lat, t);
        csv_row(o, seed, "walkin_s", t);
        sim_free(&sim);
    }
    series_print(o, &lat);
    expect(o, "every client joined", lat.fail == 0);
    expect(o, "walk-in max not above scan_max + 3 s",
           quant(&lat, 1.0) <= (o->scan_max_ms ? o->scan_max_ms : FART_MAC_DEF_SCAN_MAX_MS) *
                                1.25e-3 + 3.0);
    free(lat.v);
}

static void sc_multi(const struct opts *o)
{
    struct series all = { "time until all clients joined", "s", NULL, 0, 0 };
    struct series one = { "join latency of one client", "s", NULL, 0, 0 };
    struct series rep = { "answer BEACON frames", "", NULL, 0, 0 };

    for (unsigned k = 0; k < o->seeds; k++) {
        uint64_t seed = o->seed0 + k;
        struct sim sim;

        sim_init(&sim, o, o->clients, seed);
        sim.s[0].started = true;
        sim_run(&sim, 10.0);
        fart_sample_t t0 = sim.now;
        for (int i = 1; i < sim.n; i++)
            sim.s[i].started = true;
        double tall = -1;
        fart_sample_t end = sim.now + (fart_sample_t)120 * sim.rate;
        while (sim.now < end) {
            bool done = true;
            for (int i = 1; i < sim.n; i++)
                done = done && sim.s[i].assoc_at;
            if (done) {
                tall = (double)(sim.now - t0) / sim.rate;
                break;
            }
            sim_step(&sim);
        }
        series_add(&all, tall);
        csv_row(o, seed, "all_joined_s", tall);
        for (int i = 1; i < sim.n; i++)
            if (sim.s[i].assoc_at)
                series_add(&one, (double)(sim.s[i].assoc_at - t0) / sim.rate);
        series_add(&rep, (double)wake_of(&sim.s[0]).tx_beacon_reply);
        sim_free(&sim);
    }
    series_print(o, &all);
    series_print(o, &one);
    series_print(o, &rep);
    expect(o, "all clients joined in every run", all.fail == 0);
    free(all.v);
    free(one.v);
    free(rep.v);
}

static void sc_vanish(const struct opts *o)
{
    struct series ts = { "time from loss to silent", "s", NULL, 0, 0 };
    struct series bc = { "BEACON frames after the loss", "", NULL, 0, 0 };

    for (unsigned k = 0; k < o->seeds; k++) {
        uint64_t seed = o->seed0 + k, r = splitmix_seed(seed, 97);
        struct sim sim;

        sim_init(&sim, o, 1, seed);
        sim.s[0].started = sim.s[1].started = true;
        if (until_assoc(&sim, &sim.s[1], 60.0) < 0) {
            series_add(&ts, -1);
            sim_free(&sim);
            continue;
        }
        sim_run(&sim, 30.0 + 30.0 * urand(&r));
        unsigned b0 = sim.s[0].ntx[FART_FT_BEACON];
        sim.cut[1] = true;
        fart_sample_t t0 = sim.now;
        double t = -1;
        fart_sample_t end = sim.now + (fart_sample_t)900 * sim.rate;
        while (sim.now < end) {
            if (wake_of(&sim.s[0]).hs_state != FART_MAC_HS_AWAKE) {
                t = (double)(sim.now - t0) / sim.rate;
                break;
            }
            sim_step(&sim);
        }
        series_add(&ts, t);
        series_add(&bc, sim.s[0].ntx[FART_FT_BEACON] - b0);
        csv_row(o, seed, "silent_after_s", t);
        csv_row(o, seed, "beacons_after_loss", sim.s[0].ntx[FART_FT_BEACON] - b0);
        sim_free(&sim);
    }
    series_print(o, &ts);
    series_print(o, &bc);
    if (o->mode != FART_MAC_BEACON_PERIODIC)
        expect(o, "the hotspot went silent in every run", ts.fail == 0);
    free(ts.v);
    free(bc.v);
}

static void sc_hello(const struct opts *o)
{
    struct sim sim;
    double cat[3] = { 0 }; /* BEACON, HELLO, JOIN + ACCEPT */

    sim_init(&sim, o, o->clients, o->seed0);
    for (int i = 0; i < sim.n; i++)
        sim.s[i].started = true;
    sim_run(&sim, 60.0); /* all associated */
    for (int i = 0; i < sim.n; i++)
        memset(sim.s[i].air, 0, sizeof(sim.s[i].air));
    int assoc = 0;
    for (int i = 1; i < sim.n; i++)
        assoc += assoc_state(&sim.s[i]) == FART_ASSOC_ASSOCIATED;
    sim_run(&sim, o->duration);
    for (int i = 0; i < sim.n; i++) {
        cat[0] += (double)sim.s[i].air[FART_FT_BEACON];
        cat[1] += (double)sim.s[i].air[FART_FT_HELLO];
        cat[2] += (double)(sim.s[i].air[FART_FT_JOIN] +
                           sim.s[i].air[FART_FT_ACCEPT]);
    }
    double tot = o->duration * sim.rate;
    printf("%-8s %-9s %d clients (%d associated), client HELLO %u ms: "
           "BEACON %.3f %%, HELLO %.3f %%, JOIN+ACCEPT %.3f %%, sum %.3f %%\n",
           o->scen, fart_mac_beacon_mode_name(o->mode), o->clients, assoc,
           o->assoc_hello_ms ? o->assoc_hello_ms : o->hello_ms,
           100 * cat[0] / tot, 100 * cat[1] / tot, 100 * cat[2] / tot,
           100 * (cat[0] + cat[1] + cat[2]) / tot);
    csv_row(o, o->seed0, "beacon_pct", 100 * cat[0] / tot);
    csv_row(o, o->seed0, "hello_pct", 100 * cat[1] / tot);
    csv_row(o, o->seed0, "join_accept_pct", 100 * cat[2] / tot);
    csv_row(o, o->seed0, "sum_pct", 100 * (cat[0] + cat[1] + cat[2]) / tot);
    expect(o, "all clients associated", assoc == o->clients);
    sim_free(&sim);
}

/* --------------------------------------------------------------- main */

static void usage(FILE *f)
{
    fprintf(f, "usage: fart-wakesim [--mode periodic|silent|silent-id] "
               "[--profile N] [--seeds N] [--seed S] [--clients N] "
               "[--duration S] [--hello-ms MS] [--assoc-hello-ms MS] "
               "[--scan-max-ms MS] [--presence-ms MS] [--unsigned] "
               "[--csv FILE] [--check] idle|join|walkin|multi|vanish|hello\n");
}

int main(int argc, char **argv)
{
    struct opts o = { .mode = FART_MAC_BEACON_SILENT, .profile = 1,
                      .seeds = 200, .seed0 = 1, .clients = -1,
                      .duration = 3600, .hello_ms = 10000 };
    bool seeds_set = false;
    enum { O_MODE = 256, O_PROFILE, O_SEEDS, O_SEED, O_CLIENTS, O_DUR,
           O_HELLO, O_AHELLO, O_SCAN, O_PRES, O_UNSIGNED, O_CSV, O_CHECK };
    static const struct option lo[] = {
        { "mode", 1, 0, O_MODE }, { "profile", 1, 0, O_PROFILE },
        { "seeds", 1, 0, O_SEEDS }, { "seed", 1, 0, O_SEED },
        { "clients", 1, 0, O_CLIENTS }, { "duration", 1, 0, O_DUR },
        { "hello-ms", 1, 0, O_HELLO }, { "assoc-hello-ms", 1, 0, O_AHELLO },
        { "scan-max-ms", 1, 0, O_SCAN }, { "presence-ms", 1, 0, O_PRES },
        { "unsigned", 0, 0, O_UNSIGNED }, { "csv", 1, 0, O_CSV },
        { "check", 0, 0, O_CHECK }, { "help", 0, 0, 'h' }, { 0, 0, 0, 0 } };
    int c;

    while ((c = getopt_long(argc, argv, "h", lo, NULL)) != -1) {
        switch (c) {
        case O_MODE:
            if (!strcmp(optarg, "periodic"))
                o.mode = FART_MAC_BEACON_PERIODIC;
            else if (!strcmp(optarg, "silent"))
                o.mode = FART_MAC_BEACON_SILENT;
            else if (!strcmp(optarg, "silent-id"))
                o.mode = FART_MAC_BEACON_SILENT_ID;
            else {
                usage(stderr);
                return 2;
            }
            break;
        case O_PROFILE: o.profile = (unsigned)atoi(optarg); break;
        case O_SEEDS: o.seeds = (unsigned)atoi(optarg); seeds_set = true; break;
        case O_SEED: o.seed0 = strtoull(optarg, NULL, 0); break;
        case O_CLIENTS: o.clients = atoi(optarg); break;
        case O_DUR: o.duration = atof(optarg); break;
        case O_HELLO: o.hello_ms = (uint32_t)atoi(optarg); break;
        case O_AHELLO: o.assoc_hello_ms = (uint32_t)atoi(optarg); break;
        case O_SCAN: o.scan_max_ms = (uint32_t)atoi(optarg); break;
        case O_PRES: o.presence_ms = (uint32_t)atoi(optarg); break;
        case O_UNSIGNED: o.unsigned_ = true; break;
        case O_CSV:
            o.csv = fopen(optarg, "a");
            if (!o.csv) {
                perror(optarg);
                return 2;
            }
            break;
        case O_CHECK: o.check = true; break;
        case 'h': usage(stdout); return 0;
        default: usage(stderr); return 2;
        }
    }
    if (optind != argc - 1) {
        usage(stderr);
        return 2;
    }
    o.scen = argv[optind];
    if (!fart_phy_profile_get(o.profile)) {
        fprintf(stderr, "fart-wakesim: no PHY profile %u\n", o.profile);
        return 2;
    }
    if (o.clients < 0)
        o.clients = !strcmp(o.scen, "hello") ? 10 : 4;
    if (o.clients < 1 || o.clients > NMAX - 1) {
        fprintf(stderr, "fart-wakesim: 1 to %d clients\n", NMAX - 1);
        return 2;
    }
    if (!seeds_set && (!strcmp(o.scen, "idle") || !strcmp(o.scen, "hello")))
        o.seeds = 1;
    if (!strcmp(o.scen, "idle"))
        sc_idle(&o);
    else if (!strcmp(o.scen, "join"))
        sc_join(&o);
    else if (!strcmp(o.scen, "walkin"))
        sc_walkin(&o);
    else if (!strcmp(o.scen, "multi"))
        sc_multi(&o);
    else if (!strcmp(o.scen, "vanish"))
        sc_vanish(&o);
    else if (!strcmp(o.scen, "hello"))
        sc_hello(&o);
    else {
        usage(stderr);
        return 2;
    }
    if (o.csv)
        fclose(o.csv);
    return bad;
}
