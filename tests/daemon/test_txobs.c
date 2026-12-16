/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Observation of the station's own bursts (src/daemon/txobs.c) with a simulated
 * transceiver:
 *
 *   radio    a backend made in this file. While a burst is keyed its RX
 *            samples are the TX samples DELAY samples later plus the
 *            leak of the transmitter (and PA_LEAK more with the PA on),
 *            through a loop gain, rotated by the LO distance, with noise;
 *            in measurement mode those blocks are marked keyed. During a
 *            burst observed for the die temperature Q is the sensor
 *            value. An observed burst is keyed with the request of the
 *            helper protocol, and the answer to the "rx" after it is kept
 *            for fart_radio_obs_take(), as the keyer does. As a front end
 *            that observes the bursts itself (fe, as linht-m33) it keeps
 *            the samples of the burst, runs lib/otxcal on them and gives
 *            the OBS record back.
 *   helper   a shell script with the protocol of fart-linht-ctl ("tx
 *            observe", "rx"); NOOBS=1 answers as a helper without it,
 *            PABOOT=1 reports the PA on for a bootstrap burst.
 *   PHY      a modulator of random QPSK for the bootstrap burst.
 *
 * The station loop is the part of station_block() that the observation
 * uses: recv, fd_txobs_rx(), the TX block of a bootstrap burst,
 * fd_txobs_step(); tx_burst() is fd_txobs_key(), the burst and
 * fd_txobs_sent().
 */
#include <complex.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "fart/phy.h"
#include "log.h"
#include "radio_internal.h"
#include "station.h"

#define L       256u
#define RATE    250000u
#define DELAY   600u      /* TX index -> RX index through the radio      */
/* the window of the alsa backend with tx_cushion_us 1000 and tx_buffer_us
 * 1500 on the LinHT (alsa_sched.h), and what tx_buffer_us 3000 adds */
#define WIN_MIN_US 1768u
#define WIN_MAX_US 3304u
#define BUF3000_US 1536u
#define FE_DELAY 40u      /* the same in a front end of one clock (fe)    */
#define LEAD    200u      /* keyed this long before the first sample     */
#define NMAX    (1u << 22)

static int failures;
#define CHECK(cond, ...)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            failures++;                                                    \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);           \
            fprintf(stderr, __VA_ARGS__);                                  \
            fprintf(stderr, "\n");                                         \
        }                                                                  \
    } while (0)

struct sim_radio {
    struct fart_radio base;
    fart_radio_ctl_t *ctl;       /* the helper                         */
    bool measure;
    unsigned measure_calls;      /* fart_radio_set_measure() of fartd  */
    uint64_t blocks, seed;
    double complex leak;         /* carrier of the transmitter, PHY FS */
    double complex pa_leak;      /* ... added with the PA on           */
    double other;                /* another station on the channel     */
    double glitch;               /* in samples 10..40 of a burst       */
    fart_cf32_t tx[NMAX];        /* by TX sample index                 */
    uint64_t b0, b1;             /* the burst: [b0, b1) of TX indices  */
    fart_cf32_t rx[L];
    /* the observation of the next burst (fart_radio_observe()) */
    bool obs_pending;
    struct fart_radio_obs obs_req;
    struct otx_config obs_cfg;
    unsigned obs_requests;
    bool obs_on;                 /* the observed burst is keyed        */
    bool obs_forget;             /* cancelled on air: no answer kept   */
    bool lose_key;               /* a request that no key takes        */
    unsigned cancels;            /* fart_radio_obs_cancel()            */
    uint32_t win_min_us, win_max_us; /* fart_radio_info.tx_delay_*     */
    uint8_t obs_kind;
    bool obs_pa;                 /* the helper said pa=1               */
    char reply[64];
    bool have_reply;
    /* fe: the front end observes */
    bool fe;
    uint64_t delay;
    bool obs_bound, have_rec;
    uint8_t obs_status;          /* FART_FE_OBS_* of the next result   */
    uint64_t obs_b0;             /* first sample of the observed burst */
    size_t obs_ntx, obs_nrx;
    otx_c32 obs_tx[1024], obs_rx[1024 + 129];
    struct fart_fe_obs_rec rec;
};

static double gauss(uint64_t *s)
{
    double u, v;

    *s = *s * 6364136223846793005ull + 1442695040888963407ull;
    u = ((double)(*s >> 11) + 1.0) / 9007199254740993.0;
    *s = *s * 6364136223846793005ull + 1442695040888963407ull;
    v = (double)(*s >> 11) / 9007199254740992.0;
    return sqrt(-2.0 * log(u)) * cos(2.0 * M_PI * v);
}

static int sim_get_info(fart_radio_t *r, struct fart_radio_info *info)
{
    const struct sim_radio *z = (const struct sim_radio *)r;

    memset(info, 0, sizeof(*info));
    info->sample_rate = RATE;
    info->radio_rate = RATE;
    info->block_len = L;
    info->tx_delay_min_us = z->win_min_us;
    info->tx_delay_max_us = z->win_max_us;
    return 0;
}

static int sim_fd(fart_radio_t *r)
{
    (void)r;
    return -1;
}

/* fe: the result of the observed burst, as m33_obs.c on the M33 */
static void sim_obs_done(struct sim_radio *z)
{
    struct otx_job j;
    struct otx_result res;
    otx_c32 mean, sd;

    memset(&z->rec, 0, sizeof(z->rec));
    z->rec.burst = 1;
    z->rec.status = z->obs_status;
    z->rec.kind = z->obs_kind;
    if (z->obs_status == FART_FE_OBS_DONE && z->obs_kind == FART_RADIO_OBS_TEMP) {
        z->rec.n = otx_sensor_mean(z->obs_rx, z->obs_nrx, &mean, &sd);
        z->rec.v.temp.mean_i = mean.re;
        z->rec.v.temp.mean_q = mean.im;
        z->rec.v.temp.sd_q = sd.im;
    } else if (z->obs_status == FART_FE_OBS_DONE) {
        const otx_c32 pair = { z->obs_req.pair_i, z->obs_req.pair_q };

        otx_job_begin(&j, &z->obs_cfg, pair, z->obs_tx, z->obs_ntx, z->obs_rx, z->obs_nrx);
        while (otx_job_step(&j, 64, 4096, &res))
            ;
        z->rec.flags = res.flags;
        z->rec.lag = res.lag;
        z->rec.n = res.n_used;
        z->rec.peak = res.peak;
        z->rec.v.txdc.residual_i = res.residual.re;
        z->rec.v.txdc.residual_q = res.residual.im;
        z->rec.v.txdc.gain_i = res.gain.re;
        z->rec.v.txdc.gain_q = res.gain.im;
        z->rec.v.txdc.evm = res.evm;
    }
    z->obs_bound = false;
    z->have_rec = true;
}

