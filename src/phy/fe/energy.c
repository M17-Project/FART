/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Energy detector for CCA: moving average of |x|^2 over a fixed window.
 * See fart/fe.h. The running sum is a compensated float sum (fsum.h),
 * computed again from the window once per window length, so float
 * rounding does not accumulate.
 */
#include <math.h>

#include "fart/fe.h"
#include "fe_mem.h"
#include "fsum.h"

#define FLOOR_DBFS (-150.0f)

struct fart_fe_energy {
    float *pw;          /* |x|^2 of the last `win` samples, ring buffer */
    uint32_t win;
    uint32_t pos;       /* next write position */
    uint32_t fill;      /* valid entries, <= win */
    uint32_t since;     /* samples since the last full re-sum */
    struct fart_fsum sum;
};

static fart_fe_energy_t *energy_layout(struct fe_mem *m, uint32_t win)
{
    fart_fe_energy_t *e = fe_mem_take(m, sizeof(*e));
    float *pw = fe_mem_take(m, (size_t)win * sizeof(float));
    if (!e)
        return NULL;
    e->pw = pw;
    e->win = win;
    return e;
}

size_t fart_fe_energy_mem_size(uint32_t window_samples)
{
    struct fe_mem mm;
    if (window_samples == 0)
        return 0;
    fe_mem_start(&mm, NULL, 0);
    energy_layout(&mm, window_samples);
    return fe_mem_size(&mm);
}

fart_fe_energy_t *fart_fe_energy_init(void *mem, size_t size,
                                      uint32_t window_samples)
{
    struct fe_mem mm;
    if (window_samples == 0 || !mem ||
        size < fart_fe_energy_mem_size(window_samples))
        return NULL;
    fe_mem_start(&mm, mem, size);
    fart_fe_energy_t *e = energy_layout(&mm, window_samples);
    if (!e || !e->pw)
        return NULL;
    return e;
}

void fart_fe_energy_reset(fart_fe_energy_t *e)
{
    for (uint32_t i = 0; i < e->win; i++)
        e->pw[i] = 0.0f;
    e->pos = 0;
    e->fill = 0;
    e->since = 0;
    e->sum = (struct fart_fsum){ 0.0f, 0.0f };
}

float fart_fe_energy_process(fart_fe_energy_t *e, const fart_cf32_t *iq,
                             size_t n)
{
    for (size_t i = 0; i < n; i++) {
        float p = crealf(iq[i]) * crealf(iq[i]) +
                  cimagf(iq[i]) * cimagf(iq[i]);
        fart_fsum_add(&e->sum, p);
        fart_fsum_add(&e->sum, -e->pw[e->pos]);
        e->pw[e->pos] = p;
        if (++e->pos == e->win)
            e->pos = 0;
        if (e->fill < e->win)
            e->fill++;
        if (++e->since == e->win) {
            e->sum = fart_fsum_of(e->pw, e->win);
            e->since = 0;
        }
    }
    float sum = fart_fsum_get(&e->sum);
    if (e->fill == 0 || sum <= 0.0f)
        return FLOOR_DBFS;
    float db = 10.0f * log10f(sum / (float)e->fill);
    return db < FLOOR_DBFS ? FLOOR_DBFS : db;
}
