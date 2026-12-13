/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The waterfall module of the field UI through its interface: the picture
 * (wfall.h: the rows of fartd, the colours, the shift of the rows of an
 * earlier tuning) and the module (wfall_app.h) against a fake fartd host:
 * open, tune, the band limit, the question on leaving, the link on, the
 * recording cell, the polling without keys for a long time (the backlight
 * off) with the history kept, fartd that went home by itself, the
 * profile change.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wfall_app.h"

static int fails;
#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); \
    fails++; } } while (0)
#define NEAR(a, b) CHECK(fabs((double)(a) - (double)(b)) < 1e-6)

/* A row of "spectrum" in the format of fartd: every bin v, one bin w. */
static void spec_row_text(char *out, size_t len, unsigned long seq,
                          unsigned epoch, double center, int v, int bin, int w)
{
    char hex[2 * FU_WF_BINS + 1];
    int o;

    for (int i = 0; i < FU_WF_BINS; i++)
        snprintf(hex + 2 * i, 3, "%02x", i == bin ? w : v);
    o = snprintf(out, len, "specrow seq=%lu n=61 clip=0 epoch=%u center_hz=%.0f "
                 "max=%s avg=", seq, epoch, center, hex);
    for (int i = 0; i < FU_WF_BINS; i++)
        snprintf(hex + 2 * i, 3, "%02x", v);
    snprintf(out + o, len - (size_t)o, "%s\n", hex);
}

/* The waterfall: the rows of fartd, the colours, the shift of the rows of
 * an earlier tuning. */