static int sim_recv(fart_radio_t *r, struct fart_radio_block *blk)
{
    struct sim_radio *z = (struct sim_radio *)r;
    const double complex g = 0.01 * cexp(0.7 * I);
    const uint64_t D = z->delay;
    const bool temp = z->obs_on && z->obs_kind == FART_RADIO_OBS_TEMP;
    const double complex leak = z->leak + (z->obs_pa ? z->pa_leak : 0);
    bool keyed = false;

    blk->sample_index = z->blocks * L;
    blk->iq = z->rx;
    for (unsigned i = 0; i < L; i++) {
        uint64_t k = blk->sample_index + i;
        double complex y = 0;

        if (z->b1 > z->b0 && k + LEAD >= z->b0 + D && k < z->b1 + D) {
            uint64_t t = k - D;
            double complex x = t >= z->b0 && t < z->b1 ? z->tx[t] : 0;

            /* the RX LO 1/8 of the rate above the TX LO */
            y = g * (x + leak) * cexp(-2.0 * M_PI * 0.125 * (double)k * I);
            y += 3e-6 * (gauss(&z->seed) + I * gauss(&z->seed));
            y += z->other * (gauss(&z->seed) + I * gauss(&z->seed));
            if (t >= z->b0 + 10 && t < z->b0 + 40)  /* the helper's writes */
                y += z->glitch * (gauss(&z->seed) + I * gauss(&z->seed));
            if (temp)   /* the sensor on Q, I near 0 */
                y = 0.001 + 0.7 * I + 1e-5 * (gauss(&z->seed) + I * gauss(&z->seed));
            keyed = true;
        }
        z->rx[i] = (fart_cf32_t)y;
        if (z->obs_bound) {
            const int64_t j = (int64_t)k - ((int64_t)z->obs_b0 + z->obs_cfg.lag_min);
            const size_t need = z->obs_ntx + (size_t)(z->obs_cfg.lag_max -
                                                      z->obs_cfg.lag_min) + 1;

            if (j >= 0 && (size_t)j < need) {
                z->obs_rx[j].re = (float)creal(y);
                z->obs_rx[j].im = (float)cimag(y);
                z->obs_nrx = (size_t)j + 1;
                if (z->obs_nrx == need)
                    sim_obs_done(z);
            }
        }
    }
    /* the end of an observed burst: "rx", and its answer kept */
    if (z->obs_on && blk->sample_index + L >= z->b1 + D + LEAD) {
        if (fart_radio_ctl_request(z->ctl, "rx", z->reply, sizeof(z->reply)) != 0)
            snprintf(z->reply, sizeof(z->reply), "pa=0 err=rx");
        z->obs_on = false;
        z->obs_pa = false;
        z->have_reply = !z->obs_forget;
        z->obs_forget = false;
    }
    /* a front end marks no block keyed */
    blk->blanked = keyed && (!z->measure || z->fe);
    blk->keyed = keyed && z->measure && !z->fe;
    if (blk->blanked)
        memset(z->rx, 0, sizeof(z->rx));
    z->blocks++;
    return 0;
}

static int sim_send(fart_radio_t *r, bool tx_active, const fart_cf32_t *iq)
{
    (void)r;
    (void)tx_active;
    (void)iq;
    return 0;
}

static int sim_send_burst(fart_radio_t *r, fart_sample_t start,
                          const fart_cf32_t *iq, size_t n, bool first,
                          bool last)
{
    struct sim_radio *z = (struct sim_radio *)r;
    char req[48], reply[64];

    (void)first;
    (void)last;
    memcpy(&z->tx[start], iq, n * sizeof(*iq));
    z->b0 = start;
    z->b1 = start + n;
    if (!z->obs_pending || z->lose_key)
        return 0;
    /* the key of the observed burst, as the keyer sends it */
    z->obs_pending = false;
    if (z->obs_req.kind == FART_RADIO_OBS_TEMP)
        snprintf(req, sizeof(req), "tx observe temp");
    else
        snprintf(req, sizeof(req), "tx observe %s%u",
                 z->obs_req.kind == FART_RADIO_OBS_BOOT ? "boot " : "",
                 z->obs_req.lo_steps);
    fart_radio_ctl_request(z->ctl, req, reply, sizeof(reply));
    z->obs_on = true;
    z->obs_kind = z->obs_req.kind;
    z->obs_pa = z->obs_kind != FART_RADIO_OBS_BOOT;
    if (z->fe) {
        z->obs_bound = true;
        z->obs_b0 = start;
        z->obs_ntx = n < 1024 ? n : 1024;
        z->obs_nrx = 0;
        for (size_t i = 0; i < z->obs_ntx; i++) {
            z->obs_tx[i].re = crealf(iq[i]);
            z->obs_tx[i].im = cimagf(iq[i]);
        }
    }
    return 0;
}

static int sim_observe(fart_radio_t *r, const struct fart_radio_obs *o)
{
    struct sim_radio *z = (struct sim_radio *)r;

    if (!o)
        return 0;
    z->obs_req = *o;
    if (o->cfg)
        z->obs_cfg = *o->cfg;
    z->obs_pending = true;
    z->have_reply = false;
    z->have_rec = false;
    z->obs_requests++;
    return 0;
}

static int sim_obs_take(fart_radio_t *r, char *reply, size_t cap,
                        struct fart_fe_obs_rec *fe)
{
    struct sim_radio *z = (struct sim_radio *)r;

    if (!z->have_reply || (z->fe && !z->have_rec))
        return 0;
    snprintf(reply, cap, "%s", z->reply);
    if (z->fe)
        *fe = z->rec;
    z->have_reply = z->have_rec = false;
    return 1;
}

static void sim_obs_cancel(fart_radio_t *r)
{
    struct sim_radio *z = (struct sim_radio *)r;

    z->obs_pending = false;
    z->obs_forget = z->obs_on;
    z->have_reply = false;
    z->cancels++;
}

static int sim_set_measure(fart_radio_t *r, bool on)
{
    struct sim_radio *z = (struct sim_radio *)r;

    if (z->fe) {
        errno = ENOTSUP;
        return -1;
    }
    z->measure = on;
    z->measure_calls++;
    return 0;
}

static void sim_close(fart_radio_t *r)
{
    (void)r;
}

static const struct fart_radio_ops sim_ops = {
    .get_info = sim_get_info, .fd = sim_fd, .recv = sim_recv,
    .send = sim_send, .send_burst = sim_send_burst, .close = sim_close,
    .set_measure = sim_set_measure,
    .observe = sim_observe, .obs_take = sim_obs_take,
    .obs_cancel = sim_obs_cancel,
};

/* random QPSK at 0.39 per component */
static uint64_t qpsk_seed = 99;

static void qpsk(fart_cf32_t *x, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        qpsk_seed = qpsk_seed * 6364136223846793005ull + 1442695040888963407ull;
        x[i] = (fart_cf32_t)(0.39 * ((qpsk_seed >> 40) & 1 ? 1 : -1) +
                             0.39 * I * ((qpsk_seed >> 41) & 1 ? 1 : -1));
    }
}

