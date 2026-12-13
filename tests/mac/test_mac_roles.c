/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Roles: who exchanges data with whom (section "Roles" of mac_frame.h).
 * A hotspot, two clients and two peers on one perfect channel
 * (hotspot_rig.h):
 *
 *   station 0  TESTH  hotspot, address 1
 *   station 1  TESTA  client, address 2
 *   station 2  TESTB  client, address 3
 *   station 3  TESTP  peer, address 4
 *   station 4  TESTQ  peer, address 5
 */
#include <string.h>

#include "hotspot_rig.h"
#include "test_util.h"

#define HS 1u
#define CA 2u
#define CB 3u
#define PP 4u
#define PQ 5u

#define EV(s, e) ((s)->ev[FART_MAC_EV_##e])

/* ops->neighbour of each station: calls with TLVs (and the addresses
 * told, bit = address), and the NULL calls */
static int nb_tell[NSTA], nb_gone[NSTA];
static uint32_t nb_told[NSTA];
static fart_addr_t nb_gone_addr[NSTA][8];

static void rec_neighbour(void *u, fart_addr_t addr, const uint8_t *tlv,
                          size_t tlv_len)
{
    struct sta *s = u;

    (void)tlv_len;
    if (tlv) {
        nb_tell[s->idx]++;
        if (addr < 32)
            nb_told[s->idx] |= 1u << addr;
        return;
    }
    if (nb_gone[s->idx] < 8)
        nb_gone_addr[s->idx][nb_gone[s->idx]] = addr;
    nb_gone[s->idx]++;
}

static struct fart_mac_ops ops;

static struct sta *add(struct net *n, struct fart_mac_config *c)
{
    struct sta *s = net_add(n, c, NULL);

    /* net_add() used rig_ops: again with the recording hook */
    fart_mac_destroy(s->m);
    s->m = fart_mac_create(c, &ops, s);
    return s;
}

static struct fart_mac_config hs_cfg(void)
{
    struct fart_mac_config c = rig_cfg(FART_MAC_ROLE_HOTSPOT, HS, "TESTH",
                                       FART_MAC_AUTH_OFF, false);
    static const uint8_t ip[4] = { 10, 73, 0, 1 };
    static const uint8_t first[4] = { 10, 73, 0, 10 };

    c.net_name = "ROLES";
    memcpy(c.ipv4, ip, 4);
    c.ipv4_prefix = 24;
    memcpy(c.pool.ipv4_first, first, 4);
    c.pool.ipv4_count = 20;
    c.pool.ipv4_prefix = 24;
    return c;
}

static void setup(struct net *n)
{
    struct fart_mac_config h = hs_cfg();
    struct fart_mac_config a = rig_cfg(FART_MAC_ROLE_CLIENT, CA, "TESTA",
                                       FART_MAC_AUTH_OFF, false);
    struct fart_mac_config b = rig_cfg(FART_MAC_ROLE_CLIENT, CB, "TESTB",
                                       FART_MAC_AUTH_OFF, false);
    struct fart_mac_config p = rig_cfg(FART_MAC_ROLE_PEER, PP, "TESTP",
                                       FART_MAC_AUTH_OFF, false);
    struct fart_mac_config q = rig_cfg(FART_MAC_ROLE_PEER, PQ, "TESTQ",
                                       FART_MAC_AUTH_OFF, false);

    ops = rig_ops;
    ops.neighbour = rec_neighbour;
    memset(nb_tell, 0, sizeof(nb_tell));
    memset(nb_gone, 0, sizeof(nb_gone));
    memset(nb_told, 0, sizeof(nb_told));
    memset(n, 0, sizeof(*n));
    h.lease_time_s = 6;
    add(n, &h);
    add(n, &a);
    add(n, &b);
    add(n, &p);
    add(n, &q);
    CHECK(net_until_state(n, &n->s[1], FART_ASSOC_ASSOCIATED, 10000));
    CHECK(net_until_state(n, &n->s[2], FART_ASSOC_ASSOCIATED, 10000));
    net_run(n, 5000); /* every station has heard every other one */
}

/* The neighbour entry of `a` at station s, or NULL. */
static bool nb_of(const struct sta *s, fart_addr_t a,
                  struct fart_mac_neighbour *out)
{
    struct fart_mac_neighbour nb[NSTA + 2];
    size_t n = fart_mac_get_neighbours(s->m, nb, NSTA + 2);

    for (size_t i = 0; i < n && i < NSTA + 2; i++)
        if (nb[i].addr == a) {
            *out = nb[i];
            return true;
        }
    return false;
}

