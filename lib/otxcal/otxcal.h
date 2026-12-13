/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * otxcal: online TX DC calibration of a zero-IF transmitter from its own
 * bursts, seen by the receiver of the same transceiver with the RX LO away
 * from the TX LO.
 *
 * Plain C99, float only, no malloc(), no file, no clock. The caller owns
 * the samples of a burst; the library keeps the sums of one burst (struct
 * otx_est, struct otx_job) and the pair of one radio state (struct
 * otx_track). See README.md.
 *
 * Model of one burst, after the RX samples are rotated back by the LO
 * distance (z) and aligned with the TX samples x (the samples as they
 * went to the radio, with the pair d in force):
 *
 *   z[n] = sum_k p_k s[n-k] + sum_k q_k conj(s[n-k]) + a + e ph[n]
 *   s[n] = x[n] - d,   ph[n] = rot^n,   k = 0 (OTX_TAPS 1) or -1..1 (3)
 *
 * G = sum p_k is the loop gain, a = G r with r = c + d the residual
 * carrier in TX full scale (c the raw LO leakage), q the TX IQ image and
 * e the DC offset of the receiver, which the rotation turns into a tone.
 * The pair moves against r.
 */
#ifndef OTXCAL_H
#define OTXCAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* TX taps per regressor, 1 or 3 (compile time). Three: the replay of the
 * bursts of two LinHT Rev C at 50 mW left one tap 3 dB off in the
 * residual (README.md). */
#ifndef OTX_TAPS
#define OTX_TAPS 3
#endif
#if OTX_TAPS != 1 && OTX_TAPS != 3
#error "OTX_TAPS must be 1 or 3"
#endif
#define OTX_NREG  (2 * OTX_TAPS + 2)                 /* regressors        */
#define OTX_NTRI  (OTX_NREG * (OTX_NREG + 1) / 2)    /* upper triangle    */
#define OTX_BLOCK 256u   /* samples summed apart before the totals        */

/* The host test builds the same source in double (OTX_DOUBLE) next to the
 * float build, with other function names. */
#ifdef OTX_DOUBLE
typedef double otx_real;
#define otx_delay_begin  otxd_delay_begin
#define otx_delay_step   otxd_delay_step
#define otx_delay_check  otxd_delay_check
#define otx_begin        otxd_begin
#define otx_push         otxd_push
#define otx_end          otxd_end
#define otx_job_begin    otxd_job_begin
#define otx_job_step     otxd_job_step
#define otx_sensor_mean  otxd_sensor_mean
#define otx_track_config_default otxd_track_config_default
#define otx_track_boot   otxd_track_boot
#define otx_track        otxd_track
#else
typedef float otx_real;
#endif

/* A complex sample: the layout of float complex and of interleaved cf32. */
typedef struct { otx_real re, im; } otx_c32;

/* Constant for a radio state (sample rate, LO distance, profile). */
struct otx_config {
    otx_c32  rot;          /* one step of the rotator: e^{-j 2 pi f / fs},
                              f the frequency of the burst in the RX      */
    int32_t  lag_min, lag_max; /* delay window: RX index of TX[0]         */
    uint16_t corr_len;     /* TX samples of the delay search              */
    uint16_t skip;         /* TX samples dropped at the start             */
    uint32_t n_max;        /* TX samples of one estimate at most          */
};

/* Flags of a result: 0 (OTX_OK) or what failed. The estimate sets SOLVE
 * and DELAY (no usable numbers), otx_track() the others (its gates). */
enum {
    OTX_OK      = 0,
    OTX_F_FEW   = 1u << 0,   /* fewer than n_min samples                  */
    OTX_F_CLIP  = 1u << 1,   /* an RX sample at or above the clip level   */
    OTX_F_EVM   = 1u << 2,   /* EVM above evm_max                         */
    OTX_F_GAIN  = 1u << 3,   /* |G| outside gain_min .. gain_max          */
    OTX_F_SOLVE = 1u << 4,   /* the normal equations are singular         */
    OTX_F_DELAY = 1u << 5,   /* the correlation peak on the window edge   */
    OTX_F_PLL   = 1u << 6,   /* the caller reports no RX PLL lock         */
    OTX_F_RANGE = 1u << 7,   /* the new pair would be larger than pair_max */
};

