/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Start time of the bursts of an aggregate in the ALSA backend
 * (src/radio/alsa_sched.h), on a model of its TX queue: the station
 * thread puts zeros, the burst and the filter tail into the queue, and
 * the I/O thread takes one period of frames in each loop. Runs without
 * libasound and without hardware.
 *
 * The LinHT showed the bug that this test reproduces: the 16 short
 * bursts of an aggregate, 63 samples apart, reached the air 0.4 ms later
 * each than the station planned them, because the zeros of the cushion
 * went in behind the end of the previous burst that was still in the
 * queue. The MAC then started its BLOCK_ACK timeout 6.4 ms too early.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "alsa_sched.h"

static int failures;

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
    failures++; } } while (0)

/* The LinHT set-up of the measurement (profile 11, 250 kS/s). */
#define RATE     250000u     /* radio rate, frames/s: 4 us per frame     */
#define US_PER_F 4
#define D        1u          /* radio rate / station rate                */
#define L        256u        /* block, station samples                   */
#define BF       (L * D)     /* block, frames: 1.024 ms                  */
#define P        64u         /* ALSA period, frames                      */
#define TAIL     (2u * 10u * D) /* interpolation tail (LA_FIR_M = 10)    */
#define CUSHION  1000        /* tx_cushion_us                            */
#define SHORT_F  961u        /* burst of a 113 byte MPDU, frames         */

#define QCAP     (1u << 16)
#define NB_MAX   32

struct model {
    int tag[QCAP];           /* per frame: burst number, -1 = no start   */
    unsigned head, count;
    int64_t leave_us[NB_MAX];  /* first sample of burst i leaves        */
    int64_t ready_us[NB_MAX];  /* RX block that started burst i ready   */
    int64_t delay_us[NB_MAX];  /* reported to the station               */
};

static void push(struct model *m, int tag, unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        m->tag[(m->head + m->count) % QCAP] = i == 0 ? tag : -1;
        m->count++;
    }
}

/* One loop of the I/O thread at time t (frames): up to P frames leave,
 * one each frame time from t on (the constant delay of the playback
 * buffer is left out). */
static void pop(struct model *m, int64_t t)
{
    for (unsigned i = 0; i < P && m->count; i++) {
        int tag = m->tag[m->head];

        if (tag >= 0)
            m->leave_us[tag] = (t + i) * US_PER_F;
        m->head = (m->head + 1) % QCAP;
        m->count--;
    }
}

/*
 * nb bursts of burst_f frames, one every `every` blocks. The station makes each burst `late_us` after its
 * RX block was ready (late_us[i % nlate]). see_queue = false is the
 * backend before the fix: it did not count the frames in the queue.
 */
static void run(struct model *m, unsigned nb, unsigned burst_f,
                unsigned every, const int64_t *late, unsigned nlate,
                bool see_queue)
{
    unsigned next = 0;           /* next burst                           */
    int64_t start_f = 0;         /* RX block ready time of the next burst */
    int64_t end_f = (int64_t)(nb * every + 8) * BF + 4 * burst_f;

    memset(m, 0, sizeof(*m));
    for (int64_t t = 0; t < end_f; t += P) {
        /* The station pushes in the time between two loops. */
        while (next < nb) {
            int64_t lt = late[next % nlate];
            int64_t tp = start_f * US_PER_F + lt;   /* push, us */
            uint32_t c;

            if (tp >= t * US_PER_F)
                break;
            c = la_burst_cushion(CUSHION, lt, see_queue ? m->count : 0,
                                 RATE, &m->delay_us[next]);
            m->ready_us[next] = start_f * US_PER_F;
            push(m, -1, c);
            push(m, (int)next, burst_f);
            push(m, -1, TAIL);
            next++;
            start_f += (int64_t)every * BF;
        }
        pop(m, t);
    }
}

/* Largest change of (leave - ready - delay) from the first burst on: 0
 * when every burst leaves where the station thinks it does. */
static int64_t slip_us(const struct model *m, unsigned nb)
{
    int64_t ref = m->leave_us[0] - m->ready_us[0] - m->delay_us[0];
    int64_t worst = 0;

    for (unsigned i = 1; i < nb; i++) {
        int64_t d = m->leave_us[i] - m->ready_us[i] - m->delay_us[i] - ref;

        if (d < 0)
            d = -d;
        if (d > worst)
            worst = d;
    }
    return worst;
}