static void test_wfall(void)
{
    static char reply[16384];
    static struct fu_spec_reply r;
    static struct fu_wfall w;
    static uint8_t px[FU_WF_H][FU_WF_W];
    char row[1200];
    int o;

    CHECK(fu_spec_parse(&r, "error: unknown command 'spectrum'\n") == -1);
    CHECK(fu_spec_parse(&r, "ok\nstatus.callsign=X\n") == -1);
    NEAR(fu_wf_db(0), -127.5);
    NEAR(fu_wf_db(255), 0.0);
    /* noise at v 46 (-104.5 dBFS), a carrier at bin 200 (v 130, -62.5) */
    o = snprintf(reply, sizeof(reply), "ok\nspectrum.seq=2\n"
                 "spectrum.center_hz=437000000\nspectrum.bin_hz=244.140625\n"
                 "spectrum.bins=256\nspectrum.row_ms=250\nspectrum.scan=0\n"
                 "spectrum.epoch=1\n");
    spec_row_text(row, sizeof(row), 1, 1, 437e6, 46, 200, 130);
    o += snprintf(reply + o, sizeof(reply) - (size_t)o, "%s", row);
    spec_row_text(row, sizeof(row), 2, 1, 437e6, 46, 200, 130);
    snprintf(reply + o, sizeof(reply) - (size_t)o, "%s", row);
    CHECK(fu_spec_parse(&r, reply) == 0);
    CHECK(r.seq == 2 && r.nrows == 2 && r.bins == 256 && !r.scan &&
          r.epoch == 1);
    NEAR(r.bin_hz, 244.140625);
    NEAR(r.center_hz, 437e6);
    CHECK(r.rows[1].seq == 2 && r.rows[1].n == 61 && r.rows[1].max[200] == 130 &&
          r.rows[1].avg[200] == 46 && r.rows[1].max[0] == 46);

    fu_wf_reset(&w);
    CHECK(fu_wf_column(&w, 0) == -1 && fu_wf_half_span(&w) == 0);
    CHECK(fu_wf_take(&w, &r) == 2 && w.seq == 2);
    CHECK(fu_wf_take(&w, &r) == 0);            /* nothing new */
    NEAR(w.peak_db, -62.5);
    /* the range: noise in the darkest colours, steps of 3 to 7 dB */
    CHECK(w.range_set && w.hi_db - w.lo_db >= 24 - 1e-9 &&
          w.hi_db - w.lo_db <= 56 + 1e-9);
    NEAR(w.lo_db, -104.5 - 2.0);
    CHECK(fu_wf_colour(&w, -104.5) <= 1);
    CHECK(fu_wf_colour(&w, -62.5) == FU_WF_COLOURS - 1);
    CHECK(fu_wf_colour(&w, -200) == 0 && fu_wf_colour(&w, 0) == 7);
    /* the screen: bin 128 in column 80, 160 bins */
    CHECK(fu_wf_column(&w, 0) == 80);
    CHECK(fu_wf_column(&w, 12 * 244.140625) == 92);
    CHECK(fu_wf_column(&w, 100e3) == -1);
    NEAR(fu_wf_half_span(&w), 80 * 244.140625);
    fu_wf_pixels(&w, px);
    CHECK(px[0][200 - 48] == 7 && px[1][152] == 7 && px[0][151] <= 1);
    CHECK(px[2][152] == FU_WF_NONE);             /* no row yet */

    /* tuned 25 kHz up (a new epoch with another centre): the old rows
     * move 102 columns to the left, no separator */
    o = snprintf(reply, sizeof(reply), "ok\nspectrum.seq=3\n"
                 "spectrum.center_hz=437025000\nspectrum.bin_hz=244.140625\n"
                 "spectrum.bins=256\nspectrum.scan=1\nspectrum.epoch=2\n");
    spec_row_text(row, sizeof(row), 3, 2, 437.025e6, 46, 200 - 102, 130);
    snprintf(reply + o, sizeof(reply) - (size_t)o, "%s", row);
    CHECK(fu_spec_parse(&r, reply) == 0 && r.scan);
    CHECK(fu_wf_take(&w, &r) == 1);
    fu_wf_pixels(&w, px);
    /* the carrier (bin 200, column 152 before) is 25 kHz lower in the new
     * row, at bin 98, and the old rows show it in the same column */
    {
        int x_new = -1, x_old = -1;

        for (int x = 0; x < FU_WF_W; x++) {
            if (px[0][x] == 7)
                x_new = x;
            if (px[1][x] == 7)
                x_old = x;
        }
        CHECK(x_new == 98 - 48 && x_old == x_new);
    }

    /* the attenuation changed (a new epoch, the same centre): a separator
     * row, and the range jumps */
    o = snprintf(reply, sizeof(reply), "ok\nspectrum.seq=4\n"
                 "spectrum.center_hz=437025000\nspectrum.bin_hz=244.140625\n"
                 "spectrum.bins=256\nspectrum.scan=1\nspectrum.epoch=3\n");
    spec_row_text(row, sizeof(row), 4, 3, 437.025e6, 26, 100, 110);
    snprintf(reply + o, sizeof(reply) - (size_t)o, "%s", row);
    CHECK(fu_spec_parse(&r, reply) == 0 && fu_wf_take(&w, &r) == 1);
    fu_wf_pixels(&w, px);
    CHECK(px[1][0] == FU_WF_SEP && px[1][159] == FU_WF_SEP);
    NEAR(w.lo_db, fu_wf_db(26) - 2.0);
    CHECK(px[0][100 - 48] == 7);

    /* a slow change: at most 1 dB per row (three rows 20 dB higher) */
    {
        double lo = w.lo_db;

        o = snprintf(reply, sizeof(reply), "ok\nspectrum.seq=7\n"
                     "spectrum.center_hz=437025000\nspectrum.bin_hz=244.140625\n"
                     "spectrum.bins=256\nspectrum.scan=1\nspectrum.epoch=3\n");
        for (unsigned long q = 5; q <= 7; q++) {
            spec_row_text(row, sizeof(row), q, 3, 437.025e6, 66, 100, 110);
            o += snprintf(reply + o, sizeof(reply) - (size_t)o, "%s", row);
        }
        CHECK(fu_spec_parse(&r, reply) == 0 && fu_wf_take(&w, &r) == 3);
        CHECK(w.lo_db > lo && w.lo_db - lo <= 3.0 + 1e-9);
    }

    /* another bin width (a 110 kHz profile): the picture starts again */
    o = snprintf(reply, sizeof(reply), "ok\nspectrum.seq=8\n"
                 "spectrum.center_hz=437025000\nspectrum.bin_hz=976.5625\n"
                 "spectrum.bins=256\nspectrum.scan=1\nspectrum.epoch=4\n");
    spec_row_text(row, sizeof(row), 8, 4, 437.025e6, 46, 128, 130);
    snprintf(reply + o, sizeof(reply) - (size_t)o, "%s", row);
    CHECK(fu_spec_parse(&r, reply) == 0 && fu_wf_take(&w, &r) == 1);
    fu_wf_pixels(&w, px);
    CHECK(px[0][80] == 7 && px[1][80] == FU_WF_NONE && px[2][80] == FU_WF_NONE);
    NEAR(fu_wf_half_span(&w), 80 * 976.5625);
    /* a row without periodograms (settling after a retune): no data */
    o = snprintf(reply, sizeof(reply), "ok\nspectrum.seq=9\n"
                 "spectrum.center_hz=437025000\nspectrum.bin_hz=976.5625\n"
                 "spectrum.bins=256\nspectrum.epoch=4\n");
    spec_row_text(row, sizeof(row), 9, 4, 437.025e6, 46, 128, 130);
    snprintf(reply + o, sizeof(reply) - (size_t)o, "%s", row);
    *strstr(reply + o, "n=61") = 'm';         /* "m=61": n missing = 0 */
    CHECK(fu_spec_parse(&r, reply) == 0 && r.rows[0].n == 0);
    CHECK(fu_wf_take(&w, &r) == 1);
    fu_wf_pixels(&w, px);
    CHECK(px[0][80] == FU_WF_NONE && px[1][80] == 7);
}