static int partner(const struct sta *s, fart_addr_t a)
{
    struct fart_mac_neighbour nb;

    return nb_of(s, a, &nb) ? nb.partner : -1;
}

/* A DATA frame of `src` for `dst`, straight into the receiver. */
static void inject_data(struct net *n, struct sta *to, fart_addr_t src,
                        fart_addr_t dst)
{
    struct fart_frame_hdr h = { .version = FART_MAC_VERSION,
        .type = FART_FT_DATA, .network_id = NET, .dst = dst, .src = src };
    uint8_t f[64], msdu[20] = { 0 };
    size_t len = fart_frame_build_data(f, sizeof(f), &h, fart_seqctl(7, 0),
                                       FART_PT_TEST, msdu, sizeof(msdu));

    fart_mac_rx(to->m, f, len, n->now, -40.0f, 20.0f);
}

static int try_send(struct sta *s, fart_addr_t dst)
{
    uint8_t msdu[24] = { 0x5A };

    return fart_mac_send(s->m, dst, FART_PT_TEST, msdu, sizeof(msdu));
}

/* Each station of each role: whom it takes as a partner, to whom it
 * sends and from whom it takes DATA. */
static void test_matrix(void)
{
    struct net n;
    struct fart_mac_neighbour nb;

    setup(&n);
    struct sta *h = &n.s[0], *a = &n.s[1], *b = &n.s[2], *p = &n.s[3],
               *q = &n.s[4];

    /* the announced roles */
    CHECK(nb_of(p, HS, &nb) && nb.role == FART_MAC_ROLE_HOTSPOT);
    CHECK(nb_of(p, CA, &nb) && nb.role == FART_MAC_ROLE_CLIENT);
    CHECK(nb.caps & FART_CAP_CLIENT);
    CHECK(nb_of(p, PQ, &nb) && nb.role == FART_MAC_ROLE_PEER);
    CHECK(nb_of(h, PP, &nb) && nb.role == FART_MAC_ROLE_PEER);

    /* partners: rows are the stations, columns the neighbours */
    CHECK_EQ(partner(h, CA), 1);
    CHECK_EQ(partner(h, CB), 1);
    CHECK_EQ(partner(h, PP), 0);
    CHECK_EQ(partner(a, HS), 1);
    CHECK_EQ(partner(a, CB), 1);
    CHECK_EQ(partner(a, PP), 0);
    CHECK_EQ(partner(p, HS), 0);
    CHECK_EQ(partner(p, CA), 0);
    CHECK_EQ(partner(p, PQ), 1);

    /* the IP adapter of each station heard of its partners only */
    CHECK_EQ(nb_told[0], (1u << CA) | (1u << CB));
    CHECK_EQ(nb_told[1], (1u << HS) | (1u << CB));
    CHECK_EQ(nb_told[3], 1u << PQ);

    /* sending: to a partner yes, to a known station that is not one no */
    CHECK_EQ(try_send(h, CA), 0);
    CHECK_EQ(try_send(h, PP), -1);
    CHECK_EQ(try_send(h, 0x0777), -1); /* a hotspot: not a client */
    CHECK_EQ(try_send(a, HS), 0);
    CHECK_EQ(try_send(a, CB), 0);
    CHECK_EQ(try_send(a, PP), -1);
    CHECK_EQ(try_send(p, PQ), 0);
    CHECK_EQ(try_send(p, HS), -1);
    CHECK_EQ(try_send(p, CA), -1);
    CHECK_EQ(try_send(p, 0x0777), 0);  /* a peer: a station not heard */
    CHECK_EQ(sta_stats(h).tx_not_partner, 2);
    CHECK_EQ(sta_stats(a).tx_not_partner, 1);
    CHECK_EQ(sta_stats(p).tx_not_partner, 2);
    int da = a->ndel, db = b->ndel, dq = q->ndel, dh = h->ndel;
    net_run(&n, 3000);
    CHECK_EQ(a->ndel - da, 1);
    CHECK_EQ(b->ndel - db, 1);
    CHECK_EQ(q->ndel - dq, 1);
    CHECK_EQ(h->ndel - dh, 1);

    /* receiving: DATA of a station that is not a partner is dropped */
    uint64_t rh = sta_stats(h).rx_not_partner, ra = sta_stats(a).rx_not_partner,
             rp = sta_stats(p).rx_not_partner;
    dh = h->ndel;
    da = a->ndel;
    int dp = p->ndel;
    inject_data(&n, h, PP, HS);
    inject_data(&n, a, PP, CA);
    inject_data(&n, p, CA, PP);
    inject_data(&n, p, HS, PP);
    net_run(&n, 100);
    CHECK_EQ(sta_stats(h).rx_not_partner, rh + 1);
    CHECK_EQ(sta_stats(a).rx_not_partner, ra + 1);
    CHECK_EQ(sta_stats(p).rx_not_partner, rp + 2);
    CHECK_EQ(h->ndel, dh);
    CHECK_EQ(a->ndel, da);
    CHECK_EQ(p->ndel, dp);

    /* a broadcast of a peer reaches the other peer only */
    dh = h->ndel;
    da = a->ndel;
    dq = q->ndel;
    CHECK_EQ(try_send(p, FART_ADDR_BROADCAST), 0);
    net_run(&n, 1000);
    CHECK_EQ(q->ndel - dq, 1);
    CHECK_EQ(a->ndel, da);
    CHECK_EQ(h->ndel, dh);
    net_free(&n);
}

