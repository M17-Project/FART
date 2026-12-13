/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The T/R keying rules (src/radio/keying.h) against a fake owner of the
 * RF path that records when it was asked for transmit and receive state:
 * the key time before the first sample, the receive state after the
 * tail, the mute until the guard time has passed, a burst that ends
 * before its key time, a burst that joins the tail, the time limit, a
 * failing owner and an observed burst. The times are milliseconds, and only lower bounds are
 * exact: a request is never carried out before its time. The upper bounds
 * are generous, for a loaded test machine.
 */
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "keying.h"

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

#define LATE_US 200000   /* upper bound of a request on a loaded machine */

struct fake {
    struct fart_radio_ctl base;
    atomic_int n;               /* set_tx() calls */
    int64_t t[16];
    bool tx[16];
    atomic_bool refuse;
    atomic_int fails;
    char req[16][32];           /* request() calls, as the set_tx() ones */
};

static int fake_set_tx(fart_radio_ctl_t *c, bool tx)
{
    struct fake *f = (struct fake *)c;
    int i = atomic_load(&f->n);
    if (i < 16) {
        f->t[i] = fart_keyer_now_us();
        f->tx[i] = tx;
    }
    atomic_store(&f->n, i + 1);
    return tx && atomic_load(&f->refuse) ? -1 : 0;
}

/* "tx observe ..." and "rx" of an observed burst: as set_tx(), and the
 * answer of a helper to the "rx" */
static int fake_request(fart_radio_ctl_t *c, const char *req, char *reply, size_t cap)
{
    struct fake *f = (struct fake *)c;
    int i = atomic_load(&f->n);

    if (i < 16)
        snprintf(f->req[i], sizeof(f->req[i]), "%s", req);
    if (reply)
        snprintf(reply, cap, "pa=1 err=-");
    return fake_set_tx(c, strcmp(req, "rx") != 0);
}

static void fake_close(fart_radio_ctl_t *c)
{
    (void)c;
}

static const struct fart_radio_ctl_ops fake_ops = {
    .set_tx = fake_set_tx,
    .request = fake_request,
    .close = fake_close,
};

static const struct fart_radio_ctl_ops plain_ops = {
    .set_tx = fake_set_tx,
    .close = fake_close,
};

static void fake_fail(void *user, int err)
{
    (void)err;
    atomic_fetch_add(&((struct fake *)user)->fails, 1);
}

static void sleep_us(int64_t us)
{
    struct timespec ts = { us / 1000000, (us % 1000000) * 1000 };
    nanosleep(&ts, NULL);
}

/* Run the sample loop with a period of 1 ms until `until`, or until the
 * keyer reports an event; returns the last event. */
static int loop(struct fart_keyer *k, int64_t until, int64_t burst_us)
{
    int ev = FART_KEYER_NONE;
    while (fart_keyer_now_us() < until) {
        ev = fart_keyer_poll(k, fart_keyer_now_us(), 1000, burst_us);
        if (ev != FART_KEYER_NONE)
            break;
        sleep_us(1000);
    }
    return ev;
}

/* Wait, without the sample loop, until the owner was asked n times. */
static void wait_calls(struct fake *f, int n)
{
    int64_t until = fart_keyer_now_us() + LATE_US;

    while (atomic_load(&f->n) < n && fart_keyer_now_us() < until)
        sleep_us(1000);
}

static void start(struct fart_keyer *k, struct fake *f, uint32_t max_ms)
{
    struct fart_keyer_config c = {
        .ctl = &f->base, .key_lead_us = 5000, .tail_us = 3000,
        .rx_guard_us = 4000, .max_ms = max_ms, .fail = fake_fail, .user = f,
    };
    *f = (struct fake){ .base = { &fake_ops } };
    CHECK(fart_keyer_start(k, &c) == 0, "start");
}

