/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fart-channeld behaviour tests. Each test starts its own medium in a
 * temporary directory and drives 2..8 stations through the virtual radio
 * backend. Usage: test_channeld_medium TEST_NAME
 */
#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "harness.h"

#define L 500u
#define BASE "[medium]\nmode = freerun\nnoise_dbfs = none\n" \
             "sample_rate = 250000\nblock_len = 500\nstats_interval_s = 0\n"

static fart_cf32_t ones[L], halves_j[L], zeros[L];

static void fill(fart_cf32_t *x, fart_cf32_t v)
{
    for (unsigned i = 0; i < L; i++)
        x[i] = v;
}

static bool block_is(const struct fart_radio_block *b, fart_cf32_t v, float tol)
{
    for (unsigned i = 0; i < L; i++)
        if (cabsf(b->iq[i] - v) > tol)
            return false;
    return true;
}

/* Start a medium with BASE + extra INI text and open n stations. */
static int setup(struct th_chan *c, const char *ini_extra, unsigned n,
                 const char *const *names, fart_radio_t **r,
                 const char *const *args)
{
    char ini[4096];

    snprintf(ini, sizeof(ini), BASE "wait_stations = %u\n%s", n,
             ini_extra ? ini_extra : "");
    if (th_chan_start(c, ini, args) < 0)
        return -1;
    if (th_open(c, r, names, n) < 0) {
        th_chan_stop(c);
        return -1;
    }
    return 0;
}

static void teardown(struct th_chan *c, fart_radio_t **r, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        fart_radio_close(r[i]);
    CHECK(th_chan_stop(c) == 0);
}

/* ---- tests ---------------------------------------------------------- */

static void t_halfduplex(void)
{
    struct th_chan c;
    fart_radio_t *r[2];
    const char *n[] = { "A", "B" };
    struct fart_radio_block b[2];

    if (setup(&c, NULL, 2, n, r, NULL) < 0) {
        th_failures++;
        return;
    }
    for (unsigned k = 0; k < 8; k++) {
        const fart_cf32_t *tx[2] = { NULL, NULL };
        if (k == 2 || k == 4)
            tx[0] = ones;          /* A alone             */
        if (k == 4)
            tx[1] = halves_j;      /* A and B at once     */
        CHECK(th_step(r, 2, tx, b) == 0);
        switch (k) {
        case 3: /* A sent in 2: A blanked, B hears A */
            CHECK(b[0].blanked && block_is(&b[0], 0, 0));
            CHECK(!b[1].blanked && block_is(&b[1], 1.0f, 1e-6f));
            break;
        case 5: /* both sent in 4: both blanked, nobody hears the other */
            CHECK(b[0].blanked && block_is(&b[0], 0, 0));
            CHECK(b[1].blanked && block_is(&b[1], 0, 0));
            break;
        default:
            CHECK(!b[0].blanked && !b[1].blanked);
            CHECK(block_is(&b[0], 0, 0) && block_is(&b[1], 0, 0));
        }
    }
    teardown(&c, r, 2);
}

static void t_mixing(void)
{
    struct th_chan c;
    fart_radio_t *r[3];
    const char *n[] = { "A", "B", "C" };
    struct fart_radio_block b[3];
    char reply[4096];

    if (setup(&c, NULL, 3, n, r, NULL) < 0) {
        th_failures++;
        return;
    }
    for (unsigned k = 0; k < 6; k++) {
        const fart_cf32_t *tx[3] = { NULL, NULL, NULL };
        if (k == 2) {
            tx[0] = ones;
            tx[2] = halves_j;
        }
        CHECK(th_step(r, 3, tx, b) == 0);
        if (k == 3) {
            /* B hears the sum of both transmitters. */
            CHECK(block_is(&b[1], 1.0f + 0.5f * I, 1e-6f));
            CHECK(b[0].blanked && b[2].blanked);
        }
    }
    CHECK(th_chan_ctl(&c, "stats", reply, sizeof(reply)) == 0);
    CHECK(strstr(reply, "overlap blocks (>1 TX) 1,") != NULL);
    CHECK(strstr(reply, "max TX at once 2") != NULL);
    teardown(&c, r, 3);
}

static void t_gain(void)
{
    struct th_chan c;
    fart_radio_t *r[2];
    const char *n[] = { "A", "B" };
    struct fart_radio_block b[2];

    if (setup(&c, "[link A -> B]\ngain_db = -20\n", 2, n, r, NULL) < 0) {
        th_failures++;
        return;
    }
    for (unsigned k = 0; k < 6; k++) {
        const fart_cf32_t *tx[2] = { k == 1 ? ones : NULL,
                                     k == 3 ? ones : NULL };
        CHECK(th_step(r, 2, tx, b) == 0);
        if (k == 2)
            CHECK(block_is(&b[1], 0.1f, 1e-6f));  /* A -> B: -20 dB */
        if (k == 4)
            CHECK(block_is(&b[0], 1.0f, 1e-6f));  /* B -> A: 0 dB   */
    }
    teardown(&c, r, 2);
}

