/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The station loop of fartd.
 *
 * One thread, one poll(). The radio backend is the clock: each RX block
 * runs one iteration:
 *
 *   1. PHY: receive() (the PHY callback only copies the decoded frames
 *      to a list) and the energy detector; a blanked block (own TX)
 *      goes to the PHY as silence
 *   2. MAC, in the order of fart/mac.h:
 *        fart_mac_tx_done()   if our burst ended in the block before
 *        fart_mac_rx() / fart_mac_rx_bad()   for each frame in the list
 *        (IP adapter: TUN -> fart_mac_send(), traffic generator)
 *        fart_mac_tick()      may call transmit(): the burst is modulated
 *                             into the burst buffer
 *   3. TX block: the next block_len samples of the burst (the last block
 *      is padded with zeros), or an idle block
 *
 * Exactly one TX block goes out for each RX block.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <linux/if.h>
#include <linux/route.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "backend.h"
#include "fart/qos.h"
#include "ipbind.h"
#include "log.h"
#include "rxthread.h"
#include "station.h"
#include "testmsdu.h"

volatile sig_atomic_t fd_stop;
const char *fd_version = "unknown";

#define SHUTDOWN_MS     3000u      /* time limit for the LEAVE frames */
/* Lifetimes of the prefixes of the wired network that do not come from a
 * lease (the prefix of the callsign, a configured prefix), seconds. */
#define LAN_VALID_S     3600u
#define LAN_PREFERRED_S 1800u
/* With phy_stream, a burst is made and handed to the radio in parts of
 * this many blocks (a PHY with mod_pull). The first part is what the alsa backend queues
 * before the burst starts (LA_AHEAD_BLOCKS). */
#define FD_TX_PART_BLOCKS 16u

static double wall_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e6 + (double)t.tv_nsec * 1e-3;
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

static void ip_str(uint32_t ip, char *buf, size_t len)
{
    snprintf(buf, len, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255,
             (ip >> 8) & 255, ip & 255);
}

double fd_mono_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

/* ------------------------------------------------------- PHY callback */

static void phy_rx_cb(void *user, const uint8_t *frame, size_t len,
                      const struct fart_phy_rx_meta *meta)
{
    struct fd_station *st = user;
    struct fd_rxframe *f;

    fd_blog_rx(st, frame, len, meta);
    /* Only store the frame. The MAC runs after receive() returns. */
    if (st->rxn >= FD_RXQ_MAX || len > st->phy_info.max_frame_len) {
        st->c.rxq_overflow++;
        return;
    }
    f = &st->rxq[st->rxn++];
    memcpy(f->data, frame, len);
    f->len = len;
    f->meta = *meta;
    /* the times of the station clock for the MAC and the monitor */
    f->meta.start = fd_clk(st, meta->start);
    f->meta.end = fd_clk(st, meta->end);
}

/* ------------------------------------------------------- frame taps */

/*
 * Every MPDU of this station passes through one of these two functions:
 * tap_rx() for each burst the PHY closed (also with a bad CRC), before
 * the MAC sees it, and mon_rx() after it, with what the MAC said about
 * its signature; tap_tx() for each MPDU the MAC sends, when the burst
 * is modulated. `start` is the sample index of the first sample on air.
 * The monitor (fart/monitor.h) gets its records here. RX and TX use the
 * same time base: the sample clock of this station.
 */
static void mon_rx(struct fd_station *st, const struct fd_rxframe *f,
                   uint8_t auth)
{
    if (st->nmon) {
        struct fart_monitor_meta m = {
            .flags = (f->meta.crc_ok ? FART_MON_F_CRC_OK : 0) |
                     FART_MON_F_START_EST,
            .station = fart_mac_get_addr(st->mac),
            .phy_id = f->meta.phy_id,
            .sample_rate = st->clk_rate,
            .start = f->meta.start,
            .end = f->meta.end,
            .rssi_db = f->meta.rssi_db,
            .snr_db = f->meta.snr_db,
            .evm_db = f->meta.evm_db,
            .cfo_hz = f->meta.cfo_hz,
            .auth = auth,
        };
        for (unsigned i = 0; i < st->nmon; i++)
            fart_monitor_frame(st->mon[i], FART_MON_RX, &m, f->data, f->len);
    }
}

static void tap_rx(struct fd_station *st, const struct fd_rxframe *f)
{
    fd_nbstat_rx(st, f);
    fd_log(FD_LOG_TRACE, "rx %zu bytes, crc %s, rssi %.1f dBFS, snr %.1f dB, "
           "cfo %.0f Hz", f->len, f->meta.crc_ok ? "ok" : "bad",
           f->meta.rssi_db, f->meta.snr_db, f->meta.cfo_hz);
}

static void tap_tx(struct fd_station *st, fart_phy_t *phy, const uint8_t *mpdu,
                   size_t len, fart_sample_t start, size_t nsamples,
                   uint8_t phy_id)
{
    fd_nbstat_tx(st, mpdu, len);
    fd_blog_tx(st, phy, mpdu, len, start, nsamples, phy_id);
    if (st->nmon) {
        struct fart_monitor_meta m = {
            .flags = FART_MON_F_CRC_OK,
            .station = fart_mac_get_addr(st->mac),
            .phy_id = phy_id,
            .sample_rate = st->clk_rate,
            .start = start,
            .end = start + nsamples,
            .rssi_db = NAN, .snr_db = NAN, .evm_db = NAN, .cfo_hz = NAN,
        };
        for (unsigned i = 0; i < st->nmon; i++)
            fart_monitor_frame(st->mon[i], FART_MON_TX, &m, mpdu, len);
    }
    fd_log(FD_LOG_TRACE, "tx %zu bytes, %zu samples at %llu", len, nsamples,
           (unsigned long long)start);
}

/* ------------------------------------------------------ MAC callbacks */

static size_t cb_airtime(void *user, size_t len)
{
    struct fd_station *st = user;
    return (size_t)fd_clk_len(st, st->phy->ops->airtime(st->phy, len));
}

/* Modulator of the profile `prof` for a response
 * (FART_MAC_F_RESP_PROFILE): st->phy for our own profile, NULL for a
 * profile that is not of our group. */
static fart_phy_t *txphy_get(struct fd_station *st, uint8_t prof)
{
    if (prof == st->phy_info.phy_id)
        return st->phy;
    return prof < FD_TXPHY_MAX ? st->txphy[prof] : NULL;
}

static size_t cb_airtime_profile(void *user, uint8_t prof, size_t len)
{
    struct fd_station *st = user;
    fart_phy_t *phy = txphy_get(st, prof);

    return phy ? (size_t)fd_clk_len(st, phy->ops->airtime(phy, len)) : 0;
}

/* One burst of the MPDU, modulated by `phy` (of the profile phy_id). */
static int tx_burst(struct fd_station *st, fart_phy_t *phy,
                    const uint8_t *mpdu, size_t len, uint8_t phy_id)
{
    long n;
    int late = 0;
    bool pull;
    fart_cf32_t dc;

    if (st->burst_active || st->tx_done_wait)
        return -1;
    if (!fd_txobs_ok(st)) {
        /* the level has no pair yet: the station loop bootstraps it, the
         * MAC tries again */
        st->c.txdc_blocked++;
        return -1;
    }
    /* HARQ: the redundancy version that the MAC chose for this MPDU (0
     * for every frame without incremental redundancy). `phy` is the
     * modulator of the profile of this burst, which the rate selection
     * can choose. */
    fart_phy_set_tx_rv(phy, fart_mac_tx_rv(st->mac));
    /* phy_stream (experimental, off by default): the burst in parts.
     * Off: the whole burst at once. */
    pull = st->pp.phy_stream && phy->ops->mod_begin && phy->ops->mod_pull;
    if (pull)
        n = phy->ops->mod_begin(phy, mpdu, len);
    else
        n = phy->ops->modulate(phy, mpdu, len, st->burst, st->burst_cap);
    if (n <= 0 || (size_t)n > st->burst_cap)
        return -1;
    if ((uint64_t)n > st->wd_samples) {
        /* The watchdog would cut this burst: do not start it. */
        st->c.wd_refused++;
        fd_log(FD_LOG_WARN, "burst of %ld samples is longer than the TX "
               "watchdog (%llu samples): not sent", n,
               (unsigned long long)st->wd_samples);
        return -1;
    }
    dc = st->txobs.on ? fd_txobs_pair(st)
                      : fart_rf_txdc_get(&st->txdc, st->txidx);
    /* the online TX DC calibration and the die temperature: the burst may
     * be observed */
    fd_txobs_key(st, dc, (size_t)n);
    st->burst_len = (size_t)n;
    st->burst_pos = 0;
    st->burst_active = true;
    st->tx_start_ms = fd_mono_ms();
    if (pull) {
        /* The burst in parts of FD_TX_PART_BLOCKS blocks: a hardware
         * backend queues the first part and starts the burst while the
         * station makes the rest, so a long burst does not wait for its
         * end to be made. The parts give the same samples as modulate(). */
        size_t part = (size_t)FD_TX_PART_BLOCKS * st->info.block_len;
        for (size_t pos = 0; pos < (size_t)n;) {
            size_t m = phy->ops->mod_pull(phy, st->burst + pos, part);
            int r;

            if (m == 0) {
                /* cannot happen; zeros keep the burst of n samples */
                m = (size_t)n - pos;
                memset(st->burst + pos, 0, m * sizeof(*st->burst));
            }
            /* predistortion (tx_dpd, linear profiles), then the DC
             * correction of this TX power level: cancels the LO
             * leakage */
            fd_dpd_apply(st, st->burst + pos, m);
            fart_rf_txdc_apply(st->burst + pos, m, dc);
            r = fart_radio_send_burst(st->radio, st->idx_end,
                                      st->burst + pos, m, pos == 0,
                                      pos + m >= (size_t)n);
            if (pos == 0)
                late = r;
            pos += m;
        }
    } else {
        fd_dpd_apply(st, st->burst, (size_t)n);
        fart_rf_txdc_apply(st->burst, (size_t)n, dc);
        /* The whole burst is ready: a hardware backend can queue it now.
         * It tells by how many samples the burst is late, when making it
         * took longer than the radio allows; the MAC gets this time, and
         * fart_mac_tx_done() waits for it. */
        late = fart_radio_send_burst(st->radio, st->idx_end, st->burst,
                                     (size_t)n, true, true);
    }
    if (late < 0)
        late = 0;
    /* the burst as it went to the radio */
    fd_txobs_sent(st, st->burst, (size_t)n, st->idx_end, late);
    st->burst_late = (uint32_t)late;
    /* the MAC and the monitor count in samples of the station clock */
    late = (int)fd_clk_len(st, (uint64_t)late);
    if (late) {
        st->c.bursts_late++;
        if ((uint32_t)late > st->c.burst_late_max)
            st->c.burst_late_max = (uint32_t)late;
    }
    st->c.bursts_tx++;
    tap_tx(st, phy, mpdu, len, st->now + (fart_sample_t)late,
           (size_t)fd_clk_len(st, (uint64_t)n), phy_id);
    return late;
}

int fd_burst_cal(struct fd_station *st, size_t n)
{
    int late;

    st->burst_len = n;
    st->burst_pos = 0;
    st->burst_active = true;
    st->burst_cal = true;
    st->tx_start_ms = fd_mono_ms();
    late = fart_radio_send_burst(st->radio, st->idx_end, st->burst, n, true,
                                 true);
    if (late < 0)
        late = 0;
    st->burst_late = (uint32_t)late;
    return late;
}

static int cb_transmit(void *user, const uint8_t *mpdu, size_t len)
{
    struct fd_station *st = user;

    return tx_burst(st, st->phy, mpdu, len, st->phy_info.phy_id);
}

/* A response on the profile of the frame it answers. */
static int cb_transmit_profile(void *user, const uint8_t *mpdu, size_t len,
                               uint8_t prof)
{
    struct fd_station *st = user;
    fart_phy_t *phy = txphy_get(st, prof);

    if (!phy)
        return -1;
    return tx_burst(st, phy, mpdu, len, prof);
}

static void test_rx(struct fd_station *st, fart_addr_t src, uint8_t pt,
                    const uint8_t *msdu, size_t len)
{
    struct fd_test_source *s = NULL;
    uint32_t seq, magic = len >= FD_TEST_HDR_LEN ? get_le32(msdu) : 0;
    uint64_t t_tx, t_rx;

    if (magic != FD_TEST_MAGIC && magic != FD_TEST_MAGIC_REQ &&
        magic != FD_TEST_MAGIC_REP) {
        st->c.drop_unknown_pt++;
        return;
    }
    seq = get_le32(msdu + 4);
    t_tx = (uint64_t)get_le32(msdu + 8) | (uint64_t)get_le32(msdu + 12) << 32;
    t_rx = fd_medium_us(st);
    /* The payload comes from the address and the sequence number (an
     * answer: of this station). Other bytes behind a good CRC are an
     * undetected error. */
    if (!fd_test_payload_ok(msdu + FD_TEST_HDR_LEN, len - FD_TEST_HDR_LEN,
                            fd_test_seed(magic == FD_TEST_MAGIC_REP ?
                                         fart_mac_get_addr(st->mac) : src,
                                         seq)))
        st->c.test_rx_corrupt++;
    if (magic == FD_TEST_MAGIC_REP) {
        /* A test MSDU of this station came back: round-trip time (RTT). */
        double rtt = t_rx >= t_tx ? (double)(t_rx - t_tx) * 1e-6 : 0.0;
        if (!st->c.test_echo_rx || rtt < st->c.test_rtt_min_s)
            st->c.test_rtt_min_s = rtt;
        if (rtt > st->c.test_rtt_max_s)
            st->c.test_rtt_max_s = rtt;
        st->c.test_rtt_sum_s += rtt;
        st->c.test_echo_rx++;
        return;
    }
    if (magic == FD_TEST_MAGIC_REQ) {
        /* Answer from the block loop, not from inside the MAC callback. */
        if (st->necho < FD_ECHO_MAX) {
            struct fd_echo *e = &st->echo[st->necho++];
            e->dst = src;
            e->len = len;
            memcpy(e->data, msdu, len);
            put_le32(e->data, FD_TEST_MAGIC_REP);
        } else {
            st->c.test_echo_drop++;
        }
    }
    for (unsigned i = 0; i < st->ntsrc; i++)
        if (st->tsrc[i].src == src)
            s = &st->tsrc[i];
    if (!s) {
        if (st->ntsrc == FD_TEST_SOURCES)
            st->ntsrc = 0; /* table full: start again */
        s = &st->tsrc[st->ntsrc++];
        s->src = src;
        s->next_seq = seq;
    }
    if (seq < s->next_seq) {
        st->c.test_rx_reorder++;
    } else {
        st->c.test_rx_lost += seq - s->next_seq;
        s->next_seq = seq + 1;
    }
    st->c.test_rx++;
    st->c.test_rx_bytes += len;
    /* Latency on the medium clock: both stations know their offset. */
    if (t_rx >= t_tx) {
        double lat = (double)(t_rx - t_tx) * 1e-6;
        st->c.test_lat_sum_s += lat;
        if (lat > st->c.test_lat_max_s)
            st->c.test_lat_max_s = lat;
    }
}

/* ------------------------------------------- neighbours of the IP adapter */

static struct fd_nb *nb_find(struct fd_station *st, fart_addr_t a, bool create)
{
    struct fd_nb *free_nb = NULL;

    if (a == FART_ADDR_NONE || a == FART_ADDR_BROADCAST)
        return NULL;
    for (unsigned i = 0; i < FD_NB_MAX; i++) {
        if (st->nb[i].addr == a)
            return &st->nb[i];
        if (!free_nb && st->nb[i].addr == FART_ADDR_NONE)
            free_nb = &st->nb[i];
    }
    if (!create || !free_nb)
        return NULL;
    memset(free_nb, 0, sizeof(*free_nb));
    free_nb->addr = a;
    return free_nb;
}

/* ------------------------------------------- routes through a neighbour */

/* Add or remove the kernel route of net/len on radio0, without a gateway:
 * on the TUN interface the next hop is the node address of the map. */
static int if_route4(struct fd_station *st, bool add, uint32_t net,
                     uint8_t len)
{
    struct rtentry rt;
    struct sockaddr_in *sin;
    char dev[IFNAMSIZ], a[32];
    int s, rc = 0;

    if (st->tun_fd < 0 || !st->cfg.configure_if)
        return 0;
    s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    memset(&rt, 0, sizeof(rt));
    snprintf(dev, sizeof(dev), "%s", st->cfg.tun_name);
    sin = (struct sockaddr_in *)&rt.rt_dst;
    sin->sin_family = AF_INET;
    sin->sin_addr.s_addr = htonl(net);
    sin = (struct sockaddr_in *)&rt.rt_genmask;
    sin->sin_family = AF_INET;
    sin->sin_addr.s_addr = htonl(len ? ~0u << (32 - len) : 0);
    rt.rt_flags = RTF_UP | (len == 32 ? RTF_HOST : 0);
    rt.rt_dev = dev;
    ip_str(net, a, sizeof(a));
    if (s < 0 || (ioctl(s, add ? SIOCADDRT : SIOCDELRT, &rt) < 0 &&
                  !(add && errno == EEXIST) && !(!add && errno == ESRCH))) {
        fd_log(FD_LOG_ERROR, "%s: %s route %s/%u: %s", st->cfg.tun_name,
               add ? "add" : "remove", a, len, strerror(errno));
        rc = -1;
    }
    if (s >= 0)
        close(s);
    return rc;
}

static int if_route6(struct fd_station *st, bool add, const uint8_t net[16],
                     uint8_t len)
{
    if (st->tun_fd < 0 || !st->cfg.configure_if || !st->ip6_on)
        return 0;
    return fd_if6_route(st, add, net, len, NULL);
}

static void prefix_str(bool v6, uint32_t net4, const uint8_t *net6,
                       uint8_t len, char *buf, size_t n)
{
    char a[INET6_ADDRSTRLEN];

    if (v6) {
        if (!inet_ntop(AF_INET6, net6, a, sizeof(a)))
            snprintf(a, sizeof(a), "?");
    } else {
        ip_str(net4, a, sizeof(a));
    }
    snprintf(buf, n, "%s/%u", a, len);
}

int fd_route_set(struct fd_station *st, bool add, const char *prefix,
                 fart_addr_t addr, char *err, size_t errlen)
{
    uint8_t net6[16], len;
    uint32_t net4 = 0;
    bool v6 = strchr(prefix, ':') != NULL;
    char p[INET6_ADDRSTRLEN + 8];

    if (v6 ? fd_parse_ipv6_net(prefix, net6, &len) < 0
           : fd_parse_ipv4_net(prefix, &net4, &len) < 0) {
        snprintf(err, errlen, "expected A.B.C.D/LEN or IPV6/LEN");
        return -1;
    }
    if (v6 && len < 128) { /* clear the host bits */
        for (unsigned i = len; i < 128; i++)
            net6[i / 8] &= (uint8_t)~(0x80u >> (i % 8));
    }
    if (v6 && !st->ip6_on) {
        snprintf(err, errlen, "IPv6 is off");
        return -1;
    }
    prefix_str(v6, net4, net6, len, p, sizeof(p));
    if (!add) {
        if (!(v6 ? fart_ip6map_del_prefix(&st->ip6map, net6, len)
                 : fart_ipmap_del_prefix(&st->ipmap, net4, len))) {
            snprintf(err, errlen, "no route %s (or it is static)", p);
            return -1;
        }
        if (v6)
            if_route6(st, false, net6, len);
        else
            if_route4(st, false, net4, len);
        fd_log(FD_LOG_INFO, "route %s removed", p);
        return 0;
    }
    if (addr == FART_ADDR_NONE || addr == FART_ADDR_BROADCAST ||
        addr == fart_mac_get_addr(st->mac)) {
        snprintf(err, errlen, "expected the node address of another station");
        return -1;
    }
    for (size_t i = 0; i < (v6 ? st->ip6map.n : st->ipmap.n); i++) {
        bool same = v6 ? st->ip6map.e[i].len == len &&
                         !memcmp(st->ip6map.e[i].prefix, net6, 16)
                       : st->ipmap.e[i].len == len &&
                         st->ipmap.e[i].ipv4 == net4;
        bool stat = v6 ? st->ip6map.e[i].is_static : st->ipmap.e[i].is_static;

        if (same && stat) {
            snprintf(err, errlen, "%s is a static entry", p);
            return -1;
        }
    }
    if ((v6 ? fart_ip6map_set_route(&st->ip6map, net6, len, addr, 0, 1)
            : fart_ipmap_set_prefix(&st->ipmap, net4, len, addr, 0, 1)) < 0) {
        snprintf(err, errlen, "the map is full");
        return -1;
    }
    if ((v6 ? if_route6(st, true, net6, len)
            : if_route4(st, true, net4, len)) != 0) {
        snprintf(err, errlen, "kernel route %s: %s", p, strerror(errno));
        if (v6)
            fart_ip6map_del_prefix(&st->ip6map, net6, len);
        else
            fart_ipmap_del_prefix(&st->ipmap, net4, len);
        return -1;
    }
    fd_log(FD_LOG_INFO, "route %s via 0x%04x", p, addr);
    return 0;
}

