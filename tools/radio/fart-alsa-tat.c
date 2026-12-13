/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fart-alsa-tat: measure the T/R turnaround of a radio with the alsa
 * backend (LinHT, Raspberry Pi SX1255 HAT). It transmits: use it only on a frequency and
 * with a level you are allowed to use.
 *
 *   loop   Send short tone bursts and look at the own RX samples.
 *          With the helper option --rx-on-in-tx the receiver hears the
 *          own burst:
 *            first = decision (end of the RX block that the first TX
 *                    block answers) -> the burst shows in the RX samples
 *            last  = nominal burst end (decision + burst length) -> the
 *                    burst is gone from the RX samples
 *          Both are the sum of the TX latency and the RX latency: the
 *          time after which another station of the same kind sees the
 *          burst. Without --rx-on-in-tx the SX1255 receiver is off in
 *          transmit state; then first/last show how long the RX samples
 *          are disturbed.
 *   ping   Send a burst and measure the time from its nominal end to an
 *          answer of another unit that runs "echo".
 *   echo   Answer each received burst with a burst, in the first block
 *          after its end.
 *
 * Times are in the sample clock of the station (capture stream).
 */
#define _GNU_SOURCE
#include <complex.h>
#include <errno.h>
#include <getopt.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fart/radio.h"

#define RAMP 4u     /* samples of the raised-cosine ramp */
#define SMOOTH 8u   /* samples of the power average      */

static volatile sig_atomic_t stop;

static void on_signal(int sig)
{
    (void)sig;
    stop = 1;
}

struct stat3 {
    double min, max, sum;
    unsigned n;
};

static void stat_add(struct stat3 *s, double v)
{
    if (!s->n || v < s->min)
        s->min = v;
    if (!s->n || v > s->max)
        s->max = v;
    s->sum += v;
    s->n++;
}

static void stat_print(const char *name, const struct stat3 *s)
{
    if (s->n)
        printf("%-10s n=%u  min %.0f  mean %.0f  max %.0f us\n", name, s->n,
               s->min, s->sum / s->n, s->max);
    else
        printf("%-10s no value\n", name);
}

static void usage(void)
{
    fprintf(stderr,
"Usage: fart-alsa-tat loop|ping|echo --ctl COMMAND [OPTIONS]\n"
"Measure the T/R turnaround of the alsa radio backend (see the source).\n\n"
"  --ctl COMMAND      RF path helper of the board, with its options\n"
"  --rx-dev DEV, --tx-dev DEV   PCM devices, default hw:SX1255,0 and ,1\n"
"  --radio-rate HZ    SX1255 stream rate, default 500000\n"
"  --rate HZ          station rate, default 62500\n"
"  --block N          samples per block, default 64\n"
"  --tx-buffer-us US, --cushion-us US, --key-lead-us US, --tail-us US,\n"
"  --guard-us US\n"
"                     as the keys of the backend; 0 = default\n"
"  --rt-prio N        SCHED_FIFO priority of the I/O thread, default 0\n"
"  --bursts N         default 20 (echo: run until a signal)\n"
"  --burst-ms MS      default 4\n"
"  --gap-ms MS        time between bursts, default 150\n"
"  --level L          digital peak level 0..1, default 0.5\n"
"  --no-mute          look at the RX samples during the own burst (loop)\n"
"  --dump FILE        loop, ping: power of each sample of the last burst\n");
}

