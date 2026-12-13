/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The observation of an own burst as the firmware runs it (m33_obs.c):
 * synthetic bursts of the loop-back (lib/otxcal/tests/synth.c) at the
 * radio rate of the M33, handed over as int32 frames in the pieces of the
 * TX tick and of the intake, then the delay search and the estimate in
 * the slices of the receiver. The result must match the true residual and
 * delay, with and without the swapped signs of Q, the mean of a constant
 * Q (the die temperature) must come out, and every way an observation
 * ends without an estimate must give its status.
 */
#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fart/fe_proto.h"
#include "fart/radio.h"
#include "m33_obs.h"
#include "synth.h"

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: ", \
    __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#define RATE  125000.0
#define LO_HZ 15625.0   /* 512 steps of the LO at 62.5 kS/s */
#define LEVEL 0.4f      /* of txcond */
#define F0    100000u   /* first frame of the burst on the TX ring */
#define TX_PIECE 16u    /* frames of one TX tick at 8 kHz */
#define RX_PIECE 64u    /* frames of one intake */

static struct m33_obs obs;  /* 17 KiB: not on the stack */

static double db20(double v)
{
    return 20.0 * log10(v + 1e-30);
}

static int32_t q31(double v)
{
    v *= 2147483648.0;
    if (v > 2147483647.0)
        return INT32_MAX;
    if (v < -2147483648.0)
        return INT32_MIN;
    return (int32_t)lrint(v);
}

static void config(struct otx_config *c, const struct syn *p)
{
    syn_config(p, c);
    c->lag_min = -16;
    c->lag_max = 112;
    c->skip = 64;
    c->n_max = M33_OBS_TX_MAX;
}

static void bursts(struct syn *p, uint64_t seed, size_t n)
{
    syn_defaults(p);
    p->fs = RATE;
    p->lo_hz = LO_HZ;
    p->n = n;
    p->delay = 40.3;
    p->lead = 100;
    p->tail = 20;
    p->extra = 200;
    p->bw = 0.4;
    p->seed = seed;
}

/* The frames of a burst through m33_obs as the firmware hands them over:
 * the TX tick writes TX_PIECE frames ahead, the intake takes RX_PIECE
 * frames once they are in. A gap of `gap` RX frames after frame
 * gap_at (none for gap 0), a cut after cut_at TX frames (none for 0). */
static void feed(const struct syn_out *o, bool tx_conj, bool rx_conj, uint32_t gap_at,
                 uint32_t gap, uint32_t cut_at)
{
    static int32_t txf[2u * TX_PIECE], rxf[2u * RX_PIECE];
    const double qt = tx_conj ? -1.0 : 1.0, qr = rx_conj ? -1.0 : 1.0;
    const uint64_t rx0 = F0 - 200u;   /* the intake runs before the burst */
    uint64_t ft = F0, fr = rx0;
    bool ended = false;

    m33_obs_place(&obs, F0);
    while (fr < F0 + o->nrx) {
        if (!ended && (ft < F0 + o->ntx)) {
            uint32_t n = (uint32_t)(F0 + o->ntx - ft);
            if (n > TX_PIECE)
                n = TX_PIECE;
            for (uint32_t i = 0; i < n; i++) {
                const otx_c32 v = o->tx[ft - F0 + i];
                txf[2 * i] = q31((double)v.re * LEVEL);
                txf[2 * i + 1] = q31(qt * (double)v.im * LEVEL);
            }
            m33_obs_tx(&obs, ft, txf, n);
            ft += n;
            if (cut_at && ft - F0 >= cut_at) {
                m33_obs_end(&obs, true);
                ended = true;
            } else if (ft == F0 + o->ntx) {
                m33_obs_end(&obs, false);
                ended = true;
            }
        }
        /* the RX frames up to the TX frames written, as SAI1 runs both */
        while (fr + RX_PIECE <= ft || (ended && fr < F0 + o->nrx)) {
            for (uint32_t i = 0; i < RX_PIECE; i++) {
                const uint64_t k = fr + i;
                otx_c32 v = { 0, 0 };
                if (k >= F0 && k - F0 < o->nrx)
                    v = o->rx[k - F0];
                rxf[2 * i] = q31((double)v.re);
                rxf[2 * i + 1] = q31(qr * (double)v.im);
            }
            if (!(gap && fr >= gap_at && fr < gap_at + gap))
                m33_obs_rx(&obs, fr, rxf, RX_PIECE);
            fr += RX_PIECE;
            if (obs.state != M33_OBS_CAPTURE)
                return;
        }
    }
}

