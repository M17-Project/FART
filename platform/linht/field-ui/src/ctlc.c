/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ctlc.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

void fu_ctl_init(struct fu_ctl *c, const char *path)
{
    c->path = path;
    c->fd = -1;
}

void fu_ctl_close(struct fu_ctl *c)
{
    if (c->fd >= 0)
        close(c->fd);
    c->fd = -1;
}

static int ctl_connect(struct fu_ctl *c)
{
    struct sockaddr_un sa;
    int fd;

    if (strlen(c->path) >= sizeof(sa.sun_path))
        return -1;
    fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strcpy(sa.sun_path, c->path);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        close(fd);
        return -1;
    }
    c->fd = fd;
    return 0;
}

static int try_cmd(struct fu_ctl *c, const char *cmd, char *reply,
                   size_t len, int timeout_ms)
{
    struct pollfd p = { .fd = c->fd, .events = POLLIN };
    ssize_t n;
    int r;

    if (send(c->fd, cmd, strlen(cmd), MSG_NOSIGNAL) < 0)
        return -1;
    do
        r = poll(&p, 1, timeout_ms);
    while (r < 0 && errno == EINTR);
    if (r <= 0)
        return -1;
    n = recv(c->fd, reply, len - 1, 0);
    if (n <= 0)
        return -1;
    reply[n] = '\0';
    return (int)n;
}

int fu_ctl_cmd(struct fu_ctl *c, const char *cmd, char *reply, size_t len,
               int timeout_ms)
{
    int n;

    if (len < 2)
        return -1;
    reply[0] = '\0';
    for (int attempt = 0; attempt < 2; attempt++) {
        if (c->fd < 0 && ctl_connect(c) < 0)
            return -1;
        n = try_cmd(c, cmd, reply, len, timeout_ms);
        if (n >= 0)
            return n;
        /* fartd restarted or a reply got lost: reconnect once. */
        fu_ctl_close(c);
    }
    return -1;
}