static long phy_modulate(fart_phy_t *p, const uint8_t *frame, size_t len,
                         fart_cf32_t *out, size_t cap)
{
    (void)p;
    (void)frame;
    if (cap < len * 40)
        return -1;
    qpsk(out, len * 40);
    return (long)(len * 40);
}

static const struct fart_phy_ops phy_ops = { .modulate = phy_modulate };
static struct fart_phy phy = { &phy_ops };

static const char helper[] =
    "echo ready\n"
    "obs=0; pa=0\n"
    "while read cmd a b c; do\n"
    "  case \"$cmd $a\" in\n"
    "    'observe ') if [ -n \"$NOOBS\" ]; then echo 'err unknown request';\n"
    "        else echo ok; fi ;;\n"
    "    'tx observe') obs=1; pa=1;\n"
    "        if [ \"$b\" = boot ] && [ -z \"$PABOOT\" ]; then pa=0; fi;\n"
    "        echo ok ;;\n"
    "    'rx ') if [ $obs = 1 ] && [ -e \"$JOIN\" ]; then rm -f \"$JOIN\";\n"
    "            echo 'ok pa=0 err=join';\n"
    "        elif [ $obs = 1 ]; then echo \"ok pa=$pa err=-\"; else echo ok; fi;\n"
    "        obs=0 ;;\n"
    "    *) echo ok ;;\n"
    "  esac\n"
    "done\n";

static char dir[] = "/tmp/fart-txobs.XXXXXX";

static struct fd_station *station(struct sim_radio *z, const char *env)
{
    struct fd_station *st = calloc(1, sizeof(*st));
    char cmd[400];

    st->cfg.tx_dc_every = 3;
    st->cfg.tx_dc_lo_steps = 1024;
    st->cfg.tx_dc_boot_shots = 8;
    snprintf(st->cfg.tx_dc_store, sizeof(st->cfg.tx_dc_store), "%s/txdc.tsv",
             dir);
    snprintf(st->cfg.tx_dc_log, sizeof(st->cfg.tx_dc_log), "%s/obs.tsv", dir);
    st->cfg.die_temp_s = 3600;
    st->cfg.tx_level = 0.5;
    snprintf(st->cfg.txpower_levels, sizeof(st->cfg.txpower_levels),
             "est:0:-7.5:-9:no, 17:1:-27.5:-9:yes");
    st->ntxlevel = (unsigned)fd_txpower_parse(st->cfg.txpower_levels, 0.5, 0,
                                              st->txlevel);
    st->txidx = 1;
    z->base.ops = &sim_ops;
    z->seed = 5;
    if (!z->delay)
        z->delay = z->fe ? FE_DELAY : DELAY;
    if (!z->win_max_us) {
        z->win_min_us = WIN_MIN_US;
        z->win_max_us = WIN_MAX_US;
    }
    snprintf(cmd, sizeof(cmd), "%s JOIN=%s/join sh %s/helper.sh", env, dir, dir);
    st->radio_ctl = fart_radio_ctl_cmd_open(cmd, 5000);
    z->ctl = st->radio_ctl;
    st->radio = &z->base;
    st->fe_remote = z->fe;
    st->phy = &phy;
    st->burst_cap = 65536;
    st->burst = calloc(st->burst_cap, sizeof(fart_cf32_t));
    fart_radio_get_info(st->radio, &st->info);
    st->zeros = calloc(L, sizeof(fart_cf32_t));
    st->tx_enable = true;
    st->idle_blocks = 1000;     /* nothing sent for a long time */
    if (!st->radio_ctl) {
        fprintf(stderr, "station set-up failed\n");
        exit(1);
    }
    fd_txobs_start(st);
    return st;
}

static void station_free(struct fd_station *st)
{
    fd_txobs_stop(st);
    st->radio_ctl->ops->close(st->radio_ctl);
    free(st->burst);
    free(st->zeros);
    free(st);
}

/* One block of the station loop; returns true when the PHY got silence. */
static bool block(struct fd_station *st)
{
    struct fart_radio_block blk;
    bool own;

    fart_radio_recv(st->radio, &blk);
    st->idx_end = blk.sample_index + L;
    own = fd_txobs_rx(st, &blk);
    st->prev_blanked = blk.blanked || own;
    if (st->burst_active) {
        st->burst_pos += L;
        st->idle_blocks = 0;
        if (st->burst_pos >= st->burst_len) {
            st->burst_active = false;
            st->burst_cal = false;  /* station_block(): no tx_done */
        }
    } else {
        st->idle_blocks++;
    }
    fd_txobs_step(st);
    fart_radio_send(st->radio, false, NULL);
    return own;
}

/* Blocks until the observation is back in idle. */
static unsigned settle(struct fd_station *st)
{
    unsigned silent = 0;

    for (int i = 0; i < 400; i++) {
        silent += block(st);
        if (!st->burst_active && st->txobs.state == FD_TXOBS_IDLE)
            break;
    }
    return silent;
}

/* A burst of the MAC of n samples, as tx_burst() hands it over. */
static void burst(struct fd_station *st, struct sim_radio *z, size_t n)
{
    static fart_cf32_t x[8192];
    fart_cf32_t dc;

    CHECK(fd_txobs_ok(st), "a burst only with a pair");
    dc = fd_txobs_pair(st);
    fd_txobs_key(st, dc, n);
    qpsk(x, n);
    for (size_t i = 0; i < n; i++)
        x[i] += dc;
    sim_send_burst(&z->base, st->idx_end, x, n, true, true);
    fd_txobs_sent(st, x, n, st->idx_end, 0);
}

/* The carrier on the air with the pair now: with the PA on, or of the
 * loop-back alone (the PA held off). */
static double carrier(struct fd_station *st, struct sim_radio *z, bool pa)
{
    return cabs(z->leak + (pa ? z->pa_leak : 0) + fd_txobs_pair(st));
}

/* Rows of the observation log. */
static int log_rows(const char *kind)
{
    char path[300], line[400];
    int n = 0;
    FILE *f;

    snprintf(path, sizeof(path), "%s/obs.tsv", dir);
    f = fopen(path, "r");
    if (!f)
        return -1;
    while (fgets(line, sizeof(line), f))
        if (line[0] != '#' && strstr(line, kind))
            n++;
    fclose(f);
    return n;
}

