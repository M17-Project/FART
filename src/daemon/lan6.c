/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The wired network behind the station ([lan] interface): the Ethernet
 * or USB network of the laptop. The station is the IPv6 router of that
 * network. It has the address PREFIX::1 in every prefix of the network
 * and sends router advertisements (RFC 4861) with
 *   - the prefixes, for the address autoconfiguration of the hosts,
 *   - the routes that go through the station (RFC 4191): fc00::/7 for
 *     the unique local prefixes of all stations, the pool of the hotspot,
 *     and a default route when the station has one.
 *
 * The prefixes come from three origins: the unique local prefix of the
 * callsign (always there, also without any other station), the
 * configuration, and the hotspot (ACCEPT). A prefix that goes away is
 * advertised with the preferred lifetime 0 until its valid lifetime is
 * over: the hosts stop using it for new connections at once (RFC 4862,
 * Section 5.5.4).
 *
 * This file talks to the wired interface only. The radio link has no
 * router advertisements (fart_ip6_is_nd()).
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/icmp6.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "log.h"
#include "station.h"

#define RA_MIN_GAP_MS 1000.0   /* between two advertisements             */
#define RA_FAST_MS    3000.0   /* interval of the first ones after a change */
#define RA_FAST_COUNT 3u
#define RA_SOLICIT_MS 200.0    /* answer a solicitation after this       */
#define POLL_MS       100.0
#define DEPRECATED_MAX_S 7200u /* RFC 4862: a host keeps 2 h at most     */

static void p6(const uint8_t *a, char *buf, size_t len)
{
    if (!inet_ntop(AF_INET6, a, buf, (socklen_t)len))
        snprintf(buf, len, "?");
}

static void router_addr(const uint8_t prefix[16], uint8_t out[16])
{
    memcpy(out, prefix, 8);
    memset(out + 8, 0, 8);
    out[15] = 1;
}

/* An advertisement is due soon, and the next ones come fast. */
static void changed(struct fd_station *st)
{
    struct fd_lan6 *l = &st->lan;
    double now = fd_mono_ms(), at = now;

    if (!l->on)
        return;
    if (l->last_ra_ms > 0 && at < l->last_ra_ms + RA_MIN_GAP_MS)
        at = l->last_ra_ms + RA_MIN_GAP_MS;
    if (l->next_ra_ms == 0 || at < l->next_ra_ms)
        l->next_ra_ms = at;
    l->fast_left = RA_FAST_COUNT;
}

void fd_lan6_ra(struct fd_station *st, bool final, struct fart_ra *ra)
{
    static const uint8_t ula_all[16] = { 0xfc };
    struct fd_lan6 *l = &st->lan;
    uint32_t life = 3u * st->cfg.lan_ra_interval_s;
    double now = fd_mono_ms();

    memset(ra, 0, sizeof(*ra));
    ra->hop_limit = 64;
    ra->low_preference = true;
    if (l->def_route && !final)
        ra->router_lifetime_s = (uint16_t)(life > 9000 ? 9000 : life);
    ra->has_lladdr = l->has_mac;
    memcpy(ra->lladdr, l->mac, 6);
    ra->mtu = st->mtu && st->mtu < 1500 ? st->mtu : 1500;
    /* the prefixes in use first, then the deprecated ones */
    for (int dep = 0; dep < 2; dep++) {
        for (unsigned i = 0; i < FD_LAN6_PREFIXES; i++) {
            const struct fd_lan6_prefix *p = &l->p[i];
            struct fart_ra_prefix *o;

            if (!p->used || p->deprecated != (dep != 0) ||
                ra->nprefix >= FART_RA_PREFIX_MAX)
                continue;
            o = &ra->prefix[ra->nprefix++];
            memcpy(o->prefix, p->prefix, 16);
            o->len = 64;
            if (p->deprecated) {
                double left = (p->until_ms - now) / 1000.0;

                o->valid_s = left > 0 ? (uint32_t)left : 0;
                o->preferred_s = 0;
            } else {
                o->valid_s = p->valid_s;
                o->preferred_s = final ? 0 : p->preferred_s;
            }
        }
    }
    if (st->ula_on) {
        struct fart_ra_route *r = &ra->route[ra->nroute++];

        memcpy(r->prefix, ula_all, 16);
        r->len = 7;
        r->lifetime_s = final ? 0 : life;
    }
    if (l->route_len) {
        struct fart_ra_route *r = &ra->route[ra->nroute++];

        memcpy(r->prefix, l->route, 16);
        r->len = l->route_len;
        r->lifetime_s = final ? 0 : life;
    }
    if (l->old_route_len && ra->nroute < FART_RA_ROUTE_MAX) {
        struct fart_ra_route *r = &ra->route[ra->nroute++];

        memcpy(r->prefix, l->old_route, 16);
        r->len = l->old_route_len;
        r->lifetime_s = 0;
    }
}

