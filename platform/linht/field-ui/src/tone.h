/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Aiming tone of the field UI: a continuous sine on the speaker whose
 * pitch the UI changes at any time. A thread writes 16-bit samples to a
 * player process (aplay) through a pipe; the pipe paces it. Before the
 * start the mixer of the card is saved (alsactl) and the speaker path is
 * set (fu_speaker_path_cmds(), the same as the field test); the stop
 * restores the mixer. The level is the volume (fu_sound_amp()).
 */
#ifndef FU_TONE_H
#define FU_TONE_H

#include <stdbool.h>

struct fu_tone_cfg {
    const char *card;          /* "0" */
    const char *device;        /* "plughw:0,0" */
    const char *state_file;    /* saved mixer */
    const char *player;        /* command, %s = device */
    bool mixer;                /* set and restore the mixer */
};

int fu_tone_start(const struct fu_tone_cfg *c);
/* hz 0 = silence; volume 0..100 %. */
void fu_tone_set(double hz, int volume);
void fu_tone_stop(void);
bool fu_tone_running(void);

/*
 * A short sound over the tone (or the silence): n segments of hz[i] for
 * ms[i] milliseconds (hz 0 = a pause), at volume 0..100 %. The tone must
 * run (fu_tone_start(); with hz 0 it is silent). After the beep the tone
 * goes on as before. Up to FU_BEEP_MAX segments.
 */
#define FU_BEEP_MAX 6
void fu_tone_beep(const double *hz, const int *ms, int n, int volume);
/* A beep is still playing (or waits in the pipe of the player). */
bool fu_tone_beep_busy(void);

#endif
