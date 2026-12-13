/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * FART-HC (fart/iphc.h): round trip of generated datagrams, the size of
 * the compressed headers, the fallback to the plain form, the checks of
 * the receiver and malformed input.
 *
 * Prints one line per case: "size <case> <plain> <compressed>", the
 * size table of header compression.
 */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "fart/iphc.h"
#include "fart/net.h"
#include "pkt_util.h"

#define A_NODE 0x0001
#define B_NODE 0x0002
#define A_IP   0x0a490001u
#define B_IP   0x0a490002u

static struct fart_hc_ctx ctx_a, ctx_b;
static uint16_t id_b;

static void setup(void)
{
    static const uint8_t pfx[8] = { 0xfd, 0x00, 0x00, 0x73, 0, 0, 0, 0 };

    memset(&ctx_a, 0, sizeof(ctx_a));
    ctx_a.node = A_NODE;
    ctx_a.ipv4 = A_IP;
    ctx_a.ipv4_prefix = 24;
    ctx_a.ipv4_elide = true;
    ctx_a.has_prefix6 = true;
    memcpy(ctx_a.prefix6, pfx, 8);
    ctx_b = ctx_a;
    ctx_b.node = B_NODE;
    ctx_b.ipv4 = B_IP;
}

static void base(struct pk *p, const char *src, const char *dst, uint8_t proto)
{
    memset(p, 0, sizeof(*p));
    pk_ip(p, src, dst);
    p->proto = proto;
    p->ttl = 64;
    p->df = 1;
    p->id = 0x4242;
}

/* Same datagram, except the IPv4 identification and header checksum
 * when the identification was left out. */
static int same(const uint8_t *a, const uint8_t *b, size_t len, int id_left)
{
    if (!id_left)
        return memcmp(a, b, len) == 0;
    return memcmp(a, b, 4) == 0 && memcmp(a + 6, b + 6, 4) == 0 &&
           memcmp(a + 12, b + 12, len - 12) == 0;
}

/* A -> B (dst_node) and back to plain. Returns the compressed length,
 * 0 when the datagram went plain. */
static size_t trip(const char *name, const struct pk *p, fart_addr_t dst_node)
{
    uint8_t pkt[1600], hc[1600], back[1700], pt = 0;
    size_t len = pk_build(p, pkt), n;
    long m;

    assert(fart_ip_l4_check(pkt, len) != 0);
    n = fart_hc_compress(&ctx_a, dst_node, dst_node == B_NODE ? B_IP : 0, pkt,
                         len, hc, sizeof(hc), &pt);
    printf("size %-44s %4zu %4zu\n", name, len, n ? n : len);
    if (!n)
        return 0;
    assert(n < len);
    assert(pt == (p->v6 ? FART_PT_IPV6_HC : FART_PT_IPV4_HC));
    m = fart_hc_decompress(&ctx_b, pt, A_NODE, A_IP, &id_b, hc, n, back,
                           sizeof(back));
    assert(m == (long)len);
    assert(same(pkt, back, len, !p->v6 && p->df));
    if (!p->v6) /* the rebuilt header checksum */
        assert(pk_fold(pk_sum(0, back, 20)) == 0);
    assert(fart_ip_l4_check(back, len) != 0);
    /* every shorter input is an error, never a crash */
    for (size_t k = 0; k < n; k++) {
        long e = fart_hc_decompress(&ctx_b, pt, A_NODE, A_IP, &id_b, hc, k,
                                    back, sizeof(back));
        assert(e < 0 || (size_t)e < len);
    }
    /* the output buffer must be large enough */
    assert(fart_hc_decompress(&ctx_b, pt, A_NODE, A_IP, &id_b, hc, n, back,
                              len - 1) == FART_HC_E_SPACE);
    return n;
}