/* The addresses of the station in its prefixes can get lost: the kernel
 * drops them when the interface goes down, and a network manager may
 * clean an interface that it configures. With an address goes the route
 * to its /64. Put them back before each periodic advertisement. */
static void addrs_ensure(struct fd_station *st)
{
    struct fd_lan6 *l = &st->lan;
    char buf[INET6_ADDRSTRLEN];
    uint8_t a[16];

    for (unsigned i = 0; i < FD_LAN6_PREFIXES; i++) {
        if (!l->p[i].used || l->p[i].deprecated)
            continue;
        router_addr(l->p[i].prefix, a);
        if (fd_if6_addr_ensure(st->cfg.lan_if, a, 64) == 1) {
            p6(a, buf, sizeof(buf));
            fd_log(FD_LOG_INFO, "%s: address %s/64 was gone, restored",
                   st->cfg.lan_if, buf);
        }
    }
}

static void send_ra(struct fd_station *st, bool final)
{
    struct fd_lan6 *l = &st->lan;
    struct sockaddr_in6 to;
    struct fart_ra ra;
    uint8_t msg[FART_RA_MAX_LEN];
    size_t n;

    fd_lan6_ra(st, final, &ra);
    n = fart_ra_build(&ra, msg, sizeof(msg));
    memset(&to, 0, sizeof(to));
    to.sin6_family = AF_INET6;
    inet_pton(AF_INET6, "ff02::1", &to.sin6_addr);
    to.sin6_scope_id = l->ifindex;
    if (n == 0 || sendto(l->sock, msg, n, 0, (struct sockaddr *)&to,
                         sizeof(to)) != (ssize_t)n) {
        /* the interface is down or has no link-local address yet (a USB
         * network without a host): try again at the next interval */
        fd_log(FD_LOG_DEBUG, "%s: router advertisement: %s", st->cfg.lan_if,
               strerror(errno));
    } else {
        l->ra_tx++;
    }
    l->last_ra_ms = fd_mono_ms();
}

/* Forget the deprecated prefixes whose valid lifetime is over. */
static void expire(struct fd_station *st, double now)
{
    struct fd_lan6 *l = &st->lan;

    for (unsigned i = 0; i < FD_LAN6_PREFIXES; i++)
        if (l->p[i].used && l->p[i].deprecated && now >= l->p[i].until_ms)
            l->p[i].used = false;
    if (l->old_route_len && now >= l->old_route_until_ms)
        l->old_route_len = 0;
}

void fd_lan6_step(struct fd_station *st)
{
    struct fd_lan6 *l = &st->lan;
    double now;
    uint8_t buf[256];
    ssize_t n;

    if (!l->on)
        return;
    now = fd_mono_ms();
    if (now < l->poll_ms)
        return;
    l->poll_ms = now + POLL_MS;
    while ((n = recv(l->sock, buf, sizeof(buf), MSG_DONTWAIT)) > 0) {
        double at;

        if (!fart_icmp6_is_rs(buf, (size_t)n))
            continue;
        l->rs_rx++;
        at = now + RA_SOLICIT_MS;
        if (at < l->last_ra_ms + RA_MIN_GAP_MS)
            at = l->last_ra_ms + RA_MIN_GAP_MS;
        if (at < l->next_ra_ms)
            l->next_ra_ms = at;
    }
    expire(st, now);
    if (now >= l->next_ra_ms) {
        addrs_ensure(st);
        send_ra(st, false);
        if (l->fast_left) {
            l->fast_left--;
            l->next_ra_ms = now + RA_FAST_MS;
        } else {
            l->next_ra_ms = now + 1000.0 * st->cfg.lan_ra_interval_s;
        }
    }
}

