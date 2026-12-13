/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Tests of the MAC monitor (UDP export): record layout byte by byte,
 * address parsing, datagrams on a local socket, no listener, full
 * socket buffer. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "fart/monitor.h"
#include "test_util.h"

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

static uint64_t le64(const uint8_t *p)
{
    return (uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32;
}

static float lef(const uint8_t *p)
{
    uint32_t v = le32(p);
    float f;
    memcpy(&f, &v, sizeof(f));
    return f;
}

static const uint8_t mpdu[13] = { 0x00, 0x00, 0x17, 0x4D, 0x03, 0x00,
                                  0x02, 0x00, 0x0A, 0x00, 0x11, 0x01, 0x04 };

static struct fart_monitor_meta meta_rx(void)
{
    struct fart_monitor_meta m = {
        .flags = FART_MON_F_CRC_OK | FART_MON_F_START_EST,
        .station = 0x0003,
        .phy_id = 2,
        .sample_rate = 250000,
        .start = 0x0123456789ull,
        .end = 0x0123456789ull + 4321,
        .time_ns = 1700000000123456789ull,
        .rssi_db = -42.5f,
        .snr_db = 21.5f,
        .evm_db = NAN,
        .cfo_hz = -150.0f,
        .auth = 4, /* FART_RX_AUTH_BAD_SIG */
    };
    return m;
}

static void test_encode_layout(void)
{
    uint8_t b[128];
    struct fart_monitor_meta m = meta_rx();
    size_t n = fart_monitor_encode(b, sizeof(b), FART_MON_RX, &m, 7, mpdu,
                                   sizeof(mpdu));

    CHECK_EQ(n, FART_MON_HDR_LEN + sizeof(mpdu));
    CHECK(memcmp(b, "FART", 4) == 0);
    CHECK_EQ(b[4], 1);
    CHECK_EQ(b[5], 64);
    CHECK_EQ(b[6], 0);
    CHECK_EQ(b[7], 2);
    /* CRC_OK | RSSI | SNR | CFO | START_EST; EVM is NaN: not valid */
    CHECK_EQ(b[8] | b[9] << 8, 0x0001 | 0x0002 | 0x0004 | 0x0010 | 0x0020);
    CHECK_EQ(b[10], 0x03);
    CHECK_EQ(b[11], 0x00);
    CHECK_EQ(b[12] | b[13] << 8, 13);
    /* auth: what the signature check said about the frame */
    CHECK_EQ(b[14], 4);
    CHECK_EQ(b[15], 0);
    CHECK_EQ(le32(b + 16), 7);
    CHECK_EQ(le32(b + 20), 250000);
    CHECK(le64(b + 24) == 0x0123456789ull);
    CHECK(le64(b + 32) == 0x0123456789ull + 4321);
    CHECK(le64(b + 40) == 1700000000123456789ull);
    /* exact little-endian byte image of the start index */
    static const uint8_t start_le[8] = { 0x89, 0x67, 0x45, 0x23, 0x01, 0, 0, 0 };
    CHECK(memcmp(b + 24, start_le, 8) == 0);
    CHECK(lef(b + 48) == -42.5f);
    CHECK(lef(b + 52) == 21.5f);
    CHECK(isnan(lef(b + 56)));
    CHECK(lef(b + 60) == -150.0f);
    CHECK(memcmp(b + 64, mpdu, sizeof(mpdu)) == 0);
}

static void test_encode_tx_and_limits(void)
{
    uint8_t b[FART_MON_HDR_LEN + FART_MON_MPDU_MAX + 1];
    static uint8_t big[FART_MON_MPDU_MAX + 1];
    struct fart_monitor_meta m = {
        .flags = FART_MON_F_SIM, .station = 1, .sample_rate = 250000,
        .start = 1000, .end = 2000, .time_ns = 4000000,
        .rssi_db = NAN, .snr_db = NAN, .evm_db = NAN, .cfo_hz = NAN,
        .auth = 1,
    };
    size_t n = fart_monitor_encode(b, sizeof(b), FART_MON_TX, &m, 0, mpdu,
                                   sizeof(mpdu));

    CHECK_EQ(n, 77);
    CHECK_EQ(b[6], 1);
    /* a TX record has no auth state, whatever the meta holds */
    CHECK_EQ(b[14], 0);
    CHECK_EQ(b[15], 0);
    /* TX: CRC_OK is always set; no measurement is valid */
    CHECK_EQ(b[8] | b[9] << 8, FART_MON_F_CRC_OK | FART_MON_F_SIM);
    CHECK(isnan(lef(b + 48)) && isnan(lef(b + 52)));
    /* buffer too small, MPDU too long */
    CHECK_EQ(fart_monitor_encode(b, 76, FART_MON_TX, &m, 0, mpdu,
                                 sizeof(mpdu)), 0);
    CHECK_EQ(fart_monitor_encode(b, sizeof(b), FART_MON_TX, &m, 0, big,
                                 sizeof(big)), 0);
    /* time_ns 0: wall clock now */
    m.time_ns = 0;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    fart_monitor_encode(b, sizeof(b), FART_MON_TX, &m, 0, mpdu, 1);
    uint64_t t = le64(b + 40), now = (uint64_t)ts.tv_sec * 1000000000ull;
    CHECK(t >= now && t < now + 5000000000ull);
}

static void test_parse_addr(void)
{
    char h[64];
    uint16_t p;

    CHECK_EQ(fart_monitor_parse_addr("192.0.2.1:5000", h, sizeof(h), &p), 0);
    CHECK(strcmp(h, "192.0.2.1") == 0 && p == 5000);
    CHECK_EQ(fart_monitor_parse_addr("localhost", h, sizeof(h), &p), 0);
    CHECK(strcmp(h, "localhost") == 0 && p == FART_MON_DEFAULT_PORT);
    CHECK_EQ(fart_monitor_parse_addr(":6000", h, sizeof(h), &p), 0);
    CHECK(strcmp(h, "127.0.0.1") == 0 && p == 6000);
    CHECK_EQ(fart_monitor_parse_addr("[::1]:7000", h, sizeof(h), &p), 0);
    CHECK(strcmp(h, "::1") == 0 && p == 7000);
    CHECK_EQ(fart_monitor_parse_addr("[::1]", h, sizeof(h), &p), 0);
    CHECK(p == FART_MON_DEFAULT_PORT);
    CHECK_EQ(fart_monitor_parse_addr("::1", h, sizeof(h), &p), -1);
    CHECK_EQ(fart_monitor_parse_addr("host:0", h, sizeof(h), &p), -1);
    CHECK_EQ(fart_monitor_parse_addr("host:70000", h, sizeof(h), &p), -1);
    CHECK_EQ(fart_monitor_parse_addr("host:12x", h, sizeof(h), &p), -1);
    CHECK_EQ(fart_monitor_parse_addr("host:", h, sizeof(h), &p), -1);
    CHECK_EQ(fart_monitor_parse_addr("averyveryverylonghostname:1", h, 8, &p),
             -1);
}

/* A UDP receiver on 127.0.0.1, port chosen by the kernel. */
static int udp_listener(uint16_t *port, int rcvbuf)
{
    struct sockaddr_in a = { .sin_family = AF_INET };
    socklen_t al = sizeof(a);
    int fd = socket(AF_INET, SOCK_DGRAM, 0);

    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (rcvbuf)
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0)
        return -1;
    getsockname(fd, (struct sockaddr *)&a, &al);
    *port = ntohs(a.sin_port);
    return fd;
}

