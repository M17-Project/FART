/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * hc-sample: sends FART monitor records with FART-HC payloads (types 0x44
 * and 0x46) to a UDP port, for scripts/test-wireshark.sh. The datagrams
 * are built with tests/net/pkt_util.h and compressed with the code of
 * fartd (src/net/iphc.c), so the capture has the bytes that fartd sends.
 *
 *   cc -Iinclude -Itests/net tools/wireshark/hc-sample.c src/net/iphc.c \
 *      src/net/ip6map.c -o hc-sample
 *   hc-sample [HOST [PORT]]          (default 127.0.0.1 17017)
 *
 * Records, all as station 2 receives them:
 *   HELLO of 1 and 2 (IPv4 10.73.0.1 and .2, CAPS with the FART-HC bit),
 *   ACCEPT with the IPv6 TLV of 18 bytes (pool /48),
 *   IPv4-HC: ping 1 -> 2, UDP to 255.255.255.255, UDP from a routed source,
 *   IPv6-HC: ping link-local, ping with the radio prefix fd00:73::/64,
 *            UDP to ff02::1, TCP with timestamps,
 *   IPv4-HC from station 3, whose HELLO is not in the capture,
 *   IPv6-HC with the CID bit (malformed for FART).
 */
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "fart/iphc.h"
#include "pkt_util.h"

static int sock = -1;
static struct sockaddr_in to;
static uint32_t rec_seq;

static void le16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void le32(uint8_t *p, uint32_t v) { le16(p, (uint16_t)v); le16(p + 2, (uint16_t)(v >> 16)); }
static void le64(uint8_t *p, uint64_t v) { le32(p, (uint32_t)v); le32(p + 4, (uint32_t)(v >> 32)); }

/* One monitor record (include/fart/monitor.h): RX at station 2. */
static void send_mpdu(const uint8_t *mpdu, size_t len)
{
    uint8_t r[64 + 2400];
    float nan = 0.0f / 0.0f;

    memset(r, 0, 64);
    memcpy(r, "FART", 4);
    r[4] = 1;                  /* version */
    r[5] = 64;                 /* header length */
    r[6] = 0;                  /* RX */
    r[7] = 1;                  /* PHY id */
    le16(r + 8, 1);            /* CRC ok */
    le16(r + 10, 2);           /* station */
    le16(r + 12, (uint16_t)len);
    le32(r + 16, rec_seq++);
    le32(r + 20, 62500);
    le64(r + 24, 1000u * rec_seq);
    le64(r + 32, 1000u * rec_seq + 500u);
    for (int i = 0; i < 4; i++)
        memcpy(r + 48 + 4 * i, &nan, 4);
    memcpy(r + 64, mpdu, len);
    sendto(sock, r, 64 + len, 0, (struct sockaddr *)&to, sizeof(to));
    usleep(2000);
}

static size_t mac_hdr(uint8_t *m, unsigned type, uint16_t src, uint16_t dst)
{
    m[0] = (uint8_t)type;      /* version 0 */
    m[1] = 0;
    le16(m + 2, 0x4D17);
    le16(m + 4, dst);
    le16(m + 6, src);
    le16(m + 8, 0);
    return 10;
}

static void hello(uint16_t src, uint32_t ipv4)
{
    uint8_t m[64];
    size_t n = mac_hdr(m, 4, src, 0xFFFF);

    le32(m + n, 0xa0000000u | src);
    n += 4;
    m[n++] = 0x02; m[n++] = 5;               /* IPV4 */
    m[n++] = (uint8_t)(ipv4 >> 24); m[n++] = (uint8_t)(ipv4 >> 16);
    m[n++] = (uint8_t)(ipv4 >> 8); m[n++] = (uint8_t)ipv4; m[n++] = 24;
    m[n++] = 0x03; m[n++] = 6;               /* CAPS with FART-HC */
    le32(m + n, 0x0000008bu); n += 4;
    le16(m + n, 1600); n += 2;
    send_mpdu(m, n);
}

static void accept_frame(void)
{
    static const uint8_t v6[16] = { 0xfd, 0x00, 0x00, 0x73, 0, 0, 0, 1 };
    uint8_t m[64];
    size_t n = mac_hdr(m, 7, 1, 2);

    le32(m + n, 0xa0000001u);
    n += 4;
    m[n++] = 0x05; m[n++] = 18;              /* IPV6, prefix, length, pool */
    memcpy(m + n, v6, 16); n += 16;
    m[n++] = 64; m[n++] = 48;
    m[n++] = 0x0D; m[n++] = 4;               /* LEASE */
    le32(m + n, 600); n += 4;
    send_mpdu(m, n);
}