/* The routes through a neighbour that is gone: out of the kernel too. */
static void routes_forget(struct fd_station *st, fart_addr_t a)
{
    char p[INET6_ADDRSTRLEN + 8];

    for (size_t i = 0; i < st->ipmap.n; i++) {
        const struct fart_ipmap_entry *e = &st->ipmap.e[i];

        if (e->addr != a || !e->is_route)
            continue;
        if_route4(st, false, e->ipv4, e->len);
        prefix_str(false, e->ipv4, NULL, e->len, p, sizeof(p));
        fd_log(FD_LOG_INFO, "route %s removed: 0x%04x is gone", p, a);
    }
    for (size_t i = 0; i < st->ip6map.n; i++) {
        const struct fart_ip6map_entry *e = &st->ip6map.e[i];

        if (e->addr != a || !e->is_route)
            continue;
        if_route6(st, false, e->prefix, e->len);
        prefix_str(true, 0, e->prefix, e->len, p, sizeof(p));
        fd_log(FD_LOG_INFO, "route %s removed: 0x%04x is gone", p, a);
    }
}

/* The neighbour left or timed out: forget what it announced, and the
 * routes through it. */
static void nb_forget(struct fd_station *st, fart_addr_t a)
{
    struct fd_nb *n = nb_find(st, a, false);

    if (n)
        n->addr = FART_ADDR_NONE;
    routes_forget(st, a);
    fart_ipmap_del_addr(&st->ipmap, a);
    fart_ip6map_del_addr(&st->ip6map, a);
}

/* ------------------------- IP addresses and their stations (ipbind.h) */

/* At most one warning of each kind in the log in this time: the
 * counters of fartctl net have every refused claim and dropped
 * datagram. */
#define IPBIND_LOG_GAP_MS 10000.0

static bool bind_verified(void *user, fart_addr_t addr)
{
    const struct fd_station *st = user;

    return fart_mac_pinned(st->mac, addr);
}

static bool bind_same_key(void *user, fart_addr_t a, fart_addr_t b)
{
    const struct fd_station *st = user;

    return fart_mac_same_pin(st->mac, a, b);
}

static fart_addr_t bind_assigned(void *user, uint32_t ip)
{
    const struct fd_station *st = user;
    struct fart_mac_client cl[FART_MAC_CLIENTS_MAX];
    size_t n;

    if (st->cfg.role == FART_MAC_ROLE_CLIENT)
        return st->gw_ip && ip == st->gw_ip ? st->gw_addr : FART_ADDR_NONE;
    if (st->cfg.role != FART_MAC_ROLE_HOTSPOT)
        return FART_ADDR_NONE;
    n = fart_mac_get_clients(st->mac, cl, FART_MAC_CLIENTS_MAX);
    for (size_t i = 0; i < n && i < FART_MAC_CLIENTS_MAX; i++)
        if (cl[i].active && cl[i].has_ipv4 &&
            ((uint32_t)cl[i].ipv4[0] << 24 | (uint32_t)cl[i].ipv4[1] << 16 |
             (uint32_t)cl[i].ipv4[2] << 8 | cl[i].ipv4[3]) == ip)
            return cl[i].addr;
    return FART_ADDR_NONE;
}

static fart_addr_t bind_assigned6(void *user, const uint8_t a[16])
{
    const struct fd_station *st = user;
    struct fart_mac_client cl[FART_MAC_CLIENTS_MAX];
    size_t n;

    if (st->cfg.role != FART_MAC_ROLE_HOTSPOT)
        return FART_ADDR_NONE;
    n = fart_mac_get_clients(st->mac, cl, FART_MAC_CLIENTS_MAX);
    for (size_t i = 0; i < n && i < FART_MAC_CLIENTS_MAX; i++) {
        unsigned len = cl[i].ipv6_len, full = len / 8u, rest = len % 8u;

        if (!cl[i].active || !cl[i].has_ipv6 || len > 128 ||
            memcmp(cl[i].ipv6, a, full) != 0)
            continue;
        if (!rest ||
            ((cl[i].ipv6[full] ^ a[full]) & (0xffu << (8 - rest))) == 0)
            return cl[i].addr;
    }
    return FART_ADDR_NONE;
}

static void ipbind_view(struct fd_station *st, struct fd_ipbind *b)
{
    memset(b, 0, sizeof(*b));
    b->ip4 = &st->ipmap;
    b->ip6 = &st->ip6map;
    b->prefix6 = st->has_prefix6 ? st->prefix6 : NULL;
    b->own_addr = fart_mac_get_addr(st->mac);
    b->own_ip = st->own_ip;
    b->own_prefix = st->own_prefix;
    b->own_ula = st->ula_on ? st->ula : NULL;
    b->gateway4 = st->gw_addr;
    b->gateway6 = st->ip6_gw;
    b->hotspot = st->cfg.role == FART_MAC_ROLE_HOTSPOT;
    b->verified = bind_verified;
    b->same_key = bind_same_key;
    b->assigned = bind_assigned;
    b->assigned6 = bind_assigned6;
    b->user = st;
}

static const char *claim_holder(enum fd_ip_claim c)
{
    switch (c) {
    case FD_CLAIM_FIXED:    return "a static entry or a route gives it to";
    case FD_CLAIM_ASSIGNED: return "the hotspot gave it to";
    default:                return "it belongs to the verified station";
    }
}

/* A claim was refused: count it, and tell the operator who tried to
 * take the address of whom. */
static void claim_refused(struct fd_station *st, fart_addr_t addr,
                          const char *what, enum fd_ip_claim c,
                          fart_addr_t holder)
{
    double now = fd_mono_ms();

    st->c.claim_refused++;
    if (now < st->claim_log_next_ms)
        return;
    st->claim_log_next_ms = now + IPBIND_LOG_GAP_MS;
    fd_log(FD_LOG_WARN, "neighbour 0x%04x claims %s, %s 0x%04x: refused",
           addr, what, claim_holder(c), holder);
}

/* The unique local prefix of the callsign of a neighbour: its
 * datagrams go to that node. Nothing on air says so. Both stations
 * compute the prefix from the callsign of the HELLO, BEACON or JOIN. */
static void ula_learn(struct fd_station *st, fart_addr_t addr,
                      const char *callsign, size_t n)
{
    char cs[FART_ULA_CALLSIGN_MAX + 1], p[INET6_ADDRSTRLEN + 8];
    struct fd_ipbind b;
    struct fd_nb *nb;
    fart_addr_t holder;
    uint8_t ula[16];
    enum fd_ip_claim c;

    if (!st->ula_on || n == 0 || n > FART_ULA_CALLSIGN_MAX)
        return;
    memcpy(cs, callsign, n);
    cs[n] = '\0';
    if (fart_ula_from_callsign(cs, ula) != 0)
        return;
    prefix_str(true, 0, ula, FART_ULA_LEN, p, sizeof(p));
    ipbind_view(st, &b);
    c = fd_ula_claim(&b, ula, addr, &holder);
    if (c == FD_CLAIM_OWN) {
        fd_log(FD_LOG_DEBUG, "neighbour 0x%04x has our callsign %s: its "
               "prefix is ours, not routed", addr, cs);
        return;
    }
    if (c == FD_CLAIM_VERIFIED || c == FD_CLAIM_FIXED) {
        claim_refused(st, addr, p, c, holder);
        return;
    }
    nb = nb_find(st, addr, true);
    if (nb) { /* the FART-HC contexts of this neighbour */
        nb->has_ula = true;
        memcpy(nb->ula, ula, 6);
    }
    if (c == FD_CLAIM_FULL) {
        fd_log(FD_LOG_WARN, "IPv6 map full, %s of %s not stored", p, cs);
    } else if (c == FD_CLAIM_STORED && holder != FART_ADDR_NONE) {
        fd_log(FD_LOG_INFO, "%s moved from 0x%04x to 0x%04x", cs, holder,
               addr);
    } else if (c == FD_CLAIM_STORED) {
        if_route6(st, true, ula, FART_ULA_LEN);
        fd_log(FD_LOG_INFO, "neighbour 0x%04x is %s: %s", addr, cs, p);
    }
}

/* The source address of a received datagram against the rules of
 * ipbind.h. A datagram that breaks them is counted and not given to the
 * kernel. */
static bool src_ok(struct fd_station *st, fart_addr_t src, const uint8_t *pkt,
                   size_t len)
{
    char a[INET6_ADDRSTRLEN] = "?";
    struct fd_ipbind b;
    double now;

    ipbind_view(st, &b);
    if (fd_ip_src_ok(&b, src, pkt, len))
        return true;
    st->c.drop_src++;
    now = fd_mono_ms();
    if (now >= st->src_log_next_ms) {
        st->src_log_next_ms = now + IPBIND_LOG_GAP_MS;
        if (pkt[0] >> 4 == 6)
            inet_ntop(AF_INET6, pkt + 8, a, sizeof(a));
        else
            inet_ntop(AF_INET, pkt + 12, a, sizeof(a));
        fd_log(FD_LOG_WARN, "datagram from 0x%04x with the source address "
               "%s, which is not an address of that station: dropped", src,
               a);
    }
    return false;
}

/* ------------------------------------------------- radio -> kernel */

static void tun_write(struct fd_station *st, const uint8_t *pkt, size_t len)
{
    if (st->tun_fd < 0) {
        st->c.drop_no_tun++;
        return;
    }
    if (write(st->tun_fd, pkt, len) != (ssize_t)len) {
        st->c.drop_tun_write++;
        fd_log(FD_LOG_DEBUG, "TUN write: %s", strerror(errno));
        return;
    }
    st->c.tun_tx_pkts++;
    st->c.tun_tx_bytes += len;
    if (pkt[0] >> 4 == 6)
        st->c.tun_tx_v6++;
}

/* An IPv4 or IPv6 MSDU is one datagram for the TUN interface. */
static void tun_rx(struct fd_station *st, fart_addr_t src, uint8_t pt,
                   const uint8_t *msdu, size_t len)
{
    unsigned v = pt == FART_PT_IPV6 ? 6 : 4;

    if (len < (v == 6 ? 40u : 20u) || msdu[0] >> 4 != v ||
        (v == 6 && !st->ip6_on)) {
        st->c.drop_bad_ip++;
        return;
    }
    if (src_ok(st, src, msdu, len))
        tun_write(st, msdu, len);
}

/* Silent hotspot: log when the hotspot wakes or sleeps, and when a
 * client starts or stops to probe. */
static void wake_log(struct fd_station *st)
{
    struct fart_mac_wake w;

    fart_mac_get_wake(st->mac, &w);
    if (st->cfg.role == FART_MAC_ROLE_HOTSPOT && w.hs_state != st->wake_state) {
        if (st->wake_state != FART_MAC_HS_OFF)
            fd_log(FD_LOG_INFO, "hotspot: %s, %u client%s present, %u with "
                   "a lease", fart_mac_hs_state_name(w.hs_state),
                   w.clients_present, w.clients_present == 1 ? "" : "s",
                   w.clients_active);
        st->wake_state = w.hs_state;
    }
    if (st->cfg.role == FART_MAC_ROLE_CLIENT && w.probing != st->wake_probing) {
        fd_log(FD_LOG_INFO, "client: %s", w.probing ?
               "probing for the hotspot" : "probing stopped");
        st->wake_probing = w.probing;
    }
}

/* The FART-HC context of this station now. */
static void hc_ctx(struct fd_station *st, struct fart_hc_ctx *c)
{
    uint32_t hold = (st->cfg.hello_interval_ms ? st->cfg.hello_interval_ms
                                               : FART_MAC_DEF_HELLO_MS);
    fart_sample_t hold_s = (fart_sample_t)((double)hold * 1e-3 *
                                           st->clk_rate);

    memset(c, 0, sizeof(*c));
    c->node = fart_mac_get_addr(st->mac);
    c->ipv4 = st->own_ip;
    c->ipv4_prefix = st->own_prefix;
    /* The neighbours learn a new own address from the next HELLO: leave
     * it out only one HELLO interval after it was set. */
    c->ipv4_elide = st->own_ip && st->now >= st->own_ip_since + hold_s;
    c->has_prefix6 = st->has_prefix6;
    memcpy(c->prefix6, st->prefix6, 8);
    c->has_ula = st->ula_on;
    memcpy(c->ula, st->ula, 6);
}

/* The contexts of the prefix of the callsign of the neighbour n, the
 * other end of the hop. Sending: only to a neighbour that announced
 * them, and only after it had the time to hear our callsign in a
 * HELLO. */
static void hc_ctx_peer(struct fd_station *st, struct fart_hc_ctx *c,
                        const struct fd_nb *n, bool sending)
{
    uint32_t hold = (st->cfg.hello_interval_ms ? st->cfg.hello_interval_ms
                                               : FART_MAC_DEF_HELLO_MS);
    fart_sample_t hold_s = (fart_sample_t)((double)hold * 1e-3 *
                                           st->clk_rate);

    if (!n || !n->has_ula || !st->ula_on)
        return;
    if (sending && (!(n->caps & FART_CAP_HC_ULA) || st->now < hold_s))
        return;
    c->has_peer_ula = true;
    memcpy(c->peer_ula, n->ula, 6);
}

/* A compressed MSDU (FART_PT_IPV4_HC, FART_PT_IPV6_HC): rebuild the
 * datagram, check its transport checksum, give it to the kernel. A
 * station receives FART-HC whatever its own setting is. */
static void hc_rx(struct fd_station *st, fart_addr_t src, uint8_t pt,
                  const uint8_t *msdu, size_t len)
{
    uint8_t pkt[FART_MAC_MSDU_MAX + FART_HC_MAX_GROWTH];
    struct fart_hc_ctx c;
    struct fd_nb *n = nb_find(st, src, true);
    uint16_t id_tmp = 0;
    long m;

    if (pt == FART_PT_IPV6_HC && !st->ip6_on) {
        st->c.drop_bad_ip++;
        return;
    }
    hc_ctx(st, &c);
    hc_ctx_peer(st, &c, n, false);
    m = fart_hc_decompress(&c, pt, src, n ? n->ipv4 : 0,
                           n ? &n->hc_id : &id_tmp, msdu, len, pkt,
                           sizeof(pkt));
    if (m < 0) {
        st->c.hc_err++;
        fd_log(FD_LOG_DEBUG, "FART-HC from 0x%04x, type 0x%02x, %zu bytes: "
               "not rebuilt (%ld)", src, pt, len, m);
        return;
    }
    st->c.hc_rx++;
    if (fart_ip_l4_check(pkt, (size_t)m) == 0) {
        /* a wrong address was rebuilt (stale map, another radio prefix)
         * or the datagram was damaged before the radio hop */
        st->c.hc_bad++;
        fd_log(FD_LOG_DEBUG, "FART-HC from 0x%04x: bad transport checksum "
               "after the decompression", src);
        return;
    }
    if (src_ok(st, src, pkt, (size_t)m))
        tun_write(st, pkt, (size_t)m);
}

int fd_station_register_pt(struct fd_station *st, uint8_t pt, fd_pt_handler fn)
{
    for (unsigned i = 0; i < st->npt; i++)
        if (st->pt[i].pt == pt)
            return -1;
    if (st->npt >= FD_PT_HANDLERS)
        return -1;
    st->pt[st->npt].pt = pt;
    st->pt[st->npt++].fn = fn;
    return 0;
}

/* The MAC delivers a complete MSDU: dispatch on the payload type. */
static void cb_deliver(void *user, fart_addr_t src, uint8_t pt,
                       const uint8_t *msdu, size_t len)
{
    struct fd_station *st = user;

    fd_log(FD_LOG_DEBUG, "msdu from 0x%04x, type 0x%02x, %zu bytes", src, pt,
           len);
    for (unsigned i = 0; i < st->npt; i++)
        if (st->pt[i].pt == pt) {
            st->pt[i].fn(st, src, pt, msdu, len);
            return;
        }
    st->c.drop_unknown_pt++;
}

static void cb_neighbour(void *user, fart_addr_t addr, const uint8_t *tlv,
                         size_t tlv_len)
{
    struct fd_station *st = user;
    struct fd_nb *nb;
    const uint8_t *v;
    size_t n;
    char buf[32];

    if (!tlv) {
        /* The neighbour switched off (LEAVE), or it is no partner any
         * more: the MAC calls this only for partners (see "Roles" in
         * src/mac/mac_frame.h). */
        nb_forget(st, addr);
        fd_log(FD_LOG_INFO, "neighbour 0x%04x left or is no partner", addr);
        return;
    }
    nb = nb_find(st, addr, true);
    if (fart_mac_tlv_find(tlv, tlv_len, FART_TLV_CALLSIGN, &v, &n) == 0)
        ula_learn(st, addr, (const char *)v, n);
    if (nb && fart_mac_tlv_find(tlv, tlv_len, FART_TLV_CAPS, &v, &n) == 0 &&
        n >= 4) {
        uint32_t caps = get_le32(v); /* the MAC fields are little endian */
        if ((caps ^ nb->caps) & FART_CAP_HC)
            fd_log(FD_LOG_INFO, "neighbour 0x%04x %s FART-HC", addr,
                   (caps & FART_CAP_HC) ? "takes" : "does not take");
        nb->caps = caps;
    }
    if (fart_mac_tlv_find(tlv, tlv_len, FART_TLV_IPV4, &v, &n) == 0 &&
        n >= 4) {
        uint32_t ip = (uint32_t)v[0] << 24 | (uint32_t)v[1] << 16 |
                      (uint32_t)v[2] << 8 | v[3];
        struct fd_ipbind b;
        fart_addr_t holder;
        enum fd_ip_claim c;

        ipbind_view(st, &b);
        c = fd_ip4_claim(&b, ip, addr, &holder);
        /* FART-HC rebuilds a left-out source address from this one. An
         * address outside the radio subnet only gets no map entry: the
         * neighbour still sends with it, and src_ok() checks the
         * rebuilt datagram. */
        if (nb)
            nb->ipv4 = fd_ip_claim_ok(c) || c == FD_CLAIM_FULL ||
                       c == FD_CLAIM_OUTSIDE ? ip : 0;
        ip_str(ip, buf, sizeof(buf));
        switch (c) {
        case FD_CLAIM_KNOWN:
        case FD_CLAIM_NONE:
            break;
        case FD_CLAIM_STORED:
            if (holder != FART_ADDR_NONE)
                fd_log(FD_LOG_INFO, "neighbour 0x%04x has %s, 0x%04x had it "
                       "before", addr, buf, holder);
            else
                fd_log(FD_LOG_INFO, "neighbour 0x%04x has %s", addr, buf);
            break;
        case FD_CLAIM_FULL:
            fd_log(FD_LOG_WARN, "IPv4 map full, %s not stored", buf);
            break;
        case FD_CLAIM_OWN:
            fd_log(FD_LOG_WARN, "neighbour 0x%04x announces our IPv4 "
                   "address", addr);
            break;
        case FD_CLAIM_OUTSIDE:
            /* another subnet: no entry, so nothing is sent to that
             * address without a route, and its datagrams still pass */
            st->c.claim_outside++;
            fd_log(FD_LOG_DEBUG, "neighbour 0x%04x announces %s, which is "
                   "not in the subnet of the radio link: no map entry",
                   addr, buf);
            break;
        default:
            claim_refused(st, addr, buf, c, holder);
            break;
        }
    }
}

/* At most one pin warning in the log in this time: a forger can send
 * many frames, and the counters of fartctl auth have them all. */
#define PIN_LOG_GAP_MS 10000.0

/* A frame broke the pin of a verified station (trust model in
 * src/mac/mac.c) and the MAC dropped it. The operator must see this:
 * somebody uses the callsign, the key or the address of a station that
 * this station has verified. */
static void pin_warn(struct fd_station *st)
{
    char key[40] = "no signature", more[64] = "";
    struct fart_mac_pin_alert a;
    double now = fd_mono_ms();

    st->pin_unlogged++;
    if (now < st->pin_log_next_ms || !fart_mac_get_pin_alert(st->mac, &a))
        return;
    if (a.has_key_id) {
        char id[2 * FART_KEYID_LEN + 1];

        fart_hex_encode(a.key_id, FART_KEYID_LEN, id);
        snprintf(key, sizeof(key), "signed with the key id %s", id);
    }
    if (st->pin_unlogged > 1)
        snprintf(more, sizeof(more), ", %llu such frames since the last "
                 "warning", (unsigned long long)st->pin_unlogged);
    switch (a.why) {
    case FART_PIN_CALLSIGN:
        fd_log(FD_LOG_WARN, "a frame from 0x%04x claims the callsign %s "
               "without the signature of its verified key (%s): dropped%s",
               a.addr, a.pinned, key, more);
        break;
    case FART_PIN_KEY:
        fd_log(FD_LOG_WARN, "a frame from 0x%04x is signed with the "
               "verified key of %s and claims the callsign %s: dropped%s",
               a.addr, a.pinned, a.callsign[0] ? a.callsign : "-", more);
        break;
    default:
        fd_log(FD_LOG_WARN, "a frame from 0x%04x, the address of the "
               "verified station %s, does not come from that station (%s, "
               "callsign %s): dropped%s", a.addr, a.pinned, key,
               a.callsign[0] ? a.callsign : "-", more);
        break;
    }
    st->pin_unlogged = 0;
    st->pin_log_next_ms = now + PIN_LOG_GAP_MS;
}

