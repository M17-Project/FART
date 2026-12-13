/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Online TX DC calibration. See otxcal.h and README.md. */
#include <math.h>
#include <string.h>

#include "otxcal.h"

#ifdef OTX_DOUBLE
#define SQRT(x) sqrt(x)
#else
#define SQRT(x) sqrtf(x)
#endif
#define K(x) ((otx_real)(x))
#define P OTX_NREG
#define T OTX_TAPS

static otx_c32 cmul(otx_c32 a, otx_c32 b)
{
    otx_c32 r = { a.re * b.re - a.im * b.im, a.re * b.im + a.im * b.re };
    return r;
}

/* conj(a) b */
static otx_c32 cmulc(otx_c32 a, otx_c32 b)
{
    otx_c32 r = { a.re * b.re + a.im * b.im, a.re * b.im - a.im * b.re };
    return r;
}

static otx_c32 csub(otx_c32 a, otx_c32 b)
{
    otx_c32 r = { a.re - b.re, a.im - b.im };
    return r;
}

static otx_c32 cconj(otx_c32 a)
{
    otx_c32 r = { a.re, -a.im };
    return r;
}

static otx_real cabs2(otx_c32 a)
{
    return a.re * a.re + a.im * a.im;
}

static otx_c32 cdiv(otx_c32 a, otx_c32 b)
{
    otx_real d = cabs2(b);
    otx_c32 r = cmulc(b, a);

    r.re /= d;
    r.im /= d;
    return r;
}

/* One Newton step towards |p| = 1. */
static otx_c32 renorm(otx_c32 p)
{
    otx_real f = (K(3.0) - cabs2(p)) * K(0.5);

    p.re *= f;
    p.im *= f;
    return p;
}

/* Index of (i, j), i <= j, in the upper triangle stored row by row. */
static unsigned tri(unsigned i, unsigned j)
{
    return i * P - i * (i - 1u) / 2u + (j - i);
}

/* ------------------------------------------------------------ delay */

void otx_delay_begin(struct otx_delay *s, const struct otx_config *c)
{
    memset(s, 0, sizeof(*s));
    s->lag = -1;
    s->next = c->lag_min;
}

int otx_delay_step(const struct otx_config *c, struct otx_delay *s,
                   const otx_c32 *tx, size_t ntx,
                   const otx_c32 *rx, size_t nrx, unsigned lags)
{
    size_t m;

    if (ntx <= c->skip) {
        s->next = c->lag_max + 1;
        return 0;
    }
    m = ntx - c->skip;
    if (m > c->corr_len)
        m = c->corr_len;
    if (s->n == 0) {
        /* Both means out, as the pair and the leak are constants of the
         * same size as the signal or larger (a bootstrap from a zero pair
         * at 50 mW: 11 dB above it). */
        for (size_t i = 0; i < m; i++) {
            s->mean.re += tx[c->skip + i].re;
            s->mean.im += tx[c->skip + i].im;
        }
        s->mean.re /= (otx_real)m;
        s->mean.im /= (otx_real)m;
        for (size_t i = 0; i < m; i++)
            s->e_tx += cabs2(csub(tx[c->skip + i], s->mean));
        s->n = (uint32_t)m;
    }
    for (unsigned k = 0; k < lags && s->next <= c->lag_max; k++, s->next++) {
        long start = (long)s->next + (long)c->skip;
        otx_c32 acc = { 0, 0 }, sz = { 0, 0 }, ph = { 1, 0 };
        otx_real er = 0, score;

        if (start < 0)
            continue;
        if ((size_t)start + m > nrx) {
            s->next = c->lag_max + 1;     /* the RX samples end here */
            break;
        }
        for (size_t i = 0; i < m; i++) {
            otx_c32 z = cmul(rx[(size_t)start + i], ph), t;

            er += cabs2(z);
            sz.re += z.re;
            sz.im += z.im;
            t = cmulc(csub(tx[c->skip + i], s->mean), z);
            acc.re += t.re;
            acc.im += t.im;
            ph = cmul(ph, c->rot);
        }
        er -= cabs2(sz) / (otx_real)m;
        if (!(er > 0) || !(s->e_tx > 0))
            continue;
        score = SQRT(cabs2(acc) / (s->e_tx * er));
        if (score > s->peak) {
            s->peak = score;
            s->lag = s->next;
        }
    }
    return s->next <= c->lag_max ? 1 : 0;
}