static void test_boot_track(void)
{
    struct sim_radio *z = calloc(1, sizeof(*z));
    struct fd_station *st;
    struct fd_txobs_slot *s;
    struct stat sb;
    unsigned silent, observed;
    char path[300];

    snprintf(path, sizeof(path), "%s/txdc.tsv", dir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/obs.tsv", dir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/txdc.tsv", dir);
    z->leak = 0.6 * cexp(1.0 * I);
    z->pa_leak = 0.006 * cexp(2.0 * I);   /* what the PA adds: 1 % */
    st = station(z, "");
    CHECK(st->txobs.on && !st->txobs.fe, "online on, observed in fartd");
    CHECK(!fd_txobs_ok(st), "no burst without a pair");
    CHECK(!strcmp(fd_txobs_status(st), "none"), "status none");

    /* a busy channel: no bootstrap */
    st->busy = true;
    block(st);
    CHECK(st->txobs.n_boot == 0, "no bootstrap on a busy channel");
    st->busy = false;

    block(st);
    CHECK(st->txobs.n_boot == 1 && st->burst_active && st->burst_cal &&
          fd_txobs_medium(st) && z->measure,
          "bootstrap burst sent (%s)", st->txobs.err);
    silent = settle(st);
    s = fd_txobs_slot_now(st);
    /* eight shots: after the first the pair of it, no burst yet */
    CHECK(s->trk.state == OTX_BOOT && s->trk.shots == 1 && !fd_txobs_ok(st),
          "shot 1 taken (%s, %s)", fd_txobs_track_name(s->trk.state), st->txobs.err);
    CHECK(carrier(st, z, false) < 0.01, "carrier after shot 1 %.5f", carrier(st, z, false));
    for (int i = 0; i < 20 && s->trk.state == OTX_BOOT; i++) {
        /* a busy channel holds the next shot back */
        st->busy = i == 3;
        block(st);
        st->busy = false;
        silent += settle(st);
    }
    CHECK(s->trk.state == OTX_CONVERGE && st->txobs.n_boot == 8,
          "bootstrap gave a pair after 8 shots (%llu, %s, flags 0x%x)",
          (unsigned long long)st->txobs.n_boot, st->txobs.err, s->trk.last_flags);
    CHECK(carrier(st, z, false) < 0.001, "carrier of the loop-back after the bootstrap "
          "%.5f", carrier(st, z, false));
    CHECK(silent >= 2 && !z->measure, "%u blocks silent, mode off", silent);
    CHECK(fd_txobs_ok(st), "bursts allowed");

    /* CONVERGE: every burst is observed, through the PA, whose leak the
     * first result takes in whole; TRACK after 16 results */
    for (int i = 0; i < 20 && s->trk.state == OTX_CONVERGE; i++) {
        observed = (unsigned)st->txobs.n_observed;
        burst(st, z, 3000);
        settle(st);
        CHECK(st->txobs.n_observed == observed + 1, "burst %d observed (%s)", i,
              st->txobs.err);
    }
    CHECK(s->trk.state == OTX_TRACK && s->n_ok == 8 + 16, "converged (%s, %llu)",
          fd_txobs_track_name(s->trk.state), (unsigned long long)s->n_ok);
    CHECK(carrier(st, z, true) < 0.0005, "carrier with the PA %.6f", carrier(st, z, true));
    CHECK(stat(path, &sb) == 0 && sb.st_size > 60, "pair stored at the convergence");

    /* TRACK: every 3rd burst */
    observed = (unsigned)st->txobs.n_observed;
    for (int i = 0; i < 9; i++) {
        burst(st, z, 2000);
        settle(st);
    }
    CHECK(st->txobs.n_observed - observed == 3, "%llu of 9 observed",
          (unsigned long long)(st->txobs.n_observed - observed));

    /* a marked burst that goes on from the tail of the one before it:
     * not observed, no fault, the next burst is marked at once */
    {
        char join[300];
        unsigned long long dropped = st->txobs.n_dropped;
        FILE *f;
        int n = 0;

        snprintf(join, sizeof(join), "%s/join", dir);
        f = fopen(join, "w");
        CHECK(f != NULL, "join flag");
        if (f)
            fclose(f);
        while (access(join, F_OK) == 0 && n++ < 6) {
            burst(st, z, 2000);
            settle(st);
        }
        CHECK(access(join, F_OK) != 0, "the helper answered err=join");
        CHECK(st->txobs.n_dropped == dropped && st->txobs.retry_ms <= fd_mono_ms(),
              "a join is no fault and has no backoff (%s)", st->txobs.err);
        observed = (unsigned)st->txobs.n_observed;
        burst(st, z, 2000);
        settle(st);
        CHECK(st->txobs.n_observed == observed + 1, "the burst after a join observed");
    }

    /* the helper sets the receiver up in the first samples of a burst
     * that follows its key closely: they are not in the fit */
    {
        unsigned long long rejected = st->txobs.n_rejected;

        z->glitch = 0.03;   /* 10 dB above the signal of 0.01 */
        observed = (unsigned)st->txobs.n_observed;
        for (int i = 0; i < 6; i++) {
            burst(st, z, 516);
            settle(st);
        }
        z->glitch = 0;
        CHECK(st->txobs.n_observed > observed && st->txobs.n_rejected == rejected,
              "a glitch at the start of short bursts: %llu observed, %llu rejected (%s)",
              (unsigned long long)(st->txobs.n_observed - observed),
              (unsigned long long)(st->txobs.n_rejected - rejected), st->txobs.err);
    }

    /* the die temperature rides on a burst that is not observed for the
     * pair, also a short one (a block ack): the sensor is found by its
     * level */
    st->txobs.temp.next_ms = 0;
    observed = (unsigned)st->txobs.n_observed;
    {
        const unsigned long long rejected = st->txobs.n_rejected,
                                 dropped = st->txobs.n_dropped;
        const double retry = st->txobs.retry_ms;

        for (int i = 0; i < 3 && !st->txobs.temp.valid; i++) {
            burst(st, z, 600);
            settle(st);
        }
    CHECK(st->txobs.temp.valid && fabs(st->txobs.temp.code - 179.2) < 0.01 &&
          st->txobs.temp.next_ms > fd_mono_ms() + 3000e3 &&
          st->txobs.temp.n_read == 1,
          "die temperature: code %.3f (%s)", st->txobs.temp.code, st->txobs.temp.err);
    /* the reading leaves the counters and the retry of TX DC alone */
    CHECK(st->txobs.n_observed == observed && st->txobs.n_rejected == rejected &&
          st->txobs.n_dropped == dropped && st->txobs.retry_ms == retry,
          "the die temperature touched the TX DC observation");
    }

    /* a step of the leak: followed as the mean of the estimates, so the
     * part left falls as 1 / (estimates since the bootstrap) */
    z->leak *= 1.002 * cexp(0.002 * I);
    {
        const double before = carrier(st, z, true);

        for (int i = 0; i < 300; i++) {
            burst(st, z, 2000);
            settle(st);
        }
        CHECK(carrier(st, z, true) < 0.0005 && carrier(st, z, true) < before / 3,
              "carrier after the step %.6f, %.6f before", carrier(st, z, true), before);
    }
    station_free(st);
    CHECK(log_rows("\tboot\t") == 8 && log_rows("\ttxdc\t") >= 16 + 3 + 100 &&
          log_rows("\ttemp\t") == 1, "the log: %d boot, %d txdc, %d temp rows",
          log_rows("\tboot\t"), log_rows("\ttxdc\t"), log_rows("\ttemp\t"));

    /* a new start: the stored pair is the seed of the bootstrap, whose
     * first shot sees only the residual of the PA */
    st = station(z, "");
    s = fd_txobs_slot_now(st);
    CHECK(s->trk.state == OTX_NONE && !fd_txobs_ok(st) && carrier(st, z, true) < 0.001,
          "stored pair as the seed (%s), carrier %.6f",
          fd_txobs_track_name(s->trk.state), carrier(st, z, true));
    for (int i = 0; i < 20 && !fd_txobs_ok(st); i++) {
        block(st);
        settle(st);
    }
    CHECK(st->txobs.n_boot == 8 && s->trk.state == OTX_CONVERGE &&
          carrier(st, z, false) < 0.001, "bootstrap from the seed: %llu shots, carrier %.6f",
          (unsigned long long)st->txobs.n_boot, carrier(st, z, false));
    station_free(st);
    free(z);
}

