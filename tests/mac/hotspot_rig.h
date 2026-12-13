/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Test rig for the hotspot mode: up to 6 MAC instances on one perfect
 * channel, with real Ed25519 keys (fart/crypto.h) behind the hooks of the
 * MAC. Sample rate 100 kS/s, block 100 samples (1 ms), airtime
 * 100 + 8 * len samples. Everything is deterministic.
 */
#ifndef FART_HOTSPOT_RIG_H
#define FART_HOTSPOT_RIG_H

#include <stdio.h>
#include <string.h>

#include "fart/crypto.h"
#include "fart/mac.h"
#include "mac_frame.h"

#define RATE  100000u
#define B     100u
#define NET   0x4D17u
#define AIR(len) (100u + 8u * (len))
#define NSTA  6
#define SEC   (RATE / B)          /* steps per second */

struct net;

struct sta {
    struct net *net;
    int idx;
    fart_mac_t *m;
    struct fart_keypair kp;
    const struct fart_keydb *db;  /* what this station knows */
    const struct fart_keydb *heard; /* keys it heard, not confirmed */
    bool forge;                   /* sign hook returns a wrong signature */
    uint64_t rnd;                 /* state of the random hook */
    /* burst on air */
    bool on_air, collided;
    int ncollided;                /* own bursts that met another one */
    fart_sample_t t1;
    uint8_t frame[2048];
    size_t len;
    /* log */
    int ev[16];                   /* count of each event */
    fart_addr_t ev_addr[16];
    int ntx[32];                  /* bursts by frame type */
    uint8_t last[32][512];        /* last frame of each type */
    size_t last_len[32];
    int ndel;
    fart_addr_t del_src;
    uint8_t del[256];
    size_t del_len;
    /* fart_mac_next_deadline(): with lazy set the station skips the
     * ticks that the rules of fart/mac.h allow; kick asks for the next
     * one (before fart_mac_send()) */
    bool lazy, kick;
    unsigned skipped;             /* ticks left out                     */
    uint64_t trace;               /* hash of what it sent and delivered */
};

struct net {
    struct sta s[NSTA];
    int n;
    fart_sample_t now;
    /* reach[a][b] false: b does not hear a */
    bool cut[NSTA][NSTA];
    /* SNR of the frames of a at b in dB; 0 = 20 dB */
    float snr[NSTA][NSTA];
};

static void rig_trace(struct sta *s, const void *p, size_t n)
{
    const uint8_t *b = p;

    for (size_t i = 0; i < n; i++)
        s->trace = (s->trace ^ b[i]) * 1099511628211ull;
}

static size_t rig_airtime(void *u, size_t len)
{
    (void)u;
    return AIR(len);
}

static int rig_transmit(void *u, const uint8_t *mpdu, size_t len)
{
    struct sta *s = u;
    uint8_t type = mpdu[0] & 0x1F;

    if (s->on_air || len > sizeof(s->frame))
        return -1;
    rig_trace(s, &s->net->now, sizeof(s->net->now));
    rig_trace(s, mpdu, len);
    s->on_air = true;
    s->collided = false;
    s->t1 = s->net->now + AIR(len);
    memcpy(s->frame, mpdu, len);
    s->len = len;
    s->ntx[type]++;
    if (len <= sizeof(s->last[0])) {
        memcpy(s->last[type], mpdu, len);
        s->last_len[type] = len;
    }
    /* two bursts at the same time: nobody decodes them */
    for (int i = 0; i < s->net->n; i++) {
        struct sta *o = &s->net->s[i];
        if (o != s && o->on_air) {
            o->collided = true;
            s->collided = true;
        }
    }
    return 0;
}

static void rig_deliver(void *u, fart_addr_t src, uint8_t pt,
                        const uint8_t *msdu, size_t len)
{
    struct sta *s = u;

    (void)pt;
    s->ndel++;
    rig_trace(s, &s->net->now, sizeof(s->net->now));
    rig_trace(s, msdu, len);
    s->del_src = src;
    s->del_len = len < sizeof(s->del) ? len : sizeof(s->del);
    memcpy(s->del, msdu, s->del_len);
}