uint16_t otx_delay_check(const struct otx_config *c,
                         const struct otx_delay *s)
{
    if (s->lag <= c->lag_min || s->lag >= c->lag_max || !(s->peak > 0))
        return OTX_F_DELAY;
    return OTX_OK;
}

/* --------------------------------------------------------- estimate */

void otx_begin(struct otx_est *e, const struct otx_config *c, otx_c32 pair,
               uint32_t rx_index)
{
    otx_c32 b = c->rot, ph = { 1, 0 };

    memset(e, 0, sizeof(*e));
    e->pair = pair;
    /* rot^rx_index by squaring */
    for (uint32_t k = rx_index; k; k >>= 1) {
        if (k & 1u)
            ph = renorm(cmul(ph, b));
        b = renorm(cmul(b, b));
    }
    e->phase = ph;
}

static void fold(struct otx_est *e)
{
    for (unsigned i = 0; i < OTX_NTRI; i++) {
        e->R[i].re += e->Rb[i].re;
        e->R[i].im += e->Rb[i].im;
    }
    for (unsigned i = 0; i < P; i++) {
        e->r[i].re += e->rb[i].re;
        e->r[i].im += e->rb[i].im;
    }
    e->zz += e->zzb;
    e->n += e->nb;
    memset(e->Rb, 0, sizeof(e->Rb));
    memset(e->rb, 0, sizeof(e->rb));
    e->zzb = 0;
    e->nb = 0;
}

/* One row of the normal equations: regressors phi, RX sample z. */
static void row(struct otx_est *e, const otx_c32 *phi, otx_c32 z)
{
    unsigned k = 0;

    for (unsigned i = 0; i < P; i++) {
        otx_c32 t;

        for (unsigned j = i; j < P; j++, k++) {
            t = cmulc(phi[i], phi[j]);
            e->Rb[k].re += t.re;
            e->Rb[k].im += t.im;
        }
        t = cmulc(phi[i], z);
        e->rb[i].re += t.re;
        e->rb[i].im += t.im;
    }
    e->zzb += cabs2(z);
    if (++e->nb == OTX_BLOCK)
        fold(e);
}

static otx_real absmax(otx_real m, otx_c32 v)
{
    if (v.re > m)
        m = v.re;
    if (-v.re > m)
        m = -v.re;
    if (v.im > m)
        m = v.im;
    if (-v.im > m)
        m = -v.im;
    return m;
}

void otx_push(struct otx_est *e, const struct otx_config *c,
              const otx_c32 *tx, const otx_c32 *rx, size_t n)
{
    const uint32_t lo = c->skip, hi = c->skip + c->n_max;

    for (size_t i = 0; i < n; i++) {
        uint32_t pos = e->pos++;
        otx_c32 ph = e->phase, z = cmul(rx[i], ph);
        otx_c32 s = csub(tx[i], e->pair);
        otx_c32 phi[P];

        e->phase = cmul(ph, c->rot);
        if ((pos & (OTX_BLOCK - 1u)) == OTX_BLOCK - 1u)
            e->phase = renorm(e->phase);
#if OTX_TAPS == 1
        if (pos < lo || pos >= hi)
            continue;
        e->peak = absmax(e->peak, rx[i]);
        phi[0] = s;
        phi[1] = cconj(s);
        phi[2].re = 1;
        phi[2].im = 0;
        phi[3] = ph;
        row(e, phi, z);
#else
        /* the row of sample pos - 1: s[n+1] = s, s[n] = s1, s[n-1] = s2 */
        if (pos >= 2 && pos - 1u >= lo && pos - 1u < hi) {
            phi[0] = s;
            phi[1] = e->s1;
            phi[2] = e->s2;
            phi[3] = cconj(s);
            phi[4] = cconj(e->s1);
            phi[5] = cconj(e->s2);
            phi[6].re = 1;
            phi[6].im = 0;
            phi[7] = e->ph1;
            row(e, phi, e->z1);
        }
        if (pos >= lo && pos < hi)
            e->peak = absmax(e->peak, rx[i]);
        e->s2 = e->s1;
        e->s1 = s;
        e->z1 = z;
        e->ph1 = ph;
#endif
    }
}

/* Solve A x = b, A Hermitian positive definite from the upper triangle
 * R. 0, or -1 when A is not positive definite. */