static void cb_event(void *user, int event, fart_addr_t addr)
{
    struct fd_station *st = user;

    switch (event) {
    case FART_MAC_EV_ADDR_CONFLICT:
        st->addr_conf_dirty = true;
        break;
    case FART_MAC_EV_ADDR_CHANGED:
        st->addr_source = "moved"; /* fd_addr_cmd() sets its own */
        st->addr_dirty = true;
        st->ip6_dirty = true; /* the IPv6 addresses carry it */
        break;
    case FART_MAC_EV_NEIGHBOUR_LOST:
        nb_forget(st, addr);
        fd_log(FD_LOG_INFO, "neighbour 0x%04x lost", addr);
        break;
    /* The MAC must not be called from here: only note the change. */
    case FART_MAC_EV_ASSOCIATED:
        st->n_assoc++;
        st->assoc_dirty = true;
        break;
    case FART_MAC_EV_DISASSOCIATED:
        st->n_disassoc++;
        st->assoc_dirty = true;
        fd_log(FD_LOG_WARN, "association with hotspot 0x%04x ended", addr);
        break;
    case FART_MAC_EV_REJECTED:
        st->n_reject++;
        st->assoc_dirty = true;
        fd_log(FD_LOG_WARN, "hotspot 0x%04x rejected the JOIN", addr);
        break;
    case FART_MAC_EV_LEASE_RENEW:
        fd_log(FD_LOG_DEBUG, "lease: renewal starts");
        break;
    case FART_MAC_EV_CLIENT_JOINED:
        st->clients_dirty = true;
        fd_log(FD_LOG_INFO, "client 0x%04x joined", addr);
        break;
    case FART_MAC_EV_CLIENT_LEFT:
        nb_forget(st, addr);
        fd_log(FD_LOG_INFO, "client 0x%04x left", addr);
        break;
    case FART_MAC_EV_JOIN_REJECTED:
        fd_log(FD_LOG_INFO, "JOIN of 0x%04x rejected", addr);
        break;
    case FART_MAC_EV_STRANGER:
        st->strangers_dirty = true;
        break;
    case FART_MAC_EV_AUTH_PIN:
        pin_warn(st);
        break;
    case FART_MAC_EV_AUTH_FAIL:
        st->n_auth_fail++;
        st->last_auth_fail = addr;
        fd_log(FD_LOG_DEBUG, "control frame of 0x%04x did not pass the "
               "authentication policy", addr);
        break;
    default:
        break;
    }
}

/* The MAC asks for a signature or a check; the keys are here. */
static int cb_sign(void *user, const uint8_t *msg, size_t len,
                   uint8_t sig[FART_AUTH_SIG_LEN])
{
    struct fd_station *st = user;

    if (!st->have_key)
        return -1;
    fart_sign(&st->key, msg, len, sig);
    return 0;
}

static int cb_verify(void *user, const uint8_t key_id[FART_AUTH_KEYID_LEN],
                     const uint8_t *msg, size_t len,
                     const uint8_t sig[FART_AUTH_SIG_LEN],
                     struct fart_mac_key_info *info)
{
    struct fd_station *st = user;
    const struct fart_known_key *k = fart_keydb_find_id(&st->keydb, key_id);

    /* A key that was only heard is not a known key: nobody confirmed
     * that it belongs to its callsign. */
    if (!k || (k->flags & FART_KEY_FLAG_HEARD))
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

static int cb_verify_pub(void *user, const uint8_t pub[FART_AUTH_PUBKEY_LEN],
                         const uint8_t *msg, size_t len,
                         const uint8_t sig[FART_AUTH_SIG_LEN])
{
    (void)user;
    return fart_verify(pub, msg, len, sig);
}

static bool cb_heard_key(void *user, const uint8_t key_id[FART_AUTH_KEYID_LEN],
                         uint8_t pub[FART_AUTH_PUBKEY_LEN])
{
    struct fd_station *st = user;
    const struct fart_known_key *k = fart_keydb_find_id(&st->keydb, key_id);

    if (!k || !(k->flags & FART_KEY_FLAG_HEARD))
        return false;
    memcpy(pub, k->pub, FART_AUTH_PUBKEY_LEN);
    return true;
}

static bool cb_callsign_has_key(void *user, const char *callsign)
{
    struct fd_station *st = user;
    return fart_keydb_has_callsign(&st->keydb, callsign);
}

static void cb_random(void *user, uint8_t *buf, size_t len)
{
    (void)user;
    if (fart_random(buf, len) != 0) {
        /* no random bytes: a challenge must never be predictable */
        fd_log(FD_LOG_ERROR, "no random bytes from the system: stop");
        fd_stop = 1;
        memset(buf, 0, len);
    }
}

/* [mac] ack_filter: plain IP only. A datagram with FART-HC or in a relay
 * frame does not start with an IP header. */
static bool cb_replaces(void *user, uint8_t pt, const uint8_t *msdu, size_t len,
                        const uint8_t *old, size_t old_len, bool *flow)
{
    (void)user;
    *flow = false;
    return (pt == FART_PT_IPV4 || pt == FART_PT_IPV6) &&
           fart_qos_ack_replaces(msdu, len, old, old_len, flow);
}

static const struct fart_mac_ops mac_ops = {
    .airtime = cb_airtime,
    .airtime_profile = cb_airtime_profile,
    .transmit_profile = cb_transmit_profile,
    .transmit = cb_transmit,
    .deliver = cb_deliver,
    .neighbour = cb_neighbour,
    .event = cb_event,
    .sign = cb_sign,
    .verify = cb_verify,
    .verify_pub = cb_verify_pub,
    .heard_key = cb_heard_key,
    .callsign_has_key = cb_callsign_has_key,
    .random = cb_random,
    .replaces = cb_replaces,
};

/* ------------------------------------------------ hotspot and client */

static uint32_t ip_be(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 |
           p[3];
}

static void set_own_ip(struct fd_station *st, uint32_t ip, uint8_t prefix)
{
    if ((prefix ? ip : 0) != st->own_ip)
        st->own_ip_since = st->now;
    st->own_ip = prefix ? ip : 0;
    st->own_prefix = prefix;
    st->bcast_ip = prefix && prefix < 32 ? ip | ~(~0u << (32 - prefix)) : 0;
}

/* Put the IPv4 address on the interface, or take it off (prefix 0). */
static int if_set_addr(struct fd_station *st, uint32_t ip, uint8_t prefix)
{
    struct ifreq ifr;
    struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    const char *what = "socket";

    if (s < 0)
        goto fail;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, IFNAMSIZ, "%s", st->cfg.tun_name);
    sin->sin_family = AF_INET;
    what = "set address";
    sin->sin_addr.s_addr = prefix ? htonl(ip) : 0; /* 0.0.0.0 removes it */
    if (ioctl(s, SIOCSIFADDR, &ifr) < 0)
        goto fail;
    if (prefix) {
        what = "set netmask";
        sin->sin_addr.s_addr = htonl(prefix >= 32 ? ~0u
                                                  : ~0u << (32 - prefix));
        if (ioctl(s, SIOCSIFNETMASK, &ifr) < 0)
            goto fail;
    }
    close(s);
    st->if_has_addr = prefix != 0;
    return 0;
fail:
    fd_log(FD_LOG_ERROR, "%s: %s: %s", st->cfg.tun_name, what,
           strerror(errno));
    if (s >= 0)
        close(s);
    return -1;
}

void fd_station_set_ipv4(struct fd_station *st, uint32_t ip, uint8_t prefix)
{
    uint8_t b[4] = { (uint8_t)(ip >> 24), (uint8_t)(ip >> 16),
                     (uint8_t)(ip >> 8), (uint8_t)ip };
    char s[32];

    if (ip == st->own_ip && prefix == st->own_prefix)
        return;
    /* the neighbours map the old address to this node: forget it there
     * when they hear the new one, and here now */
    set_own_ip(st, ip, prefix);
    memcpy(st->cfg.ipv4, b, 4);
    st->cfg.ipv4_prefix = prefix;
    fart_mac_set_ipv4(st->mac, prefix ? b : NULL, prefix);
    if (st->tun_fd >= 0 && st->cfg.configure_if) {
        if_set_addr(st, ip, prefix);
        /* The kernel drops the routes of the interface with its old
         * address: put the routes of "route add" back. */
        for (size_t i = 0; i < st->ipmap.n; i++)
            if (st->ipmap.e[i].is_route)
                if_route4(st, true, st->ipmap.e[i].ipv4, st->ipmap.e[i].len);
    }
    ip_str(ip, s, sizeof(s));
    fd_log(FD_LOG_INFO, "net: %s is now %s/%u", st->cfg.tun_name, s, prefix);
}

/* Add one IPv4 route through the gateway of the hotspot, with the metric
 * of [client] route_metric. The kernel removes the route when the address
 * leaves the interface. */
static void if_add_route(struct fd_station *st, const struct fd_route *r,
                         uint32_t gw)
{
    struct rtentry rt;
    struct sockaddr_in *sin;
    char dev[IFNAMSIZ], a[32], g[32];
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);

    memset(&rt, 0, sizeof(rt));
    snprintf(dev, sizeof(dev), "%s", st->cfg.tun_name);
    sin = (struct sockaddr_in *)&rt.rt_dst;
    sin->sin_family = AF_INET;
    sin->sin_addr.s_addr = htonl(r->net);
    sin = (struct sockaddr_in *)&rt.rt_genmask;
    sin->sin_family = AF_INET;
    sin->sin_addr.s_addr = htonl(r->prefix ? ~0u << (32 - r->prefix) : 0);
    sin = (struct sockaddr_in *)&rt.rt_gateway;
    sin->sin_family = AF_INET;
    sin->sin_addr.s_addr = htonl(gw);
    rt.rt_flags = RTF_UP | RTF_GATEWAY;
    /* the kernel stores rt_metric - 1 */
    rt.rt_metric = (short)(st->cfg.route_metric + 1);
    rt.rt_dev = dev;
    ip_str(r->net, a, sizeof(a));
    ip_str(gw, g, sizeof(g));
    if (s < 0 || (ioctl(s, SIOCADDRT, &rt) < 0 && errno != EEXIST))
        fd_log(FD_LOG_ERROR, "%s: route %s/%u via %s metric %u: %s",
               st->cfg.tun_name, a, r->prefix, g, st->cfg.route_metric,
               strerror(errno));
    else
        fd_log(FD_LOG_INFO, "%s: route %s/%u via %s metric %u",
               st->cfg.tun_name, a, r->prefix, g, st->cfg.route_metric);
    if (s >= 0)
        close(s);
}

/* The IPv6 addresses of radio0 follow the node address and the radio
 * prefix: fe80::ff:fe00:NNNN/64 and PREFIX::ff:fe00:NNNN/64. */
static void ip6_apply(struct fd_station *st)
{
    static const uint8_t llp[8] = { 0xfe, 0x80, 0, 0, 0, 0, 0, 0 };
    fart_addr_t node = fart_mac_get_addr(st->mac);
    uint8_t ll[16], gl[16];

    st->ip6_dirty = false;
    if (!st->ip6_on || st->tun_fd < 0 || !st->cfg.configure_if ||
        node == FART_ADDR_NONE)
        return;
    fart_ip6_from_node(llp, node, ll);
    if (st->ip6_ll_set && memcmp(ll, st->ip6_ll, 16)) {
        fd_if6_addr(st, false, st->ip6_ll, 64);
        st->ip6_ll_set = false;
    }
    if (!st->ip6_ll_set && fd_if6_addr(st, true, ll, 64) == 0) {
        memcpy(st->ip6_ll, ll, 16);
        st->ip6_ll_set = true;
    }
    if (st->has_prefix6)
        fart_ip6_from_node(st->prefix6, node, gl);
    if (st->ip6_gl_set && (!st->has_prefix6 || memcmp(gl, st->ip6_gl, 16))) {
        fd_if6_addr(st, false, st->ip6_gl, 64);
        st->ip6_gl_set = false;
    }
    if (st->has_prefix6 && !st->ip6_gl_set &&
        fd_if6_addr(st, true, gl, 64) == 0) {
        memcpy(st->ip6_gl, gl, 16);
        st->ip6_gl_set = true;
    }
    if (st->ula_on && !st->ula_set) {
        /* The address of the callsign: PREFIX::1. It does not follow the
         * node address. What nobody has in the /48 gets "no route", so a
         * datagram for it does not go to the default route and back. */
        uint8_t self[16];

        fart_ula_subnet(st->ula, FART_ULA_SUBNET_SELF, 1, self);
        if (fd_if6_addr(st, true, self, 128) == 0) {
            /* Two instances of fartd with one callsign on one host have
             * the same /48. Each has its own route, with a metric from
             * the name of its interface (unique on the host, the same
             * after a restart), so that the first one to end does not
             * remove the route of the other. */
            uint32_t h = 2166136261u;          /* FNV-1a */

            for (const char *c = st->cfg.tun_name; *c; c++)
                h = (h ^ (uint8_t)*c) * 16777619u;
            st->ula_metric = 1024u + (h & 0x3FFu);
            fd_if6_route_dev("lo", true, st->ula, FART_ULA_LEN, NULL,
                             st->ula_metric, true);
            st->ula_set = true;
        }
    }
}

/* Client: the prefix that the hotspot gave to the network behind this
 * station. Its first /64 is the prefix of the LAN. The rest of it has
 * no route (a datagram for it must not go back to the hotspot). */
static void deleg_apply(struct fd_station *st, const struct fart_mac_assoc *a,
                        bool on)
{
    bool want = on && a->has_ipv6 && a->ipv6_len >= 8 && a->ipv6_len <= 64;
    bool kernel = st->tun_fd >= 0 && st->cfg.configure_if;
    uint8_t net[16] = { 0 };

    if (want)
        for (unsigned b = 0; b < a->ipv6_len; b++)
            net[b / 8] |= a->ipv6[b / 8] & (0x80u >> (b % 8));
    if (st->deleg_set &&
        (!want || st->deleg_len != a->ipv6_len || memcmp(st->deleg, net, 16))) {
        if (kernel)
            fd_if6_route_dev("lo", false, st->deleg, st->deleg_len, NULL,
                             1024, true);
        st->deleg_set = false;
    }
    if (!want) {
        fd_lan6_prefix(st, FD_LAN6_DELEGATED, NULL, 0, 0);
        return;
    }
    if (!st->deleg_set) {
        memcpy(st->deleg, net, 16);
        st->deleg_len = a->ipv6_len;
        st->deleg_set = true;
        if (kernel)
            fd_if6_route_dev("lo", true, net, a->ipv6_len, NULL, 1024, true);
    }
    /* The hosts prefer the prefix for one lease time and keep it for
     * two. Every advertisement of an associated station renews both, so
     * they only run down when the association is gone. */
    fd_lan6_prefix(st, FD_LAN6_DELEGATED, net, 2u * a->lease_s, a->lease_s);
}

/* Client: what is reached through the hotspot without a rule of its
 * own: the unique local prefixes of stations that this one does not
 * hear, and the pool of the hotspot (the networks of the other
 * clients). */
static void gw_routes(struct fd_station *st, const struct fart_mac_assoc *a,
                      bool on)
{
    static const uint8_t ula_all[16] = { 0xfc };
    bool kernel = st->tun_fd >= 0 && st->cfg.configure_if;
    uint8_t pool[16] = { 0 };
    uint8_t pool_len = 0;

    if (on && a->has_ipv6 && a->ipv6_net_len && a->ipv6_net_len <= a->ipv6_len) {
        pool_len = a->ipv6_net_len;
        for (unsigned b = 0; b < pool_len; b++)
            pool[b / 8] |= a->ipv6[b / 8] & (0x80u >> (b % 8));
    }
    if (st->pool6_len && (pool_len != st->pool6_len ||
                          memcmp(pool, st->pool6, 16))) {
        if (kernel && st->ula_gw_set)
            fd_if6_route(st, false, st->pool6, st->pool6_len, st->ip6_gw_ll);
        st->pool6_len = 0;
    }
    if (st->ula_gw_set && !on) {
        if (kernel && st->ula_on)
            fd_if6_route(st, false, ula_all, 7, st->ip6_gw_ll);
        st->ula_gw_set = false;
    }
    if (!on)
        return;
    if (!st->ula_gw_set) {
        if (kernel && st->ula_on)
            fd_if6_route(st, true, ula_all, 7, st->ip6_gw_ll);
        st->ula_gw_set = true;
    }
    if (pool_len && !st->pool6_len) {
        memcpy(st->pool6, pool, 16);
        st->pool6_len = pool_len;
        if (kernel)
            fd_if6_route(st, true, pool, pool_len, st->ip6_gw_ll);
    }
}

/* Client: the IPv6 routes through the hotspot ([client] route), with
 * the metric of [client] route_metric (the kernel makes 1024 of 0, so 0
 * gives 1, the first place). */
static void ip6_routes(struct fd_station *st, bool add)
{
    unsigned metric = st->cfg.route_metric ? st->cfg.route_metric : 1u;

    if (st->tun_fd < 0 || !st->cfg.configure_if || add == st->ip6_routes_set)
        return;
    for (unsigned i = 0; i < st->cfg.nroutes; i++)
        if (st->cfg.route[i].v6)
            fd_if6_route_dev(st->cfg.tun_name, add, st->cfg.route[i].net6,
                             st->cfg.route[i].prefix, st->ip6_gw_ll, metric,
                             false);
    st->ip6_routes_set = add;
}

/* Client: the IPv6 part of the association. The hotspot gives a prefix
 * to the client (for a network behind it) and, in the same TLV, the
 * length of its pool: the sub-prefix 0 of the pool, as a /64, is the
 * prefix of the radio link. */
static void assoc_apply6(struct fd_station *st, const struct fart_mac_assoc *a)
{
    static const uint8_t llp[8] = { 0xfe, 0x80, 0, 0, 0, 0, 0, 0 };
    bool on = a->state == FART_ASSOC_ASSOCIATED;

    bool def6 = false;

    if (!st->ip6_on)
        return;
    ip6_routes(st, false);
    if (!on)
        gw_routes(st, a, false); /* while the old gateway is known */
    st->has_prefix6 = st->cfg.ipv6_has_prefix;
    memcpy(st->prefix6, st->cfg.ipv6_prefix, 8);
    st->ip6_gw = st->cfg.ipv6_gateway;
    if (on) {
        st->ip6_gw = a->hotspot;
        fart_ip6_from_node(llp, a->hotspot, st->ip6_gw_ll);
        if (a->has_ipv6 && a->ipv6_net_len && a->ipv6_net_len <= 64) {
            memset(st->prefix6, 0, 8);
            for (unsigned b = 0; b < a->ipv6_net_len; b++)
                st->prefix6[b / 8] |= a->ipv6[b / 8] & (0x80u >> (b % 8));
            st->has_prefix6 = true;
        }
    }
    ip6_apply(st);
    if (on)
        ip6_routes(st, true);
    gw_routes(st, a, on);
    deleg_apply(st, a, on);
    /* the hosts of the LAN get a default route when this station has
     * one through the hotspot */
    for (unsigned i = 0; i < st->cfg.nroutes; i++)
        if (st->cfg.route[i].v6 && st->cfg.route[i].prefix == 0)
            def6 = true;
    fd_lan6_default(st, on && st->deleg_set && def6);
    fd_lan6_route(st, st->pool6, on ? st->pool6_len : 0);
}

/* Client: the interface of the host other than the radio interface
 * whose IPv4 subnet overlaps ip/prefix, or NULL. The hotspot gives the
 * subnet, and on the radio interface it would take the addresses of a
 * wired network of the host (the longer prefix wins in the kernel). */
static const char *ip4_taken(const struct fd_station *st, uint32_t ip,
                             uint8_t prefix, char *name, size_t len)
{
    struct ifaddrs *ifa, *i;
    const char *hit = NULL;

    if (getifaddrs(&ifa) != 0)
        return NULL;
    for (i = ifa; i && !hit; i = i->ifa_next) {
        const struct sockaddr_in *a = (const void *)i->ifa_addr;
        const struct sockaddr_in *m = (const void *)i->ifa_netmask;
        uint32_t mask;
        uint8_t l = 0;

        if (!a || !m || a->sin_family != AF_INET ||
            !strcmp(i->ifa_name, st->cfg.tun_name))
            continue;
        for (mask = ntohl(m->sin_addr.s_addr); mask & 0x80000000u;
             mask <<= 1)
            l++;
        if (fd_ip4_overlap(ip, prefix, ntohl(a->sin_addr.s_addr), l)) {
            snprintf(name, len, "%s", i->ifa_name);
            hit = name;
        }
    }
    freeifaddrs(ifa);
    return hit;
}

