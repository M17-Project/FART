/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Spectrum of the received samples. See spectrum.h. */
#include <complex.h>
#include <math.h>
#include <string.h>
#include <time.h>

#include "spectrum.h"

uint8_t fd_spec_code(float dbfs)
{
    float v = (dbfs + 127.5f) * 2.0f;

    if (!(v > 0.0f))
        return 0;
    if (v >= 255.0f)
        return 255;
    return (uint8_t)lrintf(v);
}

int fd_spec_init(struct fd_spec *s, uint32_t rate, double center_hz)
{
    uint32_t seq = s->seq, epoch = s->epoch;
    double sum = 0.0;

    fd_spec_free(s);
    memset(s, 0, sizeof(*s));
    s->seq = seq;
    s->epoch = epoch + 1;
    s->rate = rate ? rate : 1;
    s->center_hz = center_hz;
    s->fft = fart_fft_create(FD_SPEC_N);
    if (!s->fft)
        return -1;
    for (unsigned i = 0; i < FD_SPEC_N; i++) {
        s->win[i] = (float)(0.5 - 0.5 * cos(2.0 * M_PI * i / FD_SPEC_N));
        sum += s->win[i];
    }
    /* a tone of amplitude A: |X| = A sum(w), so w / sum(w) gives A^2 */
    for (unsigned i = 0; i < FD_SPEC_N; i++)
        s->win[i] = (float)(s->win[i] / sum);
    s->stride = (uint32_t)((uint64_t)s->rate * FD_SPEC_STRIDE_US / 1000000u);
    if (s->stride < FD_SPEC_N)
        s->stride = FD_SPEC_N;
    s->row_len = (uint32_t)((uint64_t)s->rate * FD_SPEC_ROW_MS / 1000u);
    s->carrier_every = (uint32_t)((uint64_t)s->rate * FD_SPEC_CARRIER_MS /
                                  1000u);
    s->win_ok = true;
    return 0;
}

void fd_spec_free(struct fd_spec *s)
{
    if (s->fft)
        fart_fft_destroy(s->fft);
    s->fft = NULL;
}

static void row_clear(struct fd_spec *s)
{
    for (unsigned i = 0; i < FD_SPEC_N; i++) {
        s->rmax[i] = 0.0f;
        s->rsum[i] = 0.0;
    }
    s->rn = 0;
    s->rclip = false;
    s->row_pos = 0;
}

void fd_spec_retune(struct fd_spec *s, double center_hz)
{
    s->center_hz = center_hz;
    s->epoch++;
    s->fill = 0;
    s->win_bad = false;
    s->win_ok = true;
    s->win_clip = false;
    s->settle_until = s->end + (uint64_t)s->rate * FD_SPEC_SETTLE_MS / 1000u;
    row_clear(s);
}

void fd_spec_arm(struct fd_spec *s, bool on)
{
    if (on && !s->armed)
        row_clear(s);
    s->armed = on;
}

double fd_spec_bin_hz(const struct fd_spec *s)
{
    return (double)s->rate / FD_SPEC_N;
}

static void row_close(struct fd_spec *s)
{
    struct fd_spec_row *r = &s->rows[s->head];

    r->seq = ++s->seq;
    r->n = s->rn;
    r->clip = s->rclip;
    r->epoch = s->epoch;
    r->center_hz = s->center_hz;
    for (unsigned i = 0; i < FD_SPEC_N; i++) {
        if (s->rn) {
            r->max[i] = fd_spec_code(10.0f * log10f(s->rmax[i] + 1e-14f));
            r->avg[i] = fd_spec_code((float)(10.0 * log10(s->rsum[i] / s->rn +
                                                          1e-14)));
        } else {
            r->max[i] = r->avg[i] = 0;
        }
    }
    s->head = (s->head + 1) % FD_SPEC_ROWS;
    if (s->count < FD_SPEC_ROWS)
        s->count++;
    row_clear(s);
}

static double mono_us(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec * 1e-3;
}

/* The window is full: the periodogram when somebody needs it. nox: a
 * window without samples, of which only the carrier feed is due. */