static int solve(const otx_c32 *R, const otx_c32 *b, otx_c32 *x)
{
    otx_c32 L[P][P], y[P];

    for (unsigned j = 0; j < P; j++) {
        otx_real d = R[tri(j, j)].re;

        for (unsigned k = 0; k < j; k++)
            d -= cabs2(L[j][k]);
        if (!(d > K(1e-6) * R[tri(j, j)].re) || !(d > 0))
            return -1;
        L[j][j].re = SQRT(d);
        L[j][j].im = 0;
        for (unsigned i = j + 1; i < P; i++) {
            /* A[i][j] = conj(R[j][i]) */
            otx_c32 a = cconj(R[tri(j, i)]);

            for (unsigned k = 0; k < j; k++) {
                otx_c32 t = cmul(L[i][k], cconj(L[j][k]));

                a.re -= t.re;
                a.im -= t.im;
            }
            L[i][j].re = a.re / L[j][j].re;
            L[i][j].im = a.im / L[j][j].re;
        }
    }
    for (unsigned i = 0; i < P; i++) {
        otx_c32 a = b[i];

        for (unsigned k = 0; k < i; k++) {
            otx_c32 t = cmul(L[i][k], y[k]);

            a.re -= t.re;
            a.im -= t.im;
        }
        y[i].re = a.re / L[i][i].re;
        y[i].im = a.im / L[i][i].re;
    }
    for (unsigned i = P; i-- > 0;) {
        otx_c32 a = y[i];

        for (unsigned k = i + 1; k < P; k++) {
            otx_c32 t = cmulc(L[k][i], x[k]);

            a.re -= t.re;
            a.im -= t.im;
        }
        x[i].re = a.re / L[i][i].re;
        x[i].im = a.im / L[i][i].re;
    }
    return 0;
}

int otx_end(struct otx_est *e, struct otx_result *out)
{
    otx_c32 th[P], G = { 0, 0 };
    otx_real res, sig = 0;

    fold(e);
    memset(out, 0, sizeof(*out));
    out->n_used = e->n;
    out->peak = e->peak;
    out->lag = -1;
    if (e->n < 2u * P || solve(e->R, e->r, th) != 0) {
        out->flags |= OTX_F_SOLVE;
        return 1;
    }
    for (unsigned k = 0; k < T; k++) {
        G.re += th[k].re;
        G.im += th[k].im;
    }
    if (!(cabs2(G) > 0)) {
        out->flags |= OTX_F_SOLVE;
        return 1;
    }
    out->gain = G;
    out->residual = cdiv(th[2 * T], G);
    /* sum |z - A th|^2 = zz - th^H b at the solution */
    res = e->zz;
    for (unsigned i = 0; i < P; i++)
        res -= cmulc(th[i], e->r[i]).re;
    if (res < 0)
        res = 0;
    /* power of the fitted signal: th_p^H A_pp th_p */
    for (unsigned i = 0; i < T; i++)
        for (unsigned j = 0; j < T; j++) {
            otx_c32 a = i <= j ? e->R[tri(i, j)] : cconj(e->R[tri(j, i)]);

            sig += cmulc(th[i], cmul(a, th[j])).re;
        }
    out->evm = sig > 0 ? res / sig : K(1e30);
    return 0;
}

/* -------------------------------------------------------------- job */

void otx_job_begin(struct otx_job *j, const struct otx_config *c,
                   otx_c32 pair, const otx_c32 *tx, size_t ntx,
                   const otx_c32 *rx, size_t nrx)
{
    memset(j, 0, sizeof(*j));
    j->cfg = *c;
    j->cfg.lag_min = 0;
    j->cfg.lag_max = c->lag_max - c->lag_min;
    j->lag_min = c->lag_min;
    j->tx = tx;
    j->rx = rx;
    j->ntx = (uint32_t)ntx;
    j->nrx = (uint32_t)nrx;
    j->pair = pair;
    otx_delay_begin(&j->dl, &j->cfg);
}

int otx_job_step(struct otx_job *j, unsigned lags, unsigned samples,
                 struct otx_result *res)
{
    uint32_t left, m, avail;
    uint16_t dflags;

