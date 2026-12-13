/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "harness.h"

#ifndef CHANNELD_BIN
#error "CHANNELD_BIN must name the fart-channeld binary"
#endif

int th_failures;

double th_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

int th_chan_ctl(struct th_chan *c, const char *cmd, char *reply, size_t len)
{
    struct sockaddr_un sa;
    struct pollfd pfd;
    char tmp[16384];
    ssize_t n;
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);

    if (!reply) {
        reply = tmp;
        len = sizeof(tmp);
    }
    reply[0] = '\0';
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    memcpy(sa.sun_path, c->ctl, sizeof(c->ctl));
    if (fd < 0 || connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        if (fd >= 0)
            close(fd);
        return -1;
    }
    if (send(fd, cmd, strlen(cmd), MSG_NOSIGNAL) < 0) {
        close(fd);
        return -1;
    }
    pfd.fd = fd;
    pfd.events = POLLIN;
    if (poll(&pfd, 1, 5000) <= 0) {
        close(fd);
        return -1;
    }
    n = recv(fd, reply, len - 1, 0);
    close(fd);
    if (n <= 0)
        return -1;
    reply[n] = '\0';
    return strncmp(reply, "ok", 2) ? -1 : 0;
}

int th_chan_start(struct th_chan *c, const char *ini, const char *const *extra)
{
    const char *tmp = getenv("TMPDIR");
    const char *argv[64];
    int argc = 0;
    FILE *f;

    memset(c, 0, sizeof(*c));
    if (!tmp || !*tmp || strlen(tmp) > 60)
        tmp = "/tmp"; /* keep socket paths short (sun_path) */
    snprintf(c->dir, sizeof(c->dir), "%s/fart-chan-XXXXXX", tmp);
    if (!mkdtemp(c->dir)) {
        perror("mkdtemp");
        return -1;
    }
    snprintf(c->sock, sizeof(c->sock), "%s/m.sock", c->dir);
    snprintf(c->ctl, sizeof(c->ctl), "%s/m.sock.ctl", c->dir);
    snprintf(c->ini, sizeof(c->ini), "%s/medium.ini", c->dir);
    f = fopen(c->ini, "w");
    if (!f)
        return -1;
    if (ini)
        fputs(ini, f);
    fclose(f);

    argv[argc++] = CHANNELD_BIN;
    argv[argc++] = "-c";
    argv[argc++] = c->ini;
    argv[argc++] = "-s";
    argv[argc++] = c->sock;
    if (!getenv("TH_VERBOSE"))
        argv[argc++] = "-q";
    for (; extra && *extra && argc < 62; extra++)
        argv[argc++] = *extra;
    argv[argc] = NULL;

    c->pid = fork();
    if (c->pid < 0)
        return -1;
    if (c->pid == 0) {
        execv(argv[0], (char *const *)argv);
        perror("execv");
        _exit(127);
    }
    for (int i = 0; i < 500; i++) {
        int st;
        if (th_chan_ctl(c, "block", NULL, 0) == 0)
            return 0;
        if (waitpid(c->pid, &st, WNOHANG) == c->pid) {
            fprintf(stderr, "fart-channeld exited early (status %d)\n", st);
            c->pid = 0;
            return -1;
        }
        usleep(10000);
    }
    fprintf(stderr, "fart-channeld did not start\n");
    return -1;
}

static void rm_dir(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    char p[400];

    if (!d)
        return;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
        unlink(p);
    }
    closedir(d);
    rmdir(dir);
}

int th_chan_stop(struct th_chan *c)
{
    int st = 0;

    if (c->pid > 0) {
        kill(c->pid, SIGTERM);
        waitpid(c->pid, &st, 0);
        c->pid = 0;
    }
    if (c->dir[0] && !getenv("TH_KEEP"))
        rm_dir(c->dir);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128;
}

int th_open(struct th_chan *c, fart_radio_t **r, const char *const *names,
            unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        r[i] = fart_radio_virtual_open(c->sock, names[i]);
        if (!r[i]) {
            fprintf(stderr, "open %s: %s\n", names[i], strerror(errno));
            return -1;
        }
    }
    return 0;
}

int th_step(fart_radio_t **r, unsigned n, const fart_cf32_t *const *tx,
            struct fart_radio_block *blk)
{
    struct fart_radio_block tmp;

    for (unsigned i = 0; i < n; i++)
        if (fart_radio_recv(r[i], blk ? &blk[i] : &tmp) < 0)
            return -1;
    for (unsigned i = 0; i < n; i++) {
        const fart_cf32_t *x = tx ? tx[i] : NULL;
        if (fart_radio_send(r[i], x != NULL, x) < 0)
            return -1;
    }
    return 0;
}

int th_result(const char *name)
{
    if (th_failures) {
        fprintf(stderr, "%s: %d check(s) failed\n", name, th_failures);
        return 1;
    }
    printf("%s: ok\n", name);
    return 0;
}