static void test_burst(void)
{
    struct fart_keyer k;
    struct fake f;
    start(&k, &f, 1500);

    int64_t t0 = fart_keyer_now_us(), first = t0 + 20000, last = t0 + 50000;
    fart_keyer_key(&k, t0, first);
    CHECK(fart_keyer_state(&k) == FART_KEYER_ON, "on");
    CHECK(!fart_keyer_muted(&k), "not muted before the key time");
    CHECK(fart_keyer_rf_busy(&k), "transmit state asked for");
    loop(&k, first, 0);
    wait_calls(&f, 1);
    CHECK(atomic_load(&f.n) == 1 && f.tx[0], "keyed once");
    CHECK(f.t[0] >= first - 5000 && f.t[0] < first - 5000 + LATE_US,
          "key %lld us before the first sample",
          (long long)(first - f.t[0]));
    CHECK(fart_keyer_muted(&k), "muted from the key time");

    fart_keyer_unkey(&k, fart_keyer_now_us(), last);
    CHECK(fart_keyer_state(&k) == FART_KEYER_TAIL, "tail");
    int ev = loop(&k, last + 3000 + LATE_US, 30000);
    CHECK(ev == FART_KEYER_DONE, "done");
    CHECK(fart_keyer_now_us() >= last + 3000, "done after the tail");
    /* the receive state and the guard time */
    loop(&k, fart_keyer_now_us() + 3000, 30000);
    for (int i = 0; i < 300 && fart_keyer_muted(&k); i++) {
        fart_keyer_poll(&k, fart_keyer_now_us(), 1000, 30000);
        sleep_us(1000);
    }
    CHECK(atomic_load(&f.n) == 2 && !f.tx[1], "unkeyed once");
    CHECK(f.t[1] >= last + 3000, "unkey %lld us after the last sample",
          (long long)(f.t[1] - last));
    CHECK(!fart_keyer_muted(&k), "receiver back");
    CHECK(fart_keyer_now_us() >= f.t[1] + 4000, "after the guard time");
    CHECK(!fart_keyer_rf_busy(&k), "receive state");
    struct fart_keyer_stats st;
    fart_keyer_get_stats(&k, &st);
    CHECK(st.key_max_us < LATE_US && st.unkey_max_us < LATE_US, "stats");
    fart_keyer_stop(&k);
}

/* The whole burst is handed over before its key time: the unkey must not
 * replace the key that was not carried out yet. */
static void test_short(void)
{
    struct fart_keyer k;
    struct fake f;
    start(&k, &f, 1500);

    int64_t t0 = fart_keyer_now_us(), first = t0 + 20000, last = t0 + 30000;
    fart_keyer_key(&k, t0, first);
    fart_keyer_unkey(&k, t0, last);
    CHECK(fart_keyer_rf_busy(&k), "transmit state owed");
    CHECK(loop(&k, last + 3000 + LATE_US, 10000) == FART_KEYER_DONE, "done");
    wait_calls(&f, 2);
    CHECK(atomic_load(&f.n) == 2 && f.tx[0] && !f.tx[1],
          "keyed and unkeyed: %d", atomic_load(&f.n));
    CHECK(f.t[0] >= first - 5000, "key %lld us before the first sample",
          (long long)(first - f.t[0]));
    CHECK(f.t[1] >= last + 3000, "unkey %lld us after the last sample",
          (long long)(f.t[1] - last));
    fart_keyer_stop(&k);
}

static void test_join(void)
{
    struct fart_keyer k;
    struct fake f;
    start(&k, &f, 1500);
    int64_t t0 = fart_keyer_now_us();
    fart_keyer_key(&k, t0, t0);           /* at once */
    loop(&k, t0 + 10000, 0);
    fart_keyer_unkey(&k, fart_keyer_now_us(), fart_keyer_now_us() + 50000);
    loop(&k, fart_keyer_now_us() + 10000, 0);
    CHECK(fart_keyer_state(&k) == FART_KEYER_TAIL, "tail");
    /* a new burst before the receive state */
    fart_keyer_key(&k, fart_keyer_now_us(), fart_keyer_now_us() + 100000);
    CHECK(fart_keyer_state(&k) == FART_KEYER_ON, "joined");
    loop(&k, fart_keyer_now_us() + 100000, 0);
    CHECK(atomic_load(&f.n) == 1, "keyed once over both bursts: %d",
          atomic_load(&f.n));
    fart_keyer_stop(&k);
    CHECK(atomic_load(&f.n) == 2 && !f.tx[1], "receive state at the stop");
}

