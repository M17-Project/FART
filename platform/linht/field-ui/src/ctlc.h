/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Client of the fartd control socket (Unix SOCK_SEQPACKET). */
#ifndef FU_CTLC_H
#define FU_CTLC_H

#include <stddef.h>

struct fu_ctl {
    const char *path;
    int fd;                    /* -1 = not connected */
};

void fu_ctl_init(struct fu_ctl *c, const char *path);
void fu_ctl_close(struct fu_ctl *c);

/*
 * Send one command and wait up to timeout_ms for the answer. Connects
 * (again) when needed. Returns the reply length, or -1 (no fartd, no
 * answer). The reply is NUL-terminated.
 */
int fu_ctl_cmd(struct fu_ctl *c, const char *cmd, char *reply, size_t len,
               int timeout_ms);

#endif
