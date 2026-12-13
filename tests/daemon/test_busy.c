/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Busy channel detector of fartd (busy.h): runs counted as FART or
 * foreign, a foreign signal of 45 % becomes busy and FART traffic of the
 * same share does not, the limits of 20 % and 10 %, impulses, unknown
 * after a reset, and the carrier test with the carrier sense and the
 * spectrum as the station connects them: a steady foreign carrier keeps
 * the channel busy and does not become the noise floor.
 */
#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "busy.h"
#include "cca.h"
#include "spectrum.h"

static int failures;
#define CHECK(c, ...)                                                       \
    do {                                                                    \
        if (!(c)) {                                                         \
            failures++;                                                     \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);            \
            fprintf(stderr, __VA_ARGS__);                                   \
            fprintf(stderr, "\n");                                          \
        }                                                                   \
    } while (0)

#define RATE 62500u
#define L    64u
#define BPS  (RATE / L)             /* blocks per second, 976 */

static void cfg_default(struct fd_busy_config *c)
{
    memset(c, 0, sizeof(*c));
    c->share_pct = 20.0;
    c->clear_pct = 10.0;
    c->carrier_db = 15.0;
    c->window_s = 10;
    c->rate = RATE;
    c->block_len = L;
    c->min_busy_blocks = 4;
    c->max_burst_blocks = 300;       /* a burst of 0.3 s               */
    c->grace_blocks = 20;
    c->bin_hz = (double)RATE / FD_SPEC_N;
    c->ch_offset_hz = 0.0;
    c->ch_bw_hz = 22000.0;
}

/*
 * s seconds of a signal that is on for `duty` of each second in bursts of
 * at most 200 blocks, as runs of the carrier sense; with fart the PHY
 * hands over the frame of each burst 5 blocks after its end. Returns the
 * state at the end.
 */
static enum fd_busy_state drive(struct fd_busy *b, double s, double duty,
                                bool fart)
{
    unsigned on = (unsigned)(duty * BPS);

    for (unsigned k = 0; k < (unsigned)ceil(s * RATE / L); k++) {
        unsigned pos = k % BPS;
        /* bursts of up to 200 blocks with a gap of 10 blocks */
        bool above = pos < on && pos % 210 < 200;
        bool frame = fart && pos >= 5 && (pos - 5) < on &&
                     ((pos - 5) % 210 == 199 || pos - 5 == on - 1);

        fd_busy_block(b, false, above, frame, above ? -40.0f : -80.0f);
    }
    return b->state;
}

static void t_share(void)
{
    struct fd_busy_config c;
    struct fd_busy b;

    cfg_default(&c);
    fd_busy_init(&b, &c);
    CHECK(b.state == FD_BUSY_UNKNOWN, "unknown at the start");
    drive(&b, 2.0, 0.45, false);
    CHECK(b.state == FD_BUSY_UNKNOWN, "unknown in the first 3 s");
    /* busy as soon as the share passes 20 %: at the third second */
    drive(&b, 1.0, 0.45, false);
    CHECK(b.state == FD_BUSY_BUSY && !strcmp(fd_busy_cause(&b), "share"),
          "45 %% foreign: %s %s", fd_busy_state_name(b.state),
          fd_busy_cause(&b));
    drive(&b, 10.0, 0.45, false);
    CHECK(fabs(b.share_pct - 43.0) < 1.5 && b.fart_pct == 0.0,
          "share %.1f %%, FART %.1f %%", b.share_pct, b.fart_pct);
    CHECK(fabs(b.peak_db + 40.0) < 0.01, "peak %.1f", b.peak_db);
    /* hysteresis: 15 % holds busy, 5 % clears */
    CHECK(drive(&b, 12.0, 0.15, false) == FD_BUSY_BUSY, "15 %% holds busy");
    CHECK(drive(&b, 12.0, 0.05, false) == FD_BUSY_CLEAR, "5 %% clears");
    CHECK(drive(&b, 12.0, 0.15, false) == FD_BUSY_CLEAR, "15 %% stays clear");
    CHECK(b.changes >= 2, "changes %llu", (unsigned long long)b.changes);
    fd_busy_reset(&b);
    CHECK(b.state == FD_BUSY_UNKNOWN && !b.carrier, "unknown after a reset");
}