    if (!j->est) {
        if (otx_delay_step(&j->cfg, &j->dl, j->tx, j->ntx, j->rx, j->nrx,
                           lags))
            return 1;
        if (j->dl.lag < 0)
            j->dl.lag = 0;              /* flagged by otx_delay_check() */
        otx_begin(&j->e, &j->cfg, j->pair, (uint32_t)j->dl.lag);
        /* only TX samples whose RX sample is there */
        avail = j->nrx > (uint32_t)j->dl.lag ? j->nrx - (uint32_t)j->dl.lag
                                             : 0;
        if (j->ntx > avail)
            j->ntx = avail;
        j->est = true;
        return 1;
    }
    left = j->ntx - j->pushed;
    m = left < samples ? left : samples;
    otx_push(&j->e, &j->cfg, j->tx + j->pushed,
             j->rx + j->dl.lag + j->pushed, m);
    j->pushed += m;
    if (m < left)
        return 1;
    dflags = otx_delay_check(&j->cfg, &j->dl);
    otx_end(&j->e, res);
    res->flags |= dflags;
    res->lag = j->dl.lag + j->lag_min;
    return 0;
}

uint32_t otx_sensor_mean(const otx_c32 *rx, size_t nrx, otx_c32 *mean,
                         otx_c32 *sd)
{
    size_t first = nrx, last = 0, from;
    otx_c32 s = { 0, 0 }, ss = { 0, 0 };
    otx_real n;

    mean->re = mean->im = sd->re = sd->im = 0;
    for (size_t i = 0; i < nrx; i++) {
        if (rx[i].im >= K(OTX_SENSOR_MIN) || rx[i].im <= -K(OTX_SENSOR_MIN)) {
            if (first == nrx)
                first = i;
            last = i;
        }
    }
    if (first == nrx)
        return 0;
    from = first + (last + 1 - first) / 2;
    /* two passes: the sensor sits near 0.7 of full scale with a spread
     * of 1e-4, which the mean of the squares in float would lose */
    for (size_t i = from; i <= last; i++) {
        s.re += rx[i].re;
        s.im += rx[i].im;
    }
    n = (otx_real)(last + 1 - from);
    mean->re = s.re / n;
    mean->im = s.im / n;
    for (size_t i = from; i <= last; i++) {
        const otx_real dr = rx[i].re - mean->re, di = rx[i].im - mean->im;

        ss.re += dr * dr;
        ss.im += di * di;
    }
    sd->re = SQRT(ss.re / n);
    sd->im = SQRT(ss.im / n);
    return (uint32_t)(last + 1 - from);
}

/* ---------------------------------------------------------- tracker */

void otx_track_config_default(struct otx_track_config *tc)
{
    tc->n_min = 256;
    tc->clip = K(0.98);
    tc->evm_max = K(0.01);         /* -20 dB */
    tc->gain_min = K(3.162e-4);    /* -70 dB */
    tc->gain_max = K(0.3162);      /* -10 dB */
    tc->k_min = K(1.0) / K(32.0);
    tc->step_max = K(0.05);
    tc->bound = K(0.05);
    /* The pair of the bootstrap misses what the PA adds, about 1 % of the
     * leak, and the first bursts after a bootstrap carried up to 0.04 of
     * full scale at the peer (two LinHT Rev C at 50 mW): CONVERGE may move
     * twice the bound of TRACK away from it. */
    tc->conv_bound = K(0.1);
    /* The raw leak of the SX1255 on a LinHT at 50 mW was 0.9 to 0.97 of
     * full scale in the bootstraps of two Rev C, so a pair needs nearly
     * the whole range. pair_max only stops a pair beyond full scale, and
     * the bounds above keep the pair near the one of its bootstrap. */
    tc->pair_max = K(1.0);
    tc->conv_n = 16;
    tc->rejects_max = 8;
    tc->boot_shots = 8;
}

/* NONE, with `seed` for the next bootstrap. */
static void none(struct otx_track *t, otx_c32 seed)
{
    uint16_t f = t->last_flags;

    memset(t, 0, sizeof(*t));
    t->pair = seed;
    t->last_flags = f;
}

void otx_track_boot(struct otx_track *t, otx_c32 seed)
{
    memset(t, 0, sizeof(*t));
    t->state = OTX_BOOT;
    t->pair = t->start = seed;
}

