/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The period of the ALSA backend and the start time of a burst in its TX
 * queue. Kept apart from alsa.c, without libasound, so that the test can
 * run them on any host (tests/radio/test_alsa_sched.c).
 *
 * The first sample of a burst must leave the TX queue tx_cushion after
 * the RX block that started it was ready. The I/O thread takes frames
 * from the queue at the radio rate, so the backend puts zeros in front
 * of the burst for the part of the cushion that has not passed yet.
 *
 * The queue need not be empty when a burst starts: the end of the
 * previous burst and the tail of the interpolation filter can still be
 * in it, when the station starts the next burst one block after the
 * last one (the bursts of an aggregate). These frames leave first, so
 * they are part of the cushion. Zeros for the whole cushion behind them
 * put the burst late by the frames that were left, and the bursts of an
 * aggregate then slip a little more with each one (0.3 to 0.4 ms each
 * on the LinHT with short frames).
 */
#ifndef FART_ALSA_SCHED_H
#define FART_ALSA_SCHED_H

#include <stdint.h>

/*
 * ALSA period and capture buffer of the backend. Both are fixed when
 * fartd is built and are no keys of fartd.ini, because the right values
 * depend on the PCM driver and the DMA engine of the board and on the
 * MAC timing of its platform, which an operator cannot judge. They are
 * times, so that the period lasts as long at every radio rate. The build
 * takes them from the CMake cache (FART_ALSA_PERIOD_US and
 * FART_ALSA_RX_BUFFER_US, src/radio/CMakeLists.txt), and a platform sets
 * its own values with its initial cache file (cmake -C), as the README
 * of the platforms says.
 */
#ifndef FART_ALSA_PERIOD_US
#error "FART_ALSA_PERIOD_US comes from the build (src/radio/CMakeLists.txt)"
#endif
#ifndef FART_ALSA_RX_BUFFER_US
#error "FART_ALSA_RX_BUFFER_US comes from the build (src/radio/CMakeLists.txt)"
#endif
#define LA_PERIOD_US    ((uint32_t)FART_ALSA_PERIOD_US)
#define LA_RX_BUFFER_US ((uint32_t)FART_ALSA_RX_BUFFER_US)
#define LA_MIN_PERIOD   32u     /* frames                                 */
#define LA_MAX_PERIOD   4096u

/* The period at radio rate `rate`, frames: LA_PERIOD_US rounded to the
 * nearest power of two, inside LA_MIN_PERIOD..LA_MAX_PERIOD. */
static inline uint32_t la_period_frames(uint32_t rate)
{
    uint64_t n = (uint64_t)LA_PERIOD_US * rate / 1000000u;
    uint32_t p = LA_MIN_PERIOD;

    while (p < LA_MAX_PERIOD && (uint64_t)p * 3u / 2u < n)
        p *= 2u;
    return p;
}

/* Periods of the capture buffer: LA_RX_BUFFER_US rounded up to whole
 * periods, at least 4. */
static inline uint32_t la_rx_periods(uint32_t rate, uint32_t period)
{
    uint64_t frames = (uint64_t)LA_RX_BUFFER_US * rate / 1000000u;
    uint32_t n = (uint32_t)((frames + period - 1) / period);

    return n < 4 ? 4 : n;
}

/* Frames kept in the playback buffer: tx_buffer_us rounded to whole
 * periods, two periods at least. */
static inline uint32_t la_fill_frames(uint32_t tx_buffer_us, uint32_t rate,
                                      uint32_t period)
{
    uint32_t n = (uint32_t)(((uint64_t)tx_buffer_us * rate / 1000000u +
                             period / 2) / period) * period;

    return n < 2 * period ? 2 * period : n;
}

/*
 * The delay of an own burst in the capture stream, for a station that
 * hears it (fart_radio_info.tx_delay_min_us): from the end of the RX
 * block at which the station hands the burst over to its first sample in
 * the capture stream. The first sample leaves the TX queue tx_cushion
 * after that block was ready and then passes the playback buffer, so the
 * delay is about cushion + fill. When a block is ready depends on where
 * the period boundaries fall, which moves the delay by up to one period
 * either way: on two LinHT (period 512 us, cushion 1000 us, buffer 1536
 * us at 250 kS/s) the first samples came 2072 to 3028 us after the hand
 * over, 0.91 periods before and 0.96 periods after cushion + fill. The
 * window is therefore 1.5 periods either way of cushion + fill.
 */
static inline void la_tx_delay_us(uint32_t cushion_us, uint32_t fill,
                                  uint32_t period, uint32_t rate,
                                  uint32_t *min_us, uint32_t *max_us)
{
    const uint64_t mid = cushion_us + (uint64_t)fill * 1000000u / rate;
    const uint64_t half = (uint64_t)period * 1500000u / rate;

    *min_us = (uint32_t)(mid > half ? mid - half : 0);
    *max_us = (uint32_t)(mid + half);
}

/*
 * cushion_us  tx_cushion of the backend
 * late_us     RX block ready -> now (the station made the burst)
 * queued      frames in the TX queue now, in front of the burst
 * rate        radio rate, frames per second
 * *delay_us   time by which the first sample leaves later than the
 *             cushion allows (the station was late, or the queue holds
 *             more than the cushion); 0 = in time
 * Returns the number of zeros to queue in front of the burst.
 */
static inline uint32_t la_burst_cushion(int64_t cushion_us, int64_t late_us,
                                        uint64_t queued, uint32_t rate,
                                        int64_t *delay_us)
{
    /* time to empty the queue minus the time from now to the planned
     * first sample, in microseconds times frames per second: < 0 = that
     * many zeros are needed, > 0 = the burst is late by that much */
    int64_t over = (late_us - cushion_us) * (int64_t)rate +
                   (int64_t)queued * 1000000;

    if (over <= 0) {
        *delay_us = 0;
        return (uint32_t)(-over / 1000000);
    }
    *delay_us = (over + rate - 1) / rate;
    return 0;
}

#endif /* FART_ALSA_SCHED_H */