/* FART traffic, of any network, is never busy. */
static void t_fart(void)
{
    struct fd_busy_config c;
    struct fd_busy b;

    cfg_default(&c);
    fd_busy_init(&b, &c);
    CHECK(drive(&b, 15.0, 0.45, true) == FD_BUSY_CLEAR, "45 %% FART: %s",
          fd_busy_state_name(b.state));
    CHECK(b.share_pct == 0.0 && fabs(b.fart_pct - 43.0) < 1.5,
          "share %.1f %%, FART %.1f %%", b.share_pct, b.fart_pct);
}

/* Impulses shorter than min_busy_blocks do not count; short foreign
 * bursts do. A run longer than a burst without a frame is foreign while
 * it lasts. */
static void t_impulses(void)
{
    struct fd_busy_config c;
    struct fd_busy b;

    cfg_default(&c);
    fd_busy_init(&b, &c);
    for (unsigned k = 0; k < 15 * BPS; k++) {
        bool above = k % 8 < 3;     /* 3 blocks of 8: 37 % of the time */

        fd_busy_block(&b, false, above, false, above ? -40.0f : -80.0f);
    }
    CHECK(b.state == FD_BUSY_CLEAR && b.share_pct == 0.0,
          "impulses: %s %.1f %%", fd_busy_state_name(b.state), b.share_pct);
    for (unsigned k = 0; k < 15 * BPS; k++) {
        bool above = k % 20 < 8;    /* 8 of 20 blocks: 40 % */

        fd_busy_block(&b, false, above, false, above ? -40.0f : -80.0f);
    }
    CHECK(b.state == FD_BUSY_BUSY && fabs(b.share_pct - 40.0) < 1.0,
          "short bursts: %s %.1f %%", fd_busy_state_name(b.state),
          b.share_pct);
    fd_busy_reset(&b);
    for (unsigned k = 0; k < 5 * BPS; k++)
        fd_busy_block(&b, false, true, false, -40.0f);
    CHECK(b.state == FD_BUSY_BUSY && b.share_pct > 90.0,
          "a run of 5 s: %s %.1f %%", fd_busy_state_name(b.state),
          b.share_pct);
}

/*
 * A FART burst a little above the threshold of the carrier sense: its
 * block power falls below the threshold now and then, so the burst is
 * several runs, and only the last one ends near the frame. Over a cable,
 * 12 dB above the floor and 2.5 dB above the threshold, every
 * frame decoded and the share said 27 to 76 % foreign. Each second has
 * bursts of 200 blocks with gaps of 1 to 3 blocks inside, the frame 5
 * blocks after the end of each burst. Foreign bursts broken the same way
 * stay foreign.
 */
static void t_broken_runs(void)
{
    struct fd_busy_config c;
    struct fd_busy b;
    unsigned long long x = 0x2545f4914f6cdd1dull;

    cfg_default(&c);
    c.min_busy_blocks = 1;
    for (int fart = 1; fart >= 0; fart--) {
        fd_busy_init(&b, &c);
        for (unsigned k = 0; k < 15 * BPS; k++) {
            unsigned pos = k % BPS;
            bool in = pos < 420 && pos % 210 < 200;
            bool frame = fart && pos >= 5 && (pos - 5) % 210 == 199 && pos - 5 < 420;
            bool above = in;

            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            /* a gap of 1 to 3 blocks in about every eighth block */
            if (in && pos % 210 > 0 && pos % 210 < 196 && x % 8 == 0)
                above = false;
            fd_busy_block(&b, false, above, frame, above ? -62.5f : -70.0f);
        }
        if (fart)
            CHECK(b.state == FD_BUSY_CLEAR && b.share_pct < 1.0 && b.fart_pct > 35.0,
                  "FART bursts in pieces: %s, foreign %.1f %%, FART %.1f %%",
                  fd_busy_state_name(b.state), b.share_pct, b.fart_pct);
        else
            CHECK(b.state == FD_BUSY_BUSY && b.share_pct > 35.0 && b.fart_pct == 0.0,
                  "foreign bursts in pieces: %s, foreign %.1f %%, FART %.1f %%",
                  fd_busy_state_name(b.state), b.share_pct, b.fart_pct);
    }
}

