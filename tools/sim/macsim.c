/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Frame-level multi-station MAC simulator. See macsim.h. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fart/crypto.h"
#include "macsim.h"
#include "mac_frame.h"

/* Hotspot mode: wall clock at sample 0, 2026-01-01 00:00:00 UTC in ms.
 * A fixed value, so that the counters of the signatures look like real
 * ones and every run gives the same bytes. */
#define HOTSPOT_TIME0_MS 1767225600000ull

#define N_MAX MACSIM_MAX_STATIONS

struct sim;

struct burst {
    bool active;
    int  src;
    fart_sample_t t0, t1;        /* on air in [t0, t1) */
    bool rxd[N_MAX];             /* receiver r has the frame             */
    size_t len;
    uint8_t *buf;
    bool corrupt[N_MAX];         /* overlap or half-duplex at receiver r */
    bool nosync[N_MAX];          /* r could not even find the burst      */
    bool counted;                /* unicast DATA or RTS in the window    */
    uint8_t prof;                /* PHY profile, 0 = not known           */
    int  dst;                    /* station index of the destination     */
};

struct station {
    struct sim *sim;
    int id;
    fart_mac_t *mac;
    uint32_t phase;              /* its ticks are at T + phase           */
    struct burst on_air;         /* the burst this station sends now     */
    fart_sample_t last_end;      /* end of its last burst, 0 = none      */
    bool chain;                  /* the next DATA burst continues an
                                    access (after RTS, BLOCK_ACK_REQ or
                                    a DATA frame of an aggregate)        */
    double next_arrival;         /* Poisson traffic, in samples          */
    uint32_t tx_seq;
    uint32_t rx_seq[N_MAX];      /* last sequence delivered, per source  */
    bool     rx_any[N_MAX];
    uint64_t msdu_delivered, bytes_delivered; /* as a source             */
    double   lat_sum, lat_max;
    struct fart_keypair kp;      /* hotspot mode: key of this station    */
    uint64_t rnd;                /* hotspot mode: state of cb_random()   */
    bool     left;               /* hotspot mode: LEAVE asked            */
};

struct sim {
    struct macsim_config c;
    struct station st[N_MAX];
    struct flowsim *flows;       /* c.nflows > 0                         */
    fart_mac_t *macs[N_MAX];
    fart_sample_t now;
    fart_sample_t warm;
    uint64_t rng;
    struct burst *pend;          /* finished bursts waiting for delivery */
    size_t n_pend, cap_pend;
    double *lat;
    size_t n_lat, cap_lat;
    uint64_t attempts, collisions, dup;
    uint64_t busy_blocks, blocks;
    struct fart_keydb keys;      /* hotspot mode: the known keys         */
};