/* ------------------------------------------------- a fake fartd host */

struct fake {
    double home, scan_hz;      /* scan_hz 0 = home */
    bool scan_works;
    unsigned long seq;         /* rows made so far: one per "spectrum" */
    unsigned epoch;
    bool rec_dir, rec_on;
    double rec_left;
    int n_spectrum, n_scan_off, n_rec;
    char last_cmd[64], toast[48], event[32];
    double use_hz;
    double band_hi;
};

static bool f_cmd(void *u, const char *cmd, char *reply, size_t len)
{
    struct fake *f = u;
    char row[1200];
    int o;

    snprintf(f->last_cmd, sizeof(f->last_cmd), "%s", cmd);
    if (!strncmp(cmd, "spectrum ", 9)) {
        unsigned long since = strtoul(cmd + 9, NULL, 10);
        double c = f->scan_hz > 0 ? f->scan_hz : f->home;

        f->n_spectrum++;
        f->seq++;
        o = snprintf(reply, len, "ok\nspectrum.seq=%lu\nspectrum.center_hz=%.0f\n"
                     "spectrum.bin_hz=244.140625\nspectrum.bins=256\n"
                     "spectrum.row_ms=250\nspectrum.scan=%d\nspectrum.epoch=%u\n",
                     f->seq, c, f->scan_hz > 0, f->epoch);
        if (f->seq > since) {
            spec_row_text(row, sizeof(row), f->seq, f->epoch, c, 46,
                          (int)(f->seq % 200), 130);
            snprintf(reply + o, len - (size_t)o, "%s", row);
        }
        return true;
    }
    if (!strncmp(cmd, "scan ", 5)) {
        if (!strcmp(cmd, "scan off")) {
            f->n_scan_off++;
            f->scan_hz = 0;
        } else if (!f->scan_works) {
            snprintf(reply, len, "error: radio control: err out of range\n");
            return false;
        } else {
            f->scan_hz = strtod(cmd + 5, NULL);
        }
        snprintf(reply, len, "ok\nscan.active=%d\n", f->scan_hz > 0);
        return true;
    }
    if (!strncmp(cmd, "rec", 3)) {
        f->n_rec++;
        if (!strcmp(cmd, "rec start waterfall"))
            f->rec_on = true;
        else if (!strcmp(cmd, "rec stop"))
            f->rec_on = false;
        snprintf(reply, len, "ok\nrec.active=%d\nrec.path=%s\nrec.seconds=%s\n"
                 "rec.dir=%s\nrec.left_s=%.0f\n", f->rec_on,
                 f->rec_on ? "/x/a.sigmf-data" : "-", f->rec_on ? "72.4" : "0.0",
                 f->rec_dir ? "/x" : "-", f->rec_left);
        return true;
    }
    snprintf(reply, len, "error: unknown command\n");
    return false;
}

static void f_toast(void *u, const char *t)
{
    struct fake *f = u;

    snprintf(f->toast, sizeof(f->toast), "%s", t);
}

static void f_event(void *u, const char *type, double hz, double home, bool ok,
                    const char *text)
{
    struct fake *f = u;

    snprintf(f->event, sizeof(f->event), "%s", type);
    (void)hz; (void)home; (void)ok; (void)text;
}

static bool f_band(void *u, double hz)
{
    struct fake *f = u;

    return hz <= f->band_hi;
}

static void f_use(void *u, double hz)
{
    struct fake *f = u;

    f->use_hz = hz;
}

