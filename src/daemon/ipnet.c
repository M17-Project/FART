/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * IPv6 on radio0: addresses, routes and the kernel settings of the
 * interface, with ioctl() and /proc/sys like the IPv4 part in station.c
 * (no netlink, no external tools).
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/route.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "log.h"
#include "station.h"

/* struct in6_ifreq of <linux/ipv6.h>, which does not mix well with the
 * headers of the C library */
struct fd_in6_ifreq {
    struct in6_addr addr;
    uint32_t prefixlen;
    int ifindex;
};

static void a6_str(const uint8_t *a, char *buf, size_t len)
{
    if (!inet_ntop(AF_INET6, a, buf, (socklen_t)len))
        snprintf(buf, len, "?");
}

/* Write one value into /proc/sys/net/ipv6/conf/<radio0>/<key>. */
static int if6_sysctl(struct fd_station *st, const char *key, const char *val)
{
    char path[128];
    FILE *f;
    int rc;

    snprintf(path, sizeof(path), "/proc/sys/net/ipv6/conf/%s/%s",
             st->cfg.tun_name, key);
    f = fopen(path, "w");
    if (!f)
        return -1;
    rc = fputs(val, f) < 0 ? -1 : 0;
    if (fclose(f) != 0)
        rc = -1;
    return rc;
}

/*
 * Before the link goes up. The kernel would give a TUN interface a
 * random link-local address and send router solicitations, MLD reports
 * and duplicate address detection on it. On radio0 the link-local
 * address comes from the node address, and none of these messages has a
 * use on a link without link-layer addresses: switch them off. The IP
 * adapter drops such messages anyway (fart_ip6_is_nd()); this keeps the
 * counters quiet.
 */
void fd_if6_prepare(struct fd_station *st)
{
    if (!st->ip6_on) {
        if (if6_sysctl(st, "disable_ipv6", "1") != 0)
            fd_log(FD_LOG_DEBUG, "%s: cannot disable IPv6: %s",
                   st->cfg.tun_name, strerror(errno));
        return;
    }
    if (if6_sysctl(st, "disable_ipv6", "0") != 0 ||
        if6_sysctl(st, "addr_gen_mode", "1") != 0) {
        fd_log(FD_LOG_WARN, "%s: IPv6 settings of the interface: %s",
               st->cfg.tun_name, strerror(errno));
    }
    if (!st->cfg.nd_filter)
        return; /* measurement: the kernel talks as on any other link */
    if6_sysctl(st, "accept_ra", "0");
    if6_sysctl(st, "autoconf", "0");
    if6_sysctl(st, "router_solicitations", "0");
    if6_sysctl(st, "accept_dad", "0");
}

/* Add (add = true) or remove one address of the interface ifname. */
int fd_if6_addr_dev(const char *ifname, bool add, const uint8_t a[16],
                    unsigned plen)
{
    struct fd_in6_ifreq r;
    int s = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    char buf[INET6_ADDRSTRLEN];
    int rc = -1;

    a6_str(a, buf, sizeof(buf));
    memset(&r, 0, sizeof(r));
    memcpy(&r.addr, a, 16);
    r.prefixlen = plen;
    r.ifindex = (int)if_nametoindex(ifname);
    if (s >= 0 && r.ifindex > 0 &&
        (ioctl(s, add ? SIOCSIFADDR : SIOCDIFADDR, &r) == 0 ||
         (add && errno == EEXIST) || (!add && errno == EADDRNOTAVAIL)))
        rc = 0;
    if (rc)
        fd_log(FD_LOG_ERROR, "%s: %s %s/%u: %s", ifname,
               add ? "add" : "remove", buf, plen, strerror(errno));
    else
        fd_log(FD_LOG_INFO, "%s: %s %s/%u", ifname,
               add ? "address" : "removed", buf, plen);
    if (s >= 0)
        close(s);
    return rc;
}

int fd_if6_addr(struct fd_station *st, bool add, const uint8_t a[16],
                unsigned plen)
{
    return fd_if6_addr_dev(st->cfg.tun_name, add, a, plen);
}