/* A burst whose payload failed its CRC but whose header decoded at a
 * good SNR is FART; a header at a low SNR (a false preamble) is not. */
static void t_bad_crc(void)
{
    CHECK(fd_busy_frame(true, NAN), "a good CRC is a frame");
    CHECK(fd_busy_frame(false, 32.2f), "a bad payload at 32 dB is a frame");
    CHECK(!fd_busy_frame(false, 3.0f), "a header at 3 dB is not a frame");
    CHECK(!fd_busy_frame(false, NAN), "a header without an SNR is not");
}

/*
 * Seen over a cable: a station that sent 67 % of the window heard 3.3 s of it,
 * and one foreign burst of 0.78 s in them gave 24 % and a busy verdict.
 * Each second here has `own` blanked blocks (the own bursts) and the rest
 * counted; in `nf` seconds of the window the counted rest is a foreign
 * signal. Returns the state at the end.
 */
static enum fd_busy_state own_tx(struct fd_busy *b, unsigned own, unsigned nf)
{
    for (unsigned s = 0; s < 10; s++)
        for (unsigned pos = 0; pos < BPS; pos++) {
            bool blanked = pos < own;
            bool above = !blanked && s < nf;

            fd_busy_block(b, blanked, above, false,
                          above ? -40.0f : -80.0f);
        }
    return b->state;
}

static void t_min_counted(void)
{
    struct fd_busy_config c;
    struct fd_busy b;
    enum fd_busy_state st;

    cfg_default(&c);
    c.max_burst_blocks = 1000;
    fd_busy_init(&b, &c);
    CHECK(drive(&b, 12.0, 0.0, false) == FD_BUSY_CLEAR, "an empty channel");
    /* 72 % own: 2.8 s counted, a quarter of it foreign, which was busy
     * before. No verdict. */
    st = own_tx(&b, 700, 3);
    CHECK(st == FD_BUSY_UNKNOWN && b.share_pct > 20.0 && b.changes == 2,
          "little counted time: %s, share %.1f %%, %llu changes",
          fd_busy_state_name(st), b.share_pct,
          (unsigned long long)b.changes);
    CHECK(!strcmp(fd_busy_cause(&b), "-"), "cause %s", fd_busy_cause(&b));
    /* 31 % own: 6.8 s counted, 30 % of it foreign. Busy. */
    st = own_tx(&b, 300, 3);
    CHECK(st == FD_BUSY_BUSY && !strcmp(fd_busy_cause(&b), "share"),
          "enough counted time: %s %s, share %.1f %%",
          fd_busy_state_name(st), fd_busy_cause(&b), b.share_pct);
    /* the window full of own bursts: no verdict either */
    st = own_tx(&b, BPS, 0);
    CHECK(st == FD_BUSY_UNKNOWN, "all own: %s", fd_busy_state_name(st));
}

/* A signal of 4 kHz at the carrier limit: the test sees it at 16 dB,
 * then it moves between 12.5 and 15.2 dB for a minute, then falls to
 * 11 dB. With the hysteresis of FD_BUSY_CARRIER_HYST_DB the carrier is
 * seen once and released once; without it, it flipped at every crossing
 * of 15 dB. A spur of two bins at 25 dB is not a carrier at all. */