/* A station of an older version sends no CAPS bit of a role: it is a
 * peer. */
static void test_old_station_is_peer(void)
{
    struct net n;
    uint8_t f[64];

    setup(&n);
    struct fart_frame_hdr hd = { .version = FART_MAC_VERSION,
        .type = FART_FT_HELLO, .network_id = NET,
        .dst = FART_ADDR_BROADCAST, .src = 0x0777 };
    size_t len = fart_frame_build_hello(f, sizeof(f), &hd, 0x1234);
    uint8_t caps[6] = { 0x0B, 0, 0, 0, 0x40, 0x06 }; /* FRAG RTS BLOCK_ACK */
    fart_tlv_put(f, sizeof(f), &len, FART_TLV_CALLSIGN,
                 (const uint8_t *)"TESTO", 5);
    fart_tlv_put(f, sizeof(f), &len, FART_TLV_CAPS, caps, 6);
    fart_mac_rx(n.s[3].m, f, len, n.now, -40.0f, 20.0f);
    fart_mac_rx(n.s[1].m, f, len, n.now, -40.0f, 20.0f);
    struct fart_mac_neighbour nb;
    CHECK(nb_of(&n.s[3], 0x0777, &nb));
    CHECK_EQ(nb.role, FART_MAC_ROLE_PEER);
    CHECK(nb.partner);
    CHECK_EQ(partner(&n.s[1], 0x0777), 0);
    net_free(&n);
}

/* A partner that stops being one is gone for the IP adapter, while it
 * stays in the neighbour table. */
static void test_partner_lost(void)
{
    struct net n;

    setup(&n);
    struct sta *h = &n.s[0], *a = &n.s[1];
    int g0 = nb_gone[1], gh = nb_gone[0];

    /* the client wants another network: it ends the association here */
    CHECK_EQ(fart_mac_set_network(a->m, "ELSEWHERE"), 0);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_SCAN);
    CHECK_EQ(EV(a, DISASSOCIATED), 1);
    CHECK_EQ(nb_gone[1] - g0, 2); /* the hotspot and the other client */
    CHECK_EQ(partner(a, HS), 0);
    CHECK_EQ(partner(a, CB), 0);
    CHECK(sta_assoc(a).want_any == false &&
          strcmp(sta_assoc(a).want, "ELSEWHERE") == 0);
    CHECK_EQ(fart_mac_set_network(h->m, "X"), -1); /* not a client */

    /* the hotspot: the LEAVE frames of A end the lease at once */
    CHECK_EQ(partner(h, CA), 1);
    net_run(&n, 1000);
    CHECK(partner(h, CA) != 1);
    CHECK_EQ(nb_gone[0] - gh, 1);
    CHECK_EQ(nb_gone_addr[0][gh], CA);

    /* back to any network: A joins again and the partners return */
    int t1 = nb_tell[1];
    CHECK_EQ(fart_mac_set_network(a->m, NULL), 0);
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 10000));
    CHECK_EQ(partner(a, HS), 1);
    CHECK(nb_tell[1] > t1);
    net_run(&n, 3000);
    CHECK_EQ(partner(h, CA), 1);
    net_free(&n);
}

/* After an ACCEPT that changed the association the client sends a HELLO
 * within 1 s, so that the hotspot and the other clients learn its IPv4
 * address. */
