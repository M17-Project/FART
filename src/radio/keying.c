/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Keying of the transmitter: see keying.h. */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "keying.h"

int64_t fart_keyer_now_us(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

static void set_max(uint32_t *last, uint32_t *max, int64_t v)
{
    uint32_t u = v < 0 ? 0 : v > UINT32_MAX ? UINT32_MAX : (uint32_t)v;

    *last = u;
    if (u > *max)
        *max = u;
}

/* A request for the RF path waits: an owed key, or a state other than the
 * current one. Under mu. */
static bool pending(const struct fart_keyer *k)
{
    return k->key_owed || k->want_tx != k->actual_tx;
}

static void *request_thread(void *arg)
{
    struct fart_keyer *k = arg;
    fart_radio_ctl_t *ctl = k->cfg.ctl;

    if (k->cfg.rt_prio > 0) {
        /* A late T/R change cuts the start of a burst. */
        struct sched_param sp = { .sched_priority = k->cfg.rt_prio };

        pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    }
    pthread_mutex_lock(&k->mu);
    for (;;) {
        bool want, obs;
        int64_t t0, t1, t_req;
        char req[32], reply[64];
        int rc = 0;

        while (!k->stop && !pending(k))
            pthread_cond_wait(&k->cv, &k->mu);
        if (!pending(k))
            break;              /* stop, and the RF path is as requested */
        /* An owed key comes before the receive state that follows it. */
        want = k->key_owed || k->want_tx;
        t_req = k->key_owed ? k->t_key_owed : k->t_want;
        /* A request has a time. Wait for it; the request can change or
         * go away in that time. */
        if (!k->stop && fart_keyer_now_us() < t_req) {
            struct timespec ts = {
                .tv_sec = t_req / 1000000,
                .tv_nsec = (t_req % 1000000) * 1000,
            };

            pthread_cond_timedwait(&k->cv, &k->mu, &ts);
            continue;
        }
        /* An observed burst: its request in place of "tx", and the answer
         * to the "rx" after it kept. */
        obs = want ? k->obs_key[0] != '\0' : k->obs_on;
        if (want && obs)
            snprintf(req, sizeof(req), "%s", k->obs_key);
        k->obs_key[0] = '\0';
        pthread_mutex_unlock(&k->mu);

        t0 = fart_keyer_now_us();
        reply[0] = '\0';
        if (ctl && obs)
            rc = ctl->ops->request(ctl, want ? req : "rx", want ? NULL : reply,
                                   sizeof(reply));
        else if (ctl)
            rc = ctl->ops->set_tx(ctl, want);
        t1 = fart_keyer_now_us();
        if (rc != 0 && want) {
            /* The owner refused or is gone: make sure of receive state. */
            ctl->ops->set_tx(ctl, false);
        }

        pthread_mutex_lock(&k->mu);
        if (obs && (!want || rc != 0)) {
            snprintf(k->obs_reply, sizeof(k->obs_reply), "%s",
                     rc == 0 ? reply : want ? "pa=0 err=key" : "pa=0 err=rx");
            k->obs_done = true;
            k->obs_on = false;
        } else if (obs) {
            k->obs_on = true;
        }
        if (want) {
            set_max(&k->st.ctl_tx_us, &k->st.ctl_tx_max_us, t1 - t0);
            set_max(&k->st.key_us, &k->st.key_max_us, t1 - t_req);
            k->key_owed = false;
        } else {
            set_max(&k->st.ctl_rx_us, &k->st.ctl_rx_max_us, t1 - t0);
            set_max(&k->st.unkey_us, &k->st.unkey_max_us, t1 - t_req);
            k->rx_ready_at = t1 + k->cfg.rx_guard_us;
        }
        k->actual_tx = rc == 0 ? want : false;
        if (rc != 0) {
            k->want_tx = false;
            k->rx_ready_at = t1 + k->cfg.rx_guard_us;
            pthread_mutex_unlock(&k->mu);
            if (k->cfg.fail)
                k->cfg.fail(k->cfg.user, EIO);
            pthread_mutex_lock(&k->mu);
        }
    }
    pthread_mutex_unlock(&k->mu);
    return NULL;
}

int fart_keyer_start(struct fart_keyer *k, const struct fart_keyer_config *cfg)
{
    pthread_mutexattr_t ma;
    pthread_condattr_t ca;

    memset(k, 0, sizeof(*k));
    k->cfg = *cfg;
    /* The sample loop has a real-time priority and shares this mutex
     * with the station thread: priority inheritance. */
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_setprotocol(&ma, PTHREAD_PRIO_INHERIT);
    pthread_mutex_init(&k->mu, &ma);
    pthread_mutexattr_destroy(&ma);
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&k->cv, &ca);
    pthread_condattr_destroy(&ca);
    if (pthread_create(&k->th, NULL, request_thread, k) != 0) {
        pthread_cond_destroy(&k->cv);
        pthread_mutex_destroy(&k->mu);
        return EAGAIN;
    }
    k->started = true;
    return 0;
}