static bool window_done(struct fd_spec *s, float *psd, bool nox)
{
    bool carrier = s->carrier_wait == 0 && s->win_ok && (psd || nox);
    bool use = !s->win_bad && (s->armed || carrier);

    if (use && nox) {
        use = carrier;
        s->due_index = s->win_index;
    } else if (use) {
        double t0 = mono_us(), dt;

        for (unsigned i = 0; i < FD_SPEC_N; i++)
            s->x[i] = s->win[i] * s->buf[i];
        fart_fft_run(s->fft, s->x);
        for (unsigned i = 0; i < FD_SPEC_N; i++) {
            unsigned k = (i + FD_SPEC_N / 2) % FD_SPEC_N;
            float p = crealf(s->x[k]) * crealf(s->x[k]) +
                      cimagf(s->x[k]) * cimagf(s->x[k]);

            if (s->armed) {
                if (p > s->rmax[i])
                    s->rmax[i] = p;
                s->rsum[i] += p;
            }
            if (carrier)
                psd[i] = p;
        }
        if (s->armed) {
            s->rn++;
            s->rclip = s->rclip || s->win_clip;
        }
        dt = mono_us() - t0;
        s->ffts++;
        s->fft_us_sum += dt;
        if (dt > s->fft_us_max)
            s->fft_us_max = dt;
    }
    s->fill = 0;
    s->win_bad = false;
    s->win_ok = true;
    s->win_clip = false;
    if (use && carrier) {
        s->carrier_wait = s->carrier_every;
        return true;
    }
    return false;
}

bool fd_spec_block(struct fd_spec *s, fart_sample_t index,
                   const fart_cf32_t *x, uint32_t n, bool blanked,
                   bool eligible, float *psd)
{
    bool got = false;
    uint32_t i = 0;

    if (!s->fft)
        return false;
    s->end = index + n;
    s->carrier_wait = s->carrier_wait > n ? s->carrier_wait - n : 0;
    while (i < n) {
        fart_sample_t at = index + i;
        uint32_t k;

        if (at < s->settle_until) {
            i += (uint32_t)(s->settle_until - at < n - i ?
                            s->settle_until - at : n - i);
            continue;
        }
        if (s->fill == 0) {
            /* a window starts on the grid of the stride only */
            uint32_t r = (uint32_t)(at % s->stride);

            if (r) {
                k = s->stride - r < n - i ? s->stride - r : n - i;
                i += k;
                continue;
            }
            s->win_index = at;
        }
        if (blanked)
            s->win_bad = true;
        if (!eligible)
            s->win_ok = false;
        k = FD_SPEC_N - s->fill < n - i ? FD_SPEC_N - s->fill : n - i;
        if (x) {
            for (uint32_t j = 0; j < k; j++) {
                fart_cf32_t v = x[i + j];

                if (fabsf(crealf(v)) >= FD_SPEC_CLIP ||
                    fabsf(cimagf(v)) >= FD_SPEC_CLIP)
                    s->win_clip = true;
                s->buf[s->fill + j] = v;
            }
        }
        s->fill += k;
        i += k;
        if (s->fill == FD_SPEC_N && window_done(s, psd, !x))
            got = true;
    }
    if (s->armed) {
        s->row_pos += n;
        if (s->row_pos >= s->row_len) {
            uint32_t over = s->row_pos - s->row_len;

            row_close(s);
            s->row_pos = over;  /* rows of exactly FD_SPEC_ROW_MS on average */
        }
    }
    return got;
}

void fd_spec_carrier_miss(struct fd_spec *s)
{
    s->carrier_wait = 0;
}

unsigned fd_spec_rows(const struct fd_spec *s, uint32_t since,
                      const struct fd_spec_row **out)
{
    unsigned n = 0;

    for (unsigned k = 0; k < s->count; k++) {
        unsigned idx = (s->head + FD_SPEC_ROWS - s->count + k) % FD_SPEC_ROWS;

        if (s->rows[idx].seq > since)
            out[n++] = &s->rows[idx];
    }
    return n;
}
