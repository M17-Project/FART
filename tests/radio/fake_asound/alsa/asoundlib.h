/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * A model of libasound for the test of the ALSA backend
 * (test_alsa_xrun.c): only the calls of src/radio/alsa.c. The capture
 * stream gives low noise, one period per period time, and the test can
 * make the next read or write fail as an overrun or underrun does.
 */
#ifndef FAKE_ASOUNDLIB_H
#define FAKE_ASOUNDLIB_H

#include <alloca.h>
#include <stdio.h>
#include <stdatomic.h>
#include <string.h>

typedef struct fake_pcm snd_pcm_t;
typedef long snd_pcm_sframes_t;
typedef unsigned long snd_pcm_uframes_t;
typedef struct { unsigned rate; } snd_pcm_hw_params_t;
typedef struct { int unused; } snd_pcm_sw_params_t;
typedef enum { SND_PCM_STREAM_PLAYBACK, SND_PCM_STREAM_CAPTURE }
    snd_pcm_stream_t;
typedef enum { SND_PCM_ACCESS_RW_INTERLEAVED } snd_pcm_access_t;
typedef enum { SND_PCM_FORMAT_S32_LE } snd_pcm_format_t;

#define snd_pcm_hw_params_alloca(p) \
    do { *(p) = alloca(sizeof(**(p))); memset(*(p), 0, sizeof(**(p))); } \
    while (0)
#define snd_pcm_sw_params_alloca(p) \
    do { *(p) = alloca(sizeof(**(p))); memset(*(p), 0, sizeof(**(p))); } \
    while (0)

int snd_pcm_open(snd_pcm_t **pcm, const char *name, snd_pcm_stream_t stream,
                 int mode);
int snd_pcm_close(snd_pcm_t *pcm);
int snd_pcm_hw_params_any(snd_pcm_t *pcm, snd_pcm_hw_params_t *hw);
int snd_pcm_hw_params_set_access(snd_pcm_t *pcm, snd_pcm_hw_params_t *hw,
                                 snd_pcm_access_t a);
int snd_pcm_hw_params_set_format(snd_pcm_t *pcm, snd_pcm_hw_params_t *hw,
                                 snd_pcm_format_t f);
int snd_pcm_hw_params_set_channels(snd_pcm_t *pcm, snd_pcm_hw_params_t *hw,
                                   unsigned n);
int snd_pcm_hw_params_set_rate_near(snd_pcm_t *pcm, snd_pcm_hw_params_t *hw,
                                    unsigned *rate, int *dir);
int snd_pcm_hw_params_set_period_size_near(snd_pcm_t *pcm,
                                           snd_pcm_hw_params_t *hw,
                                           snd_pcm_uframes_t *n, int *dir);
int snd_pcm_hw_params_set_buffer_size_near(snd_pcm_t *pcm,
                                           snd_pcm_hw_params_t *hw,
                                           snd_pcm_uframes_t *n);
int snd_pcm_hw_params(snd_pcm_t *pcm, snd_pcm_hw_params_t *hw);
int snd_pcm_sw_params_current(snd_pcm_t *pcm, snd_pcm_sw_params_t *sw);
int snd_pcm_sw_params_set_start_threshold(snd_pcm_t *pcm,
                                          snd_pcm_sw_params_t *sw,
                                          snd_pcm_uframes_t n);
int snd_pcm_sw_params_set_avail_min(snd_pcm_t *pcm, snd_pcm_sw_params_t *sw,
                                    snd_pcm_uframes_t n);
int snd_pcm_sw_params(snd_pcm_t *pcm, snd_pcm_sw_params_t *sw);
int snd_pcm_drop(snd_pcm_t *pcm);
int snd_pcm_prepare(snd_pcm_t *pcm);
int snd_pcm_start(snd_pcm_t *pcm);
int snd_pcm_delay(snd_pcm_t *pcm, snd_pcm_sframes_t *d);
snd_pcm_sframes_t snd_pcm_avail_update(snd_pcm_t *pcm);
snd_pcm_sframes_t snd_pcm_readi(snd_pcm_t *pcm, void *buf,
                                snd_pcm_uframes_t n);
snd_pcm_sframes_t snd_pcm_writei(snd_pcm_t *pcm, const void *buf,
                                 snd_pcm_uframes_t n);

/* The test side. An error value (-EPIPE, -ESTRPIPE) makes the next read
 * of the capture stream, or the next write of the playback stream in the
 * sample loop, fail once with it. */
extern atomic_int fake_rx_err, fake_tx_err;
extern atomic_int fake_starts;      /* snd_pcm_start() of the capture     */
/* While set, a read of the capture stream waits: the I/O thread hangs
 * in snd_pcm_readi(), as on a stream that delivers nothing. */
extern atomic_bool fake_rx_hold;
extern atomic_bool fake_rx_held;    /* a read waits for fake_rx_hold      */

#endif