/* Client: the association changed. Take the addresses of the ACCEPT
 * into the interface and the IPv4 map, or give them back. */
static void assoc_apply(struct fd_station *st)
{
    struct fart_mac_assoc a;
    char ip[32], gw[32], ifn[IFNAMSIZ];

    st->assoc_dirty = false;
    fart_mac_get_assoc(st->mac, &a);
    if (a.state != FART_ASSOC_ASSOCIATED) {
        if (st->cfg.join_request & FART_REQ_IPV4) {
            set_own_ip(st, 0, 0);
            if (st->if_has_addr)
                if_set_addr(st, 0, 0);
        }
        st->gw_ip = 0;
        st->gw_addr = FART_ADDR_NONE;
        assoc_apply6(st, &a);
        return;
    }
    st->gw_addr = a.hotspot;
    st->gw_ip = a.has_gateway ? ip_be(a.gateway) : 0;
    if (a.has_ipv4 && st->tun_fd >= 0 && st->cfg.configure_if &&
        ip4_taken(st, ip_be(a.ipv4), a.ipv4_prefix, ifn, sizeof(ifn))) {
        ip_str(ip_be(a.ipv4), ip, sizeof(ip));
        fd_log(FD_LOG_WARN, "hotspot 0x%04x (%s) gave us %s/%u, which "
               "overlaps the network of %s: no IPv4 address", a.hotspot,
               a.hotspot_callsign, ip, a.ipv4_prefix, ifn);
        st->c.accept_overlap++;
        a.has_ipv4 = false;
        st->gw_ip = 0;
        set_own_ip(st, 0, 0);
        if (st->if_has_addr)
            if_set_addr(st, 0, 0);
    }
    if (a.has_ipv4) {
        uint32_t own = ip_be(a.ipv4);

        set_own_ip(st, own, a.ipv4_prefix);
        ip_str(own, ip, sizeof(ip));
        ip_str(st->gw_ip, gw, sizeof(gw));
        fd_log(FD_LOG_INFO, "hotspot 0x%04x (%s, network '%s') gave us "
               "%s/%u, gateway %s, lease %u s", a.hotspot, a.hotspot_callsign,
               a.net_name, ip, a.ipv4_prefix, st->gw_ip ? gw : "none",
               a.lease_s);
        /* The gateway is the word of the hotspot. Only a hotspot that
         * is not verified can not take the address of a verified
         * station with it: anybody can forge its ACCEPT. */
        if (st->gw_ip) {
            fart_addr_t had = fart_ipmap_lookup(&st->ipmap, st->gw_ip, 0);

            if (had != FART_ADDR_NONE && had != a.hotspot &&
                fart_mac_pinned(st->mac, had) &&
                !fart_mac_pinned(st->mac, a.hotspot)) {
                fd_log(FD_LOG_WARN, "the gateway %s of the hotspot 0x%04x is "
                       "the address of the verified station 0x%04x: not "
                       "used", gw, a.hotspot, had);
                st->gw_ip = 0;
            } else {
                fart_ipmap_set(&st->ipmap, st->gw_ip, a.hotspot, 0);
            }
        }
        if (st->tun_fd >= 0 && st->cfg.configure_if &&
            if_set_addr(st, own, a.ipv4_prefix) == 0 && st->gw_ip)
            for (unsigned i = 0; i < st->cfg.nroutes; i++)
                if (!st->cfg.route[i].v6)
                    if_add_route(st, &st->cfg.route[i], st->gw_ip);
    } else {
        fd_log(FD_LOG_INFO, "associated with hotspot 0x%04x (%s), lease "
               "%u s, no IPv4 address", a.hotspot, a.hotspot_callsign,
               a.lease_s);
    }
    if (a.has_ipv6) {
        char p6[INET6_ADDRSTRLEN] = "";
        inet_ntop(AF_INET6, a.ipv6, p6, sizeof(p6));
        /* The prefix of the client is for the network behind it ([lan]),
         * not for radio0. */
        fd_log(FD_LOG_INFO, "IPv6 prefix %s/%u for the network of this "
               "station, pool /%u", p6, a.ipv6_len, a.ipv6_net_len);
    }
    assoc_apply6(st, &a);
    if (a.has_ipn)
        fd_log(FD_LOG_INFO, "DTN node ipn:%llu.0",
               (unsigned long long)a.ipn);
    if (a.dtn_eid[0])
        fd_log(FD_LOG_INFO, "DTN node %s", a.dtn_eid);
}

/* Hotspot: the client table changed. The IPv4 map gets the addresses
 * that the hotspot gave out. */
static void clients_apply(struct fd_station *st)
{
    struct fart_mac_client cl[FART_MAC_CLIENTS_MAX];
    size_t n = fart_mac_get_clients(st->mac, cl, FART_MAC_CLIENTS_MAX);

    st->clients_dirty = false;
    for (size_t i = 0; i < n; i++) {
        if (!cl[i].active)
            continue;
        if (cl[i].has_ipv4) {
            struct fd_nb *nb = nb_find(st, cl[i].addr, true);

            fart_ipmap_set(&st->ipmap, ip_be(cl[i].ipv4), cl[i].addr, 0);
            /* FART-HC: the client leaves this source address out one HELLO
             * interval after it got it. When that HELLO is lost the hotspot
             * still knows the address from the lease. */
            if (nb)
                nb->ipv4 = ip_be(cl[i].ipv4);
        }
        /* the prefix of the client: its network goes through it */
        if (cl[i].has_ipv6 && st->ip6_on)
            fart_ip6map_set(&st->ip6map, cl[i].ipv6, cl[i].ipv6_len,
                            cl[i].addr, 0);
        /* and the prefix of its callsign, before its first HELLO */
        ula_learn(st, cl[i].addr, cl[i].callsign, strlen(cl[i].callsign));
    }
}

/* The radio prefix of a hotspot: the sub-prefix 0 of its pool, as a /64. */
static void pool_radio_prefix(struct fd_station *st)
{
    const struct fd_config *cfg = &st->cfg;

    st->has_prefix6 = cfg->ipv6_has_prefix;
    memcpy(st->prefix6, cfg->ipv6_prefix, 8);
    if (cfg->role == FART_MAC_ROLE_HOTSPOT && cfg->pool_ipv6_client_len &&
        cfg->pool_ipv6_len <= 64 && st->ip6_on) {
        memset(st->prefix6, 0, 8);
        for (unsigned b = 0; b < cfg->pool_ipv6_len; b++)
            st->prefix6[b / 8] |= cfg->pool_ipv6[b / 8] & (0x80u >> (b % 8));
        st->has_prefix6 = true;
    }
}

int fd_pool6_set(struct fd_station *st, const char *prefix, unsigned client_len,
                 char *err, size_t errlen)
{
    struct fart_mac_client cl[FART_MAC_CLIENTS_MAX];
    struct fd_config *cfg = &st->cfg;
    bool kernel = st->tun_fd >= 0 && cfg->configure_if;
    uint8_t net[16] = { 0 }, len = 0;
    size_t n;

    if (cfg->role != FART_MAC_ROLE_HOTSPOT || !st->ip6_on) {
        snprintf(err, errlen, "only on a hotspot with IPv6");
        return -1;
    }
    if (prefix) {
        if (fd_parse_ipv6_net(prefix, net, &len) < 0 ||
            len < FART_MAC_POOL_IPV6_LEN_MIN || len > 64 ||
            client_len <= len || client_len < FART_MAC_POOL_IPV6_CLIENT_MIN ||
            client_len > 64 || net[0] == 0x00 || net[0] == 0xff ||
            (net[0] == 0xfe && (net[1] & 0xc0) == 0x80)) {
            snprintf(err, errlen, "expected PREFIX/LEN with LEN 32..64 and a "
                     "client length above LEN, 48..64");
            return -1;
        }
        for (unsigned i = len; i < 128; i++)
            net[i / 8] &= (uint8_t)~(0x80u >> (i % 8));
    } else {
        client_len = 0;
    }
    if (cfg->pool_ipv6_client_len == client_len &&
        (!client_len || (cfg->pool_ipv6_len == len &&
                         !memcmp(cfg->pool_ipv6, net, 16))))
        return 0; /* no change: the clients stay as they are */
    /* the old pool: the prefixes of the clients and the route */
    n = fart_mac_get_clients(st->mac, cl, FART_MAC_CLIENTS_MAX);
    for (size_t i = 0; i < n && i < FART_MAC_CLIENTS_MAX; i++)
        if (cl[i].has_ipv6)
            fart_ip6map_del_prefix(&st->ip6map, cl[i].ipv6, cl[i].ipv6_len);
    if (kernel && cfg->pool_ipv6_client_len)
        fd_if6_route(st, false, cfg->pool_ipv6, cfg->pool_ipv6_len, NULL);
    if (fart_mac_set_pool6(st->mac, net, len, (uint8_t)client_len) != 0) {
        snprintf(err, errlen, "the MAC refused the pool");
        return -1;
    }
    memcpy(cfg->pool_ipv6, net, 16);
    cfg->pool_ipv6_len = len;
    cfg->pool_ipv6_client_len = (uint8_t)client_len;
    pool_radio_prefix(st);
    ip6_apply(st);
    if (kernel && client_len)
        fd_if6_route(st, true, net, len, NULL);
    fd_lan6_route(st, net, client_len ? len : 0);
    clients_apply(st);
    if (client_len)
        fd_log(FD_LOG_INFO, "hotspot: IPv6 pool %s, client prefixes /%u; the "
               "clients join again", prefix, client_len);
    else
        fd_log(FD_LOG_INFO, "hotspot: no IPv6 pool; the clients join again");
    return 0;
}

/* The wired network: open it and give it the prefixes that do not
 * depend on a hotspot. An interface that is not there yet (a USB network
 * that comes up later) does not stop the station: the block loop tries
 * again. */
#define LAN_RETRY_MS 5000.0
static void lan_start(struct fd_station *st)
{
    const struct fd_config *cfg = &st->cfg;
    uint8_t net[16];

    if (st->lan.on || !cfg->lan_if[0] || !st->ip6_on)
        return;
    st->lan_retry_ms = fd_mono_ms() + LAN_RETRY_MS;
    if (fd_lan6_open(st) != 0 || !st->lan.on)
        return;
    if (st->ula_on) {
        fart_ula_subnet(st->ula, cfg->lan_ula_subnet, 0, net);
        fd_lan6_prefix(st, FD_LAN6_ULA, net, LAN_VALID_S, LAN_PREFERRED_S);
    }
    if (cfg->lan_has_prefix)
        fd_lan6_prefix(st, FD_LAN6_STATIC, cfg->lan_prefix, LAN_VALID_S,
                       LAN_PREFERRED_S);
    if (cfg->role == FART_MAC_ROLE_HOTSPOT && cfg->pool_ipv6_client_len)
        fd_lan6_route(st, cfg->pool_ipv6, cfg->pool_ipv6_len);
    fd_lan6_default(st, false);
    /* a client that is associated already: its delegated prefix */
    if (cfg->role == FART_MAC_ROLE_CLIENT && st->mac)
        st->assoc_dirty = true;
}

/* ---------------------------------------------------------- IP adapter */

/* The MAC may transmit when no inhibit is active. After "tx off" the
 * operator switch is off, but the LEAVE frames of a client still go out
 * (fd_station_leave_step()). */
void fd_station_tx_gate(struct fd_station *st)
{
    fart_mac_set_tx_enable(st->mac, (st->tx_enable || st->leave_until) &&
                                    !st->idle_inhibit && !st->temp_inhibit &&
                                    !st->scan_on);
}

const char *fd_station_tx_inhibit_reason(const struct fd_station *st)
{
    return st->scan_on ? "scan" : !st->tx_enable ? "operator" :
           st->temp_inhibit ? "temp" : st->idle_inhibit ? "idle" : "none";
}

static void activity(struct fd_station *st)
{
    st->last_activity = st->now;
    if (st->idle_inhibit) {
        st->idle_inhibit = false;
        fd_station_tx_gate(st);
        fd_log(FD_LOG_INFO, "local traffic: transmitter enabled again");
    }
}

/*
 * "tx off" of an associated client: the hotspot hears a LEAVE and ends
 * the lease at once, and does not keep the client until the lease runs
 * out. The MAC sends the LEAVE frames ahead of everything else; the
 * transmitter stays enabled for them, and only for them, until the last
 * copy has left or fart_mac_leave_time_us() is over (never longer than
 * the time limit of a stop), then it goes off. The command answers at
 * once and status.tx_enable is 0 from then on; status.tx_leaving is 1
 * while the LEAVE frames are on their way.
 */
static void leave_start(struct fd_station *st)
{
    uint32_t us;

    if (!st->tx_enable || st->idle_inhibit || st->temp_inhibit ||
        st->scan_on || st->leave_until || fart_mac_leave(st->mac) != 0)
        return;
    us = fart_mac_leave_time_us(st->mac);
    if (us == 0 || us > SHUTDOWN_MS * 1000u)
        us = SHUTDOWN_MS * 1000u;
    st->leave_until = st->now + (fart_sample_t)st->clk_rate * us / 1000000u;
    st->leave_t0 = st->now;
    fd_log(FD_LOG_INFO, "transmitter off: LEAVE to the hotspot first, at "
           "most %u ms", (us + 999u) / 1000u);
}

static void leave_finish(struct fd_station *st, bool sent)
{
    st->leave_until = 0;
    fart_mac_leave_end(st->mac);
    fd_station_tx_gate(st);
    if (sent)
        st->c.leave_sent++;
    else
        st->c.leave_cut++;
}

void fd_station_leave_step(struct fd_station *st)
{
    bool sent;

    if (!st->leave_until)
        return;
    /* a burst on its way out ends first, as at a stop */
    if (st->burst_active || st->tx_done_pending || st->tx_done_wait)
        return;
    sent = !fart_mac_leaving(st->mac);
    if (!sent && st->now < st->leave_until)
        return;
    leave_finish(st, sent);
    if (sent)
        fd_log(FD_LOG_INFO, "LEAVE sent in %.0f ms: transmitter off",
               (double)(st->now - st->leave_t0) * 1e3 / st->clk_rate);
    else
        fd_log(FD_LOG_WARN, "LEAVE not sent within %.0f ms: transmitter "
               "off", (double)(st->now - st->leave_t0) * 1e3 / st->clk_rate);
}

void fd_station_set_tx_enable(struct fd_station *st, bool on)
{
    if (on && st->leave_until) {
        /* on again before the last copy left: no late copy may end
         * the next association */
        leave_finish(st, false);
        fd_log(FD_LOG_INFO, "transmitter on again: the rest of the LEAVE "
               "is not sent");
    }
    if (!on)
        leave_start(st);
    st->tx_enable = on;
    st->idle_inhibit = false;
    st->last_activity = st->now;
    fd_station_tx_gate(st);
    fd_log(FD_LOG_INFO, "transmitter %s by the operator%s", on ? "enabled" :
           "inhibited", on && st->temp_inhibit ?
           " (still inhibited: CPU temperature)" : "");
}

/* ------------------------------------------------ CPU temperature */

#define TEMP_PERIOD_MS  1000u
#define TEMP_HYST_C     5.0

/* The sysfs file of the CPU temperature: the configured one, or the
 * thermal zone of type "cpu-thermal". Empty: this machine has none. */
static void temp_find(struct fd_station *st)
{
    st->cpu_temp_c = NAN;
    st->cpu_temp_path[0] = '\0';
    if (st->cfg.cpu_temp_path[0]) {
        snprintf(st->cpu_temp_path, sizeof(st->cpu_temp_path), "%s",
                 st->cfg.cpu_temp_path);
        return;
    }
    for (int z = 0; z < 16; z++) {
        char path[96], type[32] = "";
        FILE *f;

        snprintf(path, sizeof(path), "/sys/class/thermal/thermal_zone%d/type",
                 z);
        f = fopen(path, "r");
        if (!f)
            break;
        if (fscanf(f, "%31s", type) != 1)
            type[0] = '\0';
        fclose(f);
        if (!strcmp(type, "cpu-thermal")) {
            snprintf(st->cpu_temp_path, sizeof(st->cpu_temp_path),
                     "/sys/class/thermal/thermal_zone%d/temp", z);
            return;
        }
    }
}

/* Read the CPU temperature once per second. Above max_cpu_temp_c the
 * transmitter is inhibited; it comes back TEMP_HYST_C below the limit.
 * A sensor that cannot be read does not inhibit. */
static void temp_step(struct fd_station *st)
{
    FILE *f;
    long milli;
    double limit = st->cfg.max_cpu_temp_c;

    if (!st->cpu_temp_path[0] || st->now < st->temp_next)
        return;
    st->temp_next = st->now + (fart_sample_t)st->clk_rate *
                    TEMP_PERIOD_MS / 1000u;
    f = fopen(st->cpu_temp_path, "r");
    if (!f || fscanf(f, "%ld", &milli) != 1) {
        st->cpu_temp_c = NAN;
        if (f)
            fclose(f);
        return;
    }
    fclose(f);
    st->cpu_temp_c = milli / 1000.0;
    if (limit <= 0)
        return;
    if (!st->temp_inhibit && st->cpu_temp_c > limit) {
        st->temp_inhibit = true;
        st->c.temp_inhibits++;
        fd_station_tx_gate(st);
        fd_log(FD_LOG_WARN, "CPU temperature %.1f C is above %.0f C: "
               "transmitter inhibited", st->cpu_temp_c, limit);
    } else if (st->temp_inhibit && st->cpu_temp_c <= limit - TEMP_HYST_C) {
        st->temp_inhibit = false;
        fd_station_tx_gate(st);
        fd_log(FD_LOG_INFO, "CPU temperature %.1f C: transmitter enabled "
               "again", st->cpu_temp_c);
    }
}

#define OVERRUN_CHECK_MS 1000.0
#define OVERRUN_LOG_MS   10000.0

/* The fault "overrun" of the backend (alsa: RX blocks that the radio
 * dropped because this thread did not take them in time) once per
 * second, and a warning when it grew, at most one in OVERRUN_LOG_MS. */
static void overrun_step(struct fd_station *st)
{
    const struct fd_backend *bk;
    struct fd_fault f[FD_FAULTS_MAX];
    double now = fd_mono_ms();
    unsigned n;

    if (now < st->overrun_next_ms)
        return;
    st->overrun_next_ms = now + OVERRUN_CHECK_MS;
    bk = fd_backend_find(st->cfg.backend);
    if (!bk || !bk->faults || !st->radio)
        return;
    n = bk->faults(st->radio, f, FD_FAULTS_MAX);
    for (unsigned k = 0; k < n; k++) {
        if (strcmp(f[k].name, "overrun") != 0)
            continue;
        if (f[k].n < st->overruns_logged) {
            /* a new stream counts from 0 */
            st->overruns_logged = f[k].n;
        } else if (f[k].n > st->overruns_logged &&
                   (!st->overrun_log_ms ||
                    now - st->overrun_log_ms >= OVERRUN_LOG_MS)) {
            fd_log(FD_LOG_WARN, "radio: the station was too slow, %llu "
                   "blocks dropped",
                   (unsigned long long)(f[k].n - st->overruns_logged));
            st->overruns_logged = f[k].n;
            st->overrun_log_ms = now;
        }
    }
}

/* Does a neighbour (or, for a broadcast, every neighbour) take FART-HC? */
static bool hc_wanted(struct fd_station *st, fart_addr_t dst)
{
    unsigned n = 0;

    if (!st->hc_on)
        return false;
    if (dst != FART_ADDR_BROADCAST) {
        const struct fd_nb *nb = nb_find(st, dst, false);
        return nb && (nb->caps & FART_CAP_HC);
    }
    for (unsigned i = 0; i < FD_NB_MAX; i++) {
        if (st->nb[i].addr == FART_ADDR_NONE)
            continue;
        if (!(st->nb[i].caps & FART_CAP_HC))
            return false;
        n++;
    }
    return n > 0;
}

/* Node address of an IPv4 datagram, or FART_ADDR_NONE (counted). */
static fart_addr_t route4(struct fd_station *st, const uint8_t *pkt, size_t n)
{
    uint32_t ip = fart_ipv4_dst(pkt, n);
    fart_addr_t dst;

    if (ip == 0) {
        st->c.drop_not_ip++;
        return FART_ADDR_NONE;
    }
    if ((ip >> 28) == 0xe) {
        st->c.drop_multicast++;
        return FART_ADDR_NONE;
    }
    dst = fart_ipmap_lookup(&st->ipmap, ip, st->bcast_ip);
    if (dst == FART_ADDR_NONE && st->gw_addr != FART_ADDR_NONE &&
        st->gw_ip && st->own_prefix &&
        ((ip ^ st->own_ip) >> (32 - st->own_prefix)) != 0) {
        /* not on the radio subnet: the hotspot is the gateway */
        dst = st->gw_addr;
        st->c.via_gateway++;
    }
    if (dst == FART_ADDR_NONE) {
        st->c.drop_no_route++;
        if (fd_log_level >= FD_LOG_DEBUG) {
            char buf[32];
            ip_str(ip, buf, sizeof(buf));
            fd_log(FD_LOG_DEBUG, "no node address for %s: dropped", buf);
        }
    }
    return dst;
}