static void test_failures(void)
{
    struct sim_radio *z = calloc(1, sizeof(*z));
    struct fd_station *st;
    struct fd_txobs_slot *s;
    char path[300];

    snprintf(path, sizeof(path), "%s/txdc.tsv", dir);
    unlink(path);

    /* another station on top of the bootstrap burst: rejected, the next
     * shot after the backoff */
    z->leak = 0.6 * cexp(1.0 * I);
    st = station(z, "");
    z->other = 0.01;
    block(st);
    settle(st);
    s = fd_txobs_slot_now(st);
    CHECK(st->txobs.n_boot == 1 && st->txobs.n_rejected == 1 && !fd_txobs_ok(st) &&
          st->txobs.retry_ms > fd_mono_ms(),
          "a disturbed bootstrap gives no pair (flags 0x%x)", s->trk.last_flags);
    block(st);
    CHECK(st->txobs.n_boot == 1, "no shot in the backoff");
    station_free(st);
    z->other = 0;

    /* a bootstrap burst with the PA on: dropped */
    st = station(z, "PABOOT=1");
    block(st);
    settle(st);
    CHECK(st->txobs.n_dropped == 1 && strstr(st->txobs.err, "PA on") &&
          !fd_txobs_ok(st), "bootstrap with the PA on dropped (%s)", st->txobs.err);
    station_free(st);

    /* a helper without "tx observe": off, the pairs of tx_dc */
    st = station(z, "NOOBS=1");
    block(st);
    CHECK(!st->txobs.can && !st->txobs.on && st->txobs.n_boot == 0 &&
          fd_txobs_ok(st) && !strcmp(fd_txobs_status(st), "off"),
          "unsupported: off, bursts with tx_dc");
    station_free(st);

    /* the LO distance follows the stream rate: at most a quarter of it */
    st = station(z, "");
    CHECK(fd_txobs_lo_steps(st) == 1024, "250 kS/s: 1024 steps");
    st->info.sample_rate = 125000;
    CHECK(fd_txobs_lo_steps(st) == 1024, "125 kS/s: 1024 steps");
    st->info.sample_rate = 62500;
    CHECK(fd_txobs_lo_steps(st) == 512, "62.5 kS/s: 512 steps (%ld)",
          fd_txobs_lo_steps(st));
    st->txobs.lo_steps = 300;
    CHECK(fd_txobs_lo_steps(st) == 300, "a smaller tx_dc_lo_steps stays");
    st->info.sample_rate = RATE;
    station_free(st);

    /* a radio without an RF path helper cannot observe: off, the pairs of
     * tx_dc stay */
    st = calloc(1, sizeof(*st));
    fd_txobs_start(st);
    CHECK(!st->txobs.on && fd_txobs_ok(st) && fd_txobs_slot_now(st) == NULL,
          "no helper: off");
    free(st);
    free(z);
}

/* tx_dc_every = 0 turns the online calibration off on a radio that can
 * observe: the bursts take the pairs of tx_dc, fartctl txdc I Q sets
 * them, and the die temperature is still read. */
static void test_off(void)
{
    struct sim_radio *z = calloc(1, sizeof(*z));
    struct fd_station *st;
    char cmd[64], out[512];

    z->leak = 0.6 * cexp(1.0 * I);
    st = station(z, "");
    fd_txobs_stop(st);
    st->cfg.tx_dc_every = 0;
    fd_txobs_start(st);
    CHECK(st->txobs.can && !st->txobs.on && fd_txobs_ok(st) &&
          !strcmp(fd_txobs_status(st), "off") && st->txobs.temp.every_ms > 0,
          "tx_dc_every 0: off, the die temperature stays");
    block(st);
    CHECK(st->txobs.n_boot == 0 && st->txobs.state == FD_TXOBS_IDLE,
          "tx_dc_every 0: no bootstrap");
    snprintf(cmd, sizeof(cmd), "txdc 0.01 -0.02");
    fd_ctl_exec(st, cmd, out, sizeof(out));
    CHECK(strstr(out, "txdc.i=0.010000") && strstr(out, "txdc.q=-0.020000") &&
          !strstr(out, "error"), "tx_dc_every 0: txdc I Q applies (%s)", out);
    CHECK(fabsf(crealf(fart_rf_txdc_get(&st->txdc, st->txidx)) - 0.01f) < 1e-6f,
          "the pair of tx_dc is the one set");
    station_free(st);

    /* with the calibration on, txdc I Q is refused and names the key */
    st = station(z, "");
    snprintf(cmd, sizeof(cmd), "txdc 0.01 -0.02");
    fd_ctl_exec(st, cmd, out, sizeof(out));
    CHECK(strstr(out, "error") && strstr(out, "tx_dc_every = 0"),
          "on: txdc I Q refused (%s)", out);
    station_free(st);
    free(z);
}

/* The store: a version line, then tab separated rows. A file without the
 * version line gives no seeds, and a row is the seed of the slot whose
 * level and gains it names. */