static void t_carrier_hysteresis(void)
{
    static const double lv[] = { 16.0, 14.0, 15.2, 13.0, 15.05, 14.9, 12.5,
                                 15.1, 11.0 };
    struct fd_busy_config c;
    struct fd_busy b;
    float psd[FD_SPEC_N];
    int changes = 0;
    bool was = false, ok_on = false;

    cfg_default(&c);
    fd_busy_init(&b, &c);
    for (unsigned k = 0; k < sizeof(lv) / sizeof(lv[0]); k++) {
        for (unsigned i = 0; i < FD_SPEC_N; i++)
            psd[i] = 1.0f;
        for (unsigned i = 0; i < 16; i++)           /* 16 x 244 Hz */
            psd[FD_SPEC_N / 2 + 8 + i] = (float)pow(10.0, lv[k] / 10.0);
        /* 12 s at this level: the window of 10 s holds only it */
        for (unsigned sec = 0; sec < 12; sec++) {
            for (unsigned blk = 0; blk < BPS + 1; blk++) {
                if (blk % 61 == 0)
                    fd_busy_psd(&b, psd);       /* 16 per second */
                fd_busy_block(&b, false, false, false, -80.0f);
                if (fd_busy_carrier(&b) != was) {
                    changes++;
                    was = fd_busy_carrier(&b);
                }
            }
        }
        if (k == 0)
            ok_on = b.carrier && b.state == FD_BUSY_BUSY;
        if (k > 0 && k < 8)
            CHECK(b.carrier && b.state == FD_BUSY_BUSY,
                  "level %.2f dB: carrier %d (%.1f dB)", lv[k], b.carrier,
                  b.carrier_db);
    }
    CHECK(ok_on, "16 dB: a carrier");
    CHECK(!b.carrier && b.state == FD_BUSY_CLEAR, "11 dB: released (%.1f dB)",
          b.carrier_db);
    CHECK(changes == 2, "the carrier flag changed %d times, want 2", changes);

    /* a spur: one bin, then two bins, at 25 dB */
    fd_busy_init(&b, &c);
    for (unsigned w = 1; w <= 2; w++) {
        for (unsigned i = 0; i < FD_SPEC_N; i++)
            psd[i] = 1.0f;
        for (unsigned i = 0; i < w; i++)
            psd[FD_SPEC_N / 2 + 20 + i] = (float)pow(10.0, 2.5);
        for (unsigned sec = 0; sec < 12; sec++)
            for (unsigned blk = 0; blk < BPS + 1; blk++) {
                if (blk % 61 == 0)
                    fd_busy_psd(&b, psd);
                fd_busy_block(&b, false, false, false, -80.0f);
            }
        CHECK(!b.carrier && b.state == FD_BUSY_CLEAR && b.carrier_db < 3.0,
              "a spur of %u bin(s) at 25 dB: carrier %d at %.1f dB", w,
              b.carrier, b.carrier_db);
    }
}

/* ---------------------------------------------- carrier and noise floor */

static unsigned long long rng = 88172645463325252ull;

static double uniform(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return ((rng >> 11) + 0.5) / 9007199254740992.0;
}

static fart_cf32_t gauss(double p)
{
    double r = sqrt(-log(uniform()) * p), a = 2.0 * M_PI * uniform();

    return (float)(r * cos(a)) + I * (float)(r * sin(a));
}

struct chain {
    bool fm;                        /* the signal is FM (2.5 kHz RMS
                                       deviation, about 10 kHz wide),
                                       else an unmodulated line        */
    double mod;
    struct fd_cca cca;
    struct fd_spec spec;
    struct fd_busy busy;
    bool hold;                      /* connect the carrier to the floor */
    double ph;
    unsigned long mac_busy, blocks;
};

static void chain_init(struct chain *ch, bool hold)
{
    struct fd_cca_config cc;
    struct fd_busy_config bc;

    memset(ch, 0, sizeof(*ch));
    memset(&cc, 0, sizeof(cc));
    cc.sample_rate = RATE;
    cc.block_len = L;
    cc.auto_thr = true;
    cc.threshold_dbfs = -30.0;
    cc.margin_db = 10.0;
    cc.min_busy_blocks = 4;
    fd_cca_init(&ch->cca, &cc);
    CHECK(fd_spec_init(&ch->spec, RATE, 437e6) == 0, "spec");
    cfg_default(&bc);
    fd_busy_init(&ch->busy, &bc);
    ch->hold = hold;
}

/* s seconds of noise at -70 dBFS and a carrier of power car_db (dBFS,
 * -inf = none) at +3 kHz, as station_block() connects the parts. With
 * bursts, a strong broadband burst (-10 dBFS, 20 ms, the HELLO of a near
 * station) every 2 s. */
