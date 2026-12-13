/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The pin of a verified station (trust model in src/mac/mac.c). Every
 * attack runs in the three modes of the policy. With "off" no station
 * is verified and the forged frame works. The test states that too, so
 * that the difference between the modes is on record.
 *
 *   key 0  N0HOT   observer or hotspot, address 1, hotspot mark
 *   key 1  N0CALL  the verified station, address 2
 *   key 2  N0ABC   a station without a known key, address 3
 *   key 3  N0CALL  the key of N0CALL after a key change, not known
 *   key 4  -       key of a forger, not known
 *   key 5  N1CALL  verified key in the hands of a forger
 */
#include <string.h>

#include "hotspot_rig.h"
#include "relay.h"
#include "test_util.h"

static const char *const CS[] = { "N0HOT", "N0CALL", NULL, NULL, NULL,
                                  "N1CALL" };
static const uint8_t MODES[] = { FART_MAC_AUTH_OFF, FART_MAC_AUTH_IF_KNOWN,
                                 FART_MAC_AUTH_REQUIRE };
#define NMODES (sizeof(MODES) / sizeof(MODES[0]))

#define EV(s, e) ((s)->ev[FART_MAC_EV_##e])

static uint64_t forge_ctr = 1;

/* ------------------------------------------------------------ helpers */

/* A management frame of `src` with the callsign `cs` (NULL = no
 * CALLSIGN TLV) and no signature. */
static size_t mgmt(uint8_t *f, size_t cap, uint8_t type, fart_addr_t src,
                   fart_addr_t dst, uint32_t uid, const char *cs)
{
    struct fart_frame_hdr h = { .version = FART_MAC_VERSION, .type = type,
        .network_id = NET, .dst = dst, .src = src };
    size_t len = fart_frame_build_hello(f, cap, &h, uid);

    if (cs)
        fart_tlv_put(f, cap, &len, FART_TLV_CALLSIGN, (const uint8_t *)cs,
                     strlen(cs));
    return len;
}

/* Sign the frame with the key `key` of the rig. */
static size_t sign_with(uint8_t *f, size_t cap, size_t len, int key)
{
    uint8_t id[FART_AUTH_KEYID_LEN], buf[FART_AUTH_TAG_LEN + 512];
    struct fart_keypair kp;

    rig_key(&kp, key);
    fart_key_id(kp.pub, id);
    size_t off = fart_auth_tlv_put(f, cap, &len, id, forge_ctr++);
    size_t n = fart_auth_signed_bytes(buf, f, len, off);
    fart_sign(&kp, buf, n, f + off);
    return len;
}

static void rx(struct net *n, struct sta *to, const uint8_t *f, size_t len)
{
    fart_mac_rx(to->m, f, len, n->now, -40.0f, 20.0f);
}

static bool neighbour(const struct sta *s, fart_addr_t a,
                      struct fart_mac_neighbour *out)
{
    struct fart_mac_neighbour nb[64];
    size_t k = fart_mac_get_neighbours(s->m, nb, 64);

    for (size_t i = 0; i < k && i < 64; i++)
        if (nb[i].addr == a) {
            if (out)
                *out = nb[i];
            return true;
        }
    return false;
}

static bool client(const struct sta *s, const char *cs,
                   struct fart_mac_client *out)
{
    struct fart_mac_client cl[FART_MAC_CLIENTS_MAX];
    size_t k = fart_mac_get_clients(s->m, cl, FART_MAC_CLIENTS_MAX);

    for (size_t i = 0; i < k && i < FART_MAC_CLIENTS_MAX; i++)
        if (!strcmp(cl[i].callsign, cs)) {
            if (out)
                *out = cl[i];
            return true;
        }
    return false;
}

static uint64_t pins(const struct sta *s)
{
    struct fart_mac_stats st = sta_stats(s);

    return st.auth_pin_callsign + st.auth_pin_key + st.auth_pin_addr;
}

static struct fart_mac_pin_alert alert(const struct sta *s)
{
    struct fart_mac_pin_alert a;

    memset(&a, 0, sizeof(a));
    fart_mac_get_pin_alert(s->m, &a);
    return a;
}

static void key_id(int key, uint8_t id[FART_AUTH_KEYID_LEN])
{
    struct fart_keypair kp;

    rig_key(&kp, key);
    fart_key_id(kp.pub, id);
}

/* Three peers: the observer N0HOT with the policy `mode`, N0CALL whose
 * key the observer has, and N0ABC that does not sign. */
static void peer_net(struct net *n, struct fart_keydb *db, uint8_t mode,
                     struct sta **o, struct sta **v)
{
    bool sign = mode != FART_MAC_AUTH_OFF;
    struct fart_mac_config c0 = rig_cfg(FART_MAC_ROLE_PEER, 1, "N0HOT", mode,
                                        sign);
    struct fart_mac_config c1 = rig_cfg(FART_MAC_ROLE_PEER, 2, "N0CALL", mode,
                                        sign);
    struct fart_mac_config c2 = rig_cfg(FART_MAC_ROLE_PEER, 3, "N0ABC",
                                        FART_MAC_AUTH_OFF, false);

    memset(n, 0, sizeof(*n));
    rig_db(db, CS, 6);
    *o = net_add(n, &c0, db);
    *v = net_add(n, &c1, db);
    net_add(n, &c2, NULL);
    net_run(n, 6000);
}

static struct fart_mac_config hs_cfg(uint8_t mode)
{
    struct fart_mac_config c = rig_cfg(FART_MAC_ROLE_HOTSPOT, 1, "N0HOT", mode,
                                       mode != FART_MAC_AUTH_OFF);
    static const uint8_t ip[4] = { 10, 73, 0, 1 };
    static const uint8_t first[4] = { 10, 73, 0, 10 };

    c.net_name = "TEST-NET";
    c.beacon_mode = FART_MAC_BEACON_PERIODIC;
    memcpy(c.ipv4, ip, 4);
    c.ipv4_prefix = 24;
    memcpy(c.pool.ipv4_first, first, 4);
    c.pool.ipv4_count = 20;
    c.pool.ipv4_prefix = 24;
    memcpy(c.pool.gateway, ip, 4);
    return c;
}

/* The hotspot N0HOT and its client N0CALL, both with the policy `mode`
 * and the database. */
static void hs_net(struct net *n, struct fart_keydb *db, uint8_t mode,
                   struct sta **h, struct sta **a)
{
    struct fart_mac_config hc = hs_cfg(mode);
    struct fart_mac_config ac = rig_cfg(FART_MAC_ROLE_CLIENT, 2, "N0CALL",
                                        mode, mode != FART_MAC_AUTH_OFF);

    memset(n, 0, sizeof(*n));
    rig_db(db, CS, 6);
    *h = net_add(n, &hc, db);
    *a = net_add(n, &ac, db);
}

/* A BEACON of address 1 with the epoch `epoch`, no signature. */
static size_t beacon(uint8_t *f, size_t cap, uint32_t epoch, const char *cs)
{
    uint8_t ap[FART_AP_INFO_FIXED_LEN + 8];
    size_t len = mgmt(f, cap, FART_FT_BEACON, 1, FART_ADDR_BROADCAST,
                      0xBEAC0001u, cs);

    memset(ap, 0, sizeof(ap));
    fart_put16(ap + 1, FART_REQ_IPV4);
    fart_put16(ap + 3, 60);
    fart_put32(ap + 5, epoch);
    memset(ap + 9, 0xAA, FART_AUTH_NONCE_LEN);
    memcpy(ap + FART_AP_INFO_FIXED_LEN, "TEST-NET", 8);
    fart_tlv_put(f, cap, &len, FART_TLV_AP_INFO, ap, sizeof(ap));
    return len;
}

/* The challenge of the last BEACON of the hotspot: it is on air in
 * clear. */
static void challenge(const struct sta *h, uint8_t out[FART_AUTH_NONCE_LEN])
{
    const uint8_t *v = NULL;
    size_t vl = 0;

    CHECK(h->last_len[FART_FT_BEACON] > FART_HELLO_HDR_LEN);
    CHECK_EQ(fart_mac_tlv_find(h->last[FART_FT_BEACON] + FART_HELLO_HDR_LEN,
                               h->last_len[FART_FT_BEACON] - FART_HELLO_HDR_LEN,
                               FART_TLV_AP_INFO, &v, &vl), 0);
    memset(out, 0, FART_AUTH_NONCE_LEN);
    if (v && vl >= FART_AP_INFO_FIXED_LEN)
        memcpy(out, v + 9, FART_AUTH_NONCE_LEN);
}

/* A JOIN of `src` for the hotspot at address 1, no signature. */
static size_t join(uint8_t *f, size_t cap, const struct sta *h,
                   fart_addr_t src, uint32_t uid, const char *cs)
{
    uint8_t chal[FART_AUTH_NONCE_LEN], nonce[FART_AUTH_NONCE_LEN];
    size_t len = mgmt(f, cap, FART_FT_JOIN, src, 1, uid, cs);

    challenge(h, chal);
    memset(nonce, 0x77, sizeof(nonce));
    fart_tlv_put(f, cap, &len, FART_TLV_CHALLENGE, chal, sizeof(chal));
    fart_tlv_put(f, cap, &len, FART_TLV_NONCE, nonce, sizeof(nonce));
    return len;
}

/* ------------------------------------------------- neighbour entries */

/* A HELLO without signature and without CALLSIGN TLV from the address
 * of a verified neighbour must not change its entry. */
