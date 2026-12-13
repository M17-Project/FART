/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Drawing of the 160x128 screens with raylib. */
#ifndef FU_UI_H
#define FU_UI_H

#include <stdbool.h>

#include "app.h"
#include "fieldlog.h"
#include "model.h"

#define FU_W 160
#define FU_H 128

struct fu_view {
    const struct fu_app *app;
    const struct fu_station *st;
    const struct fu_field *field;
    bool fartd_ok;             /* the control socket answers */
    bool tx_now;               /* fartd transmitted since the last poll */
    double now;                /* monotonic seconds */
    const char *log_where;     /* "session", "fallback" or "" */
    const struct fu_cpu *cpu;  /* load of each core */
    const char *version;       /* of the FART installation, "" = unknown */
};

/* The built-in bitmap font (font6x12.h). */
void fu_ui_init(void);
void fu_ui_close(void);
/* Draw one frame, but only when it differs from the frame on the screen
 * (or shot_path is set). If shot_path is set, also save the frame as PNG.
 * Returns true when it drew. */
bool fu_ui_draw(const struct fu_view *v, const char *shot_path);

#endif
