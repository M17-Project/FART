/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The drawing operations of ui.c for the screens that live in modules of
 * their own (the waterfall, wfall_ui.c). They go through the same hash
 * pass and the same screen recorder as the screens of ui.c, so a module
 * screen redraws only when it changed and gets a vector figure in the
 * manual like any other. Colours are the palette indices of the UI.
 */
#ifndef FU_UI_DRAW_H
#define FU_UI_DRAW_H

#include <stdint.h>

/* The palette (UX.md), in the order of the levels of the waterfall. */
enum fu_colour {
    FU_C_BG, FU_C_BAR, FU_C_SEL, FU_C_VAL, FU_C_OK, FU_C_WARN, FU_C_BAD,
    FU_C_TXT, FU_C_DIM, FU_C_N
};

#define FU_DRAW_W 160          /* the screen */
#define FU_DRAW_LINE_H 12      /* one text line */

/* y of text line `line` of the content area (line 0 under the header). */
int  fu_draw_line_y(int line);
void fu_draw_text(int x, int y, enum fu_colour c, const char *s);
/* Text that ends at x. */
void fu_draw_rtext(int x, int y, enum fu_colour c, const char *s);
void fu_draw_rect(int x, int y, int w, int h, enum fu_colour c);
/* A bitmap of w x h palette indices (only the size of the waterfall,
 * FU_WF_W x FU_WF_H, is drawn), one texture with whole pixels. */
void fu_draw_image(int x, int y, int w, int h, const uint8_t *idx);

#endif
