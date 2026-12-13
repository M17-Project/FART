/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Keying of the transmitter: when a backend that streams samples asks the
 * owner of the RF path (fart_radio_ctl) for transmit and receive state,
 * relative to the time its first and last sample of a burst leave for
 * the antenna, and how long the receiver is muted around it. Every
 * backend with a real transceiver uses it: the ALSA backend knows those
 * times from the level of its playback buffer, a backend whose front end
 * runs on a coprocessor from the coprocessor.
 *
 * The rules:
 *
 *   key       transmit state key_lead_us before the first sample leaves
 *             (at once if that time is past). The receiver is muted from
 *             then on. The transmitter is not keyed earlier, because a
 *             keyed SX1255 without samples sends its carrier leakage.
 *   unkey     receive state tail_us after the last sample left. A key
 *             that was not carried out yet (its time has not come, or
 *             the request thread is late) is carried out first.
 *   guard     the receiver stays muted rx_guard_us after the RF path is
 *             back in receive state.
 *   join      a burst that starts before the receive state joins the
 *             running transmission: transmit state again at once.
 *   limit     keyed longer than max_ms: receive state at once, and the
 *             backend drops the rest of the burst.
 *   failure   when set_tx() fails, receive state is asked for once more
 *             and fail() tells the backend.
 *   observe   a burst marked with fart_keyer_observe() is keyed with the
 *             request of its observation ("tx observe ...", see
 *             fart_radio_observe()) in place of set_tx(true), and the
 *             answer to the "rx" after it is kept for
 *             fart_keyer_obs_take(). A burst that joins one in its tail
 *             is not observed: its answer is "err=join".
 *
 * The requests to the RF path owner run in a thread of the keyer (with
 * SCHED_FIFO at rt_prio, if rt_prio > 0), so that a slow answer never
 * stops the sample loop. Times are CLOCK_MONOTONIC in microseconds.
 * fart_keyer_key(), _unkey(), _poll(), _restart() and _muted() belong to
 * the sample loop of the backend (one thread); _rf_busy(), _get_stats()
 * and _release() may be called from any thread.
 */
#ifndef FART_RADIO_KEYING_H
#define FART_RADIO_KEYING_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "fart/radio.h"

struct fart_keyer_config {
    fart_radio_ctl_t *ctl;     /* owner of the RF path; NULL: none       */
    int      rt_prio;          /* SCHED_FIFO of the request thread, 0 off */
    uint32_t key_lead_us;
    uint32_t tail_us;
    uint32_t rx_guard_us;
    uint32_t max_ms;
    /* set_tx() failed: the RF path was asked for receive state. Called
     * from the request thread, without a lock of the keyer. */
    void   (*fail)(void *user, int err);
    void    *user;
};

/* Last and worst values, microseconds; 0 = not measured yet. */
struct fart_keyer_stats {
    uint32_t ctl_tx_us, ctl_tx_max_us;   /* set_tx(true) duration        */
    uint32_t ctl_rx_us, ctl_rx_max_us;   /* set_tx(false) duration       */
    uint32_t key_us, key_max_us;         /* planned key time -> RF path in
                                            transmit state               */
    uint32_t unkey_us, unkey_max_us;     /* planned unkey time -> RF path
                                            in receive state             */
    uint32_t blank_us, blank_max_us;     /* RX muted for one burst, beyond
                                            the burst itself             */
};

enum fart_keyer_state {
    FART_KEYER_IDLE = 0,       /* no burst                               */
    FART_KEYER_ON   = 1,       /* a burst is keyed or about to be        */
    FART_KEYER_TAIL = 2,       /* the last sample is out, unkey asked for */
};

enum fart_keyer_event {
    FART_KEYER_NONE  = 0,
    FART_KEYER_DONE  = 1,      /* the tail ended: the burst is complete   */
    FART_KEYER_LIMIT = 2,      /* keyed longer than max_ms: receive state
                                  was asked for, drop the rest            */
};

