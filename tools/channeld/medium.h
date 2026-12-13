/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fart-channeld: the virtual RF medium (lockstep block engine). */
#ifndef CH_MEDIUM_H
#define CH_MEDIUM_H

#include "config.h"

enum ch_log_level { CH_LOG_ERR = 0, CH_LOG_WARN, CH_LOG_INFO, CH_LOG_DEBUG };

extern int ch_log_verbosity; /* messages up to this level are printed */
void ch_log(int level, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

/*
 * Build a fresh configuration (file + command line) for "reload" and
 * SIGHUP. Returns 0, or -1 with a message in err.
 */
typedef int (*ch_reload_fn)(void *user, struct ch_config *out, char *err,
                            size_t errlen);

/*
 * Run the medium until SIGINT/SIGTERM, "quit" on the control socket or
 * stop_after_blocks. `cfg` must be finished (ch_config_finish). Reload
 * takes only the link rules, station rules, noise floor and the log/stat
 * settings from the new configuration; sample_rate, block_len, mode,
 * seed and sockets stay. Returns a process exit code.
 */
int ch_medium_run(struct ch_config *cfg, ch_reload_fn reload, void *user);

#endif /* CH_MEDIUM_H */
