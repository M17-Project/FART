/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * I/Q tap of the station: the samples that the PHY gets, block by block,
 * to a file. Started by [test] iq_tap (all samples, complex float32, no
 * limit) or at run time by the control command "iqtap PATH MAX_BYTES
 * [cf32|sc16]", which bounds the file, so that a test program can keep
 * a window of each test without filling the disk. Runs in the station
 * thread, like the control commands.
 */
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "log.h"
#include "station.h"

static int16_t to_s16(float v)
{
    float s = v * 32767.0f;

    if (!(s == s))
        return 0;
    if (s > 32767.0f)
        return 32767;
    if (s < -32768.0f)
        return -32768;
    return (int16_t)lrintf(s);
}

void fd_iqtap_stop(struct fd_station *st)
{
    if (!st->iq_tap)
        return;
    fclose(st->iq_tap);
    st->iq_tap = NULL;
    fd_log(FD_LOG_INFO, "iqtap: %s closed, %llu bytes", st->iq_tap_path,
           st->iq_tap_bytes);
}

int fd_iqtap_start(struct fd_station *st, const char *path,
                   unsigned long long max_bytes, bool sc16, char *err,
                   size_t errlen)
{
    FILE *f;

    if (!path[0] || strlen(path) >= sizeof(st->iq_tap_path)) {
        snprintf(err, errlen, "iqtap: path is empty or too long");
        return -1;
    }
    fd_iqtap_stop(st);
    f = fopen(path, "wb");
    if (!f) {
        snprintf(err, errlen, "iqtap %s: %s", path, strerror(errno));
        return -1;
    }
    setvbuf(f, NULL, _IOFBF, 1 << 18);
    st->iq_tap = f;
    st->iq_tap_max = max_bytes;
    st->iq_tap_bytes = 0;
    st->iq_tap_sc16 = sc16;
    snprintf(st->iq_tap_path, sizeof(st->iq_tap_path), "%s", path);
    if (max_bytes)
        fd_log(FD_LOG_INFO, "iqtap: %s, %s, %u samples per second, up to "
               "%llu bytes", path, sc16 ? "sc16" : "cf32",
               st->info.sample_rate, max_bytes);
    else
        fd_log(FD_LOG_INFO, "iqtap: %s, %s, %u samples per second, no "
               "byte limit", path, sc16 ? "sc16" : "cf32",
               st->info.sample_rate);
    return 0;
}

void fd_iqtap_write(struct fd_station *st, const fart_cf32_t *x, size_t n)
{
    size_t bps, room;

    if (!st->iq_tap)
        return;
    bps = st->iq_tap_sc16 ? 2 * sizeof(int16_t) : sizeof(fart_cf32_t);
    room = n;
    if (st->iq_tap_max) {
        unsigned long long left = st->iq_tap_max > st->iq_tap_bytes
                                  ? st->iq_tap_max - st->iq_tap_bytes : 0;
        if (left / bps < room)
            room = (size_t)(left / bps);
    }
    if (st->iq_tap_sc16) {
        int16_t buf[2 * 256];

        for (size_t i = 0; i < room;) {
            size_t k = room - i < 256 ? room - i : 256;

            for (size_t j = 0; j < k; j++) {
                buf[2 * j] = to_s16(crealf(x[i + j]));
                buf[2 * j + 1] = to_s16(cimagf(x[i + j]));
            }
            fwrite(buf, 2 * sizeof(int16_t), k, st->iq_tap);
            i += k;
        }
    } else if (room) {
        fwrite(x, sizeof(fart_cf32_t), room, st->iq_tap);
    }
    st->iq_tap_bytes += (unsigned long long)room * bps;
    if (st->iq_tap_max && st->iq_tap_bytes + bps > st->iq_tap_max)
        fd_iqtap_stop(st);
}
