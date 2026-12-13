/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The ALSA backend (src/radio/alsa.c) after lost samples, on a model of
 * libasound (fake_asound/): runs without a sound card.
 *
 *   1. An overrun of the capture stream and an underrun of the playback
 *      stream (EPIPE, ESTRPIPE): both streams start again, the station
 *      gets blocks as before, radio.xruns counts.
 *   2. The station thread does not take its blocks for longer than the
 *      RX ring holds (a loaded Raspberry Pi 3 at the 110 kHz profile
 *      class did that for half a second). The backend must drop the old
 *      blocks, count them in radio.overruns and go on: an error of the
 *      radio here would stop fartd.
 *   3. The same while a burst is open: the transmitter must not stay
 *      keyed without samples, the rest of the burst is dropped, and the
 *      next burst keys the transmitter again.
 *   4. The same while the station still makes a burst after its first
 *      part was queued: the rest must not key the transmitter again.
 *   5. After the dropped blocks, fart_radio_recv() never blocks, also
 *      when the I/O thread delivers nothing more: the event fd holds
 *      counts of blocks that are gone.
 */
#include <errno.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <alsa/asoundlib.h>

#include "fart/radio.h"

static int failures;

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
    failures++; } } while (0)

#define RATE     125000u
#define L        64u
#define RING     1024u      /* LA_RING_BLOCKS of alsa.c */

/* The RF path owner: the calls of set_tx(). */
struct fake_ctl {
    struct fart_radio_ctl base;
    atomic_int n_tx, n_rx;
    atomic_bool tx;
};

static int fake_set_tx(fart_radio_ctl_t *c, bool tx)
{
    struct fake_ctl *f = (struct fake_ctl *)c;

    atomic_fetch_add(tx ? &f->n_tx : &f->n_rx, 1);
    atomic_store(&f->tx, tx);
    return 0;
}

static void fake_close(fart_radio_ctl_t *c)
{
    (void)c;
}

static const struct fart_radio_ctl_ops fake_ops = {
    .set_tx = fake_set_tx,
    .close = fake_close,
};

static void sleep_ms(unsigned ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };

    nanosleep(&ts, NULL);
}

static fart_radio_t *open_radio(struct fake_ctl *ctl)
{
    struct fart_radio_alsa_config c;

    memset(&c, 0, sizeof(c));
    c.radio_rate = RATE;
    c.sample_rate = RATE;
    c.block_len = L;
    /* the watchdog of the keyer must not be what un-keys in case 3 */
    c.tx_max_ms = 20000;
    if (ctl) {
        memset(ctl, 0, sizeof(*ctl));
        ctl->base.ops = &fake_ops;
        c.ctl = &ctl->base;
    }
    return fart_radio_alsa_open(&c);
}

static struct fart_radio_alsa_stats stats(fart_radio_t *r)
{
    struct fart_radio_alsa_stats s;

    memset(&s, 0, sizeof(s));
    CHECK(fart_radio_alsa_get_stats(r, &s) == 0);
    return s;
}

/* The next block, as the station takes it: poll() on the handle, then
 * recv; EAGAIN (no block after all) polls again. 0, or -1 with errno. */
static int recv_block(fart_radio_t *r, struct fart_radio_block *blk)
{
    struct pollfd pfd = { .fd = fart_radio_fd(r), .events = POLLIN };

    for (;;) {
        if (poll(&pfd, 1, 3000) != 1) {
            errno = ETIMEDOUT;
            return -1;
        }
        if (fart_radio_recv(r, blk) == 0)
            return 0;
        if (errno != EAGAIN)
            return -1;
    }
}

/* The station loop for n blocks: one block in, one block out (iq NULL =
 * no transmission). Returns the blocks done; less than n = an error of
 * the radio, errno has it. */
static unsigned pump(fart_radio_t *r, unsigned n, const fart_cf32_t *iq)
{
    struct fart_radio_block blk;

    for (unsigned i = 0; i < n; i++)
        if (recv_block(r, &blk) != 0 ||
            fart_radio_send(r, iq != NULL, iq) != 0)
            return i;
    return n;
}

/* The station thread takes no block until the I/O thread has made n
 * more. */
static void stall(fart_radio_t *r, unsigned n)
{
    uint64_t b0 = stats(r).blocks;

    for (unsigned i = 0; i < 10000 && stats(r).blocks < b0 + n; i++)
        sleep_ms(1);
    CHECK(stats(r).blocks >= b0 + n);
}

