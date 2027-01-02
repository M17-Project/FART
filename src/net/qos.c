/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Traffic class of the flow of an IP datagram. See fart/qos.h. */
#include <math.h>
#include <stdbool.h>
#include <string.h>

#include "fart/mac.h"
#include "fart/qos.h"

#define C_CTL   FART_MAC_CLASS_CONTROL
#define C_INT   FART_MAC_CLASS_INTERACTIVE
#define C_BE    FART_MAC_CLASS_BEST_EFFORT
#define C_BULK  FART_MAC_CLASS_BULK
#define C_NONE  0xFFu  /* the rule does not decide */

#define SETS (FART_QOS_FLOWS / FART_QOS_FLOW_WAYS)

/* what fart_qos_flow.id holds */
enum { K_PORTS, K_LABEL, K_PROTO };

/* What the classifier reads from one datagram. */
struct pinfo {
    uint8_t        src[16], dst[16];
    bool           v6;
    unsigned       dscp;      /* class by the DSCP, or C_NONE         */
    unsigned       proto;     /* transport, after IPv6 extensions     */
    uint8_t        kind;
    uint8_t        kproto;    /* protocol in the key, 0 with a label  */
    uint32_t       id;        /* of the key, see fart_qos_flow.id     */
    const uint8_t *l4;        /* transport header, NULL in a fragment
                                 after the first                      */
    size_t         l4len, total;
    bool           frag_first, frag_later;
    uint32_t       frag_id;
};

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)(p[0] << 8 | p[1]);
}

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
           (uint32_t)p[2] << 8 | p[3];
}

static unsigned by_dscp(unsigned dscp)
{
    switch (dscp) {
    case 48: case 56:                     /* CS6, CS7 */
        return C_CTL;
    case 46: case 44: case 40: case 32:   /* EF, VOICE-ADMIT, CS5, CS4 */
    case 34: case 36: case 38: case 24:   /* AF41..AF43, CS3 */
        return C_INT;
    case 8: case 1:                       /* CS1, LE */
        return C_BULK;
    case 10: case 12: case 14:            /* AF11..AF13 */
        return C_BE;
    default:
        return C_NONE;
    }
}

static bool port_in(uint16_t a, uint16_t b, uint16_t lo, uint16_t hi)
{
    return (a >= lo && a <= hi) || (b >= lo && b <= hi);
}

static bool port_is(uint16_t a, uint16_t b, uint16_t p)
{
    return a == p || b == p;
}

static bool parse4(const uint8_t *p, size_t len, struct pinfo *pi)
{
    size_t ihl = (size_t)(p[0] & 0x0F) * 4u;
    uint16_t fr;

    if (ihl < 20 || len < ihl)
        return false;
    memcpy(pi->src, p + 12, 4);
    memcpy(pi->dst, p + 16, 4);
    pi->dscp = by_dscp(p[1] >> 2);
    pi->proto = p[9];
    fr = be16(p + 6);
    pi->frag_later = (fr & 0x1FFF) != 0;
    pi->frag_first = !pi->frag_later && (fr & 0x2000);
    pi->frag_id = be16(p + 4);
    pi->total = be16(p + 2);
    if (pi->total > len || pi->total < ihl)
        pi->total = len;
    if (!pi->frag_later) {
        pi->l4 = p + ihl;
        pi->l4len = pi->total - ihl;
    }
    return true;
}

static bool parse6(const uint8_t *p, size_t len, struct pinfo *pi)
{
    unsigned nh;
    size_t off = 40;

    if (len < 40)
        return false;
    pi->v6 = true;
    memcpy(pi->src, p + 8, 16);
    memcpy(pi->dst, p + 24, 16);
    pi->dscp = by_dscp(((unsigned)(p[0] & 0x0F) << 2) | (p[1] >> 6));
    pi->total = len;
    nh = p[6];
    /* extension headers: hop-by-hop, routing, destination options,
     * fragment */
    for (int k = 0; k < 8; k++) {
        if (nh == 0 || nh == 43 || nh == 60) {
            if (off + 2 > len)
                return false;
            unsigned next = p[off];
            off += ((size_t)p[off + 1] + 1u) * 8u;
            nh = next;
        } else if (nh == 44) {
            if (off + 8 > len)
                return false;
            uint16_t fr = be16(p + off + 2);
            pi->frag_later = (fr & 0xFFF8) != 0;
            pi->frag_first = !pi->frag_later && (fr & 1);
            pi->frag_id = be32(p + off + 4);
            nh = p[off];
            off += 8;
            if (pi->frag_later)
                break;
        } else {
            break;
        }
    }
    if (off > len)
        return false;
    pi->proto = nh;
    if (!pi->frag_later) {
        pi->l4 = p + off;
        pi->l4len = len - off;
    }
    pi->id = ((uint32_t)(p[1] & 0x0F) << 16) | be16(p + 2);
    return true;
}