static void sizes_v4(void)
{
    struct pk p;

    base(&p, "10.73.0.1", "10.73.0.2", 17);
    p.sport = 40000; p.dport = 5000; p.data = 20;
    assert(trip("v4 udp 20 B, both addresses out", &p, B_NODE) == 9 + 20);
    p.sport = 0xf0b1; p.dport = 0xf0b2;
    assert(trip("v4 udp, ports 0xf0bx", &p, B_NODE) == 6 + 20);
    p.sport = 40000; p.dport = 0xf012;
    assert(trip("v4 udp, port 0xf0xx", &p, B_NODE) == 8 + 20);
    p.sport = 0xf012; p.dport = 40000;
    assert(trip("v4 udp, source port 0xf0xx", &p, B_NODE) == 8 + 20);

    base(&p, "10.73.0.1", "10.73.0.2", 1);
    p.data = 56;
    assert(trip("v4 ping 56 B", &p, B_NODE) == 11 + 56);
    p.df = 0;
    assert(trip("v4 ping 56 B, DF clear (ID inline)", &p, B_NODE) == 13 + 56);
    p.df = 1; p.tos = 0xb8; p.ttl = 17;
    assert(trip("v4 ping, TOS and TTL inline", &p, B_NODE) == 13 + 56);

    base(&p, "10.73.0.1", "10.73.0.2", 6);
    p.sport = 40000; p.dport = 5201; p.tcp_ts = 1;
    assert(trip("v4 tcp ack with timestamps", &p, B_NODE) == 35);
    p.data = 1448;
    assert(trip("v4 tcp segment 1500 B", &p, B_NODE) == 1500 - 17);

    /* routed: the source is not the address of A */
    base(&p, "44.1.2.3", "10.73.0.2", 17);
    p.sport = 40000; p.dport = 5000; p.data = 20;
    assert(trip("v4 udp, source foreign (routed)", &p, B_NODE) == 13 + 20);
    base(&p, "10.73.0.1", "44.1.2.3", 17);
    p.sport = 40000; p.dport = 5000; p.data = 20;
    assert(trip("v4 udp, destination foreign", &p, B_NODE) == 13 + 20);
    /* the next hop is B, the destination another station of the subnet */
    base(&p, "10.73.0.1", "10.73.0.7", 17);
    p.sport = 40000; p.dport = 5000; p.data = 20;
    assert(trip("v4 udp, destination last octet", &p, B_NODE) == 10 + 20);
    base(&p, "10.73.0.9", "10.73.0.2", 17);
    p.sport = 40000; p.dport = 5000; p.data = 20;
    assert(trip("v4 udp, source last octet", &p, B_NODE) == 10 + 20);

    /* broadcast */
    base(&p, "10.73.0.1", "255.255.255.255", 17);
    p.sport = 68; p.dport = 67; p.data = 20;
    assert(trip("v4 udp limited broadcast", &p, FART_ADDR_BROADCAST) == 9 + 20);
    base(&p, "10.73.0.1", "10.73.0.255", 17);
    p.sport = 40000; p.dport = 5000; p.data = 20;
    assert(trip("v4 udp subnet broadcast", &p, FART_ADDR_BROADCAST) == 10 + 20);

    /* another protocol: the protocol byte is inline */
    base(&p, "10.73.0.1", "10.73.0.2", 47);
    p.data = 30;
    assert(trip("v4 gre", &p, B_NODE) == 3 + 30);

    /* plain: fragments, which the format cannot carry */
    base(&p, "10.73.0.1", "10.73.0.2", 17);
    p.sport = 40000; p.dport = 5000; p.data = 100; p.df = 0;
    p.frag = 0x2000; /* MF */
    assert(trip("v4 first fragment (plain)", &p, B_NODE) == 0);
    p.frag = 0x0010; /* offset */
    assert(trip("v4 last fragment (plain)", &p, B_NODE) == 0);
}