static uint64_t splitmix64(uint64_t x)
{
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

static double rnd(struct sim *s) /* uniform in [0, 1) */
{
    s->rng = splitmix64(s->rng);
    return (double)(s->rng >> 11) * (1.0 / 9007199254740992.0);
}

size_t macsim_airtime(const struct macsim_config *c, size_t len)
{
    if (c->airtime_fn)
        return c->airtime_fn(c->airtime_user, len);
    return ((size_t)c->overhead_syms + 8u * len) * c->sps;
}

size_t macsim_id_len(const struct macsim_config *c)
{
    return (c->mac.flags & FART_MAC_F_CALLSIGN_ALL) ? FART_CALLSIGN_FIELD_LEN
                                                    : 0u;
}

void macsim_config_default(struct macsim_config *c, int n)
{
    memset(c, 0, sizeof(*c));
    c->n = n;
    c->sample_rate = 250000;
    c->block = 500;
    c->sps = 4;
    c->overhead_syms = 250;
    c->max_mpdu = 1600;
    c->seed = 1;
    c->duration_s = 1800.0;
    c->warmup_s = 10.0;
    c->msdu_len = 1500;
    c->traffic = MACSIM_TRAFFIC_RING;
    c->mac.network_id = 0x4D17;
    c->mac.flags = FART_MAC_F_NO_HELLO;
    for (int a = 0; a < N_MAX; a++)
        for (int b = 0; b < N_MAX; b++)
            c->reach[a][b] = a != b;
}

void macsim_hide(struct macsim_config *c, int a, int b)
{
    c->reach[a][b] = 0;
    c->reach[b][a] = 0;
}

/* ------------------------------------------------------- MAC callbacks */

/* Profile of station i; 0 = one profile for all (no profile model). */
static uint8_t st_prof(const struct macsim_config *c, int i)
{
    if (!c->airtime_profile_fn)
        return 0;
    return c->profile[i] ? c->profile[i] : c->base_profile;
}

/* Airtime on profile p; 0 = the common airtime. */
static size_t air_of(const struct macsim_config *c, uint8_t p, size_t len)
{
    if (p && c->airtime_profile_fn)
        return c->airtime_profile_fn(c->airtime_profile_user, p, len);
    return macsim_airtime(c, len);
}

static size_t cb_airtime(void *user, size_t len)
{
    struct station *x = user;
    return air_of(&x->sim->c, st_prof(&x->sim->c, x->id), len);
}

static size_t cb_airtime_profile(void *user, uint8_t p, size_t len)
{
    struct station *x = user;
    return p ? air_of(&x->sim->c, p, len) : 0;
}

static int burst_start(struct station *x, const uint8_t *mpdu, size_t len,
                       uint8_t prof)
{
    struct sim *s = x->sim;
    struct burst *b = &x->on_air;
    struct fart_frame_hdr h;

    if (b->active)
        return -1;
    memset(b, 0, sizeof(*b));
    b->active = true;
    b->src = x->id;
    b->prof = prof;
    /* The radio puts the burst on air tx_delay after the tick. */
    b->t0 = s->now + x->phase + s->c.tx_delay;
    if (s->c.tx_late > 0.0 && rnd(s) < s->c.tx_late)
        b->t0 += s->c.block;
    b->t1 = b->t0 + air_of(&s->c, prof, len);
    b->len = len;
    b->buf = malloc(len);
    memcpy(b->buf, mpdu, len);
    if (s->c.frame_fn) {
        struct macsim_frame f = {
            .station = x->id, .tx = true, .crc_ok = true, .t0 = b->t0,
            .t1 = b->t1, .now = s->now, .mpdu = b->buf, .len = len,
        };
        s->c.frame_fn(s->c.frame_user, &f);
    }
    b->dst = -1;
    if (fart_frame_parse(mpdu, len, &h) == 0 &&
        (h.type == FART_FT_DATA || h.type == FART_FT_RTS ||
         h.type == FART_FT_BLOCK_ACK_REQ) &&
        h.dst != FART_ADDR_BROADCAST && h.dst >= 1 && h.dst <= s->c.n) {
        b->dst = h.dst - 1;
        /* DATA after RTS/CTS or after BLOCK_ACK_REQ, and the second and
         * later DATA frames of an aggregate are not a new access. */
        b->counted = s->now >= s->warm && !x->chain;
        x->chain = h.type != FART_FT_DATA ||
                   (h.flags & (FART_FF_AGG | FART_FF_BA_REQ)) == FART_FF_AGG;
    } else {
        x->chain = false;
    }

    for (int j = 0; j < s->c.n; j++) {
        struct burst *o = &s->st[j].on_air;
        if (j == x->id || !o->active || o->t1 <= b->t0)
            continue;
        /* Half-duplex: j is on air, it can not hear us, and we can not
         * hear the rest of its burst. */
        b->corrupt[j] = b->nosync[j] = true;
        o->corrupt[x->id] = o->nosync[x->id] = true;
        /* Overlap at every receiver that hears both. */
        for (int r = 0; r < s->c.n; r++) {
            if (r == j || r == x->id)
                continue;
            if (s->c.reach[j][r] && s->c.reach[x->id][r]) {
                o->corrupt[r] = true;
                b->corrupt[r] = true;
                if (o->t0 < b->t0)
                    b->nosync[r] = true; /* receiver is locked on o */
                else if (!o->nosync[r])
                    b->nosync[r] = true; /* same start: one bad frame */
            }
        }
    }
    /* tx_delay is the pipeline of the radio, which the MAC knows as its
     * turnaround time. A radio does not report it per burst. */
    return 0;
}

static int cb_transmit(void *user, const uint8_t *mpdu, size_t len)
{
    struct station *x = user;

    return burst_start(x, mpdu, len, st_prof(&x->sim->c, x->id));
}

static int cb_transmit_profile(void *user, const uint8_t *mpdu, size_t len,
                               uint8_t prof)
{
    struct station *x = user;

    if (!prof || air_of(&x->sim->c, prof, len) == 0)
        return -1;
    return burst_start(x, mpdu, len, prof);
}

static void cb_deliver(void *user, fart_addr_t src, uint8_t pt,
                       const uint8_t *msdu, size_t len)
{
    struct station *x = user;
    struct sim *s = x->sim;

    if (s->flows) {
        flowsim_deliver(s->flows, x->id, src, pt, msdu, len, s->now);
        return;
    }
    size_t off = s->c.payload == MACSIM_PAYLOAD_TEST ? 0 : MACSIM_IP_HDR_LEN;
    uint8_t want = off ? FART_PT_IPV4 : FART_PT_TEST;
    if (pt != want || len < off + 12 || src < 1 || src > s->c.n)
        return;
    msdu += off;
    int si = src - 1;
    if (s->c.traffic == MACSIM_TRAFFIC_BCAST && x->id != (si + 1) % s->c.n)
        return; /* count a broadcast at one receiver only */
    uint64_t enq = 0;
    for (int i = 0; i < 8; i++)
        enq |= (uint64_t)msdu[i] << (8 * i);
    uint32_t seq = fart_get32(msdu + 8);
    if (x->rx_any[si] && seq <= x->rx_seq[si])
        s->dup++;
    x->rx_any[si] = true;
    x->rx_seq[si] = seq;
    if (s->now < s->warm)
        return;
    struct station *from = &s->st[si];
    double lat = (double)(s->now - enq);
    from->msdu_delivered++;
    from->bytes_delivered += len;
    from->lat_sum += lat;
    if (lat > from->lat_max)
        from->lat_max = lat;
    if (s->n_lat == s->cap_lat) {
        s->cap_lat = s->cap_lat ? 2 * s->cap_lat : 4096;
        s->lat = realloc(s->lat, s->cap_lat * sizeof(*s->lat));
    }
    s->lat[s->n_lat++] = lat;
}

static const struct fart_mac_ops sim_ops = {
    .airtime = cb_airtime,
    .transmit = cb_transmit,
    .deliver = cb_deliver,
};

/* stations on PHY profiles of one group */
static const struct fart_mac_ops sim_prof_ops = {
    .airtime = cb_airtime,
    .transmit = cb_transmit,
    .deliver = cb_deliver,
    .airtime_profile = cb_airtime_profile,
    .transmit_profile = cb_transmit_profile,
};

/* ---------------------------------- hotspot mode: signatures (no secrecy)
 * The hooks of the MAC, connected to fart/crypto.h as in the daemon. All
 * stations share one known-keys database. */

static int cb_sign(void *user, const uint8_t *msg, size_t len,
                   uint8_t sig[FART_AUTH_SIG_LEN])
{
    struct station *x = user;

    fart_sign(&x->kp, msg, len, sig);
    return 0;
}

static int cb_verify(void *user, const uint8_t key_id[FART_AUTH_KEYID_LEN],
                     const uint8_t *msg, size_t len,
                     const uint8_t sig[FART_AUTH_SIG_LEN],
                     struct fart_mac_key_info *info)
{
    struct station *x = user;
    const struct fart_known_key *k = fart_keydb_find_id(&x->sim->keys, key_id);

    if (!k)
        return FART_VERIFY_UNKNOWN_KEY;
    if (fart_verify(k->pub, msg, len, sig) != 0)
        return FART_VERIFY_BAD_SIG;
    if (k->flags & FART_KEY_FLAG_DENY)
        return FART_VERIFY_DENIED;
    snprintf(info->callsign, sizeof(info->callsign), "%s", k->callsign);
    info->flags = (k->flags & FART_KEY_FLAG_HOTSPOT) ? FART_MAC_KEY_F_HOTSPOT
                                                     : 0;
    return FART_VERIFY_OK;
}

static bool cb_has_key(void *user, const char *callsign)
{
    struct station *x = user;
    return fart_keydb_has_callsign(&x->sim->keys, callsign);
}

/* Challenge and nonce bytes from the seed: the run stays deterministic. */
static void cb_random(void *user, uint8_t *buf, size_t len)
{
    struct station *x = user;

    for (size_t i = 0; i < len; i++) {
        x->rnd = splitmix64(x->rnd);
        buf[i] = (uint8_t)(x->rnd >> 56);
    }
}

static const struct fart_mac_ops hotspot_ops = {
    .airtime = cb_airtime,
    .transmit = cb_transmit,
    .deliver = cb_deliver,
    .sign = cb_sign,
    .verify = cb_verify,
    .callsign_has_key = cb_has_key,
    .random = cb_random,
};

/* Role, key and pools of station `i` in the hotspot mode. */
static void hotspot_setup(struct sim *s, struct station *x,
                          struct fart_mac_config *mc, const char *callsign)
{
    static const uint8_t pool6[2] = { 0xFD, 0x00 };
    uint8_t seed[FART_SEED_LEN];
    int i = x->id;

    for (size_t k = 0; k < sizeof(seed); k++)
        seed[k] = (uint8_t)(0x51 + 13 * i + (int)k);
    fart_key_from_seed(&x->kp, seed);
    fart_key_id(x->kp.pub, mc->auth_key_id);
    if (!(s->c.hotspot_outsider && i == s->c.n - 1))
        fart_keydb_add(&s->keys, callsign, x->kp.pub,
                       i == 0 ? FART_KEY_FLAG_HOTSPOT : 0);
    x->rnd = splitmix64(s->c.seed * 7919ull + (uint64_t)i);

    mc->flags &= ~FART_MAC_F_NO_HELLO;
    if (mc->hello_interval_ms == 0)
        mc->hello_interval_ms = 2000;
    mc->auth_mode = FART_MAC_AUTH_REQUIRE;
    mc->auth_sign = true;
    mc->auth_time0_ms = HOTSPOT_TIME0_MS;
    memset(&mc->pool, 0, sizeof(mc->pool));
    if (i > 0) {
        mc->role = FART_MAC_ROLE_CLIENT;
        mc->ipv4_prefix = 0; /* the address comes with the ACCEPT */
        mc->join_request = FART_REQ_IPV4 | FART_REQ_IPV6 | FART_REQ_DTN_IPN |
                           FART_REQ_DTN_EID;
        return;
    }
    mc->role = FART_MAC_ROLE_HOTSPOT;
    mc->net_name = "SIM-NET";
    mc->ipv4[0] = 10, mc->ipv4[1] = 73, mc->ipv4[2] = 0, mc->ipv4[3] = 1;
    mc->ipv4_prefix = 24;
    memcpy(mc->pool.ipv4_first, mc->ipv4, 4);
    mc->pool.ipv4_first[3] = 10;
    mc->pool.ipv4_count = MACSIM_MAX_STATIONS;
    mc->pool.ipv4_prefix = 24;
    memcpy(mc->pool.gateway, mc->ipv4, 4);
    memcpy(mc->pool.ipv6_prefix, pool6, sizeof(pool6)); /* fd00:73::/48 */
    mc->pool.ipv6_prefix[3] = 0x73;
    mc->pool.ipv6_prefix_len = 48;
    mc->pool.ipv6_client_len = 64;
    memcpy(mc->pool.dns4[0], mc->ipv4, 4);           /* DNS: the hotspot */
    mc->pool.dns4_n = 1;
    memcpy(mc->pool.dns6[0], mc->pool.ipv6_prefix, 16); /* fd00:73::53 */
    mc->pool.dns6[0][15] = 0x53;
    mc->pool.dns6_n = 1;
    mc->pool.ipn_first = 7300;
    mc->pool.ipn_count = MACSIM_MAX_STATIONS;
    mc->pool.dtn_domain = "sim.test";
}

/* -------------------------------------------------------------- traffic */

/* Internet checksum (RFC 1071) of a buffer, with a start sum. */
static uint16_t inet_sum(const uint8_t *p, size_t n, uint32_t sum)
{
    for (size_t i = 0; i + 1 < n; i += 2)
        sum += (uint32_t)p[i] << 8 | p[i + 1];
    if (n & 1)
        sum += (uint32_t)p[n - 1] << 8;
    while (sum >> 16)
        sum = (sum & 0xFFFFu) + (sum >> 16);
    return (uint16_t)~sum;
}

static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

/* IPv4 + ICMP echo request or UDP header in front of the test data.
 * Station i has the address 10.73.0.(i+1), as the HELLO says. */
static void build_ip(struct sim *s, uint8_t *buf, int src, fart_addr_t dst,
                     uint32_t seq, const uint8_t *src_ip)
{
    size_t n = s->c.msdu_len;
    bool udp = s->c.payload == MACSIM_PAYLOAD_UDP;
    uint8_t *ip = buf, *l4 = buf + 20;

    memset(ip, 0, 20);
    ip[0] = 0x45;
    put_be16(ip + 2, (uint16_t)n);
    put_be16(ip + 4, (uint16_t)seq);       /* identification */
    put_be16(ip + 6, 0x4000);              /* DF */
    ip[8] = 64;
    ip[9] = udp ? 17 : 1;
    ip[12] = 10, ip[13] = 73, ip[14] = 0, ip[15] = (uint8_t)(src + 1);
    if (src_ip)
        memcpy(ip + 12, src_ip, 4); /* the address of the lease */
    if (dst == FART_ADDR_BROADCAST)
        ip[16] = 10, ip[17] = 73, ip[18] = 0, ip[19] = 255;
    else
        ip[16] = 10, ip[17] = 73, ip[18] = 0, ip[19] = (uint8_t)dst;
    put_be16(ip + 10, inet_sum(ip, 20, 0));

    if (udp) {
        put_be16(l4, (uint16_t)(40000 + src));
        put_be16(l4 + 2, 9);
        put_be16(l4 + 4, (uint16_t)(n - 20));
        put_be16(l4 + 6, 0);
        uint32_t ps = ((uint32_t)ip[12] << 8 | ip[13]) +
                      ((uint32_t)ip[14] << 8 | ip[15]) +
                      ((uint32_t)ip[16] << 8 | ip[17]) +
                      ((uint32_t)ip[18] << 8 | ip[19]) + 17u +
                      (uint32_t)(n - 20);
        uint16_t c = inet_sum(l4, n - 20, ps);
        put_be16(l4 + 6, c ? c : 0xFFFF);
    } else {
        l4[0] = 8; /* echo request */
        l4[1] = 0;
        put_be16(l4 + 2, 0);
        put_be16(l4 + 4, (uint16_t)(src + 1)); /* identifier */
        put_be16(l4 + 6, (uint16_t)seq);
        put_be16(l4 + 2, inet_sum(l4, n - 20, 0));
    }
}

static void enqueue(struct sim *s, struct station *x)
{
    uint8_t buf[FART_MAC_MSDU_MAX];
    fart_addr_t dst;
    struct fart_mac_assoc as;
    const uint8_t *src_ip = NULL;

    if (s->c.hotspot) {
        /* Closed network: only a client with a lease can send DATA. */
        fart_mac_get_assoc(x->mac, &as);
        if (x->id == 0 || x->left || as.state != FART_ASSOC_ASSOCIATED)
            return;
        if (as.has_ipv4)
            src_ip = as.ipv4;
    }
    switch (s->c.hotspot ? MACSIM_TRAFFIC_SINK : s->c.traffic) {
    case MACSIM_TRAFFIC_SINK:
        if (x->id == 0)
            return;
        dst = 1;
        break;
    case MACSIM_TRAFFIC_BCAST:
        dst = FART_ADDR_BROADCAST;
        break;
    default:
        dst = (fart_addr_t)((x->id + 1) % s->c.n + 1);
        break;
    }
    size_t off = s->c.payload == MACSIM_PAYLOAD_TEST ? 0 : MACSIM_IP_HDR_LEN;
    memset(buf, 0xA5, s->c.msdu_len);
    for (int i = 0; i < 8; i++)
        buf[off + i] = (uint8_t)(s->now >> (8 * i));
    fart_put32(buf + off + 8, ++x->tx_seq);
    if (off) {
        build_ip(s, buf, x->id, dst, x->tx_seq, src_ip);
        fart_mac_send(x->mac, dst, FART_PT_IPV4, buf, s->c.msdu_len);
    } else {
        fart_mac_send(x->mac, dst, FART_PT_TEST, buf, s->c.msdu_len);
    }
}

static void traffic(struct sim *s)
{
    if (s->flows) {
        flowsim_tick(s->flows, s->now);
        return;
    }
    for (int i = 0; i < s->c.n; i++) {
        struct station *x = &s->st[i];
        if (s->c.load_pps <= 0.0) {
            /* saturated: a full aggregate always waits */
            size_t want = s->c.mac.agg_max_frames > 1
                              ? s->c.mac.agg_max_frames : 1u;
            for (size_t k = fart_mac_queue_len(x->mac); k < want; k++)
                enqueue(s, x);
            continue;
        }
        while (x->next_arrival <= (double)s->now) {
            enqueue(s, x);
            x->next_arrival += -log(1.0 - rnd(s)) * s->c.sample_rate /
                               s->c.load_pps;
        }
    }
}

/* ---------------------------------------------------------------- medium */

static void pend_push(struct sim *s, const struct burst *b)
{
    if (s->n_pend == s->cap_pend) {
        s->cap_pend = s->cap_pend ? 2 * s->cap_pend : 16;
        s->pend = realloc(s->pend, s->cap_pend * sizeof(*s->pend));
    }
    s->pend[s->n_pend++] = *b;
}

/* Hand the burst to the receivers whose PHY has it by the tick at T: a
 * receiver gets a frame in its first tick at or after the end of the
 * burst and the latency of its PHY. Returns true when no receiver is
 * left. */
static bool deliver_burst(struct sim *s, struct burst *b, fart_sample_t T)
{
    fart_sample_t ready = b->t1 +
        (fart_sample_t)s->c.rx_latency_blocks * s->c.block;
    bool all = true;

    for (int r = 0; r < s->c.n; r++) {
        if (r == b->src || !s->c.reach[b->src][r] || b->rxd[r])
            continue;
        if (T + s->st[r].phase < ready) {
            all = false;
            continue;
        }
        b->rxd[r] = true;
        fart_mac_t *m = s->st[r].mac;
        bool lost = !b->corrupt[r] && s->c.loss > 0.0 && rnd(s) < s->c.loss;
        bool bad = b->corrupt[r] || lost;
        if (s->c.frame_fn && !(bad && b->nosync[r])) {
            struct macsim_frame f = {
                .station = r, .tx = false, .crc_ok = !bad, .t0 = b->t0,
                .t1 = b->t1, .now = s->now, .mpdu = b->buf, .len = b->len,
            };
            s->c.frame_fn(s->c.frame_user, &f);
        }
        if (bad) {
            if (!b->nosync[r] && !s->c.no_rx_bad)
                fart_mac_rx_bad(m, b->t1);
        } else {
            /* No samples, so no signal levels: RSSI and SNR are not known. */
            if (b->prof)
                fart_mac_set_rx_profile(m, b->prof);
            fart_mac_rx(m, b->buf, b->len, b->t1, NAN, NAN);
        }
    }
    return all;
}

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

int macsim_run(const struct macsim_config *c, struct macsim_result *res)
{
    if (c->n < 2 || c->n > N_MAX || c->block == 0 || c->sample_rate == 0 ||
        c->sps == 0 || c->msdu_len < 12 || c->msdu_len > FART_MAC_MSDU_MAX ||
        (c->payload != MACSIM_PAYLOAD_TEST &&
         c->msdu_len < MACSIM_IP_HDR_LEN + 12))
        return -1;

    struct sim *s = calloc(1, sizeof(*s));
    if (!s)
        return -1;
    s->c = *c;
    s->rng = splitmix64(c->seed);
    s->warm = (fart_sample_t)(c->warmup_s * c->sample_rate);
    const uint32_t B = c->block;
    int rc = 0;
    fart_keydb_init(&s->keys);

    for (int i = 0; i < c->n; i++) {
        struct station *x = &s->st[i];
        struct fart_mac_config mc = c->mac;
        char call[16];

        snprintf(call, sizeof(call), "SIM-%d", i + 1);
        x->sim = s;
        x->id = i;
        if (c->tick_phase)
            x->phase = (uint32_t)(rnd(s) * B);
        mc.addr = (fart_addr_t)(i + 1);
        mc.callsign = call;
        mc.sample_rate = c->sample_rate;
        mc.max_mpdu = c->max_mpdu;
        mc.block_samples = B;
        mc.seed = splitmix64(c->seed * 1000003ull + (uint64_t)i);
        /* Without HELLO frames no station learns the capability of the
         * others: all stations of the simulator have it. */
        if (mc.agg_max_frames > 1 && (mc.flags & FART_MAC_F_NO_HELLO))
            mc.flags |= FART_MAC_F_AGG_ALL;
        if (c->payload != MACSIM_PAYLOAD_TEST && mc.ipv4_prefix == 0) {
            mc.ipv4[0] = 10, mc.ipv4[1] = 73, mc.ipv4[2] = 0;
            mc.ipv4[3] = (uint8_t)(i + 1);
            mc.ipv4_prefix = 24;
        }
        if (c->hotspot)
            hotspot_setup(s, x, &mc, call);
        mc.flags &= ~c->flags_off[i];
        mc.phy_profile = st_prof(c, i);
        x->mac = fart_mac_create(&mc, c->hotspot ? &hotspot_ops
                                      : mc.phy_profile ? &sim_prof_ops
                                                       : &sim_ops, x);
        if (!x->mac) {
            rc = -1;
            goto out;
        }
        if (c->msdu_len > fart_mac_max_msdu(x->mac)) {
            rc = -1;
            goto out;
        }
        x->next_arrival = c->load_pps > 0.0
            ? -log(1.0 - rnd(s)) * c->sample_rate / c->load_pps : 0.0;
        s->macs[i] = x->mac;
    }
    if (c->nflows > 0) {
        for (int i = 0; i < c->nflows; i++)
            if (c->flow[i].src >= c->n || c->flow[i].dst >= c->n) {
                rc = -1;
                goto out;
            }
        s->flows = flowsim_create(&s->c, s->macs);
        if (!s->flows) {
            rc = -1;
            goto out;
        }
    }

    fart_sample_t end = (fart_sample_t)(c->duration_s * c->sample_rate);
    bool busy[N_MAX];

    for (s->now = B; s->now <= end; s->now += B) {
        fart_sample_t T = s->now;

        /* 1. carrier sense of the block [T - B, T) */
        bool any = false;
        for (int r = 0; r < c->n; r++) {
            const struct burst *own = &s->st[r].on_air;
            busy[r] = false;
            if (own->active) {
                any = true;
                continue; /* own transmitter on: receiver blanked */
            }
            for (int j = 0; j < c->n; j++) {
                const struct burst *o = &s->st[j].on_air;
                /* on air in the block of this receiver, which can be
                 * over for it while the burst waits for the tick of
                 * its sender */
                if (j != r && o->active && c->reach[j][r] &&
                    o->t0 + (fart_sample_t)c->cca_blocks * B <
                        T + s->st[r].phase &&
                    o->t1 + c->cca_tail + B > T + s->st[r].phase)
                    busy[r] = true;
                /* the tail of a burst that ended: this block began
                 * before the end of the tail */
                if (j != r && !o->active && c->reach[j][r] &&
                    s->st[j].last_end &&
                    s->st[j].last_end + c->cca_tail + B >
                        T + s->st[r].phase)
                    busy[r] = true;
            }
        }
        if (T > s->warm) {
            s->blocks++;
            s->busy_blocks += any;
        }

        /* 2. bursts that ended in this block */
        for (int i = 0; i < c->n; i++) {
            struct burst *b = &s->st[i].on_air;
            if (!b->active || b->t1 > T + s->st[i].phase)
                continue;
            if (b->counted) {
                s->attempts++;
                s->collisions += b->corrupt[b->dst];
            }
            pend_push(s, b);
            b->active = false;
            s->st[i].last_end = b->t1;
            fart_mac_tx_done(s->st[i].mac, T);
        }

        /* 3. frames that the PHY hands to the MAC now. The ticks of
         * the stations differ by their phases, so a receiver can have
         * a frame while the burst still waits for the tick of its
         * sender. */
        for (int i = 0; i < c->n; i++)
            if (s->st[i].on_air.active)
                deliver_burst(s, &s->st[i].on_air, T);
        size_t k = 0;
        for (size_t i = 0; i < s->n_pend; i++) {
            if (deliver_burst(s, &s->pend[i], T))
                free(s->pend[i].buf);
            else
                s->pend[k++] = s->pend[i];
        }
        s->n_pend = k;

        /* 4. new traffic, 5. the MACs decide */
        if (c->hotspot && !s->st[1].left && T + c->sample_rate > end) {
            /* identification at the end: station 2 says LEAVE */
            s->st[1].left = true;
            fart_mac_shutdown(s->st[1].mac);
        }
        traffic(s);
        for (int i = 0; i < c->n; i++)
            fart_mac_tick(s->st[i].mac, T + s->st[i].phase, busy[i],
                          busy[i] ? -40.0f : -120.0f);
    }

    /* results */
    memset(res, 0, sizeof(*res));
    res->n = c->n;
    res->time_s = c->duration_s - c->warmup_s;
    double sum = 0.0, sum2 = 0.0, lat_sum = 0.0;
    int sources = 0;
    for (int i = 0; i < c->n; i++) {
        struct station *x = &s->st[i];
        struct macsim_station_result *o = &res->st[i];
        o->msdu_delivered = x->msdu_delivered;
        o->bytes_delivered = x->bytes_delivered;
        o->goodput_bps = 8.0 * (double)x->bytes_delivered / res->time_s;
        o->latency_mean_ms = x->msdu_delivered
            ? 1e3 * x->lat_sum / (double)x->msdu_delivered / c->sample_rate
            : 0.0;
        o->latency_max_ms = 1e3 * x->lat_max / c->sample_rate;
        fart_mac_get_stats(x->mac, &o->mac);
        res->msdu_delivered += x->msdu_delivered;
        res->msdu_dropped += o->mac.msdu_dropped;
        res->aggregates += o->mac.tx_agg;
        res->agg_mpdus += o->mac.tx_agg_mpdu;
        res->ba_timeouts += o->mac.ba_timeout;
        res->rdg_tx += o->mac.rdg_tx;
        res->access_n += o->mac.access_n;
        res->access_wait_s += (double)o->mac.access_wait_samples /
                              (double)c->sample_rate;
        res->access_turn += o->mac.access_turn;
        res->access_xifs += o->mac.access_xifs;
        res->tx_retry += o->mac.tx_retry;
        res->aqm_drop += o->mac.qos_aqm_drop;
        res->pushout += o->mac.qos_pushout;
        res->resp_profile += o->mac.tx_resp_profile;
        res->ack_timeouts += o->mac.ack_timeout;
        lat_sum += x->lat_sum;
        if (c->traffic == MACSIM_TRAFFIC_SINK && i == 0)
            continue;
        sources++;
        sum += o->goodput_bps;
        sum2 += o->goodput_bps * o->goodput_bps;
    }
    res->goodput_bps = sum;
    res->agg_mean = res->aggregates
        ? (double)res->agg_mpdus / (double)res->aggregates : 0.0;
    res->jain = sum2 > 0.0 ? sum * sum / (sources * sum2) : 0.0;
    res->attempts = s->attempts;
    res->collisions = s->collisions;
    res->collision_prob = s->attempts
        ? (double)s->collisions / (double)s->attempts : 0.0;
    res->dup_delivered = s->dup;
    res->airtime_frac = s->blocks
        ? (double)s->busy_blocks / (double)s->blocks : 0.0;
    if (s->n_lat) {
        qsort(s->lat, s->n_lat, sizeof(*s->lat), cmp_double);
        res->latency_mean_ms = 1e3 * lat_sum / (double)s->n_lat /
                               c->sample_rate;
        res->latency_p95_ms = 1e3 * s->lat[(size_t)(0.95 * (double)(s->n_lat - 1))] /
                              c->sample_rate;
        res->latency_max_ms = 1e3 * s->lat[s->n_lat - 1] / c->sample_rate;
    }
    fart_mac_get_timing(s->st[0].mac, &res->timing);
    size_t id = macsim_id_len(c);
    res->data_air = (uint32_t)macsim_airtime(c, c->msdu_len +
                                                FART_DATA_HDR_LEN + id);
    res->ack_air = (uint32_t)macsim_airtime(c, FART_ACK_LEN + id);
    res->rts_air = (uint32_t)macsim_airtime(c, FART_RTS_LEN + id);
    res->cts_air = (uint32_t)macsim_airtime(c, FART_CTS_LEN + id);
    if (s->flows) {
        flowsim_results(s->flows, res->time_s, res->flow);
        res->host_drops = flowsim_host_drops(s->flows);
    }

out:
    for (int i = 0; i < c->n; i++) {
        if (s->st[i].on_air.active)
            free(s->st[i].on_air.buf);
        fart_mac_destroy(s->st[i].mac);
    }
    flowsim_destroy(s->flows);
    for (size_t i = 0; i < s->n_pend; i++)
        free(s->pend[i].buf);
    free(s->pend);
    free(s->lat);
    fart_keydb_free(&s->keys);
    free(s);
    return rc;
}
