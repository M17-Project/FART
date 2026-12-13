/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The interpolator, the decimator and the energy detector of the front
 * end library (fart/fe.h) on the heap: see fart/dsp.h. */
#include <stdlib.h>

#include "fart/dsp.h"

fart_fir_interp_t *fart_fir_interp_create(unsigned M, unsigned m, float as)
{
    size_t n = fart_fir_interp_mem_size(M, m);
    void *mem = n ? malloc(n) : NULL;
    fart_fir_interp_t *q = mem ? fart_fir_interp_init(mem, n, M, m, as) : NULL;
    if (!q)
        free(mem);
    return q;
}

/* The interpolator is at the start of its block. */
void fart_fir_interp_destroy(fart_fir_interp_t *q)
{
    free(q);
}

fart_fir_decim_t *fart_fir_decim_create(unsigned M, unsigned m, float as)
{
    size_t n = fart_fir_decim_mem_size(M, m);
    void *mem = n ? malloc(n) : NULL;
    fart_fir_decim_t *q = mem ? fart_fir_decim_init(mem, n, M, m, as) : NULL;
    if (!q)
        free(mem);
    return q;
}

/* The decimator is at the start of its block. */
void fart_fir_decim_destroy(fart_fir_decim_t *q)
{
    free(q);
}

fart_fe_energy_t *fart_fe_energy_create(uint32_t window_samples)
{
    size_t n = fart_fe_energy_mem_size(window_samples);
    void *mem = n ? malloc(n) : NULL;
    fart_fe_energy_t *e = mem ? fart_fe_energy_init(mem, n, window_samples)
                              : NULL;
    if (!e)
        free(mem);
    return e;
}

/* The detector is at the start of its block. */
void fart_fe_energy_destroy(fart_fe_energy_t *e)
{
    free(e);
}
