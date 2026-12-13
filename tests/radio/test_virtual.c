/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Virtual radio backend against a real fart-channeld. */
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "harness.h"

static int hook_calls, hook_fail;
static uint32_t hook_rate;

static int hook(void *user, uint32_t rate)
{
    (void)user;
    hook_calls++;
    hook_rate = rate;
    if (hook_fail) {
        errno = EIO;
        return -1;
    }
    return 0;
}

#define INI "[medium]\nmode = freerun\nnoise_dbfs = none\nsample_rate = 125000\n" \
            "block_len = 250\nmax_stations = 3\nwait_stations = 2\n"

int main(void)
{
    struct th_chan c;
    fart_radio_t *r[4] = { 0 };
    struct fart_radio_info info;
    struct fart_radio_block blk[2];
    fart_cf32_t tx[250];
    const char *names[] = { "A", "B" };

    /* No medium: open fails with a socket error. */
    CHECK(fart_radio_virtual_open("/nonexistent/fart.sock", "A") == NULL);
    CHECK(errno == ENOENT);
    CHECK(fart_radio_virtual_open("x", "") == NULL && errno == EINVAL);

    if (th_chan_start(&c, INI, NULL) < 0)
        return 1;
    if (th_open(&c, r, names, 2) < 0) {
        th_chan_stop(&c);
        return 1;
    }

    /* Same name again is refused. */
    errno = 0;
    CHECK(fart_radio_virtual_open(c.sock, "A") == NULL);
    CHECK(errno == EADDRINUSE);

    CHECK(fart_radio_get_info(r[0], &info) == 0);
    CHECK(info.sample_rate == 125000);
    CHECK(info.block_len == 250);
    CHECK(info.station_id == 0);
    CHECK(info.start_index == 250); /* joined before block 1 */
    CHECK(fart_radio_fd(r[0]) >= 0);

    /* send before recv is an error; it does not reach the medium. */
    CHECK(fart_radio_send(r[0], false, NULL) < 0 && errno == EALREADY);

    for (unsigned i = 0; i < 250; i++)
        tx[i] = 0.25f;
    for (unsigned k = 0; k < 10; k++) {
        const fart_cf32_t *t[2] = { k == 3 ? tx : NULL, NULL };
        CHECK(th_step(r, 2, t, blk) == 0);
        /* Station-local index starts at 0. */
        CHECK(blk[0].sample_index == (fart_sample_t)k * 250);
        CHECK(blk[1].sample_index == (fart_sample_t)k * 250);
        CHECK(blk[0].blanked == (k == 4));
        CHECK(!blk[1].blanked);
        CHECK(blk[1].iq[0] == (k == 4 ? 0.25f : 0.0f));
    }

    /* Two recv in a row: the second needs the TX first. */
    CHECK(fart_radio_recv(r[0], &blk[0]) == 0);
    CHECK(fart_radio_recv(r[0], &blk[0]) < 0 && errno == EINPROGRESS);
    CHECK(fart_radio_send(r[0], false, NULL) == 0);
    CHECK(fart_radio_recv(r[1], &blk[1]) == 0);
    CHECK(fart_radio_send(r[1], false, NULL) == 0);

    /* A station below the medium rate: reopen in place at 62500 S/s
     * (D = 2). The station stays on the medium; its index starts at 0,
     * its block is half the medium block, the hook sees the medium. */
    {
        struct fart_radio_stream st = { .sample_rate = 62500 };
        fart_cf32_t tx2[125];
        float got = 0;

        hook_calls = 0;
        for (int i = 0; i < 2; i++)
            CHECK(fart_radio_reopen(&r[i], &st, hook, NULL) == 0);
        CHECK(hook_calls == 2 && hook_rate == 125000);
        CHECK(fart_radio_get_info(r[0], &info) == 0);
        CHECK(info.sample_rate == 62500);
        CHECK(info.block_len == 125);
        CHECK(info.radio_rate == 125000);
        for (unsigned i = 0; i < 125; i++)
            tx2[i] = 0.25f;
        for (unsigned k = 0; k < 6; k++) {
            const fart_cf32_t *t[2] = { tx2, NULL };
            CHECK(th_step(r, 2, t, blk) == 0);
            CHECK(blk[0].sample_index == (fart_sample_t)k * 125);
            CHECK(blk[1].sample_index == (fart_sample_t)k * 125);
            if (k == 4)
                got = crealf(blk[1].iq[60]);
        }
        /* the constant passes interpolator and decimator with gain 1 */
        CHECK_NEAR(got, 0.25, 0.01);
        CHECK(th_step(r, 2, NULL, blk) == 0);
        /* a rate that is not the medium rate / 1, 2, 4, 8 */
        st.sample_rate = 50000;
        errno = 0;
        CHECK(fart_radio_reopen(&r[0], &st, NULL, NULL) < 0 && errno == EINVAL);
        /* the hook refuses: the old rate stays */
        st.sample_rate = 125000;
        hook_fail = 1;
        CHECK(fart_radio_reopen(&r[0], &st, hook, NULL) < 0);
        hook_fail = 0;
        CHECK(fart_radio_get_info(r[0], &info) == 0);
        CHECK(info.sample_rate == 62500 && info.block_len == 125);
        /* back to the medium rate */
        for (int i = 0; i < 2; i++)
            CHECK(fart_radio_reopen(&r[i], &st, NULL, NULL) == 0);
        CHECK(fart_radio_get_info(r[0], &info) == 0);
        CHECK(info.sample_rate == 125000 && info.block_len == 250);
        CHECK(th_step(r, 2, NULL, blk) == 0);
        CHECK(blk[0].sample_index == 0);
        /* open below the medium rate; a rate that does not fit */
        errno = 0;
        CHECK(fart_radio_virtual_open_rate(c.sock, "E", 50000) == NULL &&
              errno == EINVAL);
    }

    /* Third station fits (max 3), the fourth is refused as "full". */
    r[2] = fart_radio_virtual_open(c.sock, "C");
    CHECK(r[2] != NULL);
    errno = 0;
    CHECK(fart_radio_virtual_open(c.sock, "D") == NULL);
    CHECK(errno == EUSERS);

    /* Medium stops: recv reports the end. */
    CHECK(th_chan_ctl(&c, "quit", NULL, 0) == 0);
    {
        int rc = 0;
        for (int i = 0; i < 5 && rc == 0; i++) {
            rc = fart_radio_recv(r[0], &blk[0]);
            if (rc == 0)
                fart_radio_send(r[0], false, NULL);
        }
        CHECK(rc < 0);
    }
    for (int i = 0; i < 3; i++)
        fart_radio_close(r[i]);
    CHECK(th_chan_stop(&c) == 0);
    return th_result("radio_virtual");
}