/* Node address of an IPv6 datagram, or FART_ADDR_NONE (counted). */
static fart_addr_t route6(struct fd_station *st, const uint8_t *pkt, size_t n)
{
    uint8_t a[16];
    fart_addr_t dst = FART_ADDR_NONE;

    if (!st->ip6_on || fart_ipv6_dst(pkt, n, a) != 0) {
        st->c.drop_not_ip++;
        return FART_ADDR_NONE;
    }
    if (fart_ip6_is_nd(pkt, n)) {
        if (st->cfg.nd_filter) {
            st->c.drop_nd++;
            return FART_ADDR_NONE;
        }
        /* measurement only: what a radio link with neighbour discovery
         * would carry. Multicast goes out as a broadcast. */
        st->c.nd_passed++;
        if (a[0] == 0xff)
            return FART_ADDR_BROADCAST;
    }
    switch (fart_ip6_route(&st->ip6map, st->has_prefix6 ? st->prefix6 : NULL,
                           a, &dst)) {
    case FART_IP6_NODE:
        return dst;
    case FART_IP6_BROADCAST:
        return FART_ADDR_BROADCAST;
    case FART_IP6_MULTICAST:
        st->c.drop_multicast++;
        return FART_ADDR_NONE;
    case FART_IP6_UNKNOWN:
        break;
    }
    /* Not on the radio link. A link-local address that has no node
     * address in it has no gateway either. */
    if (!fart_ip6_is_linklocal(a) && st->ip6_gw != FART_ADDR_NONE) {
        st->c.via_gateway++;
        return st->ip6_gw;
    }
    st->c.drop_no_route++;
    if (fd_log_level >= FD_LOG_DEBUG) {
        char buf[INET6_ADDRSTRLEN];
        inet_ntop(AF_INET6, a, buf, sizeof(buf));
        fd_log(FD_LOG_DEBUG, "no node address for %s: dropped", buf);
    }
    return FART_ADDR_NONE;
}

/* Kernel -> radio. Without traffic classes it reads while the MAC has
 * room, so that the rest waits in the queue of the interface, where the
 * kernel can see it. With traffic classes ([mac] qos) it reads all that
 * is there (up to TUN_DRAIN_MAX per block): the queue is then in the
 * MAC, which serves the classes in order, runs CoDel on them and drops
 * a lower class for a higher one when it is full. A FIFO in the kernel
 * in front of it would hold a game datagram behind a TCP window. */
#define TUN_DRAIN_MAX 64

/* One datagram of the kernel, or of the traffic generator, on its way
 * to the radio: the node address of its destination, its traffic class
 * and FART-HC. */
static void ip_out(struct fd_station *st, const uint8_t *pkt, size_t len)
{
    uint8_t hc[FART_MAC_MSDU_MAX + 4];
    const uint8_t *msdu = pkt;
    bool v6 = pkt[0] >> 4 == 6;
    fart_addr_t dst;
    uint8_t pt;

    st->c.tun_rx_pkts++;
    st->c.tun_rx_bytes += len;
    if (v6)
        st->c.tun_rx_v6++;
    dst = v6 ? route6(st, pkt, len) : route4(st, pkt, len);
    if (dst == FART_ADDR_NONE)
        return;
    if (len > fart_mac_max_msdu(st->mac)) {
        st->c.drop_too_long++;
        return;
    }
    pt = v6 ? FART_PT_IPV6 : FART_PT_IPV4;
    unsigned cls = FART_MAC_CLASS_BEST_EFFORT;
    if (st->cfg.qos) {
        struct fart_mac_qos_info qi;

        fart_mac_qos_get(st->mac, &qi);
        cls = fart_qos_flows_class(&st->qos_flows, pkt, len,
                                   fd_station_ms(st), &qi);
    }
    if (hc_wanted(st, dst)) {
        const struct fd_nb *nb = nb_find(st, dst, false);
        struct fart_hc_ctx c;
        uint8_t hpt;
        size_t m;

        hc_ctx(st, &c);
        hc_ctx_peer(st, &c, nb, true);
        m = fart_hc_compress(&c, dst, nb ? nb->ipv4 : 0, pkt, len, hc,
                             sizeof(hc), &hpt);
        if (m) {
            st->c.hc_tx++;
            st->c.hc_tx_saved += len - m;
            msdu = hc;
            len = m;
            pt = hpt;
        } else {
            st->c.hc_tx_plain++;
        }
    }
    activity(st);
    st->c.tun_class[cls]++;
    if (fart_mac_send_class(st->mac, dst, pt, msdu, len, cls) != 0)
        st->c.drop_queue_full++;
}

static void tun_drain(struct fd_station *st)
{
    uint8_t pkt[FART_MAC_MSDU_MAX + 4];
    unsigned reads = 0;

    if (st->tun_fd < 0)
        return;
    while (st->cfg.qos ? reads++ < TUN_DRAIN_MAX
                       : fart_mac_queue_len(st->mac) < st->cfg.tun_backlog) {
        ssize_t n = read(st->tun_fd, pkt, sizeof(pkt));

        if (n <= 0)
            break;
        ip_out(st, pkt, (size_t)n);
    }
}

/* ----------------------------------------------------- test traffic */

void fd_station_set_traffic(struct fd_station *st, const struct fd_traffic *t)
{
    st->traffic = *t;
    st->traffic_sent = 0;
    st->traffic_next = (double)st->now;
}

/* Ones' complement sum of the Internet checksum (RFC 1071). */
static uint32_t csum_add(uint32_t sum, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i + 1 < n; i += 2)
        sum += (uint32_t)p[i] << 8 | p[i + 1];
    if (n & 1)
        sum += (uint32_t)p[n - 1] << 8;
    return sum;
}

static uint16_t csum_fold(uint32_t sum)
{
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t)~sum;
}

/* The traffic generator with "udp": the test MSDU as the payload of a
 * UDP datagram from the IPv4 address of this station to the address
 * that the destination announced, port 9 (discard). It takes the way of
 * a datagram of the kernel (map, FART-HC), so the IP adapter of both
 * stations is tested without a TUN interface. */
static void traffic_send_udp(struct fd_station *st)
{
    enum { IPH = 20, UDPH = 8 };
    uint8_t pkt[FART_MAC_MSDU_MAX], ph[12];
    const struct fd_nb *nb = nb_find(st, st->traffic.dst, false);
    size_t len = st->traffic.size, max = fart_mac_max_msdu(st->mac);
    uint16_t c;

    if (len > max)
        len = max;
    st->traffic_seq++;
    st->traffic_sent++;
    if (!st->own_ip || !nb || !nb->ipv4 || len < IPH + UDPH + FD_TEST_HDR_LEN) {
        st->c.test_tx_refused++;
        return;
    }
    memset(pkt, 0, IPH + UDPH);
    pkt[0] = 0x45;
    pkt[2] = (uint8_t)(len >> 8);
    pkt[3] = (uint8_t)len;
    pkt[4] = (uint8_t)(st->traffic_seq >> 8);
    pkt[5] = (uint8_t)st->traffic_seq;
    pkt[8] = 64;
    pkt[9] = 17;
    put_be32(pkt + 12, st->own_ip);
    put_be32(pkt + 16, nb->ipv4);
    c = csum_fold(csum_add(0, pkt, IPH));
    pkt[10] = (uint8_t)(c >> 8);
    pkt[11] = (uint8_t)c;
    pkt[IPH + 1] = pkt[IPH + 3] = 9;
    pkt[IPH + 4] = (uint8_t)((len - IPH) >> 8);
    pkt[IPH + 5] = (uint8_t)(len - IPH);
    fd_test_msdu(pkt + IPH + UDPH, len - IPH - UDPH, FD_TEST_MAGIC,
                 fart_mac_get_addr(st->mac), st->traffic_seq - 1,
                 fd_medium_us(st));
    memcpy(ph, pkt + 12, 8);
    ph[8] = 0;
    ph[9] = 17;
    ph[10] = pkt[IPH + 4];
    ph[11] = pkt[IPH + 5];
    c = csum_fold(csum_add(csum_add(0, ph, sizeof(ph)), pkt + IPH, len - IPH));
    if (c == 0)
        c = 0xffff;
    pkt[IPH + 6] = (uint8_t)(c >> 8);
    pkt[IPH + 7] = (uint8_t)c;
    st->c.test_tx++;
    st->c.test_tx_bytes += len;
    ip_out(st, pkt, len);
}

static void traffic_send(struct fd_station *st)
{
    uint8_t msdu[FART_MAC_MSDU_MAX];
    uint64_t t = fd_medium_us(st);
    size_t len = st->traffic.size;

    if (st->traffic.udp) {
        traffic_send_udp(st);
        return;
    }
    if (len > fart_mac_max_msdu(st->mac))
        len = fart_mac_max_msdu(st->mac);
    fd_test_msdu(msdu, len, st->traffic.echo ? FD_TEST_MAGIC_REQ :
                 FD_TEST_MAGIC, fart_mac_get_addr(st->mac), st->traffic_seq, t);
    st->traffic_seq++; /* a refused MSDU shows as a lost one */
    st->traffic_sent++;
    activity(st);
    if (fart_mac_send(st->mac, st->traffic.dst, FART_PT_TEST, msdu, len) != 0) {
        st->c.test_tx_refused++;
        return;
    }
    st->c.test_tx++;
    st->c.test_tx_bytes += len;
}

static void traffic_step(struct fd_station *st)
{
    struct fd_traffic *t = &st->traffic;
    int burst = 0;

    for (unsigned i = 0; i < st->necho; i++)
        if (fart_mac_send(st->mac, st->echo[i].dst, FART_PT_TEST,
                          st->echo[i].data, st->echo[i].len) != 0)
            st->c.test_echo_drop++;
    st->necho = 0;
    if (!t->on)
        return;
    if (t->rate_pps <= 0) {
        /* Saturated: one MSDU in service and one waiting, or a whole
         * aggregate, as far as the queue takes it. */
        size_t want = st->pp.agg_max_frames > 2 ? st->pp.agg_max_frames : 2u;
        size_t q = fart_mac_queue_len(st->mac), old;

        if (want > fart_mac_queue_limit(st->mac))
            want = fart_mac_queue_limit(st->mac);
        while (q < want && (!t->count || st->traffic_sent < t->count)) {
            old = q;
            traffic_send(st);
            q = fart_mac_queue_len(st->mac);
            if (q <= old) /* refused: again at the next block */
                break;
        }
    } else {
        double step = (double)st->clk_rate / t->rate_pps;
        while ((double)st->now >= st->traffic_next && burst++ < 16 &&
               (!t->count || st->traffic_sent < t->count)) {
            traffic_send(st);
            st->traffic_next += step;
        }
        if ((double)st->now >= st->traffic_next) /* far behind: skip */
            st->traffic_next = (double)st->now;
    }
    if (t->count && st->traffic_sent >= t->count)
        t->on = false;
}

/* ------------------------------------------------------ carrier sense */

/* A foreign carrier that the busy detector sees, or no verdict of its
 * carrier test yet, keeps the channel busy for the MAC and the noise
 * floor where it was (busy.h). */
static void cca_update(struct fd_station *st, bool blanked, bool phy_busy)
{
    st->cca.hold_floor = fd_busy_hold(&st->busyd);
    st->busy = fd_cca_block(&st->cca, st->power_db, blanked, phy_busy) ||
               (!blanked && st->cca.hold_floor);
    if (st->busy)
        st->c.blocks_cca_busy++;
}

/* ------------------------------------------- spectrum, busy, recordings */

double fd_rx_center_hz(const struct fd_station *st)
{
    return (st->scan_on ? st->scan_hz : st->cfg.center_hz) -
           st->cfg.low_if_hz;
}

void fd_rec_meta_fill(const struct fd_station *st, struct fd_rec_meta *m)
{
    memset(m, 0, sizeof(*m));
    m->rate = st->info.sample_rate;
    m->clock_rate = st->clk_rate;
    m->center_hz = fd_rx_center_hz(st);
    m->scan = st->scan_on;
    m->home_hz = st->cfg.center_hz;
    m->corr_hz = st->cfg.freq_corr_hz;
    m->profile = st->phy_info.phy_id;
    snprintf(m->profile_name, sizeof(m->profile_name), "%s",
             st->phy_info.name ? st->phy_info.name : "");
    m->att1_db = st->att_db[0];
    m->att2_db = st->att_db[1];
    m->lna_db = st->rx_lna_db;
    m->pga_db = st->rx_pga_db;
    snprintf(m->callsign, sizeof(m->callsign), "%s", st->cfg.callsign);
    snprintf(m->version, sizeof(m->version), "fartd %s", fd_version);
    m->share_pct = st->busyd.state == FD_BUSY_UNKNOWN ? NAN :
                   st->busyd.share_pct;
    m->carrier_db = st->busyd.carrier_db;
    m->floor_dbfs = st->cca.floor_db;
}

void fd_rx_changed(struct fd_station *st)
{
    bool was = st->busyd.state != FD_BUSY_UNKNOWN;

    fd_busy_reset(&st->busyd);
    fd_cca_restart(&st->cca);
    if (was)
        fd_log(FD_LOG_INFO, "busy channel: unknown (the receiver changed)");
    fd_spec_retune(&st->spec, fd_rx_center_hz(st));
    fd_rec_retune(&st->rec, fd_rx_center_hz(st), st->scan_on, st->att_db[0],
                  st->att_db[1]);
}

/* The detector and the spectrum for the stream and the profile now. */
static void busy_setup(struct fd_station *st)
{
    const struct fd_config *cfg = &st->cfg;
    struct fd_busy_config bc;
    double block_us = (double)st->info.block_len * 1e6 / st->info.sample_rate;

    if (fd_spec_init(&st->spec, st->info.sample_rate,
                     fd_rx_center_hz(st)) != 0)
        fd_log(FD_LOG_WARN, "spectrum: out of memory, no spectrum");
    memset(&bc, 0, sizeof(bc));
    bc.share_pct = cfg->busy_share_pct;
    bc.clear_pct = cfg->busy_clear_pct;
    bc.carrier_db = cfg->busy_carrier_db;
    bc.window_s = cfg->busy_window_s;
    bc.rate = st->info.sample_rate;
    bc.block_len = st->info.block_len;
    bc.min_busy_blocks = st->cca.cfg.min_busy_blocks;
    /* the longest burst of the profile group (fd_phy_buffers()), and the
     * time the PHY may take to hand over a frame after its last sample */
    bc.max_burst_blocks = (unsigned)(st->burst_cap / st->info.block_len) + 2u;
    bc.grace_blocks = (unsigned)ceil(FD_BUSY_GRACE_US / block_us);
    bc.bin_hz = fd_spec_bin_hz(&st->spec);
    bc.ch_offset_hz = cfg->low_if_hz;
    bc.ch_bw_hz = st->phy_info.occupied_bw_hz;
    fd_busy_init(&st->busyd, &bc);
    fd_log(FD_LOG_DEBUG, "busy channel: foreign after %u blocks without a "
           "frame, frames up to %u blocks late, bins of %.1f Hz",
           st->busyd.cfg.max_burst_blocks, st->busyd.cfg.grace_blocks,
           bc.bin_hz);
    /* a recording of another rate would have a wrong description */
    if (st->rec.man.f && st->rec.man.meta.rate != st->info.sample_rate)
        fd_rec_stop(&st->rec);
    if (cfg->busy_snapshot && cfg->rec_dir[0] &&
        fd_rec_ring(&st->rec, st->info.sample_rate) != 0)
        fd_log(FD_LOG_WARN, "rec: out of memory, no snapshots");
}

/* After each block: the spectrum stops 3 s after the last request, the
 * scan returns home after its watchdog, a new state of the detector goes
 * to the log and may start a snapshot. */
static void busy_step(struct fd_station *st)
{
    struct fd_busy *b = &st->busyd;

    if (st->spec.armed && fd_mono_ms() - st->spec_req_ms > FD_SPEC_ARM_MS)
        fd_spec_arm(&st->spec, false);
    fd_scan_step(st);
    if (!b->changed)
        return;
    fd_log(b->state == FD_BUSY_BUSY ? FD_LOG_WARN : FD_LOG_INFO,
           "busy channel: %s (cause %s, foreign %.0f %%, FART %.0f %% of "
           "%u s, carrier %.1f dB at %+.0f Hz, peak %.1f dBFS, floor %.1f "
           "dBFS)", fd_busy_state_name(b->state), fd_busy_cause(b),
           b->share_pct, b->fart_pct, b->cfg.window_s, b->carrier_db,
           b->carrier_hz, b->peak_db, st->cca.floor_db);
    if (b->state == FD_BUSY_BUSY && st->cfg.busy_snapshot && st->rec.ring &&
        (st->snap_ms == 0 || fd_mono_ms() - st->snap_ms >= FD_SNAP_GAP_MS)) {
        struct fd_rec_meta m;
        char err[200];

        fd_rec_meta_fill(st, &m);
        if (fd_rec_snapshot(&st->rec, "busy", &m, err, sizeof(err)) == 0)
            st->snap_ms = fd_mono_ms();
        else
            fd_log(FD_LOG_WARN, "busy channel: no snapshot: %s", err);
    } else if (b->state == FD_BUSY_BUSY && st->cfg.busy_snapshot) {
        st->rec.snap_skipped++;
    }
}

/* ------------------------------------------------- front end elsewhere */

/* The sink of a split backend: an event of the front end to the PHY. */
static void fe_event(void *user, const struct fart_fe_event *ev,
                     const void *data, size_t len)
{
    struct fd_station *st = user;

    if (st->phy)
        fart_phy_rx_event(st->phy, ev, data, len);
}

/* The sender of a good frame to the stored channels of the receiver
 * (fart_fe_chan_source()), so that a station keeps one row of the warm
 * start of the linear profiles: src of the common MAC header
 * (src/mac/mac_frame.h), to the front end here or elsewhere. */
static void fe_source(struct fd_station *st, const struct fd_rxframe *f)
{
    const struct fart_phy_profile *prof = fart_phy_profile_get(f->meta.phy_id);
    fart_addr_t src;

    if (!st->cfg.warm_start || !f->meta.crc_ok || f->len < 10 || !prof ||
        prof->framing != FART_PHY_FRAMING_LINEAR)
        return;
    src = (fart_addr_t)(f->data[6] | f->data[7] << 8);
    if (src == FART_ADDR_NONE || src == FART_ADDR_BROADCAST)
        return;
    if (st->fe_remote)
        (void)fart_radio_fe_source(st->radio, f->meta.burst, src);
    else
        (void)fart_phy_linear_rx_source(st->phy, f->meta.burst, src);
}

void fd_fe_settings(const struct fd_config *cfg,
                    const struct fart_phy_profile *prof,
                    const struct fd_profile_params *pp, bool samples,
                    struct fart_fe_settings *s)
{
    memset(s, 0, sizeof(*s));
    s->profile = prof->id;
    if (cfg->capture_db > 0)
        s->capture_db = (float)cfg->capture_db;
    s->carrier_cancel = cfg->carrier_cancel;
    if (!cfg->warm_start)
        s->flags |= FART_FE_SET_COLD;
    if ((pp->set & FD_PP_EQ_TAPS) && prof->framing == FART_PHY_FRAMING_LINEAR) {
        s->eq_ff = (uint8_t)pp->eq_ff;
        s->eq_fb = (uint8_t)pp->eq_fb;
    }
    s->flags |= FART_FE_SET_SPECTRUM | (samples ? FART_FE_SET_SAMPLES : 0);
    s->spectrum_ms = (uint16_t)cfg->fe_spectrum_ms;
}

void fd_fe_sync(struct fd_station *st)
{
    const struct fart_phy_profile *prof =
        fart_phy_profile_get(st->cfg.profile);
    struct fart_fe_settings s;
    bool samples;

    if (!st->fe_remote || !prof)
        return;
    samples = st->spec.armed || st->rec.man.f || st->iq_tap;
    fd_fe_settings(&st->cfg, prof, &st->pp, samples, &s);
    if (fart_radio_set_fe(st->radio, &s) != 0)
        fd_log(FD_LOG_WARN, "front end: the settings did not go out: %s",
               strerror(errno));
}

/* --------------------------------------------------------- one block */

