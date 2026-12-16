/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Observation of the station's own bursts. See txobs.h. */
#include <complex.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "log.h"
#include "station.h"
#include "txobs.h"

#define STEP_MAX_MS    2000.0   /* capture or answer at most               */
#define RETRY_MS       1000.0   /* after a failed observation              */
#define TEMP_FIRST_MS  5000.0   /* the first reading after the start       */
/* A front end elsewhere: the window in radio samples from the first
 * sample of the burst on air. Its transmitter and receiver run on one
 * clock (the SAI of the M33), so the delay stays inside it. */
#define FE_LAG_MIN     (-16)
#define FE_LAG_MAX     112
#define FE_N           1024u
/* The first OBS_SKIP samples of an observed burst are left out of the fit
 * on both paths: the helper sets the RX gains, the RX LO and the
 * attenuators after the key, and when a burst follows its key closely (a
 * block ack) the writes fall into its first 10 to 40 samples, 5 to 11 dB
 * above the signal (measured on a LinHT). */
#define OBS_SKIP       64u
/* The bootstrap burst: this many samples (at least BOOT_MIN) from the
 * middle of a burst of BOOT_MPDU bytes of a fixed seed. */
#define BOOT_MS        2.0
#define BOOT_MIN       512u
#define BOOT_MPDU      96u
/* EVM gate of a result above 250 kS/s, power: -13 dB */
#define EVM_MAX_WIDE   0.05
/* AdcTemp codes per full scale (txobs.h) */
#define TEMP_LSB       256.0
/* A bootstrap that keeps failing: a warning at most this often. */
#define BOOT_WARN_MS   60000.0
/* The first line of [radio] tx_dc_store, with the version of its format. */
#define STORE_MAGIC    "# fartd tx_dc_store 1"

static const char *const state_name[] = { "idle", "capture", "work" };
static const char *const track_name[] = { "none", "boot", "converge", "track" };
static const char *const kind_name[] = { "txdc", "boot", "temp" };

const char *fd_txobs_state_name(enum fd_txobs_state s)
{
    return (unsigned)s < 3 ? state_name[s] : "?";
}

const char *fd_txobs_track_name(unsigned s)
{
    return s < 4 ? track_name[s] : "?";
}

static void set_state(struct fd_txobs *o, enum fd_txobs_state s)
{
    o->state = s;
    o->state_ms = fd_mono_ms();
}

/* The names of the OTX_F_* flags in f, for the log. */
static const char *flag_names(unsigned f, char *buf, size_t len)
{
    static const char *const name[] = {
        "few", "clip", "evm", "gain", "solve", "delay", "pll", "range",
    };
    size_t n = 0;

    buf[0] = '\0';
    for (unsigned i = 0; i < 8; i++)
        if (f & (1u << i))
            n += (size_t)snprintf(buf + n, n < len ? len - n : 0, "%s%s",
                                  n ? "," : "", name[i]);
    if (!n)
        snprintf(buf, len, "-");
    return buf;
}

static double db20(double v)
{
    return v > 0 ? 20.0 * log10(v) : -INFINITY;
}

static double cabs_otx(otx_c32 v)
{
    return hypot(v.re, v.im);
}

static otx_c32 to_otx(fart_cf32_t v)
{
    otx_c32 r = { crealf(v), cimagf(v) };
    return r;
}

long fd_txobs_lo_steps(const struct fd_station *st)
{
    /* the synthesizer step of the SX1255 at 32 MHz: 30.5 Hz */
    const double step_hz = 32e6 / 1048576.0;
    long q = (long)floor(st->info.sample_rate / 4.0 / step_hz + 1e-9);
    long n = st->txobs.lo_steps;

    return q > 0 && q < n ? q : n;
}

/* ----------------------------------------------------------- slots */

static bool slot_is(const struct fd_txobs_slot *s, unsigned level, bool pa,
                    double mixer_db, int dac_db, double lo_hz, uint32_t rate,
                    uint32_t radio_rate)
{
    return s->level == level && s->pa == pa &&
           fabs(s->mixer_db - mixer_db) < 0.05 && s->dac_db == dac_db &&
           fabs(s->lo_hz - lo_hz) < 0.5 && s->rate == rate &&
           s->radio_rate == radio_rate;
}

/* The slot of the key, made if new (the one unused longest gives way,
 * never the slot of the running observation, o->cur). */
static struct fd_txobs_slot *slot_get(struct fd_txobs *o, unsigned level,
                                      bool pa, double mixer_db, int dac_db,
                                      double lo_hz, uint32_t rate,
                                      uint32_t radio_rate)
{
    struct fd_txobs_slot *s;
    unsigned i, old = 0;

    for (i = 0; i < o->nslot; i++)
        if (slot_is(&o->slot[i], level, pa, mixer_db, dac_db, lo_hz, rate,
                    radio_rate))
            return &o->slot[i];
    if (o->nslot < FD_TXOBS_SLOTS) {
        i = o->nslot++;
    } else {
        old = o->cur == 0 ? 1 : 0;
        for (i = old + 1; i < o->nslot; i++)
            if (o->slot[i].last_tx_ms < o->slot[old].last_tx_ms &&
                (int)i != o->cur)
                old = i;
        i = old;
    }
    s = &o->slot[i];
    memset(s, 0, sizeof(*s));
    s->level = level;
    s->pa = pa;
    s->mixer_db = mixer_db;
    s->dac_db = dac_db;
    s->lo_hz = lo_hz;
    s->rate = rate;
    s->radio_rate = radio_rate;
    return s;
}