static void t_hidden(void)
{
    struct th_chan c;
    fart_radio_t *r[3];
    const char *n[] = { "A", "B", "C" };
    struct fart_radio_block b[3];
    /* The repo file; the harness socket and these options win over it. */
    const char *args[] = { "-c", SOURCE_DIR "/configs/medium-hidden.ini",
                           "-r", "250000", "-n", "none", "-m", "freerun",
                           "-w", "3",
                           "-i", "0", NULL };

    if (th_chan_start(&c, NULL, args) < 0) {
        th_failures++;
        return;
    }
    if (th_open(&c, r, n, 3) < 0) {
        th_chan_stop(&c);
        th_failures++;
        return;
    }
    for (unsigned k = 0; k < 8; k++) {
        const fart_cf32_t *tx[3] = { NULL, NULL, NULL };
        if (k == 1)
            tx[0] = ones;     /* A */
        if (k == 3)
            tx[2] = ones;     /* C */
        if (k == 5) {
            tx[0] = ones;     /* A and C together: B gets both */
            tx[2] = halves_j;
        }
        CHECK(th_step(r, 3, tx, b) == 0);
        if (k == 2) {
            CHECK(block_is(&b[1], 1.0f, 1e-6f));
            CHECK(!b[2].blanked && block_is(&b[2], 0, 0)); /* C: silence */
        }
        if (k == 4) {
            CHECK(block_is(&b[1], 1.0f, 1e-6f));
            CHECK(!b[0].blanked && block_is(&b[0], 0, 0)); /* A: silence */
        }
        if (k == 6)
            CHECK(block_is(&b[1], 1.0f + 0.5f * I, 1e-6f));
    }
    teardown(&c, r, 3);
}

static void t_cfo(void)
{
    struct th_chan c;
    fart_radio_t *r[2];
    const char *n[] = { "A", "B" };
    struct fart_radio_block b[2];
    const double w = 2.0 * M_PI * 1000.0 / 250000.0;
    fart_cf32_t prev = 0;
    bool have_prev = false;
    unsigned checked = 0;

    if (setup(&c, "[station A]\ncfo_hz = 1000\n", 2, n, r, NULL) < 0) {
        th_failures++;
        return;
    }
    for (unsigned k = 0; k < 6; k++) {
        const fart_cf32_t *tx[2] = { (k == 2 || k == 3) ? ones : NULL, NULL };
        CHECK(th_step(r, 2, tx, b) == 0);
        if (k != 3 && k != 4)
            continue;
        for (unsigned i = 0; i < L; i++) {
            fart_cf32_t y = b[1].iq[i];
            CHECK_NEAR(cabsf(y), 1.0, 1e-5);
            if (have_prev) {
                /* Phase step per sample, also across the block border. */
                double d = carg(y * conjf(prev));
                if (fabs(d - w) > 1e-5) {
                    CHECK_NEAR(d, w, 1e-5);
                    break;
                }
                checked++;
            }
            prev = y;
            have_prev = true;
        }
    }
    CHECK(checked == 2 * L - 1);
    teardown(&c, r, 2);
}

static void t_delay_fir(void)
{
    struct th_chan c;
    fart_radio_t *r[2];
    const char *n[] = { "A", "B" };
    struct fart_radio_block b[2];
    fart_cf32_t imp[L] = { 0 };

    imp[10] = 1.0f;
    if (setup(&c, "[link A -> B]\ndelay = 495\nfir = 1, 0.5j\n", 2, n, r,
              NULL) < 0) {
        th_failures++;
        return;
    }
    for (unsigned k = 0; k < 6; k++) {
        const fart_cf32_t *tx[2] = { k == 2 ? imp : NULL, NULL };
        CHECK(th_step(r, 2, tx, b) == 0);
        if (k == 3)
            CHECK(block_is(&b[1], 0, 0));   /* 10 + 495 > 500 */
        if (k == 4) {
            for (unsigned i = 0; i < L; i++) {
                fart_cf32_t want = i == 5 ? 1.0f : i == 6 ? 0.5f * I : 0;
                if (cabsf(b[1].iq[i] - want) > 1e-6f) {
                    fprintf(stderr, "delay_fir: sample %u wrong\n", i);
                    th_failures++;
                    break;
                }
            }
        }
        if (k == 5)
            CHECK(block_is(&b[1], 0, 0));
    }
    teardown(&c, r, 2);
}