static void unsigned_overwrite(uint8_t mode)
{
    static const uint8_t ip[5] = { 10, 9, 9, 9, 24 };
    bool prot = mode != FART_MAC_AUTH_OFF;
    struct fart_mac_neighbour nb;
    struct fart_keydb db;
    struct net n;
    struct sta *o, *v;
    uint8_t f[256], id1[FART_AUTH_KEYID_LEN];

    key_id(1, id1);
    peer_net(&n, &db, mode, &o, &v);
    CHECK(neighbour(o, 2, &nb));
    CHECK_EQ(nb.auth, prot ? FART_AUTH_VERIFIED : FART_AUTH_UNSIGNED);
    CHECK(!strcmp(nb.callsign, "N0CALL"));
    CHECK(!nb.has_ipv4);
    CHECK_EQ(pins(o), 0); /* a clean network gives no alert */
    uint32_t uid = nb.uid;

    size_t len = mgmt(f, sizeof(f), FART_FT_HELLO, 2, FART_ADDR_BROADCAST,
                      uid, NULL);
    fart_tlv_put(f, sizeof(f), &len, FART_TLV_IPV4, ip, sizeof(ip));
    rx(&n, o, f, len);
    CHECK(neighbour(o, 2, &nb));
    if (prot) {
        struct fart_mac_pin_alert a = alert(o);

        CHECK_EQ(nb.auth, FART_AUTH_VERIFIED);
        CHECK(!nb.has_ipv4);
        CHECK(!memcmp(nb.key_id, id1, sizeof(id1)));
        CHECK_EQ(sta_stats(o).auth_pin_addr, 1);
        CHECK_EQ(EV(o, AUTH_PIN), 1);
        CHECK_EQ(o->ev_addr[FART_MAC_EV_AUTH_PIN], 2);
        CHECK_EQ(a.why, FART_PIN_ADDR);
        CHECK_EQ(a.type, FART_FT_HELLO);
        CHECK_EQ(a.addr, 2);
        CHECK(!a.callsign[0] && !strcmp(a.pinned, "N0CALL"));
        CHECK(!a.has_key_id);
    } else {
        CHECK(nb.has_ipv4);
        CHECK_EQ(pins(o), 0);
        CHECK(!fart_mac_get_pin_alert(o->m, NULL));
    }

    /* the same with the callsign of a station that has no key */
    len = mgmt(f, sizeof(f), FART_FT_HELLO, 2, FART_ADDR_BROADCAST, uid,
               "N0ABC");
    rx(&n, o, f, len);
    CHECK(neighbour(o, 2, &nb));
    if (prot) {
        CHECK(!strcmp(nb.callsign, "N0CALL"));
        CHECK_EQ(nb.auth, FART_AUTH_VERIFIED);
        CHECK_EQ(sta_stats(o).auth_pin_addr, 2);
        CHECK(!strcmp(alert(o).callsign, "N0ABC"));
    } else {
        CHECK(!strcmp(nb.callsign, "N0ABC"));
    }

    /* the station itself goes on as before */
    uint64_t ok = sta_stats(o).auth_ok;
    net_run(&n, 3000);
    CHECK(neighbour(o, 2, &nb));
    CHECK(!strcmp(nb.callsign, "N0CALL"));
    CHECK_EQ(nb.auth, prot ? FART_AUTH_VERIFIED : FART_AUTH_UNSIGNED);
    if (prot)
        CHECK(sta_stats(o).auth_ok > ok);
    net_free(&n);
    fart_keydb_free(&db);
}

/* The callsign of a verified key without its signature, and a verified
 * key with another callsign. */
static void forged_callsign(uint8_t mode)
{
    bool prot = mode != FART_MAC_AUTH_OFF;
    struct fart_mac_neighbour nb;
    struct fart_mac_pin_alert a;
    struct fart_keydb db;
    struct net n;
    struct sta *o, *v;
    uint8_t f[256], id1[FART_AUTH_KEYID_LEN], id4[FART_AUTH_KEYID_LEN];
    size_t len;

    key_id(1, id1);
    key_id(4, id4);
    peer_net(&n, &db, mode, &o, &v);

    /* no signature */
    len = mgmt(f, sizeof(f), FART_FT_HELLO, 0x70, FART_ADDR_BROADCAST,
               0xA0000001u, "N0CALL");
    rx(&n, o, f, len);
    CHECK_EQ(neighbour(o, 0x70, NULL), !prot);
    if (prot) {
        a = alert(o);
        CHECK_EQ(sta_stats(o).auth_pin_callsign, 1);
        CHECK_EQ(a.why, FART_PIN_CALLSIGN);
        CHECK_EQ(a.addr, 0x70);
        CHECK(!strcmp(a.callsign, "N0CALL") && !strcmp(a.pinned, "N0CALL"));
    }

    /* a key that is not the one of the callsign */
    len = mgmt(f, sizeof(f), FART_FT_HELLO, 0x71, FART_ADDR_BROADCAST,
               0xA0000002u, "N0CALL");
    len = sign_with(f, sizeof(f), len, 4);
    rx(&n, o, f, len);
    CHECK_EQ(neighbour(o, 0x71, NULL), !prot);
    if (prot) {
        a = alert(o);
        CHECK_EQ(sta_stats(o).auth_pin_callsign, 2);
        CHECK_EQ(a.why, FART_PIN_CALLSIGN);
        CHECK(a.has_key_id && !memcmp(a.key_id, id4, sizeof(id4)));
    }

    /* the same from the address of the station */
    len = mgmt(f, sizeof(f), FART_FT_HELLO, 2, FART_ADDR_BROADCAST,
               0xA0000003u, "N0CALL");
    len = sign_with(f, sizeof(f), len, 4);
    rx(&n, o, f, len);
    CHECK(neighbour(o, 2, &nb));
    if (prot) {
        CHECK_EQ(sta_stats(o).auth_pin_addr, 1);
        CHECK_EQ(alert(o).why, FART_PIN_ADDR);
        CHECK_EQ(nb.auth, FART_AUTH_VERIFIED);
        CHECK(!memcmp(nb.key_id, id1, sizeof(id1)));
    }

    /* a verified key that claims a callsign without a key ... */
    len = mgmt(f, sizeof(f), FART_FT_HELLO, 0x72, FART_ADDR_BROADCAST,
               0xA0000004u, "N0ABC");
    len = sign_with(f, sizeof(f), len, 5);
    rx(&n, o, f, len);
    CHECK_EQ(neighbour(o, 0x72, NULL), !prot);
    if (prot) {
        a = alert(o);
        CHECK_EQ(sta_stats(o).auth_pin_key, 1);
        CHECK_EQ(a.why, FART_PIN_KEY);
        CHECK(!strcmp(a.callsign, "N0ABC") && !strcmp(a.pinned, "N1CALL"));
    }
    /* ... and the callsign of another verified key */
    len = mgmt(f, sizeof(f), FART_FT_HELLO, 0x73, FART_ADDR_BROADCAST,
               0xA0000005u, "N0CALL");
    len = sign_with(f, sizeof(f), len, 5);
    rx(&n, o, f, len);
    CHECK_EQ(neighbour(o, 0x73, NULL), !prot);
    if (prot) {
        CHECK_EQ(sta_stats(o).auth_pin_key, 2);
        CHECK(!strcmp(alert(o).pinned, "N1CALL"));
    }

    /* A callsign has one spelling. A CALLSIGN TLV with a blank or a
     * control character is a malformed frame in every mode: it must not
     * pass as another station that the IP adapter then takes for
     * N0CALL, and it must not reach the log. */
    static const char *const odd[] = { "N0CALL ", "N0 CALL", " N0CALL",
                                       "N0CALL\n", "N0CALL=1" };
    for (unsigned i = 0; i < sizeof(odd) / sizeof(odd[0]); i++) {
        uint64_t bad = sta_stats(o).rx_malformed;

        len = mgmt(f, sizeof(f), FART_FT_HELLO, (fart_addr_t)(0x78 + i),
                   FART_ADDR_BROADCAST, 0xA0000030u + i, odd[i]);
        rx(&n, o, f, len);
        CHECK(!neighbour(o, (fart_addr_t)(0x78 + i), NULL));
        CHECK_EQ(sta_stats(o).rx_malformed, bad + 1);
    }
    /* 17 characters */
    len = mgmt(f, sizeof(f), FART_FT_HELLO, 0x7E, FART_ADDR_BROADCAST,
               0xA0000040u, "N0CALLN0CALLN0CAL");
    rx(&n, o, f, len);
    CHECK(!neighbour(o, 0x7E, NULL));

    /* the key with its own callsign is a verified neighbour */
    uint64_t before = pins(o);
    len = mgmt(f, sizeof(f), FART_FT_HELLO, 0x74, FART_ADDR_BROADCAST,
               0xA0000006u, "N1CALL");
    len = sign_with(f, sizeof(f), len, 5);
    rx(&n, o, f, len);
    CHECK(neighbour(o, 0x74, &nb));
    CHECK_EQ(nb.auth, prot ? FART_AUTH_VERIFIED : FART_AUTH_UNSIGNED);
    CHECK_EQ(pins(o), before);
    if (!prot)
        CHECK_EQ(before, 0);
    net_free(&n);
    fart_keydb_free(&db);
}

/* An ACK of `src` for station 1 with the callsign field `cs`. */
static size_t ack_with_field(uint8_t *f, size_t cap, fart_addr_t src,
                             const char *cs)
{
    struct fart_frame_hdr h = { .version = FART_MAC_VERSION,
        .type = FART_FT_ACK, .network_id = NET, .dst = 1, .src = src };
    size_t len = fart_frame_build_ack(f, cap, &h, fart_seqctl(1, 0), 10);

    CHECK_EQ(fart_callsign_pack(cs, f + len), 0);
    f[1] |= FART_FF_CALLSIGN;
    return len + FART_CALLSIGN_FIELD_LEN;
}

/* The callsign field of a frame without signature must not rename a
 * verified neighbour, and must not give any entry the callsign of a
 * verified key. */
static void callsign_field(uint8_t mode)
{
    bool prot = mode != FART_MAC_AUTH_OFF;
    struct fart_mac_neighbour nb;
    struct fart_keydb db;
    struct net n;
    struct sta *o, *v;
    uint8_t f[64];
    size_t len;

    peer_net(&n, &db, mode, &o, &v);
    len = ack_with_field(f, sizeof(f), 2, "N0ABC");
    rx(&n, o, f, len);
    CHECK(neighbour(o, 2, &nb));
    if (prot) {
        struct fart_mac_pin_alert a = alert(o);

        CHECK(!strcmp(nb.callsign, "N0CALL"));
        CHECK_EQ(nb.auth, FART_AUTH_VERIFIED);
        CHECK_EQ(sta_stats(o).auth_pin_addr, 1);
        CHECK_EQ(a.why, FART_PIN_ADDR);
        CHECK_EQ(a.type, FART_FT_ACK);
        CHECK(!strcmp(a.callsign, "N0ABC") && !strcmp(a.pinned, "N0CALL"));
    } else {
        CHECK(!strcmp(nb.callsign, "N0ABC"));
    }
    /* the field with the right callsign is no alert */
    uint64_t before = pins(o);
    len = ack_with_field(f, sizeof(f), 2, "N0CALL");
    rx(&n, o, f, len);
    CHECK(neighbour(o, 2, &nb));
    CHECK(!strcmp(nb.callsign, "N0CALL"));
    CHECK_EQ(pins(o), before);

    if (mode == FART_MAC_AUTH_IF_KNOWN) {
        /* N0ABC is a neighbour that is not verified: it can not become
         * N0CALL, and it can take a callsign that has no key */
        CHECK(neighbour(o, 3, &nb));
        CHECK_EQ(nb.auth, FART_AUTH_UNSIGNED);
        len = ack_with_field(f, sizeof(f), 3, "N0CALL");
        rx(&n, o, f, len);
        CHECK(neighbour(o, 3, &nb));
        CHECK(!strcmp(nb.callsign, "N0ABC"));
        CHECK_EQ(sta_stats(o).auth_pin_callsign, 1);
        CHECK_EQ(alert(o).why, FART_PIN_CALLSIGN);
        CHECK_EQ(alert(o).addr, 3);
        before = pins(o);
        len = ack_with_field(f, sizeof(f), 3, "N0XYZ");
        rx(&n, o, f, len);
        CHECK(neighbour(o, 3, &nb));
        CHECK(!strcmp(nb.callsign, "N0XYZ"));
        CHECK_EQ(pins(o), before);
    }
    net_free(&n);
    fart_keydb_free(&db);
}

