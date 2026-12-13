/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The model of libasound, see alsa/asoundlib.h in this folder. */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

#include <alsa/asoundlib.h>

struct fake_pcm {
    bool capture, running;
    unsigned rate;
    uint32_t seed;
};

atomic_int fake_rx_err, fake_tx_err, fake_starts;
atomic_bool fake_rx_hold, fake_rx_held;

int snd_pcm_open(snd_pcm_t **pcm, const char *name, snd_pcm_stream_t stream,
                 int mode)
{
    (void)name;
    (void)mode;
    *pcm = calloc(1, sizeof(**pcm));
    if (!*pcm)
        return -ENOMEM;
    (*pcm)->capture = stream == SND_PCM_STREAM_CAPTURE;
    (*pcm)->seed = 1;
    return 0;
}

int snd_pcm_close(snd_pcm_t *pcm)
{
    free(pcm);
    return 0;
}

int snd_pcm_hw_params_any(snd_pcm_t *pcm, snd_pcm_hw_params_t *hw)
{
    (void)pcm;
    (void)hw;
    return 0;
}

int snd_pcm_hw_params_set_access(snd_pcm_t *pcm, snd_pcm_hw_params_t *hw,
                                 snd_pcm_access_t a)
{
    (void)pcm;
    (void)hw;
    (void)a;
    return 0;
}

int snd_pcm_hw_params_set_format(snd_pcm_t *pcm, snd_pcm_hw_params_t *hw,
                                 snd_pcm_format_t f)
{
    (void)pcm;
    (void)hw;
    (void)f;
    return 0;
}

int snd_pcm_hw_params_set_channels(snd_pcm_t *pcm, snd_pcm_hw_params_t *hw,
                                   unsigned n)
{
    (void)pcm;
    (void)hw;
    return n == 2 ? 0 : -EINVAL;
}

int snd_pcm_hw_params_set_rate_near(snd_pcm_t *pcm, snd_pcm_hw_params_t *hw,
                                    unsigned *rate, int *dir)
{
    (void)pcm;
    (void)dir;
    hw->rate = *rate;
    return 0;
}

int snd_pcm_hw_params_set_period_size_near(snd_pcm_t *pcm,
                                           snd_pcm_hw_params_t *hw,
                                           snd_pcm_uframes_t *n, int *dir)
{
    (void)pcm;
    (void)hw;
    (void)n;
    (void)dir;
    return 0;
}

int snd_pcm_hw_params_set_buffer_size_near(snd_pcm_t *pcm,
                                           snd_pcm_hw_params_t *hw,
                                           snd_pcm_uframes_t *n)
{
    (void)pcm;
    (void)hw;
    (void)n;
    return 0;
}

int snd_pcm_hw_params(snd_pcm_t *pcm, snd_pcm_hw_params_t *hw)
{
    pcm->rate = hw->rate;
    return 0;
}

int snd_pcm_sw_params_current(snd_pcm_t *pcm, snd_pcm_sw_params_t *sw)
{
    (void)pcm;
    (void)sw;
    return 0;
}

int snd_pcm_sw_params_set_start_threshold(snd_pcm_t *pcm,
                                          snd_pcm_sw_params_t *sw,
                                          snd_pcm_uframes_t n)
{
    (void)pcm;
    (void)sw;
    (void)n;
    return 0;
}

int snd_pcm_sw_params_set_avail_min(snd_pcm_t *pcm, snd_pcm_sw_params_t *sw,
                                    snd_pcm_uframes_t n)
{
    (void)pcm;
    (void)sw;
    (void)n;
    return 0;
}

int snd_pcm_sw_params(snd_pcm_t *pcm, snd_pcm_sw_params_t *sw)
{
    (void)pcm;
    (void)sw;
    return 0;
}

int snd_pcm_drop(snd_pcm_t *pcm)
{
    pcm->running = false;
    return 0;
}

int snd_pcm_prepare(snd_pcm_t *pcm)
{
    pcm->running = false;
    return 0;
}

int snd_pcm_start(snd_pcm_t *pcm)
{
    pcm->running = true;
    if (pcm->capture)
        atomic_fetch_add(&fake_starts, 1);
    return 0;
}

/* The playback buffer holds two periods of the generic build. */
int snd_pcm_delay(snd_pcm_t *pcm, snd_pcm_sframes_t *d)
{
    (void)pcm;
    *d = 256;
    return 0;
}

snd_pcm_sframes_t snd_pcm_avail_update(snd_pcm_t *pcm)
{
    (void)pcm;
    return 0;
}

/* One period takes its time, as on a sound card; the samples are noise
 * 60 dB below full scale. */
snd_pcm_sframes_t snd_pcm_readi(snd_pcm_t *pcm, void *buf,
                                snd_pcm_uframes_t n)
{
    struct timespec ts = { 0, 0 };
    int32_t *x = buf;
    int err = atomic_exchange(&fake_rx_err, 0);

    if (err)
        return err;
    if (!pcm->running)
        return -EBADFD;
    while (atomic_load(&fake_rx_hold)) {
        atomic_store(&fake_rx_held, true);
        ts.tv_nsec = 1000000;
        nanosleep(&ts, NULL);
    }
    atomic_store(&fake_rx_held, false);
    ts.tv_nsec = (long)((uint64_t)n * 1000000000u / pcm->rate);
    nanosleep(&ts, NULL);
    for (snd_pcm_uframes_t i = 0; i < 2 * n; i++) {
        pcm->seed = pcm->seed * 1664525u + 1013904223u;
        x[i] = (int32_t)(pcm->seed >> 11) - (1 << 20);
    }
    return (snd_pcm_sframes_t)n;
}

/* The writes before the start fill the buffer; only a write of the
 * sample loop can fail. */
snd_pcm_sframes_t snd_pcm_writei(snd_pcm_t *pcm, const void *buf,
                                 snd_pcm_uframes_t n)
{
    (void)buf;
    if (pcm->running) {
        int err = atomic_exchange(&fake_tx_err, 0);

        if (err)
            return err;
    }
    return (snd_pcm_sframes_t)n;
}