/* Put the address on the interface if it is not there. Returns 1 when
 * it was missing, 0 when it was there, -1 when it cannot be added. */
int fd_if6_addr_ensure(const char *ifname, const uint8_t a[16], unsigned plen)
{
    struct fd_in6_ifreq r;
    int s = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    int rc = -1;

    memset(&r, 0, sizeof(r));
    memcpy(&r.addr, a, 16);
    r.prefixlen = plen;
    r.ifindex = (int)if_nametoindex(ifname);
    if (s >= 0 && r.ifindex > 0) {
        if (ioctl(s, SIOCSIFADDR, &r) == 0)
            rc = 1;
        else if (errno == EEXIST)
            rc = 0;
    }
    if (s >= 0)
        close(s);
    return rc;
}

/* Add or remove a route of the interface ifname: through gw (a
 * link-local address), or through the interface when gw is NULL. With
 * reject the kernel answers the datagrams for the prefix with "no
 * route" (the interface is then the loopback). */
int fd_if6_route_dev(const char *ifname, bool add, const uint8_t net[16],
                     unsigned plen, const uint8_t gw[16], unsigned metric,
                     bool reject)
{
    struct in6_rtmsg rt;
    int s = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    char a[INET6_ADDRSTRLEN], g[INET6_ADDRSTRLEN];
    int rc = -1;

    memset(&rt, 0, sizeof(rt));
    memcpy(&rt.rtmsg_dst, net, 16);
    rt.rtmsg_dst_len = (uint16_t)plen;
    if (gw)
        memcpy(&rt.rtmsg_gateway, gw, 16);
    rt.rtmsg_flags = RTF_UP | (gw ? RTF_GATEWAY : 0) |
                     (reject ? RTF_REJECT : 0);
    rt.rtmsg_metric = metric;
    rt.rtmsg_ifindex = (int)if_nametoindex(ifname);
    a6_str(net, a, sizeof(a));
    if (reject)
        snprintf(g, sizeof(g), "nowhere (reject)");
    else if (gw)
        a6_str(gw, g, sizeof(g));
    else
        snprintf(g, sizeof(g), "%s", ifname);
    if (s >= 0 && rt.rtmsg_ifindex > 0 &&
        (ioctl(s, add ? SIOCADDRT : SIOCDELRT, &rt) == 0 ||
         (add && errno == EEXIST) || (!add && errno == ESRCH)))
        rc = 0;
    if (rc)
        fd_log(FD_LOG_ERROR, "%s: route %s/%u via %s: %s", ifname,
               a, plen, g, strerror(errno));
    else
        fd_log(FD_LOG_INFO, "%s: %s %s/%u via %s", ifname,
               add ? "route" : "removed route", a, plen, g);
    if (s >= 0)
        close(s);
    return rc;
}

int fd_if6_route(struct fd_station *st, bool add, const uint8_t net[16],
                 unsigned plen, const uint8_t gw[16])
{
    return fd_if6_route_dev(st->cfg.tun_name, add, net, plen, gw, 1, false);
}

/* Remove the link-local addresses that fartd did not set (the kernel
 * makes one when addr_gen_mode could not be set before the link went
 * up). */
void fd_if6_flush_foreign_ll(struct fd_station *st)
{
    struct ifaddrs *ifa, *i;

    if (getifaddrs(&ifa) != 0)
        return;
    for (i = ifa; i; i = i->ifa_next) {
        const struct sockaddr_in6 *s6 = (const void *)i->ifa_addr;
        const uint8_t *a;

        if (!s6 || s6->sin6_family != AF_INET6 ||
            strcmp(i->ifa_name, st->cfg.tun_name))
            continue;
        a = s6->sin6_addr.s6_addr;
        if (fart_ip6_is_linklocal(a) &&
            !(st->ip6_ll_set && !memcmp(a, st->ip6_ll, 16)))
            fd_if6_addr(st, false, a, 64);
    }
    freeifaddrs(ifa);
}
