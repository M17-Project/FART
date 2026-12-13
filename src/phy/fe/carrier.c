/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Residual carrier of the transmitter in a burst. See carrier.h. */
#include <math.h>
#include <stdbool.h>

#include "carrier.h"

/* exp(j 2 pi f), f in cycles per sample */
static fart_cf32_t carrier_step(float f)
{
    float a = 2.0f * (float)M_PI * f;
    return cosf(a) + I * sinf(a);
}

bool fart_carrier_fit(const fart_cf32_t *r, const fart_cf32_t *ref, size_t n,
                      float f, fart_cf32_t *h, fart_cf32_t *d)
{
    fart_cf32_t z = 0, m = 0, b = 0;
    float es = 0;
    fart_cf32_t w = conjf(carrier_step(f)), rot = 1.0f;
    for (size_t i = 0; i < n; i++) {
        fart_cf32_t x = r[i] * rot;
        rot *= w;
        z += x * conjf(ref[i]);
        m += x;
        b += ref[i];
        es += crealf(ref[i] * conjf(ref[i]));
    }
    /* normal equations: z = h es + d conj(b), m = h b + d n */
    float fn = (float)n;
    float det = es * fn - crealf(b * conjf(b));
    if (!(det > 1e-9f * es * fn) || es <= 0)
        return false;
    *h = (z * fn - m * conjf(b)) / det;
    *d = (es * m - b * z) / det;
    return true;
}

void fart_carrier_sub(fart_cf32_t *r, size_t n, float f, long i0,
                      fart_cf32_t d)
{
    fart_cf32_t w = carrier_step(f);
    /* the phase at i0 from the fraction of f i0 cycles, so that a large
     * i0 loses no precision */
    float c0 = f * (float)i0;
    fart_cf32_t rot = d * carrier_step(c0 - floorf(c0));
    for (size_t i = 0; i < n; i++) {
        r[i] -= rot;
        rot *= w;
    }
}

float fart_carrier_evm(const fart_cf32_t *c, const fart_cf32_t *s, size_t n,
                       size_t block, unsigned k, float f, float *power,
                       fart_cf32_t *rho, float *evm_sym)
{
    float err = 0, ps = 0, pw = 0, wsum = 0, errs = 0;
    fart_cf32_t rsum = 0;
    fart_cf32_t w = conjf(carrier_step(f));
    for (size_t b0 = 0; b0 < n; b0 += block) {
        size_t e = b0 + block < n ? b0 + block : n;
        if (e - b0 < block / 2 && b0 > 0)
            break; /* short last block: skip */
        /* u = c rot; regressors 1 and v = conj(s) */
        fart_cf32_t su = 0, suv = 0, sv = 0;
        float svv = 0, er = 0, N = (float)(e - b0);
        fart_cf32_t rot = 1.0f;
        for (size_t i = b0; i < e; i++) {
            fart_cf32_t u = c[i] * rot, v = conjf(s[i]);
            rot *= w;
            su += u;
            suv += u * conjf(v);
            sv += v;
            svv += crealf(v * conjf(v));
            er += crealf(u * conjf(u));
        }
        /* su = g N + q sv, suv = g conj(sv) + q svv, q = g rho */
        float det = N * svv - crealf(sv * conjf(sv));
        fart_cf32_t g, q;
        if (det > 1e-9f * N * svv) {
            g = (su * svv - suv * sv) / det;
            q = (suv * N - su * conjf(sv)) / det;
        } else {
            g = su / N;
            q = 0;
        }
        float gp = crealf(g * conjf(g)) * N;
        ps += gp;
        pw += er;
        if (gp > 0) {
            rsum += q / g * gp;
            wsum += gp;
        }
        /* The error of the fit, summed sample by sample: er minus the
         * power of the fit would lose the digits of a small error at a
         * high SNR in single precision. In-band error, as est_evm in
         * cgmsk.c: sums of w samples of the error times s. The fit
         * removed the parts along s and along the carrier (a constant
         * after the product): r of the M sums. */
        size_t W = 2u * k, M = k ? (e - b0) / W : 0;
        fart_cf32_t acc = 0, sacc = 0;
        float es_sym = 0, r = 1.0f, eb = 0;
        rot = 1.0f;
        for (size_t i = b0; i < e; i++) {
            fart_cf32_t x = c[i] * rot - g - q * conjf(s[i]);
            rot *= w;
            eb += crealf(x) * crealf(x) + cimagf(x) * cimagf(x);
            if (i >= b0 + M * W)
                continue;
            acc += x * s[i];
            sacc += s[i];
            if ((i - b0 + 1) % W == 0) {
                es_sym += crealf(acc * conjf(acc)) / (float)W;
                r += crealf(sacc * conjf(sacc)) / ((float)W * N);
                acc = sacc = 0;
            }
        }
        err += eb;
        if (M > 2 && (float)M - r > 0.5f)
            errs += es_sym * N / ((float)M - r);
    }
    *power = pw / (float)n;
    *rho = wsum > 0 ? rsum / wsum : 0;
    if (ps <= 0) {
        *evm_sym = NAN;
        return NAN;
    }
    *evm_sym = errs > 0 ? errs / ps : NAN;
    return err / ps;
}
