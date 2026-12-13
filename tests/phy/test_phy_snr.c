/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * SNR estimate of the burst receiver (profile 1) in white and in
 * coloured noise. A receiver's decimation filter makes the noise density
 * higher at the centre of the band than at its edges. Here the noise
 * goes through the FIR [a, 1, a], a = 0.1288: the density at the centre
 * is 1.85 dB above the mean, as measured on the LinHT.
 *
 * The reference is the Es/N0 that the demodulator sees: the white noise
 * Es/N0 with the same bit error rate (of the soft bits, before the
 * decoder), interpolated between the white noise runs. The receiver must
 * report this value, not Es over the mean noise density.
 */
#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fart/phy.h"

static int failures;

#define CHECK(cond, ...)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            failures++;                                                    \
            fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
            fprintf(stderr, __VA_ARGS__);                                  \
            fprintf(stderr, "\n");                                         \
        }                                                                  \
    } while (0)

static uint64_t rng_next(uint64_t *s)
{
    uint64_t z = (*s += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

static double rng_unit(uint64_t *s)
{
    return ((double)(rng_next(s) >> 11) + 0.5) * (1.0 / 9007199254740992.0);
}

static fart_cf32_t rng_cgauss(uint64_t *s, double var)
{
    double r = sqrt(-log(rng_unit(s)) * var), a = 2.0 * M_PI * rng_unit(s);
    return (fart_cf32_t)(r * cos(a) + I * r * sin(a));
}

struct rx {
    fart_phy_t *phy;
    const uint8_t *sent;
    size_t len;
    double snr_sum, ber_sum;
    unsigned n;
};

static void rx_cb(void *user, const uint8_t *frame, size_t len,
                  const struct fart_phy_rx_meta *m)
{
    struct rx *r = user;
    double b = fart_phy_true_ber(r->phy, r->sent, r->len);

    (void)frame;
    (void)len;
    if (isnan(b) || isnan(m->snr_db))
        return;
    r->snr_sum += m->snr_db;
    r->ber_sum += b;
    r->n++;
}

/* nb bursts of 200 bytes at Es/N0 es (over the mean noise density);
 * colour tap a. Returns the mean reported SNR and the mean BER. */
static void run(double es, double a, unsigned nb, uint64_t seed,
                double *snr, double *ber)
{
    const unsigned prof = 1;
    struct rx r;
    struct fart_phy_config c = { .profile = prof, .rx_cb = rx_cb,
                                 .rx_user = &r };
    fart_phy_t *tx = fart_phy_create(&c);
    uint8_t fr[200];
    const size_t len = sizeof(fr);
    double var = fart_phy_profile_symbol_energy(prof) / pow(10.0, es / 10.0);
    double gn = 1.0 / sqrt(1.0 + 2.0 * a * a);
    size_t air, tot;
    fart_cf32_t *buf, w0 = 0, w1 = 0;
    fart_sample_t t = 0;
    uint64_t s = seed;

    memset(&r, 0, sizeof(r));
    r.phy = fart_phy_create(&c);
    if (!tx || !r.phy) {
        CHECK(0, "create");
        return;
    }
    air = tx->ops->airtime(tx, len);
    tot = air + 1200;
    buf = calloc(tot, sizeof(*buf));
    for (unsigned k = 0; k < nb && buf; k++) {
        for (size_t i = 0; i < len; i++)
            fr[i] = (uint8_t)rng_next(&s);
        memset(buf, 0, tot * sizeof(*buf));
        tx->ops->modulate(tx, fr, len, buf + 600, air);
        for (size_t i = 0; i < tot; i++) {
            fart_cf32_t w = rng_cgauss(&s, var);
            buf[i] += (fart_cf32_t)gn * ((fart_cf32_t)a * w + w0 +
                                         (fart_cf32_t)a * w1);
            w1 = w0;
            w0 = w;
        }
        r.sent = fr;
        r.len = len;
        r.phy->ops->receive(r.phy, buf, tot, t);
        t += tot;
    }
    *snr = r.n ? r.snr_sum / r.n : NAN;
    *ber = r.n ? r.ber_sum / r.n : NAN;
    CHECK(r.n >= nb * 9 / 10, "decoded %u of %u", r.n, nb);
    free(buf);
    tx->ops->destroy(tx);
    r.phy->ops->destroy(r.phy);
}

int main(void)
{
    const double a = 0.1288, es_w[] = { 3.0, 4.0, 5.0, 6.0 };
    double snr_w[4], ber_w[4], snr_c, ber_c, eff = NAN;
    const unsigned nb = 120;

    for (unsigned i = 0; i < 4; i++) {
        run(es_w[i], 0.0, nb, 1 + i, &snr_w[i], &ber_w[i]);
        printf("white    Es/N0 %.1f dB: reported %.2f dB, BER %.5f\n",
               es_w[i], snr_w[i], ber_w[i]);
        CHECK(fabs(snr_w[i] - es_w[i]) < 0.15, "%.2f", snr_w[i]);
    }
    run(6.0, a, nb, 10, &snr_c, &ber_c);
    /* the white Es/N0 with this BER, log-linear interpolation */
    for (unsigned i = 0; i + 1 < 4; i++) {
        if (ber_c <= ber_w[i] && ber_c >= ber_w[i + 1]) {
            double u = log(ber_w[i] / ber_c) / log(ber_w[i] / ber_w[i + 1]);
            eff = es_w[i] + u * (es_w[i + 1] - es_w[i]);
        }
    }
    printf("coloured Es/N0 6.0 dB over the mean density (+1.85 dB at the "
           "centre): reported %.2f dB, BER %.5f, same BER in white noise at "
           "%.2f dB\n", snr_c, ber_c, eff);
    CHECK(!isnan(eff), "BER %.5f out of the white range", ber_c);
    CHECK(fabs(snr_c - eff) < 0.4, "reported %.2f, effective %.2f", snr_c,
          eff);
    if (failures)
        fprintf(stderr, "%d check(s) failed\n", failures);
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
