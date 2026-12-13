/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Runs the system ping on the radio interface and hands over its lines. */
#ifndef FU_PINGER_H
#define FU_PINGER_H

#include <stdbool.h>
#include <sys/types.h>

struct fu_pinger {
    pid_t pid;                 /* 0 = not running */
    int fd;                    /* read end of stdout, -1 = closed */
    char buf[512];
    size_t blen;
    int status;                /* exit status after the end */
};

void fu_pinger_init(struct fu_pinger *p);

/* Start "CMD -n -O -I IFACE -c COUNT -i 1 -W 3 IP". Returns 0 or -1. */
int fu_pinger_start(struct fu_pinger *p, const char *cmd, const char *iface,
                    const char *ip, int count);

/*
 * Read what is there; call fn for each complete line. Returns 1 while the
 * process runs, 0 after it ended (the pipe is closed and it is reaped).
 */
int fu_pinger_read(struct fu_pinger *p, void (*fn)(const char *line, void *),
                   void *ctx);

/* Ask ping to stop (SIGINT: it prints its summary and exits). */
void fu_pinger_stop(struct fu_pinger *p);

/* Kill and reap at once (program exit). */
void fu_pinger_kill(struct fu_pinger *p);

#endif