void fart_keyer_stop(struct fart_keyer *k)
{
    if (!k->started)
        return;
    pthread_mutex_lock(&k->mu);
    k->want_tx = false;
    k->key_owed = false;
    k->stop = true;
    pthread_cond_signal(&k->cv);
    pthread_mutex_unlock(&k->mu);
    pthread_join(k->th, NULL);
    pthread_cond_destroy(&k->cv);
    pthread_mutex_destroy(&k->mu);
    k->started = false;
}

/* Ask the request thread for transmit or receive state at the time `at`
 * (now or earlier: at once). */
static void rf_request(struct fart_keyer *k, bool tx, int64_t at)
{
    int64_t now = fart_keyer_now_us();

    pthread_mutex_lock(&k->mu);
    if (tx && k->key_owed) {
        /* A burst joins before the owed key was carried out: that key is
         * the request, at its own time. */
        k->key_owed = false;
        k->want_tx = true;
        k->t_want = k->t_key_owed;
        pthread_cond_signal(&k->cv);
    } else if (!tx && k->key_owed && at <= now) {
        /* Receive state at once (time limit, release): the burst is
         * dropped, the owed key with it. */
        k->key_owed = false;
        k->t_want = at;
        pthread_cond_signal(&k->cv);
    } else if (k->want_tx != tx) {
        if (!tx && !k->actual_tx && at > now) {
            /* The transmit state of this burst is not there yet (its key
             * time has not come, or the request thread is late), but the
             * burst stays on air until `at`. Replacing the request would
             * send the whole burst with the transmitter unkeyed: the key
             * is owed and comes first. */
            k->key_owed = true;
            k->t_key_owed = k->t_want;
        }
        k->want_tx = tx;
        k->t_want = at;
        pthread_cond_signal(&k->cv);
    }
    pthread_mutex_unlock(&k->mu);
}

/* The observation of the burst that a key starts: its request for the
 * thread, or "err=join" when the RF path is still in transmit state. The
 * key of every new burst sets obs_key, so that a key that was never
 * carried out leaves nothing for the next one. */
static void obs_claim(struct fart_keyer *k, bool new_burst)
{
    bool pend = atomic_load(&k->obs_pending);

    if (!pend && !new_burst)
        return;
    pthread_mutex_lock(&k->mu);
    k->obs_key[0] = '\0';
    if (pend && new_burst && !k->actual_tx && !k->want_tx) {
        snprintf(k->obs_key, sizeof(k->obs_key), "%s", k->obs_req);
    } else if (pend) {
        snprintf(k->obs_reply, sizeof(k->obs_reply), "pa=0 err=join");
        k->obs_done = true;
    }
    k->obs_req[0] = '\0';
    atomic_store(&k->obs_pending, false);
    pthread_mutex_unlock(&k->mu);
}

void fart_keyer_key(struct fart_keyer *k, int64_t now, int64_t first_us)
{
    obs_claim(k, k->state == FART_KEYER_IDLE);
    if (k->state == FART_KEYER_IDLE) {
        k->t_key = first_us - k->cfg.key_lead_us;
        if (k->t_key < now)
            k->t_key = now;
        if (!k->hold) {
            k->hold_pending = true;
            k->t_hold_at = k->t_key;
        }
        rf_request(k, true, k->t_key);
    } else if (k->state == FART_KEYER_TAIL) {
        rf_request(k, true, now);   /* a new burst joins */
    }
    k->state = FART_KEYER_ON;
}

void fart_keyer_unkey(struct fart_keyer *k, int64_t now, int64_t last_us)
{
    (void)now;
    if (k->state != FART_KEYER_ON)
        return;
    k->t_off = last_us + k->cfg.tail_us;
    rf_request(k, false, k->t_off);
    k->state = FART_KEYER_TAIL;
}