static void test_module(void)
{
    static struct fake f;
    static struct fu_wfa w;
    struct fu_wf_host h = { &f, f_cmd, f_toast, f_event, f_band, f_use };
    char val[16];
    double t = 100.0;

    memset(&f, 0, sizeof(f));
    f.home = 437e6;
    f.scan_works = true;
    f.rec_dir = true;
    f.rec_left = 752;
    f.band_hi = 439.98e6;
    fu_wfa_init(&w, &h);
    CHECK(!w.open && fu_wfa_next(&w) > 1e100 && !fu_wfa_tick(&w, t));
    fu_wfa_open(&w, 437e6, false, t);
    CHECK(w.open && !fu_wfa_tuned(&w) && !strcmp(f.event, "waterfall_open"));
    /* P1/P2 need the bin width of the first answer */
    CHECK(fu_wfa_key(&w, FK_RIGHT, true, t) == FU_WF_STAY &&
          !strcmp(f.toast, "no spectrum yet") && f.scan_hz == 0);
    /* the first tick asks for the rows and the recording */
    CHECK(fu_wfa_next(&w) <= t && fu_wfa_tick(&w, t));
    CHECK(f.n_spectrum == 1 && f.n_rec == 1 && w.pic.seq == 1 && w.rec.valid);
    NEAR(fu_wfa_next(&w), t + FU_WF_POLL_S);
    CHECK(!fu_wfa_tick(&w, t + 0.1) && f.n_spectrum == 1);   /* not due */
    /* UP: 25 kHz up through "scan", the new rows at once */
    CHECK(fu_wfa_key(&w, FK_UP, true, t) == FU_WF_STAY);
    NEAR(w.hz, 437025000);
    CHECK(fu_wfa_tuned(&w) && !strcmp(f.event, "scan") && fu_wfa_next(&w) <= t);
    fu_wfa_key(&w, FK_DOWN, true, t);
    NEAR(w.hz, 437000000);
    fu_wfa_key(&w, FK_RIGHT, true, t);
    NEAR(w.hz, 437019531);                  /* + 80 bins of 244 Hz */
    fu_wfa_key(&w, FK_LEFT, true, t);
    NEAR(w.hz, 437000000);
    /* the band limit of SET and a refusal of the helper */
    w.hz = 439.97e6;
    CHECK(fu_wfa_key(&w, FK_UP, true, t) == FU_WF_STAY &&
          !strcmp(f.toast, "signal outside band"));
    NEAR(w.hz, 439.97e6);
    f.scan_works = false;
    w.hz = 437e6;
    fu_wfa_key(&w, FK_UP, true, t);
    NEAR(w.hz, 437e6);
    CHECK(!strcmp(f.toast, "err out of range"));
    f.scan_works = true;
    /* with the link on it only looks */
    fu_wfa_key(&w, FK_UP, false, t);
    CHECK(!strcmp(f.toast, "link on, no tuning") && !fu_wfa_tuned(&w));
    CHECK(!strcmp(fu_wfa_hint(&w, false), "link on: view  ESC back"));
    CHECK(!strcmp(fu_wfa_hint(&w, true), "UP/DN 25k P1/P2 span ESC"));

    /* no idle timeout: 10 minutes without a key (the backlight off), the
     * waterfall stays open, asks every 250 ms (which keeps the watchdog
     * of fartd fed) and keeps the history for the screen */
    fu_wfa_key(&w, FK_UP, true, t);
    {
        int n0 = f.n_spectrum, changed = 0;

        for (double x = t; x < t + 600.0; x += 0.05)
            if (x >= fu_wfa_next(&w))
                changed += fu_wfa_tick(&w, x);
        CHECK(w.open && fu_wfa_tuned(&w));
        CHECK(f.n_spectrum - n0 >= 2390 && f.n_spectrum - n0 <= 2405);
        CHECK(changed >= 2390 && w.pic.seq == f.seq);
        /* the screen has the last 81 rows, the newest on top */
        {
            int rows = 0;

            for (int r = 0; r < FU_WF_H; r++)
                rows += w.pic.row[r].used;
            CHECK(rows == FU_WF_H && w.pic.row[w.pic.top].used);
        }
        t += 600.0;
    }

    /* the recording cell of the side menu */
    fu_wfa_rec_cell(&w, val, sizeof(val));
    CHECK(!strcmp(val, "12m left"));
    fu_wfa_rec_press(&w, false);
    CHECK(!strcmp(f.toast, "no fartd") && !f.rec_on);
    fu_wfa_rec_press(&w, true);
    CHECK(f.rec_on && !strcmp(f.toast, "recording") &&
          !strcmp(f.event, "rec_start"));
    fu_wfa_rec_cell(&w, val, sizeof(val));
    CHECK(!strcmp(val, "REC 1:12"));
    CHECK(!strncmp(fu_wfa_hint(&w, true), "REC 1:12", 8));
    fu_wfa_rec_press(&w, true);
    CHECK(!f.rec_on && !strcmp(f.toast, "recording saved"));
    f.rec_left = 0;
    fu_wfa_tick(&w, t + 2);                 /* "rec" once per second */
    fu_wfa_rec_cell(&w, val, sizeof(val));
    CHECK(!strcmp(val, "full"));
    fu_wfa_rec_press(&w, true);
    CHECK(!strcmp(f.toast, "recording space full") && !f.rec_on);
    f.rec_dir = false;
    fu_wfa_tick(&w, t + 4);
    fu_wfa_rec_cell(&w, val, sizeof(val));
    CHECK(!strcmp(val, "--"));
    fu_wfa_rec_press(&w, true);
    CHECK(!strcmp(f.toast, "no recording here"));
    f.rec_dir = true;
    f.rec_left = 752;
    t += 5;

    /* the profile changed: the receiver stays where it looks */
    f.scan_hz = 0;
    fu_wfa_profile_changed(&w);
    CHECK(f.scan_hz == w.hz && fu_wfa_tuned(&w));

    /* fartd went home by itself (its watchdog, a restart) */
    f.scan_hz = 0;
    fu_wfa_tick(&w, t);
    CHECK(!fu_wfa_tuned(&w) && !strcmp(f.toast, "receiver back home"));
    t += 1;

    /* tuned, ESC asks "USE ... MHz?" with no first; "no" sends the
     * receiver home and keeps the setting */
    fu_wfa_key(&w, FK_UP, true, t);
    CHECK(fu_wfa_key(&w, FK_ESC, true, t) == FU_WF_STAY && w.asking &&
          w.ask_sel == 0 && !strcmp(fu_wfa_hint(&w, true), "ENT select  ESC no"));
    CHECK(fu_wfa_key(&w, FK_ENTER, true, t) == FU_WF_LEFT && !w.open &&
          f.scan_hz == 0 && f.use_hz == 0 && !strcmp(f.event, "waterfall_close"));
    /* ESC in the question is "no" too */
    fu_wfa_open(&w, 437e6, false, t);
    fu_wfa_tick(&w, t);
    fu_wfa_key(&w, FK_UP, true, t);
    fu_wfa_key(&w, FK_ESC, true, t);
    CHECK(fu_wfa_key(&w, FK_ESC, true, t) == FU_WF_LEFT && f.use_hz == 0 &&
          f.scan_hz == 0);
    /* "yes": the receiver home, then the setting takes the frequency */
    fu_wfa_open(&w, 437e6, false, t);
    fu_wfa_tick(&w, t);
    fu_wfa_key(&w, FK_UP, true, t);
    fu_wfa_key(&w, FK_ESC, true, t);
    fu_wfa_key(&w, FK_DOWN, true, t);
    CHECK(w.ask_sel == 1);
    {
        int off0 = f.n_scan_off;

        CHECK(fu_wfa_key(&w, FK_ENTER, true, t) == FU_WF_LEFT &&
              f.n_scan_off == off0 + 1);
    }
    NEAR(f.use_hz, 437025000);
    /* not tuned: ESC leaves at once; a recording stops on leaving */
    f.use_hz = 0;
    fu_wfa_open(&w, 437e6, false, t);
    fu_wfa_tick(&w, t);
    fu_wfa_rec_press(&w, true);
    CHECK(f.rec_on);
    CHECK(fu_wfa_key(&w, FK_ESC, true, t) == FU_WF_LEFT && !f.rec_on &&
          f.scan_hz == 0 && f.use_hz == 0);
    /* closed: no requests, keys say so */
    {
        int n0 = f.n_spectrum;

        CHECK(!fu_wfa_tick(&w, t + 10) && f.n_spectrum == n0);
        CHECK(fu_wfa_key(&w, FK_UP, true, t) == FU_WF_LEFT);
    }
    /* no host (the tests of the app): no I/O, the state still works */
    fu_wfa_init(&w, NULL);
    fu_wfa_open(&w, 437e6, false, t);
    CHECK(w.open && !fu_wfa_tick(&w, t) && !w.rec.valid);
    CHECK(fu_wfa_key(&w, FK_ESC, true, t) == FU_WF_LEFT && !w.open);
}

int main(void)
{
    test_wfall();
    test_module();
    if (fails)
        fprintf(stderr, "%d check(s) failed\n", fails);
    else
        printf("field UI waterfall module: ok\n");
    return fails ? 1 : 0;
}