static void test_store(void)
{
    struct sim_radio *z = calloc(1, sizeof(*z));
    struct fd_station *st;
    struct fd_txobs_slot *s;
    char path[300], line[200];
    FILE *f;

    snprintf(path, sizeof(path), "%s/txdc.tsv", dir);
    for (int magic = 0; magic < 2; magic++) {
        f = fopen(path, "w");
        if (!f) {
            CHECK(0, "store %s", path);
            break;
        }
        if (magic)
            fprintf(f, "# fartd tx_dc_store 1\n");
        /* level 1 of station(): PA on, mixer -27.5 dB, DAC -9 dB */
        fprintf(f, "# level\tpa\tmixer_db\tdac_db\tlo_hz\trate\t"
                   "radio_rate\tpair_i\tpair_q\n"
                   "1\t1\t-27.5\t-9\t0\t%u\t%u\t0.1000000\t-0.2000000\n"
                   "1\t1\t-30.0\t-9\t0\t%u\t%u\t0.3000000\t0.3000000\n",
                RATE, RATE, RATE, RATE);
        fclose(f);
        st = station(z, "");
        s = fd_txobs_slot_now(st);
        CHECK(magic ? (st->txobs.nslot == 2 && s->trk.pair.re == 0.1f &&
                       s->trk.pair.im == -0.2f)
                    : (st->txobs.nslot == 1 && s->trk.pair.re == 0.0f &&
                       s->trk.pair.im == 0.0f),
              "%s version line: %u slots, seed %f%+fj", magic ? "with" : "without",
              st->txobs.nslot, (double)s->trk.pair.re, (double)s->trk.pair.im);
        fd_txobs_save(st);
        f = fopen(path, "r");
        CHECK(f && fgets(line, sizeof(line), f) &&
              !strcmp(line, "# fartd tx_dc_store 1\n"), "the version line written");
        if (f && magic) {
            while (fgets(line, sizeof(line), f) && line[0] == '#')
                ;
            CHECK(!strncmp(line, "1\t1\t-27.5\t-9\t", 13), "a tab separated row: %s",
                  line);
        }
        if (f)
            fclose(f);
        if (magic) {
            /* the txslot rows show the whole key of a slot */
            char cmd[16] = "txobs", out[4096];

            fd_ctl_exec(st, cmd, out, sizeof(out));
            CHECK(strstr(out, "txslot level=1 pa=1 mixer_db=-27.5 dac_db=-9 "
                              "lo_hz=0 rate=250000 radio_rate=250000 ") &&
                  strstr(out, "txslot level=1 pa=1 mixer_db=-30.0 dac_db=-9 "),
                  "txslot rows: %s", out);
        }
        station_free(st);
    }
    unlink(path);
    free(z);
}

/* With every slot in use, a new radio state takes the slot unused
 * longest, but never the slot of the running observation, whose result
 * would otherwise go to the new state. */
static void test_evict(void)
{
    struct sim_radio *z = calloc(1, sizeof(*z));
    struct fd_station *st;
    struct fd_txobs_slot *s;
    char path[300];

    snprintf(path, sizeof(path), "%s/txdc.tsv", dir);
    unlink(path);
    st = station(z, "");
    for (unsigned i = 0; i < FD_TXOBS_SLOTS; i++) {
        st->cfg.center_hz = 1000.0 * i;
        s = fd_txobs_slot_now(st);
        s->last_tx_ms = 100.0 + i;
    }
    CHECK(st->txobs.nslot == FD_TXOBS_SLOTS, "%u slots", st->txobs.nslot);
    /* slot 0 is the oldest and is being observed */
    st->txobs.cur = 0;
    st->cfg.center_hz = 1e6;
    s = fd_txobs_slot_now(st);
    CHECK(s == &st->txobs.slot[1] && st->txobs.slot[0].lo_hz == 0.0,
          "the observed slot stays, the next oldest gives way (slot %d)",
          (int)(s - st->txobs.slot));
    s->last_tx_ms = 1000.0;
    /* without an observation the oldest gives way */
    st->txobs.cur = -1;
    st->cfg.center_hz = 2e6;
    s = fd_txobs_slot_now(st);
    CHECK(s == &st->txobs.slot[0], "the oldest gives way (slot %d)",
          (int)(s - st->txobs.slot));
    st->txobs.cur = -1;
    st->txobs.on = false;      /* nothing to store */
    station_free(st);
    unlink(path);
    free(z);
}

/* Bootstrap shots until the slot has a pair or `max` shots were taken,
 * without the backoff of RETRY_MS after a rejected one. */
static void boot_until_pair(struct fd_station *st, unsigned max)
{
    for (unsigned i = 0; i < max && !fd_txobs_ok(st); i++) {
        const uint64_t shots = st->txobs.n_boot;

        st->txobs.retry_ms = 0;
        /* the next shot when the RF path is free (radio_free()) */
        for (int j = 0; j < 20 && st->txobs.n_boot == shots; j++)
            block(st);
        settle(st);
    }
}

/* The delay window comes from the backend: a playback buffer of 3000 us
 * puts the burst 1536 us later, and the window of the backend with it. */
static void test_window(void)
{
    struct sim_radio *z = calloc(1, sizeof(*z));
    struct fd_station *st;
    struct fd_txobs_slot *s;
    char path[300];

    snprintf(path, sizeof(path), "%s/txdc.tsv", dir);
    unlink(path);
    z->leak = 0.6 * cexp(1.0 * I);
    z->delay = DELAY + BUF3000_US * (RATE / 1000u) / 1000u;
    z->win_min_us = WIN_MIN_US + BUF3000_US;
    z->win_max_us = WIN_MAX_US + BUF3000_US;
    st = station(z, "");
    s = fd_txobs_slot_now(st);
    CHECK(st->txobs.cfg.lag_min == 0, "nothing marked yet");
    boot_until_pair(st, 30);
    CHECK(s->trk.state == OTX_CONVERGE && st->txobs.n_boot == 8 &&
          st->txobs.cfg.lag_min == (int32_t)floor((WIN_MIN_US + BUF3000_US) * 1e-6 * RATE),
          "tx_buffer_us 3000: the window %d..%d, a pair after %llu shots (%s, "
          "flags 0x%x)", (int)st->txobs.cfg.lag_min, (int)st->txobs.cfg.lag_max,
          (unsigned long long)st->txobs.n_boot, st->txobs.err, s->trk.last_flags);
    station_free(st);

    /* a radio that hears its bursts but does not know their delay: off */
    unlink(path);
    st = station(z, "");
    fd_txobs_stop(st);
    st->info.tx_delay_min_us = st->info.tx_delay_max_us = 0;
    fd_txobs_start(st);
    CHECK(!st->txobs.can && !st->txobs.on && fd_txobs_ok(st),
          "no delay window from the radio: off");
    station_free(st);
    free(z);
}

/* A bootstrap whose shots all fail (here a delay window that does not
 * know the buffer of 3000 us): it starts again with every shot, and a
 * warning with the flags comes once per minute. */
static void test_boot_fail(void)
{
    struct sim_radio *z = calloc(1, sizeof(*z));
    struct fd_station *st;
    struct fd_txobs_slot *s;
    char path[300];
    double warned;

    snprintf(path, sizeof(path), "%s/txdc.tsv", dir);
    unlink(path);
    z->leak = 0.6 * cexp(1.0 * I);
    z->delay = DELAY + BUF3000_US * (RATE / 1000u) / 1000u;
    st = station(z, "");
    s = fd_txobs_slot_now(st);
    boot_until_pair(st, 7);
    CHECK(!fd_txobs_ok(st) && s->boot_fails == 7 && st->txobs.boot_warn_ms == 0,
          "7 failed shots, no warning yet (%u, flags 0x%x)", s->boot_fails,
          s->trk.last_flags);
    boot_until_pair(st, 1);
    warned = st->txobs.boot_warn_ms;
    CHECK(!fd_txobs_ok(st) && s->boot_fails == 8 && warned > fd_mono_ms() &&
          (s->trk.last_flags & (OTX_F_DELAY | OTX_F_EVM)),
          "8 failed shots: a warning (flags 0x%x)", s->trk.last_flags);
    boot_until_pair(st, 8);
    CHECK(!fd_txobs_ok(st) && s->boot_fails == 16 && st->txobs.boot_warn_ms == warned,
          "no second warning within a minute");
    station_free(st);
    unlink(path);
    free(z);
}