/* m33_obs_work() until the result: the calls it took */
static unsigned work(void)
{
    unsigned calls = 0;
    while (m33_obs_work(&obs, 8, 128) == M33_OBS_MORE && calls < 10000)
        calls++;
    return calls;
}

static void test_estimate(void)
{
    for (int conj = 0; conj < 2; conj++) {
        for (uint64_t seed = 1; seed <= 4; seed++) {
            struct syn p;
            struct syn_out o;
            struct otx_config c;
            struct fart_fe_obs_rec rec;
            uint64_t fs;

            bursts(&p, seed, 1500);
            const otx_c32 pair = { (float)creal(p.pair), (float)cimag(p.pair) };
            if (syn_make(&p, &o) != 0)
                exit(1);
            config(&c, &p);
            m33_obs_setup(&obs, LEVEL, conj, conj);
            m33_obs_request(&obs, FART_RADIO_OBS_TXDC, &c, pair);
            m33_obs_begin(&obs, 40u + (uint32_t)seed);
            CHECK(obs.state == M33_OBS_BOUND, "bound: %u", obs.state);
            feed(&o, conj, conj, 0, 0, 0);
            CHECK(obs.state == M33_OBS_READY, "seed %llu: state %u after the frames",
                  (unsigned long long)seed, obs.state);
            const unsigned calls = work();
            m33_obs_take(&obs, &rec, &fs);
            const double complex r = rec.v.txdc.residual_i + I * rec.v.txdc.residual_q;
            /* the error on the air, in TX full scale: -70 dBFS, as the
             * float build of otxcal against its double build */
            const double err = cabs(r - o.r);
            CHECK(rec.status == FART_FE_OBS_DONE && rec.kind == FART_RADIO_OBS_TXDC &&
                  rec.burst == 40u + seed && fs == F0 && rec.n > 900 &&
                  obs.state == M33_OBS_IDLE,
                  "seed %llu: status %u burst %u start %llu n %u", (unsigned long long)seed,
                  rec.status, rec.burst, (unsigned long long)fs, rec.n);
            CHECK(rec.flags == 0 && abs(rec.lag - 40) <= 1 && db20(err) < -70.0,
                  "seed %llu conj %d: flags %#x lag %d (40.3), residual %.1f dB off by %.1f dB",
                  (unsigned long long)seed, conj, rec.flags, (int)rec.lag, db20(cabs(o.r)),
                  db20(err));
            CHECK(rec.peak > 0.0f && rec.peak < 0.1f, "peak %g", (double)rec.peak);
            CHECK(calls > 10 && calls < 100, "%u slices", calls);
            if (seed == 1 && !conj)
                printf("m33_obs: lag %d, residual %.1f dB, off by %.1f dB, EVM %.1f dB, "
                       "%u slices\n", (int)rec.lag, db20(cabs(o.r)), db20(cabs(r - o.r)),
                       10.0 * log10((double)rec.v.txdc.evm), calls);
            syn_free(&o);
        }
    }
}

static uint8_t fail_case(size_t n, uint32_t gap_at, uint32_t gap, uint32_t cut_at,
                         int span)
{
    struct syn p;
    struct syn_out o;
    struct otx_config c;
    struct fart_fe_obs_rec rec;
    uint64_t fs;

    bursts(&p, 9, n);
    if (syn_make(&p, &o) != 0)
        exit(1);
    config(&c, &p);
    if (span)
        c.lag_max = c.lag_min + span;
    m33_obs_setup(&obs, LEVEL, false, false);
    m33_obs_request(&obs, FART_RADIO_OBS_TXDC, &c, (otx_c32){ 0, 0 });
    m33_obs_begin(&obs, 3);
    if (obs.state == M33_OBS_BOUND)
        feed(&o, false, false, gap_at, gap, cut_at);
    syn_free(&o);
    if (m33_obs_work(&obs, 8, 128) != M33_OBS_RESULT) {
        fprintf(stderr, "state %u nrx %u ntx %u\n", obs.state, obs.nrx, obs.ntx);
        return 0xff;
    }
    m33_obs_take(&obs, &rec, &fs);
    CHECK(rec.burst == 3 && rec.v.txdc.residual_i == 0.0f && obs.state == M33_OBS_IDLE,
          "a failed observation: burst %u, no result", rec.burst);
    return rec.status;
}

