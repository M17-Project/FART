/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fartd log: lines on stderr with a level and the station name. */
#ifndef FARTD_LOG_H
#define FARTD_LOG_H

enum fd_log_level {
    FD_LOG_ERROR = 0,
    FD_LOG_WARN  = 1,
    FD_LOG_INFO  = 2,
    FD_LOG_DEBUG = 3, /* MSDUs, neighbours, control commands */
    FD_LOG_TRACE = 4, /* every burst                         */
};

extern int fd_log_level;

void fd_log_set_name(const char *name);
/* "error", "warn", "info", "debug", "trace" or 0..4. Returns -1 if bad. */
int  fd_log_parse_level(const char *s);
const char *fd_log_level_name(int level);

void fd_log(int level, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

#endif /* FARTD_LOG_H */
