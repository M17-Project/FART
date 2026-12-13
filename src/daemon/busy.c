/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Busy channel detector of fartd. See busy.h. */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "busy.h"

void fd_busy_init(struct fd_busy *b, const struct fd_busy_config *cfg)
{
    memset(b, 0, sizeof(*b));
    b->cfg = *cfg;
    if (b->cfg.window_s < 1)
        b->cfg.window_s = 1;
    if (b->cfg.window_s > FD_BUSY_WINDOW_MAX)
        b->cfg.window_s = FD_BUSY_WINDOW_MAX;
    if (b->cfg.min_busy_blocks < 1)
        b->cfg.min_busy_blocks = 1;
    if (b->cfg.max_burst_blocks < b->cfg.min_busy_blocks)
        b->cfg.max_burst_blocks = b->cfg.min_busy_blocks;
    if (b->cfg.grace_blocks < 1)
        b->cfg.grace_blocks = 1;
    if (!b->cfg.rate)
        b->cfg.rate = 1;
    fd_busy_reset(b);
}

static void bucket_clear(struct fd_busy_bucket *k)
{
    memset(k, 0, sizeof(*k));
    k->peak_db = -200.0f;
}

void fd_busy_reset(struct fd_busy *b)
{
    for (unsigned i = 0; i < FD_BUSY_WINDOW_MAX; i++)
        bucket_clear(&b->b[i]);
    b->cur = 0;
    b->filled = 1;
    b->sec_samples = 0;
    b->secs = 0;
    b->run = b->pending = 0;
    b->closing = b->grace = b->chain = 0;
    b->run_frame = false;
    if (b->state != FD_BUSY_UNKNOWN) {
        b->changes++;
        b->since_s = 0;
    }
    b->state = FD_BUSY_UNKNOWN;
    b->share_pct = b->fart_pct = 0.0;
    b->peak_db = NAN;
    b->carrier_db = b->carrier_hz = NAN;
    b->carrier = false;
    /* without bins (no spectrum) there is no carrier test to wait for */
    b->carrier_known = !(b->cfg.bin_hz > 0.0);
    b->cause_share = b->cause_carrier = false;
}

const char *fd_busy_state_name(enum fd_busy_state s)
{
    return s == FD_BUSY_BUSY ? "busy" : s == FD_BUSY_CLEAR ? "clear" :
           "unknown";
}

const char *fd_busy_cause(const struct fd_busy *b)
{
    if (b->state != FD_BUSY_BUSY)
        return "-";
    if (b->cause_share && b->cause_carrier)
        return "share+carrier";
    return b->cause_carrier ? "carrier" : "share";
}

static int cmp_float(const void *x, const void *y)
{
    float a = *(const float *)x, c = *(const float *)y;
    return (a > c) - (a < c);
}

/* The bins of the carrier test: inside the occupied bandwidth, without
 * the bins next to the centre. */
static bool in_band(const struct fd_busy *b, unsigned i)
{
    const unsigned c = FD_SPEC_N / 2;
    double lo, hi;

    if (!(b->cfg.bin_hz > 0.0))
        return false;
    lo = (b->cfg.ch_offset_hz - b->cfg.ch_bw_hz / 2.0) / b->cfg.bin_hz + c;
    hi = (b->cfg.ch_offset_hz + b->cfg.ch_bw_hz / 2.0) / b->cfg.bin_hz + c;
    return i >= lo && i <= hi &&
           !(i + FD_BUSY_DC_BINS >= c && i <= c + FD_BUSY_DC_BINS);
}

static float median(float *v, unsigned n)
{
    qsort(v, n, sizeof(*v), cmp_float);
    return n % 2 ? v[n / 2] : 0.5f * (v[n / 2 - 1] + v[n / 2]);
}

/* Bins of the narrowest signal that the carrier test counts. */
static unsigned min_bins(const struct fd_busy *b)
{
    long k = lround(FD_BUSY_MIN_WIDTH_HZ / b->cfg.bin_hz);

    return k < 2 ? 2u : (unsigned)k;
}

/* The value of the carrier test over the newest `nb` buckets (the whole
 * window: b->filled), with the centre of the run in *hz. NAN with too few
 * periodograms. */
