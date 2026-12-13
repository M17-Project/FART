/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * I/Q recordings of fartd as SigMF files ([rec], "rec start"): the
 * received samples as 16 bit integer pairs (ci16_le, full scale 1.0 =
 * 32767) and a JSON description with the sample rate, the frequency, the
 * profile, the attenuators, the gains and the time. A retune during a
 * recording starts a new capture segment of the description, so the
 * frequency of every sample is known.
 *
 * Snapshots ([busy] snapshot): a ring keeps the last FD_REC_RING_MS of
 * samples, and a snapshot writes FD_REC_PRE_MS of them before the trigger
 * and FD_REC_POST_MS after it. The ring is written out a few blocks per
 * station block, so the station loop never waits for a large write.
 *
 * Each capture segment names the station sample index of its first
 * sample (fart:sample_index, on the clock of fart:clock_rate), the time
 * base of the monitor and of the burst log, so that a burst can be found
 * in the file. A jump of the index (samples the radio lost) starts a new
 * segment, so the file stays a list of continuous parts. A snapshot
 * takes its samples from the ring, which knows the index only at its
 * end: its first segment assumes that the ring had no jump.
 *
 * The directory holds at most budget_mb of SigMF data: a recording stops
 * at the budget and a new one is refused. Nothing is deleted.
 *
 * No station code here, so that the tests can drive it with a directory
 * of their own.
 */
#ifndef FARTD_REC_H
#define FARTD_REC_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "fart/iq.h"

#define FD_REC_RING_MS   1500u
#define FD_REC_PRE_MS    1000u
#define FD_REC_POST_MS   2000u
#define FD_REC_DRAIN     8u      /* blocks of the ring written per block  */
#define FD_REC_CAPTURES  64u
#define FD_REC_RESERVE_MB 16u    /* left free on the file system          */
#define FD_REC_PATH_MAX  384u

/* What the description of a recording says, filled by the station. */
struct fd_rec_meta {
    uint32_t rate;
    uint32_t clock_rate;         /* station clock of the sample indices  */
    double   center_hz;          /* RF at the centre of the samples       */
    bool     scan;               /* a scan frequency, not the setting     */
    double   home_hz;            /* [radio] center_hz                     */
    double   corr_hz;
    unsigned profile;
    char     profile_name[24];
    double   att1_db, att2_db;   /* < 0 = not set                        */
    int      lna_db, pga_db;     /* < 0 = as the helper started          */
    char     callsign[20];
    char     version[48];
    double   share_pct, carrier_db, floor_dbfs; /* busy detector, NAN   */
};

struct fd_rec_capture {
    uint64_t sample;
    uint64_t index;              /* station sample index of `sample`     */
    bool     index_set;
    double   center_hz;
    bool     scan;
    double   att1_db, att2_db;
    char     datetime[32];
};

struct fd_rec_file {
    FILE    *f;
    char     path[FD_REC_PATH_MAX];   /* .sigmf-data                      */
    char     label[33];
    char     trigger[16];             /* manual, busy                     */
    struct fd_rec_meta meta;
    struct fd_rec_capture cap[FD_REC_CAPTURES];
    unsigned ncap;
    uint64_t samples;
    uint64_t next_index;              /* index after the last block       */
    bool     full;                    /* stopped at the budget            */
};

struct fd_rec {
    char     dir[256];               /* "" = recordings off              */
    uint64_t budget;                 /* bytes                            */
    uint64_t used;                   /* SigMF data in dir                */
    unsigned files;
    struct fd_rec_file man;          /* "rec start"                       */
    struct fd_rec_file snap;         /* the snapshot being written        */
    uint64_t snap_left;              /* samples still to write            */
    uint64_t snap_read;              /* ring index of the next sample     */
    int16_t *ring;                   /* I/Q pairs                         */
    uint32_t ring_len;               /* samples                           */
    uint64_t ring_total;             /* samples written into the ring     */
    uint64_t ring_end_index;         /* station index after the ring end  */
    uint64_t snapshots, snap_skipped;
    char     snap_last[FD_REC_PATH_MAX];
    char     last_path[FD_REC_PATH_MAX]; /* of the last manual recording   */
};

/* dir "" = off. Counts the SigMF data in dir. */
void fd_rec_init(struct fd_rec *r, const char *dir, uint32_t budget_mb);
void fd_rec_free(struct fd_rec *r);
/* The ring of the snapshots for this sample rate (0 = no ring). 0 or -1. */
int  fd_rec_ring(struct fd_rec *r, uint32_t rate);
/* Start a recording now. 0, or -1 with a text in err. */
int  fd_rec_start(struct fd_rec *r, const char *label,
                  const struct fd_rec_meta *m, char *err, size_t errlen);
/* Stop the recording (no-op without one); writes the description. */
void fd_rec_stop(struct fd_rec *r);
/* Write a snapshot: the ring before now and FD_REC_POST_MS after it.
 * 0, or -1 with a text in err (no directory, budget, one runs). */
int  fd_rec_snapshot(struct fd_rec *r, const char *label,
                     const struct fd_rec_meta *m, char *err, size_t errlen);
/* The receiver moved or its attenuators changed: a new capture segment
 * of a running recording. */
void fd_rec_retune(struct fd_rec *r, double center_hz, bool scan,
                   double att1_db, double att2_db);
/* One block of n samples (zeros while blanked), from station sample
 * index index0 to index1 (the index after its last sample). */
void fd_rec_block(struct fd_rec *r, const fart_cf32_t *x, uint32_t n,
                  bool blanked, uint64_t index0, uint64_t index1);
/* Seconds of recording that are left at rate: the budget and the free
 * space of the file system less FD_REC_RESERVE_MB. 0 without dir. */
double fd_rec_left_s(const struct fd_rec *r, uint32_t rate);

#endif /* FARTD_REC_H */