struct fd_txobs_slot *fd_txobs_slot_now(struct fd_station *st)
{
    const struct fd_txlevel *l =
        st->ntxlevel ? &st->txlevel[st->txidx] : NULL;

    if (!st->txobs.on)
        return NULL;
    return slot_get(&st->txobs, st->txidx, l && l->pa, l ? l->mixer_db : 0,
                    l ? l->dac_db : 0, fd_lo_hz(&st->cfg),
                    st->info.sample_rate, st->info.radio_rate);
}

static bool has_pair(const struct fd_txobs_slot *s)
{
    return s->trk.state == OTX_CONVERGE || s->trk.state == OTX_TRACK;
}

const char *fd_txobs_status(struct fd_station *st)
{
    struct fd_txobs_slot *s = fd_txobs_slot_now(st);

    return s ? fd_txobs_track_name(s->trk.state) : "off";
}

bool fd_txobs_ok(struct fd_station *st)
{
    return !st->txobs.on || has_pair(fd_txobs_slot_now(st));
}

fart_cf32_t fd_txobs_pair(struct fd_station *st)
{
    struct fd_txobs_slot *s = fd_txobs_slot_now(st);

    return s ? s->trk.pair.re + I * s->trk.pair.im : 0;
}

bool fd_txobs_busy(const struct fd_station *st)
{
    return st->txobs.state == FD_TXOBS_CAPTURE;
}

bool fd_txobs_medium(const struct fd_station *st)
{
    const struct fd_txobs *o = &st->txobs;

    return o->kind == FART_RADIO_OBS_BOOT && o->state != FD_TXOBS_IDLE;
}

/* ----------------------------------------------------------- store */

/* A slot has a pair for the store: its tracker has one, or the seed it
 * was loaded with is still there. */
static bool store_pair(const struct fd_txobs_slot *s, otx_c32 *p)
{
    if (!has_pair(s) && !(s->trk.state == OTX_NONE &&
                          (s->trk.pair.re != 0 || s->trk.pair.im != 0)))
        return false;
    *p = s->trk.pair;
    return true;
}

int fd_txobs_save(struct fd_station *st)
{
    struct fd_txobs *o = &st->txobs;
    char tmp[300];
    FILE *f;

    if (!o->store[0])
        return 0;
    snprintf(tmp, sizeof(tmp), "%s.tmp", o->store);
    f = fopen(tmp, "w");
    if (!f) {
        fd_log(FD_LOG_WARN, "tx_dc_store %s: %s", tmp, strerror(errno));
        return -1;
    }
    fprintf(f, STORE_MAGIC "\n# level\tpa\tmixer_db\tdac_db\tlo_hz\trate\t"
               "radio_rate\tpair_i\tpair_q\n");
    for (unsigned i = 0; i < o->nslot; i++) {
        const struct fd_txobs_slot *s = &o->slot[i];
        otx_c32 p;

        if (store_pair(s, &p))
            fprintf(f, "%u\t%d\t%.1f\t%d\t%.0f\t%u\t%u\t%.7f\t%.7f\n", s->level,
                    s->pa, s->mixer_db, s->dac_db, s->lo_hz, s->rate,
                    s->radio_rate, (double)p.re, (double)p.im);
    }
    /* the data on the disk before the rename, so that a power cut leaves
     * the old file or the new one, and never an empty one */
    if (fflush(f) != 0 || fsync(fileno(f)) != 0) {
        fd_log(FD_LOG_WARN, "tx_dc_store %s: %s", tmp, strerror(errno));
        fclose(f);
        remove(tmp);
        return -1;
    }
    if (fclose(f) != 0 || rename(tmp, o->store) != 0) {
        fd_log(FD_LOG_WARN, "tx_dc_store %s: %s", o->store, strerror(errno));
        remove(tmp);
        return -1;
    }
    return 0;
}