static double carrier_value(const struct fd_busy *b, unsigned nb, double *hz)
{
    float mean[FD_SPEC_N], v[FD_SPEC_N], sorted[FD_SPEC_N];
    unsigned idx[FD_SPEC_N], bk[FD_BUSY_WINDOW_MAX];
    uint32_t n = 0;
    unsigned nv = 0, k = min_bins(b), best_at = 0;
    float best = 0.0f;

    if (nb > b->filled)
        nb = b->filled;
    for (unsigned j = 0; j < nb; j++) {
        bk[j] = (b->cur + b->cfg.window_s - j) % b->cfg.window_s;
        n += b->b[bk[j]].npsd;
    }
    if (n < FD_BUSY_PSD_MIN)
        return NAN;
    for (unsigned i = 0; i < FD_SPEC_N; i++) {
        double s = 0.0;

        if (!in_band(b, i))
            continue;
        for (unsigned j = 0; j < nb; j++)
            s += b->b[bk[j]].psd[i];
        mean[i] = (float)(s / n);
        idx[nv] = i;
        v[nv++] = mean[i];
    }
    if (nv < k + 2)
        return NAN;
    /* the bins next to the centre are left out of the band, so a run
     * goes on across that gap */
    for (unsigned i = 0; i + k <= nv; i++) {
        float m = v[i];

        for (unsigned j = 1; j < k; j++)
            if (v[i + j] < m)
                m = v[i + j];
        if (m > best) {
            best = m;
            best_at = idx[i + k / 2];
        }
    }
    memcpy(sorted, v, nv * sizeof(*v));
    qsort(sorted, nv, sizeof(*sorted), cmp_float);
    *hz = ((double)best_at - FD_SPEC_N / 2) * b->cfg.bin_hz -
          b->cfg.ch_offset_hz;
    return 10.0 * log10((best + 1e-20) / (sorted[nv / 4] + 1e-20));
}

/*
 * The carrier test (busy.h): the level that every bin of a run of
 * min_bins() neighbouring bins in the band exceeds (the largest moving
 * minimum of the mean of the normalised periodograms), over the 25th
 * percentile of the bins in the band. A signal of a few kHz (an FM voice
 * signal has about 10 kHz) keeps its level; a spur of one or two bins
 * falls to the noise between its neighbours and is not counted, also
 * when it is strong. The percentile instead of the median keeps the
 * reference at the noise also when the signal fills half of a narrow
 * channel. The test runs over the whole window and over its newest
 * FD_BUSY_FAST_S seconds, and the higher value counts: a new signal of
 * moderate level needs about 5 s to reach the limit in the mean of 10 s,
 * which is long enough for the noise floor to learn a good part of it,
 * while the short window sees it within a second or two.
 */
static void carrier_eval(struct fd_busy *b)
{
    double hz_all = NAN, hz_new = NAN;
    double all = carrier_value(b, b->filled, &hz_all);
    double now = carrier_value(b, FD_BUSY_FAST_S, &hz_new);

    if (isnan(all) && isnan(now)) {
        b->carrier = false;
        b->carrier_db = b->carrier_hz = NAN;
        return;
    }
    b->carrier_known = true;
    if (isnan(all) || (!isnan(now) && now > all)) {
        b->carrier_db = now;
        b->carrier_hz = hz_new;
    } else {
        b->carrier_db = all;
        b->carrier_hz = hz_all;
    }
    /* hysteresis: a signal that sits at the limit must not hold and
     * release the MAC every second */
    if (b->carrier)
        b->carrier = b->carrier_db >= b->cfg.carrier_db - FD_BUSY_CARRIER_HYST_DB;
    else
        b->carrier = b->carrier_db >= b->cfg.carrier_db;
}