/* A LEAVE that the station did not sign must not remove its entry. */
static void forged_leave(uint8_t mode)
{
    bool prot = mode != FART_MAC_AUTH_OFF;
    struct fart_keydb db;
    struct net n;
    struct sta *o, *v;
    uint8_t f[256];
    size_t len;

    peer_net(&n, &db, mode, &o, &v);
    len = mgmt(f, sizeof(f), FART_FT_LEAVE, 2, FART_ADDR_BROADCAST,
               0xA0000010u, NULL);
    rx(&n, o, f, len);
    CHECK_EQ(neighbour(o, 2, NULL), prot);
    if (prot) {
        CHECK_EQ(sta_stats(o).auth_pin_addr, 1);
        CHECK_EQ(alert(o).type, FART_FT_LEAVE);
        /* the good signature of another verified station is not enough */
        len = mgmt(f, sizeof(f), FART_FT_LEAVE, 2, FART_ADDR_BROADCAST,
                   0xA0000011u, "N1CALL");
        len = sign_with(f, sizeof(f), len, 5);
        rx(&n, o, f, len);
        CHECK(neighbour(o, 2, NULL));
        CHECK_EQ(sta_stats(o).auth_pin_addr, 2);
        CHECK_EQ(EV(o, NEIGHBOUR_LOST), 0);
    }
    /* the LEAVE of the station itself removes it */
    net_run(&n, 3000);
    CHECK(neighbour(o, 2, NULL));
    fart_mac_shutdown(v->m);
    net_run(&n, 500);
    CHECK_EQ(v->ntx[FART_FT_LEAVE], 3);
    CHECK(!neighbour(o, 2, NULL));
    net_free(&n);
    fart_keydb_free(&db);
}

/* Forged HELLOs must not push a verified neighbour out: not with its
 * UID from a new address, and not by filling the table. */
static void forged_eviction(uint8_t mode)
{
    struct fart_mac_neighbour nb;
    struct fart_keydb db;
    struct net n;
    struct sta *o, *v;
    uint8_t f[256];
    size_t len;

    peer_net(&n, &db, mode, &o, &v);
    CHECK(neighbour(o, 2, &nb));
    /* the UID of the station is in every HELLO in clear */
    len = mgmt(f, sizeof(f), FART_FT_HELLO, 0x80, FART_ADDR_BROADCAST, nb.uid,
               NULL);
    rx(&n, o, f, len);
    switch (mode) {
    case FART_MAC_AUTH_OFF: /* "the station took a new address" */
        CHECK(!neighbour(o, 2, NULL));
        CHECK(neighbour(o, 0x80, NULL));
        break;
    case FART_MAC_AUTH_IF_KNOWN: /* a new neighbour that is not verified */
        CHECK(neighbour(o, 2, NULL));
        CHECK(neighbour(o, 0x80, NULL));
        break;
    default:
        CHECK(neighbour(o, 2, NULL));
        CHECK(!neighbour(o, 0x80, NULL));
        break;
    }
    if (mode == FART_MAC_AUTH_OFF) {
        net_free(&n);
        fart_keydb_free(&db);
        return;
    }

    /* more new stations than the table has entries */
    size_t before = fart_mac_get_neighbours(o->m, NULL, 0);
    for (unsigned i = 0; i < 80; i++) {
        len = mgmt(f, sizeof(f), FART_FT_HELLO, (fart_addr_t)(0x100 + i),
                   FART_ADDR_BROADCAST, 0xB0000000u + i, NULL);
        net_run(&n, 2);
        rx(&n, o, f, len);
    }
    CHECK(neighbour(o, 2, &nb));
    CHECK_EQ(nb.auth, FART_AUTH_VERIFIED);
    if (mode == FART_MAC_AUTH_IF_KNOWN) {
        CHECK_EQ(fart_mac_get_neighbours(o->m, NULL, 0), 64);
        CHECK(EV(o, NEIGHBOUR_LOST) > 0); /* the IP adapter is told */
        /* a verified station still gets an entry in the full table */
        len = mgmt(f, sizeof(f), FART_FT_HELLO, 0x74, FART_ADDR_BROADCAST,
                   0xA0000006u, "N1CALL");
        len = sign_with(f, sizeof(f), len, 5);
        rx(&n, o, f, len);
        CHECK(neighbour(o, 0x74, &nb));
        CHECK_EQ(nb.auth, FART_AUTH_VERIFIED);
        CHECK(neighbour(o, 2, NULL));
    } else {
        CHECK_EQ(fart_mac_get_neighbours(o->m, NULL, 0), before);
    }
    CHECK_EQ(pins(o), 0); /* strangers on free addresses break no pin */
    net_free(&n);
    fart_keydb_free(&db);
}

/* Two verified stations with one node address: the entry stays with
 * the first one, and the watch for the conflict still sees both. */
static void verified_conflict(uint8_t mode)
{
    struct fart_mac_neighbour nb;
    struct fart_keydb db;
    struct net n;
    struct sta *o, *v;
    uint8_t f[256], id1[FART_AUTH_KEYID_LEN];
    size_t len;

    if (mode == FART_MAC_AUTH_OFF)
        return; /* no verified station */
    key_id(1, id1);
    peer_net(&n, &db, mode, &o, &v);
    uint64_t notices = sta_stats(o).addr_notice_tx;

    len = mgmt(f, sizeof(f), FART_FT_HELLO, 2, FART_ADDR_BROADCAST,
               0xA0000020u, "N1CALL");
    len = sign_with(f, sizeof(f), len, 5);
    rx(&n, o, f, len);
    CHECK(neighbour(o, 2, &nb));
    CHECK(!strcmp(nb.callsign, "N0CALL"));
    CHECK(!memcmp(nb.key_id, id1, sizeof(id1)));
    CHECK_EQ(sta_stats(o).auth_pin_addr, 1);
    CHECK(alert(o).has_key_id);
    /* the next HELLO of N0CALL shows the first UID again: a conflict,
     * and the observer reports it in its own HELLO */
    net_run(&n, 5000);
    CHECK(sta_stats(o).addr_notice_tx > notices);
    CHECK(neighbour(o, 2, &nb));
    CHECK(!strcmp(nb.callsign, "N0CALL"));
    CHECK_EQ(nb.auth, FART_AUTH_VERIFIED);
    net_free(&n);
    fart_keydb_free(&db);
}

/* A station with a new key stays out until the operator drops the old
 * key (replace or forget) and confirms the new one. Nothing re-pins by
 * itself. */
static void key_change(uint8_t mode)
{
    struct fart_mac_stranger sx[FART_MAC_STRANGERS_MAX];
    uint8_t id1[FART_AUTH_KEYID_LEN], id3[FART_AUTH_KEYID_LEN];
    struct fart_mac_neighbour nb;
    struct fart_keypair kp;
    struct fart_keydb db;
    struct net n;
    struct sta *o, *v;
    bool changed = false;

    if (mode == FART_MAC_AUTH_OFF)
        return;
    key_id(1, id1);
    key_id(3, id3);
    peer_net(&n, &db, mode, &o, &v);
    CHECK(neighbour(o, 2, &nb));
    CHECK(!memcmp(nb.key_id, id1, sizeof(id1)));

    /* N0CALL starts again with another key, on the same address */
    fart_mac_destroy(v->m);
    v->m = NULL;
    v->on_air = false;
    struct fart_mac_config c3 = rig_cfg(FART_MAC_ROLE_PEER, 2, "N0CALL", mode,
                                        true);
    net_add(&n, &c3, &db);
    net_run(&n, 4000);
    /* the pin of the old key is still there */
    CHECK(sta_stats(o).auth_pin_addr > 0);
    CHECK(neighbour(o, 2, &nb));
    CHECK(!memcmp(nb.key_id, id1, sizeof(id1)));
    /* the old entry runs out, the callsign still belongs to the old key */
    net_run(&n, 12000);
    CHECK(!neighbour(o, 2, NULL));
    CHECK(sta_stats(o).auth_pin_callsign > 0);
    size_t k = fart_mac_get_strangers(o->m, sx, FART_MAC_STRANGERS_MAX);
    for (size_t i = 0; i < k && i < FART_MAC_STRANGERS_MAX; i++)
        changed |= sx[i].addr == 2 && sx[i].key_changed && !sx[i].passes;
    CHECK(changed);

    /* the operator removes the old key and confirms the new one */
    fart_keydb_free(&db);
    fart_keydb_init(&db);
    rig_key(&kp, 0);
    fart_keydb_add(&db, "N0HOT", kp.pub, FART_KEY_FLAG_HOTSPOT);
    rig_key(&kp, 3);
    fart_keydb_add(&db, "N0CALL", kp.pub, 0);
    fart_mac_auth_drop_key(o->m, id1);
    fart_mac_auth_keys_changed(o->m);
    uint64_t before = pins(o);
    net_run(&n, 5000);
    CHECK(neighbour(o, 2, &nb));
    CHECK_EQ(nb.auth, FART_AUTH_VERIFIED);
    CHECK(!memcmp(nb.key_id, id3, sizeof(id3)));
    CHECK_EQ(pins(o), before);
    net_free(&n);
    fart_keydb_free(&db);
}

/* A removed key ends the pin at once: the entry of the neighbour, and
 * the association of a client with a hotspot of that key. */
