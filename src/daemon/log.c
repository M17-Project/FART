/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "log.h"

int fd_log_level = FD_LOG_INFO;
static char log_name[32] = "fartd";

static const char *const names[] = { "error", "warn", "info", "debug",
                                     "trace" };

void fd_log_set_name(const char *name)
{
    snprintf(log_name, sizeof(log_name), "%s", name);
}

int fd_log_parse_level(const char *s)
{
    for (int i = 0; i <= FD_LOG_TRACE; i++)
        if (!strcmp(s, names[i]))
            return i;
    if (s[0] >= '0' && s[0] <= '4' && s[1] == '\0')
        return s[0] - '0';
    return -1;
}

const char *fd_log_level_name(int level)
{
    if (level < 0 || level > FD_LOG_TRACE)
        return "?";
    return names[level];
}

void fd_log(int level, const char *fmt, ...)
{
    char line[512];
    struct timespec ts;
    struct tm tm;
    va_list ap;

    if (level > fd_log_level)
        return;
    clock_gettime(CLOCK_REALTIME, &ts);
    localtime_r(&ts.tv_sec, &tm);
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    /* One write per line: the logs of several stations can share a pipe. */
    fprintf(stderr, "%02d:%02d:%02d.%03ld fartd[%s] %s: %s\n", tm.tm_hour,
            tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000000, log_name,
            names[level], line);
}