/* A stored pair that does not fit in the DAC at the tx_level now is no
 * seed: the bootstrap starts from 0. */
static void test_seed(void)
{
    struct sim_radio *z = calloc(1, sizeof(*z));
    const otx_c32 stored = { 0.9f, 0.4f };
    struct fd_station *st;
    struct fd_txobs_slot *s;
    char path[300];

    snprintf(path, sizeof(path), "%s/txdc.tsv", dir);
    unlink(path);
    z->leak = 0.6 * cexp(1.0 * I);
    for (int fits = 0; fits < 2; fits++) {
        st = station(z, "");
        s = fd_txobs_slot_now(st);
        s->trk.pair = stored;       /* as fd_txobs_load() leaves it */
        /* (1 + 0.9) 0.8 is above the full scale of the DAC, 0.95 not */
        st->cfg.tx_level = fits ? 0.5 : 0.8;
        block(st);
        CHECK(s->trk.state == OTX_BOOT &&
              s->trk.start.re == (fits ? stored.re : 0.0f) &&
              s->trk.start.im == (fits ? stored.im : 0.0f),
              "tx_level %.1f: the seed %f%+fj", st->cfg.tx_level,
              (double)s->trk.start.re, (double)s->trk.start.im);
        settle(st);
        station_free(st);
        unlink(path);
    }
    free(z);
}

/* A pair without room in the DAC is a reject of the tracker: after
 * rejects_max of them in a row a bootstrap from a stored seed goes on
 * from the pair 0, and the level stays without a pair. */
static void test_dac_room(void)
{
    struct sim_radio *z = calloc(1, sizeof(*z));
    const otx_c32 stored = { 0.1f, 0.0f };
    struct fd_station *st;
    struct fd_txobs_slot *s;
    char path[300];

    snprintf(path, sizeof(path), "%s/txdc.tsv", dir);
    unlink(path);
    /* the pair cancels 0.6: 0.6 sin(1) = 0.50 in Q, and (1 + 0.50) 0.8 is
     * above the full scale of the DAC, the seed (1 + 0.1) 0.8 not */
    z->leak = 0.6 * cexp(1.0 * I);
    st = station(z, "");
    st->cfg.tx_level = 0.8;
    s = fd_txobs_slot_now(st);
    s->trk.pair = stored;
    boot_until_pair(st, 7);
    CHECK(!fd_txobs_ok(st) && s->trk.state == OTX_BOOT &&
          s->trk.start.re == stored.re && (s->trk.last_flags & OTX_F_RANGE) &&
          strstr(st->txobs.err, "does not fit"),
          "7 pairs without room: still from the seed (%f, flags 0x%x, %s)",
          (double)s->trk.start.re, s->trk.last_flags, st->txobs.err);
    boot_until_pair(st, 1);
    CHECK(!fd_txobs_ok(st) && s->trk.state == OTX_BOOT &&
          s->trk.start.re == 0.0f && s->trk.start.im == 0.0f &&
          s->boot_fails == 8 && st->txobs.n_accepted == 0,
          "8 pairs without room: from the pair 0 (%f%+fj, %u fails)",
          (double)s->trk.start.re, (double)s->trk.start.im, s->boot_fails);
    station_free(st);
    unlink(path);
    free(z);
}

/* An observation given up before its burst reached the keyer: the
 * request goes away, so the next burst of the MAC is not a bootstrap
 * burst with the PA held off. */
static void test_cancel(void)
{
    struct sim_radio *z = calloc(1, sizeof(*z));
    struct fd_station *st;
    char path[300];

    snprintf(path, sizeof(path), "%s/txdc.tsv", dir);
    unlink(path);
    z->leak = 0.6 * cexp(1.0 * I);
    st = station(z, "");
    z->lose_key = true;
    block(st);
    settle(st);
    CHECK(st->txobs.n_boot == 1 && z->obs_pending && st->txobs.state == FD_TXOBS_WORK,
          "a bootstrap shot whose request no key took");
    st->txobs.state_ms = fd_mono_ms() - 3000.0;   /* no answer in time */
    block(st);
    CHECK(st->txobs.n_dropped == 1 && strstr(st->txobs.err, "no answer") &&
          z->cancels == 1 && !z->obs_pending && !st->txobs.marked,
          "dropped and cancelled (%s, %u)", st->txobs.err, z->cancels);
    z->lose_key = false;
    station_free(st);
    unlink(path);
    free(z);
}

/* A bootstrap shot waits until the RF path is back in receive state, and
 * one that joins a transmission all the same is a fault with the backoff.
 * A burst too short for an estimate is not observed for the pair. */