static int station_block(struct fd_station *st)
{
    struct fart_radio_block blk;
    const uint32_t L = st->info.block_len;
    bool phy_busy = false, mute, eligible, frame_ok, own;
    double t0;

    /* a front end elsewhere hands its frames over inside recv() */
    st->rxn = 0;
    if (fart_radio_recv(st->radio, &blk) != 0) {
        if (errno == EAGAIN)
            return 0;   /* no block after all: poll again */
        /* alsa: a stream without valid samples (fart/radio.h); on the
         * virtual medium EPROTO is a protocol error (backend.h) */
        if (errno == EPROTO &&
            (fd_backend_flags(st->cfg.backend) & FD_BACKEND_RECOVER) &&
            fd_radio_recover(st) == 0)
            return 0;
        fd_log(FD_LOG_ERROR, "radio: %s", errno ? strerror(errno) :
               "medium closed");
        return -1;
    }
    t0 = wall_us();
    st->idx_end = blk.sample_index + L;
    st->now = fd_clk(st, st->idx_end);
    st->c.blocks++;

    /* 1. PHY. An observed own burst (online TX DC calibration) is silence
     * for the receiver, as a blanked block. */
    own = fd_txobs_rx(st, &blk);
    mute = blk.blanked || st->scan_on || own;
    if (st->fe_remote) {
        /* The frames of this block reached the PHY as events inside
         * fart_radio_recv(); the front end gives the power and the busy
         * flag as the PHY and the energy detector here would. */
        if (blk.blanked)
            st->c.blocks_blanked++;
        if (blk.iq)
            fd_iqtap_write(st, mute ? st->zeros : blk.iq, L);
        st->power_db = blk.power_db;
        phy_busy = !mute && blk.fe_busy;
    } else if (mute) {
        if (blk.blanked)
            st->c.blocks_blanked++;
        /* The receiver is muted while we transmit. The PHY gets silence
         * with continuous sample indices, as from a real T/R switch.
         * rx_gap() is not used here: the GMSK PHY builds a new
         * synchronizer in rx_gap(), which takes 17 to 42 ms (many blocks)
         * and would stall the lockstep medium at each burst. */
        fd_iqtap_write(st, st->zeros, L);
        st->phy->ops->receive(st->phy, st->zeros, L, blk.sample_index);
        if (!st->prev_blanked)
            fart_fe_energy_reset(st->energy);
        st->power_db = -150.0f;
    } else {
        fd_iqtap_write(st, blk.iq, L);
        st->phy->ops->receive(st->phy, blk.iq, L, blk.sample_index);
        st->power_db = fart_fe_energy_process(st->energy, blk.iq, L);
        phy_busy = st->phy->ops->rx_busy(st->phy);
    }
    st->prev_blanked = mute;
    fd_blog_block(st, fd_clk(st, blk.sample_index), st->now);
    cca_update(st, mute, phy_busy);
    /* the busy detector, the spectrum and the recordings get the real
     * samples, also during a scan */
    frame_ok = false;
    for (unsigned i = 0; i < st->rxn; i++)
        frame_ok = frame_ok || fd_busy_frame(st->rxq[i].meta.crc_ok,
                                             st->rxq[i].meta.snr_db);
    eligible = fd_busy_block(&st->busyd, mute,
                             !mute && st->power_db > st->cca.thr_db,
                             frame_ok, st->power_db);
    if (fd_spec_block(&st->spec, blk.sample_index, blk.iq, L,
                      blk.blanked || own, eligible && !st->scan_on,
                      st->spec_psd)) {
        if (blk.iq)
            fd_busy_psd(&st->busyd, st->spec_psd);
        else if (blk.psd && blk.psd_index == st->spec.due_index)
            fd_busy_psd(&st->busyd, blk.psd); /* the row of the front end */
        else
            fd_spec_carrier_miss(&st->spec);
    }
    if (blk.iq)
        fd_rec_block(&st->rec, own ? st->zeros : blk.iq, L,
                     blk.blanked || own, fd_clk(st, blk.sample_index),
                     st->now);
    busy_step(st);

    /* 2. MAC */
    if (st->tx_done_pending) {
        st->tx_done_pending = false;
        if (st->burst_cal)
            st->burst_cal = false;      /* not a burst of the MAC */
        else
            fart_mac_tx_done(st->mac, st->now);
    }
    for (unsigned i = 0; i < st->rxn; i++) {
        struct fd_rxframe *f = &st->rxq[i];
        tap_rx(st, f);
        if (f->meta.crc_ok) {
            fe_source(st, f);
            if (f->meta.ber_valid)
                fart_mac_set_rx_ber(st->mac, f->meta.ber);
            fart_mac_set_rx_profile(st->mac, f->meta.phy_id);
            fart_mac_rx(st->mac, f->data, f->len, f->meta.end,
                        f->meta.rssi_db, f->meta.snr_db);
            mon_rx(st, f, (uint8_t)fart_mac_rx_auth(st->mac));
        } else {
            fart_mac_rx_bad(st->mac, f->meta.end);
            mon_rx(st, f, 0);
        }
    }
    if (!fd_stop && !st->quit) {
        tun_drain(st);
        traffic_step(st);
        if (st->cfg.idle_tx_timeout_s && !st->idle_inhibit && st->tx_enable &&
            st->now - st->last_activity >
                (fart_sample_t)st->cfg.idle_tx_timeout_s * st->clk_rate) {
            st->idle_inhibit = true;
            st->c.idle_inhibits++;
            fd_station_tx_gate(st);
            fd_log(FD_LOG_WARN, "no local traffic for %u s: transmitter "
                   "inhibited", st->cfg.idle_tx_timeout_s);
        }
    }
    temp_step(st);
    overrun_step(st);
    fd_radio_active_step(st);
    /* During a bootstrap burst of the online TX DC calibration and its
     * observation the receiver has no samples of the channel: the medium
     * counts as busy, so that a frame that waits for the channel senses
     * it for DIFS and its backoff afterwards and does not go out into a
     * burst that started meanwhile. */
    fart_mac_tick(st->mac, st->now, st->busy || fd_txobs_medium(st),
                  st->power_db);
    fd_txobs_step(st);
    if (st->addr_conf_dirty)
        fd_addr_conflict_log(st);
    if (st->addr_dirty)
        fd_addr_apply(st);
    if (st->assoc_dirty)
        assoc_apply(st);
    if (st->clients_dirty)
        clients_apply(st);
    fd_auth_step(st);
    wake_log(st);
    if (st->ip6_dirty)
        ip6_apply(st);
    if (!st->lan.on && st->cfg.lan_if[0] && st->ip6_on &&
        fd_mono_ms() >= st->lan_retry_ms)
        lan_start(st);
    fd_lan6_step(st);
    fd_uplink_step(st);

    /* 3. TX block */
    if (st->burst_active && st->tx_run > st->wd_samples) {
        /* Should never happen: transmit() checks each burst. */
        st->c.wd_trips++;
        st->burst_active = false;
        st->tx_end_ms = fd_mono_ms();
        st->tx_done_pending = true;
        fd_log(FD_LOG_ERROR, "TX watchdog: transmitter keyed for %llu "
               "samples, burst cut", (unsigned long long)st->tx_run);
    }
    if (st->burst_active) {
        size_t left = st->burst_len - st->burst_pos;
        const fart_cf32_t *out = st->burst + st->burst_pos;

        if (left < L) {
            memcpy(st->txblock, out, left * sizeof(*out));
            memset(st->txblock + left, 0, (L - left) * sizeof(*out));
            out = st->txblock;
        }
        st->burst_pos += L;
        st->tx_run += L;
        st->c.blocks_tx++;
        if (st->burst_pos >= st->burst_len) {
            st->burst_active = false;
            st->tx_end_ms = fd_mono_ms();
            /* a late burst is still on air for burst_late samples */
            st->tx_done_wait = (st->burst_late + L - 1) / L;
            st->burst_late = 0;
            if (!st->tx_done_wait)
                st->tx_done_pending = true;
        }
        st->idle_blocks = 0;
        if (fart_radio_send(st->radio, true, out) != 0)
            goto send_fail;
    } else {
        if (st->idle_blocks < UINT32_MAX)
            st->idle_blocks++;
        if (st->tx_done_wait && --st->tx_done_wait == 0)
            st->tx_done_pending = true;
        st->tx_run = 0;
        if (fart_radio_send(st->radio, false, NULL) != 0)
            goto send_fail;
    }

    fd_fe_sync(st);
    t0 = wall_us() - t0;
    st->c.proc_sum_us += t0;
    if (t0 > st->c.proc_max_us)
        st->c.proc_max_us = t0;
    return 0;
send_fail:
    fd_log(FD_LOG_ERROR, "radio send: %s", strerror(errno));
    return -1;
}

/* ------------------------------------------------------------- run */

void fd_station_log_stats(struct fd_station *st)
{
    struct fart_mac_stats m;

    fart_mac_get_stats(st->mac, &m);
    fd_log(FD_LOG_INFO, "t=%.1f s: msdu sent %llu acked %llu received %llu "
           "dropped %llu; mpdu tx %llu retry %llu fail %llu rx %llu bad %llu; "
           "tun in %llu out %llu no-route %llu",
           (double)st->now / st->clk_rate,
           (unsigned long long)m.msdu_sent,
           (unsigned long long)m.msdu_delivered,
           (unsigned long long)m.msdu_received,
           (unsigned long long)m.msdu_dropped, (unsigned long long)m.tx_mpdu,
           (unsigned long long)m.tx_retry, (unsigned long long)m.tx_fail,
           (unsigned long long)m.rx_mpdu, (unsigned long long)m.rx_bad,
           (unsigned long long)st->c.tun_rx_pkts,
           (unsigned long long)st->c.tun_tx_pkts,
           (unsigned long long)st->c.drop_no_route);
}

int fd_station_run(struct fd_station *st)
{
    struct pollfd pfd[2 + 1 + FD_CTL_CLIENTS];
    fart_sample_t stop_at = 0, leave_until = 0;
    bool leaving = false;
    int rc = 0;

    if (st->cfg.stop_after_s > 0)
        stop_at = (fart_sample_t)(st->cfg.stop_after_s * st->clk_rate);

    fd_txobs_start(st);
    for (;;) {
        unsigned n = 0, nctl;
        int r;

        if (!leaving && (fd_stop || st->quit || (stop_at && st->now >= stop_at))) {
            /* Identify and leave: the MAC sends its LEAVE frames. */
            leaving = true;
            st->quit = true;
            leave_until = st->now +
                (fart_sample_t)st->clk_rate * SHUTDOWN_MS / 1000u;
            fart_mac_shutdown(st->mac);
        }
        /* radio settings that wait for the end of a burst */
        fd_ctl_step(st, leaving);
        fd_station_leave_step(st);
        /* RX sleep: wake for a hold, sleep without one */
        if (fd_rx_step(st, leaving) != 0) {
            rc = 1;
            break;
        }
        if (leaving && st->rx_asleep)
            break; /* nothing on air, nothing to receive */
        if (leaving && !st->burst_active && !st->tx_done_pending &&
            !st->tx_done_wait &&
            (fart_mac_idle(st->mac) || st->now >= leave_until))
            break;
        if (leaving && st->now >= leave_until + fd_clk_len(st, st->wd_samples))
            break; /* never wait longer than one burst */
        /* "profile N": the change waits for a safe point between blocks */
        if (st->prof_want && fd_profile_step(st, leaving) != 0) {
            rc = 1;
            break;
        }

        /* a sleeping radio has no blocks (poll() skips fd -1) */
        pfd[n].fd = st->rx_asleep ? -1 : fart_radio_fd(st->radio);
        pfd[n++].events = POLLIN;
        if (st->tun_fd >= 0 && !leaving &&
            fart_mac_queue_len(st->mac) < st->cfg.tun_backlog) {
            pfd[n].fd = st->tun_fd;
            pfd[n++].events = POLLIN;
        }
        nctl = fd_ctl_pollfds(st, pfd + n);
        r = poll(pfd, n + nctl, 1000);
        if (st->want_stats && *st->want_stats) {
            *st->want_stats = 0;
            fd_station_log_stats(st);
        }
        if (r < 0) {
            if (errno == EINTR)
                continue;
            fd_log(FD_LOG_ERROR, "poll: %s", strerror(errno));
            rc = 1;
            break;
        }
        if (r == 0)
            continue;
        if (n == 2 && (pfd[1].revents & POLLIN))
            tun_drain(st);
        if (pfd[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            if (station_block(st) != 0) {
                rc = 1;
                break;
            }
        }
        fd_ctl_service(st, pfd + n, nctl);
    }
    /* The transmitter is off here: the last TX block was an idle block,
     * or the radio is gone. Closing the radio un-keys it in any case. */
    st->burst_active = false;
    fd_txobs_stop(st);
    fd_station_log_stats(st);
    fd_log(FD_LOG_INFO, "transmitter off, exit");
    return rc;
}

/* ------------------------------------------------------- open / close */

/* The largest |I| or |Q| of a burst of the profile, in PHY full scale:
 * one burst with a fixed pseudo-random frame, through the modulator of
 * the station (with the low-IF shift, if any). The DAC limits I and Q
 * each, so this is the level that needs room. 1.0 when it cannot be
 * measured. */
static double burst_peak_measure(struct fd_station *st)
{
    uint8_t frame[256];
    size_t len = st->phy_info.max_frame_len < sizeof(frame)
               ? st->phy_info.max_frame_len : sizeof(frame);
    uint32_t x = 0x4D17u;
    double peak = 0;
    long n;

    for (size_t i = 0; i < len; i++) {
        x = x * 1664525u + 1013904223u;
        frame[i] = (uint8_t)(x >> 24);
    }
    n = st->phy->ops->modulate(st->phy, frame, len, st->burst, st->burst_cap);
    if (n <= 0)
        return 1.0;
    for (long i = 0; i < n; i++) {
        double re = fabs((double)crealf(st->burst[i]));
        double im = fabs((double)cimagf(st->burst[i]));

        if (re > peak)
            peak = re;
        if (im > peak)
            peak = im;
    }
    return peak > 0 ? peak : 1.0;
}

bool fd_txdc_fits(const struct fd_station *st, fart_cf32_t dc, char *why,
                  size_t whylen)
{
    const double lv = st->cfg.tx_level > 0 ? st->cfg.tx_level : 0.5;
    const double peak = st->burst_peak > 0 ? st->burst_peak : 1.0;
    const double di = fabs((double)crealf(dc)), dq = fabs((double)cimagf(dc));
    const double d = di > dq ? di : dq;

    if ((peak + d) * lv <= 1.0001)
        return true;
    if (why && whylen)
        snprintf(why, whylen, "burst peak %.2f + correction %.3f does not "
                 "fit in the DAC at tx_level %.2f (the correction can be "
                 "%.3f at most; tx_level %.2f would fit)", peak, d, lv,
                 1.0 / lv - peak > 0 ? 1.0 / lv - peak : 0.0,
                 1.0 / (peak + d));
    return false;
}

static int if_configure(struct fd_station *st)
{
    struct ifreq ifr;
    struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    const char *what = "socket";

    if (s < 0)
        goto fail;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, IFNAMSIZ, "%s", st->cfg.tun_name);
    what = "set MTU";
    ifr.ifr_mtu = (int)st->mtu;
    if (ioctl(s, SIOCSIFMTU, &ifr) < 0)
        goto fail;
    what = "set txqueuelen";
    ifr.ifr_qlen = (int)st->txqueuelen;
    if (ioctl(s, SIOCSIFTXQLEN, &ifr) < 0)
        goto fail;
    if (st->own_prefix) {
        st->if_has_addr = true;
        what = "set address";
        memset(&ifr.ifr_addr, 0, sizeof(ifr.ifr_addr));
        sin->sin_family = AF_INET;
        sin->sin_addr.s_addr = htonl(st->own_ip);
        if (ioctl(s, SIOCSIFADDR, &ifr) < 0)
            goto fail;
        what = "set netmask";
        sin->sin_addr.s_addr = htonl(~0u << (32 - st->own_prefix));
        if (ioctl(s, SIOCSIFNETMASK, &ifr) < 0)
            goto fail;
    }
    fd_if6_prepare(st);
    what = "set link up";
    if (ioctl(s, SIOCGIFFLAGS, &ifr) < 0)
        goto fail;
    ifr.ifr_flags |= IFF_UP | IFF_RUNNING;
    if (ioctl(s, SIOCSIFFLAGS, &ifr) < 0)
        goto fail;
    close(s);
    if (st->ip6_on) {
        ip6_apply(st);
        fd_if6_flush_foreign_ll(st);
        /* a hotspot: the networks of its clients are behind radio0 */
        if (st->cfg.role == FART_MAC_ROLE_HOTSPOT &&
            st->cfg.pool_ipv6_client_len)
            fd_if6_route(st, true, st->cfg.pool_ipv6, st->cfg.pool_ipv6_len,
                         NULL);
    }
    return 0;
fail:
    fd_log(FD_LOG_ERROR, "%s: %s: %s", st->cfg.tun_name, what,
           strerror(errno));
    if (s >= 0)
        close(s);
    return -1;
}

static void list_profiles(uint32_t rate)
{
    for (unsigned id = 1; id <= fart_phy_profile_count(); id++) {
        const struct fart_phy_profile *p = fart_phy_profile_get(id);
        if (p && p->sample_rate == rate)
            fd_log(FD_LOG_ERROR, "  profile %u (%s) works at %u S/s", id,
                   p->name, rate);
    }
}

/* Make the station key at the first start: a new key pair in a file
 * of its own, which link() then puts under the name of the key. Two
 * fartd that start at once with one key file so never see half a key:
 * the second finds the key of the first and uses it. Returns 1 for a
 * new key, 0 for a key that is already there, -1 on an error. */
static int key_make(const struct fd_config *cfg, char *err, size_t errlen)
{
    struct fart_keypair kp;
    char tmp[FD_FILE_MAX + 32], tmppub[FD_FILE_MAX + 40];
    char pub[FD_FILE_MAX + 8];
    int rc;

    if (access(cfg->auth_key, F_OK) == 0)
        return 0;
    snprintf(tmp, sizeof(tmp), "%s.new.%ld", cfg->auth_key, (long)getpid());
    snprintf(tmppub, sizeof(tmppub), "%s.pub", tmp);
    snprintf(pub, sizeof(pub), "%s.pub", cfg->auth_key);
    unlink(tmp);
    unlink(tmppub);
    if (fart_key_generate(&kp) != 0) {
        snprintf(err, errlen, "no random bytes for a new key");
        return -1;
    }
    rc = fart_key_save(&kp, tmp, cfg->callsign, err, errlen);
    fart_key_wipe(&kp);
    if (rc != 0)
        return -1;
    if (link(tmp, cfg->auth_key) != 0) {
        rc = errno == EEXIST ? 0 : -1;
        if (rc < 0)
            snprintf(err, errlen, "%s: %s", cfg->auth_key, strerror(errno));
        unlink(tmp);
        unlink(tmppub);
        return rc;
    }
    unlink(tmp);
    if (rename(tmppub, pub) != 0)
        fd_log(FD_LOG_WARN, "auth.key: %s: %s", pub, strerror(errno));
    return 1;
}

/* Keys, known-keys file and the hotspot / client part of the MAC
 * configuration. */