static void data(uint16_t src, uint16_t dst, uint8_t pt, const uint8_t *p, size_t len)
{
    static uint16_t seq;
    uint8_t m[2400];
    size_t n = mac_hdr(m, 0, src, dst);

    le16(m + n, (uint16_t)(seq++ << 4));
    n += 2;
    m[n++] = pt;
    memcpy(m + n, p, len);
    send_mpdu(m, n + len);
}

/* Compress a datagram as station src does and send it. */
static void hc(uint16_t src, uint32_t src_ip, uint16_t dst, uint32_t dst_ip,
               const struct pk *p)
{
    static const uint8_t pfx[8] = { 0xfd, 0x00, 0x00, 0x73, 0, 0, 0, 0 };
    struct fart_hc_ctx c;
    uint8_t pkt[2048], out[2048], pt;
    size_t len = pk_build(p, pkt), n;

    memset(&c, 0, sizeof(c));
    c.node = src;
    c.ipv4 = src_ip;
    c.ipv4_prefix = 24;
    c.ipv4_elide = true;
    c.has_prefix6 = true;
    memcpy(c.prefix6, pfx, 8);
    n = fart_hc_compress(&c, dst, dst_ip, pkt, len, out, sizeof(out), &pt);
    if (!n) {
        fprintf(stderr, "hc-sample: a datagram did not compress\n");
        exit(1);
    }
    printf("# hc type 0x%02x %zu -> %zu bytes\n", pt, len, n);
    data(src, dst, pt, out, n);
}

static void base(struct pk *p, const char *s, const char *d, uint8_t proto)
{
    memset(p, 0, sizeof(*p));
    pk_ip(p, s, d);
    p->proto = proto;
    p->ttl = 64;
    p->df = 1;
    p->sport = 40000;
    p->dport = 5000;
}

int main(int argc, char **argv)
{
    static const uint8_t cid[] = { 0x7b, 0x80, 0x11 };
    struct pk p;

    to.sin_family = AF_INET;
    to.sin_port = htons(argc > 2 ? (uint16_t)atoi(argv[2]) : 17017);
    inet_pton(AF_INET, argc > 1 ? argv[1] : "127.0.0.1", &to.sin_addr);
    sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0)
        return 1;

    hello(1, 0x0a490001u);
    hello(2, 0x0a490002u);
    accept_frame();
    base(&p, "10.73.0.1", "10.73.0.2", 1);
    p.data = 56;
    hc(1, 0x0a490001u, 2, 0x0a490002u, &p);
    base(&p, "10.73.0.1", "255.255.255.255", 17);
    p.data = 20;
    hc(1, 0x0a490001u, 0xFFFF, 0, &p);
    base(&p, "44.1.2.3", "10.73.0.2", 17);
    p.data = 20;
    hc(1, 0x0a490001u, 2, 0x0a490002u, &p);
    base(&p, "fe80::ff:fe00:1", "fe80::ff:fe00:2", 58);
    p.data = 56;
    p.flow = 0x5a5a5;
    hc(1, 0x0a490001u, 2, 0x0a490002u, &p);
    base(&p, "fd00:73::ff:fe00:1", "fd00:73::ff:fe00:2", 58);
    p.data = 56;
    hc(1, 0x0a490001u, 2, 0x0a490002u, &p);
    base(&p, "fe80::ff:fe00:1", "ff02::1", 17);
    p.data = 20;
    p.ttl = 1;
    hc(1, 0x0a490001u, 0xFFFF, 0, &p);
    base(&p, "fd00:73::ff:fe00:1", "fd00:73::ff:fe00:2", 6);
    p.tcp_ts = 1;
    p.dport = 5201;
    p.data = 100;
    hc(1, 0x0a490001u, 2, 0x0a490002u, &p);
    /* station 3: no HELLO in the capture, its address is left out */
    base(&p, "10.73.0.3", "10.73.0.2", 17);
    p.data = 20;
    hc(3, 0x0a490003u, 2, 0x0a490002u, &p);
    data(1, 2, 0x46, cid, sizeof(cid));
    close(sock);
    return 0;
}