/* Integer delay search. */
struct otx_delay {
    int32_t  lag;          /* best lag so far, -1 = none                  */
    int32_t  next;         /* next lag to try                             */
    otx_real peak;         /* its normalised correlation, 0..1            */
    otx_real e_tx;         /* energy of the TX samples of the search      */
    otx_c32  mean;         /* their mean, taken out                       */
    uint32_t n;            /* TX samples of the search                    */
};

/* Normal equations of one burst. */
struct otx_est {
    otx_c32  R[OTX_NTRI], r[OTX_NREG];   /* totals                        */
    otx_c32  Rb[OTX_NTRI], rb[OTX_NREG]; /* the open block                */
    otx_real zz, zzb;                    /* sum |z|^2                     */
    otx_c32  phase, pair;                /* rotator now, pair in force    */
#if OTX_TAPS == 3
    otx_c32  s1, s2, z1, ph1;            /* s[n-1], s[n-2], z[n-1], ph[n-1] */
#endif
    uint32_t pos;          /* samples pushed                              */
    uint32_t n, nb;        /* rows in the totals and in the block         */
    otx_real peak;         /* largest |I| or |Q| of the RX samples used   */
};

/* The estimate of one burst. */
struct otx_result {
    otx_c32  residual;     /* r = c + d, TX full scale                    */
    otx_c32  gain;         /* G                                           */
    otx_real evm;          /* residual power over fitted signal power     */
    otx_real peak;         /* largest |I| or |Q| of the RX samples used   */
    int32_t  lag;          /* RX index of TX[0] (otx_job_step())          */
    uint32_t n_used;       /* TX samples in the fit                       */
    uint16_t flags;        /* OTX_F_SOLVE, OTX_F_DELAY                    */
};

/* Delay search and estimate of one burst in slices (otx_job_step()). */
struct otx_job {
    struct otx_config cfg; /* the window from 0: rx[0] is RX index lag_min */
    int32_t  lag_min;      /* of the caller                               */
    const otx_c32 *tx, *rx;
    uint32_t ntx, nrx, pushed;
    otx_c32  pair;
    bool     est;          /* the delay is known, the estimate runs       */
    struct otx_delay dl;
    struct otx_est e;
};

/* Settings of the tracker (otx_track_config_default()). */
struct otx_track_config {
    /* the gates of a result */
    uint32_t n_min;        /* TX samples in the fit, at least             */
    otx_real clip;         /* an RX |I| or |Q| at or above it is clipped  */
    otx_real evm_max;
    otx_real gain_min, gain_max;  /* |G|, linear                          */
    /* the pair */
    otx_real k_min;        /* loop gain after many results (see k below)  */
    otx_real step_max;     /* largest move of the pair by one result      */
    otx_real bound;        /* TRACK: within this of the anchor, else NONE */
    otx_real conv_bound;   /* CONVERGE: within this of the pair of the
                              bootstrap, else NONE                       */
    otx_real pair_max;     /* |pair| at most                              */
    uint8_t  conv_n;       /* results taken before TRACK                  */
    uint8_t  rejects_max;  /* rejects in a row: NONE after BOOT, the seed
                              0 in BOOT                                  */
    uint8_t  boot_shots;   /* bursts of one bootstrap, 1 or more          */
};

enum otx_state { OTX_NONE = 0, OTX_BOOT, OTX_CONVERGE, OTX_TRACK };

/* The pair of one level and radio state. All zero is NONE without a
 * pair; NONE with a pair (a stored one) is the seed of the bootstrap. */
struct otx_track {
    otx_c32  pair, anchor;
    otx_c32  start;        /* BOOT: the pair of the first shot            */
    otx_c32  acc;          /* BOOT: sum of the residuals of shots 2..     */
    uint8_t  state;        /* enum otx_state                              */
    uint8_t  rejects;      /* in a row                                    */
    uint8_t  shots;        /* BOOT: shots taken                           */
    uint16_t used;         /* results taken since the bootstrap           */
    uint16_t last_flags;   /* flags of the last result                    */
};