static void drop_key(uint8_t mode)
{
    uint8_t id0[FART_AUTH_KEYID_LEN], id1[FART_AUTH_KEYID_LEN];
    struct fart_keydb db;
    struct net n;
    struct sta *o, *v, *h, *a;

    if (mode == FART_MAC_AUTH_OFF)
        return;
    key_id(0, id0);
    key_id(1, id1);
    peer_net(&n, &db, mode, &o, &v);
    CHECK(neighbour(o, 2, NULL));
    fart_mac_auth_drop_key(o->m, id1);
    CHECK(!neighbour(o, 2, NULL));
    CHECK_EQ(EV(o, NEIGHBOUR_LOST), 1);
    net_free(&n);
    fart_keydb_free(&db);

    hs_net(&n, &db, mode, &h, &a);
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 8000));
    fart_mac_auth_drop_key(a->m, id1); /* not the key of the hotspot */
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_ASSOCIATED);
    fart_mac_auth_drop_key(a->m, id0);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_SCAN);
    CHECK_EQ(EV(a, DISASSOCIATED), 1);
    net_free(&n);
    fart_keydb_free(&db);
}

/* fart_mac_pinned() and fart_mac_same_pin() tell the IP adapter which
 * node addresses belong to a verified station: the verified neighbour, the verified client of a
 * hotspot and the verified hotspot of a client, and nobody in the mode
 * off. The pin ends with the key. */
static void pinned_address(uint8_t mode)
{
    bool on = mode != FART_MAC_AUTH_OFF;
    uint8_t id1[FART_AUTH_KEYID_LEN];
    struct fart_keydb db;
    struct net n;
    struct sta *o, *v, *h, *a;

    key_id(1, id1);
    peer_net(&n, &db, mode, &o, &v);
    CHECK_EQ(fart_mac_pinned(o->m, 2), on);
    CHECK(!fart_mac_pinned(o->m, 3));       /* N0ABC does not sign */
    CHECK(!fart_mac_pinned(o->m, 9));       /* nobody */
    /* one key on two node addresses is one station */
    CHECK_EQ(fart_mac_same_pin(o->m, 2, 2), on);
    CHECK(!fart_mac_same_pin(o->m, 2, 3) && !fart_mac_same_pin(o->m, 3, 3));
    fart_mac_auth_drop_key(o->m, id1);
    CHECK(!fart_mac_pinned(o->m, 2));
    net_free(&n);
    fart_keydb_free(&db);

    hs_net(&n, &db, mode, &h, &a);
    CHECK(!fart_mac_pinned(h->m, 2));       /* no lease yet */
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 8000));
    CHECK_EQ(fart_mac_pinned(h->m, 2), on);
    CHECK_EQ(fart_mac_pinned(a->m, 1), on);
    CHECK(!fart_mac_pinned(a->m, 2));
    net_free(&n);
    fart_keydb_free(&db);
}

/* A frame with the key id of the pin and an old counter is a replay
 * only when the key signed it. A real replay is dropped without an
 * alert and is no sign of life of the neighbour. */
static void replay(uint8_t mode)
{
    struct fart_keydb db;
    struct net n;
    struct sta *o, *v;
    uint8_t old[512], f[512];

    if (mode == FART_MAC_AUTH_OFF)
        return;
    peer_net(&n, &db, mode, &o, &v);
    size_t len = v->last_len[FART_FT_HELLO];
    CHECK(len > 0 && len <= sizeof(old));
    memcpy(old, v->last[FART_FT_HELLO], len);
    net_run(&n, 5000); /* newer HELLOs arrive */

    struct fart_mac_stats s0 = sta_stats(o);
    rx(&n, o, old, len);
    struct fart_mac_stats s1 = sta_stats(o);
    CHECK_EQ(s1.auth_replay, s0.auth_replay + 1);
    CHECK_EQ(s1.auth_ok, s0.auth_ok);
    CHECK_EQ(pins(o), 0);
    /* the same key id and counter on a frame that the key did not sign */
    memcpy(f, old, len);
    f[12] ^= 0x01; /* the UID */
    rx(&n, o, f, len);
    s1 = sta_stats(o);
    CHECK_EQ(s1.auth_replay, s0.auth_replay + 1);
    CHECK_EQ(s1.auth_bad_sig, s0.auth_bad_sig + 1);
    CHECK_EQ(s1.auth_pin_addr, 1);
    CHECK(alert(o).has_key_id);
    CHECK(neighbour(o, 2, NULL));

    /* the station is gone: its old HELLO once a second does not keep
     * the entry (the timeout is 3.5 HELLO intervals, 7 s) */
    n.cut[1][0] = true;
    for (unsigned i = 0; i < 20; i++) {
        net_run(&n, 1000);
        rx(&n, o, old, len);
    }
    CHECK(!neighbour(o, 2, NULL));
    net_free(&n);
    fart_keydb_free(&db);
}

/* The address protocol: a station with a verified partner leaves its
 * node address only for a frame of a verified station. */
static void address_protocol(uint8_t mode)
{
    static const uint8_t fixed = FART_ADDR_F_FIXED;
    bool prot = mode != FART_MAC_AUTH_OFF, sign = prot;
    struct fart_mac_config c0 = rig_cfg(FART_MAC_ROLE_PEER, 1, "N0HOT", mode,
                                        sign);
    struct fart_mac_config c1 = rig_cfg(FART_MAC_ROLE_PEER, FART_ADDR_NONE,
                                        "N0CALL", mode, sign);
    struct fart_keydb db;
    struct net n;
    uint8_t f[256], rep[6];
    size_t len;

    memset(&n, 0, sizeof(n));
    rig_db(&db, CS, 6);
    net_add(&n, &c0, &db);
    struct sta *v = net_add(&n, &c1, &db);
    net_run(&n, 8000);
    fart_addr_t addr = fart_mac_get_addr(v->m);
    CHECK(neighbour(v, 1, NULL));
    CHECK_EQ(EV(v, ADDR_CHANGED), 0);

    /* a HELLO of a station that is not verified reports a conflict of
     * the address and says that another UID keeps it */
    fart_put16(rep, addr);
    fart_put32(rep + 2, 0x0BADC0DEu);
    len = mgmt(f, sizeof(f), FART_FT_HELLO, 0x90, FART_ADDR_BROADCAST,
               0xE0000001u, mode == FART_MAC_AUTH_REQUIRE ? "N0ABC" : NULL);
    fart_tlv_put(f, sizeof(f), &len, FART_TLV_ADDR_CONFLICT, rep, sizeof(rep));
    rx(&n, v, f, len);
    if (!prot) {
        CHECK_EQ(EV(v, ADDR_CHANGED), 1);
        CHECK(fart_mac_get_addr(v->m) != addr);
        addr = fart_mac_get_addr(v->m);
    } else {
        CHECK_EQ(EV(v, ADDR_CHANGED), 0);
        CHECK_EQ(fart_mac_get_addr(v->m), addr);
    }
    /* a HELLO from the address itself with the claim "fixed" */
    len = mgmt(f, sizeof(f), FART_FT_HELLO, addr, FART_ADDR_BROADCAST,
               0xE0000002u, NULL);
    fart_tlv_put(f, sizeof(f), &len, FART_TLV_ADDR, &fixed, 1);
    rx(&n, v, f, len);
    if (!prot) {
        CHECK_EQ(EV(v, ADDR_CHANGED), 2);
        CHECK(fart_mac_get_addr(v->m) != addr);
    } else {
        CHECK_EQ(EV(v, ADDR_CHANGED), 0);
        CHECK_EQ(fart_mac_get_addr(v->m), addr);
        /* the report of a verified station moves it */
        len = mgmt(f, sizeof(f), FART_FT_HELLO, 0x91, FART_ADDR_BROADCAST,
                   0xE0000003u, "N1CALL");
        fart_tlv_put(f, sizeof(f), &len, FART_TLV_ADDR_CONFLICT, rep,
                     sizeof(rep));
        len = sign_with(f, sizeof(f), len, 5);
        rx(&n, v, f, len);
        CHECK_EQ(EV(v, ADDR_CHANGED), 1);
        CHECK(fart_mac_get_addr(v->m) != addr);
    }
    net_free(&n);
    fart_keydb_free(&db);
}

/* ------------------------------------------------ hotspot and client */

/* An ACCEPT or REJECT that the verified hotspot did not sign must not
 * answer the JOIN of its client. The nonce of the JOIN is on air in
 * clear. */
