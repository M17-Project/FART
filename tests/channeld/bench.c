/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Free-run throughput of fart-channeld: N station threads, each sends a
 * burst in every 4th block (staggered, so blocks with 0, 1 or more
 * transmitters occur). Prints blocks/s and the real-time factor.
 * Usage: bench_channeld [stations] [blocks] [noise_dbfs|none]
 */
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

#include "harness.h"

#define L 500u

struct worker {
    fart_radio_t *r;
    unsigned idx, nblk;
    int rc;
};

static void *run(void *arg)
{
    struct worker *w = arg;
    struct fart_radio_block b;
    fart_cf32_t x[L];

    for (unsigned i = 0; i < L; i++)
        x[i] = cexpf(I * 0.1f * (float)i) * 0.5f;
    for (unsigned k = 0; k < w->nblk; k++) {
        bool tx = (k + w->idx) % 4 == 0;
        if (fart_radio_recv(w->r, &b) < 0 ||
            fart_radio_send(w->r, tx, tx ? x : NULL) < 0) {
            w->rc = -1;
            break;
        }
    }
    return NULL;
}

int main(int argc, char **argv)
{
    unsigned n = argc > 1 ? (unsigned)atoi(argv[1]) : 4;
    unsigned nblk = argc > 2 ? (unsigned)atoi(argv[2]) : 20000;
    const char *noise = argc > 3 ? argv[3] : "-60";
    const char *names[] = { "S0", "S1", "S2", "S3", "S4", "S5", "S6", "S7" };
    char ini[256];
    struct th_chan c;
    fart_radio_t *r[8];
    struct worker w[8];
    pthread_t th[8];
    double t0, dt;

    if (n < 1 || n > 8 || nblk < 1)
        return 2;
    snprintf(ini, sizeof(ini), "[medium]\nmode = freerun\nnoise_dbfs = %s\n"
             "sample_rate = 250000\nblock_len = %u\nwait_stations = %u\n"
             "stats_interval_s = 0\n", noise, L, n);
    if (th_chan_start(&c, ini, NULL) < 0 || th_open(&c, r, names, n) < 0)
        return 1;
    t0 = th_now();
    for (unsigned i = 0; i < n; i++) {
        w[i] = (struct worker){ r[i], i, nblk, 0 };
        pthread_create(&th[i], NULL, run, &w[i]);
    }
    for (unsigned i = 0; i < n; i++) {
        pthread_join(th[i], NULL);
        CHECK(w[i].rc == 0);
    }
    dt = th_now() - t0;
    printf("bench: noise %s dBFS, %u stations, %u blocks of %u samples in %.3f s: "
           "%.0f blocks/s, %.1f x real time at 250 kS/s\n",
           noise, n, nblk, L, dt, nblk / dt, nblk * (double)L / 250000.0 / dt);
    for (unsigned i = 0; i < n; i++)
        fart_radio_close(r[i]);
    th_chan_stop(&c);
    return th_result("channeld_bench");
}