static void test_short_join(void)
{
    struct sim_radio *z = calloc(1, sizeof(*z));
    struct fd_station *st;
    struct fd_txobs_slot *s;
    char path[300], join[300];
    FILE *f;

    snprintf(path, sizeof(path), "%s/txdc.tsv", dir);
    unlink(path);
    z->leak = 0.6 * cexp(1.0 * I);
    st = station(z, "");
    st->txobs.retry_ms = 0;

    /* the last burst left the radio less than tx_delay_max_us ago, or
     * the receiver is still blanked: no shot */
    st->idle_blocks = 3;        /* 3.1 ms, the window ends at 3.3 ms */
    fd_txobs_step(st);
    CHECK(st->txobs.n_boot == 0, "no shot 3 blocks after a burst");
    st->idle_blocks = 4;
    st->prev_blanked = true;
    fd_txobs_step(st);
    CHECK(st->txobs.n_boot == 0, "no shot while the receiver is blanked");
    st->prev_blanked = false;
    fd_txobs_step(st);
    CHECK(st->txobs.n_boot == 1 && st->burst_active, "a shot when the RF path is free");
    settle(st);

    /* a shot that joins a transmission: dropped, with the backoff */
    snprintf(join, sizeof(join), "%s/join", dir);
    f = fopen(join, "w");
    if (f)
        fclose(f);
    {
        const uint64_t dropped = st->txobs.n_dropped;

        boot_until_pair(st, 1);
        CHECK(access(join, F_OK) != 0 && st->txobs.n_dropped == dropped + 1 &&
              strstr(st->txobs.err, "joined") && st->txobs.retry_ms > fd_mono_ms(),
              "a joining bootstrap shot is a fault (%s)", st->txobs.err);
    }
    unlink(join);
    boot_until_pair(st, 30);
    s = fd_txobs_slot_now(st);
    CHECK(s->trk.state == OTX_CONVERGE, "a pair after the join (%s)", st->txobs.err);

    /* CONVERGE observes every burst, but not one too short for it */
    {
        const uint64_t observed = st->txobs.n_observed, rejected = st->txobs.n_rejected;
        const unsigned requests = z->obs_requests;

        CHECK(fd_txobs_min_len(st) == 320, "320 samples at least (%zu)",
              fd_txobs_min_len(st));
        burst(st, z, 319);
        settle(st);
        CHECK(st->txobs.n_observed == observed && st->txobs.n_rejected == rejected &&
              z->obs_requests == requests, "a burst of 319 samples is not observed");
        burst(st, z, 320);
        settle(st);
        CHECK(st->txobs.n_observed == observed + 1, "a burst of 320 samples is");
    }

    /* fartctl txdc: the pair of the tracker, and no pair by hand */
    {
        char cmd[64], out[1024];
        const fart_cf32_t before = fart_rf_txdc_get(&st->txdc, 0);
        char want[64];

        snprintf(cmd, sizeof(cmd), "txdc 0.1 0.1");
        fd_ctl_exec(st, cmd, out, sizeof(out));
        CHECK(!strncmp(out, "error", 5) && fart_rf_txdc_get(&st->txdc, 0) == before,
              "txdc I Q with the online calibration: %s", out);
        snprintf(cmd, sizeof(cmd), "txdc");
        fd_ctl_exec(st, cmd, out, sizeof(out));
        snprintf(want, sizeof(want), "txdc.i=%.6f", (double)crealf(fd_txobs_pair(st)));
        CHECK(strstr(out, want), "txdc shows the pair of the tracker (%s): %s", want, out);
    }
    station_free(st);
    unlink(path);

    /* the shortest burst of every profile, an RTS of 10 bytes, is long
     * enough, at the rate of fartd and with a front end at four times it.
     * The RTS of the profiles 14 and 15 is shorter and is not observed,
     * their data bursts are. */
    for (unsigned id = 1; id <= fart_phy_profile_count(); id++) {
        const struct fart_phy_profile *p = fart_phy_profile_get(id);
        struct fart_phy_config c = { 0 };
        struct fd_station t;
        fart_phy_t *ph;
        size_t n;

        if (!p || p->sample_rate > 250000)
            continue;
        c.sample_rate = p->sample_rate;
        c.profile = id;
        ph = fart_phy_create(&c);
        CHECK(ph != NULL, "profile %u", id);
        if (!ph)
            continue;
        n = ph->ops->airtime(ph, 10);
        ph->ops->destroy(ph);
        memset(&t, 0, sizeof(t));
        otx_track_config_default(&t.txobs.tc);
        t.info.sample_rate = t.info.radio_rate = p->sample_rate;
        CHECK(n >= fd_txobs_min_len(&t), "profile %u: an RTS of %zu samples, "
              "%zu needed", id, n, fd_txobs_min_len(&t));
        t.txobs.fe = true;
        t.info.radio_rate = 4 * p->sample_rate;
        CHECK(n >= fd_txobs_min_len(&t), "profile %u, front end: an RTS of %zu "
              "samples, %zu needed", id, n, fd_txobs_min_len(&t));
    }
    free(z);
}

/* A front end that observes the bursts itself (linht-m33): the same
 * tracker, bootstrap and store, the samples never reach fartd. */
static void test_fe(void)
{
    struct sim_radio *z = calloc(1, sizeof(*z));
    struct fd_station *st;
    struct fd_txobs_slot *s;
    char path[300];

    snprintf(path, sizeof(path), "%s/txdc.tsv", dir);
    unlink(path);
    z->fe = true;
    z->leak = 0.6 * cexp(-0.4 * I);
    z->pa_leak = 0.006 * cexp(1.0 * I);
    st = station(z, "");
    s = fd_txobs_slot_now(st);
    CHECK(st->txobs.on && st->txobs.fe, "online in the front end");
    for (int i = 0; i < 40 && s->trk.state != OTX_CONVERGE; i++) {
        block(st);
        settle(st);
    }
    CHECK(s->trk.state == OTX_CONVERGE && st->txobs.n_boot == 8 && !z->measure,
          "fe: bootstrap gave a pair after %llu shots (%s, flags 0x%x)",
          (unsigned long long)st->txobs.n_boot, st->txobs.err, s->trk.last_flags);
    CHECK(carrier(st, z, false) < 0.001, "fe: carrier after the bootstrap %.5f",
          carrier(st, z, false));
    /* one window for every request: the clock of the front end is one */
    CHECK(z->obs_cfg.lag_min == -16 && z->obs_cfg.lag_max == 112 && z->obs_cfg.skip == 64,
          "fe: window %d..%d", (int)z->obs_cfg.lag_min, (int)z->obs_cfg.lag_max);
    for (int i = 0; i < 20 && s->trk.state == OTX_CONVERGE; i++) {
        burst(st, z, 3000);
        settle(st);
    }
    CHECK(s->trk.state == OTX_TRACK && carrier(st, z, true) < 0.0005, "fe: converged (%s), "
          "carrier %.6f", fd_txobs_track_name(s->trk.state), carrier(st, z, true));

    /* a result without an estimate: dropped, the pair stays */
    {
        const otx_c32 pair = s->trk.pair;
        const uint64_t dropped = st->txobs.n_dropped;

        z->obs_status = FART_FE_OBS_CUT;
        for (int i = 0; i < 4 && st->txobs.n_dropped == dropped; i++) {
            burst(st, z, 2000);
            settle(st);
        }
        CHECK(st->txobs.n_dropped == dropped + 1 && s->trk.pair.re == pair.re &&
              s->trk.pair.im == pair.im && strstr(st->txobs.err, "cut"),
              "fe: a cut burst is dropped (%s)", st->txobs.err);
        z->obs_status = FART_FE_OBS_DONE;
    }
    /* the die temperature from the front end */
    st->txobs.retry_ms = 0;
    st->txobs.temp.next_ms = 0;
    for (int i = 0; i < 3 && !st->txobs.temp.valid; i++) {
        burst(st, z, 2000);
        settle(st);
    }
    CHECK(st->txobs.temp.valid && fabs(st->txobs.temp.code - 179.2) < 0.01,
          "fe: die temperature code %.3f (%s)", st->txobs.temp.code, st->txobs.err);
    /* linht-m33 has no measurement mode: with a front end that observes,
     * fartd never asks for it */
    CHECK(z->measure_calls == 0, "fe: measurement mode asked %u times", z->measure_calls);
    station_free(st);
    free(z);
}

int main(void)
{
    char path[64], cmd[128];
    FILE *f;

    if (!mkdtemp(dir))
        return 1;
    snprintf(path, sizeof(path), "%s/helper.sh", dir);
    f = fopen(path, "w");
    if (!f)
        return 1;
    fputs(helper, f);
    fclose(f);
    fd_log_level = FD_LOG_ERROR;

    test_boot_track();
    test_failures();
    test_off();
    test_store();
    test_evict();
    test_window();
    test_boot_fail();
    test_seed();
    test_dac_room();
    test_cancel();
    test_short_join();
    test_fe();

    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    if (system(cmd) != 0)
        fprintf(stderr, "could not remove %s\n", dir);
    if (failures) {
        printf("%d failures\n", failures);
        return 1;
    }
    printf("PASS\n");
    return 0;
}