static void sizes_v6(void)
{
    struct pk p;

    base(&p, "fe80::ff:fe00:1", "fe80::ff:fe00:2", 17);
    p.sport = 40000; p.dport = 5000; p.data = 20; p.flow = 0x5a5a5;
    assert(trip("v6 udp link-local, flow label", &p, B_NODE) == 12 + 20);
    p.flow = 0;
    assert(trip("v6 udp link-local", &p, B_NODE) == 9 + 20);
    p.tos = 0xb8;
    assert(trip("v6 udp link-local, DSCP", &p, B_NODE) == 10 + 20);
    p.flow = 0x12345;
    assert(trip("v6 udp link-local, DSCP and flow label", &p, B_NODE) == 13 + 20);
    p.tos = 0x01; /* ECN only */
    assert(trip("v6 udp link-local, ECN and flow label", &p, B_NODE) == 12 + 20);

    base(&p, "fd00:73::ff:fe00:1", "fd00:73::ff:fe00:2", 58);
    p.data = 56; p.flow = 0xabcde;
    assert(trip("v6 ping 56 B, context prefix", &p, B_NODE) == 14 + 56);

    base(&p, "fd00:73::ff:fe00:1", "fd00:73::ff:fe00:2", 6);
    p.sport = 40000; p.dport = 5201; p.tcp_ts = 1; p.flow = 0x11111;
    assert(trip("v6 tcp ack with timestamps", &p, B_NODE) == 38);

    base(&p, "2001:db8::1", "fe80::ff:fe00:2", 17);
    p.sport = 40000; p.dport = 5000; p.data = 20; p.flow = 0x22222;
    assert(trip("v6 udp, source foreign (routed)", &p, B_NODE) == 28 + 20);
    base(&p, "fd00:73::5:6", "fd00:73::ff:fe00:2", 17);
    p.sport = 40000; p.dport = 5000; p.data = 20; p.flow = 0x22222;
    assert(trip("v6 udp, source in the prefix, 8 B IID", &p, B_NODE) == 20 + 20);
    base(&p, "fd00:73::ff:fe00:9", "fd00:73::ff:fe00:2", 17);
    p.sport = 40000; p.dport = 5000; p.data = 20;
    assert(trip("v6 udp, source another node (16 bit)", &p, B_NODE) == 11 + 20);

    /* multicast and the unspecified source */
    base(&p, "fe80::ff:fe00:1", "ff02::1", 58);
    p.data = 56; p.ttl = 1;
    assert(trip("v6 ping all nodes", &p, FART_ADDR_BROADCAST) == 12 + 56);
    base(&p, "fe80::ff:fe00:1", "ff02::1", 17);
    p.sport = 40000; p.dport = 5000; p.data = 20; p.flow = 0x33333;
    assert(trip("v6 udp ff02::1, flow label", &p, FART_ADDR_BROADCAST) == 13 + 20);
    base(&p, "fe80::ff:fe00:1", "ff05::1:3", 17);
    p.sport = 5355; p.dport = 5355; p.data = 20; p.ttl = 255;
    assert(trip("v6 udp ff05::1:3", &p, FART_ADDR_BROADCAST) == 13 + 20);
    base(&p, "fe80::ff:fe00:1", "ff0e::12:3456:789a", 17);
    p.sport = 5355; p.dport = 5355; p.data = 20;
    assert(trip("v6 udp ff0e::12:3456:789a", &p, FART_ADDR_BROADCAST) == 15 + 20);
    base(&p, "fe80::ff:fe00:1", "ff12:3456::1", 17);
    p.sport = 5355; p.dport = 5355; p.data = 20;
    assert(trip("v6 udp multicast 128 bit", &p, FART_ADDR_BROADCAST) == 25 + 20);
    base(&p, "::", "ff02::1:ff00:2", 58);
    p.data = 16; p.ttl = 255;
    assert(trip("v6 unspecified source", &p, FART_ADDR_BROADCAST) == 17 + 16);

    /* an extension header: the next header byte is inline */
    base(&p, "fe80::ff:fe00:1", "fe80::ff:fe00:2", 44);
    p.data = 60;
    assert(trip("v6 fragment header", &p, B_NODE) == 3 + 60);
}