static void test_limit(void)
{
    struct fart_keyer k;
    struct fake f;
    start(&k, &f, 20);
    int64_t t0 = fart_keyer_now_us();
    fart_keyer_key(&k, t0, t0);
    /* keyed before the limit: a receive state at once drops a key that
     * was not carried out */
    wait_calls(&f, 1);
    int ev = loop(&k, t0 + 20000 + LATE_US, 0);
    CHECK(ev == FART_KEYER_LIMIT, "limit");
    CHECK(fart_keyer_now_us() - t0 > 20000, "not before 20 ms");
    CHECK(fart_keyer_state(&k) == FART_KEYER_IDLE, "idle");
    loop(&k, fart_keyer_now_us() + 20000, 0);
    CHECK(atomic_load(&f.n) == 2 && !f.tx[1], "receive state");
    fart_keyer_stop(&k);
}

static void test_refuse(void)
{
    struct fart_keyer k;
    struct fake f;
    start(&k, &f, 1500);
    atomic_store(&f.refuse, true);
    int64_t t0 = fart_keyer_now_us();
    fart_keyer_key(&k, t0, t0);
    for (int i = 0; i < 200 && !atomic_load(&f.fails); i++)
        sleep_us(1000);
    CHECK(atomic_load(&f.fails) == 1, "fail called");
    CHECK(atomic_load(&f.n) == 2 && !f.tx[1], "receive state after a refusal");
    CHECK(!fart_keyer_rf_busy(&k), "not keyed");
    fart_keyer_stop(&k);
}

/* An observed burst: its request in place of set_tx(true), the answer to
 * the "rx" after it, and a burst that joins a tail is not observed. */
