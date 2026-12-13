/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The forwarding settings of the kernel that fartd changes for the wired
 * network behind the station (lan6.c) and for the uplink of a hotspot or
 * the NAT of a client (uplink.c).
 *
 * Every setting is read before it is written. fartd puts back only a
 * value that it changed itself, so a value that the system set (for
 * example in /etc/sysctl.d) stays as it is, also at the end of fartd.
 * Two instances of fartd on one host therefore do not switch each other
 * off as long as the router sets the shared values itself.
 *
 * IPv4 forwarding is a setting of each interface: the kernel forwards a
 * datagram when the interface on which it came in has forwarding on
 * (net.ipv4.conf.IF.forwarding), so the global net.ipv4.ip_forward is
 * not needed. IPv6 has only the global switch that counts
 * (net.ipv6.conf.all.forwarding), and lan6.c and uplink.c share it
 * through a count of users in this process.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "log.h"
#include "station.h"

const char *fd_sysctl_root = "/proc/sys";

static struct fd_sysctl ip6fwd;
static unsigned ip6fwd_users;

int fd_sysctl_get(const char *key)
{
    char path[160], c;
    int fd, rc = -1;

    snprintf(path, sizeof(path), "%s/%s", fd_sysctl_root, key);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    if (read(fd, &c, 1) == 1)
        rc = (unsigned char)c;
    close(fd);
    return rc;
}

int fd_sysctl_set(struct fd_sysctl *s, const char *key, char val)
{
    int fd, rc = -1;
    char c = '?';

    if (s->set)
        return 0;
    if (snprintf(s->path, sizeof(s->path), "%s/%s", fd_sysctl_root, key) >=
        (int)sizeof(s->path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    fd = open(s->path, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return -1;
    if (read(fd, &c, 1) == 1) {
        rc = 0;
        if (c != val) {
            if (lseek(fd, 0, SEEK_SET) != 0 || write(fd, &val, 1) != 1) {
                rc = -1;
            } else {
                s->old = c;
                s->set = true;
                rc = 1;
            }
        }
    }
    close(fd);
    return rc;
}

void fd_sysctl_restore(struct fd_sysctl *s)
{
    int fd;

    if (!s->set)
        return;
    s->set = false;
    fd = open(s->path, O_WRONLY | O_CLOEXEC);
    if (fd < 0 || write(fd, &s->old, 1) != 1)
        fd_log(FD_LOG_WARN, "cannot put %s back to %c: %s", s->path, s->old,
               strerror(errno));
    if (fd >= 0)
        close(fd);
}

int fd_ip6fwd_get(void)
{
    if (ip6fwd_users == 0 &&
        fd_sysctl_set(&ip6fwd, "net/ipv6/conf/all/forwarding", '1') < 0) {
        fd_log(FD_LOG_WARN, "cannot switch IPv6 forwarding on (%s): %s",
               ip6fwd.path, strerror(errno));
        return -1;
    }
    ip6fwd_users++;
    return 0;
}

void fd_ip6fwd_put(void)
{
    if (ip6fwd_users == 0)
        return;
    if (--ip6fwd_users == 0)
        fd_sysctl_restore(&ip6fwd);
}

int fd_ip4fwd_set(struct fd_sysctl *s, const char *ifname)
{
    char key[80];
    int rc;

    snprintf(key, sizeof(key), "net/ipv4/conf/%s/forwarding", ifname);
    rc = fd_sysctl_set(s, key, '1');
    if (rc < 0)
        fd_log(FD_LOG_WARN, "cannot switch IPv4 forwarding on for %s (%s): "
               "%s", ifname, s->path, strerror(errno));
    return rc;
}
