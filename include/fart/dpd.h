/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Lookup table predistortion of the transmitter: the table file of a
 * station, the alignment of an observed burst for the learning, and a
 * measured power amplifier as a table for the simulation.
 *
 * The predistorter itself is fart_rf_dpd (fart/rf.h): a table of complex
 * gains over the input level, y = x G(|x|), after Cavers (1990), trained
 * by iterative learning (fart_rf_dpd_learn() of fart/frontend.h). It is
 * memoryless, so it commutes with the low-IF shift and can be applied to
 * the samples of the PHY anywhere before the TX DC correction.
 *
 * Table file (text, one file per unit):
 *
 *     fart-dpd 1
 *     # comment
 *     level 4 bins 32 max 1.000 lim 1.800
 *     0 0.000 0.000
 *     1 0.002 -0.010
 *     ...
 *     32 1.210 -2.300
 *
 * "level L" is the TX power level of the station (0 = first level of
 * [radio] tx_levels), one table per level, because the compression of
 * the PA depends on the drive. The rows are "k gain_db phase_deg" for
 * the bins k = 0 .. bins, at the input level k / bins * max (PHY full
 * scale, |x| = 1 is the peak of a burst). lim is the largest output
 * level of the predistorter. A level without a table is sent as it is.
 */
#ifndef FART_DPD_H
#define FART_DPD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#include "fart/frontend.h"
#include "fart/iq.h"

#define FART_DPD_LEVELS FART_RF_TXDC_LEVELS

struct fart_dpd_set {
    struct fart_rf_dpd lut[FART_DPD_LEVELS];
    bool have[FART_DPD_LEVELS];
};

void fart_dpd_set_init(struct fart_dpd_set *s);
/* Read a table file. Returns the number of tables, or -1 with the reason
 * (and its line) in err. */
int fart_dpd_set_read(struct fart_dpd_set *s, FILE *f, char *err,
                      size_t errlen);
int fart_dpd_set_load(struct fart_dpd_set *s, const char *path, char *err,
                      size_t errlen);
/* Write the tables of s; comment (may be NULL) goes after the first line
 * as "# comment". Returns 0 or -1. */
int fart_dpd_set_write(const struct fart_dpd_set *s, FILE *f,
                       const char *comment);
/* The table of a level, NULL if it has none. */
const struct fart_rf_dpd *fart_dpd_set_get(const struct fart_dpd_set *s,
                                           unsigned level);
/* Largest output level of a table: the largest |x G(|x|)| for |x| up to
 * in_max, at most lim_in. The DAC must have the room for it. */
float fart_dpd_peak(const struct fart_rf_dpd *d, float in_max);

/*
 * Alignment of an observation for the learning. x: the burst before the
 * predistorter (n samples); y: a recording of the transmitted burst by
 * an observation receiver (ny samples), which starts at most max_lag
 * samples before the burst. The receiver has its own oscillator, so y
 * has a carrier offset and an unknown gain and phase. The function finds
 *
 *   - the delay (integer, from the sum of the magnitudes of the partial
 *     correlations over 64 samples, which a carrier offset does not
 *     destroy, then a parabola through the peak for the fraction),
 *   - the carrier offset (phase step of y conj(x) over 64 samples),
 *
 * and writes to out (n samples) the recording with the offset removed
 * and shifted by the delay with a windowed sinc of 33 taps, so that
 * out[i] belongs to x[i]. The gain and phase stay: the learning finds
 * the loop gain itself. Returns 0, or -1 if y is too short or has no
 * correlation with x.
 */
struct fart_dpd_align_info {
    float delay;              /* samples, y after x                     */
    float cfo;                /* cycles per sample                      */
    fart_cf32_t gain;         /* least squares gain of out against x    */
    float nmse_db;            /* error of out / gain against x, dB      */
};
int fart_dpd_align(const fart_cf32_t *x, size_t n, const fart_cf32_t *y,
                   size_t ny, unsigned max_lag, fart_cf32_t *out,
                   struct fart_dpd_align_info *info);

/*
 * Power amplifier as a measured table (simulation only). Text file:
 *
 *     fart-pa 1
 *     gain_db 50
 *     # drive_db  gain_db  phase_deg
 *     -40 0 0
 *     -20 0 0
 *     -10 -3 -5
 *     ...
 *
 * gain_db on the second line is the linear gain of the PA, from the drive
 * to the output in dBm. Each row: the level of the input as the drive
 * that a signal of constant level |x| = 1 has, the gain relative to the
 * linear gain (negative: compression), and the phase (AM/PM). Between the
 * rows the gain and the phase are interpolated linearly over the input in
 * dB. Below the first row the gain of the first row holds. Above the last
 * row the output stays at that of the last row: saturation.
 */
#define FART_PA_TABLE_MAX 256u
struct fart_pa_table {
    unsigned n;
    float gain_db;
    float in_db[FART_PA_TABLE_MAX];
    float comp_db[FART_PA_TABLE_MAX];
    float phase_deg[FART_PA_TABLE_MAX];
};
int fart_pa_table_read(struct fart_pa_table *t, FILE *f, char *err,
                       size_t errlen);
int fart_pa_table_load(struct fart_pa_table *t, const char *path, char *err,
                       size_t errlen);
/* Complex gain of the PA for an input level in dB (drive + 20 log10 |x|),
 * relative to the linear gain. */
fart_cf32_t fart_pa_table_gain(const struct fart_pa_table *t, float in_db);
/* x (PHY full scale) at the drive drive_db through the PA. The result
 * stays in the units of the input: a linear PA leaves x as it is, and the
 * output power is 10 log10 |y|^2 + drive_db + gain_db dBm. */
void fart_pa_table_apply(const struct fart_pa_table *t, float drive_db,
                         fart_cf32_t *x, size_t n);

#endif /* FART_DPD_H */