int fd_txobs_load(struct fd_station *st)
{
    struct fd_txobs *o = &st->txobs;
    char line[256];
    unsigned n = 0;
    FILE *f;

    if (!o->store[0] || !(f = fopen(o->store, "r")))
        return errno == ENOENT || !o->store[0] ? 0 : -1;
    /* another format, or no store of fartd: no seeds from it, and the
     * next save writes this format */
    if (!fgets(line, sizeof(line), f) ||
        strncmp(line, STORE_MAGIC "\n", sizeof(STORE_MAGIC)) != 0) {
        fd_log(FD_LOG_WARN, "tx_dc_store %s: the first line is not \""
               STORE_MAGIC "\", so no stored pairs", o->store);
        fclose(f);
        return 0;
    }
    while (fgets(line, sizeof(line), f)) {
        unsigned level, rate, rrate;
        int pa, dac;
        double mix, lo, pi, pq;
        struct fd_txobs_slot *s;

        if (line[0] == '#' ||
            sscanf(line, "%u %d %lf %d %lf %u %u %lf %lf", &level, &pa, &mix,
                   &dac, &lo, &rate, &rrate, &pi, &pq) != 9 ||
            !(hypot(pi, pq) <= 1.0))
            continue;
        s = slot_get(o, level, pa != 0, mix, dac, lo, rate, rrate);
        s->trk.pair.re = (otx_real)pi;   /* the seed of the bootstrap */
        s->trk.pair.im = (otx_real)pq;
        n++;
    }
    fclose(f);
    if (n)
        fd_log(FD_LOG_INFO, "TX DC: %u stored pairs from %s", n, o->store);
    return 0;
}

/* ------------------------------------------------------------- log */

/* One row of [radio] tx_dc_log: the observation and what it did. */
static void log_row(struct fd_txobs *o, const struct fd_txobs_slot *s,
                    const struct otx_result *r, int accepted)
{
    struct timespec ts;
    const struct fd_txobs_temp *t = &o->temp;
    bool temp = o->kind == FART_RADIO_OBS_TEMP;

    if (!o->log)
        return;
    clock_gettime(CLOCK_REALTIME, &ts);
    fprintf(o->log, "%.3f\t%s\t%d\t%d\t%s", (double)ts.tv_sec +
            ts.tv_nsec * 1e-9, kind_name[o->kind], s ? (int)s->level : -1,
            o->pa, o->pa ? "switch" : "loop");
    if (r)
        fprintf(o->log, "\t%.7f\t%.7f\t%.6f\t%.6f\t%.3e\t%#x\t%d\t%.7f\t%.7f",
                (double)r->residual.re, (double)r->residual.im,
                (double)r->gain.re, (double)r->gain.im, (double)r->evm,
                s ? s->trk.last_flags : 0u, accepted,
                s ? (double)s->trk.pair.re : NAN,
                s ? (double)s->trk.pair.im : NAN);
    else
        fprintf(o->log, "\tnan\tnan\tnan\tnan\tnan\t0\t%d\tnan\tnan",
                accepted);
    if (temp && accepted)
        fprintf(o->log, "\t%.2f\t%.1f\n", t->code, t->celsius);
    else
        fprintf(o->log, "\tnan\tnan\n");
    fflush(o->log);
}

/* --------------------------------------------------------- start/stop */

void fd_txobs_start(struct fd_station *st)
{
    struct fd_txobs *o = &st->txobs;
    struct fd_txobs_temp *t = &o->temp;
    char reply[64] = "";
    double code, c;
    char tail;

    memset(o, 0, sizeof(*o));
    o->cur = -1;
    snprintf(o->err, sizeof(o->err), "-");
    snprintf(o->temp.err, sizeof(o->temp.err), "-");
    t->q = t->q_sd = t->i = t->code = t->celsius = NAN;
    t->ref_code = t->ref_c = NAN;
    if (sscanf(st->cfg.die_temp_ref, "%lf:%lf%c", &code, &c, &tail) == 2) {
        t->ref_code = code;
        t->ref_c = c;
    }
    t->sign = st->cfg.rx_conj ? -1.0 : 1.0;
    /* The radio marks a burst observed, a front end elsewhere reduces it
     * or the radio gives the samples in measurement mode and knows the
     * delay of a burst in them, and the helper takes "tx observe". */
    o->fe = st->fe_remote;
    o->can = st->radio_ctl && fart_radio_observe(st->radio, NULL) == 0 &&
             (o->fe || (fart_radio_set_measure(st->radio, false) == 0 &&
                        st->info.tx_delay_max_us > 0)) &&
             fart_radio_ctl_request(st->radio_ctl, "observe", reply,
                                    sizeof(reply)) == 0;
    if (!o->can) {
        fd_log(FD_LOG_INFO, "TX DC: this radio cannot observe its bursts, "
               "so the pairs of tx_dc stay and there is no die "
               "temperature");
        return;
    }
    t->every_ms = st->cfg.die_temp_s * 1000.0;
    t->next_ms = fd_mono_ms() + TEMP_FIRST_MS;
    if (st->cfg.tx_dc_log[0]) {
        o->log = fopen(st->cfg.tx_dc_log, "a");
        if (!o->log)
            fd_log(FD_LOG_WARN, "tx_dc_log %s: %s", st->cfg.tx_dc_log,
                   strerror(errno));
        else if (ftell(o->log) == 0)
            fprintf(o->log, "# time_s\tkind\tlevel\tpa\tpath\tres_i\tres_q\t"
                    "gain_i\tgain_q\tevm\tflags\taccepted\tpair_i\tpair_q\t"
                    "die_code\tdie_c\n");
    }
    if (!st->cfg.tx_dc_every) {
        fd_log(FD_LOG_INFO, "TX DC: online calibration off (tx_dc_every = "
               "0), the pairs of tx_dc apply");
        return;
    }
    if (st->cfg.rx_conj != st->cfg.tx_conj) {
        fd_log(FD_LOG_WARN, "TX DC: rx_conj and tx_conj differ, so the "
               "pairs of tx_dc stay");
        return;
    }
    o->on = true;
    o->rot_sign = st->cfg.rx_conj ? -1 : 1;
    o->every = st->cfg.tx_dc_every;
    o->lo_steps = st->cfg.tx_dc_lo_steps;
    snprintf(o->store, sizeof(o->store), "%s", st->cfg.tx_dc_store);
    otx_track_config_default(&o->tc);
    o->evm_max = o->tc.evm_max;
    o->tc.boot_shots = (uint8_t)(st->cfg.tx_dc_boot_shots ?
                                 st->cfg.tx_dc_boot_shots : 1);
    if (fd_txobs_load(st) != 0)
        fd_log(FD_LOG_WARN, "tx_dc_store %s: %s", o->store, strerror(errno));
    fd_log(FD_LOG_INFO, "TX DC: online calibration (observed in %s): a level "
           "without a pair gets a bootstrap with the PA off before its first "
           "burst", o->fe ? "the front end" : "fartd");
}