static void forged_answer(uint8_t mode)
{
    static const uint8_t ip[5] = { 10, 66, 6, 6, 24 };
    static const uint8_t lease[4] = { 0, 0, 2, 88 };
    static const uint8_t policy = FART_REJECT_POLICY;
    bool prot = mode != FART_MAC_AUTH_OFF;
    struct fart_keydb db;
    struct net n;
    struct sta *h, *a;
    uint8_t f[256], nonce[FART_AUTH_NONCE_LEN];
    const uint8_t *v = NULL;
    size_t len, vl = 0;

    hs_net(&n, &db, mode, &h, &a);
    for (unsigned i = 0; i < 8000 && a->ntx[FART_FT_JOIN] == 0; i++)
        net_step(&n);
    CHECK_EQ(a->ntx[FART_FT_JOIN], 1);
    n.cut[0][1] = true; /* the client does not hear the real answer */
    while (a->on_air)
        net_step(&n);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_JOINING);
    CHECK_EQ(sta_assoc(a).hotspot_auth,
             prot ? FART_AUTH_VERIFIED : FART_AUTH_UNSIGNED);
    CHECK_EQ(fart_mac_tlv_find(a->last[FART_FT_JOIN] + FART_MGMT_HDR_LEN,
                               a->last_len[FART_FT_JOIN] - FART_MGMT_HDR_LEN,
                               FART_TLV_NONCE, &v, &vl), 0);
    CHECK_EQ(vl, sizeof(nonce));
    memcpy(nonce, v, sizeof(nonce));

    if (prot) {
        /* REJECT without signature */
        len = mgmt(f, sizeof(f), FART_FT_REJECT, 1, 2, 0xC0000001u, NULL);
        fart_tlv_put(f, sizeof(f), &len, FART_TLV_NONCE, nonce,
                     sizeof(nonce));
        fart_tlv_put(f, sizeof(f), &len, FART_TLV_REASON, &policy, 1);
        rx(&n, a, f, len);
        CHECK_EQ(sta_assoc(a).state, FART_ASSOC_JOINING);
        CHECK_EQ(EV(a, REJECTED), 0);
        CHECK_EQ(sta_stats(a).auth_pin_addr, 1);
        CHECK_EQ(alert(a).type, FART_FT_REJECT);
        CHECK(!strcmp(alert(a).pinned, "N0HOT"));
    }
    /* ACCEPT without signature, with an address of the forger */
    len = mgmt(f, sizeof(f), FART_FT_ACCEPT, 1, 2, 0xC0000002u, NULL);
    fart_tlv_put(f, sizeof(f), &len, FART_TLV_NONCE, nonce, sizeof(nonce));
    fart_tlv_put(f, sizeof(f), &len, FART_TLV_LEASE, lease, sizeof(lease));
    fart_tlv_put(f, sizeof(f), &len, FART_TLV_IPV4, ip, sizeof(ip));
    size_t plain = len;
    rx(&n, a, f, len);
    if (!prot) {
        CHECK_EQ(sta_assoc(a).state, FART_ASSOC_ASSOCIATED);
        CHECK_EQ(sta_assoc(a).ipv4[1], 66);
        net_free(&n);
        fart_keydb_free(&db);
        return;
    }
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_JOINING);
    CHECK_EQ(sta_stats(a).auth_pin_addr, 2);
    /* the same with the callsign of the hotspot */
    len = mgmt(f, sizeof(f), FART_FT_ACCEPT, 1, 2, 0xC0000002u, "N0HOT");
    fart_tlv_put(f, sizeof(f), &len, FART_TLV_NONCE, nonce, sizeof(nonce));
    fart_tlv_put(f, sizeof(f), &len, FART_TLV_LEASE, lease, sizeof(lease));
    fart_tlv_put(f, sizeof(f), &len, FART_TLV_IPV4, ip, sizeof(ip));
    rx(&n, a, f, len);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_JOINING);
    CHECK_EQ(sta_stats(a).auth_pin_addr, 3);
    /* and signed by another verified station */
    len = mgmt(f, sizeof(f), FART_FT_ACCEPT, 1, 2, 0xC0000002u, "N1CALL");
    fart_tlv_put(f, sizeof(f), &len, FART_TLV_NONCE, nonce, sizeof(nonce));
    fart_tlv_put(f, sizeof(f), &len, FART_TLV_LEASE, lease, sizeof(lease));
    fart_tlv_put(f, sizeof(f), &len, FART_TLV_IPV4, ip, sizeof(ip));
    CHECK(len > plain);
    len = sign_with(f, sizeof(f), len, 5);
    rx(&n, a, f, len);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_JOINING);
    CHECK_EQ(sta_stats(a).auth_pin_addr, 4);
    CHECK_EQ(EV(a, ASSOCIATED), 0);

    /* the answer of the hotspot itself is taken */
    n.cut[0][1] = false;
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 20000));
    CHECK_EQ(sta_assoc(a).ipv4[1], 73);
    CHECK_EQ(sta_assoc(a).hotspot_auth, FART_AUTH_VERIFIED);
    net_free(&n);
    fart_keydb_free(&db);
}

/* A BEACON with another epoch or a LEAVE that the verified hotspot did
 * not sign must not end the association of its client. */
static void forged_disassoc(uint8_t mode)
{
    bool prot = mode != FART_MAC_AUTH_OFF;
    struct fart_keydb db;
    struct net n;
    struct sta *h, *a;
    uint8_t f[256];
    size_t len;

    hs_net(&n, &db, mode, &h, &a);
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 8000));
    net_run(&n, 3000);
    CHECK_EQ(pins(a), 0);
    CHECK_EQ(pins(h), 0);

    len = beacon(f, sizeof(f), 0x0BADBEEFu, NULL);
    rx(&n, a, f, len);
    if (!prot) {
        CHECK(sta_assoc(a).state != FART_ASSOC_ASSOCIATED);
        CHECK_EQ(EV(a, DISASSOCIATED), 1);
        net_free(&n);
        fart_keydb_free(&db);
        return;
    }
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_ASSOCIATED);
    CHECK_EQ(sta_stats(a).auth_pin_addr, 1);
    CHECK_EQ(alert(a).type, FART_FT_BEACON);
    /* with the callsign of the hotspot */
    len = beacon(f, sizeof(f), 0x0BADBEEFu, "N0HOT");
    rx(&n, a, f, len);
    CHECK_EQ(sta_stats(a).auth_pin_addr, 2);
    /* signed by another verified station */
    len = beacon(f, sizeof(f), 0x0BADBEEFu, "N1CALL");
    len = sign_with(f, sizeof(f), len, 5);
    rx(&n, a, f, len);
    CHECK_EQ(sta_stats(a).auth_pin_addr, 3);
    /* LEAVE without signature, and signed by another verified station */
    len = mgmt(f, sizeof(f), FART_FT_LEAVE, 1, FART_ADDR_BROADCAST,
               0xC0000010u, NULL);
    rx(&n, a, f, len);
    CHECK_EQ(sta_stats(a).auth_pin_addr, 4);
    len = mgmt(f, sizeof(f), FART_FT_LEAVE, 1, FART_ADDR_BROADCAST,
               0xC0000011u, "N1CALL");
    len = sign_with(f, sizeof(f), len, 5);
    rx(&n, a, f, len);
    CHECK_EQ(sta_stats(a).auth_pin_addr, 5);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_ASSOCIATED);
    CHECK_EQ(sta_assoc(a).hotspot_auth, FART_AUTH_VERIFIED);
    CHECK(!strcmp(sta_assoc(a).hotspot_callsign, "N0HOT"));
    CHECK_EQ(EV(a, DISASSOCIATED), 0);
    net_run(&n, 3000);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_ASSOCIATED);

    /* the LEAVE of the hotspot itself ends the association */
    fart_mac_shutdown(h->m);
    net_run(&n, 500);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_SCAN);
    CHECK_EQ(EV(a, DISASSOCIATED), 1);
    net_free(&n);
    fart_keydb_free(&db);
}

/* At the hotspot: a JOIN with the address and the UID of a verified
 * client, and a LEAVE in its name, must not end its lease. */
static void forged_client(uint8_t mode)
{
    bool prot = mode != FART_MAC_AUTH_OFF;
    struct fart_mac_client cl;
    struct fart_keydb db;
    struct net n;
    struct sta *h, *a;
    uint8_t f[256];
    size_t len;

    hs_net(&n, &db, mode, &h, &a);
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 8000));
    net_run(&n, 3000);
    CHECK(client(h, "N0CALL", &cl));
    CHECK(cl.active);
    CHECK_EQ(cl.auth, prot ? FART_AUTH_VERIFIED : FART_AUTH_UNSIGNED);
    uint32_t uid = fart_get32(a->last[FART_FT_JOIN] + 10);
    int rejects = h->ntx[FART_FT_REJECT];

    len = join(f, sizeof(f), h, 2, uid, "N0ABC");
    rx(&n, h, f, len);
    CHECK(client(h, "N0CALL", &cl));
    if (!prot) {
        /* the old client "again" under another name: its lease is over */
        CHECK(!cl.active);
        CHECK(client(h, "N0ABC", &cl));
        CHECK(cl.active);
        CHECK_EQ(cl.addr, 2);
        net_free(&n);
        fart_keydb_free(&db);
        return;
    }
    CHECK(cl.active);
    CHECK_EQ(cl.addr, 2);
    CHECK(!client(h, "N0ABC", NULL));
    CHECK_EQ(sta_stats(h).auth_pin_addr, 1);
    CHECK_EQ(alert(h).type, FART_FT_JOIN);
    /* the hotspot does not answer: its REJECT would be signed */
    net_run(&n, 300);
    CHECK_EQ(h->ntx[FART_FT_REJECT], rejects);
    /* a JOIN of another verified station with this address and UID */
    len = join(f, sizeof(f), h, 2, uid, "N1CALL");
    len = sign_with(f, sizeof(f), len, 5);
    rx(&n, h, f, len);
    CHECK(client(h, "N0CALL", &cl));
    CHECK(cl.active);
    CHECK(!client(h, "N1CALL", NULL));
    CHECK_EQ(sta_stats(h).auth_pin_addr, 2);

    /* LEAVE without signature, and signed by another verified station */
    len = mgmt(f, sizeof(f), FART_FT_LEAVE, 2, FART_ADDR_BROADCAST,
               0xC0000020u, NULL);
    rx(&n, h, f, len);
    len = mgmt(f, sizeof(f), FART_FT_LEAVE, 2, FART_ADDR_BROADCAST,
               0xC0000021u, "N1CALL");
    len = sign_with(f, sizeof(f), len, 5);
    rx(&n, h, f, len);
    CHECK(client(h, "N0CALL", &cl));
    CHECK(cl.active);
    CHECK_EQ(sta_stats(h).auth_pin_addr, 4);
    CHECK_EQ(EV(h, CLIENT_LEFT), 0);
    net_run(&n, 3000);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_ASSOCIATED);

    /* the LEAVE of the client itself ends the lease */
    fart_mac_shutdown(a->m);
    net_run(&n, 500);
    CHECK(client(h, "N0CALL", &cl));
    CHECK(!cl.active);
    CHECK_EQ(EV(h, CLIENT_LEFT), 1);
    net_free(&n);
    fart_keydb_free(&db);
}

/* The hotspot must not sign the work of a forger: a JOIN with the
 * address and the nonce of a verified client whose ACCEPT was lost gets
 * no REJECT, because the client would take that REJECT as the answer to
 * its own JOIN. */