void fd_lan6_prefix(struct fd_station *st, unsigned origin,
                    const uint8_t *prefix64, uint32_t valid_s,
                    uint32_t preferred_s)
{
    struct fd_lan6 *l = &st->lan;
    struct fd_lan6_prefix *cur = NULL, *same = NULL, *slot = NULL;
    double now = fd_mono_ms();
    uint8_t net[16], a[16];
    char buf[INET6_ADDRSTRLEN];

    if (!l->on)
        return;
    if (prefix64) {
        memcpy(net, prefix64, 8);
        memset(net + 8, 0, 8);
    }
    for (unsigned i = 0; i < FD_LAN6_PREFIXES; i++) {
        struct fd_lan6_prefix *p = &l->p[i];

        if (!p->used) {
            if (!slot)
                slot = p;
            continue;
        }
        if (prefix64 && !memcmp(p->prefix, net, 16))
            same = p;
        else if (p->origin == origin && !p->deprecated)
            cur = p;
    }
    if (cur) {
        /* replaced or withdrawn: no new connections from it */
        uint32_t left = cur->valid_s < DEPRECATED_MAX_S ? cur->valid_s
                                                        : DEPRECATED_MAX_S;

        cur->deprecated = true;
        cur->until_ms = now + 1000.0 * left;
        router_addr(cur->prefix, a);
        fd_if6_addr_dev(st->cfg.lan_if, false, a, 64);
        p6(cur->prefix, buf, sizeof(buf));
        fd_log(FD_LOG_INFO, "%s: prefix %s/64 deprecated, advertised for "
               "%u s more", st->cfg.lan_if, buf, left);
        changed(st);
    }
    if (!prefix64)
        return;
    if (same && !same->deprecated && same->origin == origin &&
        same->valid_s == valid_s && same->preferred_s == preferred_s)
        return;
    if (!same && !slot) {
        /* full: the deprecated prefix that ends first makes room */
        for (unsigned i = 0; i < FD_LAN6_PREFIXES; i++)
            if (l->p[i].deprecated &&
                (!slot || l->p[i].until_ms < slot->until_ms))
                slot = &l->p[i];
        if (!slot) {
            fd_log(FD_LOG_WARN, "%s: too many prefixes", st->cfg.lan_if);
            return;
        }
    }
    if (!same) {
        same = slot;
        memset(same, 0, sizeof(*same));
        memcpy(same->prefix, net, 16);
    }
    same->used = true;
    same->origin = (uint8_t)origin;
    same->deprecated = false;
    same->valid_s = valid_s;
    same->preferred_s = preferred_s;
    router_addr(net, a);
    fd_if6_addr_dev(st->cfg.lan_if, true, a, 64);
    changed(st);
}

void fd_lan6_default(struct fd_station *st, bool on)
{
    if (st->cfg.lan_default == FD_LAN_DEFAULT_YES)
        on = true;
    else if (st->cfg.lan_default == FD_LAN_DEFAULT_NO)
        on = false;
    if (st->lan.def_route == on)
        return;
    st->lan.def_route = on;
    changed(st);
}

void fd_lan6_route(struct fd_station *st, const uint8_t *prefix, unsigned len)
{
    struct fd_lan6 *l = &st->lan;
    uint8_t net[16] = { 0 };

    if (!prefix)
        len = 0;
    for (unsigned b = 0; b < len && b < 128; b++)
        net[b / 8] |= prefix[b / 8] & (uint8_t)(0x80u >> (b % 8));
    if (l->route_len == len && !memcmp(l->route, net, 16))
        return;
    if (l->route_len) {
        memcpy(l->old_route, l->route, 16);
        l->old_route_len = l->route_len;
        l->old_route_until_ms = fd_mono_ms() +
                                3000.0 * st->cfg.lan_ra_interval_s;
    }
    memcpy(l->route, net, 16);
    l->route_len = (uint8_t)len;
    if (l->old_route_len == len && !memcmp(l->old_route, net, 16))
        l->old_route_len = 0;
    changed(st);
}

