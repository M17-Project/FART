/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Burst log of the station ([test] burst_log, "burstlog PATH"): one line
 * per burst that the station sends, per burst whose sync word its
 * receiver found (decoded, or dropped and why), per gap in the received
 * samples and per fault of the radio. The format is in burstlog.c.
 */
#ifndef FARTD_BURSTLOG_H
#define FARTD_BURSTLOG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "fart/fe.h"
#include "fart/phy.h"
#include "fart/radio.h"

/* Counters of a radio backend that count samples damaged by the radio
 * (struct fd_backend.faults). */
#define FD_FAULTS_MAX 8u
struct fd_fault {
    const char *name;      /* one word, the "why" of the log line        */
    uint64_t n;
};

/* The burst of the front end whose events have come so far. */
struct fd_blog_burst {
    bool open;             /* a SYNC came, no line written yet           */
    uint32_t burst;        /* its number in the front end                */
    struct fart_fe_sync sync;
    fart_sample_t start;   /* index of the SYNC (radio samples)          */
    bool have_hdr, have_end;
    struct fart_fe_header hdr;
    struct fart_fe_end end;
};

struct fd_blog_held;

struct fd_blog {
    FILE *f;
    char path[256];
    bool bytes;            /* the MPDU on tx lines and good rx lines     */
    uint64_t max_bytes;    /* one file at most, then the next part       */
    unsigned files;        /* older parts kept (PATH.1 .. PATH.files)    */
    unsigned part;         /* number of the file since the start         */
    uint64_t size;         /* bytes in the file                          */
    uint64_t lines;        /* lines since the start, over all parts      */
    double flush_ms;
    struct fd_blog_burst b;
    bool have_next;
    fart_sample_t next;    /* index after the last block (station clock) */
    /* struct fd_backend.faults of the backend, or NULL */
    unsigned (*faults)(fart_radio_t *r, struct fd_fault *f, unsigned max);
    /* struct fd_backend.tx_moved of the backend, or NULL; with it the tx
     * line of a burst is held until the radio says where it started */
    int (*tx_moved)(fart_radio_t *r, uint32_t *moved);
    struct fd_blog_held *held;
    unsigned nfault;
    uint64_t fault[FD_FAULTS_MAX];
    bool fault_ok;
    fart_sample_t fault_from;  /* index of the last reading of the counters */
};

#endif /* FARTD_BURSTLOG_H */