static void test_udp_datagram(void)
{
    uint16_t port;
    int rx = udp_listener(&port, 0);
    CHECK(rx >= 0);
    fart_monitor_t *mon = fart_monitor_open_udp("127.0.0.1", port);
    CHECK(mon != NULL);
    if (!mon || rx < 0)
        return;

    struct fart_monitor_meta m = meta_rx();
    uint8_t want[128], got[256];
    CHECK_EQ(fart_monitor_frame(mon, FART_MON_RX, &m, mpdu, sizeof(mpdu)), 0);
    m.flags = 0; /* a bad-CRC record */
    CHECK_EQ(fart_monitor_frame(mon, FART_MON_RX, &m, mpdu, sizeof(mpdu)), 0);

    /* one datagram per record, exactly the encoded bytes */
    m = meta_rx();
    size_t n = fart_monitor_encode(want, sizeof(want), FART_MON_RX, &m, 0,
                                   mpdu, sizeof(mpdu));
    struct pollfd pf = { .fd = rx, .events = POLLIN };
    CHECK(poll(&pf, 1, 1000) == 1);
    ssize_t r = recv(rx, got, sizeof(got), 0);
    CHECK_EQ(r, (ssize_t)n);
    CHECK(memcmp(got, want, n) == 0);
    r = recv(rx, got, sizeof(got), 0);
    CHECK_EQ(r, (ssize_t)n);
    CHECK_EQ(le32(got + 16), 1);           /* record_seq counts */
    CHECK_EQ((got[8] | got[9] << 8) & FART_MON_F_CRC_OK, 0);

    struct fart_monitor_stats st;
    fart_monitor_get_stats(mon, &st);
    CHECK_EQ(st.sent, 2);
    CHECK_EQ(st.dropped, 0);
    fart_monitor_close(mon);
    close(rx);
}