int main(int argc, char **argv)
{
    static const struct option opts[] = {
        { "ctl", required_argument, NULL, 'c' },
        { "rx-dev", required_argument, NULL, 'x' },
        { "tx-dev", required_argument, NULL, 'y' },
        { "radio-rate", required_argument, NULL, 'R' },
        { "rate", required_argument, NULL, 'r' },
        { "block", required_argument, NULL, 'b' },
        { "tx-buffer-us", required_argument, NULL, 'B' },
        { "cushion-us", required_argument, NULL, 'C' },
        { "tail-us", required_argument, NULL, 'T' },
        { "key-lead-us", required_argument, NULL, 'K' },
        { "guard-us", required_argument, NULL, 'G' },
        { "rt-prio", required_argument, NULL, 'P' },
        { "bursts", required_argument, NULL, 'n' },
        { "burst-ms", required_argument, NULL, 'm' },
        { "gap-ms", required_argument, NULL, 'g' },
        { "level", required_argument, NULL, 'l' },
        { "no-mute", no_argument, NULL, 'M' },
        { "dump", required_argument, NULL, 'd' },
        { "help", no_argument, NULL, 'h' },
        { NULL, 0, NULL, 0 },
    };
    struct fart_radio_alsa_config ac;
    struct fart_radio_alsa_stats rs;
    struct fart_radio_info info;
    struct stat3 s_first = { 0 }, s_last = { 0 }, s_echo = { 0 };
    const char *ctl_cmd = NULL, *dump = NULL, *mode;
    unsigned bursts = 20, burst_ms = 4, gap_ms = 150, done = 0;
    fart_radio_t *radio;
    fart_cf32_t *txb;
    float *pw;                  /* power of each sample of the window */
    uint32_t L, fs, burst_n, win_n, gap_n, pw_n = 0;
    uint64_t t_next, t_dec = 0, tx_pos = 0;
    double base = 0, base_acc = 0;
    unsigned base_n = 0;
    bool sending = false, capturing = false, echo_mode, ping_mode;
    /* echo */
    unsigned high_run = 0;
    bool heard = false;
    struct sigaction sa;
    int opt;

    memset(&ac, 0, sizeof(ac));
    ac.radio_rate = 500000;
    ac.sample_rate = 62500;
    while ((opt = getopt_long(argc, argv, "h", opts, NULL)) != -1) {
        switch (opt) {
        case 'c': ctl_cmd = optarg; break;
        case 'x': ac.rx_device = optarg; break;
        case 'y': ac.tx_device = optarg; break;
        case 'R': ac.radio_rate = (uint32_t)atoi(optarg); break;
        case 'r': ac.sample_rate = (uint32_t)atoi(optarg); break;
        case 'b': ac.block_len = (uint32_t)atoi(optarg); break;
        case 'B': ac.tx_buffer_us = (uint32_t)atoi(optarg); break;
        case 'C': ac.tx_cushion_us = (uint32_t)atoi(optarg); break;
        case 'T': ac.tx_tail_us = (uint32_t)atoi(optarg); break;
        case 'K': ac.tx_key_lead_us = (uint32_t)atoi(optarg); break;
        case 'G': ac.rx_guard_us = (uint32_t)atoi(optarg); break;
        case 'P': ac.rt_prio = atoi(optarg); break;
        case 'n': bursts = (unsigned)atoi(optarg); break;
        case 'm': burst_ms = (unsigned)atoi(optarg); break;
        case 'g': gap_ms = (unsigned)atoi(optarg); break;
        case 'l': ac.tx_level = (float)atof(optarg); break;
        case 'M': ac.rx_no_mute = true; break;
        case 'd': dump = optarg; break;
        default: usage(); return opt == 'h' ? 0 : 2;
        }
    }
    if (optind + 1 != argc || !ctl_cmd || burst_ms < 1 || burst_ms > 200 ||
        gap_ms < 50) {
        usage();
        return 2;
    }
    mode = argv[optind];
    echo_mode = !strcmp(mode, "echo");
    ping_mode = !strcmp(mode, "ping");
    if (!echo_mode && !ping_mode && strcmp(mode, "loop")) {
        usage();
        return 2;
    }

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    ac.tx_max_ms = burst_ms + 100;
    ac.ctl = fart_radio_ctl_cmd_open(ctl_cmd, 5000);
    if (!ac.ctl) {
        fprintf(stderr, "fart-alsa-tat: helper: %s\n", strerror(errno));
        return 1;
    }
    radio = fart_radio_alsa_open(&ac);
    if (!radio) {
        fprintf(stderr, "fart-alsa-tat: radio: %s\n", strerror(errno));
        ac.ctl->ops->close(ac.ctl);
        return 1;
    }
    fart_radio_get_info(radio, &info);
    L = info.block_len;
    fs = info.sample_rate;
    burst_n = (uint32_t)((uint64_t)burst_ms * fs / 1000u);
    burst_n = (burst_n + L - 1) / L * L;
    gap_n = (uint32_t)((uint64_t)gap_ms * fs / 1000u);
    win_n = burst_n + fs * 40u / 1000u;        /* burst + 40 ms */
    txb = calloc(L, sizeof(*txb));
    pw = calloc(win_n, sizeof(*pw));
    if (!txb || !pw)
        return 1;
    t_next = (uint64_t)fs / 2;                 /* settle for 0.5 s */

    while (!stop && (echo_mode || done < bursts)) {
        struct fart_radio_block blk;
        bool active = false;
        double p = 0;

        if (fart_radio_recv(radio, &blk) != 0) {
            fprintf(stderr, "fart-alsa-tat: radio: %s\n", strerror(errno));
            break;
        }
        for (uint32_t i = 0; i < L; i++) {
            float v = crealf(blk.iq[i]) * crealf(blk.iq[i]) +
                      cimagf(blk.iq[i]) * cimagf(blk.iq[i]);

            p += v;
            if (capturing && pw_n < win_n)
                pw[pw_n++] = v;
        }
        p /= L;

        if (capturing && pw_n == win_n) {
            /* Analyse the window. */
            double thr_hi = base * 10.0, thr_lo = base / 10.0, acc = 0;
            int first = -1, last = -1, echo = -1;

            capturing = false;
            for (uint32_t i = 0; i < win_n; i++) {
                double a;

                acc += pw[i];
                if (i >= SMOOTH)
                    acc -= pw[i - SMOOTH];
                if (i + 1 < SMOOTH)
                    continue;
                a = acc / SMOOTH;
                if (ping_mode) {
                    /* The answer: strong signal after the own burst. */
                    if (echo < 0 && i > burst_n && a > base * 10.0)
                        echo = (int)i - (int)SMOOTH + 1;
                } else if (a > thr_hi || a < thr_lo) {
                    if (first < 0)
                        first = (int)i - (int)SMOOTH + 1;
                    last = (int)i;
                }
            }
            if (ping_mode) {
                if (echo >= 0) {
                    double us = 1e6 * (echo - (double)burst_n) / fs;

                    stat_add(&s_echo, us);
                    printf("burst %u: echo %.0f us after the nominal end\n",
                           done, us);
                } else {
                    printf("burst %u: no echo\n", done);
                }
            } else if (first >= 0) {
                double f = 1e6 * first / fs;
                double l = 1e6 * (last + 1 - (double)burst_n) / fs;

                stat_add(&s_first, f);
                stat_add(&s_last, l);
                printf("burst %u: first %.0f us, last %.0f us\n", done, f, l);
            } else {
                printf("burst %u: nothing seen\n", done);
            }
            fflush(stdout);
            done++;
            if (dump && done == bursts) {
                FILE *f = fopen(dump, "w");

                if (f) {
                    for (uint32_t i = 0; i < win_n; i++)
                        fprintf(f, "%.1f %.2f\n", 1e6 * i / fs,
                                10.0 * log10(pw[i] + 1e-20));
                    fclose(f);
                }
            }
        }

        if (echo_mode) {
            /* A burst: at least 1 ms of strong signal, then a block
             * without it. Answer in this block. */
            unsigned need = fs / 1000u / L + 1;

            if (!sending && !blk.blanked && base > 0) {
                if (p > base * 30.0) {
                    high_run++;
                } else {
                    if (high_run >= need)
                        heard = true;
                    high_run = 0;
                }
            }
            if (heard && !sending) {
                heard = false;
                sending = true;
                tx_pos = 0;
                done++;
            }
        } else if (!sending && !capturing &&
                   blk.sample_index + L >= t_next) {
            sending = true;
            capturing = true;
            tx_pos = 0;
            pw_n = 0;
            t_dec = blk.sample_index + L;
            t_next = t_dec + burst_n + gap_n;
            base = base_n ? base_acc / base_n : 0;
            base_acc = 0;
            base_n = 0;
        }
        /* Noise level between the bursts (not next to them). */
        if (!sending && !capturing && !blk.blanked) {
            if (echo_mode) {
                if (p < base * 4.0 || base == 0) {
                    base_acc += p;
                    if (++base_n == 256) {
                        base = base_acc / base_n;
                        base_acc = 0;
                        base_n = 0;
                    }
                }
            } else if (blk.sample_index + L + fs / 50u >= t_next) {
                base_acc += p;
                base_n++;
            }
        }

        if (sending) {
            for (uint32_t i = 0; i < L; i++) {
                uint64_t k = tx_pos + i;
                float w = 1.0f;

                if (k < RAMP)
                    w = 0.5f - 0.5f * cosf((float)M_PI * (k + 0.5f) / RAMP);
                else if (k + RAMP >= burst_n)
                    w = 0.5f - 0.5f * cosf((float)M_PI *
                                           (burst_n - k - 0.5f) / RAMP);
                /* tone at fs / 8 */
                txb[i] = w * cexpf(I * (float)M_PI / 4.0f * (float)(k % 8));
            }
            tx_pos += L;
            active = true;
            if (tx_pos >= burst_n)
                sending = false;
        }
        if (fart_radio_send(radio, active, txb) != 0) {
            fprintf(stderr, "fart-alsa-tat: radio: %s\n", strerror(errno));
            break;
        }
    }

    /* Let the last burst leave. */
    for (unsigned i = 0; i < fs / 20u / L && !stop; i++) {
        struct fart_radio_block blk;

        if (fart_radio_recv(radio, &blk) != 0 ||
            fart_radio_send(radio, false, NULL) != 0)
            break;
    }
    (void)t_dec;
    if (ping_mode) {
        stat_print("echo", &s_echo);
    } else if (!echo_mode) {
        stat_print("first", &s_first);
        stat_print("last", &s_last);
    } else {
        printf("answered %u bursts\n", done);
    }
    if (fart_radio_alsa_get_stats(radio, &rs) == 0) {
        printf("radio: rate %.1f S/s, period %u, tx buffer %u frames, "
               "rt %d\n", rs.measured_rate, rs.period_frames,
               rs.tx_buffer_frames, rs.rt);
        printf("radio: bursts %llu, xruns %llu, tx_late %llu, tx_dropped "
               "%llu, wd %llu, overruns %llu\n",
               (unsigned long long)rs.tx_bursts,
               (unsigned long long)rs.xruns, (unsigned long long)rs.tx_late,
               (unsigned long long)rs.tx_dropped,
               (unsigned long long)rs.tx_wd_trips,
               (unsigned long long)rs.overruns);
        printf("radio: set_tx(true) %u (max %u) us, set_tx(false) %u (max "
               "%u) us\n", rs.ctl_tx_us, rs.ctl_tx_max_us, rs.ctl_rx_us,
               rs.ctl_rx_max_us);
        printf("radio: key %u (max %u) us, unkey %u (max %u) us, blank "
               "beyond burst %u (max %u) us\n", rs.key_us, rs.key_max_us,
               rs.unkey_us, rs.unkey_max_us, rs.blank_us, rs.blank_max_us);
        printf("radio: station %u (max %u) us, loop max %u us, tx fill "
               "%u..%u frames, rx backlog max %u frames\n", rs.station_us,
               rs.station_max_us, rs.loop_max_us, rs.tx_fill_min,
               rs.tx_fill_max, rs.rx_backlog_max);
    }
    fart_radio_close(radio);
    free(txb);
    free(pw);
    return 0;
}
