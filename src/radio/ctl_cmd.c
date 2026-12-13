/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Radio control through a helper process (fart/radio.h). The helper owns
 * the RF path; this file sends "tx", "rx" and the other requests of the
 * station and of the keyer (an observed burst, fart_radio_observe()) and
 * reads the answer.
 * The helper sees the end of its input when this process exits, in any
 * way, and then goes to receive state.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "radio_internal.h"

/* Time limit for the answer to one request. */
#define CTL_REPLY_TIMEOUT_MS 500

struct ctl_cmd {
    struct fart_radio_ctl base;
    int fd;
    pid_t pid;
    pthread_mutex_t mu;   /* one request at a time: the radio thread and
                             the station thread both ask the helper */
    char buf[256];
    size_t len;
};

static int64_t now_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* Read one line (without the newline) into line. 0, or -1 with errno. */
static int read_line(struct ctl_cmd *c, char *line, size_t cap,
                     unsigned timeout_ms)
{
    int64_t deadline = now_ms() + timeout_ms;

    for (;;) {
        char *nl = memchr(c->buf, '\n', c->len);
        struct pollfd pfd = { .fd = c->fd, .events = POLLIN };
        int64_t left;
        ssize_t n;

        if (nl) {
            size_t l = (size_t)(nl - c->buf);
            size_t copy = l < cap - 1 ? l : cap - 1;

            memcpy(line, c->buf, copy);
            line[copy] = '\0';
            c->len -= l + 1;
            memmove(c->buf, nl + 1, c->len);
            return 0;
        }
        if (c->len == sizeof(c->buf)) {
            errno = EPROTO;
            return -1;
        }
        left = deadline - now_ms();
        if (left <= 0) {
            errno = ETIMEDOUT;
            return -1;
        }
        n = poll(&pfd, 1, (int)left);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            continue;
        n = recv(c->fd, c->buf + c->len, sizeof(c->buf) - c->len, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0) {
            errno = EPIPE;
            return -1;
        }
        c->len += (size_t)n;
    }
}

static int cmd_request(fart_radio_ctl_t *ctl, const char *request,
                       char *reply, size_t reply_cap)
{
    struct ctl_cmd *c = (struct ctl_cmd *)ctl;
    char line[128];
    int n, err = 0;

    if (reply && reply_cap)
        reply[0] = '\0';
    n = snprintf(line, sizeof(line), "%s\n", request);
    if (n < 0 || (size_t)n >= sizeof(line)) {
        errno = EINVAL;
        return -1;
    }
    pthread_mutex_lock(&c->mu);
    if (send(c->fd, line, (size_t)n, MSG_NOSIGNAL) != n)
        err = errno ? errno : EPIPE;
    else if (read_line(c, line, sizeof(line), CTL_REPLY_TIMEOUT_MS) != 0)
        err = errno;
    pthread_mutex_unlock(&c->mu);
    if (err) {
        errno = err;
        return -1;
    }
    if (strncmp(line, "ok", 2) != 0) {
        /* "err TEXT": hand the text to the caller. */
        if (reply && reply_cap)
            snprintf(reply, reply_cap, "%s",
                     strncmp(line, "err ", 4) == 0 ? line + 4 : line);
        errno = strcmp(line, "err in transmit state") ? EIO : EBUSY;
        return -1;
    }
    if (reply && reply_cap)
        snprintf(reply, reply_cap, "%s", line[2] == ' ' ? line + 3 : "");
    return 0;
}

static int cmd_set_tx(fart_radio_ctl_t *ctl, bool tx)
{
    return cmd_request(ctl, tx ? "tx" : "rx", NULL, 0);
}

static void cmd_close(fart_radio_ctl_t *ctl)
{
    struct ctl_cmd *c = (struct ctl_cmd *)ctl;
    int status;

    /* End of input: the helper goes to receive state and exits. */
    shutdown(c->fd, SHUT_WR);
    for (int i = 0; i < 200; i++) {
        if (waitpid(c->pid, &status, WNOHANG) != 0)
            goto out;
        usleep(10000);
    }
    kill(c->pid, SIGTERM);
    waitpid(c->pid, &status, 0);
out:
    close(c->fd);
    pthread_mutex_destroy(&c->mu);
    free(c);
}

static const struct fart_radio_ctl_ops cmd_ops = {
    .set_tx = cmd_set_tx,
    .request = cmd_request,
    .close = cmd_close,
};

fart_radio_ctl_t *fart_radio_ctl_cmd_open(const char *command,
                                          unsigned ready_timeout_ms)
{
    struct ctl_cmd *c;
    char line[128];
    int sv[2], err;
    pid_t pid;

    if (!command || !*command) {
        errno = EINVAL;
        return NULL;
    }
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
        return NULL;
    pid = fork();
    if (pid < 0) {
        err = errno;
        close(sv[0]);
        close(sv[1]);
        errno = err;
        return NULL;
    }
    if (pid == 0) {
        /* Child: the socket is stdin and stdout, stderr stays. */
        dup2(sv[1], STDIN_FILENO);
        dup2(sv[1], STDOUT_FILENO);
        execl("/bin/sh", "sh", "-c", command, (char *)NULL);
        _exit(127);
    }
    close(sv[1]);
    c = calloc(1, sizeof(*c));
    if (!c) {
        close(sv[0]);
        kill(pid, SIGTERM);
        waitpid(pid, NULL, 0);
        errno = ENOMEM;
        return NULL;
    }
    c->base.ops = &cmd_ops;
    c->fd = sv[0];
    c->pid = pid;
    pthread_mutex_init(&c->mu, NULL);
    if (read_line(c, line, sizeof(line),
                  ready_timeout_ms ? ready_timeout_ms : 5000) != 0) {
        err = errno;
        goto fail;
    }
    if (strcmp(line, "ready") != 0) {
        err = EPROTO;
        goto fail;
    }
    return &c->base;

fail:
    cmd_close(&c->base);
    errno = err;
    return NULL;
}