static void chain_run_b(struct chain *ch, double s, double car_db,
                        bool bursts)
{
    fart_cf32_t x[L];
    float psd[FD_SPEC_N];
    double a = isfinite(car_db) ? sqrt(pow(10.0, car_db / 10.0)) : 0.0;

    ch->mac_busy = ch->blocks = 0;
    for (unsigned k = 0; k < (unsigned)ceil(s * RATE / L); k++) {
        double p = 0.0;
        float pdb;
        bool busy, elig;

        bool strong = bursts && k % (2 * BPS) < 20;

        for (unsigned i = 0; i < L; i++) {
            x[i] = gauss(strong ? 0.1 : 1e-7) +
                   (float)a * cexpf(2.0f * (float)M_PI * I * (float)ch->ph);
            if (ch->fm) {
                /* one-pole low-pass of 1.5 kHz on noise, RMS 1 */
                const double al = 1.0 - exp(-2.0 * M_PI * 1500.0 / RATE);

                ch->mod += al * (crealf(gauss(2.0 * (2.0 - al) / al)) - ch->mod);
                ch->ph += (3000.0 + 2500.0 * ch->mod) / RATE;
            } else {
                ch->ph += 3000.0 / RATE;
            }
            ch->ph -= floor(ch->ph);
            p += crealf(x[i] * conjf(x[i]));
        }
        pdb = (float)(10.0 * log10(p / L));
        ch->cca.hold_floor = ch->hold && fd_busy_hold(&ch->busy);
        busy = fd_cca_block(&ch->cca, pdb, false, false) ||
               ch->cca.hold_floor;
        elig = fd_busy_block(&ch->busy, false, pdb > ch->cca.thr_db, false,
                             pdb);
        if (fd_spec_block(&ch->spec, (fart_sample_t)ch->blocks * L, x, L, false,
                          elig, psd))
            fd_busy_psd(&ch->busy, psd);
        ch->mac_busy += busy;
        ch->blocks++;
    }
}

static void chain_run(struct chain *ch, double s, double car_db)
{
    chain_run_b(ch, s, car_db, false);
}