/* Nobody listens: sends succeed, nothing blocks, no signal. */
static void test_no_listener(void)
{
    uint16_t port;
    int rx = udp_listener(&port, 0);
    close(rx); /* the port is now closed: ICMP port unreachable */
    fart_monitor_t *mon = fart_monitor_open_udp("127.0.0.1", port);
    CHECK(mon != NULL);
    if (!mon)
        return;
    struct fart_monitor_meta m = meta_rx();
    int fails = 0;
    for (int i = 0; i < 100; i++)
        fails += fart_monitor_frame(mon, FART_MON_TX, &m, mpdu,
                                    sizeof(mpdu)) != 0;
    CHECK_EQ(fails, 0);
    fart_monitor_close(mon);
    fart_monitor_close(NULL);
}

/* The receiver does not read: the sender never blocks, it drops and
 * counts. */
static void test_full_buffer_never_blocks(void)
{
    uint16_t port;
    int rx = udp_listener(&port, 4096);
    fart_monitor_t *mon = fart_monitor_open_udp("127.0.0.1", port);
    CHECK(mon != NULL && rx >= 0);
    if (!mon)
        return;
    static uint8_t big[1500];
    struct fart_monitor_meta m = meta_rx();
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < 20000; i++)
        fart_monitor_frame(mon, FART_MON_TX, &m, big, sizeof(big));
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double s = (double)(t1.tv_sec - t0.tv_sec) + 1e-9 * (t1.tv_nsec - t0.tv_nsec);
    struct fart_monitor_stats st;
    fart_monitor_get_stats(mon, &st);
    CHECK_EQ(st.sent + st.dropped, 20000);
    CHECK(s < 5.0);
    /* Loopback delivers into the socket buffer synchronously, so most of
     * the records are dropped at the receiver (not visible here) or at
     * the sender (st.dropped). Either way the sender went on. */
    fart_monitor_close(mon);
    close(rx);
}

static void test_open_errors(void)
{
    CHECK(fart_monitor_open_udp(NULL, 1) == NULL);
    CHECK(fart_monitor_open_udp("127.0.0.1", 0) == NULL);
    CHECK(fart_monitor_open_udp("no.such.host.invalid", 1000) == NULL);
    CHECK(fart_monitor_frame(NULL, FART_MON_TX, NULL, mpdu, 1) == -1);
}

int main(void)
{
    RUN(test_encode_layout);
    RUN(test_encode_tx_and_limits);
    RUN(test_parse_addr);
    RUN(test_udp_datagram);
    RUN(test_no_listener);
    RUN(test_full_buffer_never_blocks);
    RUN(test_open_errors);
    TEST_END();
}