static void test_observe(void)
{
    const struct fart_radio_obs txdc = { .kind = FART_RADIO_OBS_TXDC, .lo_steps = 512 };
    const struct fart_radio_obs boot = { .kind = FART_RADIO_OBS_BOOT, .lo_steps = 512 };
    const struct fart_radio_obs temp = { .kind = FART_RADIO_OBS_TEMP };
    struct fart_keyer k;
    struct fake f;
    char reply[64];

    start(&k, &f, 1500);
    CHECK(fart_keyer_observe(&k, NULL) == 0, "the owner takes requests");
    CHECK(fart_keyer_obs_take(&k, reply, sizeof(reply)) == 0, "nothing to take");
    CHECK(fart_keyer_observe(&k, &txdc) == 0, "observe");
    int64_t t0 = fart_keyer_now_us();
    fart_keyer_key(&k, t0, t0);
    loop(&k, t0 + 10000, 0);
    fart_keyer_unkey(&k, fart_keyer_now_us(), fart_keyer_now_us());
    wait_calls(&f, 2);
    loop(&k, fart_keyer_now_us() + 10000, 0);
    CHECK(!strcmp(f.req[0], "tx observe 512") && !strcmp(f.req[1], "rx") && f.tx[0] &&
          !f.tx[1], "observed: \"%s\", \"%s\"", f.req[0], f.req[1]);
    CHECK(fart_keyer_obs_take(&k, reply, sizeof(reply)) == 1 &&
          !strcmp(reply, "pa=1 err=-"), "the answer to rx: %s", reply);
    CHECK(fart_keyer_obs_take(&k, reply, sizeof(reply)) == 0, "taken once");

    /* the next burst is a plain one */
    fart_keyer_key(&k, fart_keyer_now_us(), fart_keyer_now_us());
    loop(&k, fart_keyer_now_us() + 10000, 0);
    CHECK(atomic_load(&f.n) == 3 && !f.req[2][0], "a plain tx");

    /* the die temperature, and a bootstrap shot that joins the tail of
     * this burst: not observed */
    CHECK(fart_keyer_observe(&k, &temp) == 0, "observe temp");
    fart_keyer_unkey(&k, fart_keyer_now_us(), fart_keyer_now_us() + 50000);
    loop(&k, fart_keyer_now_us() + 10000, 0);
    CHECK(fart_keyer_state(&k) == FART_KEYER_TAIL, "tail");
    CHECK(fart_keyer_observe(&k, &boot) == 0, "observe boot");
    fart_keyer_key(&k, fart_keyer_now_us(), fart_keyer_now_us());
    CHECK(fart_keyer_obs_take(&k, reply, sizeof(reply)) == 1 &&
          !strcmp(reply, "pa=0 err=join"), "a joining burst: %s", reply);
    fart_keyer_unkey(&k, fart_keyer_now_us(), fart_keyer_now_us());
    wait_calls(&f, 4);
    loop(&k, fart_keyer_now_us() + 10000, 0);
    CHECK(atomic_load(&f.n) == 4 && !f.req[3][0], "plain rx (%d)", atomic_load(&f.n));

    /* a cancelled observation: the next burst is a plain one, not a
     * bootstrap burst with the PA held off */
    CHECK(fart_keyer_observe(&k, &boot) == 0, "observe boot");
    fart_keyer_obs_cancel(&k);
    fart_keyer_key(&k, fart_keyer_now_us(), fart_keyer_now_us());
    wait_calls(&f, 5);
    fart_keyer_unkey(&k, fart_keyer_now_us(), fart_keyer_now_us());
    wait_calls(&f, 6);
    loop(&k, fart_keyer_now_us() + 10000, 0);
    CHECK(atomic_load(&f.n) == 6 && !f.req[4][0] && !f.req[5][0] && f.tx[4] && !f.tx[5],
          "after a cancel: plain tx and rx (\"%s\", \"%s\")", f.req[4], f.req[5]);
    CHECK(fart_keyer_obs_take(&k, reply, sizeof(reply)) == 0, "no answer after a cancel");

    /* a cancel while the observed burst is on air: the "rx" after it goes
     * to the helper all the same, and its answer is not kept */
    CHECK(fart_keyer_observe(&k, &txdc) == 0, "observe");
    fart_keyer_key(&k, fart_keyer_now_us(), fart_keyer_now_us());
    wait_calls(&f, 7);
    fart_keyer_obs_cancel(&k);
    fart_keyer_unkey(&k, fart_keyer_now_us(), fart_keyer_now_us());
    wait_calls(&f, 8);
    loop(&k, fart_keyer_now_us() + 10000, 0);
    CHECK(atomic_load(&f.n) == 8 && !strcmp(f.req[6], "tx observe 512") && !f.tx[7],
          "observed key, then rx (\"%s\")", f.req[6]);
    CHECK(fart_keyer_obs_take(&k, reply, sizeof(reply)) == 0,
          "no answer of a cancelled observation");
    fart_keyer_stop(&k);

    /* an owner without requests */
    start(&k, &f, 1500);
    f.base.ops = &plain_ops;
    errno = 0;
    CHECK(fart_keyer_observe(&k, &txdc) == -1 && errno == ENOTSUP, "no requests: ENOTSUP");
    fart_keyer_stop(&k);
}

int main(void)
{
    test_burst();
    test_short();
    test_join();
    test_limit();
    test_refuse();
    test_observe();
    if (failures)
        fprintf(stderr, "%d failure(s)\n", failures);
    else
        printf("keying: all checks passed\n");
    return failures ? 1 : 0;
}