/* Delay search: the lag (RX index of TX[0]) in lag_min .. lag_max with
 * the largest normalised correlation of corr_len TX samples from TX index
 * skip with the rotated RX samples, both without their mean. rx[0] is RX
 * index 0. begin() once per burst, then step() until it returns 0: it
 * tries at most `lags` lags per call and returns 1 while lags are left. A
 * lag whose RX samples are not all in rx[0 .. nrx) ends the search. */
void otx_delay_begin(struct otx_delay *s, const struct otx_config *c);
int  otx_delay_step(const struct otx_config *c, struct otx_delay *s,
                    const otx_c32 *tx, size_t ntx,
                    const otx_c32 *rx, size_t nrx, unsigned lags);
/* OTX_OK, or OTX_F_DELAY for no peak or a peak on the edge of the window
 * (the burst is outside it). A wrong lag inside the window leaves a fit
 * that the EVM gate rejects. */
uint16_t otx_delay_check(const struct otx_config *c,
                         const struct otx_delay *s);

/* One estimate. begin() with the pair that was in force and the RX index
 * of TX[0] (it sets the phase of the rotator). push() aligned samples, in
 * any pieces: rx[i] is the answer to tx[i], from TX[0] on; the first
 * `skip` and those after skip + n_max are not used. end() solves the
 * system: 0, or 1 with OTX_F_SOLVE. */
void otx_begin(struct otx_est *e, const struct otx_config *c, otx_c32 pair,
               uint32_t rx_index);
void otx_push(struct otx_est *e, const struct otx_config *c,
              const otx_c32 *tx, const otx_c32 *rx, size_t n);
int  otx_end(struct otx_est *e, struct otx_result *out);

/* Delay search and estimate of one burst, in slices: tx[0 .. ntx) as the
 * burst went to the radio with `pair` in force, rx[0 .. nrx) the RX
 * samples from RX index c->lag_min on (rx[0] is the answer to TX index
 * -lag_min). step() tries at most `lags` lags or pushes at most `samples`
 * samples per call: 1 while there is more, 0 with the result in *res
 * (lag from TX[0]). The buffers stay with the caller until then. */
void otx_job_begin(struct otx_job *j, const struct otx_config *c,
                   otx_c32 pair, const otx_c32 *tx, size_t ntx,
                   const otx_c32 *rx, size_t nrx);
int  otx_job_step(struct otx_job *j, unsigned lags, unsigned samples,
                  struct otx_result *res);

/* The die temperature sensor of the SX1255 on Q: it gives about 0.7 of
 * full scale while it is on, the receiver near 0 before and after. The
 * samples of the sensor are those with |Q| of at least OTX_SENSOR_MIN, so
 * that no lag is needed; the mean and the standard deviation (of I and of
 * Q) are taken over the second half of them, after the sensor settled.
 * The samples used, 0 = none. */
#define OTX_SENSOR_MIN 0.2
uint32_t otx_sensor_mean(const otx_c32 *rx, size_t nrx, otx_c32 *mean,
                         otx_c32 *sd);

/* Tracker. A result moves the pair by k r with k = 1 / (used + 1), the
 * mean of all estimates of the pair since the bootstrap, and k_min once
 * that is smaller: an exponential mean over about 2 / k_min results. */
void otx_track_config_default(struct otx_track_config *tc);
/* BOOT: the next results are the boot_shots bursts of a bootstrap, the
 * first sent with `seed` (0, or a stored pair), the others with the pair
 * that otx_track() gives after the first. */
void otx_track_boot(struct otx_track *t, otx_c32 seed);
/* A new pair from one result: 0 = *pair changed, 1 = rejected (the pair
 * stays; in BOOT the bootstrap starts again from its seed, and from the
 * pair 0 after rejects_max rejects in a row), 2 = bootstrap
 * again (NONE; *pair is the last trusted pair, a seed), 3 = the bootstrap
 * goes on: send its next shot with *pair (no burst of the station may use
 * it yet). pll_ok: the caller saw the RX PLL locked. */
int  otx_track(struct otx_track *t, const struct otx_track_config *tc,
               const struct otx_result *res, bool pll_ok, otx_c32 *pair);

#ifdef __cplusplus
}
#endif

#endif /* OTXCAL_H */
