/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The spectrum rows of the firmware (the SPECTRUM records of
 * fart/fe_proto.h), for the carrier test of the busy detector of fartd:
 * periodograms of FART_FE_SPECTRUM_N samples on the grid of the sample
 * index, with the window, the scale and the rules of fart-fe (tools/fe)
 * and of the spectrum of fartd (src/daemon/spectrum.c). A window with a
 * blanked sample gives no row, and a row goes out at most every
 * spectrum_ms. The FFT is the radix-2 decimation in time of fart/dsp.h.
 *
 * The state lies in the work area of run.c in the code TCM, because the
 * data TCM belongs to the front end.
 */
#include <complex.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "fart/fe_proto.h"
#include "fw.h"

#define N FART_FE_SPECTRUM_N
#define STRIDE_US 4096u  /* the grid of src/daemon/spectrum.h */

struct spec {
    float win[N];
    float tw_re[N / 2], tw_im[N / 2];
    float re[N], im[N];
    float psd[N];
    uint8_t rev[N];
    bool on;
    bool bad;
    uint32_t fill, stride, sample_rate, every_ms;
    uint64_t win_index, next_row;
};

static struct spec *sp;

size_t spec_mem_size(void)
{
    return sizeof(struct spec);
}

void spec_setup(void *mem, uint32_t sample_rate, bool on, uint32_t every_ms)
{
    sp = mem;
    if (!sp->sample_rate) {
        float sum = 0.0f;
        for (unsigned i = 0; i < N; i++) {
            sp->win[i] = 0.5f - 0.5f * cosf(2.0f * (float)M_PI * (float)i / (float)N);
            sum += sp->win[i];
        }
        for (unsigned i = 0; i < N; i++)
            sp->win[i] /= sum;
        for (unsigned k = 0; k < N / 2; k++) {
            float a = -2.0f * (float)M_PI * ((float)k / (float)N);
            sp->tw_re[k] = cosf(a);
            sp->tw_im[k] = sinf(a);
        }
        for (unsigned i = 0; i < N; i++) {
            unsigned r = 0;
            for (unsigned b = 0; b < 8u; b++)
                r |= ((i >> b) & 1u) << (7u - b);
            sp->rev[i] = (uint8_t)r;
        }
    }
    if (sample_rate != sp->sample_rate) {
        sp->fill = 0;
        sp->next_row = 0;
    }
    sp->sample_rate = sample_rate;
    sp->on = on;
    sp->every_ms = every_ms;
    sp->stride = (uint32_t)((uint64_t)sample_rate * STRIDE_US / 1000000u);
    if (sp->stride < N)
        sp->stride = N;
}

void spec_restart(void)
{
    if (sp) {
        sp->fill = 0;
        sp->next_row = 0;
    }
}

static void fft(float *re, float *im)
{
    for (unsigned i = 0; i < N; i++) {
        unsigned r = sp->rev[i];
        if (r > i) {
            float t = re[i];
            re[i] = re[r];
            re[r] = t;
            t = im[i];
            im[i] = im[r];
            im[r] = t;
        }
    }
    for (unsigned len = 2; len <= N; len <<= 1) {
        unsigned half = len / 2, step = N / len;
        for (unsigned s = 0; s < N; s += len)
            for (unsigned k = 0; k < half; k++) {
                const float wr = sp->tw_re[k * step], wi = sp->tw_im[k * step];
                const unsigned a = s + k, b = s + k + half;
                const float br = re[b] * wr - im[b] * wi;
                const float bi = re[b] * wi + im[b] * wr;
                re[b] = re[a] - br;
                im[b] = im[a] - bi;
                re[a] += br;
                im[a] += bi;
            }
    }
}

void spec_block(const fart_cf32_t *x, uint32_t n, uint64_t index, bool blanked)
{
    uint32_t i = 0;

    if (!sp || !sp->on)
        return;
    while (i < n) {
        uint64_t at = index + i;
        if (sp->fill == 0) {
            uint32_t r = (uint32_t)(at % sp->stride);
            if (r) {
                i += sp->stride - r < n - i ? sp->stride - r : n - i;
                continue;
            }
            sp->win_index = at;
            sp->bad = false;
        }
        if (blanked)
            sp->bad = true;
        uint32_t k = N - sp->fill < n - i ? N - sp->fill : n - i;
        for (uint32_t j = 0; j < k; j++) {
            sp->re[sp->fill + j] = crealf(x[i + j]);
            sp->im[sp->fill + j] = cimagf(x[i + j]);
        }
        sp->fill += k;
        i += k;
        if (sp->fill < N)
            continue;
        sp->fill = 0;
        if (sp->bad || sp->win_index < sp->next_row)
            continue;
        for (unsigned j = 0; j < N; j++) {
            sp->re[j] *= sp->win[j];
            sp->im[j] *= sp->win[j];
        }
        fft(sp->re, sp->im);
        for (unsigned j = 0; j < N; j++) {
            unsigned b = (j + N / 2) % N;
            sp->psd[j] = sp->re[b] * sp->re[b] + sp->im[b] * sp->im[b];
        }
        run_spectrum(sp->win_index, sp->psd);
        sp->next_row = sp->win_index + (uint64_t)sp->sample_rate * sp->every_ms / 1000u;
    }
}