static void rig_event(void *u, int ev, fart_addr_t a)
{
    struct sta *s = u;

    rig_trace(s, &ev, sizeof(ev));
    if (ev >= 0 && ev < 16) {
        s->ev[ev]++;
        s->ev_addr[ev] = a;
    }
}

static int rig_sign(void *u, const uint8_t *msg, size_t len, uint8_t sig[64])
{
    struct sta *s = u;

    fart_sign(&s->kp, msg, len, sig);
    if (s->forge)
        sig[5] ^= 0x40;
    return 0;
}

static int rig_verify(void *u, const uint8_t key_id[8], const uint8_t *msg,
                      size_t len, const uint8_t sig[64],
                      struct fart_mac_key_info *info)
{
    struct sta *s = u;
    const struct fart_known_key *k = s->db ? fart_keydb_find_id(s->db, key_id)
                                           : NULL;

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

static int rig_verify_pub(void *u, const uint8_t pub[32], const uint8_t *msg,
                          size_t len, const uint8_t sig[64])
{
    (void)u;
    return fart_verify(pub, msg, len, sig);
}

static bool rig_heard_key(void *u, const uint8_t key_id[8], uint8_t pub[32])
{
    struct sta *s = u;
    const struct fart_known_key *k =
        s->heard ? fart_keydb_find_id(s->heard, key_id) : NULL;

    if (!k)
        return false;
    memcpy(pub, k->pub, 32);
    return true;
}

static bool rig_has_key(void *u, const char *callsign)
{
    struct sta *s = u;
    return s->db && fart_keydb_has_callsign(s->db, callsign);
}

/* Deterministic "random" bytes: different for each station and call. */
static void rig_random(void *u, uint8_t *buf, size_t len)
{
    struct sta *s = u;

    for (size_t i = 0; i < len; i++) {
        s->rnd = s->rnd * 6364136223846793005ull + 1442695040888963407ull;
        buf[i] = (uint8_t)(s->rnd >> 56);
    }
}

static const struct fart_mac_ops rig_ops = {
    .airtime = rig_airtime, .transmit = rig_transmit, .deliver = rig_deliver,
    .event = rig_event, .sign = rig_sign, .verify = rig_verify,
    .verify_pub = rig_verify_pub, .heard_key = rig_heard_key,
    .callsign_has_key = rig_has_key, .random = rig_random,
};

/* The key of test station `idx`: a fixed seed. */
static void rig_key(struct fart_keypair *kp, int idx)
{
    uint8_t seed[FART_SEED_LEN];

    for (size_t i = 0; i < sizeof(seed); i++)
        seed[i] = (uint8_t)(0x30 + 7 * idx + i);
    fart_key_from_seed(kp, seed);
}

static struct fart_mac_config rig_cfg(uint8_t role, fart_addr_t addr,
                                      const char *callsign, uint8_t auth_mode,
                                      bool sign)
{
    struct fart_mac_config c;

    memset(&c, 0, sizeof(c));
    c.addr = addr;
    c.network_id = NET;
    c.callsign = callsign;
    c.sample_rate = RATE;
    c.max_mpdu = 1600;
    c.seed = 1000u + addr;
    c.block_samples = B;
    c.hello_interval_ms = 2000;
    c.role = role;
    c.auth_mode = auth_mode;
    c.auth_sign = sign;
    return c;
}

/* Add a station. The key id of the configuration is set from key `idx`. */
static struct sta *net_add(struct net *n, struct fart_mac_config *c,
                           const struct fart_keydb *db)
{
    struct sta *s = &n->s[n->n];

    memset(s, 0, sizeof(*s));
    s->net = n;
    s->idx = n->n;
    s->db = db;
    s->rnd = 0x1234 + 77u * (unsigned)n->n;
    rig_key(&s->kp, s->idx);
    fart_key_id(s->kp.pub, c->auth_key_id);
    s->m = fart_mac_create(c, &rig_ops, s);
    n->n++;
    return s;
}

/* Add a station that shows its public key on request and asks strangers
 * for theirs. */
__attribute__((unused))
static struct sta *net_add_enroll(struct net *n, struct fart_mac_config *c,
                                  const struct fart_keydb *db)
{
    struct fart_keypair kp;

    rig_key(&kp, n->n);
    memcpy(c->auth_pubkey, kp.pub, sizeof(c->auth_pubkey));
    c->auth_enroll = true;
    return net_add(n, c, db);
}

static void net_free(struct net *n)
{
    for (int i = 0; i < n->n; i++)
        fart_mac_destroy(n->s[i].m);
    memset(n, 0, sizeof(*n));
}

/* One block for all stations, in the call order of fart/mac.h. */
static void net_step(struct net *n)
{
    bool air[NSTA], in[NSTA] = { false };

    n->now += B;
    for (int i = 0; i < n->n; i++) {
        struct sta *s = &n->s[i];
        if (!s->on_air || s->t1 > n->now)
            continue;
        s->on_air = false;
        if (s->collided)
            s->ncollided++;
        if (s->m)
            fart_mac_tx_done(s->m, n->now);
        in[i] = true;
        for (int k = 0; k < n->n; k++) {
            struct sta *o = &n->s[k];
            if (o == s || !o->m || n->cut[i][k])
                continue;
            in[k] = true;
            if (s->collided)
                fart_mac_rx_bad(o->m, s->t1);
            else
                fart_mac_rx(o->m, s->frame, s->len, s->t1, -40.0f,
                            n->snr[i][k] != 0.0f ? n->snr[i][k] : 20.0f);
        }
    }
    for (int i = 0; i < n->n; i++)
        air[i] = n->s[i].on_air;
    for (int i = 0; i < n->n; i++) {
        struct sta *s = &n->s[i];
        bool busy = false, input = s->kick || in[i];

        for (int k = 0; k < n->n; k++) {
            const struct sta *o = &n->s[k];

            if (k != i && air[k] && !n->cut[k][i])
                busy = true;
            /* an input in the next block: a burst of its own or of a
             * station that it hears ends */
            if (o->on_air && o->t1 <= n->now + B &&
                (k == i || !n->cut[k][i]))
                input = true;
        }
        if (!s->m)
            continue;
        if (s->lazy && !busy && !input &&
            n->now < fart_mac_next_deadline(s->m)) {
            s->skipped++;
            continue;
        }
        s->kick = false;
        fart_mac_tick(s->m, n->now, busy, 0.0f);
    }
}

static void net_run(struct net *n, unsigned ms)
{
    for (unsigned i = 0; i < ms; i++)
        net_step(n);
}

__attribute__((unused))
static struct fart_mac_stats sta_stats(const struct sta *s)
{
    struct fart_mac_stats st;
    fart_mac_get_stats(s->m, &st);
    return st;
}

static struct fart_mac_assoc sta_assoc(const struct sta *s)
{
    struct fart_mac_assoc a;
    fart_mac_get_assoc(s->m, &a);
    return a;
}

/* Run until the client has the state `state`, at most `ms`. */
__attribute__((unused))
static bool net_until_state(struct net *n, const struct sta *s, int state,
                            unsigned ms)
{
    for (unsigned i = 0; i < ms; i++) {
        if (sta_assoc(s).state == state)
            return true;
        net_step(n);
    }
    return sta_assoc(s).state == state;
}

/* Known-keys database with the keys of the stations 0..n-1.
 * Station 0 has the hotspot mark. */
static void rig_db(struct fart_keydb *db, const char *const *callsign, int n)
{
    fart_keydb_init(db);
    for (int i = 0; i < n; i++) {
        struct fart_keypair kp;
        if (!callsign[i])
            continue;
        rig_key(&kp, i);
        fart_keydb_add(db, callsign[i], kp.pub,
                       i == 0 ? FART_KEY_FLAG_HOTSPOT : 0);
    }
}

#endif /* FART_HOTSPOT_RIG_H */
