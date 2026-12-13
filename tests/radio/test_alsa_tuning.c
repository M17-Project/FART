/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The ALSA period and the capture buffer of the alsa backend
 * (src/radio/alsa_sched.h), which the build fixes, and the delay of an
 * own burst that follows from them. CMake builds this test
 * twice: with the generic defaults of src/radio/CMakeLists.txt, and with
 * the values of the LinHT (platform/linht/linht.cmake, TUNING_LINHT).
 * Runs without libasound and without hardware.
 */
#include <stdint.h>
#include <stdio.h>

#include "alsa_sched.h"

static int failures;

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
    failures++; } } while (0)

int main(void)
{
#ifdef TUNING_LINHT
    /* 0.512 ms at both rates of the LinHT, a capture buffer of 4 ms */
    CHECK(LA_PERIOD_US == 512 && LA_RX_BUFFER_US == 4000);
    CHECK(la_period_frames(250000) == 128);
    CHECK(la_period_frames(125000) == 64);
    CHECK(la_rx_periods(250000, 128) == 8);     /* 1000 frames */
    CHECK(la_rx_periods(125000, 64) == 8);      /* 500 frames */
    /* The delay of an own burst with the defaults (tx_cushion_us 1000,
     * tx_buffer_us 1500): the window holds the first samples measured on
     * two LinHT, 518 to 757 samples at 250 kS/s (2072 to 3028 us), with
     * room of a quarter of a millisecond on either side, as the fixed
     * window of 1792 to 3328 us that fartd had before. */
    {
        uint32_t lo, hi, fill = la_fill_frames(1500, 250000, 128);

        CHECK(fill == 384);
        la_tx_delay_us(1000, fill, 128, 250000, &lo, &hi);
        CHECK(lo == 1768 && hi == 3304);
        CHECK(lo + 250 <= 2072 && hi >= 3028 + 250);
        /* a buffer of 3000 us moves it by the 1536 us that it adds */
        fill = la_fill_frames(3000, 250000, 128);
        CHECK(fill == 768);
        la_tx_delay_us(1000, fill, 128, 250000, &lo, &hi);
        CHECK(lo == 1768 + 1536 && hi == 3304 + 1536);
        /* the same times at 125 kS/s, and a longer cushion */
        la_tx_delay_us(1000, la_fill_frames(1500, 125000, 64), 64, 125000,
                       &lo, &hi);
        CHECK(lo == 1768 && hi == 3304);
        la_tx_delay_us(2000, 384, 128, 250000, &lo, &hi);
        CHECK(lo == 2768 && hi == 4304);
    }
#else
    /* generic: 256 frames at 250 kS/s and 64 periods, as the backend
     * did before the build fixed these values */
    CHECK(LA_PERIOD_US == 1024 && LA_RX_BUFFER_US == 65536);
    CHECK(la_period_frames(250000) == 256);
    CHECK(la_period_frames(125000) == 128);
    CHECK(la_period_frames(500000) == 512);
    CHECK(la_rx_periods(250000, 256) == 64);
    CHECK(la_rx_periods(125000, 128) == 64);
#endif
    /* a power of two inside the limits at every rate, and at least 4
     * periods of capture buffer */
    CHECK(la_period_frames(1000) == LA_MIN_PERIOD);
    CHECK(la_period_frames(20000000) == LA_MAX_PERIOD);
    for (uint32_t r = 1000; r <= 20000000; r += 1000) {
        uint32_t p = la_period_frames(r);

        CHECK(p >= LA_MIN_PERIOD && p <= LA_MAX_PERIOD && !(p & (p - 1)));
        CHECK(la_rx_periods(r, p) >= 4);
    }
    printf("alsa backend: period %u us (%u frames at 250 kS/s), capture "
           "buffer %u us\n", (unsigned)LA_PERIOD_US,
           (unsigned)la_period_frames(250000), (unsigned)LA_RX_BUFFER_US);
    if (failures)
        fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