static struct model M;

int main(void)
{
    int64_t delay;
    uint32_t c;

    /* Empty queue: the zeros fill the rest of the cushion, as before. */
    c = la_burst_cushion(CUSHION, 100, 0, RATE, &delay);
    CHECK(c == (CUSHION - 100) / US_PER_F && delay == 0);
    c = la_burst_cushion(CUSHION, 1001, 0, RATE, &delay);
    CHECK(c == 0 && delay == 1);
    c = la_burst_cushion(CUSHION, 3500, 0, RATE, &delay);
    CHECK(c == 0 && delay == 2500);
    /* Frames in the queue are part of the cushion. */
    c = la_burst_cushion(CUSHION, 100, 40, RATE, &delay);
    CHECK(c == (CUSHION - 100) / US_PER_F - 40 && delay == 0);
    /* More frames than the cushion: the burst is late, and says so. */
    c = la_burst_cushion(CUSHION, 100, 300, RATE, &delay);
    CHECK(c == 0 && delay == 300 * US_PER_F - (CUSHION - 100));

    /*
     * Aggregate of 16 short bursts as on the LinHT: 961 frames each, one
     * every 4 blocks, so 63 frames apart. The station makes each one in
     * 0.4 ms. Before the fix, each burst went out cushion - late + burst
     * + tail - 4 blocks = 107 frames (428 us) behind the one before; the
     * receiver measured 109.
     */
    {
        const int64_t late[] = { 400 };
        const int64_t per = CUSHION - 400 +
                            ((int64_t)SHORT_F + TAIL - 4 * (int64_t)BF) * US_PER_F;
        int64_t s_old, s_new;

        run(&M, 16, SHORT_F, 4, late, 1, false);
        s_old = slip_us(&M, 16);
        printf("aggregate, 16 x 961 frames: slip before the fix %lld us "
               "(%lld us per burst)\n", (long long)s_old,
               (long long)(s_old / 15));
        CHECK(s_old >= 15 * per - (int64_t)P * US_PER_F &&
              s_old <= 15 * per + (int64_t)P * US_PER_F);
        CHECK(s_old > 6000);

        run(&M, 16, SHORT_F, 4, late, 1, true);
        s_new = slip_us(&M, 16);
        printf("aggregate, 16 x 961 frames: slip %lld us\n",
               (long long)s_new);
        CHECK(s_new <= US_PER_F);
        for (unsigned i = 0; i < 16; i++)
            CHECK(M.delay_us[i] == 0);
        /* The bursts keep the planned spacing. */
        for (unsigned i = 1; i < 16; i++)
            CHECK(M.leave_us[i] - M.leave_us[i - 1] ==
                  4 * (int64_t)BF * US_PER_F);
    }

    /* The station quick or slow (but within the cushion). */
    {
        const int64_t late[] = { 20, 200, 600, 950 };

        run(&M, 16, SHORT_F, 4, late, 4, true);
        /* The push time against the loop of the I/O thread moves the
         * start by up to one period, as it always did. */
        printf("aggregate, late 20..950 us: slip %lld us\n",
               (long long)slip_us(&M, 16));
        CHECK(slip_us(&M, 16) <= (int64_t)P * US_PER_F + US_PER_F);
    }

    /* Bursts of whole blocks, back to back: the tail of each one is still
     * in the queue when the next one should start. The burst cannot
     * leave in time, but the station learns by how much, so its timers
     * stay right. */
    {
        const int64_t late[] = { 100 };

        run(&M, 8, 4 * BF, 4, late, 1, true);
        printf("bursts without gap: slip %lld us, delay of the last "
               "%lld us\n", (long long)slip_us(&M, 8),
               (long long)M.delay_us[7]);
        CHECK(slip_us(&M, 8) <= US_PER_F);
        CHECK(M.delay_us[1] > 0);
        CHECK(M.delay_us[7] > M.delay_us[1]);
    }

    /* A slow station (late beyond the cushion) behind a queued tail. */
    {
        const int64_t late[] = { 100, 1300 };

        run(&M, 8, SHORT_F, 4, late, 2, true);
        CHECK(slip_us(&M, 8) <= (int64_t)P * US_PER_F + US_PER_F);
        CHECK(M.delay_us[1] >= 300);
    }

    if (failures)
        fprintf(stderr, "%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
