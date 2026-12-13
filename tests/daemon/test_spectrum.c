/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Spectrum of fartd (spectrum.h): a tone in its bin at its level, the
 * noise level per bin, maximum not below mean, rows and sequence numbers,
 * blanked blocks, the code of a bin, the carrier feed, retune and epoch.
 */
#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "spectrum.h"

static int failures;
#define CHECK(c, ...)                                                       \
    do {                                                                    \
        if (!(c)) {                                                         \
            failures++;                                                     \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);            \
            fprintf(stderr, __VA_ARGS__);                                   \
            fprintf(stderr, "\n");                                          \
        }                                                                   \
    } while (0)

static unsigned long long rng = 88172645463325252ull;

static double uniform(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return ((rng >> 11) + 0.5) / 9007199254740992.0;
}

/* complex Gaussian noise of power p */
static fart_cf32_t gauss(double p)
{
    double r = sqrt(-log(uniform()) * p), a = 2.0 * M_PI * uniform();

    return (float)(r * cos(a)) + I * (float)(r * sin(a));
}

/* The index of the next block of n samples. */
static fart_sample_t at(fart_sample_t *idx, uint32_t n)
{
    fart_sample_t i = *idx;

    *idx += n;
    return i;
}

static float code_db(uint8_t v)
{
    return -127.5f + 0.5f * v;
}

/* A tone of -20 dBFS in bin 128 + 37 and noise of -70 dBFS. */
static void t_tone(uint32_t rate, uint32_t L)
{
    static struct fd_spec s;
    fart_cf32_t x[256];
    const struct fd_spec_row *rows[FD_SPEC_ROWS];
    double ph = 0.0, f = 37.0 / FD_SPEC_N;
    unsigned n;

    memset(&s, 0, sizeof(s));
    CHECK(fd_spec_init(&s, rate, 437e6) == 0, "init");
    fd_spec_arm(&s, true);
    for (uint32_t k = 0; k <= rate / L; k++) {    /* 1 s */
        for (uint32_t i = 0; i < L; i++) {
            x[i] = 0.1f * cexpf(2.0f * (float)M_PI * I * (float)ph) +
                   gauss(1e-7);
            ph += f;
            ph -= floor(ph);
        }
        fd_spec_block(&s, (fart_sample_t)k * L, x, L, false, true, NULL);
    }
    n = fd_spec_rows(&s, 0, rows);
    CHECK(n == 4, "%u rows in 1 s at %u S/s", n, rate);
    CHECK(s.seq == 4 && rows[0]->seq == 1 && rows[3]->seq == 4, "seq");
    CHECK(fd_spec_rows(&s, 2, rows) == 2 && rows[0]->seq == 3, "since 2");
    n = fd_spec_rows(&s, 0, rows);
    for (unsigned r = 0; r < n; r++) {
        /* 61 periodograms in 250 ms (one every 4.096 ms) */
        CHECK(rows[r]->n >= 60 && rows[r]->n <= 62, "row %u: %u "
              "periodograms", r, rows[r]->n);
        CHECK(fabsf(code_db(rows[r]->avg[128 + 37]) + 20.0f) <= 0.5f,
              "tone %.1f dBFS", code_db(rows[r]->avg[128 + 37]));
        CHECK(fabsf(code_db(rows[r]->max[128 + 37]) + 20.0f) <= 0.5f,
              "tone max %.1f dBFS", code_db(rows[r]->max[128 + 37]));
        CHECK(rows[r]->center_hz == 437e6 && !rows[r]->clip, "centre, clip");
        for (unsigned i = 0; i < FD_SPEC_N; i++)
            CHECK(rows[r]->max[i] >= rows[r]->avg[i], "max >= avg bin %u", i);
    }
    /* noise: -70 dBFS over the band, a Hann window of 256 points takes
     * 1.5 / 256 of it per bin: -92.3 dBFS */
    {
        double sum = 0.0;
        unsigned m = 0;

        for (unsigned i = 0; i < 100; i++, m++)
            sum += pow(10.0, code_db(rows[1]->avg[i]) / 10.0);
        CHECK(fabs(10.0 * log10(sum / m) + 92.3) < 1.0, "noise %.1f dBFS",
              10.0 * log10(sum / m));
    }
    fd_spec_free(&s);
}

static void t_code(void)
{
    CHECK(fd_spec_code(-200.0f) == 0, "low");
    CHECK(fd_spec_code(-127.5f) == 0, "-127.5");
    CHECK(fd_spec_code(-60.0f) == 135, "-60: %u", fd_spec_code(-60.0f));
    CHECK(fd_spec_code(0.0f) == 255 && fd_spec_code(3.0f) == 255, "high");
    CHECK(fd_spec_code(NAN) == 0, "nan");
}

/* Blanked blocks give no periodograms; a retune makes a new epoch and
 * drops the settling time; rows stop when not armed. */