static void test_failures(void)
{
    uint8_t st;

    st = fail_case(1500, 0, 0, 512, 0);
    CHECK(st == FART_FE_OBS_CUT, "cut burst: status %u", st);
    st = fail_case(1500, F0 + 256u, 64, 0, 0);
    CHECK(st == FART_FE_OBS_GAP, "frames missed by the intake: status %u", st);
    st = fail_case(70, 0, 0, 0, 0);
    CHECK(st == FART_FE_OBS_SHORT, "short burst: status %u", st);
    st = fail_case(1500, 0, 0, 0, 200);
    CHECK(st == FART_FE_OBS_CONFIG, "window too wide: status %u", st);
    st = fail_case(1500, 0, 0, 0, 1);
    CHECK(st == FART_FE_OBS_CONFIG, "window too narrow: status %u", st);

    /* a burst without a request is not observed */
    m33_obs_setup(&obs, LEVEL, false, false);
    m33_obs_begin(&obs, 5);
    CHECK(obs.state == M33_OBS_IDLE && m33_obs_work(&obs, 8, 128) == M33_OBS_NONE,
          "no request: state %u", obs.state);

    /* a burst that ends before its first frame was placed */
    struct otx_config c;
    struct syn p;
    bursts(&p, 1, 1500);
    config(&c, &p);
    m33_obs_request(&obs, FART_RADIO_OBS_TXDC, &c, (otx_c32){ 0, 0 });
    m33_obs_begin(&obs, 6);
    m33_obs_end(&obs, true);
    CHECK(obs.state == M33_OBS_FAIL && obs.status == FART_FE_OBS_CUT,
          "cut before its place: state %u status %u", obs.state, obs.status);

    /* a request while the last observation is not taken: dropped, and
     * not kept for a later burst */
    m33_obs_request(&obs, FART_RADIO_OBS_TXDC, &c, (otx_c32){ 0, 0 });
    m33_obs_begin(&obs, 7);
    CHECK(obs.burst == 6 && obs.state == M33_OBS_FAIL && !obs.req,
          "the last one stays: burst %u, state %u", obs.burst, obs.state);
}

/* The die temperature: Q is the sensor value during the burst, from the
 * key on (the helper sets the sensor after its answer, so the first
 * frames still have the burst), and the mean of Q over the second half of
 * the burst comes back. */
static void test_temp(void)
{
    for (int conj = 0; conj < 2; conj++) {
        struct syn p;
        struct syn_out o;
        struct otx_config c;
        struct fart_fe_obs_rec rec;
        uint64_t fs;

        bursts(&p, 2, 1500);
        if (syn_make(&p, &o) != 0)
            exit(1);
        config(&c, &p);
        for (size_t i = 0; i < o.nrx; i++) {
            o.rx[i].re = 0.001f;
            o.rx[i].im = i < 300 ? o.rx[i].im : 0.7f + 1e-4f * (float)(i % 3);
        }
        m33_obs_setup(&obs, LEVEL, conj, conj);
        m33_obs_request(&obs, FART_RADIO_OBS_TEMP, &c, (otx_c32){ 0, 0 });
        m33_obs_begin(&obs, 9);
        feed(&o, conj, conj, 0, 0, 0);
        CHECK(m33_obs_work(&obs, 8, 128) == M33_OBS_RESULT, "temp: one call");
        m33_obs_take(&obs, &rec, &fs);
        CHECK(rec.status == FART_FE_OBS_DONE && rec.kind == FART_RADIO_OBS_TEMP &&
              rec.n > 300 && fabsf(rec.v.temp.mean_q - 0.7001f) < 1e-4f &&
              rec.v.temp.sd_q < 1e-3f && fabsf(rec.v.temp.mean_i - 0.001f) < 1e-5f,
              "temp conj %d: n %u mean %.6f%+.6fj sd %.6f", conj, rec.n,
              (double)rec.v.temp.mean_i, (double)rec.v.temp.mean_q, (double)rec.v.temp.sd_q);
        syn_free(&o);
    }
}

int main(void)
{
    test_estimate();
    test_failures();
    test_temp();
    if (failures)
        fprintf(stderr, "%d failures\n", failures);
    else
        printf("m33_obs: ok\n");
    return failures ? 1 : 0;
}
