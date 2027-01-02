/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ui.h"
#include "ui_draw.h"
#include "font6x12.h"

#include <ctype.h>
#include <math.h>
#include <raylib.h>
#include <rlgl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define FONT_PX FU_FONT_H     /* 12: the bitmap font, one pixel per pixel */
#define LINE_H 12
#define TOP 14                 /* first content line */
#define FOOT (FU_H - 12)

/*
 * High contrast for the LCD (ST7735, poor viewing angles): bright text on
 * black, no dim grey or mid blue for values. The state colours stay.
 */
static const Color C_BG = { 0, 0, 0, 255 };
static const Color C_BAR = { 0, 30, 90, 255 };
static const Color C_TXT = { 255, 255, 255, 255 };
static const Color C_DIM = { 180, 180, 180, 255 };   /* labels, hints */
static const Color C_VAL = { 80, 230, 255, 255 };    /* values: bright cyan */
static const Color C_OK = { 60, 255, 60, 255 };
static const Color C_WARN = { 255, 200, 0, 255 };
static const Color C_BAD = { 255, 60, 50, 255 };
static const Color C_SEL = { 0, 70, 170, 255 };

static Font font;
static bool font_ok;
static const float cw = FU_FONT_W;   /* character advance in pixels */

/*
 * The bitmap font (font6x12.h) as a raylib font: an atlas with alpha 0 or
 * 255 only, drawn with point filtering at whole pixels (and at exactly 2x
 * for the large digits), so every pixel of the screen has one of the
 * colours above.
 */
static Font make_bitmap_font(void)
{
    Font f;
    Image atlas = GenImageColor(FU_FONT_W * FU_FONT_COUNT, FU_FONT_H, BLANK);

    memset(&f, 0, sizeof(f));
    f.baseSize = FU_FONT_H;
    f.glyphCount = FU_FONT_COUNT;
    f.glyphPadding = 0;
    f.glyphs = MemAlloc(FU_FONT_COUNT * sizeof(GlyphInfo));
    f.recs = MemAlloc(FU_FONT_COUNT * sizeof(Rectangle));
    for (int i = 0; i < FU_FONT_COUNT; i++) {
        for (int y = 0; y < FU_FONT_H; y++)
            for (int x = 0; x < FU_FONT_W; x++)
                if (fu_font6x12[i][y] & (0x80 >> x))
                    ImageDrawPixel(&atlas, i * FU_FONT_W + x, y, WHITE);
        f.recs[i] = (Rectangle){ (float)(i * FU_FONT_W), 0, FU_FONT_W,
                                 FU_FONT_H };
        f.glyphs[i].value = FU_FONT_FIRST + i;
        f.glyphs[i].advanceX = FU_FONT_W;
        f.glyphs[i].image = ImageFromImage(atlas, f.recs[i]);
    }
    f.texture = LoadTextureFromImage(atlas);
    UnloadImage(atlas);
    SetTextureFilter(f.texture, TEXTURE_FILTER_POINT);
    return f;
}

void fu_ui_init(void)
{
    font = make_bitmap_font();
    font_ok = font.texture.id != 0;
    if (!font_ok)
        font = GetFontDefault();
}

void fu_ui_close(void)
{
    if (font_ok)
        UnloadFont(font);
}

/*
 * A frame is laid out twice. The first pass only hashes what it would
 * draw (each rectangle, line and text with its place and colour), and the
 * second pass draws it, only when that hash differs from the frame on the
 * screen. On LinHT a frame costs about 30 ms of software rendering and
 * 50 ms of SPI transfer to the display, while the values behind the
 * screens (counters, levels, ages) change on every poll of fartd without
 * changing what is shown.
 */
static bool hashing;
static uint64_t frame_hash;

static void hash_bytes(const void *p, size_t n)
{
    const unsigned char *b = p;

    for (size_t i = 0; i < n; i++)
        frame_hash = (frame_hash ^ b[i]) * 1099511628211ULL;
}

static void hash_op(int op, int a, int b, int c, int d, Color col)
{
    int v[5] = { op, a, b, c, d };

    hash_bytes(v, sizeof(v));
    hash_bytes(&col, sizeof(col));
}

static void px_clear(Color c)
{
    if (hashing)
        hash_op(0, 0, 0, 0, 0, c);
    else
        ClearBackground(c);
}

static void px_rect(int x, int y, int w, int h, Color c)
{
    if (hashing)
        hash_op(1, x, y, w, h, c);
    else
        DrawRectangle(x, y, w, h, c);
}

static void px_frame(int x, int y, int w, int h, Color c)
{
    if (hashing)
        hash_op(2, x, y, w, h, c);
    else
        DrawRectangleLines(x, y, w, h, c);
}

static void px_line(int x1, int y1, int x2, int y2, Color c)
{
    if (hashing)
        hash_op(3, x1, y1, x2, y2, c);
    else
        DrawLine(x1, y1, x2, y2, c);
}

/*
 * A bitmap of palette indices (0 .. 8: the level colours of the waterfall
 * from C_BG to C_TXT, then C_DIM), drawn as one texture with point
 * filtering at whole pixels: 13 000 rectangles would cost too much. Only
 * the size of the waterfall is used, so one texture serves.
 */
static const Color *const img_palette[9] = {
    &C_BG, &C_BAR, &C_SEL, &C_VAL, &C_OK, &C_WARN, &C_BAD, &C_TXT, &C_DIM,
};

static void px_image(int x, int y, int w, int h, const uint8_t *idx)
{
    static Texture2D tex;
    static Color rgba[FU_WF_W * FU_WF_H];

    if (w != FU_WF_W || h != FU_WF_H)
        return;
    if (hashing) {
        hash_op(5, x, y, w, h, C_BG);
        hash_bytes(idx, (size_t)(w * h));
        return;
    }
    if (!tex.id) {
        Image img = GenImageColor(w, h, C_BG);

        tex = LoadTextureFromImage(img);
        UnloadImage(img);
        SetTextureFilter(tex, TEXTURE_FILTER_POINT);
    }
    for (int i = 0; i < w * h; i++)
        rgba[i] = *img_palette[idx[i] < 9 ? idx[i] : 0];
    UpdateTexture(tex, rgba);
    DrawTexture(tex, x, y, WHITE);
}

/* Text at whole pixels: a fraction would sample the atlas between two
 * texels. scale 1 or 2 (every pixel a 2x2 block). */
static void px_text(float x, float y, int scale, Color c, const char *s)
{
    if (hashing) {
        hash_op(4, (int)roundf(x), (int)roundf(y), scale, 0, c);
        hash_bytes(s, strlen(s) + 1);
    } else {
        DrawTextEx(font, s, (Vector2){ roundf(x), roundf(y) },
                   (float)(scale * FONT_PX), 0, c);
    }
}

static void text(float x, float y, Color c, const char *s)
{
    px_text(x, y, 1, c, s);
}