/* The contexts of the unique local prefixes of the two callsigns. */
static void ula_contexts(void)
{
    static const uint8_t ua[6] = { 0xfd, 0xb4, 0xf1, 0x25, 0xbd, 0x57 };
    static const uint8_t ub[6] = { 0xfd, 0xb3, 0xed, 0x0e, 0xca, 0x40 };
    struct fart_hc_ctx keep_a = ctx_a, keep_b = ctx_b;
    uint8_t pkt[200], hc[200], back[260], pt;
    struct pk p;
    size_t len, n;

    /* without the contexts: both addresses inline */
    base(&p, "fdb4:f125:bd57::1", "fdb3:ed0e:ca40::1", 58);
    p.data = 56; p.flow = 0xabcde;
    assert(trip("v6 ping 56 B, callsign addresses, no context", &p, B_NODE)
           == 46 + 56);

    ctx_a.has_ula = ctx_a.has_peer_ula = true;
    memcpy(ctx_a.ula, ua, 6);
    memcpy(ctx_a.peer_ula, ub, 6);
    ctx_b.has_ula = ctx_b.has_peer_ula = true;
    memcpy(ctx_b.ula, ub, 6);
    memcpy(ctx_b.peer_ula, ua, 6);
    /* station to station: one byte more than link-local */
    assert(trip("v6 ping 56 B, callsign addresses", &p, B_NODE) == 15 + 56);
    base(&p, "fdb4:f125:bd57::1", "fdb3:ed0e:ca40::1", 17);
    p.sport = 40000; p.dport = 5000; p.data = 20;
    assert(trip("v6 udp, callsign addresses", &p, B_NODE) == 10 + 20);
    /* laptop to laptop: the two interface identifiers stay */
    base(&p, "fdb4:f125:bd57:1:aa:bb:cc:dd", "fdb3:ed0e:ca40:1:1:2:3:4", 58);
    p.data = 56; p.flow = 0xabcde;
    assert(trip("v6 ping 56 B, laptop to laptop", &p, B_NODE) == 31 + 56);
    base(&p, "fdb4:f125:bd57:1:aa:bb:cc:dd", "fdb3:ed0e:ca40:1:1:2:3:4", 17);
    p.sport = 40000; p.dport = 5000; p.data = 20; p.flow = 0x22222;
    assert(trip("v6 udp, laptop to laptop, flow label", &p, B_NODE) == 29 + 20);
    /* laptop to the other station, and a routed source */
    base(&p, "fdb4:f125:bd57:1:aa:bb:cc:dd", "fdb3:ed0e:ca40::1", 17);
    p.sport = 40000; p.dport = 5000; p.data = 20;
    assert(trip("v6 udp, laptop to station", &p, B_NODE) == 18 + 20);
    base(&p, "2001:db8::1", "fdb3:ed0e:ca40:1:1:2:3:4", 17);
    p.sport = 40000; p.dport = 5000; p.data = 20;
    assert(trip("v6 udp, foreign source to laptop", &p, B_NODE) == 34 + 20);
    /* other subnets of the prefix and the prefix of a third callsign
     * have no context */
    base(&p, "fdb4:f125:bd57:2::1", "fdb3:ed0e:ca40::2", 17);
    p.sport = 40000; p.dport = 5000; p.data = 20;
    assert(trip("v6 udp, other subnets of the prefixes", &p, B_NODE) == 41 + 20);
    /* a mixed case: context 0 for the source, context 1 for the
     * destination */
    base(&p, "fd00:73::ff:fe00:1", "fdb3:ed0e:ca40::1", 17);
    p.sport = 40000; p.dport = 5000; p.data = 20;
    assert(trip("v6 udp, radio prefix to callsign address", &p, B_NODE)
           == 10 + 20);

    /* never on a broadcast, and not for a destination that is the
     * prefix of the sender */
    base(&p, "fdb4:f125:bd57::1", "ff02::1", 17);
    p.sport = 40000; p.dport = 5000; p.data = 20;
    assert(trip("v6 udp ff02::1 from a callsign address", &p,
                FART_ADDR_BROADCAST) == 26 + 20);

    /* the receiver does not know the callsign of the sender (no HELLO
     * yet), or has another one for it: no datagram, or a bad checksum */
    base(&p, "fdb4:f125:bd57::1", "fdb3:ed0e:ca40::1", 17);
    p.sport = 1; p.dport = 2; p.data = 10;
    len = pk_build(&p, pkt);
    n = fart_hc_compress(&ctx_a, B_NODE, B_IP, pkt, len, hc, sizeof(hc), &pt);
    assert(n && (hc[1] & 0x80) && hc[2] == 0x11);
    ctx_b.has_peer_ula = false;
    assert(fart_hc_decompress(&ctx_b, pt, A_NODE, A_IP, &id_b, hc, n, back,
                              sizeof(back)) == FART_HC_E_NOADDR);
    ctx_b.has_peer_ula = true;
    ctx_b.peer_ula[5] ^= 1;
    assert(fart_hc_decompress(&ctx_b, pt, A_NODE, A_IP, &id_b, hc, n, back,
                              sizeof(back)) == (long)len);
    assert(fart_ip_l4_check(back, len) == 0);
    ctx_b.peer_ula[5] ^= 1;
    ctx_b.has_ula = false;
    assert(fart_hc_decompress(&ctx_b, pt, A_NODE, A_IP, &id_b, hc, n, back,
                              sizeof(back)) == FART_HC_E_NOADDR);
    /* the sender uses no context towards a station that does not take
     * them */
    ctx_a.has_peer_ula = false;
    n = fart_hc_compress(&ctx_a, B_NODE, B_IP, pkt, len, hc, sizeof(hc), &pt);
    assert(n && !(hc[1] & 0x80));
    ctx_a = keep_a;
    ctx_b = keep_b;
}