static int auth_setup(struct fd_station *st, struct fart_mac_config *mc)
{
    const struct fd_config *cfg = &st->cfg;
    struct timespec ts;
    char err[512], id[2 * FART_KEYID_LEN + 1];

    mc->role = cfg->role;
    mc->auth_mode = cfg->auth_mode;
    int made = 0;

    if (cfg->auth_sign) {
        made = key_make(cfg, err, sizeof(err));
        if (made < 0) {
            fd_log(FD_LOG_ERROR, "auth.key: %s", err);
            return -1;
        }
    }
    /* A station that does not sign may name a key that is not there. */
    if (cfg->auth_key[0] &&
        (cfg->auth_sign || access(cfg->auth_key, F_OK) == 0)) {
        if (fart_key_load(&st->key, cfg->auth_key, err, sizeof(err)) != 0) {
            fd_log(FD_LOG_ERROR, "auth.key: %s", err);
            return -1;
        }
        st->have_key = true;
        fart_key_id(st->key.pub, mc->auth_key_id);
        memcpy(mc->auth_pubkey, st->key.pub, FART_AUTH_PUBKEY_LEN);
    }
    mc->auth_enroll = cfg->auth_enroll;
    st->sign = cfg->auth_sign;
    mc->auth_sign = st->sign;
    if (st->have_key) {
        char fp[FART_FP_TEXT_LEN];

        /* The operators compare this fingerprint over another channel
         * before they confirm the key (fartctl trust, the field UI). */
        fart_key_fingerprint(st->key.pub, fp);
        fd_log(FD_LOG_INFO, "station key %s%s, "
               "fingerprint %s", cfg->auth_key, made ? " made now" : "", fp);
    }
    /* A known-keys file that is not there yet is empty: fartd makes it
     * with the first key it hears. */
    if (cfg->known_keys[0] && access(cfg->known_keys, F_OK) == 0 &&
        fart_keydb_load(&st->keydb, cfg->known_keys, err, sizeof(err)) != 0) {
        fd_log(FD_LOG_ERROR, "auth.known_keys: %s", err);
        return -1;
    }
    /* The counter of a signature is the wall clock in milliseconds. The
     * MAC counts samples from 0 at the first block: that is now. */
    clock_gettime(CLOCK_REALTIME, &ts);
    mc->auth_time0_ms = (uint64_t)ts.tv_sec * 1000u +
                        (uint64_t)ts.tv_nsec / 1000000u;
    mc->auth_max_skew_ms = cfg->auth_max_skew_s > 4294967u ? 0xFFFFFFFFu
                           : cfg->auth_max_skew_s * 1000u;

    mc->net_name = cfg->net_name;
    mc->beacon_interval_ms = cfg->beacon_interval_ms;
    mc->challenge_lifetime_s = cfg->challenge_lifetime_s;
    mc->lease_time_s = cfg->lease_time_s;
    mc->beacon_mode = cfg->beacon_mode;
    mc->id_interval_s = cfg->id_interval_s;
    mc->presence_timeout_ms = cfg->presence_timeout_ms;
    mc->scan_max_ms = cfg->scan_max_ms;
    mc->assoc_hello_interval_ms = cfg->assoc_hello_interval_ms;
    if (cfg->role == FART_MAC_ROLE_HOTSPOT) {
        uint32_t gw = cfg->gateway_set ? cfg->gateway :
                      cfg->ipv4_prefix ? ip_be(cfg->ipv4) : 0;

        mc->pool.ipv4_first[0] = (uint8_t)(cfg->pool_ipv4_first >> 24);
        mc->pool.ipv4_first[1] = (uint8_t)(cfg->pool_ipv4_first >> 16);
        mc->pool.ipv4_first[2] = (uint8_t)(cfg->pool_ipv4_first >> 8);
        mc->pool.ipv4_first[3] = (uint8_t)cfg->pool_ipv4_first;
        mc->pool.ipv4_count = cfg->pool_ipv4_count;
        mc->pool.ipv4_prefix = cfg->ipv4_prefix;
        mc->pool.gateway[0] = (uint8_t)(gw >> 24);
        mc->pool.gateway[1] = (uint8_t)(gw >> 16);
        mc->pool.gateway[2] = (uint8_t)(gw >> 8);
        mc->pool.gateway[3] = (uint8_t)gw;
        memcpy(mc->pool.ipv6_prefix, cfg->pool_ipv6, 16);
        mc->pool.ipv6_prefix_len = cfg->pool_ipv6_len;
        mc->pool.ipv6_client_len = cfg->pool_ipv6_client_len;
        mc->pool.ipn_first = cfg->pool_ipn_first;
        mc->pool.ipn_count = cfg->pool_ipn_count;
        mc->pool.dtn_domain = cfg->dtn_domain[0] ? cfg->dtn_domain : NULL;
        /* 0.0.0.0 in the list is self: our address on the radio link */
        memcpy(mc->pool.dns4, cfg->dns4, sizeof(mc->pool.dns4));
        mc->pool.dns4_n = cfg->dns4_n;
        for (unsigned i = 0; i < cfg->dns4_n; i++)
            if (ip_be(cfg->dns4[i]) == 0)
                memcpy(mc->pool.dns4[i], cfg->ipv4, 4);
        memcpy(mc->pool.dns6, cfg->dns6, sizeof(mc->pool.dns6));
        mc->pool.dns6_n = cfg->dns6_n;
    }
    mc->net_want = cfg->net_want[0] ? cfg->net_want : NULL;
    mc->join_request = cfg->join_request;
    mc->join_timeout_ms = cfg->join_timeout_ms;

    fart_hex_encode(mc->auth_key_id, FART_KEYID_LEN, id);
    fd_log(FD_LOG_INFO, "role %s; control frames: %s, policy %s, %zu known "
           "keys%s%s", cfg->role == FART_MAC_ROLE_HOTSPOT ? "hotspot" :
           cfg->role == FART_MAC_ROLE_CLIENT ? "client" : "peer",
           st->sign ? "signed" : "not signed",
           cfg->auth_mode == FART_MAC_AUTH_REQUIRE ? "require" :
           cfg->auth_mode == FART_MAC_AUTH_IF_KNOWN ? "verify-if-known" :
           "off", st->keydb.n, st->have_key ? ", key id " : "",
           st->have_key ? id : "");
    if (cfg->role == FART_MAC_ROLE_HOTSPOT)
        fd_log(FD_LOG_INFO, "hotspot: beacon mode %s",
               fart_mac_beacon_mode_name(cfg->beacon_mode));
    return 0;
}

/* Carrier sense: the minimum busy time from the profile timing (cca.h). */
static void cca_setup(struct fd_station *st)
{
    const struct fd_config *cfg = &st->cfg;
    struct fd_cca_config cc;
    double block_us = (double)st->info.block_len * 1e6 / st->info.sample_rate;
    double sync_us = fd_cca_shortest_sync_us(st->info.sample_rate);

    memset(&cc, 0, sizeof(cc));
    cc.sample_rate = st->info.sample_rate;
    cc.block_len = st->info.block_len;
    cc.auto_thr = cfg->cca_auto;
    cc.threshold_dbfs = cfg->cca_threshold_dbfs;
    cc.margin_db = cfg->cca_margin_db;
    cc.floor = cfg->cca_floor_min ? FD_CCA_FLOOR_MIN : FD_CCA_FLOOR_MEAN;
    if (cfg->cca_min_busy_us < 0.0)
        cc.min_busy_blocks = fd_cca_auto_min_busy(block_us, FD_CCA_PULSE_US,
                                                  sync_us);
    else
        cc.min_busy_blocks = (unsigned)ceil(cfg->cca_min_busy_us / block_us);
    if (cc.min_busy_blocks < 1)
        cc.min_busy_blocks = 1;
    fd_cca_init(&st->cca, &cc);
    fd_log(FD_LOG_INFO, "carrier sense: %s, noise floor %s, busy after %u "
           "block%s of %.0f us (shortest sync %.0f us)",
           cfg->cca_auto ? "auto threshold" : "fixed threshold",
           cfg->cca_floor_min ? "min" : "mean", cc.min_busy_blocks,
           cc.min_busy_blocks == 1 ? "" : "s", block_us, sync_us);
}

static fart_phy_t *phy_make(struct fd_station *st,
                            const struct fart_phy_profile *prof,
                            const struct fd_profile_params *pp, bool tx_only,
                            char *err, size_t errlen)
{
    const struct fd_config *cfg = &st->cfg;
    struct fart_phy_config pc;
    struct fart_phy_info pi;
    fart_phy_t *phy;

    memset(&pc, 0, sizeof(pc));
    pc.sample_rate = prof->sample_rate;
    pc.profile = prof->id;
    pc.rx_cb = phy_rx_cb;
    pc.rx_user = st;
    phy = fart_phy_create(&pc);
    if (!phy) {
        snprintf(err, errlen, "cannot create the PHY (profile %u)", prof->id);
        return NULL;
    }
    /* the burst log sees every burst of the receiver (it returns at once
     * while no log runs) */
    fart_phy_set_event_tap(phy, fd_blog_event, st);
    if ((pp->set & FD_PP_EQ_TAPS) &&
        prof->framing == FART_PHY_FRAMING_LINEAR &&
        fart_phy_linear_set_equaliser(phy, pp->eq_ff, pp->eq_fb) != 0) {
        snprintf(err, errlen, "eq_taps %u,%u: the PHY refused the "
                 "equaliser", pp->eq_ff, pp->eq_fb);
        goto fail;
    }
    if (!cfg->warm_start && prof->framing == FART_PHY_FRAMING_LINEAR)
        fart_phy_linear_set_warm_start(phy, false);
    /* The code of the payload of our bursts: the default of the profile
     * (LDPC on every profile) or "code" of [profile N]. The PHY header of each burst names its
     * code, so the receivers need no setting. */
    if ((pp->set & FD_PP_CODE) && fart_phy_set_code(phy, pp->code) != 0) {
        snprintf(err, errlen, "code = %s: profile %u has no convolutional "
                 "code that the LDPC code can replace",
                 pp->code == FART_PHY_CODE_LDPC ? "ldpc" : "conv", prof->id);
        goto fail;
    }
    if (!tx_only)
        fd_log(FD_LOG_INFO, "phy: %s code for the payload of the bursts "
               "that this station sends%s",
               fart_phy_get_code(phy) == FART_PHY_CODE_LDPC ? "LDPC"
                                                            : "convolutional",
               (pp->set & FD_PP_CODE) ? " ([profile N] code)"
                                      : " (default of the profile)");
    if ((pp->harq || cfg->harq_ir) && !tx_only) {
        /* Chase combining: keep the bursts that failed; the MAC says
         * which bits of a retransmission differ. Frames below
         * FART_MAC_HARQ_MIN_LEN (ACK, RTS, CTS, BLOCK_ACK) are not
         * kept. harq_ir: incremental redundancy, bursts of any RV and
         * profile of the family. A modulator of st->txphy receives
         * nothing, and its 1.6 MB for each other profile of the group
         * would be wasted. */
        uint8_t mask[16];
        struct fart_phy_harq_config hc = { .entries = 8, .timeout_ms = 3000,
                                           .min_len = FART_MAC_HARQ_MIN_LEN,
                                           .mask = mask,
                                           .ir = cfg->harq_ir };
        hc.mask_len = fart_mac_harq_mask(mask, sizeof(mask));
        if (fart_phy_set_harq(phy, &hc) != 0) {
            snprintf(err, errlen, "harq: profile %u has no Chase combining",
                     prof->id);
            goto fail;
        }
    }
    /* phy_stream of [profile N] (experimental, default off):
     * cb_transmit() hands a burst to the radio in parts, which the PHY
     * makes while the first ones are sent (mod_begin, mod_pull). Off:
     * the radio gets the whole burst. */
    if (pp->phy_stream) {
        if (!phy->ops->mod_begin || !phy->ops->mod_pull) {
            snprintf(err, errlen, "phy_stream: profile %u has no "
                     "transmitter in parts", prof->id);
            goto fail;
        }
        if (!tx_only)
            fd_log(FD_LOG_INFO, "phy: TX in parts (phy_stream, "
                   "experimental)");
    }
    /* Capture (experimental, default off): the receiver gives up an open
     * burst for one that starts inside it and is capture_db stronger. */
    if (cfg->capture_db > 0) {
        if (fart_phy_set_capture(phy, (float)cfg->capture_db) != 0) {
            snprintf(err, errlen, "capture_db: profile %u has no capture",
                     prof->id);
            goto fail;
        }
        fd_log(FD_LOG_INFO, "phy: capture of a burst %.1f dB stronger "
               "(capture_db, experimental)", cfg->capture_db);
    }
    /* After all settings of the decoder. A modulator of st->txphy
     * receives nothing. */
    if (cfg->rx_thread && !tx_only && !st->fe_remote &&
        prof->framing == FART_PHY_FRAMING_LINEAR) {
        if (fd_rxthread_start(phy) != 0) {
            snprintf(err, errlen, "rx_thread: no thread for the decoder");
            goto fail;
        }
        fd_log(FD_LOG_INFO, "phy: decoder in a thread of its own "
               "(rx_thread)");
    }
    /* Front end (fart/frontend.h): carrier of the transmitter, low IF,
     * RX I/Q correction. */
    if (cfg->carrier_cancel && fart_phy_set_carrier_cancel(phy, true) != 0 &&
        !tx_only)
        fd_log(FD_LOG_WARN, "carrier_cancel: profile %u has no such "
               "function", prof->id);
    {
        struct fart_rf_config fc = { .low_if_hz = cfg->low_if_hz };
        fart_phy_t *w;

        if (!strcmp(cfg->rx_iq, "blind"))
            fc.rx_iq = 1;
        else if (cfg->rx_iq[0] && strcmp(cfg->rx_iq, "off") &&
                 sscanf(cfg->rx_iq, "%f:%f", &fc.rx_iq_gain_db,
                        &fc.rx_iq_phase_deg) == 2)
            fc.rx_iq = 2;
        if (fc.low_if_hz != 0 || fc.rx_iq) {
            phy->ops->get_info(phy, &pi);
            w = fart_phy_frontend_wrap(phy, prof->sample_rate, &fc);
            if (!w) {
                snprintf(err, errlen, "low_if_hz %.0f: profile %u (%.0f Hz "
                         "wide) does not fit in %u S/s", cfg->low_if_hz,
                         prof->id, pi.occupied_bw_hz, prof->sample_rate);
                goto fail;
            }
            phy = w;
        }
    }
    return phy;
fail:
    phy->ops->destroy(phy);
    return NULL;
}

fart_phy_t *fd_phy_make(struct fd_station *st,
                        const struct fart_phy_profile *prof,
                        const struct fd_profile_params *pp, char *err,
                        size_t errlen)
{
    return phy_make(st, prof, pp, false, err, errlen);
}

fart_phy_t *fd_phy_make_tx(struct fd_station *st,
                           const struct fart_phy_profile *prof,
                           const struct fd_profile_params *pp, char *err,
                           size_t errlen)
{
    return phy_make(st, prof, pp, true, err, errlen);
}

static void txphy_free(struct fd_station *st)
{
    for (unsigned i = 0; i < FD_TXPHY_MAX; i++) {
        if (st->txphy[i])
            st->txphy[i]->ops->destroy(st->txphy[i]);
        st->txphy[i] = NULL;
    }
}

/* ack_on_data_profile: a modulator for every other profile of the group
 * of st->phy, each with the code of its own [profile N] section. They
 * are made here, not at the first response, so that the response is not
 * late. A profile that fails gets no modulator: its responses go on our
 * own profile. */
static void txphy_make(struct fd_station *st)
{
    const struct fart_phy_profile *own =
        fart_phy_profile_get(st->phy_info.phy_id);
    unsigned n = 0;

    txphy_free(st);
    if (!st->cfg.ack_on_data_profile || !own)
        return;
    for (unsigned id = 1; id <= fart_phy_profile_count() &&
                          id < FD_TXPHY_MAX; id++) {
        const struct fart_phy_profile *p = fart_phy_profile_get(id);
        struct fd_profile_params pp;
        char err[200];

        if (!p || id == own->id || p->framing != own->framing ||
            p->sample_rate != own->sample_rate)
            continue;
        fd_profile_params_get(&st->cfg, id, &pp);
        st->txphy[id] = fd_phy_make_tx(st, p, &pp, err, sizeof(err));
        if (!st->txphy[id])
            fd_log(FD_LOG_WARN, "ack_on_data_profile: profile %u: %s; its "
                   "responses go on profile %u", id, err, own->id);
        else
            n++;
    }
    if (n)
        fd_log(FD_LOG_INFO, "responses on the data profile: %u other "
               "profile%s of the group of profile %u", n, n == 1 ? "" : "s",
               own->id);
}

unsigned fd_rate_config(struct fd_station *st, uint8_t *list,
                        struct fart_mac_rate_config *rc,
                        struct fart_mac_rate_table *tab)
{
    const struct fd_config *c = &st->cfg;
    unsigned n = 0;
    int mode = fart_mac_rate_mode_parse(c->rate);

    memset(rc, 0, sizeof(*rc));
    memset(tab, 0, sizeof(*tab));
    tab->q0_db = FART_PHY_RATE_Q0_DB;
    tab->step_db = FART_PHY_RATE_STEP_DB;
    tab->points = FART_PHY_RATE_POINTS;
    /* The receiver decodes the profiles of its group: our own and those
     * with a modulator. The ids of a group of linear profiles rise with
     * the bit rate (2 to 6, 7 to 13, 14 and 15). The GMSK profile 1 has no
     * curves, and so no rate selection. */
    for (unsigned id = 1; id < FD_TXPHY_MAX && n < FART_MAC_RATE_PROFILES;
         id++) {
        const struct fart_phy_rate_curve *cv = fart_phy_rate_curve_get(id);

        if (id != st->phy_info.phy_id && !st->txphy[id])
            continue;
        list[n++] = (uint8_t)id;
        if (!cv || tab->n == FART_MAC_RATE_PROFILES)
            continue;
        tab->c[tab->n].profile = (uint8_t)id;
        memcpy(tab->c[tab->n].per, cv->per, sizeof(cv->per));
        memcpy(tab->c[tab->n].snr, cv->snr, sizeof(cv->snr));
        memcpy(tab->c[tab->n].lber, cv->lber, sizeof(cv->lber));
        tab->n++;
    }
    if (!st->cfg.ack_on_data_profile)
        n = 0; /* no modulators: the list would promise too little */
    if (mode <= FART_MAC_RATE_FIXED)
        return n;
    if (!c->ack_on_data_profile || tab->n < 2) {
        fd_log(FD_LOG_WARN, "rate = %s: %s; every frame goes on profile %u",
               c->rate, c->ack_on_data_profile
                   ? "the group of this profile has no rate table"
                   : "needs ack_on_data_profile = yes",
               st->phy_info.phy_id);
        return n;
    }
    rc->mode = (uint8_t)mode;
    rc->table = tab;
    rc->min_profile = c->rate_min_profile;
    rc->max_profile = c->rate_max_profile;
    rc->tx_weight_pct = !strcmp(c->rate_metric, "energy")
        ? (uint16_t)(100.0 * c->rate_tx_power_ratio + 0.5) : 0;
    rc->loss_ddb = (uint16_t)(10.0 * c->rate_loss_db + 0.5);
    rc->fresh_ms = c->rate_fresh_ms;
    rc->stale_ms = c->rate_stale_ms;
    rc->no_outer_loop = !c->rate_outer_loop;
    rc->probe_every = c->rate_probe_every;
    rc->hold_retry = c->rate_hold_retry;
    fd_log(FD_LOG_INFO, "rate selection: %s over %u profiles (%u to %u), "
           "metric %s", c->rate, tab->n, tab->c[0].profile,
           tab->c[tab->n - 1].profile, c->rate_metric);
    return n;
}

int fd_phy_buffers(struct fd_station *st)
{
    size_t cap = st->phy->ops->airtime(st->phy, st->phy_info.max_frame_len);
    fart_cf32_t *burst;

    /* A frame can go on any profile of the group (a response, or a frame
     * of the rate selection): room for the longest burst of them. */
    txphy_make(st);
    for (unsigned id = 0; id < FD_TXPHY_MAX; id++)
        if (st->txphy[id]) {
            size_t a = st->txphy[id]->ops->airtime(
                st->txphy[id], st->phy_info.max_frame_len);

            if (a > cap)
                cap = a;
        }
    burst = malloc(cap * sizeof(*burst));
    fart_cf32_t *txb = malloc(st->info.block_len * sizeof(*txb));
    fart_cf32_t *zeros = calloc(st->info.block_len, sizeof(*zeros));
    fart_fe_energy_t *en = fart_fe_energy_create(st->info.block_len);

    if (!burst || !txb || !zeros || !en) {
        free(burst);
        free(txb);
        free(zeros);
        if (en)
            fart_fe_energy_destroy(en);
        return -1;
    }
    free(st->burst);
    free(st->txblock);
    free(st->zeros);
    if (st->energy)
        fart_fe_energy_destroy(st->energy);
    st->burst = burst;
    st->burst_cap = cap;
    st->txblock = txb;
    st->zeros = zeros;
    st->energy = en;
    for (int i = 0; i < FD_RXQ_MAX; i++) {
        uint8_t *d = realloc(st->rxq[i].data, st->phy_info.max_frame_len);

        if (!d)
            return -1;
        st->rxq[i].data = d;
    }
    st->prev_blanked = false;
    /* Head room of the DAC for the TX DC correction: the peak of a burst
     * of this profile, from the modulator. */
    st->burst_peak_phy = burst_peak_measure(st);
    fd_dpd_update_peak(st);
    for (unsigned i = 0; i < st->txdc.n; i++) {
        char nofit[160];

        if (!fd_txdc_fits(st, st->txdc.dc[i], nofit, sizeof(nofit)))
            fd_log(FD_LOG_WARN, "tx_dc of level %u: %s; the radio limits "
                   "the peaks", i, nofit);
    }
    cca_setup(st);
    busy_setup(st);
    return 0;
}