static void reflected_reject(uint8_t mode)
{
    bool prot = mode != FART_MAC_AUTH_OFF;
    struct fart_mac_config hc = hs_cfg(mode);
    struct fart_mac_config ac = rig_cfg(FART_MAC_ROLE_CLIENT, 2, "N0CALL",
                                        mode, prot);
    uint8_t f[256], nonce[FART_AUTH_NONCE_LEN];
    struct fart_keydb db;
    struct net n;
    const uint8_t *v = NULL;
    size_t len, vl = 0;

    hc.lease_time_s = 20; /* the renewal comes after 10 s */
    memset(&n, 0, sizeof(n));
    rig_db(&db, CS, 6);
    struct sta *h = net_add(&n, &hc, &db);
    struct sta *a = net_add(&n, &ac, &db);
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 8000));
    int joins = a->ntx[FART_FT_JOIN];
    for (unsigned i = 0; i < 14000 && a->ntx[FART_FT_JOIN] == joins; i++)
        net_step(&n);
    CHECK_EQ(a->ntx[FART_FT_JOIN], joins + 1);
    n.cut[0][1] = true; /* the ACCEPT of the renewal is lost */
    net_run(&n, 300);
    n.cut[0][1] = false;
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_ASSOCIATED);
    CHECK_EQ(fart_mac_tlv_find(a->last[FART_FT_JOIN] + FART_MGMT_HDR_LEN,
                               a->last_len[FART_FT_JOIN] - FART_MGMT_HDR_LEN,
                               FART_TLV_NONCE, &v, &vl), 0);
    CHECK_EQ(vl, sizeof(nonce));
    memcpy(nonce, v, sizeof(nonce));
    int rejects = h->ntx[FART_FT_REJECT];

    /* no callsign and no challenge: a bad request */
    len = mgmt(f, sizeof(f), FART_FT_JOIN, 2, 1, 0xF0000001u, NULL);
    fart_tlv_put(f, sizeof(f), &len, FART_TLV_NONCE, nonce, sizeof(nonce));
    rx(&n, h, f, len);
    net_run(&n, 300);
    if (!prot) {
        CHECK_EQ(h->ntx[FART_FT_REJECT], rejects + 1);
        CHECK_EQ(EV(a, DISASSOCIATED), 1);
        net_free(&n);
        fart_keydb_free(&db);
        return;
    }
    CHECK_EQ(h->ntx[FART_FT_REJECT], rejects);
    CHECK_EQ(sta_stats(h).auth_pin_addr, 1);
    /* a complete JOIN of a guest with the nonce of the client */
    uint8_t chal[FART_AUTH_NONCE_LEN];

    challenge(h, chal);
    len = mgmt(f, sizeof(f), FART_FT_JOIN, 2, 1, 0xF0000002u, "N0ABC");
    fart_tlv_put(f, sizeof(f), &len, FART_TLV_CHALLENGE, chal, sizeof(chal));
    fart_tlv_put(f, sizeof(f), &len, FART_TLV_NONCE, nonce, sizeof(nonce));
    rx(&n, h, f, len);
    /* and one with a verified key under another callsign */
    len = mgmt(f, sizeof(f), FART_FT_JOIN, 2, 1, 0xF0000003u, "N0ABC");
    fart_tlv_put(f, sizeof(f), &len, FART_TLV_CHALLENGE, chal, sizeof(chal));
    fart_tlv_put(f, sizeof(f), &len, FART_TLV_NONCE, nonce, sizeof(nonce));
    len = sign_with(f, sizeof(f), len, 5);
    rx(&n, h, f, len);
    net_run(&n, 300);
    CHECK_EQ(h->ntx[FART_FT_REJECT], rejects);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_ASSOCIATED);
    CHECK_EQ(EV(a, DISASSOCIATED), 0);
    /* the client asks again and keeps its lease */
    net_run(&n, 12000);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_ASSOCIATED);
    CHECK_EQ(EV(a, DISASSOCIATED), 0);
    CHECK_EQ(pins(a), 0);
    net_free(&n);
    fart_keydb_free(&db);
}

/* A guest that takes the node address of a verified client before that
 * client joins must not keep it out: the address follows from the
 * callsign, so everybody knows it. */
static void guest_on_address(uint8_t mode)
{
    struct fart_mac_config hc = hs_cfg(mode);
    struct fart_mac_config ac = rig_cfg(FART_MAC_ROLE_CLIENT, 2, "N0CALL",
                                        mode, mode != FART_MAC_AUTH_OFF);
    struct fart_mac_client cl;
    struct fart_keydb db;
    struct net n;
    uint8_t f[256];

    memset(&n, 0, sizeof(n));
    rig_db(&db, CS, 6);
    struct sta *h = net_add(&n, &hc, &db);
    struct sta *a = net_add(&n, &ac, &db);
    n.cut[0][1] = n.cut[1][0] = true; /* N0CALL is not there yet */
    net_run(&n, 3000);
    size_t len = join(f, sizeof(f), h, 2, 0xD0000100u, "N0ABC");
    rx(&n, h, f, len);
    net_run(&n, 300);
    CHECK_EQ(client(h, "N0ABC", &cl) && cl.active,
             mode != FART_MAC_AUTH_REQUIRE);
    n.cut[0][1] = n.cut[1][0] = false;
    bool in = net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 20000);
    if (mode == FART_MAC_AUTH_OFF) {
        /* two guests, one address: the second one stays out */
        CHECK(!in);
    } else {
        CHECK(in);
        CHECK(client(h, "N0CALL", &cl));
        CHECK(cl.active);
        CHECK_EQ(cl.addr, 2);
        CHECK_EQ(cl.auth, FART_AUTH_VERIFIED);
        if (mode == FART_MAC_AUTH_IF_KNOWN) {
            CHECK(client(h, "N0ABC", &cl));
            CHECK(!cl.active);
            CHECK_EQ(EV(h, CLIENT_LEFT), 1);
        }
        /* the guest can not come back to the address */
        len = join(f, sizeof(f), h, 2, 0xD0000100u, "N0ABC");
        rx(&n, h, f, len);
        net_run(&n, 300);
        CHECK(client(h, "N0CALL", &cl));
        CHECK(cl.active);
    }
    net_free(&n);
    fart_keydb_free(&db);
}

/* Guests that hold every slot of an open hotspot do not keep a
 * verified station out, and no guest takes the slot of a verified
 * client. */
static void guest_slots(uint8_t mode)
{
    static const char *const guest[] = { "N0GA", "N0GB", "N0GC", "N0GD",
                                         "N0GE", "N0GF", "N0GG" };
    struct fart_mac_config hc = hs_cfg(mode);
    struct fart_mac_config ac = rig_cfg(FART_MAC_ROLE_CLIENT, 2, "N0CALL",
                                        mode, mode != FART_MAC_AUTH_OFF);
    struct fart_mac_client cl;
    struct fart_keydb db;
    struct net n;
    uint8_t f[256];
    size_t len;

    hc.pool.ipv4_count = 3;
    memset(&n, 0, sizeof(n));
    rig_db(&db, CS, 6);
    struct sta *h = net_add(&n, &hc, &db);
    struct sta *a = net_add(&n, &ac, &db);
    n.cut[0][1] = n.cut[1][0] = true; /* N0CALL is not there yet */
    net_run(&n, 3000);
    for (unsigned i = 0; i < 4; i++) {
        len = join(f, sizeof(f), h, (fart_addr_t)(0x50 + i), 0xD0000000u + i,
                   guest[i]);
        rx(&n, h, f, len);
        net_run(&n, 200);
    }
    n.cut[0][1] = n.cut[1][0] = false;
    if (mode == FART_MAC_AUTH_REQUIRE) {
        /* a closed hotspot has no guests */
        CHECK_EQ(fart_mac_get_clients(h->m, NULL, 0), 0);
        CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 20000));
        CHECK_EQ(pins(h), 0);
        net_free(&n);
        fart_keydb_free(&db);
        return;
    }
    CHECK_EQ(fart_mac_get_clients(h->m, NULL, 0), 3);
    CHECK(client(h, "N0GA", &cl) && cl.active);
    CHECK(client(h, "N0GC", &cl) && cl.active);
    CHECK(!client(h, "N0GD", NULL)); /* no slot is left for a guest */
    CHECK_EQ(EV(h, CLIENT_LEFT), 0);
    if (mode == FART_MAC_AUTH_OFF) {
        /* nobody is verified: N0CALL is one more guest without a slot */
        CHECK(!net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 20000));
        CHECK(!client(h, "N0CALL", NULL));
        net_free(&n);
        fart_keydb_free(&db);
        return;
    }

    /* the verified station takes the slot of the guest that came first */
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 20000));
    CHECK(client(h, "N0CALL", &cl));
    CHECK(cl.active);
    CHECK_EQ(cl.auth, FART_AUTH_VERIFIED);
    CHECK(!client(h, "N0GA", NULL));
    CHECK(client(h, "N0GB", &cl) && cl.active);
    CHECK_EQ(EV(h, CLIENT_LEFT), 1);
    CHECK_EQ(h->ev_addr[FART_MAC_EV_CLIENT_LEFT], 0x50);

    /* more guests: the verified client keeps its slot */
    for (unsigned i = 4; i < 7; i++) {
        len = join(f, sizeof(f), h, (fart_addr_t)(0x50 + i), 0xD0000000u + i,
                   guest[i]);
        rx(&n, h, f, len);
        net_run(&n, 200);
    }
    CHECK(client(h, "N0CALL", &cl));
    CHECK(cl.active);
    CHECK_EQ(sta_assoc(a).state, FART_ASSOC_ASSOCIATED);
    CHECK_EQ(pins(h), 0);
    net_free(&n);
    fart_keydb_free(&db);
}

/* ------------------------------------------------- text from the air */

/* A BEACON of `src` without signature, with this network name. */
static size_t beacon_named(uint8_t *f, size_t cap, fart_addr_t src,
                           const char *name, size_t nl)
{
    uint8_t ap[FART_AP_INFO_FIXED_LEN + 64];
    size_t len = mgmt(f, cap, FART_FT_BEACON, src, FART_ADDR_BROADCAST,
                      0xBEAC0007u, "N0XYZ");

    memset(ap, 0, sizeof(ap));
    fart_put16(ap + 1, FART_REQ_IPV4);
    fart_put16(ap + 3, 60);
    fart_put32(ap + 5, 7);
    memcpy(ap + FART_AP_INFO_FIXED_LEN, name, nl);
    fart_tlv_put(f, cap, &len, FART_TLV_AP_INFO, ap,
                 FART_AP_INFO_FIXED_LEN + nl);
    return len;
}

static size_t networks(const struct sta *s, struct fart_mac_network *nw)
{
    size_t k = fart_mac_get_networks(s->m, nw, FART_MAC_NETS_MAX);

    return k < FART_MAC_NETS_MAX ? k : FART_MAC_NETS_MAX;
}

/* The network name of a BEACON and the DTN name of an ACCEPT go into
 * the log and into the answers of the control socket, where a blank
 * starts a new column and a newline a new row. A frame with such a
 * text is malformed in every mode, also with a good signature. */