/* End of a second: the window values and the state. */
static void second_end(struct fd_busy *b)
{
    uint64_t foreign = 0, fart = 0, total = 0;
    float peak = -200.0f;
    enum fd_busy_state old = b->state;

    b->secs++;
    for (unsigned k = 0; k < b->filled; k++) {
        foreign += b->b[k].foreign;
        fart += b->b[k].fart;
        total += b->b[k].total;
        if (b->b[k].peak_db > peak)
            peak = b->b[k].peak_db;
    }
    if (total) {
        b->share_pct = 100.0 * (double)foreign / (double)total;
        b->fart_pct = 100.0 * (double)fart / (double)total;
    }
    b->peak_db = peak > -199.0f ? peak : NAN;
    carrier_eval(b);
    if (b->secs >= FD_BUSY_START_S) {
        /* enough counted blocks for a verdict on the share: the own
         * bursts are blanked and leave less of the window */
        double need = FD_BUSY_MIN_COUNTED * (double)b->filled *
                      (double)b->cfg.rate / (double)b->cfg.block_len;
        bool judged = total > 0 && (double)total >= need;
        bool high = judged && b->share_pct >= b->cfg.share_pct;
        bool low = judged && b->share_pct <= b->cfg.clear_pct;

        if (high || b->carrier)
            b->state = FD_BUSY_BUSY;
        else if (!judged)
            b->state = FD_BUSY_UNKNOWN;
        else if (low || b->state == FD_BUSY_UNKNOWN)
            b->state = FD_BUSY_CLEAR;
        b->cause_share = b->state == FD_BUSY_BUSY && judged &&
                         b->share_pct > b->cfg.clear_pct;
        b->cause_carrier = b->state == FD_BUSY_BUSY && b->carrier;
    }
    if (b->state != old) {
        b->changes++;
        b->since_s = 0;
        b->changed = true;
    } else {
        b->since_s++;
    }
    /* the next bucket */
    b->cur = (b->cur + 1) % b->cfg.window_s;
    bucket_clear(&b->b[b->cur]);
    if (b->filled < b->cfg.window_s)
        b->filled++;
}

static void count(struct fd_busy *b, bool foreign, unsigned n)
{
    if (foreign)
        b->b[b->cur].foreign += n;
    else
        b->b[b->cur].fart += n;
}

bool fd_busy_block(struct fd_busy *b, bool blanked, bool above, bool frame,
                   float power_db)
{
    struct fd_busy_bucket *k = &b->b[b->cur];
    const unsigned max = b->cfg.max_burst_blocks;
    bool eligible = false;

    b->changed = false;
    if (frame) {
        /* the run now, and the ended runs that waited for their frame */
        count(b, false, b->pending + b->closing);
        b->pending = b->closing = b->grace = b->chain = 0;
        b->run_frame = above;
    }
    if (blanked) {
        /* the own burst: a run before it is judged as if it ended */
        above = false;
    } else {
        k->total++;
        if (power_db > k->peak_db)
            k->peak_db = power_db;
    }
    if (b->closing && ++b->chain > max) {
        /* the waiting runs and the time since are longer than a burst */
        count(b, true, b->closing);
        b->closing = b->chain = 0;
    }
    if (above) {
        b->run++;
        if (++b->pending >= max) {
            /* longer than any burst without a frame */
            count(b, true, b->pending);
            b->pending = 0;
        }
        eligible = b->run >= max;
    } else {
        bool ended = false;

        if (b->run_frame && b->pending <= b->cfg.grace_blocks) {
            /* the tail of a FART burst after its frame */
            count(b, false, b->pending);
        } else if (b->pending && b->run >= b->cfg.min_busy_blocks) {
            /* The run waits for its frame. A run that begins within the
             * grace time of the one before is a part of the same burst
             * whose power fell below the threshold for a while, so it
             * joins the waiting runs and they wait together. */
            if (!b->closing)
                b->chain = b->run;
            b->closing += b->pending;
            b->grace = b->cfg.grace_blocks;
            ended = true;
        }
        if (!ended && b->closing && !b->grace--) {
            count(b, true, b->closing);
            b->closing = b->chain = 0;
        }
        b->run = b->pending = 0;
        b->run_frame = false;
        eligible = !blanked;
    }
    b->sec_samples += b->cfg.block_len;
    if (b->sec_samples >= b->cfg.rate) {
        b->sec_samples -= b->cfg.rate;
        second_end(b);
    }
    return eligible;
}

/*
 * Each periodogram is divided by the median of its own bins in the band
 * before it is added, so that every periodogram has the same weight: a
 * strong FART burst inside a long foreign run (or a strong foreign burst
 * next to a weak carrier) would otherwise fill the mean with its own
 * flat spectrum and hide the carrier.
 */
void fd_busy_psd(struct fd_busy *b, const float *psd)
{
    struct fd_busy_bucket *k = &b->b[b->cur];
    float v[FD_SPEC_N], med;
    unsigned nv = 0;

    for (unsigned i = 0; i < FD_SPEC_N; i++)
        if (in_band(b, i))
            v[nv++] = psd[i];
    if (nv < 5)
        return;
    med = median(v, nv);
    if (!(med > 0.0f))
        return;
    for (unsigned i = 0; i < FD_SPEC_N; i++)
        k->psd[i] += psd[i] / med;
    k->npsd++;
    /* the first verdict as soon as there are enough periodograms, not at
     * the end of the second */
    if (!b->carrier_known)
        carrier_eval(b);
}