void fd_txobs_stop(struct fd_station *st)
{
    struct fd_txobs *o = &st->txobs;

    if (o->state == FD_TXOBS_CAPTURE)
        fart_radio_set_measure(st->radio, false);
    if (o->on)
        fd_txobs_save(st);
    if (o->log)
        fclose(o->log);
    o->log = NULL;
}

/* ------------------------------------------------------ observation */

/* Give the observation up: back to idle, the next one after RETRY_MS. */
static void drop(struct fd_station *st, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
static void drop(struct fd_station *st, const char *fmt, ...)
{
    struct fd_txobs *o = &st->txobs;
    const bool temp = o->kind == FART_RADIO_OBS_TEMP;
    char *err = temp ? o->temp.err : o->err;
    const size_t len = temp ? sizeof(o->temp.err) : sizeof(o->err);
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(err, len, fmt, ap);
    va_end(ap);
    if (o->state == FD_TXOBS_CAPTURE)
        fart_radio_set_measure(st->radio, false);
    /* a burst that never reached the keyer leaves its request there, and
     * the next burst of the MAC would take it (a "boot" one with the PA
     * held off) */
    fart_radio_obs_cancel(st->radio);
    o->marked = false;
    /* a failed die temperature reading only moves its own next try */
    if (temp) {
        o->temp.n_failed++;
        o->temp.next_ms = fd_mono_ms() + RETRY_MS;
    } else {
        o->n_dropped++;
        o->retry_ms = fd_mono_ms() + RETRY_MS;
    }
    o->cur = -1;
    set_state(o, FD_TXOBS_IDLE);
    fd_log(FD_LOG_WARN, "txobs: %s %s", kind_name[o->kind], err);
}

/* Mark the next burst observed, of kind k, for slot s (NULL for the die
 * temperature) with the pair p: the window of the delay search and the
 * request to the radio. 0, or -1 (nothing marked). */
static int mark(struct fd_station *st, struct fd_txobs_slot *s, uint8_t k,
                otx_c32 p)
{
    struct fd_txobs *o = &st->txobs;
    const double fs = o->fe && st->info.radio_rate ? st->info.radio_rate
                                                   : st->info.sample_rate;
    const long steps = fd_txobs_lo_steps(st);
    const double w = 2.0 * M_PI * steps * (32e6 / 1048576.0) / fs;
    struct otx_config *c = &o->cfg;
    struct fart_radio_obs ob = {
        .kind = k, .lo_steps = (uint32_t)steps, .cfg = o->fe ? c : NULL,
        .pair_i = p.re, .pair_q = p.im,
    };

    memset(c, 0, sizeof(*c));
    c->rot.re = (otx_real)cos(w);
    c->rot.im = (otx_real)(o->rot_sign * sin(w));
    c->corr_len = 256;
    /* The filters of the SX1255 shape a signal of 350 kHz at 500 kS/s more
     * than the three taps of the fit follow: -16 dB on a LinHT, where the
     * narrower profiles have -27 to -38 dB. A wrong delay gives 0 dB. */
    o->tc.evm_max = st->info.sample_rate > 250000 ? (otx_real)EVM_MAX_WIDE
                                                  : o->evm_max;
    if (o->fe) {
        c->lag_min = FE_LAG_MIN;
        c->lag_max = FE_LAG_MAX;
        c->skip = OBS_SKIP;
        c->n_max = FE_N;
    } else {
        /* the delay from the hand over to the radio, which the backend
         * knows from its buffers (fart_radio_info.tx_delay_min_us) */
        c->lag_min = (int32_t)floor(st->info.tx_delay_min_us * 1e-6 * fs);
        c->lag_max = (int32_t)ceil(st->info.tx_delay_max_us * 1e-6 * fs);
        if (c->lag_max - c->lag_min > (int32_t)FD_TXOBS_SPAN_MAX)
            c->lag_max = c->lag_min + (int32_t)FD_TXOBS_SPAN_MAX;
        c->skip = OBS_SKIP;
        c->n_max = FD_TXOBS_TX_MAX;
    }
    if (!o->fe && fart_radio_set_measure(st->radio, true) != 0) {
        drop(st, "the radio cannot keep its samples (measurement mode)");
        return -1;
    }
    if (fart_radio_observe(st->radio, &ob) != 0) {
        const int e = errno;

        if (!o->fe)
            fart_radio_set_measure(st->radio, false);
        drop(st, "the radio takes no observation: %s", strerror(e));
        return -1;
    }
    o->kind = k;
    o->cur = s ? (int)(s - o->slot) : -1;
    o->pair = p;
    o->replied = false;
    o->marked = true;   /* fd_txobs_sent() starts the observation */
    return 0;
}

/* An observation of the pair of slot s is due. */
static bool due(const struct fd_txobs *o, const struct fd_txobs_slot *s,
                double now)
{
    if (s->trk.state == OTX_CONVERGE)
        return true;
    return s->trk.state == OTX_TRACK &&
           (s->since + 1 >= o->every || now - s->last_tx_ms >= FD_TXOBS_IDLE_MS);
}

size_t fd_txobs_min_len(const struct fd_station *st)
{
    const double need = OBS_SKIP + st->txobs.tc.n_min;
    const double r = st->info.radio_rate ? st->info.radio_rate
                                         : st->info.sample_rate;

    /* a front end elsewhere counts in radio samples */
    return (size_t)ceil(st->txobs.fe && r > 0 ? need * st->info.sample_rate / r
                                              : need);
}

void fd_txobs_key(struct fd_station *st, fart_cf32_t dc, size_t n)
{
    struct fd_txobs *o = &st->txobs;
    struct fd_txobs_slot *s;
    const double now = fd_mono_ms();
    bool dc_due = false;

    if (!o->can)
        return;
    s = fd_txobs_slot_now(st);
    if (o->state == FD_TXOBS_IDLE && !o->marked && now >= o->retry_ms) {
        /* a burst too short for an estimate is not observed for the pair
         * (it would only count as a reject), but it carries the die
         * temperature */
        dc_due = s && due(o, s, now) && n >= fd_txobs_min_len(st);
        if (dc_due)
            mark(st, s, FART_RADIO_OBS_TXDC, to_otx(dc));
        else if (o->temp.every_ms > 0 && now >= o->temp.next_ms)
            mark(st, NULL, FART_RADIO_OBS_TEMP, to_otx(dc));
    }
    if (s) {
        s->last_tx_ms = now;
        if (dc_due && o->marked)
            s->since = 0;
        else if (s->since < UINT32_MAX)
            s->since++;
    }
}

void fd_txobs_sent(struct fd_station *st, const fart_cf32_t *x, size_t n,
                   fart_sample_t start, int late)
{
    struct fd_txobs *o = &st->txobs;
    const size_t span = (size_t)(o->cfg.lag_max - o->cfg.lag_min);

    if (!o->marked)
        return;
    o->marked = false;
    o->tx_start = start + (fart_sample_t)(late > 0 ? late : 0);
    set_state(o, FD_TXOBS_WORK);
    if (o->fe)
        return;
    o->ntx = n < FD_TXOBS_TX_MAX ? n : FD_TXOBS_TX_MAX;
    if (o->ntx + span + 1 > FD_TXOBS_RX_MAX)
        o->ntx = FD_TXOBS_RX_MAX - span - 1;
    for (size_t i = 0; o->kind != FART_RADIO_OBS_TEMP && i < o->ntx; i++)
        o->tx[i] = to_otx(x[i]);
    o->nrx = 0;
    o->need = span + o->ntx + 1;
    set_state(o, FD_TXOBS_CAPTURE);
}

bool fd_txobs_rx(struct fd_station *st, const struct fart_radio_block *blk)
{
    struct fd_txobs *o = &st->txobs;
    const uint32_t L = st->info.block_len;
    const fart_sample_t from = o->tx_start + (fart_sample_t)o->cfg.lag_min;

    if (o->state != FD_TXOBS_CAPTURE)
        return false;
    if (!blk->iq) {
        drop(st, "the backend gives no samples");
        return blk->keyed;
    }
    for (uint32_t i = 0; i < L && o->nrx < o->need; i++)
        if (blk->sample_index + i >= from)
            o->rx[o->nrx++] = to_otx(blk->iq[i]);
    if (o->nrx >= o->need) {
        fart_radio_set_measure(st->radio, false);
        set_state(o, FD_TXOBS_WORK);
    }
    return blk->keyed;
}

/* The die temperature from the mean of Q in the burst. */
static void finish_temp(struct fd_station *st, otx_c32 mean, otx_c32 sd,
                        uint32_t n)
{
    struct fd_txobs *o = &st->txobs;
    struct fd_txobs_temp *t = &o->temp;
    const double now = fd_mono_ms();
    const bool ok = n > 0 && mean.im * t->sign > FD_TXOBS_TEMP_MIN &&
                    sd.im < FD_TXOBS_TEMP_SD;

    if (ok) {
        t->valid = true;
        t->q = mean.im;
        t->q_sd = sd.im;
        t->i = mean.re;
        t->code = t->sign * t->q * TEMP_LSB;
        t->celsius = isnan(t->ref_code) ? NAN
                                        : t->ref_c + (t->ref_code - t->code);
        t->at_ms = now;
        t->next_ms = now + t->every_ms;
        t->n_read++;
        fd_log(FD_LOG_INFO, "die temperature: code %.2f, %.1f C (Q %.7f, sd "
               "%.7f over %u samples, I %.7f)", t->code, t->celsius, t->q,
               t->q_sd, n, t->i);
    } else {
        /* a burst too short for a reading (an ACK) or no sensor value:
         * a later burst, without holding up the TX DC observation */
        t->n_failed++;
        t->next_ms = now + RETRY_MS;
        snprintf(t->err, sizeof(t->err), "no sensor value (Q %.4f, sd "
                 "%.5f, %u samples)", (double)mean.im, (double)sd.im, n);
    }
    log_row(o, NULL, NULL, ok);
    set_state(o, FD_TXOBS_IDLE);
}

/* A rejected bootstrap shot of slot s, whose tracker was `before`: the
 * level stays without a pair, so a bootstrap that keeps failing gets a
 * warning with its flags, at most every BOOT_WARN_MS. */
static void boot_failed(struct fd_station *st, struct fd_txobs_slot *s,
                        const struct otx_track *before,
                        const struct otx_result *res)
{
    struct fd_txobs *o = &st->txobs;
    const double now = fd_mono_ms();
    char names[64];

    if (s->boot_fails < UINT32_MAX)
        s->boot_fails++;
    if ((before->start.re != 0 || before->start.im != 0) &&
        s->trk.start.re == 0 && s->trk.start.im == 0)
        fd_log(FD_LOG_WARN, "txobs: level %u: %u bootstrap shots in a row "
               "failed from the stored pair %.4f%+.4fj: from the pair 0 now",
               s->level, (unsigned)o->tc.rejects_max,
               (double)before->start.re, (double)before->start.im);
    if (s->boot_fails < o->tc.rejects_max || now < o->boot_warn_ms)
        return;
    o->boot_warn_ms = now + BOOT_WARN_MS;
    fd_log(FD_LOG_WARN, "txobs: level %u: %u bootstrap shots failed, the "
           "level cannot transmit (flags 0x%x %s, residual %.1f dBFS, loop "
           "gain %.1f dB, EVM %.2e%s%s)", s->level, s->boot_fails,
           s->trk.last_flags, flag_names(s->trk.last_flags, names,
                                         sizeof(names)),
           db20(cabs_otx(res->residual)), db20(cabs_otx(res->gain)),
           (double)res->evm, s->trk.last_flags ? "" : ", ",
           s->trk.last_flags ? "" : o->err);
}

/* The estimate of the burst into the tracker of its slot. */
static void finish(struct fd_station *st, struct otx_result *res)
{
    struct fd_txobs *o = &st->txobs;
    struct fd_txobs_slot *s = &o->slot[o->cur];
    const struct otx_track before = s->trk;
    char why[120];
    otx_c32 np;
    int rc;

    s->last = *res;
    s->has_last = true;
    s->n_obs++;
    o->n_observed++;
    if (o->kind == FART_RADIO_OBS_BOOT && o->pa) {
        /* a pair of the PA path is not the one of the loop-back */
        log_row(o, s, res, 0);
        drop(st, "bootstrap burst with the PA on");
        return;
    }
    rc = otx_track(&s->trk, &o->tc, res, o->pll_ok, &np);
    if ((rc == 0 || rc == 3) &&
        !fd_txdc_fits(st, np.re + I * np.im, why, sizeof(why))) {
        /* the DAC has no room for the pair: the result again, as one
         * whose pair is out of range, so that it counts as a reject of
         * the tracker and a bootstrap goes on from the pair 0 after
         * rejects_max of them, as for a seed that spoils every shot */
        struct otx_result out = *res;

        snprintf(o->err, sizeof(o->err), "pair %.4f%+.4fj: %s",
                 (double)np.re, (double)np.im, why);
        out.flags |= OTX_F_RANGE;
        s->trk = before;
        rc = otx_track(&s->trk, &o->tc, &out, o->pll_ok, &np);
    }
    log_row(o, s, res, rc == 0 || rc == 3);
    if (rc == 0 || rc == 3) {
        s->n_ok++;
        o->n_accepted++;
        s->boot_fails = 0;
    } else {
        o->n_rejected++;
        o->retry_ms = fd_mono_ms() + RETRY_MS;
    }
    if (rc == 1 && before.state == OTX_BOOT)
        boot_failed(st, s, &before, res);
    if (rc == 0 && before.state == OTX_BOOT) {
        fd_log(FD_LOG_INFO, "txobs: level %u: bootstrap pair %.4f%+.4fj, "
               "last residual %.1f dBFS, loop gain %.1f dB", s->level,
               (double)np.re, (double)np.im, db20(cabs_otx(res->residual)),
               db20(cabs_otx(res->gain)));
    } else if (rc == 0 && before.state != OTX_TRACK &&
               s->trk.state == OTX_TRACK) {
        fd_log(FD_LOG_INFO, "txobs: level %u: converged, pair %.4f%+.4fj, "
               "carrier %.1f dBFS", s->level, (double)np.re, (double)np.im,
               db20(cabs_otx(res->residual)));
        fd_txobs_save(st);
    } else if (rc == 2) {
        fd_log(FD_LOG_WARN, "txobs: level %u: no usable pair (flags 0x%x, "
               "carrier %.1f dBFS): bootstrap again", s->level,
               s->trk.last_flags, db20(cabs_otx(res->residual)));
    }
    o->cur = -1;
    set_state(o, FD_TXOBS_IDLE);
}

/* The radio may send a bootstrap shot: no burst, the transmitter allowed,
 * the receiver awake, a free channel, and the RF path back in receive
 * state. The last burst handed over leaves the radio within
 * tx_delay_max_us (the queue and the playback buffer), and the receiver
 * hears again only after the tail and the guard time of the keyer, so
 * the station waits that long without a burst and for a block that is
 * not blanked. A shot sooner would join the tail of that burst. */
static bool radio_free(const struct fd_station *st)
{
    const double idle_us = (double)st->idle_blocks * st->info.block_len *
                           1e6 / st->info.sample_rate;

    return !fd_radio_busy(st) && !st->burst_active && !st->tx_done_wait &&
           st->tx_enable && !st->temp_inhibit && !st->rx_asleep &&
           !st->scan_on && !st->busy && !st->prev_blanked &&
           idle_us >= st->info.tx_delay_max_us;
}

/* The seed of a new bootstrap of slot s: its stored or last pair, or 0
 * when that pair does not fit in the DAC at the tx_level and burst peak
 * now (a row of the store from a lower tx_level would clip every shot). */
static otx_c32 seed(struct fd_station *st, const struct fd_txobs_slot *s)
{
    const otx_c32 zero = { 0, 0 };
    char why[160];

    if (fd_txdc_fits(st, s->trk.pair.re + I * s->trk.pair.im, why,
                     sizeof(why)))
        return s->trk.pair;
    fd_log(FD_LOG_WARN, "txobs: level %u: no bootstrap from the pair "
           "%.4f%+.4fj, %s: from the pair 0", s->level,
           (double)s->trk.pair.re, (double)s->trk.pair.im, why);
    return zero;
}

/* A bootstrap shot of slot s: a fixed burst of the modulator with the
 * pair of the tracker (the seed for the first shot), the PA held off, sent
 * as tx_burst() sends one but without the MAC (fd_burst_cal()). */
static void boot_shot(struct fd_station *st, struct fd_txobs_slot *s)
{
    struct fd_txobs *o = &st->txobs;
    uint8_t mpdu[BOOT_MPDU];
    uint64_t seed = 0x6f74786361ull;
    size_t nb, from;
    long n;
    int late;

    for (size_t i = 0; i < sizeof(mpdu); i++) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        mpdu[i] = (uint8_t)(seed >> 56);
    }
    fart_phy_set_tx_rv(st->phy, 0);
    n = st->phy->ops->modulate(st->phy, mpdu, sizeof(mpdu), st->burst,
                               st->burst_cap);
    if (n <= 0 || (size_t)n > st->burst_cap) {
        o->kind = FART_RADIO_OBS_BOOT;
        drop(st, "the modulator failed");
        return;
    }
    nb = (size_t)ceil(BOOT_MS * 1e-3 * st->info.sample_rate);
    if (nb < BOOT_MIN)
        nb = BOOT_MIN;
    if (nb > (size_t)n)
        nb = (size_t)n;
    /* the middle of the burst: no ramp, no preamble */
    from = ((size_t)n - nb) / 2;
    memmove(st->burst, st->burst + from, nb * sizeof(*st->burst));
    fart_rf_txdc_apply(st->burst, nb, s->trk.pair.re + I * s->trk.pair.im);
    if (mark(st, s, FART_RADIO_OBS_BOOT, s->trk.pair) != 0)
        return;
    late = fd_burst_cal(st, nb);
    o->n_boot++;
    fd_txobs_sent(st, st->burst, nb, st->idx_end, late);
}