/* ------------------------------------------- 1. overrun and underrun */

static void test_xrun(atomic_int *where, int err, const char *name)
{
    fart_radio_t *r = open_radio(NULL);
    uint64_t x0;
    int s0;
    unsigned i;

    CHECK(r != NULL);
    if (!r)
        return;
    CHECK(pump(r, 100, NULL) == 100);
    x0 = stats(r).xruns;
    s0 = atomic_load(&fake_starts);
    atomic_store(where, err);
    for (i = 0; i < 2000 && stats(r).xruns == x0; i++)
        if (pump(r, 1, NULL) != 1)
            break;
    if (stats(r).xruns != x0 + 1)
        fprintf(stderr, "%s: xruns %llu, errno %s\n", name,
                (unsigned long long)(stats(r).xruns - x0), strerror(errno));
    CHECK(stats(r).xruns == x0 + 1);
    CHECK(atomic_load(&fake_starts) == s0 + 1);
    /* the station goes on */
    CHECK(pump(r, 500, NULL) == 500);
    CHECK(stats(r).xruns == x0 + 1);
    fart_radio_close(r);
}

/* --------------------------------------------- 2. the station is slow */

static void test_station_stall(void)
{
    fart_radio_t *r = open_radio(NULL);
    struct fart_radio_alsa_stats s;
    unsigned done;

    CHECK(r != NULL);
    if (!r)
        return;
    CHECK(pump(r, 100, NULL) == 100);
    stall(r, RING + 200);
    done = pump(r, 3 * RING, NULL);
    if (done != 3 * RING)
        fprintf(stderr, "stall: the radio ended after %u blocks: %s\n", done,
                strerror(errno));
    CHECK(done == 3 * RING);
    s = stats(r);
    CHECK(s.overruns >= 200);
    CHECK(s.xruns == 0);
    fart_radio_close(r);
}

/* ------------------------------- 3. the station is slow inside a burst */

static void test_station_stall_in_burst(void)
{
    static fart_cf32_t iq[L];
    struct fake_ctl ctl;
    fart_radio_t *r = open_radio(&ctl);
    struct fart_radio_alsa_stats s;
    unsigned i, done;
    int n_tx;

    CHECK(r != NULL);
    if (!r)
        return;
    for (i = 0; i < L; i++)
        iq[i] = 0.5f;
    CHECK(pump(r, 100, NULL) == 100);
    CHECK(atomic_load(&ctl.n_tx) == 0);

    /* a burst that the station does not finish */
    for (i = 0; i < 400 && !atomic_load(&ctl.tx); i++)
        if (pump(r, 1, iq) != 1)
            break;
    CHECK(atomic_load(&ctl.tx));
    stall(r, RING + 200);
    /* the transmitter has no samples: it must be in receive state */
    for (i = 0; i < 500 && atomic_load(&ctl.tx); i++)
        sleep_ms(1);
    if (atomic_load(&ctl.tx))
        fprintf(stderr, "burst: the transmitter is keyed with an empty "
                "queue\n");
    CHECK(!atomic_load(&ctl.tx));

    /* the station wakes up: the rest of its burst is dropped, not sent */
    n_tx = atomic_load(&ctl.n_tx);
    done = pump(r, 50, iq);
    if (done != 50)
        fprintf(stderr, "burst: the radio ended after %u blocks: %s\n", done,
                strerror(errno));
    CHECK(done == 50);
    CHECK(pump(r, 3 * RING, NULL) == 3 * RING);
    CHECK(atomic_load(&ctl.n_tx) == n_tx);
    CHECK(!atomic_load(&ctl.tx));
    s = stats(r);
    CHECK(s.overruns >= 200);
    CHECK(s.tx_dropped >= 1);

    /* the next burst goes out as usual */
    CHECK(pump(r, 50, iq) == 50);
    CHECK(pump(r, 200, NULL) == 200);
    CHECK(atomic_load(&ctl.n_tx) == n_tx + 1);
    CHECK(!atomic_load(&ctl.tx));
    fart_radio_close(r);
    CHECK(!atomic_load(&ctl.tx));
}

/* ------------- 4. the station is slow while it makes a burst in parts */