int fart_keyer_poll(struct fart_keyer *k, int64_t now, int64_t period_us,
                    int64_t burst_us)
{
    int ev = FART_KEYER_NONE;
    bool ready;

    if (k->state == FART_KEYER_TAIL && now >= k->t_off) {
        k->state = FART_KEYER_IDLE;
        ev = FART_KEYER_DONE;
    }
    if (k->state != FART_KEYER_IDLE &&
        now - k->t_key > (int64_t)k->cfg.max_ms * 1000) {
        /* Keyed for too long. */
        rf_request(k, false, now);
        k->t_off = now;
        k->state = FART_KEYER_IDLE;
        ev = FART_KEYER_LIMIT;
    }

    /* Mute from the key time. The samples of the next loop are up to one
     * period older than its `now`. */
    if (k->hold_pending && now + period_us >= k->t_hold_at) {
        k->hold_pending = false;
        k->hold = true;
        k->t_hold = now;
    }
    if (k->hold && k->state == FART_KEYER_IDLE) {
        /* Real RX samples again when the RF path is back + guard. */
        pthread_mutex_lock(&k->mu);
        ready = !k->want_tx && !k->actual_tx && !k->key_owed &&
                now >= k->rx_ready_at;
        if (ready)
            set_max(&k->st.blank_us, &k->st.blank_max_us,
                    now - k->t_hold - burst_us);
        pthread_mutex_unlock(&k->mu);
        if (ready)
            k->hold = false;
    }
    return ev;
}

void fart_keyer_restart(struct fart_keyer *k)
{
    k->hold = k->hold_pending = false;
    k->state = FART_KEYER_IDLE;
    pthread_mutex_lock(&k->mu);
    k->obs_req[0] = '\0';
    atomic_store(&k->obs_pending, false);
    pthread_mutex_unlock(&k->mu);
}

int fart_keyer_observe(struct fart_keyer *k, const struct fart_radio_obs *o)
{
    fart_radio_ctl_t *ctl = k->cfg.ctl;
    char req[32];

    if (!ctl || !ctl->ops->request) {
        errno = ENOTSUP;
        return -1;
    }
    if (!o)
        return 0;
    if (o->kind == FART_RADIO_OBS_TEMP)
        snprintf(req, sizeof(req), "tx observe temp");
    else
        snprintf(req, sizeof(req), "tx observe %s%u",
                 o->kind == FART_RADIO_OBS_BOOT ? "boot " : "", o->lo_steps);
    pthread_mutex_lock(&k->mu);
    snprintf(k->obs_req, sizeof(k->obs_req), "%s", req);
    k->obs_done = false;
    atomic_store(&k->obs_pending, true);
    pthread_mutex_unlock(&k->mu);
    return 0;
}

int fart_keyer_obs_take(struct fart_keyer *k, char *reply, size_t cap)
{
    int got;

    pthread_mutex_lock(&k->mu);
    got = k->obs_done;
    if (got) {
        snprintf(reply, cap, "%s", k->obs_reply);
        k->obs_done = false;
    }
    pthread_mutex_unlock(&k->mu);
    return got;
}

void fart_keyer_obs_cancel(struct fart_keyer *k)
{
    pthread_mutex_lock(&k->mu);
    k->obs_req[0] = '\0';
    atomic_store(&k->obs_pending, false);
    /* the "rx" after a burst still on air goes as a plain one: the helper
     * restores its receiver all the same, and its answer cannot reach a
     * later observation */
    k->obs_on = false;
    k->obs_done = false;
    pthread_mutex_unlock(&k->mu);
}

void fart_keyer_release(struct fart_keyer *k)
{
    rf_request(k, false, 0);
}

bool fart_keyer_rf_busy(struct fart_keyer *k)
{
    bool b;

    pthread_mutex_lock(&k->mu);
    b = k->want_tx || k->actual_tx || k->key_owed;
    pthread_mutex_unlock(&k->mu);
    return b;
}

void fart_keyer_get_stats(struct fart_keyer *k, struct fart_keyer_stats *st)
{
    pthread_mutex_lock(&k->mu);
    *st = k->st;
    pthread_mutex_unlock(&k->mu);
}