static void air_text(uint8_t mode)
{
    static const char *const bad[] = {
        "X key_state=verified",     /* a column of fartctl networks */
        "X\nneighbour addr=0x0002", /* a row */
        "\x1b[2J",                  /* an escape sequence */
        "NET\x80",                  /* no ASCII */
        "tab\there",
        "123456789012345678901234567890123", /* 33 bytes */
    };
    static const uint8_t lease[4] = { 0, 0, 2, 88 };
    static const char eid_bad[] = "\x02" "dtn://x y/";
    static const char eid_ok[] = "\x02" "dtn://n0call.fart.test/";
    struct fart_mac_network nw[FART_MAC_NETS_MAX];
    struct fart_keydb db;
    struct net n;
    struct sta *o, *v, *h, *a;
    uint8_t f[320], nonce[FART_AUTH_NONCE_LEN];
    const uint8_t *p = NULL;
    size_t len, vl = 0;

    CHECK(fart_mac_text_ok("NET_1.a~!", 9));
    CHECK(fart_mac_text_ok("", 0));
    CHECK(!fart_mac_text_ok("a b", 3) && !fart_mac_text_ok("a\0b", 3) &&
          !fart_mac_text_ok("a\x7f", 2));

    /* the BEACON of a hotspot that nobody knows */
    peer_net(&n, &db, mode, &o, &v);
    CHECK_EQ(networks(o, nw), 0);
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        uint64_t before = sta_stats(o).rx_bad_text;

        len = beacon_named(f, sizeof(f), 7, bad[i], strlen(bad[i]));
        rx(&n, o, f, len);
        CHECK_EQ(sta_stats(o).rx_bad_text, before + 1);
        CHECK_EQ(networks(o, nw), 0);
        CHECK(!neighbour(o, 7, NULL));
    }
    len = beacon_named(f, sizeof(f), 7, "NET_1", 5);
    rx(&n, o, f, len);
    if (mode == FART_MAC_AUTH_REQUIRE) {
        CHECK_EQ(networks(o, nw), 0); /* not signed */
    } else {
        CHECK_EQ(networks(o, nw), 1);
        CHECK(!strcmp(nw[0].net_name, "NET_1"));
    }
    net_free(&n);
    fart_keydb_free(&db);

    /* the ACCEPT of the hotspot, signed where the mode asks for it */
    hs_net(&n, &db, mode, &h, &a);
    for (unsigned i = 0; i < 8000 && a->ntx[FART_FT_JOIN] == 0; i++)
        net_step(&n);
    n.cut[0][1] = true;
    while (a->on_air)
        net_step(&n);
    CHECK_EQ(fart_mac_tlv_find(a->last[FART_FT_JOIN] + FART_MGMT_HDR_LEN,
                               a->last_len[FART_FT_JOIN] - FART_MGMT_HDR_LEN,
                               FART_TLV_NONCE, &p, &vl), 0);
    CHECK_EQ(vl, sizeof(nonce));
    memcpy(nonce, p, sizeof(nonce));
    if (forge_ctr < ((uint64_t)1 << 62))
        forge_ctr = (uint64_t)1 << 62; /* above the counters of the hotspot */
    for (int good = 0; good < 2; good++) {
        const char *eid = good ? eid_ok : eid_bad;
        uint64_t before = sta_stats(a).rx_bad_text;

        len = mgmt(f, sizeof(f), FART_FT_ACCEPT, 1, 2, 0xC0000004u,
                   mode != FART_MAC_AUTH_OFF ? "N0HOT" : NULL);
        fart_tlv_put(f, sizeof(f), &len, FART_TLV_NONCE, nonce,
                     sizeof(nonce));
        fart_tlv_put(f, sizeof(f), &len, FART_TLV_LEASE, lease,
                     sizeof(lease));
        fart_tlv_put(f, sizeof(f), &len, FART_TLV_DTN_NODE,
                     (const uint8_t *)eid, strlen(eid));
        if (mode != FART_MAC_AUTH_OFF)
            len = sign_with(f, sizeof(f), len, 0);
        rx(&n, a, f, len);
        if (!good) {
            CHECK_EQ(sta_stats(a).rx_bad_text, before + 1);
            CHECK_EQ(sta_assoc(a).state, FART_ASSOC_JOINING);
        } else {
            CHECK_EQ(sta_stats(a).rx_bad_text, before);
            CHECK_EQ(sta_assoc(a).state, FART_ASSOC_ASSOCIATED);
            CHECK(!strcmp(sta_assoc(a).dtn_eid, "dtn://n0call.fart.test/"));
        }
    }
    CHECK_EQ(pins(a), 0);
    net_free(&n);
    fart_keydb_free(&db);
}

/* A DATA frame for `dst` with a relayed MSDU of `orig` inside, sent by
 * `src`. */
static void inject_relayed(struct net *n, struct sta *to, fart_addr_t src,
                           fart_addr_t dst, fart_addr_t orig, uint16_t seq)
{
    struct fart_frame_hdr h = { .version = FART_MAC_VERSION,
        .type = FART_FT_DATA, .network_id = NET, .dst = dst, .src = src };
    struct fart_relay_hdr rh = { .dst = dst, .src = orig, .rid = seq,
                                 .pt = FART_PT_TEST };
    uint8_t f[64], msdu[FART_RELAY_HDR_LEN + 4] = { 0 };

    fart_relay_put_hdr(msdu, &rh);
    size_t len = fart_frame_build_data(f, sizeof(f), &h, fart_seqctl(seq, 0),
                                       FART_PT_RELAY, msdu, sizeof(msdu));
    fart_mac_rx(to->m, f, len, n->now, -40.0f, 20.0f);
}

/* The last hop of a relayed MSDU comes from the hotspot of the client
 * or from the originator. Another partner can not deliver an MSDU in
 * the name of a third station. */
static void relay_last_hop(uint8_t mode)
{
    /* all three stations have a known key here */
    static const char *const cs3[] = { "N0HOT", "N0CALL", "N0ABC" };
    bool sign = mode != FART_MAC_AUTH_OFF;
    struct fart_mac_config hc = hs_cfg(mode);
    struct fart_mac_config ac = rig_cfg(FART_MAC_ROLE_CLIENT, 2, "N0CALL",
                                        mode, sign);
    struct fart_mac_config bc = rig_cfg(FART_MAC_ROLE_CLIENT, 3, "N0ABC",
                                        mode, sign);
    struct fart_mac_neighbour nb;
    struct fart_keydb db;
    struct net n;

    memset(&n, 0, sizeof(n));
    rig_db(&db, cs3, 3);
    net_add(&n, &hc, &db);
    struct sta *a = net_add(&n, &ac, &db);
    struct sta *b = net_add(&n, &bc, &db);
    CHECK(net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 10000));
    CHECK(net_until_state(&n, b, FART_ASSOC_ASSOCIATED, 10000));
    net_run(&n, 5000);
    CHECK(neighbour(a, 3, &nb));
    CHECK(nb.partner);

    uint64_t drop = sta_stats(a).relay_drop;
    inject_relayed(&n, a, 3, 2, 0x99, 1);
    net_run(&n, 100);
    CHECK_EQ(a->ndel, 0);
    CHECK_EQ(sta_stats(a).relay_drop, drop + 1);
    /* from the originator itself */
    inject_relayed(&n, a, 3, 2, 3, 2);
    net_run(&n, 100);
    CHECK_EQ(a->ndel, 1);
    CHECK_EQ(a->del_src, 3);
    /* from the hotspot */
    inject_relayed(&n, a, 1, 2, 0x99, 1);
    net_run(&n, 100);
    CHECK_EQ(a->ndel, 2);
    CHECK_EQ(a->del_src, 0x99);
    net_free(&n);
    fart_keydb_free(&db);
}

/* ---------------------------------------------------------------- main */

/* ------------------------------------------------ limits of an ACCEPT */

/* The client of hs_net() waits for the answer to its JOIN and does not
 * hear the hotspot. It gets an ACCEPT with these address TLVs (NULL =
 * none) from the address of the hotspot, with the signature of the
 * hotspot unless the mode is off. Whoever sent it, the client takes
 * only what a hotspot may give (FART_MAC_POOL_* in fart/mac.h). */
static struct fart_mac_assoc accept_tlv(uint8_t mode, const uint8_t *ip4,
                                        const uint8_t *gw, const uint8_t *ip6,
                                        size_t ip6_len, const uint8_t *dns,
                                        size_t dns_len, uint64_t *refused)
{
    static const uint8_t lease[4] = { 0, 0, 2, 88 };
    struct fart_mac_assoc as;
    struct fart_keydb db;
    struct net n;
    struct sta *h, *a;
    uint8_t f[320], nonce[FART_AUTH_NONCE_LEN];
    const uint8_t *v = NULL;
    size_t len, vl = 0;

    hs_net(&n, &db, mode, &h, &a);
    for (unsigned i = 0; i < 8000 && a->ntx[FART_FT_JOIN] == 0; i++)
        net_step(&n);
    CHECK_EQ(a->ntx[FART_FT_JOIN], 1);
    n.cut[0][1] = true;
    while (a->on_air)
        net_step(&n);
    CHECK_EQ(fart_mac_tlv_find(a->last[FART_FT_JOIN] + FART_MGMT_HDR_LEN,
                               a->last_len[FART_FT_JOIN] - FART_MGMT_HDR_LEN,
                               FART_TLV_NONCE, &v, &vl), 0);
    CHECK_EQ(vl, sizeof(nonce));
    memcpy(nonce, v, sizeof(nonce));
    len = mgmt(f, sizeof(f), FART_FT_ACCEPT, 1, 2, 0xC0000003u,
               mode != FART_MAC_AUTH_OFF ? "N0HOT" : NULL);
    fart_tlv_put(f, sizeof(f), &len, FART_TLV_NONCE, nonce, sizeof(nonce));
    fart_tlv_put(f, sizeof(f), &len, FART_TLV_LEASE, lease, sizeof(lease));
    if (ip4)
        fart_tlv_put(f, sizeof(f), &len, FART_TLV_IPV4, ip4, 5);
    if (gw)
        fart_tlv_put(f, sizeof(f), &len, FART_TLV_GATEWAY, gw, 4);
    if (dns)
        fart_tlv_put(f, sizeof(f), &len, FART_TLV_DNS, dns, dns_len);
    if (ip6)
        fart_tlv_put(f, sizeof(f), &len, FART_TLV_IPV6, ip6, ip6_len);
    if (mode != FART_MAC_AUTH_OFF) {
        /* above every counter of the real hotspot */
        if (forge_ctr < ((uint64_t)1 << 62))
            forge_ctr = (uint64_t)1 << 62;
        len = sign_with(f, sizeof(f), len, 0);
    }
    rx(&n, a, f, len);
    as = sta_assoc(a);
    CHECK_EQ(as.state, FART_ASSOC_ASSOCIATED);
    CHECK_EQ(pins(a), 0);
    *refused = sta_stats(a).accept_out_of_range;
    net_free(&n);
    fart_keydb_free(&db);
    return as;
}

static struct fart_mac_assoc accept_with(uint8_t mode, const uint8_t *ip4,
                                         const uint8_t *gw,
                                         const uint8_t *ip6, uint64_t *refused)
{
    return accept_tlv(mode, ip4, gw, ip6, 18, NULL, 0, refused);
}