static void t_blank_retune(void)
{
    static struct fd_spec s;
    fart_cf32_t x[64];
    const struct fd_spec_row *rows[FD_SPEC_ROWS];
    uint32_t e;
    fart_sample_t idx = 0;

    memset(&s, 0, sizeof(s));
    for (unsigned i = 0; i < 64; i++)
        x[i] = gauss(1e-6);
    CHECK(fd_spec_init(&s, 62500, 437e6) == 0, "init");
    fd_spec_arm(&s, true);
    for (unsigned k = 0; k < 245; k++)      /* one row, all blanked */
        fd_spec_block(&s, at(&idx, 64), x, 64, true, true, NULL);
    CHECK(fd_spec_rows(&s, 0, rows) == 1 && rows[0]->n == 0, "blanked row");
    e = s.epoch;
    fd_spec_retune(&s, 437.1e6);
    CHECK(s.epoch == e + 1 && s.center_hz == 437.1e6, "epoch");
    for (unsigned k = 0; k < 245; k++)
        fd_spec_block(&s, at(&idx, 64), x, 64, false, true, NULL);
    CHECK(fd_spec_rows(&s, 1, rows) == 1, "row after the retune");
    /* 30 ms of 250 dropped: about 54 periodograms instead of 61 */
    CHECK(rows[0]->n >= 52 && rows[0]->n <= 55 && rows[0]->epoch == e + 1 &&
          rows[0]->center_hz == 437.1e6, "settle: %u", rows[0]->n);
    fd_spec_arm(&s, false);
    for (unsigned k = 0; k < 1000; k++)
        fd_spec_block(&s, at(&idx, 64), x, 64, false, true, NULL);
    CHECK(s.seq == 2, "no rows when not armed");
    fd_spec_free(&s);
}

/* The carrier feed: about one periodogram per 64 ms of eligible blocks,
 * none from a window with a block that is not eligible. */
static void t_carrier_feed(void)
{
    static struct fd_spec s;
    fart_cf32_t x[256];
    float psd[FD_SPEC_N];
    unsigned got = 0;
    fart_sample_t idx = 0;

    memset(&s, 0, sizeof(s));
    for (unsigned i = 0; i < 256; i++)
        x[i] = gauss(1e-6);
    CHECK(fd_spec_init(&s, 250000, 437e6) == 0, "init");
    for (unsigned k = 0; k < 977; k++)      /* 1 s of 256-sample blocks */
        got += fd_spec_block(&s, at(&idx, 256), x, 256, false, true, psd);
    CHECK(got >= 15 && got <= 16, "%u carrier periodograms in 1 s", got);
    got = 0;
    for (unsigned k = 0; k < 977; k++)
        got += fd_spec_block(&s, at(&idx, 256), x, 256, false, false, psd);
    CHECK(got == 0, "%u from blocks that are not eligible", got);
    CHECK(s.ffts >= 15 && s.ffts <= 16, "%llu periodograms not armed",
          (unsigned long long)s.ffts);
    fd_spec_free(&s);
}

/* Without samples the same windows are due as with them, on the grid of
 * the stride, and a miss makes the next eligible window due at once. */
static void t_carrier_nox(void)
{
    static struct fd_spec a, b;
    fart_cf32_t x[500];
    float psd[FD_SPEC_N];
    fart_sample_t idx = 0;
    unsigned same = 0, differ = 0, miss = 0;

    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    for (unsigned i = 0; i < 500; i++)
        x[i] = gauss(1e-6);
    CHECK(fd_spec_init(&a, 250000, 437e6) == 0 &&
          fd_spec_init(&b, 250000, 437e6) == 0, "init");
    for (unsigned k = 0; k < 500; k++) {     /* 1 s of 500-sample blocks */
        bool blank = k % 50 == 7, elig = k % 31 != 3;
        fart_sample_t i = at(&idx, 500);
        bool ga = fd_spec_block(&a, i, x, 500, blank, elig, psd);
        bool gb = fd_spec_block(&b, i, NULL, 500, blank, elig, NULL);

        if (ga == gb)
            same++;
        else
            differ++;
        if (gb)
            CHECK(b.due_index % b.stride == 0 && b.due_index + FD_SPEC_N <=
                  idx, "due window %llu", (unsigned long long)b.due_index);
    }
    CHECK(differ == 0, "%u blocks differ, %u same", differ, same);
    CHECK(b.ffts == 0, "no FFT without samples");
    /* a miss: the next eligible window is due */
    for (unsigned k = 0; k < 40 && !miss; k++)
        miss = fd_spec_block(&b, at(&idx, 500), NULL, 500, false, true, NULL);
    fd_spec_carrier_miss(&b);
    miss = 0;
    /* the next window ends within 1024 + 256 samples, three blocks */
    for (unsigned k = 0; k < 3 && !miss; k++)
        miss = fd_spec_block(&b, at(&idx, 500), NULL, 500, false, true, NULL);
    CHECK(miss, "due again after a miss");
    fd_spec_free(&a);
    fd_spec_free(&b);
}

int main(void)
{
    t_code();
    t_tone(62500, 64);
    t_tone(250000, 256);
    t_blank_retune();
    t_carrier_feed();
    t_carrier_nox();
    if (failures)
        fprintf(stderr, "%d failure(s)\n", failures);
    else
        printf("spectrum: ok\n");
    return failures ? 1 : 0;
}