/* Fills `pi`; false if the datagram is not IP or too short. */
static bool parse(const uint8_t *pkt, size_t len, struct pinfo *pi)
{
    memset(pi, 0, sizeof(*pi));
    if (!pkt || len < 1)
        return false;
    if (pkt[0] >> 4 == 4 && len >= 20) {
        if (!parse4(pkt, len, pi))
            return false;
    } else if (pkt[0] >> 4 == 6) {
        if (!parse6(pkt, len, pi))
            return false;
    } else {
        return false;
    }
    if (pi->v6 && pi->id != 0) {
        pi->kind = K_LABEL;  /* the label names the flow, not the protocol */
    } else if (pi->proto == 6 || pi->proto == 17) {
        pi->kind = K_PORTS;
        pi->kproto = (uint8_t)pi->proto;
        pi->id = pi->l4 && pi->l4len >= 4
                     ? (uint32_t)be16(pi->l4) << 16 | be16(pi->l4 + 2)
                     : 0;
    } else {
        pi->kind = K_PROTO;
        pi->kproto = (uint8_t)pi->proto;
        pi->id = 0;
    }
    return true;
}

/* A TCP segment without data that only acknowledges. */
static bool plain_ack(const uint8_t *pkt, const struct pinfo *pi)
{
    const uint8_t *t = pi->l4;
    size_t hl = (size_t)(t[12] >> 4) * 4u;

    if (pi->frag_first || hl < 20 || hl != pi->l4len)
        return false;
    if ((t[12] & 0x0F) || (t[13] & ~0x08u) != 0x10u)
        return false;
    if ((pi->v6 ? pkt[1] >> 4 : pkt[1]) & 3u)
        return false;
    for (size_t i = 20; i < hl && t[i] != 0;) {
        if (t[i] == 1) {
            i++;
            continue;
        }
        if (t[i] == 5 || i + 1 >= hl || t[i + 1] < 2)
            return false;
        i += t[i + 1];
    }
    return true;
}

bool fart_qos_ack_replaces(const uint8_t *pkt, size_t len,
                           const uint8_t *old, size_t old_len, bool *flow)
{
    struct pinfo a, b;

    *flow = false;
    if (!parse(pkt, len, &a) || !parse(old, old_len, &b) ||
        a.proto != 6 || b.proto != 6 || a.v6 != b.v6 ||
        !a.l4 || !b.l4 || a.l4len < 20 || b.l4len < 20 ||
        memcmp(a.l4, b.l4, 4) != 0 ||
        memcmp(a.src, b.src, sizeof(a.src)) != 0 ||
        memcmp(a.dst, b.dst, sizeof(a.dst)) != 0)
        return false;
    *flow = true;
    return plain_ack(pkt, &a) && plain_ack(old, &b) &&
           be32(a.l4 + 4) == be32(b.l4 + 4) &&
           (int32_t)(be32(a.l4 + 8) - be32(b.l4 + 8)) > 0;
}

/* ICMPv6 neighbour discovery, MLD, RS, RA and redirect. */
static bool is_nd(const struct pinfo *pi)
{
    if (!pi->v6 || pi->proto != 58 || !pi->l4 || pi->l4len < 1)
        return false;
    uint8_t t = pi->l4[0];
    return (t >= 130 && t <= 137) || t == 143;
}

static bool is_syn(const struct pinfo *pi)
{
    if (pi->proto != 6 || !pi->l4 || pi->l4len < 20)
        return false;
    size_t hl = (size_t)(pi->l4[12] >> 4) * 4u;
    return (pi->l4[13] & 0x02) && pi->l4len <= hl;
}

