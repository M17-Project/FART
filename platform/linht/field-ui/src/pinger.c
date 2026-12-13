/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#include "pinger.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

void fu_pinger_init(struct fu_pinger *p)
{
    memset(p, 0, sizeof(*p));
    p->fd = -1;
}

int fu_pinger_start(struct fu_pinger *p, const char *cmd, const char *iface,
                    const char *ip, int count)
{
    int pfd[2];
    char cnt[16];

    if (p->pid > 0)
        return -1;
    if (pipe2(pfd, O_CLOEXEC) < 0)
        return -1;
    snprintf(cnt, sizeof(cnt), "%d", count);
    p->pid = fork();
    if (p->pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        p->pid = 0;
        return -1;
    }
    if (p->pid == 0) {
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        execlp(cmd, cmd, "-n", "-O", "-I", iface, "-c", cnt, "-i", "1",
               "-W", "3", ip, (char *)NULL);
        dprintf(STDOUT_FILENO, "exec %s: %s\n", cmd, strerror(errno));
        _exit(127);
    }
    close(pfd[1]);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    p->fd = pfd[0];
    p->blen = 0;
    p->status = 0;
    return 0;
}

int fu_pinger_read(struct fu_pinger *p, void (*fn)(const char *line, void *),
                   void *ctx)
{
    if (p->fd < 0 && p->pid == 0)
        return 0;
    while (p->fd >= 0) {
        ssize_t n = read(p->fd, p->buf + p->blen, sizeof(p->buf) - 1 - p->blen);
        if (n < 0 && (errno == EAGAIN || errno == EINTR))
            return 1;
        if (n <= 0) {
            close(p->fd);
            p->fd = -1;
            break;
        }
        p->blen += (size_t)n;
        p->buf[p->blen] = '\0';
        char *s = p->buf, *nl;
        while ((nl = strchr(s, '\n'))) {
            *nl = '\0';
            fn(s, ctx);
            s = nl + 1;
        }
        p->blen = strlen(s);
        memmove(p->buf, s, p->blen + 1);
        if (p->blen == sizeof(p->buf) - 1) /* a line too long: drop it */
            p->blen = 0;
    }
    if (p->pid > 0) {
        int st;
        if (waitpid(p->pid, &st, 0) == p->pid)
            p->status = WIFEXITED(st) ? WEXITSTATUS(st) : 128;
        p->pid = 0;
    }
    return 0;
}

void fu_pinger_stop(struct fu_pinger *p)
{
    if (p->pid > 0)
        kill(p->pid, SIGINT);
}

void fu_pinger_kill(struct fu_pinger *p)
{
    if (p->pid > 0) {
        kill(p->pid, SIGKILL);
        waitpid(p->pid, NULL, 0);
        p->pid = 0;
    }
    if (p->fd >= 0)
        close(p->fd);
    p->fd = -1;
}
