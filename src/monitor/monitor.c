/* SPDX-License-Identifier: GPL-3.0-or-later */
/* MAC monitor: UDP export of MPDUs. See fart/monitor.h for the format. */
#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "fart/monitor.h"

struct fart_monitor {
    int fd;
    struct sockaddr_storage addr;
    socklen_t addr_len;
    uint32_t seq;
    struct fart_monitor_stats st;
    uint8_t buf[FART_MON_HDR_LEN + FART_MON_MPDU_MAX];
};

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static void put64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static void putf(uint8_t *p, float f)
{
    uint32_t v;
    memcpy(&v, &f, sizeof(v));
    put32(p, v);
}

static uint64_t wall_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

size_t fart_monitor_encode(uint8_t *buf, size_t cap, enum fart_monitor_dir dir,
                           const struct fart_monitor_meta *m,
                           uint32_t record_seq, const uint8_t *mpdu,
                           size_t len)
{
    size_t total = FART_MON_HDR_LEN + len;
    uint16_t flags = m->flags & (FART_MON_F_CRC_OK | FART_MON_F_START_EST |
                                 FART_MON_F_SIM);

    if (len > FART_MON_MPDU_MAX || cap < total)
        return 0;
    if (dir == FART_MON_TX)
        flags |= FART_MON_F_CRC_OK;
    /* A VALID bit follows the value: NaN is never marked valid. */
    if (!isnan(m->rssi_db))
        flags |= FART_MON_F_RSSI_VALID;
    if (!isnan(m->snr_db))
        flags |= FART_MON_F_SNR_VALID;
    if (!isnan(m->evm_db))
        flags |= FART_MON_F_EVM_VALID;
    if (!isnan(m->cfo_hz))
        flags |= FART_MON_F_CFO_VALID;

    memcpy(buf, FART_MON_MAGIC, 4);
    buf[4] = FART_MON_VERSION;
    buf[5] = FART_MON_HDR_LEN;
    buf[6] = dir == FART_MON_TX ? 1 : 0;
    buf[7] = m->phy_id;
    put16(buf + 8, flags);
    put16(buf + 10, m->station);
    put16(buf + 12, (uint16_t)len);
    buf[14] = dir == FART_MON_RX ? m->auth : 0;
    buf[15] = 0;
    put32(buf + 16, record_seq);
    put32(buf + 20, m->sample_rate);
    put64(buf + 24, m->start);
    put64(buf + 32, m->end);
    put64(buf + 40, m->time_ns ? m->time_ns : wall_ns());
    putf(buf + 48, m->rssi_db);
    putf(buf + 52, m->snr_db);
    putf(buf + 56, m->evm_db);
    putf(buf + 60, m->cfo_hz);
    if (len)
        memcpy(buf + FART_MON_HDR_LEN, mpdu, len);
    return total;
}

int fart_monitor_parse_addr(const char *s, char *host, size_t host_cap,
                            uint16_t *port)
{
    const char *colon, *h = s;
    size_t hl;

    if (s == NULL || host_cap < 2)
        return -1;
    *port = FART_MON_DEFAULT_PORT;
    if (s[0] == '[') {
        const char *end = strchr(s, ']');
        if (end == NULL)
            return -1;
        h = s + 1;
        hl = (size_t)(end - h);
        colon = end[1] == ':' ? end + 1 : NULL;
        if (end[1] != '\0' && colon == NULL)
            return -1;
    } else {
        colon = strrchr(s, ':');
        if (colon && strchr(s, ':') != colon)
            return -1; /* IPv6 without brackets */
        hl = colon ? (size_t)(colon - s) : strlen(s);
    }
    if (colon) {
        char *e;
        unsigned long p = strtoul(colon + 1, &e, 10);
        if (colon[1] == '\0' || *e != '\0' || p == 0 || p > 65535)
            return -1;
        *port = (uint16_t)p;
    }
    if (hl == 0) {
        h = "127.0.0.1";
        hl = strlen(h);
    }
    if (hl >= host_cap)
        return -1;
    memcpy(host, h, hl);
    host[hl] = '\0';
    return 0;
}

fart_monitor_t *fart_monitor_open_udp(const char *host, uint16_t port)
{
    struct addrinfo hints = { 0 }, *res = NULL;
    char ps[8];
    fart_monitor_t *mon;
    int rc;

    if (host == NULL || port == 0) {
        errno = EINVAL;
        return NULL;
    }
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags = AI_NUMERICSERV;
    snprintf(ps, sizeof(ps), "%u", port);
    rc = getaddrinfo(host, ps, &hints, &res);
    if (rc != 0 || res == NULL) {
        errno = rc == EAI_SYSTEM ? errno : EHOSTUNREACH;
        return NULL;
    }
    mon = calloc(1, sizeof(*mon));
    if (mon == NULL) {
        freeaddrinfo(res);
        return NULL;
    }
    /* Not connected: an ICMP "port unreachable" from a host without a
     * listener then gives no error on the next send. */
    mon->fd = socket(res->ai_family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
                     0);
    if (mon->fd < 0) {
        int e = errno;
        freeaddrinfo(res);
        free(mon);
        errno = e;
        return NULL;
    }
    memcpy(&mon->addr, res->ai_addr, res->ai_addrlen);
    mon->addr_len = (socklen_t)res->ai_addrlen;
    freeaddrinfo(res);
    return mon;
}

int fart_monitor_frame(fart_monitor_t *mon, enum fart_monitor_dir dir,
                       const struct fart_monitor_meta *meta,
                       const uint8_t *mpdu, size_t len)
{
    size_t n;

    if (mon == NULL || meta == NULL)
        return -1;
    n = fart_monitor_encode(mon->buf, sizeof(mon->buf), dir, meta, mon->seq,
                            mpdu, len);
    if (n == 0) {
        mon->st.too_long++;
        return -1;
    }
    /* The sequence number counts records, also the dropped ones, so the
     * reader sees the gap. */
    mon->seq++;
    if (sendto(mon->fd, mon->buf, n, MSG_DONTWAIT | MSG_NOSIGNAL,
               (const struct sockaddr *)&mon->addr, mon->addr_len) !=
        (ssize_t)n) {
        mon->st.dropped++;
        return -1;
    }
    mon->st.sent++;
    return 0;
}

void fart_monitor_get_stats(const fart_monitor_t *mon,
                            struct fart_monitor_stats *st)
{
    if (mon)
        *st = mon->st;
    else
        memset(st, 0, sizeof(*st));
}

void fart_monitor_close(fart_monitor_t *mon)
{
    if (mon == NULL)
        return;
    close(mon->fd);
    free(mon);
}