static void t_joinleave(void)
{
    struct th_chan c;
    fart_radio_t *r[8] = { 0 };
    const char *n[] = { "A", "B" };
    const char *more[] = { "D", "E", "F", "G", "H", "B" }; /* B again */
    struct fart_radio_block b[8];
    struct fart_radio_info info;

    if (setup(&c, "[medium]\nmax_stations = 8\n", 2, n, r, NULL) < 0) {
        th_failures++;
        return;
    }
    for (unsigned k = 0; k < 4; k++)
        CHECK(th_step(r, 2, NULL, b) == 0);

    /* C joins in the middle of a block (A and B got RX, did not send). */
    CHECK(fart_radio_recv(r[0], &b[0]) == 0);
    CHECK(fart_radio_recv(r[1], &b[1]) == 0);
    r[2] = fart_radio_virtual_open(c.sock, "C");
    CHECK(r[2] != NULL);
    if (!r[2]) {
        teardown(&c, r, 2);
        return;
    }
    CHECK(fart_radio_get_info(r[2], &info) == 0);
    CHECK(info.start_index == (1 + 5) * (uint64_t)L);
    CHECK(fart_radio_send(r[0], true, ones) == 0); /* A sends in block 4 */
    CHECK(fart_radio_send(r[1], false, NULL) == 0);
    /* C receives the samples of A in its first block. */
    CHECK(fart_radio_recv(r[2], &b[2]) == 0);
    CHECK(b[2].sample_index == 0 && block_is(&b[2], 1.0f, 1e-6f));
    CHECK(fart_radio_recv(r[0], &b[0]) == 0 && b[0].blanked);
    CHECK(fart_radio_recv(r[1], &b[1]) == 0 && block_is(&b[1], 1.0f, 1e-6f));
    for (int i = 0; i < 3; i++)
        CHECK(fart_radio_send(r[i], false, NULL) == 0);

    /* After B disconnects, A and C keep exchanging blocks. */
    fart_radio_close(r[1]);
    r[1] = r[2];
    r[2] = NULL;
    for (unsigned k = 0; k < 3; k++) {
        const fart_cf32_t *tx[2] = { k == 0 ? ones : NULL, NULL };
        CHECK(th_step(r, 2, tx, b) == 0);
        if (k == 1)
            CHECK(block_is(&b[1], 1.0f, 1e-6f));
    }

    /* Add stations until there are eight, then check that all seven
     * receivers get the samples of A. */
    for (unsigned i = 2; i < 8; i++) {
        r[i] = fart_radio_virtual_open(c.sock, more[i - 2]);
        CHECK(r[i] != NULL);
        if (!r[i]) {
            teardown(&c, r, i);
            return;
        }
        /* Advance A and C by one block so that the new station gets its
         * first block. */
        CHECK(th_step(r, i, NULL, b) == 0);
    }
    for (unsigned k = 0; k < 4; k++) {
        const fart_cf32_t *tx[8] = { k == 1 ? ones : NULL };
        CHECK(th_step(r, 8, tx, b) == 0);
        if (k == 2)
            for (unsigned i = 1; i < 8; i++)
                CHECK(block_is(&b[i], 1.0f, 1e-6f));
    }
    teardown(&c, r, 8);
}