/* The class of a flow by its first datagram, after the DSCP. */
static unsigned by_transport(const struct pinfo *pi)
{
    const uint8_t *l4 = pi->l4;
    unsigned proto = pi->proto;

    if (!l4)
        return C_BE;                          /* a later fragment */
    if (proto == 1 || proto == 58)            /* ICMP, ICMPv6 */
        return C_INT;
    if (proto == 17 && pi->l4len >= 8) {      /* UDP */
        uint16_t s = be16(l4), d = be16(l4 + 2);
        if (port_in(s, d, 67, 68) || port_in(s, d, 546, 547) ||
            port_is(s, d, 520) || port_is(s, d, 6696) || port_is(s, d, 698))
            return C_CTL;
        if (port_is(s, d, 4556) || port_is(s, d, 1113))
            return C_BULK;
        /* 5353: unicast DNS-SD, the multicast of mDNS stays off the air */
        if (port_is(s, d, 53) || port_is(s, d, 123) || port_is(s, d, 5353))
            return C_INT;
        return pi->total <= FART_QOS_SMALL_UDP ? C_INT : C_BE;
    }
    if (proto == 6 && pi->l4len >= 20) {      /* TCP */
        uint16_t s = be16(l4), d = be16(l4 + 2);
        if (port_is(s, d, 4556))
            return C_BULK;
        if (port_is(s, d, 22) || port_is(s, d, 23))
            return C_INT;
        return C_BE;
    }
    return C_BE;
}

static bool alive(const struct fart_qos_flow *e, uint64_t now)
{
    return e->used && (now < e->seen_ms ||
                       now - e->seen_ms < FART_QOS_FLOW_IDLE_MS);
}

static bool same(const struct fart_qos_flow *e, const struct pinfo *pi)
{
    return e->kind == pi->kind && e->id == pi->id &&
           e->proto == pi->kproto && e->v6 == pi->v6 &&
           !memcmp(e->src, pi->src, 16) && !memcmp(e->dst, pi->dst, 16);
}

static unsigned set_of(const struct pinfo *pi)
{
    uint32_t h = 2166136261u;
    uint8_t k[6] = { (uint8_t)pi->kind, pi->kproto,
                     (uint8_t)(pi->id >> 24), (uint8_t)(pi->id >> 16),
                     (uint8_t)(pi->id >> 8), (uint8_t)pi->id };

    for (int i = 0; i < 16; i++)
        h = (h ^ pi->src[i]) * 16777619u;
    for (int i = 0; i < 16; i++)
        h = (h ^ pi->dst[i]) * 16777619u;
    for (int i = 0; i < 6; i++)
        h = (h ^ k[i]) * 16777619u;
    return (h ^ h >> 16) % SETS;
}

static struct fart_qos_flow *lookup(struct fart_qos_flows *t,
                                    const struct pinfo *pi, uint64_t now)
{
    struct fart_qos_flow *w = &t->f[set_of(pi) * FART_QOS_FLOW_WAYS];

    for (unsigned i = 0; i < FART_QOS_FLOW_WAYS; i++)
        if (alive(&w[i], now) && same(&w[i], pi))
            return &w[i];
    return NULL;
}

/* A new flow in the set of `pi`, with the class of its first datagram. */
static struct fart_qos_flow *start(struct fart_qos_flows *t,
                                   const struct pinfo *pi, uint64_t now)
{
    struct fart_qos_flow *w = &t->f[set_of(pi) * FART_QOS_FLOW_WAYS];
    struct fart_qos_flow *e = NULL;

    for (unsigned i = 0; i < FART_QOS_FLOW_WAYS && !e; i++)
        if (!alive(&w[i], now))
            e = &w[i];
    if (!e) {
        e = &w[0];
        for (unsigned i = 1; i < FART_QOS_FLOW_WAYS; i++)
            if (w[i].seen_ms < e->seen_ms)
                e = &w[i];
        t->evicted++;
    }
    memset(e, 0, sizeof(*e));
    e->used = true;
    e->v6 = pi->v6;
    memcpy(e->src, pi->src, 16);
    memcpy(e->dst, pi->dst, 16);
    e->kind = pi->kind;
    e->id = pi->id;
    e->proto = pi->kproto;
    e->seen_ms = now;
    e->cls = (uint8_t)(pi->dscp != C_NONE ? pi->dscp : by_transport(pi));
    t->created++;
    return e;
}

/* The flow of a fragment after the first, by the identification that
 * its first fragment left in the flow. */
static struct fart_qos_flow *frag_flow(struct fart_qos_flows *t,
                                       const struct pinfo *pi, uint64_t now)
{
    for (unsigned i = 0; i < FART_QOS_FLOWS; i++) {
        struct fart_qos_flow *e = &t->f[i];

        if (alive(e, now) && e->frag && e->frag_id == pi->frag_id &&
            e->kind == K_PORTS && e->proto == pi->kproto && e->v6 == pi->v6 &&
            !memcmp(e->src, pi->src, 16) && !memcmp(e->dst, pi->dst, 16))
            return e;
    }
    return NULL;
}

