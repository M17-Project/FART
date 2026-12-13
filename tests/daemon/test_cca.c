/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Carrier sense of fartd (src/daemon/cca.c) on synthetic I/Q: white
 * noise, impulsive noise like the battery charger of the LinHT, a slow
 * rise of the noise, and real GMSK bursts near the threshold. The I/Q
 * goes through the energy detector of the PHY library, as in fartd.
 *
 * The numbers are printed, so that a document can quote them:
 *   test_daemon_cca          all checks
 *   test_daemon_cca table    only the table of the automatic busy time
 */
#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cca.h"
#include "fart/dsp.h"
#include "fart/phy.h"

static int failures;

#define CHECK(cond, ...)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            failures++;                                                    \
            fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
            fprintf(stderr, __VA_ARGS__);                                  \
            fprintf(stderr, "\n");                                         \
        }                                                                  \
    } while (0)

/* ---------------------------------------------------------- signals */

static uint64_t rng_next(uint64_t *s)
{
    uint64_t z = (*s += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

static double rng_unit(uint64_t *s) /* (0, 1) */
{
    return ((double)(rng_next(s) >> 11) + 0.5) * (1.0 / 9007199254740992.0);
}

static fart_cf32_t rng_cgauss(uint64_t *s, double var)
{
    double r = sqrt(-log(rng_unit(s)) * var), a = 2.0 * M_PI * rng_unit(s);
    return (fart_cf32_t)(r * cos(a) + I * r * sin(a));
}

static double db2lin(double db) { return pow(10.0, db / 10.0); }

/*
 * The receiver input: white noise of noise_dbfs (it can change with
 * time), Poisson pulses of pulse_us at pulse_db above the noise, and
 * optional signal samples that the caller adds.
 */
struct rx_model {
    uint32_t fs, L;
    double noise_dbfs;
    double pulse_rate_hz, pulse_us, pulse_db;
    uint64_t rng;
    double next_pulse;     /* sample index of the next pulse start */
    uint64_t pulse_left;
    uint64_t t;            /* sample index */
};

static void rx_init(struct rx_model *m, uint32_t fs, uint32_t L,
                    double noise_dbfs, uint64_t seed)
{
    memset(m, 0, sizeof(*m));
    m->fs = fs;
    m->L = L;
    m->noise_dbfs = noise_dbfs;
    m->pulse_us = 260.0;
    m->pulse_db = 13.0;
    m->rng = seed;
}

static void rx_block(struct rx_model *m, fart_cf32_t *y)
{
    double nv = db2lin(m->noise_dbfs);
    double pv = nv * (db2lin(m->pulse_db) - 1.0);
    uint64_t plen = (uint64_t)llround(m->pulse_us * 1e-6 * m->fs);

    if (m->pulse_rate_hz > 0.0 && m->next_pulse == 0.0)
        m->next_pulse = -log(rng_unit(&m->rng)) * m->fs / m->pulse_rate_hz;
    for (uint32_t i = 0; i < m->L; i++, m->t++) {
        y[i] = rng_cgauss(&m->rng, nv);
        if (m->pulse_rate_hz > 0.0 && (double)m->t >= m->next_pulse) {
            m->pulse_left = plen;
            m->next_pulse += -log(rng_unit(&m->rng)) * m->fs / m->pulse_rate_hz;
        }
        if (m->pulse_left) {
            y[i] += rng_cgauss(&m->rng, pv);
            m->pulse_left--;
        }
    }
}

/* A GMSK burst of profile 1 (gmsk-25k-r34) with unit power. */
static fart_cf32_t *gmsk_burst(size_t len, size_t *n)
{
    struct fart_phy_config pc = { .sample_rate = 0, .profile = 1 };
    fart_phy_t *p = fart_phy_create(&pc);
    uint8_t frame[256];
    fart_cf32_t *x;
    long r;

    if (!p)
        return NULL;
    for (size_t i = 0; i < len; i++)
        frame[i] = (uint8_t)(i * 37u + 11u);
    *n = p->ops->airtime(p, len);
    x = calloc(*n, sizeof(*x));
    r = x ? p->ops->modulate(p, frame, len, x, *n) : -1;
    p->ops->destroy(p);
    if (r < 0) {
        free(x);
        return NULL;
    }
    *n = (size_t)r;
    return x;
}

/* ------------------------------------------------------------ setup */

static struct fd_cca_config cca_cfg(uint32_t fs, uint32_t L, bool old)
{
    struct fd_cca_config c;
    double block_us = L * 1e6 / fs;

    memset(&c, 0, sizeof(c));
    c.sample_rate = fs;
    c.block_len = L;
    c.auto_thr = true;
    c.threshold_dbfs = -30.0; /* the default of fartd */
    c.margin_db = 10.0;
    if (old) {
        /* the first versions: lowest block, busy in one block */
        c.floor = FD_CCA_FLOOR_MIN;
        c.min_busy_blocks = 1;
    } else {
        c.floor = FD_CCA_FLOOR_MEAN;
        c.min_busy_blocks = fd_cca_auto_min_busy(block_us, FD_CCA_PULSE_US,
                                                 fd_cca_shortest_sync_us(fs));
    }
    return c;
}

struct idle_stats {
    double floor_db;       /* at the end */
    double busy_frac;      /* blocks busy after the first second */
    double clear_frac;     /* block starts with a clear DIFS after them */
};

/*
 * Idle channel for `seconds`. clear_frac: the fraction of blocks after
 * which the channel stays clear for difs_ms; a MAC can start its
 * transmission only after such a gap, every busy block starts the wait
 * again.
 */
static struct idle_stats run_idle(struct rx_model *m, bool old, double seconds,
                                  double difs_ms)
{
    struct fd_cca_config cc = cca_cfg(m->fs, m->L, old);
    struct fd_cca c;
    fart_fe_energy_t *e = fart_fe_energy_create(m->L);
    fart_cf32_t *y = malloc(m->L * sizeof(*y));
    uint64_t nblk = (uint64_t)(seconds * m->fs / m->L);
    uint64_t warm = m->fs / m->L, busy = 0, clear = 0, run_clear = 0;
    uint64_t difs_blk = (uint64_t)ceil(difs_ms * 1e-3 * m->fs / m->L);
    struct idle_stats s;

    fd_cca_init(&c, &cc);
    for (uint64_t k = 0; k < nblk; k++) {
        rx_block(m, y);
        bool b = fd_cca_block(&c, fart_fe_energy_process(e, y, m->L), false,
                              false);
        if (k < warm)
            continue;
        busy += b;
        run_clear = b ? 0 : run_clear + 1;
        clear += run_clear >= difs_blk;
    }
    s.floor_db = c.floor_db;
    s.busy_frac = (double)busy / (double)(nblk - warm);
    s.clear_frac = (double)clear / (double)(nblk - warm);
    fart_fe_energy_destroy(e);
    free(y);
    return s;
}

/* ------------------------------------------------------------ tests */

/* The floor is the mean noise power; the old one sat below it. */
static void t_floor_white(void)
{
    const uint32_t lens[] = { 16, 64 };

    for (unsigned i = 0; i < 2; i++) {
        struct rx_model m;
        struct idle_stats sn, so;

        rx_init(&m, 62500, lens[i], -73.5, 1);
        sn = run_idle(&m, false, 5.0, 20.0);
        rx_init(&m, 62500, lens[i], -73.5, 1);
        so = run_idle(&m, true, 5.0, 20.0);
        printf("white noise -73.50 dBFS, blocks of %2u: floor mean %.2f "
               "(%+.2f dB), min %.2f (%+.2f dB)\n", lens[i], sn.floor_db,
               sn.floor_db + 73.5, so.floor_db, so.floor_db + 73.5);
        CHECK(fabs(sn.floor_db + 73.5) < 0.15, "%.2f", sn.floor_db);
        CHECK(so.floor_db < -73.5 - 1.0, "%.2f", so.floor_db);
        CHECK(sn.busy_frac == 0.0, "%g", sn.busy_frac);
    }
}

/*
 * The failure on the LinHT: charger pulses of 0.26 ms, 13 dB above the
 * noise. With 9 pulses per second, and with one pulse per period of
 * 16.4 ms (61 per second). The old carrier sense sees each pulse; every
 * busy block starts DIFS (20 ms) again.
 */
static void t_pulses(void)
{
    const double rates[] = { 9.0, 61.0 };
    const uint32_t lens[] = { 16, 64 };

    for (unsigned li = 0; li < 2; li++) {
        for (unsigned ri = 0; ri < 2; ri++) {
            struct rx_model m;
            struct idle_stats sn, so;

            rx_init(&m, 62500, lens[li], -73.5, 7);
            m.pulse_rate_hz = rates[ri];
            sn = run_idle(&m, false, 20.0, 20.0);
            rx_init(&m, 62500, lens[li], -73.5, 7);
            m.pulse_rate_hz = rates[ri];
            so = run_idle(&m, true, 20.0, 20.0);
            printf("pulses %2.0f/s, blocks of %2u: busy old %.2f %% new "
                   "%.3f %%; DIFS clear old %.1f %% new %.1f %%; floor old "
                   "%.2f new %.2f\n", rates[ri], lens[li],
                   100 * so.busy_frac, 100 * sn.busy_frac,
                   100 * so.clear_frac, 100 * sn.clear_frac, so.floor_db,
                   sn.floor_db);
            CHECK(fabs(sn.floor_db + 73.5) < 0.2, "floor %.2f", sn.floor_db);
            CHECK(so.busy_frac > 10 * sn.busy_frac, "old busy %g new %g",
                  so.busy_frac, sn.busy_frac);
            if (lens[li] == 16) {
                /* 3 blocks: only two pulses close together count */
                CHECK(sn.busy_frac < 1e-4, "new busy %g", sn.busy_frac);
                CHECK(sn.clear_frac > 0.99, "new clear %g", sn.clear_frac);
                CHECK(so.clear_frac < 0.9, "old clear %g", so.clear_frac);
            } else {
                /* 1 block of 1 ms: a pulse adds 7.6 dB to the block, two
                 * pulses in one block (Poisson) reach the threshold */
                CHECK(sn.busy_frac < 1e-3, "new busy %g", sn.busy_frac);
                CHECK(sn.clear_frac > 0.97, "new clear %g", sn.clear_frac);
            }
        }
    }
}

/* The noise rises by 8 dB in 60 s (a charger state): the floor follows. */
static void t_tracking(void)
{
    const uint32_t fs = 62500, L = 16;
    struct rx_model m;
    struct fd_cca_config cc = cca_cfg(fs, L, false);
    struct fd_cca c;
    fart_fe_energy_t *e = fart_fe_energy_create(L);
    fart_cf32_t y[16];
    uint64_t nblk = 90ull * fs / L, busy = 0, idle = 0;
    double lag_max = 0.0;

    rx_init(&m, fs, L, -73.5, 3);
    m.pulse_rate_hz = 9.0;
    fd_cca_init(&c, &cc);
    for (uint64_t k = 0; k < nblk; k++) {
        double t = (double)k * L / fs;
        m.noise_dbfs = -73.5 + (t < 10 ? 0 : t < 70 ? 8.0 * (t - 10) / 60 : 8);
        rx_block(&m, y);
        busy += fd_cca_block(&c, fart_fe_energy_process(e, y, L), false, false);
        idle++;
        if (t > 2.0 && fabs(c.floor_db - m.noise_dbfs) > lag_max)
            lag_max = fabs(c.floor_db - m.noise_dbfs);
    }
    printf("noise ramp +8 dB in 60 s: largest floor error %.2f dB, end "
           "%.2f (want -65.50), busy %.3f %%\n", lag_max, c.floor_db,
           100.0 * busy / idle);
    CHECK(lag_max < 1.5, "%.2f", lag_max);
    CHECK(fabs(c.floor_db + 65.5) < 0.2, "%.2f", c.floor_db);
    CHECK(busy == 0, "%llu", (unsigned long long)busy);
    fart_fe_energy_destroy(e);
}

/*
 * A real GMSK burst 12 dB above the noise (2 dB above the threshold),
 * with the charger pulses on and without help of the PHY: the energy
 * carrier sense must be busy soon after the start and stay busy. The
 * hidden station problem gets worse if a weak burst is missed.
 */
static void t_weak_burst(void)
{
    const uint32_t fs = 62500, L = 16;
    const double snr[] = { 12.0, 11.0 };
    size_t nb;
    fart_cf32_t *burst = gmsk_burst(100, &nb);

    CHECK(burst != NULL, "modulate");
    if (!burst)
        return;
    for (unsigned si = 0; si < 2; si++) {
        struct rx_model m;
        struct fd_cca_config cc = cca_cfg(fs, L, false);
        struct fd_cca c;
        fart_fe_energy_t *e = fart_fe_energy_create(L);
        fart_cf32_t y[16];
        double amp = sqrt(db2lin(-73.5 + snr[si]));
        unsigned delay_max = 0, missed_bursts = 0, nbursts = 0;
        uint64_t in_burst = 0, in_burst_busy = 0;
        /* 3 s noise, then a burst every 150 ms at a random sample offset:
         * the channel is busy about half of the time. */
        uint64_t nblk = 13ull * fs / L, period = 150ull * fs / 1000;
        uint64_t start = 0;
        bool seen = false;

        rx_init(&m, fs, L, -73.5, 11 + si);
        m.pulse_rate_hz = 61.0;
        fd_cca_init(&c, &cc);
        for (uint64_t k = 0; k < nblk; k++) {
            uint64_t t0 = k * L;
            rx_block(&m, y);
            if (t0 >= 3ull * fs) {
                for (uint32_t i = 0; i < L; i++) {
                    uint64_t t = t0 + i;
                    if (t >= 3ull * fs && (t - 3ull * fs) % period == 0) {
                        start = t + (rng_next(&m.rng) % L);
                        if (nbursts && !seen)
                            missed_bursts++;
                        nbursts++;
                        seen = false;
                    }
                    if (start && t >= start && t < start + nb)
                        y[i] += (fart_cf32_t)amp * burst[t - start];
                }
            }
            bool b = fd_cca_block(&c, fart_fe_energy_process(e, y, L), false,
                                  false);
            /* blocks wholly inside the burst */
            if (start && t0 >= start && t0 + L <= start + nb) {
                in_burst++;
                in_burst_busy += b;
                if (b && !seen) {
                    unsigned d = (unsigned)((t0 + L - start + L - 1) / L);
                    if (d > delay_max)
                        delay_max = d;
                    seen = true;
                }
            }
        }
        if (!seen)
            missed_bursts++;
        printf("GMSK burst %.0f dB above the noise, %zu samples: %u bursts, "
               "%u missed, busy in %.2f %% of the burst blocks, busy after "
               "%u blocks at most (min_busy %u), floor %.2f\n", snr[si], nb,
               nbursts, missed_bursts, 100.0 * in_burst_busy / in_burst,
               delay_max, cc.min_busy_blocks, c.floor_db);
        CHECK(missed_bursts == 0, "%u", missed_bursts);
        /* the first block holds a part of the burst only; 1 dB above
         * the threshold a block can fall below it */
        CHECK(delay_max <= cc.min_busy_blocks + (snr[si] >= 12.0 ? 1 : 2),
              "%u", delay_max);
        CHECK(in_burst_busy >= 0.97 * in_burst, "%llu of %llu",
              (unsigned long long)in_burst_busy, (unsigned long long)in_burst);
        CHECK(fabs(c.floor_db + 73.5) < 0.3, "floor %.2f", c.floor_db);
        fart_fe_energy_destroy(e);
    }
    free(burst);
}

/*
 * A signal as long as the shortest sync word at this rate (2.4 ms at
 * 62.5 kS/s), 12 dB above the noise, at each offset in the block: the
 * energy carrier sense sees it.
 */
static void t_sync_length(void)
{
    const uint32_t fs = 62500, L = 16;
    size_t nb;
    fart_cf32_t *burst = gmsk_burst(20, &nb);
    double sync_us = fd_cca_shortest_sync_us(fs);
    size_t ns = (size_t)floor(sync_us * 1e-6 * fs);
    unsigned missed = 0;

    CHECK(burst != NULL && nb > ns, "modulate");
    if (!burst || nb <= ns)
        return;
    for (uint32_t off = 0; off < L; off++) {
        struct rx_model m;
        struct fd_cca_config cc = cca_cfg(fs, L, false);
        struct fd_cca c;
        fart_fe_energy_t *e = fart_fe_energy_create(L);
        fart_cf32_t y[16];
        double amp = sqrt(db2lin(-73.5 + 12.0));
        uint64_t start = 2ull * fs + off;
        bool seen = false;

        rx_init(&m, fs, L, -73.5, 100 + off);
        fd_cca_init(&c, &cc);
        for (uint64_t k = 0; k < (2ull * fs + 4 * ns) / L; k++) {
            uint64_t t0 = k * L;
            rx_block(&m, y);
            for (uint32_t i = 0; i < L; i++)
                if (t0 + i >= start && t0 + i < start + ns)
                    y[i] += (fart_cf32_t)amp * burst[t0 + i - start];
            bool b = fd_cca_block(&c, fart_fe_energy_process(e, y, L), false,
                                  false);
            if (t0 >= start)
                seen |= b;
        }
        missed += !seen;
        fart_fe_energy_destroy(e);
    }
    printf("signal of the shortest sync (%.0f us, %zu samples), 12 dB: "
           "missed at %u of %u offsets\n", sync_us, ns, missed, L);
    CHECK(missed == 0, "%u", missed);
    free(burst);
}

/* The PHY sets busy at once; blanked blocks are never busy; the fixed
 * threshold still works and the floor is estimated for the status. */
static void t_inputs(void)
{
    struct fd_cca_config cc = cca_cfg(62500, 16, false);
    struct fd_cca c;
    bool b;

    fd_cca_init(&c, &cc);
    CHECK(fd_cca_block(&c, -150.0f, false, true), "phy busy");
    CHECK(!fd_cca_block(&c, -10.0f, true, true), "blanked");
    cc.auto_thr = false;
    cc.threshold_dbfs = -55.0;
    cc.min_busy_blocks = 2;
    fd_cca_init(&c, &cc);
    for (int i = 0; i < 100; i++)
        fd_cca_block(&c, -73.5f, false, false);
    CHECK(fabs(c.floor_db + 73.5) < 0.01, "%.2f", c.floor_db);
    CHECK(c.thr_db == -55.0f, "%.2f", c.thr_db);
    b = fd_cca_block(&c, -50.0f, false, false);
    CHECK(!b, "one block");
    b = fd_cca_block(&c, -50.0f, false, false);
    CHECK(b, "two blocks");
    fd_cca_block(&c, -60.0f, false, false);
    fd_cca_block(&c, -50.0f, false, false);
    fd_cca_block(&c, -60.0f, false, false);
    CHECK(c.short_runs == 1, "%llu", (unsigned long long)c.short_runs);
}

/*
 * A station that starts inside the burst of another one (or whose first
 * burst covers the preamble of the other): the PHY is not inside a
 * burst, the receiver sees 0.5 s of a strong signal and then noise. The
 * fixed threshold holds until the first estimate, so the signal is busy
 * and does not become the floor; the floor is the noise after it, and
 * the next burst of the other station is busy at once.
 */
static void t_start_in_burst(void)
{
    const uint32_t fs = 62500, L = 16;
    const unsigned half_s = fs / L / 2;
    struct fd_cca_config cc = cca_cfg(fs, L, false);
    struct fd_cca c;
    struct rx_model m;
    fart_fe_energy_t *e = fart_fe_energy_create(L);
    fart_cf32_t y[16];
    unsigned busy = 0;

    fd_cca_init(&c, &cc);
    CHECK(c.thr_db == -30.0f, "start threshold %.1f", c.thr_db);
    for (unsigned k = 0; k < half_s; k++)
        busy += fd_cca_block(&c, -3.0f, false, false);
    CHECK(busy == half_s - cc.min_busy_blocks + 1, "busy in %u of %u blocks",
          busy, half_s);
    CHECK(isnan(c.floor_db), "floor from the burst: %.1f", c.floor_db);
    rx_init(&m, fs, L, -73.5, 11);
    for (unsigned k = 0; k < 2 * half_s; k++) {
        rx_block(&m, y);
        fd_cca_block(&c, fart_fe_energy_process(e, y, L), false, false);
    }
    printf("start inside a burst of -3 dBFS: busy in %u of %u blocks, then "
           "floor %.2f (noise -73.50)\n", busy, half_s, c.floor_db);
    CHECK(fabs(c.floor_db + 73.5) < 0.3, "floor %.2f", c.floor_db);
    busy = 0;
    for (unsigned k = 0; k < cc.min_busy_blocks; k++)
        busy += fd_cca_block(&c, -40.0f, false, false);
    CHECK(busy == 1, "a burst of -40 dBFS after it: %u", busy);
    fart_fe_energy_destroy(e);

    /* A noise above the fixed threshold becomes the floor later. */
    fd_cca_init(&c, &cc);
    for (unsigned k = 0; k < 2 * FD_CCA_START * c.per_len; k++)
        fd_cca_block(&c, -20.0f, false, false);
    CHECK(fabs(c.floor_db + 20.0) < 0.01, "loud noise: floor %.2f",
          c.floor_db);
}

/*
 * A change of the receiver gain: the floor was learnt 70 dB below the
 * noise that comes after the change. Without a new start every block of
 * that noise is above the threshold until the median of the history
 * moves (half of 16 s); after fd_cca_restart() the fixed threshold holds
 * until the first estimate, which follows within its first blocks.
 */
static void t_gain_change(void)
{
    const uint32_t fs = 62500, L = 64;
    struct fd_cca_config cc = cca_cfg(fs, L, false);
    struct fd_cca c;
    struct rx_model lo, hi;
    fart_fe_energy_t *e = fart_fe_energy_create(L);
    fart_cf32_t y[64];
    const unsigned two_s = 2 * fs / L;

    for (int restart = 0; restart <= 1; restart++) {
        unsigned busy = 0;

        fd_cca_init(&c, &cc);
        rx_init(&lo, fs, L, -145.0, 21);
        rx_init(&hi, fs, L, -75.0, 22);
        for (unsigned k = 0; k < 5 * two_s; k++) {
            rx_block(&lo, y);
            fd_cca_block(&c, fart_fe_energy_process(e, y, L), false, false);
        }
        CHECK(fabs(c.floor_db + 145.0) < 0.5, "floor before %.1f", c.floor_db);
        c.blocks_above = 7;
        if (restart)
            fd_cca_restart(&c);
        for (unsigned k = 0; k < two_s; k++) {
            rx_block(&hi, y);
            busy += fd_cca_block(&c, fart_fe_energy_process(e, y, L), false, false);
        }
        printf("gain change of 70 dB%s: busy in %u of %u blocks, floor %.2f\n",
               restart ? ", restart" : "", busy, two_s, c.floor_db);
        if (restart)
            CHECK(busy == 0 && fabs(c.floor_db + 75.0) < 0.5 && c.blocks_above == 7,
                  "after the restart: busy %u, floor %.2f, above %llu", busy, c.floor_db,
                  (unsigned long long)c.blocks_above);
        else
            CHECK(busy == two_s, "without it every block is busy: %u", busy);
    }
    fart_fe_energy_destroy(e);
}

/* The automatic minimum busy time for the profile rates and some block
 * lengths. The hardware case (62.5 kS/s, 0.256 ms) must give 3 blocks. */
static void t_table(void)
{
    const uint32_t rates[] = { 62500, 250000 };
    const double blocks_ms[] = { 0.256, 1.024, 2.0 };

    printf("rate     shortest sync   busy after N blocks for blocks of\n");
    printf("                         0.256 ms  1.024 ms  2 ms\n");
    for (unsigned i = 0; i < 2; i++) {
        double s = fd_cca_shortest_sync_us(rates[i]);
        printf("%6u   %7.0f us     ", rates[i], s);
        for (unsigned j = 0; j < 3; j++)
            printf("  %u       ", fd_cca_auto_min_busy(blocks_ms[j] * 1e3,
                                                     FD_CCA_PULSE_US, s));
        printf("\n");
    }
    CHECK(fabs(fd_cca_shortest_sync_us(62500) - 2400.0) < 1e-6, "%.1f",
          fd_cca_shortest_sync_us(62500));
    CHECK(fd_cca_auto_min_busy(256.0, FD_CCA_PULSE_US, 2400.0) == 3, "hw");
    CHECK(fd_cca_auto_min_busy(1024.0, FD_CCA_PULSE_US, 2400.0) == 1, "1 ms");
    CHECK(fd_cca_auto_min_busy(256.0, FD_CCA_PULSE_US, 0.0) == 3, "no sync");
}

int main(int argc, char **argv)
{
    t_table();
    if (argc > 1 && !strcmp(argv[1], "table"))
        return failures ? EXIT_FAILURE : EXIT_SUCCESS;
    t_inputs();
    t_start_in_burst();
    t_gain_change();
    t_floor_white();
    t_pulses();
    t_tracking();
    t_weak_burst();
    t_sync_length();
    if (failures)
        fprintf(stderr, "%d check(s) failed\n", failures);
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
