/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The waterfall of the TEST page: the rows of "spectrum" of fartd, kept
 * with the frequency of each row, the colour range and the picture as
 * palette indices. No I/O and no drawing here.
 *
 * fartd sends one row every 250 ms: the highest and the mean power of
 * each of 256 FFT bins (two hex digits per bin, -127.5 + 0.5 v dBFS),
 * FFT-shifted (bin 128 is the centre). The screen shows the 160 bins
 * around the centre, one bin per pixel and one row per pixel, the newest
 * row at the top. A row keeps the centre frequency that fartd reported
 * for it, so the rows of an earlier tuning are drawn shifted sideways by
 * the tuned offset and the picture continues after a retune.
 */
#ifndef FU_WFALL_H
#define FU_WFALL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FU_WF_BINS 256         /* FFT bins of a row of fartd */
#define FU_WF_W 160            /* pixels (bins) on the screen */
#define FU_WF_H 81             /* rows on the screen: 20 s at 4 rows/s */
#define FU_WF_ROWS_MAX 8       /* rows in one answer of fartd */
#define FU_WF_COLOURS 8        /* level colours, index 0 (lowest) .. 7 */
#define FU_WF_SEP 8            /* palette index of a separator row */
#define FU_WF_NONE 0           /* no data: the background (index 0) */

struct fu_spec_row {
    unsigned long seq;
    int n;                     /* periodograms; 0 = no data */
    bool clip;
    unsigned epoch;
    double center_hz;
    uint8_t max[FU_WF_BINS];
    uint8_t avg[FU_WF_BINS];
};

/* One answer of "spectrum [SINCE]". */
struct fu_spec_reply {
    unsigned long seq;
    double center_hz, bin_hz;
    int bins;
    bool scan;
    unsigned epoch;
    int nrows;
    struct fu_spec_row rows[FU_WF_ROWS_MAX];
};

/* Parse the answer. 0, or -1 when it is not "ok" or has no spectrum. */
int fu_spec_parse(struct fu_spec_reply *r, const char *reply);

/* dBFS of a coded bin value. */
double fu_wf_db(uint8_t v);

struct fu_wf_row {
    bool used;
    bool sep;                  /* a separator (the levels changed) */
    double center_hz;
    int n;
    uint8_t max[FU_WF_BINS];
    uint8_t avg[FU_WF_BINS];
};

struct fu_wfall {
    struct fu_wf_row row[FU_WF_H];    /* ring, row[top] is the newest */
    int top;
    unsigned long seq;                /* last row taken, for SINCE */
    unsigned epoch;                   /* of the last row taken */
    bool have_epoch;
    double bin_hz;                    /* of the rows kept; 0 = none */
    double center_hz;                 /* of the view: the spectrum now */
    bool scan;                        /* fartd: centre is a scan frequency */
    double lo_db, hi_db;              /* colour range */
    bool range_set;
    double peak_db;                   /* strongest bin of the newest row */
    bool clip;                        /* newest row came near full scale */
};

void fu_wf_reset(struct fu_wfall *w);
/* Take the rows of an answer that are new. A change of the bin width
 * clears the picture. A new epoch with the same centre frequency (the
 * attenuation, the gain or the profile changed, not only the tuning)
 * puts a separator row in and lets the colour range jump. Returns the
 * number of rows taken. */
int fu_wf_take(struct fu_wfall *w, const struct fu_spec_reply *r);
/* Add one row (fu_wf_take() does it for each new row). */
void fu_wf_add(struct fu_wfall *w, const struct fu_spec_row *r, bool sep);
/* The colour of a level in dB: 0 .. FU_WF_COLOURS - 1. */
int fu_wf_colour(const struct fu_wfall *w, double db);
/* The picture: FU_WF_H rows of FU_WF_W palette indices, the newest row
 * first. A row of another centre frequency is shifted by
 * round((row centre - view centre) / bin_hz) pixels. */
void fu_wf_pixels(const struct fu_wfall *w, uint8_t px[FU_WF_H][FU_WF_W]);
/* Column of a frequency offset from the view centre, or -1 when it is
 * not on the screen. */
int fu_wf_column(const struct fu_wfall *w, double offset_hz);
/* Half of the shown span, Hz (80 bins); 0 before the first answer. */
double fu_wf_half_span(const struct fu_wfall *w);

#endif