static void test_station_stall_in_send_burst(void)
{
    static fart_cf32_t iq[64 * L];
    struct fake_ctl ctl;
    struct fart_radio_block blk;
    fart_radio_t *r = open_radio(&ctl);
    unsigned i;
    int n_tx;

    CHECK(r != NULL);
    if (!r)
        return;
    for (i = 0; i < 64 * L; i++)
        iq[i] = 0.5f;
    CHECK(pump(r, 100, NULL) == 100);

    /* the first part of a burst of 64 blocks: 16 blocks are queued at
     * once (the whole-burst path converts the rest in the same way) */
    CHECK(recv_block(r, &blk) == 0);
    CHECK(fart_radio_send_burst(r, blk.sample_index + L, iq, 16 * L, true,
                                false) >= 0);
    for (i = 0; i < 500 && !atomic_load(&ctl.tx); i++)
        sleep_ms(1);
    CHECK(atomic_load(&ctl.tx));
    /* the station makes the rest for longer than the RX ring holds */
    stall(r, RING + 200);
    for (i = 0; i < 500 && atomic_load(&ctl.tx); i++)
        sleep_ms(1);
    CHECK(!atomic_load(&ctl.tx));
    n_tx = atomic_load(&ctl.n_tx);

    /* the rest of the burst after the cut: nothing goes on air */
    CHECK(fart_radio_send_burst(r, 0, iq + 16 * L, 48 * L, false,
                                true) == 0);
    CHECK(fart_radio_send(r, true, iq) == 0);
    CHECK(pump(r, 63, iq) == 63);
    CHECK(pump(r, 3 * RING, NULL) == 3 * RING);
    if (atomic_load(&ctl.n_tx) != n_tx)
        fprintf(stderr, "send_burst: the rest of a cut burst keyed the "
                "transmitter\n");
    CHECK(atomic_load(&ctl.n_tx) == n_tx);
    CHECK(!atomic_load(&ctl.tx));

    /* the next burst goes out as usual */
    CHECK(pump(r, 50, iq) == 50);
    CHECK(pump(r, 200, NULL) == 200);
    CHECK(atomic_load(&ctl.n_tx) == n_tx + 1);
    CHECK(!atomic_load(&ctl.tx));
    fart_radio_close(r);
}

/* ------------------------- 5. recv does not block on dropped blocks */

static void test_recv_never_blocks(void)
{
    fart_radio_t *r = open_radio(NULL);
    struct fart_radio_block blk;
    struct pollfd pfd;
    unsigned i, got = 0;
    int rc = 0, err = 0;

    CHECK(r != NULL);
    if (!r)
        return;
    CHECK(pump(r, 100, NULL) == 100);
    stall(r, RING + 200);
    /* the I/O thread hangs in its next read */
    atomic_store(&fake_rx_hold, true);
    for (i = 0; i < 5000 && !atomic_load(&fake_rx_held); i++)
        sleep_ms(1);
    CHECK(atomic_load(&fake_rx_held));
    /* a recv that blocks ends the test here */
    alarm(20);
    for (i = 0; i < 2 * RING + 400; i++) {
        rc = fart_radio_recv(r, &blk);
        if (rc != 0) {
            err = errno;
            break;
        }
        got++;
        CHECK(fart_radio_send(r, false, NULL) == 0);
    }
    alarm(0);
    CHECK(rc == -1 && err == EAGAIN);
    CHECK(got >= 200 && got < RING);
    /* no count is left: the station does not spin on the handle */
    pfd.fd = fart_radio_fd(r);
    pfd.events = POLLIN;
    CHECK(poll(&pfd, 1, 0) == 0);

    atomic_store(&fake_rx_hold, false);
    CHECK(pump(r, 500, NULL) == 500);
    fart_radio_close(r);
}

int main(void)
{
    test_xrun(&fake_rx_err, -EPIPE, "capture EPIPE");
    test_xrun(&fake_rx_err, -ESTRPIPE, "capture ESTRPIPE");
    test_xrun(&fake_tx_err, -EPIPE, "playback EPIPE");
    test_xrun(&fake_tx_err, -ESTRPIPE, "playback ESTRPIPE");
    test_station_stall();
    test_station_stall_in_burst();
    test_station_stall_in_send_burst();
    test_recv_never_blocks();
    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("ok\n");
    return 0;
}