struct fart_keyer {
    struct fart_keyer_config cfg;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_t th;
    bool started;
    /* --- under mu --- */
    bool want_tx, actual_tx;   /* RF path: requested and current state   */
    bool stop;
    int64_t t_want;            /* time the request must be carried out   */
    bool key_owed;             /* an unkey came before the key was carried
                                  out: transmit state first, then want_tx */
    int64_t t_key_owed;        /* the key time of that key               */
    int64_t rx_ready_at;       /* RF path back in receive + guard        */
    char obs_req[32];          /* the request of the next key, "" = none */
    char obs_key[32];          /* ... taken by the key, for the thread    */
    bool obs_on;               /* the RF path is in an observed transmit
                                  state                                  */
    bool obs_done;             /* obs_reply holds the answer             */
    char obs_reply[64];
    struct fart_keyer_stats st;
    /* --- sample loop only --- */
    int state;                 /* enum fart_keyer_state                  */
    int64_t t_key;             /* the burst was keyed                    */
    int64_t t_off;             /* FART_KEYER_TAIL: the unkey time        */
    bool hold;                 /* the receiver is muted                  */
    bool hold_pending;         /* mute at t_hold_at                      */
    int64_t t_hold_at;
    int64_t t_hold;            /* muted since                            */
    atomic_bool obs_pending;   /* obs_req is set (read without mu)       */
};

/* CLOCK_MONOTONIC, microseconds. */
int64_t fart_keyer_now_us(void);

/* Start the request thread. 0, or an errno value. */
int fart_keyer_start(struct fart_keyer *k, const struct fart_keyer_config *cfg);
/* Receive state, then the thread ends. k may be started again after. */
void fart_keyer_stop(struct fart_keyer *k);

/* A burst whose first sample leaves at first_us. In FART_KEYER_TAIL the
 * burst joins the running transmission. */
void fart_keyer_key(struct fart_keyer *k, int64_t now, int64_t first_us);
/* The last sample of the burst leaves at last_us. */
void fart_keyer_unkey(struct fart_keyer *k, int64_t now, int64_t last_us);
/*
 * Once per loop of the sample loop, after key() or unkey(): the end of
 * the tail, the time limit and the mute. period_us: the samples of the
 * next loop are up to this much older than now. burst_us: the air time of
 * the samples of the burst so far (for the blank statistics). Returns an
 * enum fart_keyer_event.
 */
int fart_keyer_poll(struct fart_keyer *k, int64_t now, int64_t period_us,
                    int64_t burst_us);
/* A new stream (RX sleep): no burst, the receiver not muted. */
void fart_keyer_restart(struct fart_keyer *k);
/* Receive state at once, without a time (the end of the sample loop). */
void fart_keyer_release(struct fart_keyer *k);

static inline bool fart_keyer_muted(const struct fart_keyer *k)
{
    return k->hold;
}
static inline int fart_keyer_state(const struct fart_keyer *k)
{
    return k->state;
}
/* The next burst is observed (fart_radio_observe()): 0, or -1 with errno
 * ENOTSUP when the owner of the RF path takes no requests. o NULL asks
 * only whether it could. Any thread. */
int fart_keyer_observe(struct fart_keyer *k, const struct fart_radio_obs *o);
/* 1 with the answer to the "rx" after the observed burst in reply, 0
 * while it has not come. Any thread. */
int fart_keyer_obs_take(struct fart_keyer *k, char *reply, size_t cap);
/* The observation is given up (fart_radio_obs_cancel()): a request that
 * no key has taken goes away, and the answer of an observed burst still
 * on air is not kept. Any thread. */
void fart_keyer_obs_cancel(struct fart_keyer *k);
/* The RF path is in transmit state or asked for it. */
bool fart_keyer_rf_busy(struct fart_keyer *k);
void fart_keyer_get_stats(struct fart_keyer *k, struct fart_keyer_stats *st);

#endif /* FART_RADIO_KEYING_H */