/* The answer of the helper to the "rx" after the burst: "pa=N err=-|STEP".
 * 0, or -1 after drop(). */
static int answer(struct fd_station *st, const char *reply)
{
    struct fd_txobs *o = &st->txobs;
    const char *p = strstr(reply, "pa="), *e = strstr(reply, "err=");
    char err[32] = "";

    if (!p || !e || sscanf(e + 4, "%31s", err) != 1) {
        drop(st, "the helper did not observe the burst (%s)", reply);
        return -1;
    }
    if (!strcmp(err, "join") && o->kind == FART_RADIO_OBS_BOOT) {
        /* A bootstrap shot that joined a transmission went out with the
         * PA state of that transmission: a fault, with the backoff, so
         * that the next shot does not join the same tail. */
        drop(st, "the bootstrap burst joined a transmission");
        return -1;
    }
    if (!strcmp(err, "join")) {
        /* The burst went on from the tail of the one before it, so the
         * helper did not observe it. That is no fault: the next burst is
         * marked, with no wait. */
        if (o->state == FD_TXOBS_CAPTURE)
            fart_radio_set_measure(st->radio, false);
        if (o->cur >= 0)
            o->slot[o->cur].since = o->every;
        o->cur = -1;
        set_state(o, FD_TXOBS_IDLE);
        return -1;
    }
    if (!strcmp(err, "key") || !strcmp(err, "rx")) {
        drop(st, "the burst was not observed (%s)", err);
        return -1;
    }
    o->pa = p[3] == '1';
    /* any failed step of the helper: no estimate to trust (OTX_F_PLL) */
    o->pll_ok = !strcmp(err, "-");
    o->replied = true;
    return 0;
}

