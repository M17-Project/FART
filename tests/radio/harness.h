/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Test harness: start fart-channeld in a temporary directory, talk to its
 * control socket, stop it. Used by tests/radio and tests/channeld.
 */
#ifndef FART_TEST_CHAN_HARNESS_H
#define FART_TEST_CHAN_HARNESS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/types.h>

#include "fart/radio.h"

extern int th_failures;

#define CHECK(cond) do { \
        if (!(cond)) { \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            th_failures++; \
        } \
    } while (0)

#define CHECK_NEAR(a, b, tol) do { \
        double _a = (a), _b = (b); \
        if (!(fabs(_a - _b) <= (tol))) { \
            fprintf(stderr, "%s:%d: CHECK_NEAR failed: %s = %g, %s = %g, tol %g\n", \
                    __FILE__, __LINE__, #a, _a, #b, _b, (double)(tol)); \
            th_failures++; \
        } \
    } while (0)

struct th_chan {
    pid_t pid;
    char dir[80];
    char sock[108]; /* sun_path size */
    char ctl[108];
    char ini[128];
};

/*
 * Write `ini` (may be NULL) to a config file and start fart-channeld with
 * it. extra: NULL-terminated list of more command line arguments (or
 * NULL). Waits until the control socket answers. Returns 0 or -1.
 */
int th_chan_start(struct th_chan *c, const char *ini, const char *const *extra);

/* Send one control command. Returns 0 if the answer starts with "ok". */
int th_chan_ctl(struct th_chan *c, const char *cmd, char *reply, size_t len);

/* Stop the medium (SIGTERM), wait for it, remove the directory. Returns
 * the exit status of the process. */
int th_chan_stop(struct th_chan *c);

/* Open `n` stations named names[i]; returns 0 or -1. */
int th_open(struct th_chan *c, fart_radio_t **r, const char *const *names,
            unsigned n);

/*
 * One lockstep step for n stations: recv on all, then send on all.
 * tx[i] = NULL: receive only. blk[i] gets the RX block (may be NULL).
 */
int th_step(fart_radio_t **r, unsigned n, const fart_cf32_t *const *tx,
            struct fart_radio_block *blk);

/* Monotonic seconds. */
double th_now(void);

/* Exit code for main(). */
int th_result(const char *name);

#endif