/* FNV-1a, 64 bit, over `n` bytes. */
static uint64_t fnv1a(uint64_t h, const void *data, size_t n)
{
    const uint8_t *p = data;

    for (size_t i = 0; i < n; i++)
        h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

uint64_t fd_mac_seed(uint64_t seed, const char *name, const char *callsign,
                     uint16_t addr)
{
    uint8_t b[8];
    uint64_t h = 0xCBF29CE484222325ull;

    /* All eight bytes of the seed first, then the strings with their
     * terminating zero: no byte of one input can cancel a byte of
     * another (seed 3 with name C and seed 4 with name D were the same
     * when the seed and the name met in one byte). */
    for (int i = 0; i < 8; i++)
        b[i] = (uint8_t)(seed >> (8 * i));
    h = fnv1a(h, b, sizeof(b));
    h = fnv1a(h, name ? name : "", (name ? strlen(name) : 0) + 1);
    h = fnv1a(h, callsign ? callsign : "", (callsign ? strlen(callsign) : 0) + 1);
    b[0] = (uint8_t)addr;
    b[1] = (uint8_t)(addr >> 8);
    return fnv1a(h, b, 2);
}

struct fd_station *fd_station_open(const struct fd_config *cfg)
{
    struct fd_station *st = calloc(1, sizeof(*st));
    struct fart_mac_config mc;
    struct fart_mac_ops ops = mac_ops;
    const struct fart_phy_profile *prof;
    const char *why = NULL;
    uint64_t burst_us;
    fart_addr_t addr0 = FART_ADDR_NONE;
    bool addr0_auto = false;
    static struct fart_mac_rate_table rate_tab; /* the MAC copies it */

    if (!st)
        return NULL;
    st->cfg = *cfg;
    fd_rec_init(&st->rec, cfg->rec_dir, cfg->rec_budget_mb);
    st->tun_fd = -1;
    st->ctl_fd = -1;
    st->prof_client = -1;
    for (int i = 0; i < FD_CTL_CLIENTS; i++)
        st->ctl_client[i] = -1;
    cfg = &st->cfg; /* the copy: the seed and ipv4 = auto are filled in */
    if (st->cfg.seed == 0) {
        /* no seed in the configuration: every station its own */
        while (st->cfg.seed == 0)
            if (fart_random((uint8_t *)&st->cfg.seed,
                            sizeof(st->cfg.seed)) != 0) {
                fd_log(FD_LOG_ERROR, "no random bytes from the system");
                goto fail;
            }
        fd_log(FD_LOG_INFO, "seed = %llu (from the system; set [station] "
               "seed to repeat this run)",
               (unsigned long long)st->cfg.seed);
    }
    fd_addr_start(&st->cfg, &addr0, &addr0_auto, &st->addr_source);
    if (st->cfg.ipv4_auto) {
        st->cfg.ipv4[2] = (uint8_t)(addr0 >> 8);
        st->cfg.ipv4[3] = (uint8_t)addr0;
    }
    st->tx_enable = cfg->tx_enable;
    st->active.sent = -1;
    st->link.sent = -1;
    st->rx_mute = -1;
    st->rx_since_ms = fd_mono_ms();
    st->traffic = cfg->traffic;
    fart_ipmap_init(&st->ipmap);
    fart_ip6map_init(&st->ip6map);
    fart_keydb_init(&st->keydb);
    fd_station_register_pt(st, FART_PT_IPV4, tun_rx);
    fd_station_register_pt(st, FART_PT_IPV6, tun_rx);
    fd_station_register_pt(st, FART_PT_IPV4_HC, hc_rx);
    fd_station_register_pt(st, FART_PT_IPV6_HC, hc_rx);
    fd_station_register_pt(st, FART_PT_TEST, test_rx);

    /* Radio first: it gives the sample rate and the block length. */
    {
        struct fart_fe_sink sink = { fe_event, st };

        st->radio = fd_radio_open(cfg, &st->radio_ctl, &sink);
    }
    if (!st->radio)
        goto fail;
    st->fe_remote = (fd_backend_flags(cfg->backend) & FD_BACKEND_SPLIT) != 0;
    /* The simulated medium does not own a helper of ctl_cmd (tests of the
     * helper protocol): the station closes it. */
    st->ctl_owned = st->radio_ctl &&
                    (fd_backend_flags(cfg->backend) & FD_BACKEND_MEDIUM);
    st->span_hz = fd_ctl_span_hz(cfg);
    {
        char err[128];

        if (fd_txpower_init(st, err, sizeof(err)) != 0) {
            fd_log(FD_LOG_ERROR, "txpower: %s", err);
            goto fail;
        }
    }
    fart_radio_get_info(st->radio, &st->info);

    /* PHY */
    prof = fart_phy_profile_get(cfg->profile);
    if (!prof) {
        fd_log(FD_LOG_ERROR, "unknown PHY profile %u (1..%u)",
               cfg->profile, fart_phy_profile_count());
        goto fail;
    }
    if (prof->sample_rate != st->info.sample_rate) {
        fd_log(FD_LOG_ERROR, "PHY profile %u (%s) needs %u S/s, the radio "
               "runs at %u S/s", prof->id, prof->name, prof->sample_rate,
               st->info.sample_rate);
        list_profiles(st->info.sample_rate);
        goto fail;
    }
    /* The station clock: the sample rate of this profile, for good. */
    st->clk_rate = st->info.sample_rate;
    st->medium0_us = (double)st->info.start_index * 1e6 /
                     st->info.sample_rate;
    /* The parameter set of this profile: [profile N], the general keys,
     * the compiled-in values (profile.h). */
    fd_profile_params_get(cfg, prof->id, &st->pp);
    {
        char err[200];

        st->phy = fd_phy_make(st, prof, &st->pp, err, sizeof(err));
        if (!st->phy) {
            fd_log(FD_LOG_ERROR, "%s", err);
            goto fail;
        }
    }
    st->phy->ops->get_info(st->phy, &st->phy_info);
    /* The MAC must hold a whole aggregate before it gets the channel. */
    if (st->cfg.tun_backlog < st->pp.agg_max_frames)
        st->cfg.tun_backlog = st->pp.agg_max_frames;
    /* TX DC correction of each TX power level (fart/frontend.h) */
    fart_rf_txdc_parse(&st->txdc, cfg->tx_dc);
    if (cfg->tx_dpd[0]) {
        char err[240];

        if (fd_dpd_load(st, cfg->tx_dpd, err, sizeof(err)) < 0) {
            fd_log(FD_LOG_ERROR, "tx_dpd: %s", err);
            goto fail;
        }
    }
    if (fd_phy_buffers(st) != 0)
        goto nomem;

    /* MAC */
    memset(&mc, 0, sizeof(mc));
    mc.addr = addr0;
    mc.addr_auto = addr0_auto;
    mc.network_id = cfg->network_id;
    mc.callsign = cfg->callsign[0] ? cfg->callsign : NULL;
    mc.sample_rate = st->info.sample_rate;
    mc.max_mpdu = st->phy_info.max_frame_len;
    mc.seed = fd_mac_seed(st->cfg.seed, cfg->name, cfg->callsign, addr0);
    mc.slot_us = cfg->slot_us;
    mc.sifs_us = cfg->sifs_us;
    mc.difs_us = cfg->difs_us;
    mc.turnaround_us = cfg->turnaround_us;
    mc.cw_min = st->pp.cw_min;
    mc.cw_max = st->pp.cw_max;
    mc.retry_limit = st->pp.retry_limit;
    mc.access = cfg->access;
    mc.access_active_ms = cfg->access_active_ms;
    mc.access_open = cfg->access_open;
    mc.rdg_chain_ms = cfg->rdg_chain_ms;
    mc.agg_max_frames = st->pp.agg_max_frames;
    mc.agg_max_airtime_us = st->pp.agg_max_airtime_ms * 1000u;
    mc.agg_reorder_ms = cfg->agg_reorder_ms;
    mc.hello_interval_ms = cfg->hello_interval_ms;
    mc.queue_limit = cfg->queue_limit;
    mc.block_samples = st->info.block_len;
    mc.phy_rx_latency_us = st->pp.phy_rx_latency_us;
    mc.harq_rx_latency_us = st->pp.harq_rx_latency_us;
    mc.harq_rx_combines = st->pp.harq_rx_combines;
    /* The energy detector says busy after this many whole blocks, and
     * the block in which the burst arrives is not a whole one. Measured
     * on two LinHT units: the other unit could still start 5.5 to 5.7 ms
     * after the first sample of a burst was on air, which is the
     * turnaround of 3.5 ms and two blocks. */
    mc.cca_latency_us = (uint32_t)((uint64_t)(st->cca.cfg.min_busy_blocks + 1u) *
                                   st->info.block_len * 1000000u /
                                   st->info.sample_rate);
    mc.flags = (cfg->hello ? 0 : FART_MAC_F_NO_HELLO) |
               (cfg->eifs ? 0 : FART_MAC_F_NO_EIFS) |
               (cfg->callsign_all ? FART_MAC_F_CALLSIGN_ALL : 0) |
               ((st->pp.harq || cfg->harq_ir) ? FART_MAC_F_HARQ : 0) |
               (cfg->harq_ir ? FART_MAC_F_HARQ_IR : 0) |
               (cfg->ack_ber ? FART_MAC_F_ACK_BER : 0) |
               (cfg->relay != FD_RELAY_OFF ? FART_MAC_F_RELAY : 0) |
               (cfg->relay == FD_RELAY_ALL ? FART_MAC_F_RELAY_ALL : 0) |
               (cfg->cope ? FART_MAC_F_COPE : 0) |
               (cfg->qos ? FART_MAC_F_QOS : 0) |
               (cfg->rdg ? FART_MAC_F_RDG : 0) |
               (st->pp.hc ? FART_MAC_F_HC : 0) |
               (cfg->ipv6_mode != FD_IPV6_OFF && cfg->ula && cfg->callsign[0]
                    ? FART_MAC_F_HC_ULA : 0) |
               (cfg->ack_on_data_profile ? FART_MAC_F_RESP_PROFILE : 0);
    mc.phy_profile = st->phy_info.phy_id;
    mc.qos_agg_cap_ms = cfg->qos_agg_cap_ms;
    mc.qos_target_ms = cfg->qos_target_ms;
    mc.qos_interval_ms = cfg->qos_interval_ms;
    if (fart_mac_rate_mode_parse(cfg->rate) < 0) {
        fd_log(FD_LOG_ERROR, "rate = %s: fixed, arf, snr-v or softrate-v",
               cfg->rate);
        goto fail;
    }
    if (strcmp(cfg->rate_metric, "goodput") &&
        strcmp(cfg->rate_metric, "energy")) {
        fd_log(FD_LOG_ERROR, "rate_metric = %s: goodput or energy",
               cfg->rate_metric);
        goto fail;
    }
    mc.phy_list_n = (uint8_t)fd_rate_config(st, mc.phy_list, &mc.rate,
                                            &rate_tab);
    mc.frag_threshold = st->pp.frag_threshold;
    mc.rts_threshold = st->pp.rts_threshold;
    mc.max_burst_us = cfg->max_burst_ms * 1000u;
    mc.duty_cycle_pct = cfg->duty_cycle_pct;
    mc.duty_window_ms = cfg->duty_window_ms;
    mc.msdu_lifetime_ms = st->pp.msdu_lifetime_ms;
    mc.neighbour_timeout_ms = cfg->neighbour_timeout_ms;
    memcpy(mc.ipv4, cfg->ipv4, 4);
    mc.ipv4_prefix = cfg->ipv4_prefix;
    if (auth_setup(st, &mc) != 0)
        goto fail;
    if (fart_mac_config_check(&mc, &why) != 0) {
        fd_log(FD_LOG_ERROR, "MAC configuration: %s", why ? why : "invalid");
        goto fail;
    }
    if (!cfg->ack_filter)
        ops.replaces = NULL;
    st->mac = fart_mac_create(&mc, &ops, st);
    if (!st->mac) {
        fd_log(FD_LOG_ERROR, "cannot create the MAC");
        goto fail;
    }
    fd_auth_state_load(st);
    temp_find(st);
    if (st->cpu_temp_path[0] && cfg->max_cpu_temp_c > 0)
        fd_log(FD_LOG_INFO, "safety: TX inhibit above %.0f C CPU "
               "temperature (%s)", cfg->max_cpu_temp_c, st->cpu_temp_path);
    fd_station_tx_gate(st);

    /* Monitor for Wireshark: after PHY and MAC, before the first block. */
    if (cfg->monitor_udp[0]) {
        /* One destination, or a list separated by commas. */
        char list[sizeof(cfg->monitor_udp)], *save = NULL;

        snprintf(list, sizeof(list), "%s", cfg->monitor_udp);
        for (char *tok = strtok_r(list, ",", &save); tok;
             tok = strtok_r(NULL, ",", &save)) {
            char host[100];
            uint16_t port;
            size_t n;

            while (*tok == ' ' || *tok == '\t')
                tok++;
            n = strlen(tok);
            while (n && (tok[n - 1] == ' ' || tok[n - 1] == '\t'))
                tok[--n] = '\0';
            if (!n)
                continue;
            if (st->nmon == FD_MON_MAX) {
                fd_log(FD_LOG_ERROR, "monitor_udp: more than %d "
                       "destinations", FD_MON_MAX);
                goto fail;
            }
            if (fart_monitor_parse_addr(tok, host, sizeof(host),
                                        &port) != 0) {
                fd_log(FD_LOG_ERROR, "monitor_udp '%s': expected host:port, "
                       "host or :port", tok);
                goto fail;
            }
            st->mon[st->nmon] = fart_monitor_open_udp(host, port);
            if (!st->mon[st->nmon]) {
                fd_log(FD_LOG_ERROR, "monitor %s port %u: %s", host, port,
                       strerror(errno));
                goto fail;
            }
            st->nmon++;
            fd_log(FD_LOG_INFO, "monitor: MPDUs to UDP %s port %u", host,
                   port);
        }
    }

    if (cfg->burst_log[0]) {
        char err[300];

        if (fd_blog_start(st, cfg->burst_log, cfg->burst_log_bytes, err,
                          sizeof(err)) != 0) {
            fd_log(FD_LOG_ERROR, "%s", err);
            goto fail;
        }
    }

    /* Debug tap: the samples that the PHY gets, as complex float32. */
    if (cfg->iq_tap[0]) {
        st->iq_tap = fopen(cfg->iq_tap, "wb");
        if (!st->iq_tap) {
            fd_log(FD_LOG_ERROR, "iq_tap %s: %s", cfg->iq_tap,
                   strerror(errno));
            goto fail;
        }
        setvbuf(st->iq_tap, NULL, _IOFBF, 1 << 20);
        snprintf(st->iq_tap_path, sizeof(st->iq_tap_path), "%s", cfg->iq_tap);
        fd_log(FD_LOG_WARN, "iq_tap: all RX samples go to %s (%u bytes "
               "per second)", cfg->iq_tap, 8u * st->info.sample_rate);
    }

    /* TX watchdog: the longest burst the MAC may send, plus 10 %. */
    burst_us = cfg->tx_watchdog_ms ? (uint64_t)cfg->tx_watchdog_ms * 1000u :
               (uint64_t)(mc.max_burst_us ? mc.max_burst_us :
                          FART_MAC_DEF_MAX_BURST_US) * 11u / 10u;
    st->wd_us = burst_us;
    st->wd_samples = fart_us_to_samples(burst_us, st->info.sample_rate);

    /* IP adapter */
    if (cfg->ipv4_prefix)
        set_own_ip(st, ip_be(cfg->ipv4), cfg->ipv4_prefix);
    for (unsigned i = 0; i < cfg->npeers; i++) {
        if (cfg->peer[i].v6)
            fart_ip6map_set(&st->ip6map, cfg->peer[i].ipv6,
                            cfg->peer[i].len6, cfg->peer[i].addr, 1);
        else
            fart_ipmap_set_prefix(&st->ipmap, cfg->peer[i].ipv4,
                                  cfg->peer[i].len4, cfg->peer[i].addr, 1, 0);
    }
    st->ip6_on = cfg->ipv6_mode != FD_IPV6_OFF;
    st->ula_on = st->ip6_on && cfg->ula && cfg->callsign[0] &&
                 fart_ula_from_callsign(cfg->callsign, st->ula) == 0;
    st->ip6_gw = cfg->ipv6_gateway;
    pool_radio_prefix(st);
    st->hc_on = st->pp.hc;
    st->mtu = cfg->mtu ? cfg->mtu : 1500;
    if (st->mtu > fart_mac_max_msdu(st->mac)) {
        if (cfg->mtu)
            fd_log(FD_LOG_WARN, "mtu %u is larger than the largest MSDU: "
                   "using %zu", cfg->mtu, fart_mac_max_msdu(st->mac));
        st->mtu = (uint32_t)fart_mac_max_msdu(st->mac);
    }
    /* Queue of the interface: about 1.5 s of airtime of full frames, so
     * that TCP sees a loss before the delay grows to many seconds. */
    st->txqueuelen = cfg->txqueuelen;
    if (!st->txqueuelen) {
        double frame_s = (double)st->phy->ops->airtime(st->phy, st->mtu + 13u) /
                         st->info.sample_rate;
        st->txqueuelen = (uint32_t)ceil(1.5 / frame_s);
        if (st->txqueuelen < 4)
            st->txqueuelen = 4;
        if (st->txqueuelen > 100)
            st->txqueuelen = 100;
    }
    if (cfg->tun) {
        st->tun_fd = fd_tun_open(st->cfg.tun_name, sizeof(st->cfg.tun_name));
        if (st->tun_fd < 0) {
            fd_log(FD_LOG_ERROR, "TUN %s: %s (CAP_NET_ADMIN is needed; "
                   "--no-tun runs without the interface)", cfg->tun_name,
                   strerror(errno));
            goto fail;
        }
        if (cfg->configure_if && if_configure(st) != 0)
            goto fail;
    }
    st->lan.sock = -1;
    lan_start(st);
    fd_uplink_open(st);

    if (fd_ctl_open(st) != 0)
        goto fail;

    fd_log(FD_LOG_INFO, "station %s, callsign %s, address %s, network "
           "0x%04x", cfg->name, cfg->callsign[0] ? cfg->callsign : "(none)",
           cfg->address ? "fixed" : "automatic", cfg->network_id);
    fd_log(FD_LOG_INFO, "radio: %u S/s, %u samples per block (%.2f ms), "
           "%s %s", st->info.sample_rate, st->info.block_len,
           1e3 * st->info.block_len / st->info.sample_rate, cfg->backend,
           (fd_backend_flags(cfg->backend) & FD_BACKEND_MEDIUM) ?
           cfg->medium : "");
    fd_log(FD_LOG_INFO, "phy: profile %u %s, %.1f kbit/s raw, largest MPDU "
           "%zu bytes", st->phy_info.phy_id, st->phy_info.name,
           st->phy_info.raw_bit_rate / 1e3, st->phy_info.max_frame_len);
    fd_log(FD_LOG_INFO, "phy: burst peak %.3f of full scale in I or Q; a TX "
           "DC correction up to %.3f fits at tx_level %.2f",
           st->burst_peak,
           fmax(0.0, 1.0 / (cfg->tx_level > 0 ? cfg->tx_level : 0.5) -
                     st->burst_peak),
           cfg->tx_level > 0 ? cfg->tx_level : 0.5);
    if (st->pp.agg_max_frames > 1)
        fd_log(FD_LOG_INFO, "mac: aggregation up to %u MPDUs, %u ms",
               st->pp.agg_max_frames,
               st->pp.agg_max_airtime_ms ? st->pp.agg_max_airtime_ms
                   : FART_MAC_DEF_AGG_AIRTIME_US / 1000u);
    if (st->tun_fd >= 0)
        fd_log(FD_LOG_INFO, "net: %s, mtu %u, txqueuelen %u, %u.%u.%u.%u/%u%s",
               st->cfg.tun_name, st->mtu, st->txqueuelen, cfg->ipv4[0], cfg->ipv4[1],
               cfg->ipv4[2], cfg->ipv4[3], cfg->ipv4_prefix,
               cfg->configure_if ? "" : " (interface not configured by fartd)");
    else
        fd_log(FD_LOG_INFO, "net: no TUN interface");
    {
        char p6[INET6_ADDRSTRLEN] = "none";
        uint8_t a[16] = { 0 };

        memcpy(a, st->prefix6, 8);
        if (st->has_prefix6)
            inet_ntop(AF_INET6, a, p6, sizeof(p6));
        fd_log(FD_LOG_INFO, "net: IPv6 %s, radio prefix %s%s; header "
               "compression %s (profile %u)", st->ip6_on ? "on" : "off", p6,
               st->has_prefix6 ? "/64" : "", st->hc_on ? "on" : "off",
               prof->id);
    }
    return st;
nomem:
    fd_log(FD_LOG_ERROR, "out of memory");
fail:
    fd_station_close(st);
    return NULL;
}

void fd_station_close(struct fd_station *st)
{
    if (!st)
        return;
    fd_ctl_close(st);
    fd_uplink_close(st);
    fd_lan6_close(st);
    /* the "no route" routes are on the loopback: they would stay */
    if (st->ula_set)
        fd_if6_route_dev("lo", false, st->ula, FART_ULA_LEN, NULL,
                         st->ula_metric, true);
    if (st->deleg_set && st->tun_fd >= 0 && st->cfg.configure_if)
        fd_if6_route_dev("lo", false, st->deleg, st->deleg_len, NULL, 1024,
                         true);
    for (unsigned i = 0; i < st->nmon; i++)
        fart_monitor_close(st->mon[i]);
    fd_iqtap_stop(st);
    fd_blog_stop(st);
    fd_rec_free(&st->rec);
    fd_spec_free(&st->spec);
    if (st->radio)
        fart_radio_close(st->radio);
    if (st->ctl_owned && st->radio_ctl)
        st->radio_ctl->ops->close(st->radio_ctl);
    if (st->tun_fd >= 0)
        close(st->tun_fd);
    if (st->mac) {
        fd_auth_state_save(st, true);
        fart_mac_destroy(st->mac);
    }
    if (st->phy)
        st->phy->ops->destroy(st->phy);
    txphy_free(st);
    if (st->energy)
        fart_fe_energy_destroy(st->energy);
    fart_keydb_free(&st->keydb);
    fart_key_wipe(&st->key);
    for (int i = 0; i < FD_RXQ_MAX; i++)
        free(st->rxq[i].data);
    free(st->burst);
    free(st->txblock);
    free(st->zeros);
    free(st->dpd);
    free(st);
}
