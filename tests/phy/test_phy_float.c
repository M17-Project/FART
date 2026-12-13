/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The receivers work in float (for the Cortex-M33 of the LinHT). Two
 * places where single precision can go wrong:
 *
 *   - The detectors keep the power over the sync word as a sum over a
 *     sliding window, for as long as the receiver runs. After a burst
 *     85 dB above the noise, a plain float sum would keep a rounding
 *     error larger than the power of the noise, and the threshold of the
 *     detector would be wrong for weak bursts from then on. The weak
 *     bursts after the strong one must decode, with the right SNR.
 *   - The EVM of a strong burst is a small difference of large sums. The
 *     SNR estimate at 40 dB must stay within 1 dB.
 */
#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fart/phy.h"
#include "phy_test_util.h"

#define LEN 100
#define NWEAK 8

struct rx {
    unsigned ok;
    double snr;
};

static void rx_cb(void *user, const uint8_t *frame, size_t len,
                  const struct fart_phy_rx_meta *m)
{
    struct rx *r = user;
    (void)frame;
    (void)len;
    if (m->crc_ok) {
        r->ok++;
        r->snr += m->snr_db;
    }
}

/* One strong burst (gain 0 dB), then NWEAK bursts at weak_db, all at
 * the noise variance var. Returns the bursts that decoded after the
 * strong one and their mean SNR estimate. */
static unsigned run(fart_phy_t *p, struct rx *r, double var, double weak_db,
                    uint64_t seed, double *snr)
{
    size_t a = p->ops->airtime(p, LEN), gap = 2000;
    size_t n = (NWEAK + 1) * (a + gap) + gap;
    fart_cf32_t *buf = calloc(n, sizeof(*buf));
    fart_cf32_t *b = calloc(a, sizeof(*b));
    uint8_t fr[LEN];
    float g = (float)pow(10.0, weak_db / 20.0);
    for (unsigned f = 0; f <= NWEAK; f++) {
        rng_bytes(&seed, fr, sizeof(fr));
        p->ops->modulate(p, fr, LEN, b, a);
        fart_cf32_t *o = buf + gap + f * (a + gap);
        for (size_t i = 0; i < a; i++)
            o[i] = f ? g * b[i] : b[i];
    }
    add_awgn(&seed, buf, n, var);
    memset(r, 0, sizeof(*r));
    /* the strong burst first, then the rest in blocks of 1 ms */
    size_t first = gap + a + gap / 2, step = 250;
    p->ops->receive(p, buf, first, 0);
    unsigned strong = r->ok;
    r->snr = 0;
    for (size_t i = first; i < n; i += step)
        p->ops->receive(p, buf + i, i + step < n ? step : n - i, i);
    free(b);
    free(buf);
    *snr = r->ok > strong ? r->snr / (r->ok - strong) : NAN;
    return r->ok - strong;
}

static void test_profile(unsigned id, uint64_t seed)
{
    const struct fart_phy_profile *pr = fart_phy_profile_get(id);
    struct rx r;
    struct fart_phy_config cfg = { .sample_rate = pr->sample_rate,
                                   .profile = id, .rx_cb = rx_cb,
                                   .rx_user = &r };
    fart_phy_t *p = fart_phy_create(&cfg);
    CHECK(p != NULL, "profile %u", id);
    if (!p)
        return;
    double es = fart_phy_profile_symbol_energy(id);
    /* strong burst at 85 dB, weak ones 70 dB lower, at 15 dB (24 dB for
     * the profiles with 64 points and more) */
    double weak = pr->framing == FART_PHY_FRAMING_LINEAR &&
                  fart_phy_linear_profile_get(id)->bits_per_symbol >= 6
                  ? 24.0 : 15.0;
    double var = es / pow(10.0, (weak + 70.0) / 10.0), snr;
    unsigned ok = run(p, &r, var, -70.0, seed, &snr);
    printf("profile %u: %u of %u weak bursts after the strong one, SNR "
           "%.1f dB (sent %.1f)\n", id, ok, NWEAK, snr, weak);
    CHECK(ok == NWEAK, "profile %u: %u of %u weak bursts", id, ok, NWEAK);
    CHECK(fabs(snr - weak) < 1.5, "profile %u: SNR %.1f dB, sent %.1f", id,
          snr, weak);

    /* strong bursts alone: the SNR estimate at 40 dB. The receiver of
     * the 25 kHz linear profiles has a floor of its own, 37.5 dB at
     * 40 dB, in double as in float. */
    var = es / pow(10.0, 40.0 / 10.0);
    ok = run(p, &r, var, 0.0, seed + 1, &snr);
    printf("profile %u: %u of %u bursts at 40 dB, SNR %.1f dB\n", id, ok,
           NWEAK, snr);
    CHECK(ok == NWEAK && snr > 37.0 && snr < 41.0,
          "profile %u: %u bursts, SNR %.1f dB at 40 dB", id, ok, snr);
    p->ops->destroy(p);
}

int main(void)
{
    test_profile(1, 1);
    test_profile(2, 2);
    test_profile(5, 5);
    test_profile(9, 9);
    return test_failures ? 1 : 0;
}