static uint64_t fnv(uint64_t h, const void *p, size_t n)
{
    const unsigned char *s = p;
    for (size_t i = 0; i < n; i++) {
        h ^= s[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

/* Run a fixed scenario with noise, fading and CFO; hash all RX of B. */
static uint64_t det_run(const char *seed)
{
    struct th_chan c;
    fart_radio_t *r[2];
    const char *n[] = { "A", "B" };
    struct fart_radio_block b[2];
    fart_cf32_t x[L];
    uint64_t h = 0xcbf29ce484222325ull;
    const char *args[] = { "-S", seed, NULL };

    if (setup(&c, "[medium]\nnoise_dbfs = -30\n"
                  "[link A -> B]\nfading = gilbert-elliott\nge_good_ms = 10\n"
                  "ge_bad_ms = 6\nge_bad_db = -10\n"
                  "[station A]\ncfo_hz = 123.4\n", 2, n, r, args) < 0) {
        th_failures++;
        return 0;
    }
    for (unsigned k = 0; k < 200; k++) {
        const fart_cf32_t *tx[2] = { NULL, NULL };
        for (unsigned i = 0; i < L; i++)
            x[i] = cexpf(I * 0.01f * (float)(i + k * L));
        if (k % 3 != 2)
            tx[0] = x;
        CHECK(th_step(r, 2, tx, b) == 0);
        h = fnv(h, b[1].iq, L * sizeof(fart_cf32_t));
    }
    teardown(&c, r, 2);
    return h;
}

static void t_determinism(void)
{
    uint64_t a = det_run("7");
    uint64_t b = det_run("7");
    uint64_t d = det_run("8");

    CHECK(a != 0 && a == b);
    CHECK(a != d);
}

/* The tap file is written by the medium; read it after the run. */
static void t_tap(void)
{
    struct th_chan c;
    fart_radio_t *r[2];
    const char *n[] = { "A", "B" };
    struct fart_radio_block b[2];
    char tap[160];
    const char *args[] = { "-t", NULL, "-T", "B", NULL };
    static fart_cf32_t got[20][L];
    FILE *f;

    snprintf(tap, sizeof(tap), "/tmp/fart-tap-%d.cf32", (int)getpid());
    args[1] = tap;
    if (setup(&c, "[medium]\nnoise_dbfs = -40\n", 2, n, r, args) < 0) {
        th_failures++;
        return;
    }
    for (unsigned k = 0; k < 20; k++) {
        const fart_cf32_t *tx[2] = { k % 4 == 1 ? ones : NULL,
                                     k == 7 ? ones : NULL };
        CHECK(th_step(r, 2, tx, b) == 0);
        memcpy(got[k], b[1].iq, sizeof(got[k]));
    }
    teardown(&c, r, 2);
    f = fopen(tap, "rb");
    CHECK(f != NULL);
    if (f) {
        fart_cf32_t t[L];
        /* Block 0 of the file is the first block B received. */
        for (unsigned k = 0; k < 20; k++) {
            if (fread(t, sizeof(t[0]), L, f) != L ||
                memcmp(t, got[k], sizeof(t))) {
                fprintf(stderr, "tap block %u differs\n", k);
                th_failures++;
                break;
            }
        }
        fclose(f);
    }
    unlink(tap);
}

static void t_realtime(void)
{
    struct th_chan c;
    fart_radio_t *r[2];
    const char *n[] = { "A", "B" };
    struct fart_radio_block b[2];
    const unsigned nblk = 250; /* 0.5 s at 2 ms */
    double t0, dt;
    char reply[4096];

    /* B joins 30 ms (15 blocks) after A. With wait_stations = 2 the
     * clock starts only then, so both get the same first block. Before,
     * the clock ran from the start: A was already waiting for its TX
     * when B joined one block later, and th_step (all RX, then all TX)
     * waited for B's first block while the medium waited for A's TX. */
    /* No clock resync: a lag above resync_ms would be forgiven by the
     * medium and then missing from "lag last" (0.997 s with a resync
     * after a stall of 501 ms under load). */
    if (th_chan_start(&c, BASE "wait_stations = 2\n[medium]\nmode = realtime\n"
                      "resync_ms = 0\n", NULL) < 0) {
        th_failures++;
        return;
    }
    if (th_open(&c, r, n, 1) < 0 || (usleep(30000), th_open(&c, r + 1, n + 1, 1)) < 0) {
        th_chan_stop(&c);
        th_failures++;
        return;
    }
    /* The clock starts when B has joined, so the time runs from here.
     * The arrival of the first block is no start: when it comes late,
     * the medium catches up and the next blocks come faster. */
    t0 = th_now();
    CHECK(th_step(r, 2, NULL, b) == 0);
    CHECK(b[0].sample_index == b[1].sample_index);
    for (unsigned k = 0; k < nblk; k++) {
        const fart_cf32_t *tx[2] = { k % 10 == 0 ? ones : NULL, NULL };
        CHECK(th_step(r, 2, tx, b) == 0);
    }
    dt = th_now() - t0;
    printf("realtime: %u blocks in %.4f s (ideal %.4f s)\n", nblk + 1, dt,
           (nblk + 1) * 0.002);
    CHECK(th_chan_ctl(&c, "stats", reply, sizeof(reply)) == 0);
    printf("%s", reply);
    /* Never faster than real time. Late blocks catch up, so a busy
     * machine adds the lag of the last block, which the medium measures
     * itself ("lag last"), and nothing more. A host that stalls the
     * processes near the end leaves that lag: one CI run had 199 ms
     * (0.699 s for 0.502 s). A medium that paces too slowly has no lag
     * and still comes late, which the check finds. */
    const char *p = strstr(reply, "lag last ");
    double lag_ms = p ? atof(p + 9) : -1.0;
    CHECK(lag_ms >= 0.0);
    CHECK(dt >= nblk * 0.002 - 0.003);
    CHECK(dt <= (nblk + 1) * 0.002 + lag_ms * 1e-3 + 0.05);
    teardown(&c, r, 2);
}

static void t_control(void)
{
    struct th_chan c;
    fart_radio_t *r[2];
    const char *n[] = { "A", "B" };
    struct fart_radio_block b[2];
    const fart_cf32_t *txa[2] = { ones, NULL };
    char cmd[300];

    if (setup(&c, NULL, 2, n, r, NULL) < 0) {
        th_failures++;
        return;
    }
    CHECK(th_step(r, 2, txa, b) == 0);
    CHECK(th_step(r, 2, txa, b) == 0);
    CHECK(block_is(&b[1], 1.0f, 1e-6f));

    /* Cut the link both ways. A change applies from the next mix. */
    CHECK(th_chan_ctl(&c, "link A <-> B gain_db=none", NULL, 0) == 0);
    CHECK(th_step(r, 2, txa, b) == 0); /* RX of TX before the cut */
    CHECK(th_step(r, 2, txa, b) == 0);
    CHECK(block_is(&b[1], 0, 0));
    CHECK(th_chan_ctl(&c, "link A <-> B restore", NULL, 0) == 0);
    CHECK(th_step(r, 2, txa, b) == 0);
    CHECK(th_step(r, 2, txa, b) == 0);
    CHECK(block_is(&b[1], 1.0f, 1e-6f));

    /* A timed rule: -6.0206 dB for 10 ms = 5 blocks of medium time. */
    CHECK(th_chan_ctl(&c, "link A->B gain_db=-6.0206 for_ms=10", NULL, 0) == 0);
    {
        unsigned half = 0, full = 0;
        for (unsigned k = 0; k < 12; k++) {
            CHECK(th_step(r, 2, txa, b) == 0);
            if (block_is(&b[1], 0.5f, 1e-4f))
                half++;
            else if (block_is(&b[1], 1.0f, 1e-6f))
                full++;
        }
        CHECK(half == 5);
        CHECK(full == 7);
    }

    /* Errors are reported. */
    CHECK(th_chan_ctl(&c, "link A -> B gain_db=loud", NULL, 0) < 0);
    CHECK(th_chan_ctl(&c, "frobnicate", NULL, 0) < 0);

    /* The command line client works too. */
    snprintf(cmd, sizeof(cmd), "%s ctl %s show >/dev/null", CHANNELD_BIN,
             c.ctl);
    CHECK(system(cmd) == 0);
    snprintf(cmd, sizeof(cmd), "%s ctl %s nonsense >/dev/null", CHANNELD_BIN,
             c.ctl);
    CHECK(system(cmd) != 0);
    teardown(&c, r, 2);
}

static void t_fading(void)
{
    struct th_chan c;
    fart_radio_t *r[2];
    const char *n[] = { "A", "B" };
    struct fart_radio_block b[2];
    const fart_cf32_t *txa[2] = { ones, NULL };
    unsigned bad = 0, runs = 0, nblk = 4000;
    bool prev_bad = false;

    /* Mean 20 ms good, 20 ms bad = 10 blocks each, bad = no signal. */
    if (setup(&c, "[link A -> B]\nfading = ge\nge_good_ms = 20\n"
                  "ge_bad_ms = 20\nge_bad_db = none\n", 2, n, r, NULL) < 0) {
        th_failures++;
        return;
    }
    CHECK(th_step(r, 2, txa, b) == 0);
    for (unsigned k = 0; k < nblk; k++) {
        bool is_bad;
        CHECK(th_step(r, 2, txa, b) == 0);
        is_bad = block_is(&b[1], 0, 0);
        CHECK(is_bad || block_is(&b[1], 1.0f, 1e-6f));
        if (is_bad) {
            bad++;
            if (!prev_bad)
                runs++;
        }
        prev_bad = is_bad;
    }
    printf("fading: bad fraction %.3f, mean bad run %.1f blocks\n",
           (double)bad / nblk, runs ? (double)bad / runs : 0.0);
    CHECK_NEAR((double)bad / nblk, 0.5, 0.12);
    CHECK(runs > 0);
    if (runs)
        CHECK_NEAR((double)bad / runs, 10.0, 3.0);
    teardown(&c, r, 2);
}

/* Doppler fading: mean power 1, deep fades, the same gain in both
 * directions of a link. The ramp of the gain. */
static void t_doppler(void)
{
    struct th_chan c;
    fart_radio_t *r[2];
    const char *n[] = { "A", "B" };
    struct fart_radio_block b[2];
    const fart_cf32_t *txa[2] = { ones, NULL }, *txb[2] = { NULL, ones };
    unsigned nblk = 20000, deep = 0, seen = 0, from_b = 0;
    double pw = 0, maxd = 0;
    fart_cf32_t prev = 0;

    if (setup(&c, "[link A <-> B]\nfading = rayleigh\ndoppler_hz = 2\n", 2,
              n, r, NULL) < 0) {
        th_failures++;
        return;
    }
    CHECK(th_step(r, 2, txa, b) == 0);
    for (unsigned k = 0; k < nblk; k++) {
        /* A and B send in turn, three blocks each: the blocks that
         * arrive show the two directions one after the other */
        bool ab = (k / 3) % 2 == 0;
        const struct fart_radio_block *x;
        fart_cf32_t g;

        CHECK(th_step(r, 2, ab ? txa : txb, b) == 0);
        x = !b[1].blanked && cabsf(b[1].iq[0]) > 0 ? &b[1] :
            !b[0].blanked && cabsf(b[0].iq[0]) > 0 ? &b[0] : NULL;
        if (!x)
            continue;
        g = x->iq[0];
        CHECK(block_is(x, g, 1e-6f)); /* flat in a block */
        pw += (double)(crealf(g) * crealf(g) + cimagf(g) * cimagf(g));
        if (cabsf(g) < 0.1f)
            deep++;
        if (seen && cabsf(g - prev) > maxd)
            maxd = cabsf(g - prev);
        prev = g;
        seen++;
        if (x == &b[0])
            from_b++;
    }
    printf("doppler: mean power %.3f, below -20 dB %.4f, largest step "
           "%.3f\n", pw / seen, (double)deep / seen, maxd);
    CHECK(seen > nblk / 2 && from_b > nblk / 5 && seen - from_b > nblk / 5);
    CHECK_NEAR(pw / seen, 1.0, 0.25);
    CHECK(deep > 0 && deep < seen / 20);
    /* 2 Hz moves little in a few blocks: no jump where the direction
     * turns, the two directions are one process */
    CHECK(maxd < 0.35);
    teardown(&c, r, 2);

    if (setup(&c, "[link A -> B]\nfading = rice\nrice_k = 100\n"
                  "doppler_hz = 5\n", 2, n, r, NULL) < 0) {
        th_failures++;
        return;
    }
    CHECK(th_step(r, 2, txa, b) == 0);
    for (unsigned k = 0; k < 2000; k++) {
        CHECK(th_step(r, 2, txa, b) == 0);
        CHECK_NEAR(cabsf(b[1].iq[0]), 1.0, 0.35); /* a strong direct path */
    }
    teardown(&c, r, 2);

    /* -20 dB between 100 and 300 ms of medium time */
    if (setup(&c, "[link A -> B]\ngain_db = 0\nramp_db = -20\n"
                  "ramp_ms = 200\nramp_start_ms = 100\n", 2, n, r,
              NULL) < 0) {
        th_failures++;
        return;
    }
    for (unsigned k = 0; k < 400; k++) {
        double t_ms, want;

        CHECK(th_step(r, 2, txa, b) == 0);
        if (k == 0)
            continue; /* the first block of a station is not on air yet */
        t_ms = 1e3 * ((double)b[1].sample_index + L / 2.0) / 250000.0;
        want = t_ms < 100 ? 0 : t_ms > 300 ? -20 : -(t_ms - 100) / 10.0;
        CHECK_NEAR(20.0 * log10(cabsf(b[1].iq[0]) + 1e-12), want, 0.3);
    }
    teardown(&c, r, 2);
}

static void t_timeout(void)
{
    struct th_chan c;
    fart_radio_t *r[2];
    const char *n[] = { "A", "B" };
    struct fart_radio_block b[2];
    double t0, dt;

    if (setup(&c, "[medium]\nstation_timeout_ms = 300\nslow_warn_ms = 100\n",
              2, n, r, NULL) < 0) {
        th_failures++;
        return;
    }
    CHECK(th_step(r, 2, NULL, b) == 0);
    /* B takes its block and goes silent. */
    CHECK(fart_radio_recv(r[0], &b[0]) == 0);
    CHECK(fart_radio_recv(r[1], &b[1]) == 0);
    CHECK(fart_radio_send(r[0], false, NULL) == 0);
    t0 = th_now();
    CHECK(fart_radio_recv(r[0], &b[0]) == 0); /* waits for the drop of B */
    dt = th_now() - t0;
    CHECK(dt > 0.25 && dt < 1.0);
    CHECK(fart_radio_send(r[0], false, NULL) == 0);
    /* B learns it was dropped. */
    CHECK(fart_radio_send(r[1], false, NULL) < 0 ||
          fart_radio_recv(r[1], &b[1]) < 0);
    /* A goes on alone. */
    CHECK(th_step(r, 1, NULL, b) == 0);
    teardown(&c, r, 2);
}

static void t_noise(void)
{
    struct th_chan c;
    fart_radio_t *r[2];
    const char *n[] = { "A", "B" };
    struct fart_radio_block b[2];
    double pa = 0, pb = 0;
    const unsigned nblk = 200;

    if (setup(&c, "[medium]\nnoise_dbfs = -40\n[station B]\nnoise_dbfs = -30\n",
              2, n, r, NULL) < 0) {
        th_failures++;
        return;
    }
    for (unsigned k = 0; k < nblk; k++) {
        CHECK(th_step(r, 2, NULL, b) == 0);
        for (unsigned i = 0; i < L; i++) {
            pa += crealf(b[0].iq[i] * conjf(b[0].iq[i]));
            pb += crealf(b[1].iq[i] * conjf(b[1].iq[i]));
        }
    }
    pa = 10 * log10(pa / (nblk * L));
    pb = 10 * log10(pb / (nblk * L));
    printf("noise: A %.3f dBFS (want -40), B %.3f dBFS (want -30)\n", pa, pb);
    CHECK_NEAR(pa, -40.0, 0.1);
    CHECK_NEAR(pb, -30.0, 0.1);
    teardown(&c, r, 2);
}

/* Impulsive noise in the receiver of B: Poisson pulses of 200 us. */
static void t_qrm(void)
{
    struct th_chan c;
    fart_radio_t *r[2];
    const char *n[] = { "A", "B" };
    struct fart_radio_block b[2];
    const unsigned nblk = 2000;      /* 4 s, 40 periods */
    const double fs = 250000.0, off = 10000.0;
    double p = 0.0, pa = 0.0, ph = 0.0;
    unsigned long on = 0, nph = 0;
    fart_cf32_t prev = 0;
    char out[4096];

    /* BASE has no noise: only the foreign carrier in the receiver of B */
    if (setup(&c, "[station B]\n"
                  "qrm_dbfs = -30\nqrm_offset_hz = 10000\nqrm_on_ms = 40\n"
                  "qrm_period_ms = 100\n", 2, n, r, NULL) < 0) {
        th_failures++;
        return;
    }
    for (unsigned k = 0; k < nblk; k++) {
        CHECK(th_step(r, 2, NULL, b) == 0);
        for (unsigned i = 0; i < L; i++) {
            fart_cf32_t x = b[1].iq[i];
            float q = crealf(x * conjf(x));

            pa += crealf(b[0].iq[i] * conjf(b[0].iq[i]));
            if (q > 0.0f) {
                p += q;
                on++;
                if (prev != 0) {
                    ph += cargf(x * conjf(prev));
                    nph++;
                }
            }
            prev = q > 0.0f ? x : 0;
        }
    }
    printf("qrm: %.3f of the time on (want 0.400), level %.2f dBFS, "
           "%.1f Hz, A %.1f\n", (double)on / (nblk * L),
           10 * log10(p / on), ph / nph * fs / (2 * M_PI), pa);
    CHECK(pa == 0.0);
    CHECK(fabs((double)on / (nblk * L) - 0.4) < 0.01);
    CHECK_NEAR(10 * log10(p / on), -30.0, 0.05);
    CHECK_NEAR(ph / nph * fs / (2 * M_PI), off, 1.0);
    CHECK(th_chan_ctl(&c, "show", out, sizeof(out)) == 0);
    CHECK(strstr(out, "qrm_kind carrier") != NULL);
    /* noise at run time, always on */
    CHECK(th_chan_ctl(&c, "station B qrm_kind=noise qrm_on_ms=0 "
                      "qrm_dbfs=-40", NULL, 0) == 0);
    p = 0.0;
    on = 0;
    for (unsigned k = 0; k < 500; k++) {
        CHECK(th_step(r, 2, NULL, b) == 0);
        for (unsigned i = 0; k >= 2 && i < L; i++) {
            p += crealf(b[1].iq[i] * conjf(b[1].iq[i]));
            on++;
        }
    }
    CHECK_NEAR(10 * log10(p / on), -40.0, 0.1);
    /* FM: the carrier at 5 kHz swept with an RMS deviation of 2.5 kHz, a
     * signal of about 10 kHz like FM voice */
    CHECK(th_chan_ctl(&c, "station B qrm_kind=fm qrm_dbfs=-30 "
                      "qrm_offset_hz=5000 qrm_dev_hz=2500", NULL, 0) == 0);
    {
        double sf = 0.0, sf2 = 0.0;
        unsigned long nf = 0;

        p = 0.0;
        on = 0;
        prev = 0;
        for (unsigned k = 0; k < 1000; k++) {
            CHECK(th_step(r, 2, NULL, b) == 0);
            for (unsigned i = 0; k >= 2 && i < L; i++) {
                fart_cf32_t x = b[1].iq[i];
                double f;

                p += crealf(x * conjf(x));
                on++;
                if (prev != 0) {
                    f = cargf(x * conjf(prev)) * fs / (2 * M_PI);
                    sf += f;
                    sf2 += f * f;
                    nf++;
                }
                prev = x;
            }
        }
        printf("qrm fm: %.2f dBFS, mean %.0f Hz, RMS deviation %.0f Hz\n",
               10 * log10(p / on), sf / nf,
               sqrt(sf2 / nf - (sf / nf) * (sf / nf)));
        CHECK_NEAR(10 * log10(p / on), -30.0, 0.05);
        CHECK(fabs(sf / nf - 5000.0) < 150.0);
        CHECK(fabs(sqrt(sf2 / nf - (sf / nf) * (sf / nf)) - 2500.0) < 250.0);
    }
    CHECK(th_chan_ctl(&c, "show", out, sizeof(out)) == 0);
    CHECK(strstr(out, "qrm_kind fm") != NULL);
    teardown(&c, r, 2);
}

static void t_impulse(void)
{
    struct th_chan c;
    fart_radio_t *r[2];
    const char *n[] = { "A", "B" };
    struct fart_radio_block b[2];
    const unsigned nblk = 2000;      /* 4 s */
    const double rate = 400.0, us = 200.0, fs = 250000.0;
    const unsigned plen = 50;
    double p = 0.0, pa = 0.0;
    unsigned long on = 0, runs = 0, longest = 0, cur = 0;
    char out[4096];

    if (setup(&c, "[station B]\nimpulse_rate_hz = 400\nimpulse_us = 200\n"
                  "impulse_dbfs = -20\n", 2, n, r, NULL) < 0) {
        th_failures++;
        return;
    }
    for (unsigned k = 0; k < nblk; k++) {
        CHECK(th_step(r, 2, NULL, b) == 0);
        for (unsigned i = 0; i < L; i++) {
            float q = crealf(b[1].iq[i] * conjf(b[1].iq[i]));
            pa += crealf(b[0].iq[i] * conjf(b[0].iq[i]));
            if (q > 0.0f) {
                p += q;
                on++;
                if (cur++ == 0)
                    runs++;
                if (cur > longest)
                    longest = cur;
            } else {
                cur = 0;
            }
        }
    }
    /* Poisson starts: a gap shorter than a pulse joins two pulses. */
    double t = nblk * L / fs, d = us * 1e-6;
    double want_runs = rate * t * exp(-rate * d);
    double want_on = (1.0 - exp(-rate * d)) * nblk * L;
    printf("impulse: %lu runs (want %.0f), %lu samples on (want %.0f), "
           "level %.2f dBFS (want -20), A %.1f\n", runs, want_runs, on,
           want_on, on ? 10 * log10(p / on) : -999.0, pa);
    CHECK(pa == 0.0);
    CHECK(fabs(runs - want_runs) < 0.1 * want_runs);
    CHECK(fabs(on - want_on) < 0.1 * want_on);
    CHECK(longest >= plen);
    CHECK_NEAR(10 * log10(p / on), -20.0, 0.1);
    CHECK(th_chan_ctl(&c, "show", out, sizeof(out)) == 0);
    CHECK(strstr(out, "impulse_rate_hz 400.000") != NULL);
    /* Off at runtime. */
    CHECK(th_chan_ctl(&c, "station B impulse_rate_hz=0", NULL, 0) == 0);
    on = 0;
    for (unsigned k = 0; k < 50; k++) {
        CHECK(th_step(r, 2, NULL, b) == 0);
        for (unsigned i = 0; k >= 2 && i < L; i++)
            on += crealf(b[1].iq[i] * conjf(b[1].iq[i])) > 0.0f;
    }
    /* The blocks mixed before the command may still have pulses. */
    CHECK(on == 0);
    teardown(&c, r, 2);
}

static void t_reload(void)
{
    struct th_chan c;
    fart_radio_t *r[2];
    const char *n[] = { "A", "B" };
    struct fart_radio_block b[2];
    const fart_cf32_t *txa[2] = { ones, NULL };
    FILE *f;

    if (setup(&c, "[link A -> B]\ngain_db = -20\n", 2, n, r, NULL) < 0) {
        th_failures++;
        return;
    }
    CHECK(th_step(r, 2, txa, b) == 0);
    CHECK(th_step(r, 2, txa, b) == 0);
    CHECK(block_is(&b[1], 0.1f, 1e-6f));

    f = fopen(c.ini, "w");
    CHECK(f != NULL);
    if (f) {
        fputs(BASE "wait_stations = 2\n[link A -> B]\ngain_db = -40\n", f);
        fclose(f);
    }
    kill(c.pid, SIGHUP);
    CHECK(th_chan_ctl(&c, "block", NULL, 0) == 0); /* signal is served first */
    CHECK(th_step(r, 2, txa, b) == 0);
    CHECK(th_step(r, 2, txa, b) == 0);
    CHECK(block_is(&b[1], 0.01f, 1e-7f));

    /* If the updated configuration is invalid, fart-channeld keeps the
     * previous rules. */
    f = fopen(c.ini, "w");
    if (f) {
        fputs("[link A -> B]\ngain_db = loud\n", f);
        fclose(f);
    }
    CHECK(th_chan_ctl(&c, "reload", NULL, 0) < 0);
    CHECK(th_step(r, 2, txa, b) == 0);
    CHECK(block_is(&b[1], 0.01f, 1e-7f));
    teardown(&c, r, 2);
}

/* The socket file of the medium appears only when the medium listens.
 * The test scripts start the stations as soon as the file is there; a
 * file from bind() before listen() gave one of them "Connection refused"
 * on a loaded CI runner. The shim slow_listen.c makes listen() wait
 * 300 ms, and the test connects at the first sight of the file. */
static void t_listen(void)
{
    const char *tmp = getenv("TMPDIR");
    const char *asan = getenv("ASAN_OPTIONS");
    char asan_opt[512];
    char dir[80], sock[96], ctl[104], left[112];
    struct sockaddr_un sa;
    struct stat sb;
    struct timespec t0, t;
    pid_t pid;
    int fd, rc = -1, err = 0;

    if (!tmp || !*tmp || strlen(tmp) > 60)
        tmp = "/tmp";
    snprintf(dir, sizeof(dir), "%s/fart-listen-XXXXXX", tmp);
    if (!mkdtemp(dir)) {
        CHECK(0);
        return;
    }
    snprintf(sock, sizeof(sock), "%s/m.sock", dir);
    snprintf(ctl, sizeof(ctl), "%s.ctl", sock);
    /* the shim comes before the ASan runtime in the library list */
    snprintf(asan_opt, sizeof(asan_opt), "%s%sverify_asan_link_order=0",
             asan ? asan : "", asan && *asan ? ":" : "");
    pid = fork();
    if (pid == 0) {
        setenv("LD_PRELOAD", SLOW_LISTEN_LIB, 1);
        setenv("ASAN_OPTIONS", asan_opt, 1);
        execl(CHANNELD_BIN, CHANNELD_BIN, "-s", sock, "-m", "freerun", "-q",
              (char *)NULL);
        _exit(127);
    }
    clock_gettime(CLOCK_MONOTONIC, &t0);
    do { /* no sleep: the first moment the file is there */
        if (stat(sock, &sb) == 0)
            break;
        clock_gettime(CLOCK_MONOTONIC, &t);
    } while (t.tv_sec - t0.tv_sec < 5);
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    memcpy(sa.sun_path, sock, strlen(sock) + 1);
    fd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (fd >= 0) {
        rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
        err = errno;
        close(fd);
    }
    if (rc != 0)
        fprintf(stderr, "connect at the first sight of the socket: %s\n",
                strerror(err));
    CHECK(rc == 0);
    kill(pid, SIGTERM);
    waitpid(pid, NULL, 0);
    snprintf(left, sizeof(left), "%s.%u.new", sock, (unsigned)pid % 1000000u);
    CHECK(stat(left, &sb) != 0); /* no temporary name left */
    unlink(sock);
    unlink(ctl);
    unlink(left);
    rmdir(dir);
}

static const struct {
    const char *name;
    void (*fn)(void);
} tests[] = {
    { "halfduplex", t_halfduplex },
    { "mixing", t_mixing },
    { "gain", t_gain },
    { "hidden", t_hidden },
    { "cfo", t_cfo },
    { "delay_fir", t_delay_fir },
    { "joinleave", t_joinleave },
    { "determinism", t_determinism },
    { "tap", t_tap },
    { "realtime", t_realtime },
    { "control", t_control },
    { "fading", t_fading },
    { "doppler", t_doppler },
    { "timeout", t_timeout },
    { "noise", t_noise },
    { "impulse", t_impulse },
    { "qrm", t_qrm },
    { "reload", t_reload },
    { "listen", t_listen },
};

int main(int argc, char **argv)
{
    fill(ones, 1.0f);
    fill(halves_j, 0.5f * I);
    fill(zeros, 0);
    if (argc != 2) {
        fprintf(stderr, "usage: %s TEST\n", argv[0]);
        return 2;
    }
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        if (!strcmp(argv[1], tests[i].name)) {
            tests[i].fn();
            return th_result(argv[1]);
        }
    }
    fprintf(stderr, "unknown test %s\n", argv[1]);
    return 2;
}