static void t_carrier_floor(void)
{
    static struct chain ch;

    /* Without the hold (the old carrier sense): a steady FM signal 20 dB
     * above the noise becomes the floor within about 8 s and the MAC
     * stops seeing it, which is what the hold must prevent. */
    chain_init(&ch, false);
    ch.fm = true;
    chain_run(&ch, 20.0, -INFINITY);
    CHECK(fabs(ch.cca.floor_db + 70.0) < 0.5, "floor %.1f", ch.cca.floor_db);
    chain_run(&ch, 30.0, -50.0);
    CHECK(ch.cca.floor_db > -52.0, "without the hold the floor learns the "
          "signal: %.1f dBFS", ch.cca.floor_db);
    fd_spec_free(&ch.spec);

    /* With the hold: the floor stays, the channel stays busy. */
    chain_init(&ch, true);
    ch.fm = true;
    chain_run(&ch, 20.0, -INFINITY);
    CHECK(ch.busy.state == FD_BUSY_CLEAR && !ch.busy.carrier,
          "noise only: %s, carrier %.1f dB", fd_busy_state_name(ch.busy.state),
          ch.busy.carrier_db);
    /* listen before talk: busy until the first verdict, about 0.5 s */
    CHECK(ch.mac_busy > 0 && ch.mac_busy < BPS * 3 / 4, "noise only: %lu busy "
          "blocks at the start", ch.mac_busy);
    chain_run(&ch, 5.0, -INFINITY);
    CHECK(ch.mac_busy == 0, "noise only: %lu busy blocks", ch.mac_busy);
    chain_run(&ch, 30.0, -50.0);
    printf("FM signal of 10 kHz, -50 dBFS on noise -70 dBFS: floor %.1f dBFS, "
           "carrier test %.1f dB at %+.0f Hz, MAC busy %.2f %% of 30 s, state "
           "%s %s\n", ch.cca.floor_db, ch.busy.carrier_db, ch.busy.carrier_hz,
           100.0 * ch.mac_busy / ch.blocks, fd_busy_state_name(ch.busy.state),
           fd_busy_cause(&ch.busy));
    CHECK(fabs(ch.cca.floor_db + 70.0) < 0.5, "floor %.1f with the hold",
          ch.cca.floor_db);
    CHECK(ch.busy.carrier && ch.busy.state == FD_BUSY_BUSY,
          "FM signal: %s", fd_busy_state_name(ch.busy.state));
    CHECK(fabs(ch.busy.carrier_hz - 3000.0) < 3000.0, "signal at %.0f Hz",
          ch.busy.carrier_hz);
    /* every block busy for the MAC after the first min_busy_blocks - 1:
     * the energy carrier sense in the first second, then both */
    CHECK(ch.mac_busy >= ch.blocks - 3, "MAC busy %lu of %lu", ch.mac_busy,
          ch.blocks);
    /* the signal goes: clear within the window plus a few seconds, and
     * the floor is where it was */
    chain_run(&ch, 15.0, -INFINITY);
    CHECK(!ch.busy.carrier && ch.busy.state == FD_BUSY_CLEAR,
          "after the signal: %s, %.1f dB", fd_busy_state_name(ch.busy.state),
          ch.busy.carrier_db);
    CHECK(fabs(ch.cca.floor_db + 70.0) < 0.5, "floor %.1f after",
          ch.cca.floor_db);

    /* Strong broadband bursts inside the signal (they are part of the
     * long foreign run) do not hide it. */
    chain_run_b(&ch, 20.0, -50.0, true);
    CHECK(ch.busy.carrier && ch.busy.carrier_db > 20.0 &&
          fabs(ch.cca.floor_db + 70.0) < 0.5, "signal with bursts: %.1f dB, "
          "floor %.1f", ch.busy.carrier_db, ch.cca.floor_db);
    chain_run(&ch, 15.0, -INFINITY);

    /* A weaker FM signal, 16 dB in the carrier test: busy by it. */
    chain_run(&ch, 12.0, -54.0);
    printf("FM signal -54 dBFS: carrier test %.1f dB\n", ch.busy.carrier_db);
    CHECK(ch.busy.carrier && ch.busy.state == FD_BUSY_BUSY,
          "weaker FM signal: %s, %.1f dB", fd_busy_state_name(ch.busy.state),
          ch.busy.carrier_db);
    CHECK(ch.mac_busy > ch.blocks * 8 / 10, "weaker FM signal: MAC busy %lu "
          "of %lu", ch.mac_busy, ch.blocks);
    chain_run(&ch, 15.0, -INFINITY);

    /* A spur: an unmodulated line 25 dB above the noise of its bin, which
     * raises the power of the channel by less than 5 dB: no carrier, no
     * busy state, and the MAC is never held (a spur must not stop FART). */
    ch.fm = false;
    chain_run(&ch, 15.0, -67.3);
    printf("spur -67.3 dBFS: carrier test %.1f dB, MAC busy %lu of %lu, "
           "state %s\n", ch.busy.carrier_db, ch.mac_busy, ch.blocks,
           fd_busy_state_name(ch.busy.state));
    CHECK(!ch.busy.carrier && ch.busy.state == FD_BUSY_CLEAR,
          "spur: %s, %.1f dB", fd_busy_state_name(ch.busy.state),
          ch.busy.carrier_db);
    CHECK(ch.mac_busy == 0, "spur: MAC busy %lu of %lu", ch.mac_busy,
          ch.blocks);
    chain_run(&ch, 15.0, -INFINITY);

    /* The station starts on a signal below the fixed threshold of the
     * carrier sense (-30 dBFS), as the field test restarts fartd for each
     * step: without the wait for the first verdict, the first floor
     * estimate took the signal and the MAC sent at once. */
    fd_spec_free(&ch.spec);
    chain_init(&ch, true);
    ch.fm = true;
    chain_run(&ch, 10.0, -45.0);
    CHECK(ch.mac_busy == ch.blocks, "start on a signal: MAC busy %lu of %lu",
          ch.mac_busy, ch.blocks);
    CHECK(ch.busy.carrier && (isnan(ch.cca.floor_db) || ch.cca.floor_db < -60.0),
          "start on a signal: floor %.1f dBFS", ch.cca.floor_db);
    fd_spec_free(&ch.spec);
}

int main(void)
{
    t_share();
    t_fart();
    t_impulses();
    t_broken_runs();
    t_bad_crc();
    t_min_counted();
    t_carrier_hysteresis();
    t_carrier_floor();
    if (failures)
        fprintf(stderr, "%d failure(s)\n", failures);
    else
        printf("busy: ok\n");
    return failures ? 1 : 0;
}