/* The gates of a result. */
static unsigned gates(const struct otx_track_config *tc,
                      const struct otx_result *res, bool pll_ok)
{
    unsigned flags = res->flags;
    otx_real g = SQRT(cabs2(res->gain));

    if (flags)
        return flags;                /* no usable numbers */
    if (res->n_used < tc->n_min)
        flags |= OTX_F_FEW;
    if (!(res->peak < tc->clip))
        flags |= OTX_F_CLIP;
    if (!(res->evm <= tc->evm_max))
        flags |= OTX_F_EVM;
    if (!(g >= tc->gain_min && g <= tc->gain_max))
        flags |= OTX_F_GAIN;
    if (!pll_ok)
        flags |= OTX_F_PLL;
    return flags;
}

int otx_track(struct otx_track *t, const struct otx_track_config *tc,
              const struct otx_result *res, bool pll_ok, otx_c32 *pair)
{
    unsigned flags = gates(tc, res, pll_ok);
    otx_c32 step, np = t->pair;
    otx_real lim;

    *pair = t->pair;
    if (t->state == OTX_NONE) {
        t->last_flags = (uint16_t)flags;
        return 2;
    }
    if (!flags) {
        if (t->state == OTX_BOOT && t->shots > 0) {
            /* shots 2..: sent with the pair of the first shot; the pair
             * moves by the mean of their residuals. The residual is small
             * here, so a bias of the loop gain (one tap of a fractional
             * delay, the phase of G) acts on it and not on the whole leak
             * as in the first shot. */
            otx_real m = (otx_real)t->shots;

            step.re = -(t->acc.re + res->residual.re) / m;
            step.im = -(t->acc.im + res->residual.im) / m;
        } else {
            otx_real k = t->state == OTX_BOOT ? K(1.0) :
                         K(1.0) / (otx_real)(t->used + 1u);

            if (k < tc->k_min)
                k = tc->k_min;
            step.re = -k * res->residual.re;
            step.im = -k * res->residual.im;
            if (t->state != OTX_BOOT &&
                cabs2(step) > tc->step_max * tc->step_max) {
                otx_real f = tc->step_max / SQRT(cabs2(step));

                step.re *= f;
                step.im *= f;
            }
        }
        np.re += step.re;
        np.im += step.im;
        if (!(cabs2(np) <= tc->pair_max * tc->pair_max))
            flags |= OTX_F_RANGE;
    }
    t->last_flags = (uint16_t)flags;
    if (flags) {
        if (t->rejects < 255)
            t->rejects++;
        if (t->state == OTX_BOOT) {
            /* a spoiled shot (another station, a gate): the bootstrap
             * starts again from its seed, and from the pair 0 after
             * rejects_max rejects in a row, because a stored seed that
             * no longer fits (another antenna, a clipping DAC) would
             * otherwise spoil every bootstrap */
            if (t->rejects >= tc->rejects_max) {
                t->start.re = t->start.im = 0;
                t->rejects = 0;
            }
            t->pair = t->start;
            t->acc.re = t->acc.im = 0;
            t->shots = 0;
            *pair = t->pair;
            return 1;
        }
        if (t->rejects >= tc->rejects_max) {
            none(t, t->pair);
            *pair = t->pair;
            return 2;
        }
        return 1;
    }
    t->rejects = 0;
    switch (t->state) {
    case OTX_BOOT:
        if (t->shots == 0 && tc->boot_shots > 1) {
            /* the first shot: the pair for the other shots */
            t->pair = np;
            t->shots = 1;
            *pair = t->pair;
            return 3;
        }
        if (t->shots > 0 && t->shots + 1 < tc->boot_shots) {
            t->acc.re += res->residual.re;
            t->acc.im += res->residual.im;
            t->shots++;
            *pair = t->pair;
            return 3;
        }
        t->shots = 0;
        t->pair = t->anchor = np;
        t->state = OTX_CONVERGE;
        t->used = 0;
        break;
    default:
        /* the anchor: the pair of the bootstrap in CONVERGE, the pair at
         * the start of TRACK in TRACK */
        lim = t->state == OTX_TRACK ? tc->bound : tc->conv_bound;
        if (cabs2(csub(np, t->anchor)) > lim * lim) {
            none(t, t->anchor);
            *pair = t->pair;
            return 2;
        }
        t->pair = np;
        if (t->used < 65535)
            t->used++;
        if (t->state == OTX_CONVERGE && t->used >= tc->conv_n) {
            t->state = OTX_TRACK;
            t->anchor = np;
        }
        break;
    }
    *pair = t->pair;
    return 0;
}