int fd_lan6_open(struct fd_station *st)
{
    struct fd_lan6 *l = &st->lan;
    struct icmp6_filter flt;
    struct ipv6_mreq mreq;
    struct ifreq ifr;
    int hops = 255, off = 0, s;

    l->on = false;
    l->sock = -1;
    if (!st->cfg.lan_if[0] || !st->ip6_on)
        return 0;
    l->ifindex = if_nametoindex(st->cfg.lan_if);
    if (!l->ifindex) {
        if (!l->warned)
            fd_log(FD_LOG_WARN, "lan: no interface %s yet, waiting for it",
                   st->cfg.lan_if);
        l->warned = true;
        return -1;
    }
    l->warned = false;
    s = socket(AF_INET6, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK,
               IPPROTO_ICMPV6);
    if (s < 0) {
        fd_log(FD_LOG_ERROR, "lan: ICMPv6 socket: %s (CAP_NET_RAW?)",
               strerror(errno));
        return -1;
    }
    ICMP6_FILTER_SETBLOCKALL(&flt);
    ICMP6_FILTER_SETPASS(ND_ROUTER_SOLICIT, &flt);
    memset(&mreq, 0, sizeof(mreq));
    inet_pton(AF_INET6, "ff02::2", &mreq.ipv6mr_multiaddr);
    mreq.ipv6mr_interface = l->ifindex;
    if (setsockopt(s, IPPROTO_ICMPV6, ICMP6_FILTER, &flt, sizeof(flt)) != 0 ||
        setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, st->cfg.lan_if,
                   (socklen_t)strlen(st->cfg.lan_if) + 1) != 0 ||
        setsockopt(s, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, &hops,
                   sizeof(hops)) != 0 ||
        setsockopt(s, IPPROTO_IPV6, IPV6_UNICAST_HOPS, &hops,
                   sizeof(hops)) != 0 ||
        setsockopt(s, IPPROTO_IPV6, IPV6_MULTICAST_IF, &l->ifindex,
                   sizeof(l->ifindex)) != 0 ||
        setsockopt(s, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, &off,
                   sizeof(off)) != 0) {
        fd_log(FD_LOG_ERROR, "lan: %s: socket options: %s", st->cfg.lan_if,
               strerror(errno));
        close(s);
        return -1;
    }
    /* all-routers group, for the solicitations. Not fatal: a host then
     * waits for the next periodic advertisement. */
    if (setsockopt(s, IPPROTO_IPV6, IPV6_JOIN_GROUP, &mreq, sizeof(mreq)) != 0)
        fd_log(FD_LOG_WARN, "lan: %s: all-routers group: %s", st->cfg.lan_if,
               strerror(errno));
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, IFNAMSIZ, "%s", st->cfg.lan_if);
    if (ioctl(s, SIOCGIFHWADDR, &ifr) == 0 &&
        ifr.ifr_hwaddr.sa_family == 1 /* ARPHRD_ETHER */) {
        memcpy(l->mac, ifr.ifr_hwaddr.sa_data, 6);
        l->has_mac = true;
    }
    if (st->cfg.lan_forward && fd_ip6fwd_get() == 0)
        l->fwd_held = true;
    l->sock = s;
    l->on = true;
    fd_log(FD_LOG_INFO, "lan: IPv6 router of %s, advertisement every %u s",
           st->cfg.lan_if, st->cfg.lan_ra_interval_s);
    changed(st);
    return 0;
}

void fd_lan6_close(struct fd_station *st)
{
    struct fd_lan6 *l = &st->lan;
    uint8_t a[16];

    if (!l->on)
        return;
    /* the last word: no default route, no routes, no new connections
     * from the prefixes */
    send_ra(st, true);
    for (unsigned i = 0; i < FD_LAN6_PREFIXES; i++) {
        if (!l->p[i].used || l->p[i].deprecated)
            continue;
        router_addr(l->p[i].prefix, a);
        fd_if6_addr_dev(st->cfg.lan_if, false, a, 64);
    }
    if (l->fwd_held)
        fd_ip6fwd_put();
    l->fwd_held = false;
    close(l->sock);
    l->sock = -1;
    l->on = false;
}