static void work(struct fd_station *st)
{
    static const char *const why[] = { "done", "cut", "gap", "short", "config" };
    struct fd_txobs *o = &st->txobs;
    const struct fart_fe_obs_rec *r = &o->rec;
    struct otx_result res;
    otx_c32 mean, sd;
    char reply[64] = "";
    int rc;

    if (!o->replied) {
        rc = fart_radio_obs_take(st->radio, reply, sizeof(reply), &o->rec);
        if (rc < 0) {
            drop(st, "the radio has no observation: %s", strerror(errno));
            return;
        }
        if (rc == 0 || answer(st, reply) != 0)
            return;
        if (!o->fe && o->kind != FART_RADIO_OBS_TEMP)
            otx_job_begin(&o->job, &o->cfg, o->pair, o->tx, o->ntx, o->rx,
                          o->nrx);
    }
    if (o->fe && r->status != FART_FE_OBS_DONE) {
        drop(st, "the front end has no result: %s",
             r->status < 5 ? why[r->status] : "?");
        return;
    }
    if (o->kind == FART_RADIO_OBS_TEMP) {
        uint32_t n;

        if (o->fe) {
            mean.re = r->v.temp.mean_i;
            mean.im = r->v.temp.mean_q;
            sd.re = 0;
            sd.im = r->v.temp.sd_q;
            n = r->n;
        } else {
            n = otx_sensor_mean(o->rx, o->nrx, &mean, &sd);
        }
        finish_temp(st, mean, sd, n);
        return;
    }
    if (o->fe) {
        memset(&res, 0, sizeof(res));
        res.residual.re = r->v.txdc.residual_i;
        res.residual.im = r->v.txdc.residual_q;
        res.gain.re = r->v.txdc.gain_i;
        res.gain.im = r->v.txdc.gain_q;
        res.evm = r->v.txdc.evm;
        res.peak = r->peak;
        res.lag = r->lag;
        res.n_used = r->n;
        res.flags = r->flags;
    } else if (otx_job_step(&o->job, FD_TXOBS_LAGS, FD_TXOBS_PUSH, &res)) {
        return;
    }
    finish(st, &res);
}

void fd_txobs_step(struct fd_station *st)
{
    struct fd_txobs *o = &st->txobs;
    struct fd_txobs_slot *s;
    const double now = fd_mono_ms();

    switch (o->state) {
    case FD_TXOBS_IDLE:
        if (!o->on || now < o->retry_ms || !radio_free(st))
            return;
        s = fd_txobs_slot_now(st);
        if (has_pair(s))
            return;
        if (s->trk.state == OTX_NONE)
            otx_track_boot(&s->trk, seed(st, s));
        boot_shot(st, s);
        return;
    case FD_TXOBS_CAPTURE:
        if (now - o->state_ms > STEP_MAX_MS)
            drop(st, "capture: not all samples after %.0f ms", STEP_MAX_MS);
        return;
    case FD_TXOBS_WORK:
        if (!o->replied && now - o->state_ms > STEP_MAX_MS)
            drop(st, "no answer after %.0f ms", STEP_MAX_MS);
        else
            work(st);
        return;
    }
}