/* What the receiver does with an address it can not rebuild, or with a
 * context that differs from the one of the sender. */
static void receiver_checks(void)
{
    uint8_t pkt[200], hc[200], back[260], pt;
    struct fart_hc_ctx other;
    struct pk p;
    size_t len, n;
    long m;

    /* IPv4: the source is not known at the receiver */
    base(&p, "10.73.0.1", "10.73.0.2", 17);
    p.sport = 1; p.dport = 2; p.data = 10;
    len = pk_build(&p, pkt);
    n = fart_hc_compress(&ctx_a, B_NODE, B_IP, pkt, len, hc, sizeof(hc), &pt);
    assert(n);
    assert(fart_hc_decompress(&ctx_b, pt, A_NODE, 0, &id_b, hc, n, back,
                              sizeof(back)) == FART_HC_E_NOADDR);
    /* a stale map: the receiver rebuilds another source; the UDP
     * checksum finds it */
    m = fart_hc_decompress(&ctx_b, pt, A_NODE, 0x0a490009u, &id_b, hc, n,
                           back, sizeof(back));
    assert(m == (long)len && fart_ip_l4_check(back, len) == 0);
    /* the receiver has no IPv4 address */
    other = ctx_b;
    other.ipv4 = 0;
    assert(fart_hc_decompress(&other, pt, A_NODE, A_IP, &id_b, hc, n, back,
                              sizeof(back)) == FART_HC_E_NOADDR);
    /* the own address is not left out while ipv4_elide is off */
    other = ctx_a;
    other.ipv4_elide = false;
    assert(fart_hc_compress(&other, B_NODE, B_IP, pkt, len, hc, sizeof(hc),
                            &pt) == n + 1);

    /* IPv6: another radio prefix at the receiver */
    base(&p, "fd00:73::ff:fe00:1", "fd00:73::ff:fe00:2", 17);
    p.sport = 1; p.dport = 2; p.data = 10;
    len = pk_build(&p, pkt);
    n = fart_hc_compress(&ctx_a, B_NODE, B_IP, pkt, len, hc, sizeof(hc), &pt);
    assert(n);
    other = ctx_b;
    other.prefix6[1] = 0x99;
    m = fart_hc_decompress(&other, pt, A_NODE, A_IP, &id_b, hc, n, back,
                           sizeof(back));
    assert(m == (long)len && fart_ip_l4_check(back, len) == 0);
    other.has_prefix6 = false;
    assert(fart_hc_decompress(&other, pt, A_NODE, A_IP, &id_b, hc, n, back,
                              sizeof(back)) == FART_HC_E_NOADDR);
    /* without a context at the sender the prefix goes inline */
    other = ctx_a;
    other.has_prefix6 = false;
    assert(fart_hc_compress(&other, B_NODE, B_IP, pkt, len, hc, sizeof(hc),
                            &pt) == n + 32);
    /* a datagram that is not IP, a wrong length */
    pkt[0] = 0x20;
    assert(fart_hc_compress(&ctx_a, B_NODE, B_IP, pkt, len, hc, sizeof(hc),
                            &pt) == 0);
    pkt[0] = 0x60;
    assert(fart_hc_compress(&ctx_a, B_NODE, B_IP, pkt, len - 1, hc,
                            sizeof(hc), &pt) == 0);
}