/* The place of the gateway, the IPV6 TLV of the old length and the DNS
 * servers. */
static void accept_fields(uint8_t mode)
{
    static const uint8_t ok6[18] = { 0xfd, 0x00, 0x00, 0x66, 0, 0, 0, 1,
                                     0, 0, 0, 0, 0, 0, 0, 0, 64, 48 };
    static const uint8_t ip4[5] = { 10, 66, 0, 7, 24 };
    static const uint8_t gw_out[4] = { 10, 66, 1, 1 };   /* next subnet */
    static const uint8_t gw_own[4] = { 10, 66, 0, 7 };   /* the client */
    static const uint8_t gw_net[4] = { 10, 66, 0, 0 };
    static const uint8_t gw_bc[4] = { 10, 66, 0, 255 };
    static const uint8_t gw_ok[4] = { 10, 66, 0, 254 };
    static const uint8_t ip4_31[5] = { 10, 66, 0, 6, 31 };
    static const uint8_t gw_31[4] = { 10, 66, 0, 7 };
    /* 1.1.1.1, 224.0.0.1, 8.8.8.8, 9.9.9.9, 0.0.0.0 */
    static const uint8_t dns[20] = { 1, 1, 1, 1, 224, 0, 0, 1, 8, 8, 8, 8,
                                     9, 9, 9, 9, 0, 0, 0, 0 };
    const uint8_t *bad_gw[] = { gw_out, gw_own, gw_net, gw_bc };
    struct fart_mac_assoc as;
    uint64_t refused;

    for (size_t i = 0; i < sizeof(bad_gw) / sizeof(bad_gw[0]); i++) {
        as = accept_with(mode, ip4, bad_gw[i], NULL, &refused);
        CHECK(as.has_ipv4 && !as.has_gateway);
        CHECK_EQ(refused, 1);
    }
    as = accept_with(mode, ip4, gw_ok, NULL, &refused);
    CHECK(as.has_gateway && as.gateway[3] == 254);
    CHECK_EQ(refused, 0);
    /* a /31 has no network and no broadcast address */
    as = accept_with(mode, ip4_31, gw_31, NULL, &refused);
    CHECK(as.has_ipv4 && as.has_gateway);
    CHECK_EQ(refused, 0);
    /* an IPV6 TLV without the length of the pool */
    as = accept_tlv(mode, NULL, NULL, ok6, 17, NULL, 0, &refused);
    CHECK(!as.has_ipv6);
    CHECK_EQ(refused, 1);
    /* the unicast servers, at most three of them */
    as = accept_tlv(mode, ip4, gw_ok, NULL, 0, dns, 8, &refused);
    CHECK_EQ(as.dns4_n, 1);
    CHECK(as.dns4[0][0] == 1);
    CHECK_EQ(refused, 1);
    as = accept_tlv(mode, ip4, gw_ok, NULL, 0, dns + 8, 8, &refused);
    CHECK_EQ(as.dns4_n, 2);
    CHECK_EQ(refused, 0);
    as = accept_tlv(mode, ip4, gw_ok, NULL, 0, dns, 20, &refused);
    CHECK_EQ(as.dns4_n, 3);
    CHECK(as.dns4[2][0] == 9);
    CHECK_EQ(refused, 1);
    as = accept_tlv(mode, ip4, gw_ok, NULL, 0, dns + 8, 7, &refused);
    CHECK_EQ(as.dns4_n, 1);
    CHECK_EQ(refused, 1);
}

static void accept_limits(uint8_t mode)
{
    static const uint8_t gw[4] = { 10, 66, 0, 1 };
    static const uint8_t gw_multi[4] = { 224, 0, 0, 1 };
    /* 16 bytes prefix, length of the client prefix, length of the pool */
    static const uint8_t ok6[18] = { 0xfd, 0x00, 0x00, 0x66, 0, 0, 0, 1,
                                     0, 0, 0, 0, 0, 0, 0, 0, 64, 48 };
    uint8_t ip4[5] = { 10, 66, 0, 7, 16 }, ip6[18];
    struct fart_mac_assoc as;
    uint64_t refused;

    /* the shortest prefixes that a hotspot may give */
    memcpy(ip6, ok6, 18);
    ip6[16] = FART_MAC_POOL_IPV6_CLIENT_MIN;
    ip6[17] = FART_MAC_POOL_IPV6_LEN_MIN;
    as = accept_with(mode, ip4, gw, ip6, &refused);
    CHECK(as.has_ipv4 && as.ipv4_prefix == 16 && as.ipv4[3] == 7);
    CHECK(as.has_gateway && as.gateway[3] == 1);
    CHECK(as.has_ipv6 && as.ipv6_len == 48 && as.ipv6_net_len == 32);
    CHECK_EQ(refused, 0);

    /* 10.66.0.7/1 would put half of the IPv4 space on the radio
     * interface. The gateway goes with the address. */
    ip4[4] = 1;
    as = accept_with(mode, ip4, gw, ok6, &refused);
    CHECK(!as.has_ipv4 && !as.has_gateway && as.ipv4_prefix == 0);
    CHECK(as.has_ipv6 && as.ipv6_len == 64);
    CHECK_EQ(refused, 1);
    ip4[4] = 15;
    as = accept_with(mode, ip4, NULL, NULL, &refused);
    CHECK(!as.has_ipv4);
    CHECK_EQ(refused, 1);
    ip4[4] = 33;
    as = accept_with(mode, ip4, NULL, NULL, &refused);
    CHECK(!as.has_ipv4);
    /* no unicast address, and a gateway that is none */
    ip4[4] = 24;
    ip4[0] = 224;
    as = accept_with(mode, ip4, gw, NULL, &refused);
    CHECK(!as.has_ipv4 && !as.has_gateway);
    ip4[0] = 127;
    as = accept_with(mode, ip4, NULL, NULL, &refused);
    CHECK(!as.has_ipv4);
    ip4[0] = 0;
    as = accept_with(mode, ip4, NULL, NULL, &refused);
    CHECK(!as.has_ipv4);
    ip4[0] = 10;
    as = accept_with(mode, ip4, gw_multi, NULL, &refused);
    CHECK(as.has_ipv4 && !as.has_gateway);
    CHECK_EQ(refused, 1);

    /* 2000::/8 for the network behind the client, out of a pool /3 */
    memcpy(ip6, ok6, 18);
    ip6[0] = 0x20;
    ip6[16] = 8;
    ip6[17] = 3;
    ip4[4] = 24;
    as = accept_with(mode, ip4, gw, ip6, &refused);
    CHECK(as.has_ipv4 && !as.has_ipv6 && as.ipv6_len == 0 &&
          as.ipv6_net_len == 0);
    CHECK_EQ(refused, 1);
    memcpy(ip6, ok6, 18);
    ip6[16] = 47;                   /* client prefix too short */
    ip6[17] = 40;
    as = accept_with(mode, NULL, NULL, ip6, &refused);
    CHECK(!as.has_ipv6);
    ip6[16] = 64;
    ip6[17] = 31;                   /* pool too short */
    as = accept_with(mode, NULL, NULL, ip6, &refused);
    CHECK(!as.has_ipv6);
    ip6[17] = 64;                   /* pool not shorter than the prefix */
    as = accept_with(mode, NULL, NULL, ip6, &refused);
    CHECK(!as.has_ipv6);
    ip6[16] = 129;
    ip6[17] = 48;
    as = accept_with(mode, NULL, NULL, ip6, &refused);
    CHECK(!as.has_ipv6);
    memcpy(ip6, ok6, 18);
    ip6[0] = 0xff;                  /* multicast */
    as = accept_with(mode, NULL, NULL, ip6, &refused);
    CHECK(!as.has_ipv6);
    ip6[0] = 0xfe;                  /* link-local */
    ip6[1] = 0x80;
    as = accept_with(mode, NULL, NULL, ip6, &refused);
    CHECK(!as.has_ipv6);
    ip6[0] = 0;                     /* ::/8 */
    as = accept_with(mode, NULL, NULL, ip6, &refused);
    CHECK(!as.has_ipv6);
    CHECK_EQ(refused, 1);
}

static void each_mode(void (*fn)(uint8_t mode))
{
    for (size_t i = 0; i < NMODES; i++) {
        int before = test_failures;

        fn(MODES[i]);
        if (test_failures != before)
            fprintf(stderr, "  ... in the mode %u\n", MODES[i]);
    }
}

static void test_unsigned_overwrite(void) { each_mode(unsigned_overwrite); }
static void test_forged_callsign(void)    { each_mode(forged_callsign); }
static void test_callsign_field(void)     { each_mode(callsign_field); }
static void test_forged_leave(void)       { each_mode(forged_leave); }
static void test_forged_eviction(void)    { each_mode(forged_eviction); }
static void test_verified_conflict(void)  { each_mode(verified_conflict); }
static void test_key_change(void)         { each_mode(key_change); }
static void test_drop_key(void)           { each_mode(drop_key); }
static void test_pinned_address(void)     { each_mode(pinned_address); }
static void test_forged_answer(void)      { each_mode(forged_answer); }
static void test_forged_disassoc(void)    { each_mode(forged_disassoc); }
static void test_forged_client(void)      { each_mode(forged_client); }
static void test_replay(void)             { each_mode(replay); }
static void test_air_text(void)           { each_mode(air_text); }
static void test_address_protocol(void)   { each_mode(address_protocol); }
static void test_reflected_reject(void)   { each_mode(reflected_reject); }
static void test_guest_on_address(void)   { each_mode(guest_on_address); }
static void test_guest_slots(void)        { each_mode(guest_slots); }
static void test_relay_last_hop(void)     { each_mode(relay_last_hop); }
static void test_accept_limits(void)      { each_mode(accept_limits); }
static void test_accept_fields(void)      { each_mode(accept_fields); }

int main(void)
{
    RUN(test_unsigned_overwrite);
    RUN(test_forged_callsign);
    RUN(test_callsign_field);
    RUN(test_forged_leave);
    RUN(test_forged_eviction);
    RUN(test_verified_conflict);
    RUN(test_key_change);
    RUN(test_drop_key);
    RUN(test_pinned_address);
    RUN(test_forged_answer);
    RUN(test_forged_disassoc);
    RUN(test_forged_client);
    RUN(test_replay);
    RUN(test_air_text);
    RUN(test_address_protocol);
    RUN(test_reflected_reject);
    RUN(test_guest_on_address);
    RUN(test_guest_slots);
    RUN(test_relay_last_hop);
    RUN(test_accept_limits);
    RUN(test_accept_fields);
    TEST_END();
}
