/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Spectrum of the received samples for the waterfall of a user interface
 * and for the carrier test of the busy channel detector (busy.h). Pure
 * logic on the blocks of the station, so that the tests can drive it
 * without a radio.
 *
 * A periodogram is the FFT of FD_SPEC_N samples with a Hann window,
 * scaled so that a complex tone of amplitude A gives A^2 in its bin (a
 * tone of full scale is 0 dBFS). The windows start at the sample indices
 * that are multiples of the stride of FD_SPEC_STRIDE_US (4.096 ms): at
 * 62.5 kS/s every sample is used, at 250 kS/s one block in four, so that
 * a burst of 4 ms or longer falls into at least one periodogram. A front
 * end in another process (fart/fe_proto.h, SPECTRUM) uses the same grid,
 * so that its rows have the indices of these windows. A window with a
 * blanked block (the station's own burst) or one inside
 * FD_SPEC_SETTLE_MS after a retune is dropped.
 *
 * Rows: while the spectrum is armed, every FD_SPEC_ROW_MS of samples
 * gives one row with the highest and the mean power of each bin over its
 * periodograms. The last FD_SPEC_ROWS rows are kept with a sequence
 * number, so that a client that polls late loses nothing.
 *
 * Carrier feed: one periodogram every FD_SPEC_CARRIER_MS, taken from the
 * next window whose blocks were all eligible (the caller says which
 * blocks are idle or carry a foreign signal), goes to the caller also
 * when the spectrum is not armed. It costs 16 FFTs per second. Without
 * samples (the front end runs elsewhere) the windows are only counted,
 * and the caller takes the periodogram of a due window from the front
 * end.
 */
#ifndef FARTD_SPECTRUM_H
#define FARTD_SPECTRUM_H

#include <stdbool.h>
#include <stdint.h>

#include "fart/dsp.h"
#include "fart/iq.h"

#define FD_SPEC_N          256u
#define FD_SPEC_ROWS       8u
#define FD_SPEC_ROW_MS     250u
#define FD_SPEC_STRIDE_US  4096u
#define FD_SPEC_SETTLE_MS  30u
#define FD_SPEC_CARRIER_MS 64u
#define FD_SPEC_CLIP       0.891f   /* 1 dB below full scale */

struct fd_spec_row {
    uint32_t seq;
    uint32_t n;                 /* periodograms in the row, 0 = none     */
    bool     clip;              /* a sample near full scale              */
    uint32_t epoch;
    double   center_hz;         /* RF at bin FD_SPEC_N / 2               */
    uint8_t  max[FD_SPEC_N];    /* fd_spec_code() of the highest power   */
    uint8_t  avg[FD_SPEC_N];    /* and of the mean power                 */
};

struct fd_spec {
    uint32_t rate;              /* sample rate                           */
    fart_fft_t *fft;
    float    win[FD_SPEC_N];
    fart_cf32_t buf[FD_SPEC_N]; /* the window being collected            */
    fart_cf32_t x[FD_SPEC_N];
    unsigned fill;
    bool     win_bad;           /* a blanked block in the window         */
    bool     win_ok;            /* every block was eligible (carrier)    */
    bool     win_clip;
    uint32_t stride;            /* samples from window start to start    */
    fart_sample_t win_index;    /* first sample of the open window       */
    fart_sample_t end;          /* index after the last block            */
    fart_sample_t settle_until; /* no window before this index           */
    fart_sample_t due_index;    /* window of the carrier periodogram that
                                   fd_spec_block() found due without
                                   samples                               */
    uint32_t carrier_every;     /* samples between carrier periodograms  */
    uint32_t carrier_wait;      /* samples until the next one is due     */

    bool     armed;
    uint32_t row_len, row_pos;  /* samples per row, samples in this row  */
    float    rmax[FD_SPEC_N];
    double   rsum[FD_SPEC_N];
    uint32_t rn;
    bool     rclip;
    struct fd_spec_row rows[FD_SPEC_ROWS];
    unsigned head, count;       /* ring of the rows                      */
    uint32_t seq;               /* of the newest row, 0 = none           */
    uint32_t epoch;
    double   center_hz;
    uint64_t ffts;              /* periodograms computed                 */
    double   fft_us_sum, fft_us_max; /* wall time of a periodogram      */
};

/* 0 or -1 (memory). rate: sample rate of the blocks. Keeps no rows of a
 * previous init, but the sequence number and the epoch go on, so that a
 * client sees a new epoch after a profile change. s must be zeroed or
 * initialised before. */
int  fd_spec_init(struct fd_spec *s, uint32_t rate, double center_hz);
void fd_spec_free(struct fd_spec *s);
/* The receiver moved (center_hz) or its gain changed: a new epoch, the
 * open row and window are dropped and the next FD_SPEC_SETTLE_MS too. */
void fd_spec_retune(struct fd_spec *s, double center_hz);
/* Rows on or off. Off drops the open row. */
void fd_spec_arm(struct fd_spec *s, bool on);
/*
 * One block of n samples from the sample index `index` on (blocks in
 * order). blanked: the receiver was muted (the samples are not used).
 * eligible: the block counts for the carrier feed. When a carrier
 * periodogram is due and ready, it is written to psd (linear power per
 * bin, FFT shifted: index 0 is -fs/2, index FD_SPEC_N/2 the centre) and
 * the function returns true. x NULL: a block without samples; then no
 * row grows, and true means that the carrier periodogram of the window
 * from s->due_index on is due, which the caller takes from the front end
 * or gives up with fd_spec_carrier_miss().
 */
bool fd_spec_block(struct fd_spec *s, fart_sample_t index,
                   const fart_cf32_t *x, uint32_t n, bool blanked,
                   bool eligible, float *psd);
/* The due carrier periodogram is not there: the next eligible window is
 * due at once. */
void fd_spec_carrier_miss(struct fd_spec *s);
/* Width of one bin, Hz. */
double fd_spec_bin_hz(const struct fd_spec *s);
/* The kept rows with seq > since, oldest first: returns the count and
 * puts pointers into out (at most FD_SPEC_ROWS). */
unsigned fd_spec_rows(const struct fd_spec *s, uint32_t since,
                      const struct fd_spec_row **out);
/* Power in dBFS -> the code of a bin (v: -127.5 + 0.5 v dBFS). */
uint8_t fd_spec_code(float dbfs);

#endif /* FARTD_SPECTRUM_H */
