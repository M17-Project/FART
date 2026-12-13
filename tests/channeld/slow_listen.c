/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * LD_PRELOAD shim for the test channeld_listen: listen() waits 300 ms,
 * as a medium does that a loaded host stops between bind() and listen().
 */
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

int listen(int fd, int backlog)
{
    struct timespec ts = { 0, 300 * 1000 * 1000 };

    nanosleep(&ts, NULL);
    return (int)syscall(SYS_listen, fd, backlog);
}