/* Reserved and unsupported encodings. */
static void malformed(void)
{
    uint8_t out[300];
    uint16_t id = 0;
    struct {
        uint8_t pt;
        uint8_t b[12];
        size_t n;
        long want;
    } t[] = {
        { FART_PT_IPV4_HC, { 0x24, 0x01 }, 2, FART_HC_E_MALFORMED }, /* spare */
        { FART_PT_IPV4_HC, { 0x26, 0x00 }, 2, FART_HC_E_MALFORMED }, /* SRC 10 */
        { FART_PT_IPV4_HC, { 0x04, 0x00 }, 2, FART_HC_E_MALFORMED }, /* no ID, no DF */
        { FART_PT_IPV4_HC, { 0x34 }, 1, FART_HC_E_MALFORMED },
        { FART_PT_IPV4_HC, { 0x34, 0xc0, 0x01, 0x02, 0x03, 0x04, 0xe0 }, 7,
          FART_HC_E_UNSUPPORTED },                                  /* NHC ext */
        { FART_PT_IPV4_HC, { 0x34, 0xc0, 0x01, 0x02, 0x03, 0x04, 0xf4 }, 7,
          FART_HC_E_UNSUPPORTED },                                  /* no csum */
        { FART_PT_IPV6_HC, { 0x40, 0x00 }, 2, FART_HC_E_MALFORMED }, /* dispatch */
        { FART_PT_IPV6_HC, { 0x7b, 0x80 }, 2, FART_HC_E_MALFORMED }, /* no CID byte */
        { FART_PT_IPV6_HC, { 0x7f, 0xf3, 0x30 }, 3,
          FART_HC_E_UNSUPPORTED },                           /* context 3 */
        { FART_PT_IPV6_HC, { 0x7f, 0xb3, 0x10 }, 3,
          FART_HC_E_UNSUPPORTED },                    /* context, SAC = 0 */
        { FART_PT_IPV6_HC, { 0x7f, 0xd3, 0x10 }, 3,
          FART_HC_E_UNSUPPORTED },       /* context 1 with 64 bits inline */
        { FART_PT_IPV6_HC, { 0x7f, 0xf3, 0x20 }, 3,
          FART_HC_E_UNSUPPORTED },            /* context 2 with no inline */
        { FART_PT_IPV6_HC, { 0x7f, 0xf3, 0x10 }, 3,
          FART_HC_E_NOADDR },            /* the callsign is not known yet */
        { FART_PT_IPV6_HC, { 0x7b, 0x0c }, 2, FART_HC_E_UNSUPPORTED }, /* M DAC 00 */
        { FART_PT_IPV6_HC, { 0x7b, 0x0d }, 2, FART_HC_E_MALFORMED },   /* M DAC 01 */
        { FART_PT_IPV6_HC, { 0x7b, 0x04 }, 2, FART_HC_E_MALFORMED },   /* DAC 00 */
        { FART_PT_IPV6_HC, { 0x7b, 0x00 }, 2, FART_HC_E_MALFORMED },   /* short */
        { FART_PT_IPV6_HC, { 0x7f, 0x33 }, 2, FART_HC_E_MALFORMED },   /* no NHC */
        { FART_PT_IPV6_HC, { 0x7b, 0x77 }, 3, 40 },  /* context, no payload */
        { FART_PT_TEST, { 0 }, 1, FART_HC_E_UNSUPPORTED },
    };

    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        long m = fart_hc_decompress(&ctx_b, t[i].pt, A_NODE, A_IP, &id,
                                    t[i].b, t[i].n, out, sizeof(out));
        if (m != t[i].want)
            printf("malformed case %zu: %ld, expected %ld\n", i, m, t[i].want);
        assert(m == t[i].want);
    }
}

/* The left-out IPv4 identification: a counter per neighbour. */
static void id_counter(void)
{
    uint8_t pkt[100], hc[100], back[200], pt;
    uint16_t id = 7;
    struct pk p;
    size_t len, n;

    base(&p, "10.73.0.1", "10.73.0.2", 17);
    p.sport = 1; p.dport = 2; p.data = 4;
    len = pk_build(&p, pkt);
    n = fart_hc_compress(&ctx_a, B_NODE, B_IP, pkt, len, hc, sizeof(hc), &pt);
    for (int k = 0; k < 3; k++) {
        assert(fart_hc_decompress(&ctx_b, pt, A_NODE, A_IP, &id, hc, n, back,
                                  sizeof(back)) == (long)len);
        assert(back[4] == 0 && back[5] == 7 + k);
    }
    assert(id == 10);
}

int main(void)
{
    setup();
    sizes_v4();
    sizes_v6();
    ula_contexts();
    receiver_checks();
    malformed();
    id_counter();
    puts("iphc: ok");
    return 0;
}