static double decay(double bytes, uint64_t then, uint64_t now)
{
    if (now <= then)
        return bytes;
    return bytes * exp(-(double)(now - then) / FART_QOS_DEMOTE_HOLD_MS);
}

static double decayed(const struct fart_qos_flow *e, uint64_t now)
{
    return decay(e->bytes, e->seen_ms, now);
}

/* The interactive class is above its share: the heaviest interactive
 * flow goes to best effort. */
static void demote(struct fart_qos_flows *t, uint64_t now)
{
    struct fart_qos_flow *v = NULL;
    double vb = 0.0;

    if (t->demoted_any && now - t->demote_ms < FART_QOS_DEMOTE_HOLD_MS)
        return;
    for (unsigned i = 0; i < FART_QOS_FLOWS; i++) {
        struct fart_qos_flow *e = &t->f[i];
        double b;

        if (!alive(e, now) || e->cls != C_INT)
            continue;
        b = decayed(e, now);
        if (!v || b > vb) {
            v = e;
            vb = b;
        }
    }
    if (!v)
        return;
    v->cls = C_BE;
    v->demoted = true;
    v->under = false;
    t->demoted++;
    t->demote_ms = now;
    t->demoted_any = true;
}

/* A demoted flow that has become sparse moves back to interactive (see
 * fart/qos.h). `e->n` is still the number of its datagram before. */
static void promote(struct fart_qos_flows *t, struct fart_qos_flow *e,
                    uint64_t now, const struct fart_mac_qos_info *mac)
{
    double share = t->bytes > 0.0
                       ? mac->tx_share * decayed(e, now) / t->bytes : 0.0;

    if (share >= mac->share_max * FART_QOS_PROMOTE_PCT / 100.0) {
        e->under = false;
        return;
    }
    if (!e->under) {
        e->under = true;
        e->under_ms = now;
    }
    if (now - e->under_ms < FART_QOS_PROMOTE_HOLD_MS ||
        e->n >= mac->lower_first)
        return;
    e->cls = C_INT;
    e->demoted = e->under = false;
    t->promoted++;
}

void fart_qos_flows_init(struct fart_qos_flows *t)
{
    memset(t, 0, sizeof(*t));
}

unsigned fart_qos_flows_class(struct fart_qos_flows *t, const uint8_t *pkt,
                              size_t len, uint64_t now_ms,
                              const struct fart_mac_qos_info *mac)
{
    struct pinfo pi;
    struct fart_qos_flow *e;

    if (!parse(pkt, len, &pi))
        return C_BE;
    if (is_nd(&pi))
        return C_CTL;
    if (pi.frag_later) {
        e = pi.kind == K_PORTS ? frag_flow(t, &pi, now_ms)
                               : lookup(t, &pi, now_ms);
        if (!e)
            return pi.dscp != C_NONE ? pi.dscp : C_BE;
    } else {
        e = lookup(t, &pi, now_ms);
        if (!e)
            e = start(t, &pi, now_ms);
    }
    e->bytes = decayed(e, now_ms) + (double)len;
    if (now_ms > e->seen_ms)
        e->seen_ms = now_ms;
    t->bytes = decay(t->bytes, t->bytes_ms, now_ms) + (double)len;
    if (now_ms > t->bytes_ms)
        t->bytes_ms = now_ms;
    if (pi.frag_first) {
        e->frag = true;
        e->frag_id = pi.frag_id;
    }
    if (mac && e->demoted)
        promote(t, e, now_ms, mac);
    if (mac && mac->inter_share > mac->share_max && mac->contended &&
        e->cls == C_INT)
        demote(t, now_ms);
    if (mac)
        e->n = mac->next;
    if (e->cls == C_BE && is_syn(&pi))
        return C_INT;
    return e->cls;
}

unsigned fart_qos_flows_active(const struct fart_qos_flows *t,
                               uint64_t now_ms)
{
    unsigned n = 0;

    for (unsigned i = 0; i < FART_QOS_FLOWS; i++)
        n += alive(&t->f[i], now_ms);
    return n;
}

const char *fart_qos_class_name(unsigned cls)
{
    static const char *n[] = { "control", "interactive", "best-effort",
                               "bulk" };
    return cls < 4 ? n[cls] : "best-effort";
}
