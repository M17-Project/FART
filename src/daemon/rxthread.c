/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Receive worker of the linear profiles as a thread, see rxthread.h. */
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stdlib.h>

#include "rxthread.h"

struct fd_rxthread {
    pthread_t id;
    pthread_mutex_t lock;      /* guards put, run and quit */
    pthread_cond_t work, idle;
    unsigned put, run;         /* jobs posted and finished */
    bool quit, prio_set;
    fart_phy_t *phy;
};

static void *thread_main(void *arg)
{
    struct fd_rxthread *t = arg;

    pthread_mutex_lock(&t->lock);
    for (;;) {
        while (t->run == t->put && !t->quit)
            pthread_cond_wait(&t->work, &t->lock);
        if (t->run == t->put)
            break;
        unsigned n = t->run;
        pthread_mutex_unlock(&t->lock);
        fart_phy_linear_rx_job(t->phy, n);
        pthread_mutex_lock(&t->lock);
        t->run++;
        pthread_cond_signal(&t->idle);
    }
    pthread_mutex_unlock(&t->lock);
    return NULL;
}

/* One below the priority of the caller, if that one is a real-time
 * thread: the samples go first. */
static void set_prio(struct fd_rxthread *t)
{
    struct sched_param sp;
    int pol;

    t->prio_set = true;
    if (pthread_getschedparam(pthread_self(), &pol, &sp) != 0 ||
        (pol != SCHED_FIFO && pol != SCHED_RR))
        return;
    if (sp.sched_priority > sched_get_priority_min(pol))
        sp.sched_priority--;
    (void)pthread_setschedparam(t->id, pol, &sp);
}

static void post(void *ctx, unsigned n)
{
    struct fd_rxthread *t = ctx;

    if (!t->prio_set)
        set_prio(t);
    pthread_mutex_lock(&t->lock);
    t->put = n;
    pthread_cond_signal(&t->work);
    pthread_mutex_unlock(&t->lock);
}

static unsigned done(void *ctx, unsigned n)
{
    struct fd_rxthread *t = ctx;
    unsigned run;

    pthread_mutex_lock(&t->lock);
    while ((int)(n - t->run) > 0)
        pthread_cond_wait(&t->idle, &t->lock);
    run = t->run;
    pthread_mutex_unlock(&t->lock);
    return run;
}

static void release(struct fd_rxthread *t)
{
    pthread_mutex_destroy(&t->lock);
    pthread_cond_destroy(&t->work);
    pthread_cond_destroy(&t->idle);
    free(t);
}

static void stop(void *ctx)
{
    struct fd_rxthread *t = ctx;

    pthread_mutex_lock(&t->lock);
    t->quit = true;
    pthread_cond_signal(&t->work);
    pthread_mutex_unlock(&t->lock);
    pthread_join(t->id, NULL);
    release(t);
}

int fd_rxthread_start(fart_phy_t *phy)
{
    struct fd_rxthread *t = calloc(1, sizeof(*t));
    struct fart_phy_rx_worker w = { .ctx = t, .post = post, .done = done,
                                    .destroy = stop };

    if (!t)
        return -1;
    t->phy = phy;
    pthread_mutex_init(&t->lock, NULL);
    pthread_cond_init(&t->work, NULL);
    pthread_cond_init(&t->idle, NULL);
    if (pthread_create(&t->id, NULL, thread_main, t) != 0) {
        release(t);
        return -1;
    }
    if (fart_phy_linear_set_rx_worker(phy, &w) != 0) {
        stop(t);
        return -1;
    }
    return 0;
}