static void test_hello_after_accept(void)
{
    struct net n;
    struct fart_mac_config h = hs_cfg();
    struct fart_mac_config a = rig_cfg(FART_MAC_ROLE_CLIENT, CA, "TESTA",
                                       FART_MAC_AUTH_OFF, false);

    ops = rig_ops;
    memset(&n, 0, sizeof(n));
    h.hello_interval_ms = 60000;
    a.hello_interval_ms = 60000;
    add(&n, &h);
    struct sta *c = add(&n, &a);
    CHECK(net_until_state(&n, c, FART_ASSOC_ASSOCIATED, 10000));
    int hello = c->ntx[FART_FT_HELLO];
    net_run(&n, 1000);
    CHECK_EQ(c->ntx[FART_FT_HELLO], hello + 1);
    struct fart_mac_neighbour nb;
    CHECK(nb_of(&n.s[0], CA, &nb) && nb.has_ipv4 && nb.ipv4[3] == 10);
    net_free(&n);
}

/* A silent hotspot is not woken by the HELLO of a peer, but by the
 * first HELLO of a client. */
static void test_silent_ignores_peer(void)
{
    struct net n;
    struct fart_mac_config h = hs_cfg();
    struct fart_mac_config p = rig_cfg(FART_MAC_ROLE_PEER, PP, "TESTP",
                                       FART_MAC_AUTH_OFF, false);
    struct fart_mac_config a = rig_cfg(FART_MAC_ROLE_CLIENT, CA, "TESTA",
                                       FART_MAC_AUTH_OFF, false);
    struct fart_mac_wake w;

    ops = rig_ops;
    memset(&n, 0, sizeof(n));
    h.beacon_mode = FART_MAC_BEACON_SILENT;
    add(&n, &h);
    net_run(&n, 2000);
    add(&n, &p);
    net_run(&n, 10000);
    CHECK_EQ(n.s[0].ntx[FART_FT_BEACON], 0);
    CHECK_EQ(partner(&n.s[1], HS), -1); /* the peer never heard it */
    add(&n, &a);
    CHECK(net_until_state(&n, &n.s[2], FART_ASSOC_ASSOCIATED, 10000));
    fart_mac_get_wake(n.s[0].m, &w);
    CHECK(w.probes_rx >= 1);
    CHECK(w.tx_beacon_reply >= 1);
    net_free(&n);
}

/* With the policy require a client takes as a partner only a client
 * whose key it has verified: one whose HELLO does not pass is not a
 * neighbour at all, and the MAC sends it nothing. */
static void test_require_partner(void)
{
    static const char *const cs[] = { "TESTH", "TESTA", NULL };
    struct fart_keydb db, dbb;
    struct net n;
    struct fart_mac_config h = hs_cfg();
    struct fart_mac_config a = rig_cfg(FART_MAC_ROLE_CLIENT, CA, "TESTA",
                                       FART_MAC_AUTH_REQUIRE, true);
    struct fart_mac_config b = rig_cfg(FART_MAC_ROLE_CLIENT, CB, "TESTB",
                                       FART_MAC_AUTH_REQUIRE, true);
    static const char *const all[] = { "TESTH", "TESTA", "TESTB" };

    ops = rig_ops;
    h.auth_mode = FART_MAC_AUTH_REQUIRE;
    h.auth_sign = true;
    memset(&n, 0, sizeof(n));
    rig_db(&db, cs, 3);   /* A does not know B */
    rig_db(&dbb, all, 3); /* the hotspot and B know everybody */
    net_add(&n, &h, &dbb);
    struct sta *sa = net_add(&n, &a, &db);
    net_add(&n, &b, &dbb);
    CHECK(net_until_state(&n, sa, FART_ASSOC_ASSOCIATED, 10000));
    CHECK(net_until_state(&n, &n.s[2], FART_ASSOC_ASSOCIATED, 10000));
    net_run(&n, 5000);
    CHECK_EQ(partner(sa, HS), 1);
    CHECK_EQ(partner(sa, CB), -1);
    CHECK_EQ(partner(&n.s[2], CA), 1);
    CHECK_EQ(try_send(sa, CB), -1);
    CHECK_EQ(try_send(&n.s[2], CA), 0);
    net_free(&n);
    fart_keydb_free(&db);
    fart_keydb_free(&dbb);
}

int main(void)
{
    RUN(test_matrix);
    RUN(test_old_station_is_peer);
    RUN(test_partner_lost);
    RUN(test_hello_after_accept);
    RUN(test_silent_ignores_peer);
    RUN(test_require_partner);
    TEST_END();
}
