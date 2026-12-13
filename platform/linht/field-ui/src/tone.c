/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#include "tone.h"
#include "radio.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define RATE 16000
#define CHUNK 320              /* 20 ms */

static pthread_t thr;
static atomic_bool run;
static atomic_int f_milli;     /* pitch, mHz */
static atomic_int vol;         /* 0..100 */
static int fd = -1;
static pthread_mutex_t beep_mx = PTHREAD_MUTEX_INITIALIZER;
static double beep_hz[FU_BEEP_MAX];
static long beep_left[FU_BEEP_MAX];  /* samples per segment */
static int beep_n, beep_i;
static atomic_int beep_vol;
static atomic_long beep_end_ms;      /* CLOCK_MONOTONIC ms, sound out */
static pid_t pid = -1;
static struct fu_tone_cfg cfg;
static bool saved;

static int sh(const char *cmd, const char *input)
{
    FILE *p = popen(cmd, input ? "w" : "r");
    char b[256];

    if (!p)
        return -1;
    if (input)
        fputs(input, p);
    else
        while (fgets(b, sizeof(b), p))
            ;
    return pclose(p);
}

static long mono_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

void fu_tone_beep(const double *hz, const int *ms, int n, int volume)
{
    long total = 0;

    if (n > FU_BEEP_MAX)
        n = FU_BEEP_MAX;
    pthread_mutex_lock(&beep_mx);
    for (int i = 0; i < n; i++) {
        beep_hz[i] = hz[i];
        beep_left[i] = (long)ms[i] * RATE / 1000;
        total += ms[i];
    }
    beep_i = 0;
    beep_n = n;
    atomic_store(&beep_vol, volume < 0 ? 0 : volume > 100 ? 100 : volume);
    pthread_mutex_unlock(&beep_mx);
    /* the player buffers about 0.5 s */
    atomic_store(&beep_end_ms, mono_ms() + total + 600);
}

bool fu_tone_beep_busy(void)
{
    return mono_ms() < atomic_load(&beep_end_ms);
}

/* The pitch of the beep at this sample, or -1 without a beep. */
static double beep_sample(void)
{
    double hz = -1;

    if (pthread_mutex_trylock(&beep_mx) != 0)
        return -1;
    while (beep_i < beep_n && beep_left[beep_i] <= 0)
        beep_i++;
    if (beep_i < beep_n) {
        hz = beep_hz[beep_i];
        beep_left[beep_i]--;
    }
    pthread_mutex_unlock(&beep_mx);
    return hz;
}

static void *worker(void *arg)
{
    int16_t buf[CHUNK];
    double ph = 0, f = 0, amp = 0;

    (void)arg;
    while (atomic_load(&run)) {
        double fw = atomic_load(&f_milli) / 1000.0;
        double aw = fw > 0 ? fu_sound_amp(atomic_load(&vol)) : 0.0;

        for (int i = 0; i < CHUNK; i++) {
            double bh = beep_sample();

            if (bh >= 0) {
                /* beep: quick edges (1 ms), no glide of the pitch */
                double ab = bh > 0 ? fu_sound_amp(atomic_load(&beep_vol)) : 0;

                f = bh > 0 ? bh : f;
                amp += (ab - amp) * 0.06;
                ph += 2 * M_PI * f / RATE;
                if (ph > 2 * M_PI)
                    ph -= 2 * M_PI;
                buf[i] = (int16_t)(32767.0 * amp * sin(ph));
                continue;
            }
            /* glide: no clicks when the pitch or the level changes */
            f += (fw - f) * 0.002;
            amp += (aw - amp) * 0.002;
            ph += 2 * M_PI * f / RATE;
            if (ph > 2 * M_PI)
                ph -= 2 * M_PI;
            buf[i] = (int16_t)(32767.0 * amp * sin(ph));
        }
        for (size_t o = 0; o < sizeof(buf); ) {
            ssize_t n = write(fd, (char *)buf + o, sizeof(buf) - o);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0) {
                atomic_store(&run, false);
                break;
            }
            o += (size_t)n;
        }
    }
    return NULL;
}

int fu_tone_start(const struct fu_tone_cfg *c)
{
    int p[2];
    char cmd[300];

    if (atomic_load(&run))
        return 0;
    pthread_mutex_lock(&beep_mx);
    beep_n = 0;
    pthread_mutex_unlock(&beep_mx);
    cfg = *c;
    saved = false;
    if (cfg.mixer) {
        char path[300];

        unlink(cfg.state_file);
        snprintf(cmd, sizeof(cmd), "alsactl store -f '%s' %s 2>/dev/null",
                 cfg.state_file, cfg.card);
        saved = sh(cmd, NULL) == 0 && access(cfg.state_file, R_OK) == 0;
        fu_speaker_path_cmds(path, sizeof(path));
        snprintf(cmd, sizeof(cmd), "amixer -c %s -q -s >/dev/null 2>&1",
                 cfg.card);
        sh(cmd, path);
    }
    if (pipe2(p, O_CLOEXEC) != 0)
        return -1;
    snprintf(cmd, sizeof(cmd), cfg.player, cfg.device);
    pid = fork();
    if (pid < 0) {
        close(p[0]);
        close(p[1]);
        return -1;
    }
    if (pid == 0) {
        dup2(p[0], 0);
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    close(p[0]);
    fd = p[1];
    atomic_store(&run, true);
    if (pthread_create(&thr, NULL, worker, NULL) != 0) {
        atomic_store(&run, false);
        kill(pid, SIGTERM);
        close(fd);
        fd = -1;
        waitpid(pid, NULL, 0);
        pid = -1;
        return -1;
    }
    return 0;
}

void fu_tone_set(double hz, int volume)
{
    atomic_store(&f_milli, (int)(hz * 1000.0));
    atomic_store(&vol, volume < 0 ? 0 : volume > 100 ? 100 : volume);
}

bool fu_tone_running(void)
{
    return atomic_load(&run);
}

void fu_tone_stop(void)
{
    bool was = fd >= 0;

    atomic_store(&run, false);
    /* The player goes first: a write that waits for it then fails. */
    if (pid > 0)
        kill(pid, SIGTERM);
    if (fd >= 0) {
        pthread_join(thr, NULL);
        close(fd);
        fd = -1;
    }
    if (pid > 0) {
        int st;

        while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
            ;
        pid = -1;
    }
    if (was && saved) {
        char cmd[300];

        snprintf(cmd, sizeof(cmd), "alsactl restore -f '%s' %s 2>/dev/null",
                 cfg.state_file, cfg.card);
        sh(cmd, NULL);
        saved = false;
    }
}
