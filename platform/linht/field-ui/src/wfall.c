/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "wfall.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* The columns of the screen are the bins FIRST .. FIRST + FU_WF_W - 1. */
#define FIRST ((FU_WF_BINS - FU_WF_W) / 2)
/* Colour range: the noise in the two darkest colours, between 3 and 7 dB
 * per colour, and at most 1 dB of change per row. */
#define RANGE_MIN_DB 24.0
#define RANGE_MAX_DB 56.0
#define RANGE_BELOW_DB 2.0
#define RANGE_SLEW_DB 1.0

double fu_wf_db(uint8_t v)
{
    return -127.5 + 0.5 * v;
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/* "max=HEX..." up to the next space: n bytes into out. */
static bool hex_bins(const char *p, uint8_t *out, int n)
{
    for (int i = 0; i < n; i++) {
        int h = hexval((unsigned char)p[2 * i]),
            l = h < 0 ? -1 : hexval((unsigned char)p[2 * i + 1]);

        if (h < 0 || l < 0)
            return false;
        out[i] = (uint8_t)(16 * h + l);
    }
    return true;
}

/* The value of " key=" in a table row, or NULL. */
static const char *col(const char *row, const char *end, const char *key)
{
    size_t k = strlen(key);

    for (const char *p = row; p && p < end; p = strchr(p, ' ')) {
        while (*p == ' ')
            p++;
        if (p >= end)
            break;
        if (!strncmp(p, key, k) && p[k] == '=')
            return p + k + 1;
    }
    return NULL;
}

static void parse_row(struct fu_spec_reply *r, const char *p, const char *end)
{
    struct fu_spec_row *row;
    const char *v;

    if (r->nrows >= FU_WF_ROWS_MAX)
        return;
    row = &r->rows[r->nrows];
    memset(row, 0, sizeof(*row));
    if ((v = col(p, end, "seq")))
        row->seq = strtoul(v, NULL, 10);
    if ((v = col(p, end, "n")))
        row->n = atoi(v);
    if ((v = col(p, end, "clip")))
        row->clip = atoi(v) != 0;
    if ((v = col(p, end, "epoch")))
        row->epoch = (unsigned)strtoul(v, NULL, 10);
    if ((v = col(p, end, "center_hz")))
        row->center_hz = strtod(v, NULL);
    v = col(p, end, "max");
    if (!v || end - v < 2 * FU_WF_BINS || !hex_bins(v, row->max, FU_WF_BINS))
        return;
    v = col(p, end, "avg");
    if (!v || end - v < 2 * FU_WF_BINS || !hex_bins(v, row->avg, FU_WF_BINS))
        return;
    r->nrows++;
}

int fu_spec_parse(struct fu_spec_reply *r, const char *reply)
{
    const char *p = reply;
    bool have = false;

    memset(r, 0, sizeof(*r));
    if (strncmp(p, "ok\n", 3))
        return -1;
    p += 3;
    while (*p) {
        const char *end = strchr(p, '\n');

        if (!end)
            end = p + strlen(p);
        if (!strncmp(p, "specrow ", 8)) {
            parse_row(r, p + 8, end);
        } else if (!strncmp(p, "spectrum.", 9)) {
            const char *k = p + 9, *eq = memchr(k, '=', (size_t)(end - k));

            if (eq) {
                size_t n = (size_t)(eq - k);

                have = true;
                if (n == 3 && !strncmp(k, "seq", 3))
                    r->seq = strtoul(eq + 1, NULL, 10);
                else if (n == 9 && !strncmp(k, "center_hz", 9))
                    r->center_hz = strtod(eq + 1, NULL);
                else if (n == 6 && !strncmp(k, "bin_hz", 6))
                    r->bin_hz = strtod(eq + 1, NULL);
                else if (n == 4 && !strncmp(k, "bins", 4))
                    r->bins = atoi(eq + 1);
                else if (n == 4 && !strncmp(k, "scan", 4))
                    r->scan = atoi(eq + 1) != 0;
                else if (n == 5 && !strncmp(k, "epoch", 5))
                    r->epoch = (unsigned)strtoul(eq + 1, NULL, 10);
            }
        }
        p = *end ? end + 1 : end;
    }
    if (!have || r->bins != FU_WF_BINS || !(r->bin_hz > 0))
        return -1;
    return 0;
}

void fu_wf_reset(struct fu_wfall *w)
{
    memset(w, 0, sizeof(*w));
    w->peak_db = NAN;
}

static void clear_rows(struct fu_wfall *w)
{
    for (int i = 0; i < FU_WF_H; i++)
        w->row[i].used = false;
    w->range_set = false;
}

/* The value at fraction q of a histogram of n values. */
static int hist_pct(const unsigned *h, unsigned long n, double q)
{
    unsigned long want = (unsigned long)(q * (double)n), sum = 0;

    for (int v = 0; v < 256; v++) {
        sum += h[v];
        if (sum > want)
            return v;
    }
    return 255;
}

static double toward(double cur, double want, double step)
{
    return want > cur + step ? cur + step : want < cur - step ? cur - step
                                                              : want;
}

/* The colour range from the rows on the screen since the last separator
 * (UX.md, "Waterfall"). */
static void range_update(struct fu_wfall *w)
{
    unsigned ha[256], hm[256];
    unsigned long n = 0;
    double lo, hi;

    memset(ha, 0, sizeof(ha));
    memset(hm, 0, sizeof(hm));
    /* the rows since the last separator: the levels before it differ */
    for (int y = 0; y < FU_WF_H; y++) {
        const struct fu_wf_row *r = &w->row[(w->top + y) % FU_WF_H];

        if (!r->used || r->sep)
            break;
        if (r->n <= 0)
            continue;
        for (int b = FIRST; b < FIRST + FU_WF_W; b++) {
            ha[r->avg[b]]++;
            hm[r->max[b]]++;
            n++;
        }
    }
    if (!n)
        return;
    lo = fu_wf_db((uint8_t)hist_pct(ha, n, 0.25)) - RANGE_BELOW_DB;
    hi = fu_wf_db((uint8_t)hist_pct(hm, n, 0.995));
    if (hi < lo + RANGE_MIN_DB)
        hi = lo + RANGE_MIN_DB;
    if (hi > lo + RANGE_MAX_DB)
        hi = lo + RANGE_MAX_DB;
    if (!w->range_set) {
        w->lo_db = lo;
        w->hi_db = hi;
        w->range_set = true;
        return;
    }
    w->lo_db = toward(w->lo_db, lo, RANGE_SLEW_DB);
    w->hi_db = toward(w->hi_db, hi, RANGE_SLEW_DB);
    if (w->hi_db < w->lo_db + RANGE_MIN_DB)
        w->hi_db = w->lo_db + RANGE_MIN_DB;
}

void fu_wf_add(struct fu_wfall *w, const struct fu_spec_row *r, bool sep)
{
    struct fu_wf_row *d;

    if (sep) {
        w->top = (w->top + FU_WF_H - 1) % FU_WF_H;
        d = &w->row[w->top];
        memset(d, 0, sizeof(*d));
        d->used = true;
        d->sep = true;
        w->range_set = false;
    }
    w->top = (w->top + FU_WF_H - 1) % FU_WF_H;
    d = &w->row[w->top];
    d->used = true;
    d->sep = false;
    d->center_hz = r->center_hz;
    d->n = r->n;
    memcpy(d->max, r->max, sizeof(d->max));
    memcpy(d->avg, r->avg, sizeof(d->avg));
    if (r->n > 0) {
        int best = 0;

        for (int b = FIRST; b < FIRST + FU_WF_W; b++)
            if (r->max[b] > best)
                best = r->max[b];
        w->peak_db = fu_wf_db((uint8_t)best);
        w->clip = r->clip;
        range_update(w);
    }
}

int fu_wf_take(struct fu_wfall *w, const struct fu_spec_reply *r)
{
    int taken = 0;

    if (w->bin_hz > 0 && fabs(r->bin_hz - w->bin_hz) > 1e-6)
        clear_rows(w);
    w->bin_hz = r->bin_hz;
    w->center_hz = r->center_hz;
    w->scan = r->scan;
    for (int i = 0; i < r->nrows; i++) {
        const struct fu_spec_row *row = &r->rows[i];
        bool sep = false;

        if (row->seq <= w->seq && w->seq - row->seq < 1000000ul)
            continue;
        if (w->have_epoch && row->epoch != w->epoch) {
            const struct fu_wf_row *last = &w->row[w->top];

            /* a pure retune moves the picture, anything else (the
             * attenuation, the gains, the profile) changes the levels */
            sep = last->used && fabs(last->center_hz - row->center_hz) < 0.5;
            if (!sep)
                w->range_set = false;
        }
        fu_wf_add(w, row, sep);
        w->seq = row->seq;
        w->epoch = row->epoch;
        w->have_epoch = true;
        taken++;
    }
    return taken;
}

int fu_wf_colour(const struct fu_wfall *w, double db)
{
    double span = w->hi_db - w->lo_db;
    int c;

    if (!w->range_set || !(span > 0) || isnan(db))
        return 0;
    c = (int)floor((db - w->lo_db) / span * FU_WF_COLOURS);
    return c < 0 ? 0 : c >= FU_WF_COLOURS ? FU_WF_COLOURS - 1 : c;
}

void fu_wf_pixels(const struct fu_wfall *w, uint8_t px[FU_WF_H][FU_WF_W])
{
    for (int y = 0; y < FU_WF_H; y++) {
        const struct fu_wf_row *r = &w->row[(w->top + y) % FU_WF_H];
        long shift;

        memset(px[y], FU_WF_NONE, FU_WF_W);
        if (!r->used)
            continue;
        if (r->sep) {
            memset(px[y], FU_WF_SEP, FU_WF_W);
            continue;
        }
        if (r->n <= 0 || !(w->bin_hz > 0))
            continue;
        /* a column of the screen shows the frequency of the view; the
         * bin of this row with that frequency */
        shift = lround((w->center_hz - r->center_hz) / w->bin_hz);
        for (int x = 0; x < FU_WF_W; x++) {
            long b = FIRST + x + shift;

            if (b >= 0 && b < FU_WF_BINS)
                px[y][x] = (uint8_t)fu_wf_colour(w, fu_wf_db(r->max[b]));
        }
    }
}

int fu_wf_column(const struct fu_wfall *w, double offset_hz)
{
    long x;

    if (!(w->bin_hz > 0))
        return -1;
    x = FU_WF_BINS / 2 - FIRST + lround(offset_hz / w->bin_hz);
    return x >= 0 && x < FU_WF_W ? (int)x : -1;
}

double fu_wf_half_span(const struct fu_wfall *w)
{
    return w->bin_hz > 0 ? w->bin_hz * FU_WF_W / 2 : 0.0;
}
