/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The screen of the waterfall (wfall_app.h): the frequency it looks at
 * (amber when it is not the setting) and the strongest bin of the newest
 * row, a strip with the centre and the edges of the occupied bandwidth,
 * 81 rows of 160 bins (one pixel each, the newest at the top), and the
 * eight colours of the scale from the lowest level to the highest. On
 * leaving after a retune, the question "USE ... MHz?" with no and yes.
 * Drawn with the operations of ui_draw.h.
 */
#include <math.h>
#include <stdio.h>

#include "ui_draw.h"
#include "wfall_app.h"

#define WF_MARK_Y 26
#define WF_Y 29
#define WF_SCALE_Y 111

static void draw_ask(const struct fu_wfa *w)
{
    char b[32];

    snprintf(b, sizeof(b), "USE %.4f MHz?", w->hz / 1e6);
    fu_draw_text(2, fu_draw_line_y(0), FU_C_TXT, b);
    snprintf(b, sizeof(b), "setting %.4f MHz", w->home_hz / 1e6);
    fu_draw_text(2, fu_draw_line_y(1), FU_C_DIM, b);
    for (int i = 0; i < 2; i++) {
        bool on = w->ask_sel == i;

        if (on)
            fu_draw_rect(0, fu_draw_line_y(2 + i) - 1, FU_DRAW_W,
                         FU_DRAW_LINE_H, FU_C_SEL);
        fu_draw_text(4, fu_draw_line_y(2 + i), on ? FU_C_TXT : FU_C_DIM,
                     i ? "yes" : "no");
    }
}

void fu_wfa_draw(const struct fu_wfa *w, double bw_hz)
{
    const struct fu_wfall *p = &w->pic;
    static uint8_t px[FU_WF_H][FU_WF_W];
    char b[32];

    if (w->asking) {
        draw_ask(w);
        return;
    }
    snprintf(b, sizeof(b), "%.4f MHz", w->hz / 1e6);
    fu_draw_text(2, fu_draw_line_y(0), fu_wfa_tuned(w) ? FU_C_WARN : FU_C_VAL,
                 b);
    if (w->rec.valid && w->rec.active) {
        int t = isnan(w->rec.seconds) ? 0 : (int)w->rec.seconds;

        snprintf(b, sizeof(b), "REC %d:%02d", t / 60 % 100, t % 60);
        fu_draw_rtext(FU_DRAW_W - 2, fu_draw_line_y(0), FU_C_BAD, b);
    } else if (p->clip) {
        fu_draw_rtext(FU_DRAW_W - 2, fu_draw_line_y(0), FU_C_BAD, "CLIP");
    } else if (!isnan(p->peak_db)) {
        snprintf(b, sizeof(b), "pk %.0fdB", p->peak_db);
        fu_draw_rtext(FU_DRAW_W - 2, fu_draw_line_y(0), FU_C_VAL, b);
    } else {
        fu_draw_rtext(FU_DRAW_W - 2, fu_draw_line_y(0), FU_C_DIM, "pk --");
    }
    if (!(p->bin_hz > 0)) {
        fu_draw_text(2, fu_draw_line_y(3), FU_C_DIM, "waiting for the spectrum");
        return;
    }
    /* the channel of the profile: its centre and its edges */
    {
        double off = w->hz - p->center_hz;
        int xc = fu_wf_column(p, off), xl = fu_wf_column(p, off - bw_hz / 2),
            xr = fu_wf_column(p, off + bw_hz / 2);

        if (xc >= 0)
            fu_draw_rect(xc, WF_MARK_Y, 1, 3, FU_C_DIM);
        if (xl >= 0)
            fu_draw_rect(xl, WF_MARK_Y + 1, 1, 2, FU_C_DIM);
        if (xr >= 0)
            fu_draw_rect(xr, WF_MARK_Y + 1, 1, 2, FU_C_DIM);
    }
    fu_wf_pixels(p, px);
    fu_draw_image(0, WF_Y, FU_WF_W, FU_WF_H, &px[0][0]);
    for (int i = 0; i < FU_WF_COLOURS; i++)
        fu_draw_rect(i * FU_DRAW_W / FU_WF_COLOURS, WF_SCALE_Y,
                     FU_DRAW_W / FU_WF_COLOURS, 4, (enum fu_colour)i);
}