static void textf(float x, float y, Color c, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

static void textf(float x, float y, Color c, const char *fmt, ...)
{
    char b[64];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    text(x, y, c, b);
}

/* Twice the size, every pixel a 2x2 block. */
static void big(float x, float y, Color c, const char *s)
{
    px_text(x, y, 2, c, s);
}

/* Right-aligned text ending at x. */
static void rtext(float x, float y, Color c, const char *s)
{
    text(x - cw * (float)strlen(s), y, c, s);
}

static float ly(int line)
{
    return (float)(TOP + LINE_H * line);
}

/* ui_draw.h: the operations for the screens of other modules */
int fu_draw_line_y(int line)
{
    return (int)ly(line);
}

void fu_draw_text(int x, int y, enum fu_colour c, const char *s)
{
    text((float)x, (float)y, *img_palette[c < FU_C_N ? c : FU_C_TXT], s);
}

void fu_draw_rtext(int x, int y, enum fu_colour c, const char *s)
{
    rtext((float)x, (float)y, *img_palette[c < FU_C_N ? c : FU_C_TXT], s);
}

void fu_draw_rect(int x, int y, int w, int h, enum fu_colour c)
{
    px_rect(x, y, w, h, *img_palette[c < FU_C_N ? c : FU_C_TXT]);
}

void fu_draw_image(int x, int y, int w, int h, const uint8_t *idx)
{
    px_image(x, y, w, h, idx);
}

/* "LABEL value" on one line, value in the value colour. */
static void kv(int line, const char *label, Color vc, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

static void kv(int line, const char *label, Color vc, const char *fmt, ...)
{
    char b[64];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    text(2, ly(line), C_DIM, label);
    text(2 + cw * (float)(strlen(label) + 1), ly(line), vc, b);
}

/* Callsign, or the MAC address when the neighbour sent none. */
static const char *nb_name(const struct fu_neighbour *n)
{
    static char b[2][12];
    static int i;

    if (n->callsign[0] && strcmp(n->callsign, "-"))
        return n->callsign;
    i ^= 1;
    snprintf(b[i], sizeof(b[i]), "0x%04x", n->addr);
    return b[i];
}

static Color temp_color(const struct fu_field *f, Color normal)
{
    switch (fu_temp_level(f)) {
    case FU_TEMP_HOT:
        return C_BAD;
    case FU_TEMP_WARN:
        return C_WARN;
    case FU_TEMP_NORMAL:
        return normal;
    default:
        return C_DIM;
    }
}

/* ------------------------------------------------------------ header */

/* Colours of the link state. */
static void link_colors(enum fu_link_state l, Color *fg, Color *bg)
{
    switch (l) {
    case FL_SEARCH: *fg = BLACK; *bg = C_WARN; break;
    case FL_FOUND: *fg = BLACK; *bg = C_VAL; break;
    case FL_LINK: *fg = BLACK; *bg = C_OK; break;
    case FL_BUSY: *fg = BLACK; *bg = C_WARN; break;
    case FL_READY: *fg = C_VAL; *bg = C_BAR; break;   /* a C_VAL frame */
    default: *fg = C_DIM; *bg = C_BAR; break;
    }
}

/*
 * Callsign, the link state in words, the battery. A small amber "!" after
 * the state: the link (or aiming) wants the transmitter, but it is
 * inhibited (the reason is on STA).
 */
static void header(const struct fu_view *v)
{
    const struct fu_station *st = v->st;
    const struct fu_field *f = v->field;
    const struct fu_app *a = v->app;
    char bat[16] = "BAT--";
    Color bc = C_DIM, fg, bg;
    const char *name = st->valid && st->callsign[0] ? st->callsign : "FART";
    const char *ls = v->fartd_ok ? fu_link_name(a->link.state) : "NO FARTD";
    float x = FU_W - 1, w;

    px_rect(0, 0, FU_W, 12, C_BAR);
    if (f->valid && f->has_soc)
        snprintf(bat, sizeof(bat), "%.0f%%", f->soc_pct);
    else if (f->valid && f->has_vbat)
        snprintf(bat, sizeof(bat), "%.1fV", f->vbat_v);
    /* the colour is what the charger does (UX.md): white on battery,
     * cyan charging, green full, amber USB there but held off (HIZ),
     * red a fault or below 15 % */
    if (f->valid && (f->has_soc || f->has_vbat))
        bc = f->bat_mode == FU_BAT_FAULT ||
             (f->has_soc && f->soc_pct < 15) ? C_BAD :
             f->bat_mode == FU_BAT_CHARGING ? C_VAL :
             f->bat_mode == FU_BAT_FULL ? C_OK :
             f->bat_mode == FU_BAT_QUIET ? C_WARN : C_TXT;
    rtext(x, 0, bc, bat);
    x -= cw * (float)strlen(bat) + 3;
    /* the keys are locked (side menu, key 1): a padlock, pixel by pixel */
    if (a->keylock) {
        int x0 = (int)x - 7;

        px_frame(x0 + 1, 1, 5, 6, C_WARN);
        px_rect(x0, 5, 7, 6, C_WARN);
        x -= 10;
    }

    link_colors(a->link.state, &fg, &bg);
    if (!v->fartd_ok) {
        fg = WHITE;
        bg = C_BAD;
    }
    w = cw * (float)strlen(ls) + 4;
    if (v->fartd_ok && !st->tx_enable && (a->link.on || a->aim)) {
        rtext(x, 0, C_WARN, "!");
        x -= cw + 1;
    }
    px_rect((int)(x - w), 0, (int)w, 12, bg);
    if (v->fartd_ok && a->link.state == FL_READY)
        px_frame((int)(x - w), 0, (int)w, 12, C_VAL);
    text(x - w + 2, 0, fg, ls);
    x -= w + 3;
    /* the callsign, cut where the state begins */
    {
        int n = (int)((x - 2) / cw);
        if (n > 0)
            textf(2, 0, C_TXT, "%.*s", n, name);
    }
}

static const char *const tab_names[FS_NTABS] = { "STA", "HEAR", "SET",
                                                 "TEST" };

static void footer(const struct fu_view *v, const char *hint)
{
    enum fu_screen t = fu_screen_tab(v->app, v->app->screen);

    px_rect(0, FOOT, FU_W, FU_H - FOOT, C_BAR);
    if (hint) {
        text(2, FOOT, C_DIM, hint);
        return;
    }
    for (int i = 0; i < FS_NTABS; i++) {
        float x0 = (float)(i * FU_W / FS_NTABS);
        float w = (float)(FU_W / FS_NTABS);
        bool on = t == (enum fu_screen)i;
        if (on)
            px_rect((int)x0, FOOT, (int)w, FU_H - FOOT, C_SEL);
        text(x0 + (w - cw * (float)strlen(tab_names[i])) / 2, FOOT,
             on ? C_TXT : C_DIM, tab_names[i]);
    }
}

/* ------------------------------------------------------------ screens */

static void screen_counters(const struct fu_view *v);
static void screen_counters_rows(const struct fu_view *v);
static void screen_info(const struct fu_view *v);
static void screen_net(const struct fu_view *v);

/* The PA lock: "PA" in red when open; locked: a grey "PA" with a red
 * diagonal strike. Two characters wide. */
static void pa_mark(float x, float y, bool open)
{
    int x0 = (int)roundf(x), y0 = (int)roundf(y);

    text(x, y, open ? C_BAD : C_DIM, "PA");
    if (!open)
        /* from the lower left to the upper right of the glyphs, one
         * pixel per step: whole pixels, no smoothing */
        for (int i = 0; i <= 11; i++)
            px_rect(x0 + i, y0 + 10 - (i * 8) / 11, 1, 1, C_BAD);
}

/* The CAL mark: TX carrier calibration of the current level
 * (status.txdc_state of fartd); "--" for a fartd without it. */
static void cal_mark(float x, float y, enum fu_cal c)
{
    if (c == FU_CAL_UNKNOWN) {
        text(x + cw, y, C_DIM, "--");
        return;
    }
    text(x, y, c == FU_CAL_OK ? C_OK : c == FU_CAL_STALE ? C_WARN : C_DIM,
         "CAL");
}

/* Colour of a link quality word: GOOD green, POOR red, BUSY amber. */
static Color lq_color(enum fu_lq_class q)
{
    return q == FU_LQ_GOOD ? C_OK : q == FU_LQ_POOR ? C_BAD :
           q == FU_LQ_BUSY ? C_WARN : C_DIM;
}

/* The link quality of the link peer, right-aligned at x (nothing while
 * it is not known). QRM takes its place from the first busy state of the
 * channel until the link is off. */
static bool lq_shown(const struct fu_app *a)
{
    return a->qrm || a->lq.shown != FU_LQ_NONE;
}

static void lq_word(const struct fu_app *a, float x, float y)
{
    if (a->qrm)
        rtext(x, y, C_WARN, "QRM");
    else if (a->lq.shown != FU_LQ_NONE)
        rtext(x, y, lq_color(a->lq.shown), fu_lq_name(a->lq.shown));
}

/* The uplink of a hotspot for line 6: "UP usb0" green, "failed" red,
 * "waiting" or "starting" amber, "no uplink" grey. */
static const char *uplink_word(const struct fu_station *st, Color *c)
{
    static char b[24];

    if (!strcmp(st->uplink, "up")) {
        snprintf(b, sizeof(b), "UP %.8s", st->uplink_if[0] ? st->uplink_if : "--");
        *c = C_OK;
        return b;
    }
    if (!strcmp(st->uplink, "failed")) {
        *c = C_BAD;
        return "failed";
    }
    if (!strcmp(st->uplink, "waiting") || !strcmp(st->uplink, "starting")) {
        *c = C_WARN;
        return st->uplink;
    }
    *c = C_DIM;
    return "no uplink";
}

/* Line 6 of a client: the network it wants with the link off, the scan,
 * the join, the refusal, or its hotspot with RSSI and SNR. */
static void link_line_client(const struct fu_view *v, int line)
{
    const struct fu_app *a = v->app;
    const struct fu_assoc *as = &v->st->assoc;
    char b[40];

    if (!a->link.on) {
        textf(2, ly(line), C_DIM, "CLIENT %.19s", as->network_want[0] ?
              as->network_want : a->rc.network);
        return;
    }
    if (!strcmp(as->state, "joining")) {
        textf(2, ly(line), C_VAL, "joining %.18s", as->hotspot_callsign[0] ?
              as->hotspot_callsign : "--");
        return;
    }
    if (!strcmp(as->state, "rejected")) {
        snprintf(b, sizeof(b), "%s", as->reject_reason);
        for (char *p = b; *p; p++)
            if (*p == '-')
                *p = ' ';
        textf(2, ly(line), C_BAD, "refused: %.17s", b);
        return;
    }
    if (strcmp(as->state, "associated") || !a->peer_seen) {
        textf(2, ly(line), C_WARN, "scan %2zu net%s", v->st->n_net,
              v->st->n_net == 1 ? "" : "s");
        return;
    }
    snprintf(b, sizeof(b), "%.9s %.0fdBFS %.0fdB", nb_name(&a->peer),
             a->peer.rssi_db, a->peer.snr_db);
    if (lq_shown(a)) {
        if (strlen(b) > 21)
            snprintf(b, sizeof(b), "%.9s %.0fdB %.0fdB", nb_name(&a->peer),
                     a->peer.rssi_db, a->peer.snr_db);
        b[21] = '\0';
        lq_word(a, FU_W - 2, ly(line));
    }
    text(2, ly(line), fu_link_up(a->link.state) ? C_OK : C_VAL, b);
}

/* Line 6 of a hotspot: its network with the link off, else the present
 * clients and the uplink. */
static void link_line_hotspot(const struct fu_view *v, int line)
{
    const struct fu_app *a = v->app;
    const struct fu_station *st = v->st;
    int n = st->wake_clients_present;
    char b[24];
    Color uc;
    const char *u;

    if (!a->link.on) {
        textf(2, ly(line), C_DIM, "HOTSPOT %.12s %s",
              fu_roleconf_net_name(&a->rc, st->callsign),
              a->rc.open ? "open" : "closed");
        return;
    }
    if (n <= 0)
        snprintf(b, sizeof(b), "no client  ");
    else
        snprintf(b, sizeof(b), "%d client%s  ", n, n == 1 ? "" : "s");
    u = uplink_word(st, &uc);
    text(2, ly(line), n > 0 ? C_OK : C_VAL, b);
    text(2 + cw * (float)strlen(b), ly(line), uc, u);
    if (lq_shown(a) && strlen(b) + strlen(u) <= 21)
        lq_word(a, FU_W - 2, ly(line));
}

/* The link peer while the link is on: its RSSI and SNR, or the search. */
static void link_line(const struct fu_view *v, int line)
{
    const struct fu_app *a = v->app;
    const struct fu_link *l = &a->link;
    char pn[16], b[40];
    int t = (int)(v->now - l->t_state);

    if (a->peer.callsign[0] && strcmp(a->peer.callsign, "-"))
        snprintf(pn, sizeof(pn), "%.9s", a->peer.callsign);
    else
        snprintf(pn, sizeof(pn), "0x%04x", a->peer.addr);
    if (!a->peer.addr) {
        textf(2, ly(line), C_WARN, "no stations heard %d:%02d", t / 60, t % 60);
        return;
    }
    if (l->state == FL_SEARCH || !a->peer_seen) {
        textf(2, ly(line), C_WARN, "%s searching %d:%02d", pn, t / 60, t % 60);
        return;
    }
    snprintf(b, sizeof(b), "%s %.0fdBFS %.0fdB", pn, a->peer.rssi_db,
             a->peer.snr_db);
    if (lq_shown(a)) {
        /* the quality word at the right: 21 columns are left */
        if (strlen(b) > 21)
            snprintf(b, sizeof(b), "%s %.0fdB %.0fdB", pn, a->peer.rssi_db,
                     a->peer.snr_db);
        b[21] = '\0';
        lq_word(a, FU_W - 2, ly(line));
    }
    text(2, ly(line), fu_link_up(l->state) ? C_OK : C_VAL, b);
}

/* Columns of the RF and IP rows: "RF RX  -12dB  TX -63dBm*",
 * "IP RX   1.2M  TX 456.8k". The PA and CAL marks: top right. */
#define COL_RX 3
#define COL_TX 14
#define COL_MARK 23

/* A profile in use, `P13`, or `--` while no DATA frame went that way. */
static void prof_in_use(float x, float y, Color c, unsigned profile)
{
    if (profile)
        textf(x, y, c, "P%u", profile);
    else
        text(x, y, C_DIM, "--");
}

/*
 * Line 1 of STA while the rate selection of fartd runs: `AUTO` and the
 * profiles in use with the link peer, of our DATA frames (TX) and of
 * its ones (RX). Before the first DATA frame the profiles that the
 * selection chooses from, `AUTO P7-13`.
 */
static void profile_auto(const struct fu_view *v)
{
    const struct fu_station *st = v->st;
    const struct fu_neighbour *p = &v->app->peer;

    text(2, ly(1), C_TXT, "AUTO");
    if (!v->app->peer_seen || (!p->tx_profile && !p->rx_profile)) {
        textf(2 + 5 * cw, ly(1), C_VAL, "P%u-%u", st->rate_lo, st->rate_hi);
        return;
    }
    text(2 + 5 * cw, ly(1), C_DIM, "TX");
    prof_in_use(2 + 8 * cw, ly(1), C_VAL, p->tx_profile);
    text(2 + 12 * cw, ly(1), C_DIM, "RX");
    prof_in_use(2 + 15 * cw, ly(1), C_VAL, p->rx_profile);
}

/*
 * STA: this station. The header has the link state and the battery; the
 * other stations belong to HEAR. Lines: carrier, profile, the RF and IP
 * rows (RX and TX columns; RX "sleep" during the RX sleep of fartd), GNSS, CPU, the link peer (while the link is
 * on), the date and time (with the laptop network NET while the link is
 * on or the link mode runs).
 */
static void screen_status(const struct fu_view *v)
{
    const struct fu_station *st = v->st;
    const struct fu_field *f = v->field;
    const struct fu_app *a = v->app;
    char b[32];
    double r = fu_rx_reduction(st);

    if (a->sta_page == SP_COUNTERS) {
        screen_counters(v);
        return;
    }
    if (a->sta_page == SP_INFO) {
        screen_info(v);
        return;
    }
    if (a->sta_page == SP_NET) {
        screen_net(v);
        return;
    }
    if (!v->fartd_ok) {
        text(2, ly(0), C_BAD, "fartd not running");
    } else {
        textf(2, ly(0), C_VAL, "%.3f MHz", st->rf_center_hz / 1e6);
        if (st->freq_corr_hz != 0)
            textf(2 + 12 * cw, ly(0), C_TXT, "%+.0f", st->freq_corr_hz);
        if (fu_rate_auto(st)) {
            profile_auto(v);
        } else {
            textf(2, ly(1), C_TXT, "P%u", st->profile);
            textf(2 + 3 * cw, ly(1), C_VAL, "%.15s", st->phy_name);
        }
        /* the backend of the LinHT: the longest name ends in column 17 */
        text(2 + 19 * cw, ly(1), C_DIM, fu_backend_short(st->backend));
        /* RF: RX gain reduction as a negative dB value, the TX level;
         * amber while the RX gain is reduced or a PA level is selected */
        text(2, ly(2), C_DIM, "RF");
        text(2 + COL_RX * cw, ly(2), C_DIM, "RX");
        if (!strcmp(st->rx_state, "asleep"))
            text(2 + (COL_RX + 3) * cw, ly(2), C_DIM, "sleep");
        else if (isnan(r))
            text(2 + (COL_RX + 3) * cw, ly(2), C_DIM, "--");
        else
            textf(2 + (COL_RX + 3) * cw, ly(2), r > 0 ? C_WARN : C_VAL,
                  "%4.0fdB", r > 0 ? -r : 0.0);
        text(2 + COL_TX * cw, ly(2), C_DIM, "TX");
        if (isnan(st->txpower_dbm))
            textf(2 + (COL_TX + 3) * cw, ly(2), C_VAL, "%.9s",
                  st->txpower[0] ? st->txpower : "--");
        else
            textf(2 + (COL_TX + 3) * cw, ly(2),
                  st->txpower_pa == 1 ? C_WARN : C_VAL, "%.0fdBm%s",
                  st->txpower_dbm, strchr(st->txpower, '*') ? "*" : "");
        /* IP: bytes through radio0 since fartd made it */
        fu_fmt_bytes(b, sizeof(b), f->net_rx);
        text(2, ly(3), C_DIM, "IP");
        text(2 + COL_RX * cw, ly(3), C_DIM, "RX");
        textf(2 + (COL_RX + 3) * cw, ly(3), C_VAL, "%6.6s", b);
        fu_fmt_bytes(b, sizeof(b), f->net_tx);
        text(2 + COL_TX * cw, ly(3), C_DIM, "TX");
        textf(2 + (COL_TX + 3) * cw, ly(3), C_VAL, "%.7s", b);
        /* top right: the TX carrier calibration of the current level */
        cal_mark(2 + COL_MARK * cw, ly(1), fu_cal_state(st->txdc_state));
    }
    /* top right: the PA lock */
    pa_mark(2 + (COL_MARK + 1) * cw, ly(0), fu_pa_lock_state(a) == FU_PA_OPEN);
    /* GNSS of linht-gnssd: fix, satellites used, best C/N0 */
    if (f->has_gnss) {
        char cno[8] = "";

        if (f->has_cno)
            snprintf(cno, sizeof(cno), " %.0fdB", f->cno_best);
        kv(4, "GNSS", f->gnss_fix ? C_OK : C_WARN, "%s %.0f sat%s",
           f->gnss_fix ? f->gnss_fixs : "no fix", f->has_sats ? f->sats : 0,
           cno);
    } else {
        kv(4, "GNSS", C_DIM, "--");
    }
    /* CPU: temperature and the load of each core */
    fu_fmt_temp(b, sizeof(b), f);
    text(2, ly(5), C_DIM, "CPU");
    text(2 + 4 * cw, ly(5), temp_color(f, C_TXT), b);
    /* the load of each core at columns 8 and 12 ("100%" fits); the
     * charger mark from column 17 */
    for (int i = 0; i < v->cpu->n && i < 2; i++) {
        double l = v->cpu->load[i];

        if (l < 0)
            text(2 + (8 + 4 * i) * cw, ly(5), C_DIM, "--");
        else
            textf(2 + (8 + 4 * i) * cw, ly(5), l > 0.85 ? C_WARN : C_VAL,
                  "%.0f%%", 100 * l);
    }
    /* the charger quiet lease of the link: HIZ held, or refused and why */
    if (a->quiet == 1) {
        rtext(FU_W - 2, ly(5), C_OK, "HIZ");
    } else if (a->quiet == -1) {
        const char *w = a->quiet_why;

        rtext(FU_W - 2, ly(5), C_BAD, TextFormat("HIZ %.5s",
              !strcmp(w, "low-battery") || !strcmp(w, "LowBattery") ? "lowbt" :
              !strcmp(w, "fault") || !strcmp(w, "Fault") ? "fault" :
              !strcmp(w, "chip") || !strcmp(w, "Chip") ? "chip" :
              !strcmp(w, "TooManyHolders") ? "full" :
              !strcmp(w, "no daemon") || !strcmp(w, "no bus") ? "--" : w));
    }
    /* line 6: busy, else the link peer (by role), else a busy channel,
     * else the network of a client or a hotspot */
    if (a->busy[0] && v->now < a->busy_until) {
        text(2, ly(6), C_WARN, a->busy);
    } else if (a->link.on && a->role == FU_ROLE_CLIENT) {
        link_line_client(v, 6);
    } else if (a->link.on && a->role == FU_ROLE_HOTSPOT) {
        link_line_hotspot(v, 6);
    } else if (a->link.on) {
        link_line(v, 6);
    } else if (v->fartd_ok && !strcmp(st->busy_state, "busy")) {
        fu_busy_text(st->busy_cause, st->busy_share_pct, 0,
                     st->busy_carrier_db, b, sizeof(b));
        textf(2, ly(6), C_WARN, "%s%s", strncmp(b, "busy", 4) ? "" :
              "channel ", b);
    } else if (v->fartd_ok && a->role == FU_ROLE_CLIENT) {
        link_line_client(v, 6);
    } else if (v->fartd_ok && a->role == FU_ROLE_HOTSPOT) {
        link_line_hotspot(v, 6);
    }
    /* line 7: the date and time of the unit, centred; with the link or a
     * link mode: the laptop network (NET up, starting, down, off) and the
     * time only. At the right the source of the clock: G GNSS, N NTP, R
     * the RTC at boot, - none */
    {
        char t[32], n[32];
        int ns = fu_net_text(a, v->now, n, sizeof(n));
        long now = (long)time(NULL);
        double age;
        enum fu_clk cs = fu_clock_source(f, now, &age);
        char cl[2] = { fu_clock_letter(cs), '\0' };

        fu_fmt_clock(t, sizeof(t), now, false);
        if (!ns) {
            text((FU_W - cw * (float)strlen(t)) / 2, ly(7), C_TXT, t);
        } else {
            const char *hm = strchr(t, ' ') ? strchr(t, ' ') + 1 : t;
            int room = (int)((FU_W - 4) / cw) - 6 - (int)strlen(hm) - 1;

            kv(7, "NET", ns == 1 ? C_OK : ns == 2 ? C_WARN :
               ns == 3 ? C_BAD : C_DIM, "%.*s", room < 0 ? 0 : room, n);
            rtext(FU_W - 2 - 2 * cw, ly(7), C_TXT, hm);
        }
        rtext(FU_W - 2, ly(7), cs == FU_CLK_RTC ? C_TXT : cs == FU_CLK_NONE ?
              C_WARN : C_OK, cl);
    }
}

/*
 * STA, DOWN: the operating information of the unit. The FART version,
 * the uptime, the source of the clock and its age, the battery of
 * linht-chargerd (voltage, SoC, state; the learned capacity and whether
 * it is reliable; the run time left or the time to full), the CPU
 * temperature and the load averages.
 */
static void screen_info(const struct fu_view *v)
{
    const struct fu_field *f = v->field;
    long now = (long)time(NULL);
    double age;
    enum fu_clk cs = fu_clock_source(f, now, &age);
    char b[32], c[32];

    kv(0, "FART", v->version[0] ? C_VAL : C_DIM, "%.21s",
       v->version[0] ? v->version : "--");
    fu_fmt_uptime(b, sizeof(b), f->uptime_s);
    kv(1, "up", f->uptime_s >= 0 ? C_VAL : C_DIM, "%s", b);
    /* the clock: its source, and since when */
    fu_fmt_dur(b, sizeof(b), age);
    if (cs == FU_CLK_NONE)
        kv(2, "clock", C_WARN, "none");
    else if (isnan(age))
        kv(2, "clock", C_OK, "%s", fu_clock_name(cs));
    else
        kv(2, "clock", cs == FU_CLK_RTC ? C_TXT : C_OK, "%s %s ago",
           fu_clock_name(cs), b);
    /* the battery: voltage, SoC, what the charger does */
    if (f->bat_bus) {
        snprintf(c, sizeof(c), "%s", f->bat_state);
        for (char *p = c; *p; p++)
            if (*p == '-')
                *p = ' ';
        if (f->has_soc)
            kv(3, "BAT", f->bat_mode == FU_BAT_FAULT ? C_BAD : C_VAL,
               "%.2fV %.0f%% %.10s", f->vbat_v, f->soc_pct, c);
        else
            kv(3, "BAT", f->bat_mode == FU_BAT_FAULT ? C_BAD : C_VAL,
               "%.2fV %.14s", f->vbat_v, c);
    } else {
        kv(3, "BAT", C_DIM, "-- no linht-chargerd");
    }
    /* the learned capacity, amber while it is an estimate */
    if (!isnan(f->cap_wh))
        kv(4, "cap", f->cap_reliable == 1 ? C_VAL : C_WARN, "%.1f Wh %s",
           f->cap_wh, f->cap_reliable == 1 ? "reliable" :
           f->cap_reliable == 0 ? "not reliable" : "");
    else
        kv(4, "cap", C_DIM, "--");
    /* on battery: the run time left; charging: the time to full */
    if (f->ttf_s >= 0) {
        fu_fmt_dur(b, sizeof(b), f->ttf_s);
        kv(5, "full in", C_VAL, "%s", b);
    } else {
        fu_fmt_dur(b, sizeof(b), f->runtime_s);
        kv(5, "runtime", f->runtime_s >= 0 ? C_VAL : C_DIM, "%s", b);
    }
    /* the CPU: temperature, the load averages of 1, 5 and 15 min */
    fu_fmt_temp(b, sizeof(b), f);
    text(2, ly(6), C_DIM, "CPU");
    text(2 + 4 * cw, ly(6), temp_color(f, C_TXT), b);
    if (f->load[0] >= 0)
        kv(7, "load", C_VAL, "%.2f %.2f %.2f", f->load[0], f->load[1],
           f->load[2]);
    else
        kv(7, "load", C_DIM, "--");
}

/*
 * STA, DOWN twice (a client or a hotspot): the network of the role. A
 * client: its address, the gateway with the uplink of the hotspot, the
 * DNS servers, the lease. A hotspot: its address, the pool with the
 * clients, the uplink.
 */
static void screen_net(const struct fu_view *v)
{
    const struct fu_station *st = v->st;
    const struct fu_assoc *as = &st->assoc;
    const struct fu_app *a = v->app;

    if (!v->fartd_ok) {
        text(2, ly(0), C_BAD, "fartd not running");
        return;
    }
    if (a->role == FU_ROLE_HOTSPOT) {
        char pool[24] = "--";

        /* the pool as ".10-.99" when both ends share the first three
         * numbers with the address of the hotspot */
        if (a->pool[0]) {
            char first[24];
            const char *d = strchr(a->pool, '-'), *l1;

            snprintf(first, sizeof(first), "%.*s",
                     d ? (int)(d - a->pool) : 0, a->pool);
            l1 = strrchr(first, '.');
            if (d && l1 && strrchr(d, '.'))
                snprintf(pool, sizeof(pool), "%.4s-%.4s", l1, strrchr(d, '.'));
            else
                snprintf(pool, sizeof(pool), "%.20s", a->pool);
        }
        text(2, ly(0), C_TXT, "NETWORK");
        textf(2 + 8 * cw, ly(0), C_VAL, "%.17s",
              fu_roleconf_net_name(&a->rc, st->callsign));
        kv(1, "IP", st->ipv4[0] ? C_VAL : C_DIM, "%s",
           st->ipv4[0] ? st->ipv4 : "--");
        kv(2, "pool", a->pool[0] ? C_VAL : C_DIM, "%s  %d used", pool,
           as->clients < 0 ? 0 : as->clients);
        kv(3, "uplink", !strcmp(st->uplink, "up") ? C_OK :
           !strcmp(st->uplink, "failed") ? C_BAD :
           !strcmp(st->uplink, "off") || !strcmp(st->uplink, "-") ? C_DIM : C_WARN,
           "%s %s %s", st->uplink_if[0] ? st->uplink_if : "--",
           st->uplink_ipv4[0] ? st->uplink_ipv4 : "--",
           st->uplink[0] ? st->uplink : "--");
        kv(4, "net", C_VAL, "%s", as->closed == 1 ? "closed" :
           as->closed == 0 ? "open" : "--");
        return;
    }
    text(2, ly(0), C_TXT, "NETWORK");
    textf(2 + 8 * cw, ly(0), C_VAL, "%.17s", as->network_name[0] ?
          as->network_name : "--");
    kv(1, "IP", as->ipv4[0] ? C_VAL : C_DIM, "%s", as->ipv4[0] ? as->ipv4 : "--");
    kv(2, "GW", as->gateway[0] ? C_VAL : C_DIM, "%s uplink %s",
       as->gateway[0] ? as->gateway : "--",
       as->uplink == 1 ? "yes" : as->uplink == 0 ? "no" : "--");
    kv(3, "DNS", as->dns[0] ? C_VAL : C_DIM, "%.21s", as->dns[0] ? as->dns : "--");
    if (!strcmp(as->state, "associated"))
        kv(4, "lease", C_VAL, "%.0f s", as->lease_left_s);
    else
        kv(4, "lease", C_DIM, "--");
}

static void screen_set(const struct fu_view *v)
{
    const struct fu_app *a = v->app;
    int rows[SR_N], n = fu_set_rows(a, rows), pos = 0, first;

    for (int k = 0; k < n; k++)
        if (rows[k] == a->set_sel)
            pos = k;
    first = pos > 7 ? pos - 7 : 0;
    for (int k = first; k < n && k < first + 8; k++) {
        char lab[16], val[24];
        int i = rows[k];
        bool on = a->set_sel == i;
        int row = k - first;
        bool radio = fu_set_row_fartd(i);
        enum fu_pa_lock pl = fu_pa_lock_state(a);
        bool busy = radio && a->busy[0] && v->now < a->busy_until;

        fu_set_row_text(a, v->st, i, lab, sizeof(lab), val, sizeof(val));
        if (on)
            px_rect(0, (int)ly(row) - 1, FU_W, LINE_H, C_SEL);
        text(2, ly(row), on ? C_TXT : C_DIM, lab);
        rtext(FU_W - 2, ly(row), busy ? C_WARN :
              fu_set_row_dim(a, i) ? C_DIM :
              i == SR_NETOPEN && a->rc.open ? C_WARN :
              i == SR_ADDR && fu_addr_conflict(v->st) ? C_BAD :
              i == SR_POWER && v->st->txpower_pa == 1 ? C_WARN :
              i == SR_PA && pl == FU_PA_LOCKED ? C_OK :
              i == SR_PA ? C_WARN :
              i == SR_KEY && !strcmp(val, "none") ? C_WARN : C_VAL,
              busy ? "wait" : val);
    }
}

/* The channel busy question above its choices: the values of fartd and
 * what they mean for the link. */
static void busy_lines(const struct fu_view *v)
{
    const struct fu_busy *b = &v->app->busyq;
    char t[32];

    fu_busy_text(b->cause, b->share_pct, b->window_s, b->carrier_db, t,
                 sizeof(t));
    text(2, ly(1), C_WARN, t);
    if (!isnan(b->peak_dbfs) && !isnan(b->floor_dbfs))
        textf(2, ly(2), C_VAL, "peak %.0f floor %.0f dBFS", b->peak_dbfs,
              b->floor_dbfs);
    text(2, ly(3), C_DIM, "FART waits while it hears");
    text(2, ly(4), C_DIM, "it, better retune");
}

static void screen_choose(const struct fu_view *v)
{
    const struct fu_app *a = v->app;
    int n = a->choose_for == CH_POWER ? a->levels.n : a->choose_n;
    int first = a->choose_sel > 6 ? a->choose_sel - 6 : 0;
    bool ask = a->choose_for == CH_ROLE_ASK || a->choose_for == CH_OPEN_ASK;
    /* the first line of the choices: under the values of the question */
    int row0 = a->choose_for == CH_BUSY ? 5 : ask ? 3 : 1;

    text(2, ly(0), a->choose_for == CH_BUSY || ask ? C_WARN : C_TXT,
         fu_choose_title(a));
    if (a->choose_for == CH_BUSY)
        busy_lines(v);
    if (a->choose_for == CH_OPEN_ASK)
        text(2, ly(1), C_TXT, "any callsign joins");
    if (a->choose_for == CH_ROLE_ASK)
        text(2, ly(1), C_TXT, a->role_pick == FU_ROLE_PEER ? "talk to peers only" :
             a->role_pick == FU_ROLE_CLIENT ? "join a hotspot" :
             "run a network");
    if (ask)
        text(2, ly(2), C_WARN, "fartd restarts");
    if (a->choose_for == CH_POWER && !a->levels.valid) {
        text(2, ly(2), C_DIM, "no level list");
        return;
    }
    for (int i = first; i < n && i < first + 8 - row0; i++) {
        char b[32];
        int row = row0 + i - first;
        bool on = a->choose_sel == i;
        Color c = on ? C_TXT : C_DIM;

        fu_choose_item(a, i, b, sizeof(b));
        if (on)
            px_rect(0, (int)ly(row) - 1, FU_W, LINE_H, C_SEL);
        if (a->choose_for == CH_POWER) {
            const struct fu_level *x = &a->levels.lv[i];
            const char *why = fu_level_refusal(&a->levels, i);

            /* short reasons: the row has 7 free columns */
            const char *w = !why ? (x->pa ? "PA" : "") :
                            !strcmp(why, "PA not allowed") ? "locked" :
                            !strcmp(why, "drive limit") ? "drive" :
                            !strcmp(why, "not calibrated") ? "no cal" : "no";

            textf(2, ly(row), why ? C_DIM : x->pa ? C_WARN : c, "%c%s",
                  i == a->levels.cur ? '>' : ' ', b);
            rtext(FU_W - 2, ly(row), why ? C_DIM : x->pa ? C_WARN : C_VAL, w);
        } else {
            text(4, ly(row), c, b);
        }
    }
    if (a->choose_for == CH_AUTH) {
        static const char *const what[FU_AUTH_MODES][2] = {
            { "nobody is checked", "" },
            { "every station passes,", "confirmed keys marked" },
            { "only confirmed keys", "get a link" },
        };
        int m = a->choose_sel < FU_AUTH_MODES ? a->choose_sel : 0;

        text(2, ly(5), C_DIM, what[m][0]);
        text(2, ly(6), C_DIM, what[m][1]);
        text(2, ly(7), C_WARN, "ENTER: fartd restarts");
    }
    if (a->choose_for == CH_BACKEND) {
        /* why the unit cannot run linht-m33, or the profile it gets */
        unsigned p = fu_backend_profile(a, v->st, FU_BACKEND_M33);

        if (a->m33_why[0])
            textf(2, ly(4), C_DIM, "m33: %.20s", a->m33_why);
        else if (a->choose_sel == FU_BACKEND_M33 && p && p != v->st->profile)
            textf(2, ly(4), C_WARN, "P%u not on m33: P%u", v->st->profile, p);
    }
    if (a->choose_for == CH_ROLE || a->choose_for == CH_NETOPEN ||
        a->choose_for == CH_BEACON || a->choose_for == CH_UPLINK ||
        a->choose_for == CH_BACKEND)
        text(2, ly(7), C_WARN, "ENTER: fartd restarts");
    if (a->choose_for == CH_ADDR && v->st->valid) {
        /* what the station has now, and the conflict in words */
        /* the address, and the address of radio0: with [net] ipv4 =
         * auto its last two numbers are the node address, and the laptop
         * of the link mode is 10.74 and the same two numbers */
        textf(2, ly(6), C_DIM, "0x%04X %.17s", v->st->addr, v->st->ipv4);
        if (fu_addr_conflict(v->st))
            textf(2, ly(7), C_BAD, "IN USE: %.14s",
                  v->st->addr_with[0] && strcmp(v->st->addr_with, "-") ?
                  v->st->addr_with : "other station");
        else
            textf(2, ly(7), C_DIM, "%s", !strcmp(v->st->addr_mode, "fixed") ?
                  "fixed" : "automatic");
    }
}

/* Colour of a key state (UX.md): verified green, heard amber, denied,
 * changed and bad red, unsigned grey. */
static Color key_color(enum fu_keyst k)
{
    switch (k) {
    case FU_KS_VERIFIED: return C_OK;
    case FU_KS_HEARD: return C_WARN;
    case FU_KS_DENIED: case FU_KS_CHANGED: case FU_KS_BAD: return C_BAD;
    default: return C_DIM;
    }
}

/* The key mark of a network: as a station, and '!' in amber for a closed
 * network whose key is not verified as a hotspot key here. */
static void net_mark(const struct fu_network *w, char *m, Color *c)
{
    struct fu_neighbour n;

    memset(&n, 0, sizeof(n));
    snprintf(n.auth, sizeof(n.auth), "%s", w->auth);
    snprintf(n.key_state, sizeof(n.key_state), "%s", w->key_state);
    if (w->closed && !(w->key_hotspot && fu_key_state(&n) == FU_KS_VERIFIED)) {
        *m = '!';
        *c = C_WARN;
        return;
    }
    *m = fu_key_mark(fu_key_state(&n));
    *c = key_color(fu_key_state(&n));
}

/* The mark of a key result alone ("verified", "unknown-key",
 * "unsigned"). */
static char auth_mark(const char *auth, Color *c)
{
    struct fu_neighbour n;

    memset(&n, 0, sizeof(n));
    snprintf(n.auth, sizeof(n.auth), "%s", auth);
    *c = key_color(fu_key_state(&n));
    return fu_key_mark(fu_key_state(&n));
}

/* A station of two lines: the partners of a peer and the refused
 * stations, as before the roles. */
static void hear_station(const struct fu_view *v, const struct fu_neighbour *nb,
                         int row)
{
    const struct fu_app *a = v->app;
    bool peer = a->peer.addr && nb->addr == a->peer.addr;
    enum fu_keyst ks = fu_key_state(nb);
    char mark[2] = { fu_key_mark(ks), '\0' }, age[8];

    fu_fmt_age(age, sizeof(age), nb->last_heard_s);
    textf(2, ly(row), strcmp(nb->callsign, "-") ? C_TXT : C_DIM,
          "%s%s", nb_name(nb), peer ? " *" : "");
    rtext(FU_W - 2, ly(row), nb->last_heard_s > 60 ? C_WARN : C_DIM, age);
    /* the key mark, one column left of the age */
    rtext(FU_W - 2 - cw * (float)(strlen(age) + 1), ly(row), key_color(ks),
          mark);
    if (nb->refused) {
        char why[32];

        fu_key_text(nb, why, sizeof(why));
        text(8, ly(row + 1), C_BAD, why);
    } else if (nb->has_cfo)
        textf(8, ly(row + 1), C_VAL, "%4.0f %4.1fdB %+5.0fHz",
              nb->rssi_db, nb->snr_db, nb->cfo_hz);
    else
        textf(8, ly(row + 1), C_VAL, "%4.0fdBFS %4.1fdB", nb->rssi_db,
              nb->snr_db);
}

/*
 * One line of HEAR (26 columns): a network "*FART-NET   21dB U +  3s", a
 * client of the hotspot "*N0CALL .12 21dB + 412s", a station that wants to
 * join "JOIN? N0CALL-1   18dB ?", a client of the own network, or another
 * station "H N0HOST        12dB" in grey.
 */
static void hear_line(const struct fu_view *v, const struct fu_hear_item *it,
                      int row)
{
    const struct fu_app *a = v->app;
    const struct fu_station *st = v->st;
    float y = ly(row), xr = FU_W - 2;
    char m[2] = " ", b[24];
    Color mc = C_DIM;

    switch (it->kind) {
    case HI_NET: {
        const struct fu_network *w = &st->net[it->i];

        fu_fmt_age(b, sizeof(b), w->age_s);
        rtext(xr, y, w->age_s > 60 ? C_WARN : C_DIM, b);
        net_mark(w, m, &mc);
        text(2 + 20 * cw, y, mc, m);
        if (w->uplink)
            text(2 + 18 * cw, y, C_OK, "U");
        textf(2 + 13 * cw, y, C_VAL, "%3.0fdB", w->snr_db);
        textf(2, y, C_TXT, "%c%.12s", w->selected ? '*' : ' ',
              w->name[0] ? w->name : w->callsign[0] ? w->callsign : "--");
        return;
    }
    case HI_CLIENT: {
        const struct fu_client *c = &st->cl[it->i];
        const struct fu_neighbour *nb = NULL;
        char ip[24];
        const char *dot;
        Color tc = c->present ? C_TXT : C_DIM, vc = c->present ? C_VAL : C_DIM;

        for (size_t i = 0; i < st->n_nb; i++)
            if (st->nb[i].addr == c->addr)
                nb = &st->nb[i];
        /* the last number of its address, ".12" */
        snprintf(ip, sizeof(ip), "%.*s", (int)strcspn(c->ipv4, "/"), c->ipv4);
        dot = strrchr(ip, '.');
        snprintf(b, sizeof(b), "%.0fs", c->lease_left_s);
        rtext(xr, y, vc, b);
        m[0] = auth_mark(c->auth, &mc);
        rtext(xr - cw * (float)(strlen(b) + 1), y, c->present ? mc : C_DIM, m);
        if (nb)
            textf(2 + 14 * cw, y, vc, "%3.0fdB", nb->snr_db);
        textf(2, y, tc, "%c%.9s", a->peer.addr == c->addr ? '*' : ' ',
              c->callsign[0] ? c->callsign : "-");
        textf(2 + 10 * cw, y, vc, "%.4s", dot ? dot : "--");
        return;
    }
    case HI_JOIN: {
        const struct fu_neighbour *nb = &st->sx[it->i];
        enum fu_keyst ks = fu_key_state(nb);

        text(2, y, C_WARN, "JOIN?");
        textf(2 + 6 * cw, y, C_TXT, "%.10s", nb_name(nb));
        textf(2 + 17 * cw, y, C_VAL, "%3.0fdB", nb->snr_db);
        m[0] = fu_key_mark(ks);
        text(2 + 23 * cw, y, key_color(ks), m);
        return;
    }
    case HI_MEMBER: {
        const struct fu_neighbour *nb = &st->nb[it->i];
        enum fu_keyst ks = fu_key_state(nb);

        fu_fmt_age(b, sizeof(b), nb->last_heard_s);
        rtext(xr, y, nb->last_heard_s > 60 ? C_WARN : C_DIM, b);
        m[0] = fu_key_mark(ks);
        rtext(xr - cw * (float)(strlen(b) + 1), y, key_color(ks), m);
        textf(2 + 14 * cw, y, C_VAL, "%3.0fdB", nb->snr_db);
        textf(2, y, C_TXT, "C %.11s", nb_name(nb));
        return;
    }
    default: {
        /* not a partner: grey, with its role */
        const struct fu_neighbour *nb = it->kind == HI_REFUSED ? &st->sx[it->i]
                                                                : &st->nb[it->i];
        enum fu_role r = fu_nb_role(nb);

        textf(2, y, C_DIM, "%c %-13.13s %3.0fdB", r == FU_ROLE_HOTSPOT ? 'H' :
              r == FU_ROLE_CLIENT ? 'C' : 'P', nb_name(nb), nb->snr_db);
        if (it->kind == HI_REFUSED)
            text(2 + 23 * cw, y, C_BAD, "X");
        return;
    }
    }
}

static void screen_hear(const struct fu_view *v)
{
    const struct fu_station *st = v->st;
    const struct fu_app *a = v->app;
    struct fu_hear_item it[FU_HEAR_MAX];
    int n = fu_hear_items(a, st, it, FU_HEAR_MAX), sel = a->sel, first = 0;
    int used = 0;

    if (!v->fartd_ok) {
        text(2, ly(0), C_BAD, "fartd not running");
        return;
    }
    if (n == 0) {
        text(2, ly(0), C_DIM, a->role == FU_ROLE_CLIENT ? "no networks heard" :
             a->role == FU_ROLE_HOTSPOT ? "no clients" : "no stations heard");
        return;
    }
    if (sel >= n)
        sel = n - 1;
    /* the first row: the selected one is on the screen (8 lines) */
    for (;;) {
        int lines = 0;

        for (int i = first; i <= sel; i++)
            lines += it[i].lines;
        if (lines <= 8 || first >= sel)
            break;
        first++;
    }
    for (int i = first; i < n; i++) {
        int h = it[i].lines, row = used;

        if (used + h > 8)
            break;
        used += h;
        if (i == sel)
            px_rect(0, (int)ly(row) - 1, FU_W, h * LINE_H, C_SEL);
        /* a thin grey line where a section begins */
        if (i > first && it[i].section != it[i - 1].section)
            px_rect(4, (int)ly(row) - 1, FU_W - 8, 1, C_DIM);
        if (it[i].kind == HI_PEER) {
            textf(2, ly(row), C_TXT, "%s *", nb_name(&a->peer));
            rtext(FU_W - 2, ly(row), C_WARN, "not heard");
            text(8, ly(row + 1), C_DIM, "link peer: aim here");
        } else if (h == 2) {
            hear_station(v, it[i].kind == HI_REFUSED ? &st->sx[it[i].i]
                                                     : &st->nb[it[i].i], row);
        } else {
            hear_line(v, &it[i], row);
        }
    }
}

/* PEER view: one station, big RSSI and SNR, the actions. */
static void screen_peer(const struct fu_view *v)
{
    const struct fu_app *a = v->app;
    const struct fu_neighbour *n = &a->target;
    char age[8], b[24];
    double cfo = fu_cfo_mean(&a->cfo);
    bool fresh = a->target_seen && n->last_heard_s < 5;
    Color vc = fresh ? C_VAL : C_DIM;
    int first = a->peer_sel > 3 ? a->peer_sel - 3 : 0;

    textf(2, ly(0), C_TXT, "%s%s", nb_name(n),
          a->peer.addr == n->addr ? " PEER" : "");
    if (a->target_seen) {
        fu_fmt_age(age, sizeof(age), n->last_heard_s);
        rtext(FU_W - 2, ly(0), fresh ? C_DIM : C_WARN, age);
    } else {
        snprintf(age, sizeof(age), "%s", "--");
        rtext(FU_W - 2, ly(0), C_BAD, "not heard");
    }
    /* the role of a hotspot or a client, left of the age */
    if (a->target_seen && fu_nb_role(n) != FU_ROLE_PEER)
        rtext(FU_W - 2 - cw * (float)(strlen(age) + 1), ly(0), C_DIM,
              fu_role_name[fu_nb_role(n)]);
    /* RSSI and SNR big, side by side, each with its small label */
    snprintf(b, sizeof(b), a->target_seen ? "%.0f" : "--", n->rssi_db);
    big(2, ly(1), vc, b);
    text(4 + 2 * cw * (float)strlen(b), ly(1) + 9, C_DIM, "RSSI");
    snprintf(b, sizeof(b), a->target_seen ? "%.1f" : "--", n->snr_db);
    big(82, ly(1), vc, b);
    text(84 + 2 * cw * (float)strlen(b), ly(1) + 9, C_DIM, "SNR");
    snprintf(b, sizeof(b), isnan(cfo) ? "CFO --" : "CFO %+.0f Hz", cfo);
    text(2, ly(3), vc, b);
    if (a->aim && a->focus.addr == n->addr)
        rtext(FU_W - 2, ly(3), C_OK, "AIM");
    /* the quality of the link with this station (link on, link peer) */
    if (a->link.on && a->peer.addr == n->addr)
        lq_word(a, FU_W - 2 - (a->aim && a->focus.addr == n->addr ? 4 * cw
                                                                  : 0),
                ly(3));
    /* the key: its state, the fingerprint, and whether the station
     * knows our key */
    {
        enum fu_keyst ks = fu_key_state(n);
        int acts[PX_N], na = fu_peer_acts(a, acts), line = 4, rows;

        if (ks != FU_KS_NONE) {
            fu_key_text(n, b, sizeof(b));
            text(2, ly(line++), n->refused ? C_BAD : key_color(ks), b);
            if (ks != FU_KS_UNSIGNED)
                textf(2, ly(line++), n->fp[0] ? C_VAL : C_DIM, "FP %s",
                      n->fp[0] ? n->fp : "--");
        }
        if (fu_key_asked(n))
            text(2, ly(line++), C_WARN, "does not know our key");
        /* one line of its section: the network, the lease, no partner */
        if (a->target_kind == HI_NET) {
            const struct fu_network *w = NULL;

            for (size_t i = 0; i < v->st->n_net; i++)
                if (v->st->net[i].addr == n->addr)
                    w = &v->st->net[i];
            textf(2, ly(line++), C_VAL, "net %.12s %s %s",
                  a->target_net[0] ? a->target_net : "--",
                  w && w->closed ? "closed" : "open",
                  w && w->uplink ? "up" : "no up");
        } else if (a->target_kind == HI_CLIENT) {
            const struct fu_client *c = fu_client_find(v->st, n->addr);

            if (c)
                textf(2, ly(line++), C_VAL, "%.15s lease %.0fs", n->ipv4[0] ?
                      n->ipv4 : "--", c->lease_left_s);
        } else if (a->target_kind == HI_JOIN) {
            text(2, ly(line++), C_WARN, "wants to join");
        } else if (a->target_kind == HI_OTHER) {
            text(2, ly(line++), C_DIM, "not a link partner");
        }
        /* the profiles in use with it, while the rate selection runs
         * and a row is left for the actions */
        if (fu_rate_auto(v->st) && a->target_seen && line < 7 &&
            (n->tx_profile || n->rx_profile)) {
            text(2, ly(line), C_DIM, "TX");
            prof_in_use(2 + 3 * cw, ly(line), vc, n->tx_profile);
            text(2 + 13 * cw, ly(line), C_DIM, "RX");
            prof_in_use(2 + 16 * cw, ly(line), vc, n->rx_profile);
            line++;
        }
        rows = 8 - line;
        first = a->peer_sel >= rows ? a->peer_sel - rows + 1 : 0;
        for (int i = first; i < na && i < first + rows; i++) {
            int row = line + i - first;
            bool on = a->peer_sel == i;

            fu_peer_act_text(a, acts[i], b, sizeof(b));
            if (on)
                px_rect(0, (int)ly(row) - 1, FU_W, LINE_H, C_SEL);
            text(4, ly(row), on ? C_TXT : C_DIM, b);
        }
    }
}

/* The fingerprint large, two groups per line, for reading aloud. */
static void big_fp(const char *fp, int line)
{
    char g[4][8], b[24];

    for (int i = 0; i < 4; i++)
        fu_fp_group(fp, i, g[i], sizeof(g[i]));
    for (int r = 0; r < 2; r++) {
        snprintf(b, sizeof(b), "%.7s %.7s", g[2 * r], g[2 * r + 1]);
        big((FU_W - 2 * cw * (float)strlen(b)) / 2, ly(line + 2 * r), C_VAL,
            b);
    }
}

/* SET, Station key: the own fingerprint, the mode, "New key" behind ENTER. */
static void screen_key(const struct fu_view *v)
{
    const struct fu_station *st = v->st;
    bool has = st->auth_fp[0] && strcmp(st->auth_fp, "-");
    int m = fu_auth_mode_index(st->auth_mode);

    text(2, ly(0), C_TXT, "STATION KEY");
    if (st->auth_sign >= 0)
        rtext(FU_W - 2, ly(0), st->auth_sign ? C_OK : C_WARN,
              st->auth_sign ? "signs" : "not signing");
    if (has)
        big_fp(st->auth_fp, 1);
    else
        text(2, ly(2), C_WARN, "no key");
    text(2, ly(6), C_DIM, "Signed links");
    rtext(FU_W - 2, ly(6), C_VAL, m >= 0 ? fu_auth_mode_text[m] : "--");
}

static unsigned long long d(unsigned long long a, unsigned long long b)
{
    return a >= b ? a - b : 0;
}

static void screen_counters(const struct fu_view *v)
{
    const struct fu_station *st = v->st;

    if (v->fartd_ok) {
        /* own MAC address: the number that the other unit sets as its
         * peer (SET, Peer, by number) */
        if (fu_addr_conflict(st))
            textf(2, ly(0), C_BAD, "THIS 0x%04x CONFLICT", st->addr);
        else
            textf(2, ly(0), C_TXT, "THIS 0x%04x = %u", st->addr, st->addr);
    }
    screen_counters_rows(v);
}

static void screen_counters_rows(const struct fu_view *v)
{
    const struct fu_station *st = v->st;

    if (!v->fartd_ok) {
        text(2, ly(0), C_BAD, "fartd not running");
        return;
    }
    kv(1, "TX", C_VAL, "%llu RX %llu", st->mac.tx_mpdu, st->mac.rx_mpdu);
    kv(2, "DLV", C_VAL, "%llu DROP %llu", st->mac.msdu_delivered,
       st->mac.msdu_dropped);
    kv(3, "RETRY", st->mac.tx_retry ? C_WARN : C_VAL, "%llu FAIL %llu",
       st->mac.tx_retry, st->mac.tx_fail);
    kv(4, "CRC", C_VAL, "%llu BAD %llu", st->phy.crc_ok, st->phy.crc_fail);
    kv(5, "HDR ERR", C_VAL, "%llu DUP %llu", st->phy.header_errors,
       st->mac.rx_dup);
    kv(6, "AIR", C_VAL, "%.1fs %.2f%%", st->mac.airtime_tx_s,
       100.0 * st->mac.tx_duty);
    kv(7, "QUEUE", C_VAL, "%lu FULL %llu CCA %llu", st->queue_len,
       st->mac.queue_full, st->mac.cca_busy);
}

static void graph(const struct fu_perf *p, int y, int h)
{
    double mx = 1;

    px_frame(0, y, FU_W, h, C_SEL);
    for (int i = 0; i < p->nhist; i++)
        if (p->hist[i] > mx)
            mx = p->hist[i];
    for (int i = 0; i < p->nhist; i++) {
        int bh = (int)lround((h - 2) * p->hist[i] / mx);
        int x = FU_W - 2 - (p->nhist - i) * 2 - (p->nhist - i - 1);
        if (x >= 1 && bh > 0)
            px_rect(x, y + h - 1 - bh, 2, bh, C_VAL);
    }
}

static void mmss(char *b, size_t n, double s)
{
    int t = s < 0 ? 0 : (int)s;
    snprintf(b, n, "%02d:%02d", t / 60, t % 60);
}

/* Line of an item of the TEST menu: the tests, then below a rule the
 * last result, which belongs to the ping or perf test shown under it. */
static int test_row(int i)
{
    return i < TI_LAST ? i : i + 1;
}

/* TEST: the menu, a rule, the last ping or perf test with its station. */
static void screen_testmenu(const struct fu_view *v)
{
    const struct fu_app *a = v->app;
    const struct fu_test *t = &a->test;
    Color c = t->state == TS_RUNNING ? C_VAL : C_TXT;
    const char *more = t->state == TS_RUNNING ? " ..." : "";
    char b[32];

    for (int i = 0; i < TI_N; i++) {
        bool on = a->test_sel == i;
        int row = test_row(i);

        fu_test_item_text(a, i, b, sizeof(b));
        if (on)
            px_rect(0, (int)ly(row) - 1, FU_W, LINE_H, C_SEL);
        text(4, ly(row), on ? C_TXT : C_DIM, b);
    }
    px_rect(4, (int)ly(test_row(TI_LAST) - 1) + 6, FU_W - 8, 1, C_DIM);
    if (t->kind == FT_PING && t->ping.recv > 0)
        textf(4, ly(test_row(TI_LAST) + 1), c, "ping %d/%d %.0f ms%s",
              t->ping.recv, t->ping.sent, t->ping.sum_ms / t->ping.recv, more);
    else if (t->kind == FT_PING)
        textf(4, ly(test_row(TI_LAST) + 1), c, "ping %d/%d%s", t->ping.recv,
              t->ping.sent, more);
    else if (t->kind == FT_PERF)
        textf(4, ly(test_row(TI_LAST) + 1), c, "perf %.1f kb/s%s",
              t->perf.avg_bps / 1e3, more);
    else
        text(4, ly(test_row(TI_LAST) + 1), C_DIM, "no test yet");
    if (t->kind != FT_NONE)
        textf(4, ly(test_row(TI_LAST) + 2), C_DIM, "to %s",
              nb_name(&t->target));
}

static void screen_test(const struct fu_view *v)
{
    const struct fu_test *t = &v->app->test;
    const char *state = t->state == TS_RUNNING ? "RUNNING" :
                        t->state == TS_DONE ? "DONE" :
                        t->state == TS_FAILED ? "FAILED" : "";
    Color sc = t->state == TS_RUNNING ? C_VAL :
               t->state == TS_DONE ? C_OK : C_BAD;
    char a[16], b[16], r1[24], r2[24];

    if (t->kind == FT_NONE) {
        text(2, ly(0), C_DIM, "no test yet");
        return;
    }
    textf(2, ly(0), C_TXT, "%s %s", t->kind == FT_PING ? "PING" : "PERF",
          nb_name(&t->target));
    rtext(FU_W - 2, ly(0), sc, state);
    if (t->kind == FT_PING) {
        const struct fu_ping *p = &t->ping;
        kv(1, "TO", C_VAL, "%s", t->target.ipv4);
        kv(2, "SENT", C_VAL, "%d/%d RX %d", p->sent, p->count, p->recv);
        text(2, ly(3), C_DIM, "RTT ms min/avg/max");
        if (p->recv)
            textf(2, ly(4), C_VAL, "%.0f/%.0f/%.0f", p->min_ms,
                  p->sum_ms / p->recv, p->max_ms);
        else
            text(2, ly(4), C_DIM, "-/-/-");
        kv(5, "LOSS", fu_ping_loss_pct(p) > 0 ? C_WARN : C_OK, "%.0f%%",
           fu_ping_loss_pct(p));
        if (p->recv)
            kv(6, "LAST", C_VAL, "%.0f ms", p->last_ms);
    } else {
        const struct fu_perf *p = &t->perf;
        double el = (t->state == TS_RUNNING ? v->now : p->last.t) -
                    t->t_start;
        mmss(a, sizeof(a), el);
        mmss(b, sizeof(b), 60.0 * p->minutes);
        kv(1, "TIME", C_VAL, "%s / %s", a, b);
        fu_fmt_rate(r1, sizeof(r1), p->rate_bps);
        fu_fmt_rate(r2, sizeof(r2), p->avg_bps);
        if (t->state == TS_RUNNING)
            kv(2, "NOW", C_VAL, "%s", r1);
        else
            kv(2, "PEAK", C_VAL, "%s", (fu_fmt_rate(r1, sizeof(r1),
                                                    p->peak_bps), r1));
        kv(3, "AVG", C_OK, "%s", r2);
        graph(p, (int)ly(4) + 1, 2 * LINE_H - 2);
        kv(6, "DLV", C_VAL, "%llu RTX %llu", d(p->last.msdu_dlv,
                                               p->base.msdu_dlv),
           d(p->last.retry, p->base.retry));
        if (!t->note[0] || t->state == TS_RUNNING)
            kv(7, "FAIL", C_VAL, "%llu DROP %llu",
               d(p->last.fail, p->base.fail), d(p->last.dropped,
                                                p->base.dropped));
    }
    if (t->note[0] && t->state != TS_RUNNING)
        text(2, ly(7), C_WARN, t->note);
}

/* ------------------------------------------------------------ PA test */

static void screen_pa_menu(const struct fu_view *v)
{
    const struct fu_app *a = v->app;
    static const char *const item[2] = { "DRY RUN (cable)", "PA TEST (air)" };

    text(2, ly(0), C_TXT, "PA TEST");
    for (int i = 0; i < 2; i++) {
        if (a->pa_mode == i)
            px_rect(0, (int)ly(2 + i), FU_W, LINE_H, C_SEL);
        text(4, ly(2 + i), i ? C_WARN : C_TXT, item[i]);
    }
    text(2, ly(5), C_DIM, "dry: PA never on");
    text(2, ly(6), C_DIM, "test: PA steps on air");
}

static void screen_pa_ask(const struct fu_view *v)
{
    const struct fu_app *a = v->app;
    const char *const *q;
    int n = fu_patest_questions(a->pa_mode, &q);
    char b[96], *save = NULL;
    int line = 1;

    textf(2, ly(0), a->pa_mode ? C_WARN : C_TXT, "%s %d/%d",
          a->pa_mode ? "PA TEST" : "DRY RUN", a->pa_ask + 1, n);
    snprintf(b, sizeof(b), "%s", a->pa_ask < n ? q[a->pa_ask] : "");
    for (char *t = strtok_r(b, "\n", &save); t && line < 5;
         t = strtok_r(NULL, "\n", &save))
        text(2, ly(line++), C_TXT, t);
    text(2, ly(6), C_OK, "ENTER yes");
    text(2, ly(7), C_DIM, "ESC no, cancel");
}

static void screen_pa_run(const struct fu_view *v)
{
    const struct fu_patest *t = &v->app->pa;
    bool fin = fu_patest_final(t);
    char a[16], b[16];

    if (!t->valid) {
        text(2, ly(0), C_TXT, "PA TEST starting");
        text(2, ly(2), C_DIM, "waiting for the");
        text(2, ly(3), C_DIM, "test status");
    } else {
        Color sc = !fin ? C_VAL : !strcmp(t->state, "done") ? C_OK : C_BAD;

        textf(2, ly(0), C_TXT, "%s %s", !strcmp(t->mode, "real") ? "PA" :
              "DRY", t->phase);
        rtext(FU_W - 2, ly(0), sc, t->state);
        if (t->has_drive)
            kv(1, "STEP", t->pa ? C_WARN : C_VAL, "%d/%d %.1fdB", t->step,
               t->steps, t->drive_db);
        else
            kv(1, "STEP", C_VAL, "%d/%d", t->step, t->steps);
        /* No output estimate: on the bench, a LinHT Rev C gave 6 to 8 dB
         * less than the table labels. The battery power is measured. */
        kv(2, "PA", t->pa ? C_WARN : C_DIM, "%s  %.1f W", t->pa ? "ON" : "off",
           t->vbat * fabs(t->ibat));
        kv(3, "BAT", C_VAL, "%.2fV %.2fA", t->vbat, t->ibat);
        kv(4, "TEMP", C_VAL, "cpu %.0f chg %.0f", t->cpu, t->tdie);
        mmss(a, sizeof(a), t->elapsed_s);
        mmss(b, sizeof(b), t->total_s);
        kv(5, "TIME", C_VAL, "%s / %s", a, b);
        if (fin && t->reason[0])
            text(2, ly(6), C_WARN, t->reason);
    }
    if (!fin) {
        /* The big stop: the lower part of the screen. */
        px_rect(0, (int)ly(6) + 2, FU_W, FOOT - (int)ly(6) - 2, C_BAD);
        big((FU_W - 8 * cw) / 2, ly(6) + 2, WHITE, "STOP");
    }
}

/* --------------------------------------------------------- field test */

static void screen_ft_menu(const struct fu_view *v)
{
    const struct fu_app *a = v->app;
    static const char *const item[FU_FT_SCHEDS] = {
        "QUICK     5 min", "FULL     15 min", "ALL    no limit" };

    text(2, ly(0), C_TXT, "FIELD TEST (2 units)");
    for (int i = 0; i < FU_FT_SCHEDS; i++) {
        if (a->ft_sched == i)
            px_rect(0, (int)ly(2 + i), FU_W, LINE_H, C_SEL);
        text(4, ly(2 + i), C_TXT, item[i]);
    }
    text(2, ly(6), C_DIM, "quick: P1 2 4 8 11");
    text(2, ly(7), C_DIM, "all: every level");
    /* the backend that the test runs on: the one of the idle fartd */
    if (v->fartd_ok)
        rtext(FU_W - 2, ly(7), C_DIM, fu_backend_short(v->st->backend));
}

static void screen_ft_role(const struct fu_view *v)
{
    const struct fu_app *a = v->app;
    static const char *const item[2] = { "LISTENER", "CALLER" };
    static const char *const sub[2] = { "stays here, silent", "taken to the site" };

    textf(2, ly(0), C_TXT, "FIELD %s: ROLE", a->ft_sched == 2 ? "ALL" :
          a->ft_sched ? "FULL" : "QUICK");
    for (int i = 0; i < 2; i++) {
        bool on = a->ft_role_sel == i;

        if (on)
            px_rect(0, (int)ly(2 + 2 * i) - 1, FU_W, LINE_H, C_SEL);
        text(4, ly(2 + 2 * i), on ? C_TXT : C_DIM, item[i]);
        text(10, ly(3 + 2 * i), C_DIM, sub[i]);
    }
    text(2, ly(7), C_DIM, "one unit of each role");
}

static void screen_ft_ask(const struct fu_view *v)
{
    const struct fu_app *a = v->app;

    textf(2, ly(0), C_TXT, "FIELD %s", a->ft_sched == 2 ? "ALL" :
          a->ft_sched ? "FULL" : "QUICK");
    if (a->ft_pa_conf == 1)
        text(2, ly(1), C_WARN, "PA allowed by config");
    else
        text(2, ly(1), C_DIM, a->ft_pa_conf == 0 ? "PA not allowed (cfg)"
                                                 : "PA config unknown");
    text(2, ly(2), C_TXT, "Antenna attached to");
    text(2, ly(3), C_TXT, "the connector?");
    if (v->fartd_ok && v->st->rf_center_hz > 0) {
        char f[24];

        fu_fmt_freq(f, sizeof(f), v->st->rf_center_hz);
        textf(2, ly(4), C_DIM, "on %s", f);
    }
    /* the answer as a choice, UP/DOWN and ENTER */
    for (int i = 0; i < 2; i++) {
        bool on = a->ft_ask_sel == i;

        if (on)
            px_rect(0, (int)ly(5 + i) - 1, FU_W, LINE_H, C_SEL);
        text(4, ly(5 + i), on ? C_TXT : C_DIM,
             i ? "No: start without PA" : "Yes: start");
    }
    /* A listener without the PA answers at most at b+9, so a caller that
     * it hears only at the PA levels never hears the answer. */
    if (a->ft_listener)
        text(2, ly(7), a->ft_pa_conf != 1 || a->ft_ask_sel == 1 ? C_WARN : C_DIM,
             "without PA: weak answer");
}

/* Small state icon: check (ok), cross (fail), dash (skipped), dot (not
 * run yet). The font has no such glyphs. */
static void ft_icon(int x, int y, const char *v)
{
    if (!strcmp(v, "ok")) {
        px_line(x, y + 4, x + 3, y + 7, C_OK);
        px_line(x + 1, y + 4, x + 3, y + 6, C_OK);
        px_line(x + 3, y + 7, x + 8, y, C_OK);
        px_line(x + 3, y + 6, x + 8, y - 1, C_OK);
    } else if (!strcmp(v, "fail")) {
        px_line(x, y, x + 7, y + 7, C_BAD);
        px_line(x + 1, y, x + 8, y + 7, C_BAD);
        px_line(x + 7, y, x, y + 7, C_BAD);
        px_line(x + 8, y, x + 1, y + 7, C_BAD);
    } else if (!strcmp(v, "skip")) {
        px_rect(x + 1, y + 3, 6, 2, C_DIM);
    } else {
        px_rect(x + 3, y + 3, 2, 2, C_DIM);
    }
}

static void ft_results(const struct fu_view *v, int first_line, int nlines)
{
    const struct fu_app *a = v->app;
    int k = a->ft_scroll;

    if (k > a->ft_nres - nlines)
        k = a->ft_nres - nlines;
    if (k < 0)
        k = 0;
    for (int i = 0; i < nlines && k + i < a->ft_nres; i++) {
        const struct fu_ftres *r = &a->ftres[k + i];
        Color c = !strcmp(r->v, "ok") ? C_TXT : !strcmp(r->v, "fail") ? C_BAD
                                                                      : C_DIM;
        float y = ly(first_line + i);
        char b[40], t[24];

        ft_icon(2, (int)y + 2, r->v);
        fu_ftres_text(r, t, sizeof(t));
        snprintf(b, sizeof(b), "%-8.8s %.15s", r->name, t);
        text(13, y, c, b);
    }
}

static void screen_ft_run(const struct fu_view *v)
{
    const struct fu_app *a = v->app;
    const struct fu_ftest *t = &a->ft;
    bool fin = fu_ftest_final(t);
    char e[16], b[48];

    if (!t->valid) {
        text(2, ly(0), C_TXT, "FIELD TEST starting");
        text(2, ly(2), C_DIM, "waiting for the");
        text(2, ly(3), C_DIM, "test status");
        return;
    }
    bool listening = !strcmp(t->state, "listening");
    bool answering = !strcmp(t->state, "answering");
    bool calling = !strcmp(t->state, "calling");
    bool searching = listening || answering || calling;
    bool listener = !strcmp(t->ft_role, "listener");
    bool waiting = !strcmp(t->state, "waiting") || !strcmp(t->state, "starting") ||
                   searching;
    bool qrm = !strcmp(t->busy, "busy") && !isnan(t->busy_pct);
    Color sc = fin ? (!strcmp(t->state, "done") ? C_OK : C_BAD)
                   : waiting ? C_WARN : C_VAL;
    /* the operator's role when the runner reports it, else A/B */
    textf(2, ly(0), C_TXT, "%s %s", !strcmp(t->sched, "full") ? "FULL" :
          !strcmp(t->sched, "all") ? "ALL" : "QUICK",
          listener ? "LISTENER" : !strcmp(t->ft_role, "caller") ? "CALLER" :
          t->role[0] ? t->role : "");
    if (!waiting && !fin)
        textf(2 + cw * (t->ft_role[0] ? 15 : 9), ly(0), C_TXT, "%d/%d", t->step,
              t->steps);
    rtext(FU_W - 2, ly(0), sc, fin ? t->state : listening ? "RX" :
          searching ? "TX" : waiting ? "WAIT" : "RUN");
    if (fin) {
        /* Summary */
        textf(2, ly(1), C_TXT, "ok %d no %d skip %d", t->n_ok, t->n_fail,
              t->n_skip);
        snprintf(b, sizeof(b), "%.22s", t->reason);
        text(2, ly(2), !strcmp(t->state, "done") ? C_OK : C_WARN, b);
        ft_results(v, 3, 5);
        return;
    }
    if (searching) {
        /* A listener without the PA answers at most at b+9, which a
         * caller heard only at its PA levels never decodes: say so, the operators cannot see it anywhere else. */
        bool no_pa = listener && !t->pa_local;

        if (listening)
            text(2, ly(1), C_WARN, no_pa ? "LISTENING, no PA" : "LISTENING (no TX)");
        else
            textf(2, ly(1), answering && no_pa ? C_WARN : C_VAL, "%s %.8s",
                  answering ? "ANSWERING" : "CALLING", t->txl[0] ? t->txl : "-");
        if (qrm) {
            /* a foreign signal holds the channel: nothing is sent */
            textf(2, ly(2), C_WARN, "QRM %.0f%%", t->busy_pct);
        } else if (listener && answering) {
            if (!isnan(t->heard_snr))
                snprintf(b, sizeof(b), "caller %.0fdB%s", t->heard_snr,
                         no_pa ? ", no PA here" : "");
            else
                snprintf(b, sizeof(b), "caller heard%s", no_pa ? ", no PA here" : "");
            text(2, ly(2), no_pa ? C_WARN : C_VAL, b);
        } else if (listener && t->heard_n > 0) {
            /* callers heard since the last run, and no run followed */
            if (!isnan(t->heard_snr))
                snprintf(b, sizeof(b), "heard %dx %.0fdB, no link", t->heard_n,
                         t->heard_snr);
            else
                snprintf(b, sizeof(b), "heard %dx, no link", t->heard_n);
            text(2, ly(2), C_WARN, b);
        } else if (listener) {
            /* for the operator who comes back: what happened meanwhile */
            int runs = t->runs_ok + t->runs_failed;

            if (runs > 0 && t->last_outcome[0])
                snprintf(b, sizeof(b), "runs %d: %.15s", runs, t->last_outcome);
            else
                snprintf(b, sizeof(b), "runs %d", runs);
            text(2, ly(2), runs > 0 ? C_TXT : C_DIM, b);
        } else if (calling && !t->call_heard && !isnan(t->call_s) &&
                   t->call_s >= FU_FT_NOREPLY_S) {
            /* nothing decoded yet: how long and over which levels */
            mmss(e, sizeof(e), t->call_s);
            snprintf(b, sizeof(b), "no reply %s %.11s", e, t->call_lv);
            text(2, ly(2), C_WARN, b);
        } else if (t->last_outcome[0]) {
            snprintf(b, sizeof(b), "last: %.16s", t->last_outcome);
            text(2, ly(2), C_DIM, b);
        } else if (!isnan(t->rx) && t->rx > 0) {
            textf(2, ly(2), C_DIM, "RX-%.0f", t->rx);
        }
    } else if (waiting) {
        mmss(e, sizeof(e), isnan(t->wait_s) ? 0 : t->wait_s);
        textf(2, ly(1), C_WARN, "wait for peer %s", e);
        if (qrm) {
            textf(2, ly(2), C_WARN, "QRM %.0f%%", t->busy_pct);
        } else if (t->last_outcome[0]) {
            snprintf(b, sizeof(b), "last: %.16s", t->last_outcome);
            text(2, ly(2), C_DIM, b);
        } else if (t->txl[0] && !isnan(t->rx)) {
            /* The search: TX level and RX gain reduction now. */
            textf(2, ly(2), C_DIM, "search TX %s RX-%.0f", t->txl, t->rx);
        } else {
            text(2, ly(2), C_DIM, "start the other unit");
        }
    } else {
        snprintf(b, sizeof(b), "%.8s %.13s", t->step_name, t->test);
        text(2, ly(1), C_VAL, b);
        if (!isnan(t->snr))
            kv(2, "LINK", !strcmp(t->link, "up") ? C_OK : C_WARN, "%.5s %.0fdB %.0f",
               t->link, t->snr, t->rssi);
        else
            kv(2, "LINK", !strcmp(t->link, "up") ? C_OK : C_WARN, "%s",
               t->link[0] ? t->link : "-");
    }
    if (!waiting && t->plan[0])
        /* levels of the plan and its expected time, "+20-PA2 4.6m" */
        textf(2, ly(3), t->pa_both ? C_WARN : C_DIM, "plan %.16s", t->plan);
    else if (t->pa_both)
        text(2, ly(3), C_WARN, "PA steps: yes");
    else if (waiting && t->pa_local)
        text(2, ly(3), C_WARN, "PA allowed here");
    else
        text(2, ly(3), C_DIM, !strncmp(t->pa_why, "config", 6) ? "no PA: config" :
                              !strncmp(t->pa_why, "antenna", 7) ? "no PA: no antenna" :
                              !strncmp(t->pa_why, "no battery", 10) ? "no PA: no battery" :
                              "no PA: other unit");
    mmss(e, sizeof(e), isnan(t->elapsed_s) ? 0 : t->elapsed_s);
    if (!isnan(t->vbat))
        kv(4, "BAT", C_VAL, "%.2fV %.1fW %s", t->vbat, isnan(t->pbat) ? 0 : fabs(t->pbat), e);
    else
        kv(4, "BAT", C_DIM, "- %s", e);
    if (t->warn[0]) {
        snprintf(b, sizeof(b), "%.22s", t->warn);
        text(2, ly(5), C_BAD, b);
        ft_results(v, 6, 2);
    } else {
        ft_results(v, 5, 3);
    }
}

static void screen_edit(const struct fu_view *v)
{
    const struct fu_app *a = v->app;
    const char *title = a->edit_for == ED_PERF_MINUTES ? "PERF MINUTES" :
                        a->edit_for == ED_FREQ_KHZ ? "FREQUENCY kHz" :
                        a->edit_for == ED_CORR_HZ ? "CORRECTION Hz" :
                        a->edit_for == ED_PROFILE ? "PROFILE 1-13" :
                        a->edit_for == ED_VOLUME ? "TONE VOLUME %" :
                        a->edit_for == ED_AIM_MS ? "AIM HELLO ms" :
                        a->edit_for == ED_ADDR ? "ADDRESS 1-65534" :
                        "MARK NUMBER";

    text(2, ly(0), C_TXT, title);
    if (a->edit_for == ED_PERF_MINUTES)
        textf(2, ly(1), C_DIM, "to %s", nb_name(&a->target));
    else if (a->edit_for == ED_FREQ_KHZ)
        textf(2, ly(1), C_DIM, "%.0f..%.0f", a->band_lo_hz / 1e3,
              a->band_hi_hz / 1e3);
    else if (a->edit_for == ED_CORR_HZ)
        text(2, ly(1), C_DIM, "# sign, UP/DN 50");
    else if (a->edit_for == ED_PROFILE)
        /* the class of the number typed: one line has no room for both */
        text(2, ly(1), C_WARN, !fu_app_profile_runs(a, v->st, 7) ?
             "1-6  25 kHz only" : a->edit_value >= 7 ?
             "7-13  110 kHz" : "1-6  25 kHz");
    else if (a->edit_for == ED_ADDR)
        textf(2, ly(1), C_DIM, "= 0x%04X, fixed", a->edit_value);
    px_rect(20, (int)ly(2) + 4, FU_W - 40, 24, C_SEL);
    big(28, ly(2) + 2, C_VAL, TextFormat("%d", a->edit_value));
    textf(2, ly(5), C_DIM, "0-9 type, UP/DN +-%d", a->edit_step);
    text(2, ly(6), C_DIM, "P1 delete");
    if (a->edit_for == ED_PROFILE || a->edit_for == ED_FREQ_KHZ)
        text(2, ly(7), C_WARN, a->edit_for == ED_PROFILE ?
             "ENTER: profile now" : "ENTER: retune now");
}

/* Text entry (the callsign): the text large, the keys of the entry. */
static void screen_text(const struct fu_view *v)
{
    const struct fu_app *a = v->app;
    bool tapping = a->text_key >= 0 && v->now - a->text_t < FU_TEXT_TAP_S;

    size_t n = strlen(a->text);
    /* the last 12 characters of a long network name */
    const char *shown = n > 12 ? a->text + n - 12 : a->text;

    text(2, ly(0), C_TXT, a->text_net ? "NETWORK NAME" : "CALLSIGN");
    if (a->text_net)
        rtext(FU_W - 2, ly(0), C_DIM, TextFormat("%zu/%d", n, FU_NAME_LEN - 1));
    px_rect(2, (int)ly(1) + 4, FU_W - 4, 24, C_SEL);
    big(6, ly(1) + 2, C_VAL, shown);
    /* the character that the next tap of the same key changes */
    if (tapping && a->text[0])
        px_rect(6 + 2 * (int)cw * ((int)strlen(shown) - 1),
                      (int)ly(3) + 2, 2 * (int)cw, 2, C_WARN);
    text(2, ly(4), C_DIM, "2-9 letters, tap again");
    text(2, ly(5), C_DIM, "UP/DN pick, 1 = 1 -");
    text(2, ly(6), C_DIM, "P1 delete, P2 next");
    if (a->text_net)
        text(2, ly(7), fu_net_name_ok(a->text) ? C_OK : C_WARN,
             fu_net_name_ok(a->text) ? "ENTER: fartd restarts" : "no name yet");
    else
        text(2, ly(7), fu_callsign_ok(a->text) ? C_OK : C_WARN,
             fu_callsign_ok(a->text) ? "ENTER: fartd restarts" :
                                       "not a callsign yet");
}

static void screen_pa_hold(const struct fu_view *v)
{
    (void)v;
    text(2, ly(0), C_WARN, "UNLOCK THE PA");
    text(2, ly(2), C_TXT, "Hold ENTER 2 s,");
    text(2, ly(3), C_TXT, "then confirm the");
    text(2, ly(4), C_TXT, "antenna.");
    text(2, ly(6), C_DIM, "field test and link:");
    text(2, ly(7), C_DIM, "pa_allow = yes");
}

static void screen_confirm(const struct fu_view *v)
{
    const struct fu_app *a = v->app;

    switch (a->confirm_for) {
    case CF_PERF_START:
        text(2, ly(0), C_WARN, "START PERF TEST?");
        textf(2, ly(1), C_TXT, "to %s", nb_name(&a->test_target));
        textf(2, ly(2), C_TXT, "%d min, full channel", a->perf_minutes);
        text(2, ly(3), C_BAD, "TRANSMITS NON-STOP");
        break;
    case CF_TEST_STOP:
        text(2, ly(0), C_WARN, "STOP THE TEST?");
        break;
    case CF_PA_LEVEL:
        text(2, ly(0), C_WARN, "PA LEVEL, UP TO 3 W");
        text(2, ly(1), C_TXT, "Antenna attached to");
        text(2, ly(2), C_TXT, "the connector?");
        text(2, ly(3), C_DIM, "asked once per UI");
        text(2, ly(4), C_DIM, "start, never stored");
        break;
    case CF_TUNE: {
        double cfo = fu_cfo_mean(&a->cfo);

        text(2, ly(0), C_WARN, "TUNE TO THIS STATION?");
        textf(2, ly(1), C_TXT, "CFO %+.0f Hz (%d)", cfo, a->cfo.n);
        textf(2, ly(2), C_TXT, "corr %+.0f>%+.0f", v->st->freq_corr_hz,
              fu_tune_corr(v->st->freq_corr_hz, cfo));
        if (fu_tune_here(v->st->addr, a->target.addr))
            text(2, ly(3), C_OK, "this unit tunes");
        else
            text(2, ly(3), C_BAD, "tune on the other unit");
        text(2, ly(4), C_DIM, "only one unit tunes");
        break;
    }
    case CF_KEY_TRUST:
        /* the operators compare the fingerprint over another channel: it
         * must be the one on the other unit (SET, Station key) */
        textf(2, ly(0), C_TXT, "%s", nb_name(&a->target));
        if (fu_nb_role(&a->target) == FU_ROLE_HOTSPOT)
            rtext(FU_W - 2, ly(0), C_DIM, "hotspot");
        big_fp(a->target.fp, 1);
        /* the key gets the hotspot mark: it may sign BEACON frames */
        if (fu_nb_role(&a->target) == FU_ROLE_HOTSPOT)
            text(2, ly(6), C_WARN, "TRUST AS HOTSPOT?");
        text(2, ly(7), C_TXT, "Same on the other unit?");
        return;
    case CF_KEY_REPLACE:
        /* A station with a new key. The same comparison, and the screen
         * says what ENTER does to the key that was verified so far. */
        textf(2, ly(0), C_TXT, "%s", nb_name(&a->target));
        if (fu_nb_role(&a->target) == FU_ROLE_HOTSPOT)
            rtext(FU_W - 2, ly(0), C_DIM, "hotspot");
        big_fp(a->target.fp, 1);
        text(2, ly(5), C_BAD, "NEW KEY, OLD ONE DENIED");
        if (fu_nb_role(&a->target) == FU_ROLE_HOTSPOT)
            text(2, ly(6), C_WARN, "TRUST AS HOTSPOT?");
        text(2, ly(7), C_TXT, "Same on the other unit?");
        return;
    case CF_NEW_KEY:
        text(2, ly(0), C_WARN, "NEW STATION KEY?");
        text(2, ly(1), C_TXT, "The old key stays as");
        text(2, ly(2), C_TXT, "station.key.old.");
        text(2, ly(3), C_TXT, "Other stations must");
        text(2, ly(4), C_TXT, "confirm the new key.");
        text(2, ly(5), C_DIM, "fartd restarts");
        break;
    case CF_EXIT:
        text(2, ly(0), C_WARN, "LEAVE FART?");
        text(2, ly(1), C_TXT, a->link.on ? "The link goes off and" : "Back to the menu,");
        text(2, ly(2), C_TXT, "fartd stops.");
        break;
    case CF_PA_UNLOCK:
        text(2, ly(0), C_WARN, "UNLOCK PA, UP TO 3 W");
        text(2, ly(1), C_TXT, "Antenna attached to");
        text(2, ly(2), C_TXT, "the connector?");
        text(2, ly(3), C_DIM, "field test and link");
        text(2, ly(4), C_DIM, "may use the PA levels");
        break;
    }
    text(2, ly(6), C_OK, "ENTER yes");
    text(2, ly(7), C_DIM, "ESC no");
}

/*
 * The side menu over the screen while the side button is held, like the
 * macro menu of OpenRTX: a title, then three rows laid out like the keys
 * 1 to 9, each cell the digit in C_WARN and its label, and below it the
 * state now, both in C_VAL. Thin grey lines separate the rows. It ends
 * above the toast, which stays readable.
 */
#define MENU_COL 53

static void side_menu(const struct fu_view *v)
{
    const struct fu_app *a = v->app;

    px_rect(0, (int)ly(0) - 1, FU_W, FOOT - (int)ly(0) + 1, C_BG);
    text(2, ly(0), C_TXT, "SIDE MENU");
    if (a->keylock)
        rtext(FU_W - 2, ly(0), C_WARN, "keys locked");
    for (int r = 0; r < 3; r++)
        px_rect(0, (int)ly(1 + 2 * r) - 1, FU_W, 1, C_DIM);
    for (int d = 1; d <= FU_HOT_KEYS; d++) {
        int line = 1 + 2 * ((d - 1) / 3);
        float x0 = (float)(2 + ((d - 1) % 3) * MENU_COL);
        bool on = fu_hot_enabled(a, d);
        char lab[12], val[12];

        if (fu_hot_at(a, d) == HK_N)
            continue;              /* an empty cell of this screen */
        fu_hot_text(a, v->st, d, lab, sizeof(lab), val, sizeof(val));
        textf(x0, ly(line), on ? C_WARN : C_DIM, "%d", d);
        textf(x0 + 2 * cw, ly(line), on ? C_VAL : C_DIM, "%.6s", lab);
        textf(x0, ly(line + 1), on ? C_VAL : C_DIM, "%.8s", val);
    }
}

static void layout(const struct fu_view *v)
{
    const struct fu_app *a = v->app;
    const char *hint = NULL;

    px_clear(C_BG);
    header(v);
    switch (a->screen) {
    case FS_STATUS: screen_status(v); break;
    case FS_HEAR: screen_hear(v); break;
    case FS_SET: screen_set(v); break;
    case FS_TEST: screen_testmenu(v); break;
    case FS_RUN:
        screen_test(v);
        hint = v->app->test.state == TS_RUNNING ? "ESC back  ENT stop"
                                                : "ESC back";
        break;
    case FS_PEER: screen_peer(v); break;
    case FS_CHOOSE:
        screen_choose(v);
        hint = a->choose_for == CH_BUSY ? "ENT select  ESC cancel" :
               "ENT save  ESC cancel";
        break;
    case FS_EDIT: screen_edit(v); hint = "ENT save  ESC cancel"; break;
    case FS_CONFIRM:
        screen_confirm(v);
        hint = a->confirm_for == CF_KEY_TRUST ? "ENT confirm  ESC cancel" :
               a->confirm_for == CF_KEY_REPLACE ? "ENT replace  ESC cancel" :
               "";
        break;
    case FS_KEY: screen_key(v); hint = "ENT new key  ESC back"; break;
    case FS_WATERFALL:
        fu_wfa_draw(&a->wf, v->st->occupied_bw_hz > 0
                                ? v->st->occupied_bw_hz
                                : fu_app_bw(a, v->st->profile));
        hint = fu_wfa_hint(&a->wf, !a->link.on);
        break;
    case FS_PA_HOLD: screen_pa_hold(v); hint = "ESC cancel"; break;
    case FS_TEXT: screen_text(v); hint = "ENT save  ESC cancel"; break;
    case FS_PA_MENU: screen_pa_menu(v); hint = "ENT select ESC back"; break;
    case FS_PA_ASK: screen_pa_ask(v); hint = ""; break;
    case FS_FT_MENU: screen_ft_menu(v); hint = "ENT select ESC back"; break;
    case FS_FT_ROLE: screen_ft_role(v); hint = "ENT select ESC back"; break;
    case FS_FT_ASK: screen_ft_ask(v); hint = "ENT select ESC back"; break;
    case FS_FT_RUN:
        screen_ft_run(v);
        hint = fu_ft_running(v->app) ? "HOLD SIDE 1.5s=STOP" : "ENT/ESC back";
        break;
    case FS_PA_RUN:
        screen_pa_run(v);
        hint = !v->app->pa_active || fu_patest_final(&v->app->pa)
               ? "ENT/ESC back" : fu_pa_real_running(v->app)
               ? "HOLD SIDE 1.5s=STOP" : "ANY KEY = STOP";
        break;
    default:
        break;
    }
    footer(v, a->menu ? "1-9 act   release closes" : hint);
    if (a->overlay[0] && v->now < a->overlay_until) {
        /* Large box over the screen: TX power level or ping result after
         * the side button, link on or off. */
        Color fg = a->overlay_bad ? C_BAD : C_VAL;
        char t[11], sub[22];
        snprintf(t, sizeof(t), "%.10s", a->overlay);
        snprintf(sub, sizeof(sub), "%.21s", a->overlay_sub);
        float wb = 2 * cw * (float)strlen(t);
        px_rect(0, 24, FU_W, 74, C_BG);
        px_frame(4, 26, FU_W - 8, 70, fg);
        px_frame(5, 27, FU_W - 10, 68, fg);
        text(14, 30, C_DIM, a->overlay_title);
        big((FU_W - wb) / 2, 40, fg, t);
        text((FU_W - cw * (float)strlen(sub)) / 2, 78,
             a->overlay_bad ? C_BAD : C_TXT, sub);
    }
    if (a->menu)
        side_menu(v);
    if (a->toast[0] && v->now < a->toast_until) {
        float w = cw * (float)strlen(a->toast) + 6;
        px_rect((int)((FU_W - w) / 2), FOOT - 14, (int)w, 13, C_WARN);
        text((FU_W - w) / 2 + 3, FOOT - 13, BLACK, a->toast);
    }
}

bool fu_ui_draw(const struct fu_view *v, const char *shot_path)
{
    static bool shown;
    static uint64_t shown_hash;

    hashing = true;
    frame_hash = 1469598103934665603ULL;
    layout(v);
    hashing = false;
    if (shown && frame_hash == shown_hash && !shot_path)
        return false;
    BeginDrawing();
    layout(v);
    if (shot_path) {
        /* Read the frame back before the buffer swap. */
        rlDrawRenderBatchActive();
        Image img = LoadImageFromScreen();
        if (img.data) {
            ExportImage(img, shot_path);
            UnloadImage(img);
        }
    }
    EndDrawing();
    shown = true;
    shown_hash = frame_hash;
    return true;
}
