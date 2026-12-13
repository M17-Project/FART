/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The screen recorder: raylib.h of this folder, implemented without a
 * display. A frame is the list of what ui.c drew between BeginDrawing()
 * and EndDrawing(), in order, in pixels of the 160 x 128 screen.
 * ExportImage() writes the frame as JSON:
 *
 *   {"width": 160, "height": 128, "ops": [
 *     {"op": "clear", "color": "000000"},
 *     {"op": "rect", "x": 0, "y": 0, "w": 160, "h": 12, "color": "001e5a"},
 *     {"op": "frame", "x": 4, "y": 26, "w": 152, "h": 70, "color": "50e6ff"},
 *     {"op": "line", "x1": 0, "y1": 4, "x2": 3, "y2": 7, "color": "3cff3c"},
 *     {"op": "text", "x": 2, "y": 0, "scale": 1, "color": "ffffff",
 *      "text": "N5CALL-C"},
 *     {"op": "image", "x": 0, "y": 29, "w": 160, "h": 81,
 *      "palette": ["000000", "001e5a"], "rows": ["0011...", ...]}]}
 *
 * A text starts at the top left corner of its first character cell, one
 * cell is 6 x 12 pixels (12 x 24 at scale 2). "frame" is the outline of
 * DrawRectangleLines(). "image" is a texture of DrawTexture() (the
 * waterfall): each row a string of one hex digit per pixel, the index of
 * its colour in "palette" (at most 16 colours). The keyboard of the PC is never pressed, the
 * scripted keys (--keys) drive the UI.
 */
#include "raylib.h"
#include "rlgl.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum op_kind { OP_CLEAR, OP_RECT, OP_FRAME, OP_LINE, OP_TEXT, OP_IMAGE };

struct op {
    enum op_kind kind;
    int a, b, c, d;            /* x y w h, or x1 y1 x2 y2 */
    int scale;
    Color color;
    char *text;
    Color *pixels;             /* OP_IMAGE: c x d pixels */
};

/* The pixels of the textures that UpdateTexture() filled (the font has
 * none), by texture id. */
#define TEX_MAX 8
static struct {
    unsigned id;
    int w, h;
    Color *px;
} tex[TEX_MAX];
static unsigned tex_next = 1;

static struct op *ops;
static size_t n_ops, cap_ops;

static void clear_ops(void)
{
    for (size_t i = 0; i < n_ops; i++) {
        free(ops[i].text);
        free(ops[i].pixels);
    }
    n_ops = 0;
}

static struct op *add(enum op_kind kind, Color c)
{
    if (n_ops == cap_ops) {
        size_t cap = cap_ops ? 2 * cap_ops : 256;
        struct op *p = realloc(ops, cap * sizeof(*p));
        if (!p) {
            fprintf(stderr, "fart-field-ui-rec: out of memory\n");
            exit(1);
        }
        ops = p;
        cap_ops = cap;
    }
    struct op *o = &ops[n_ops++];
    memset(o, 0, sizeof(*o));
    o->kind = kind;
    o->color = c;
    return o;
}

void SetTraceLogLevel(int level) { (void)level; }
void InitWindow(int width, int height, const char *title)
{
    (void)width; (void)height; (void)title;
}
void CloseWindow(void)
{
    clear_ops();
    free(ops);
    ops = NULL;
    cap_ops = 0;
    for (int i = 0; i < TEX_MAX; i++) {
        free(tex[i].px);
        tex[i].px = NULL;
        tex[i].id = 0;
    }
}
bool WindowShouldClose(void) { return false; }
void PollInputEvents(void) {}
int GetKeyPressed(void) { return 0; }
bool IsKeyPressed(int key) { (void)key; return false; }
bool IsKeyReleased(int key) { (void)key; return false; }

void *MemAlloc(unsigned int size) { return calloc(1, size); }

const char *TextFormat(const char *fmt, ...)
{
    static char b[256];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    return b;
}

Image GenImageColor(int width, int height, Color c)
{
    (void)c;
    return (Image){ .width = width, .height = height };
}
void ImageDrawPixel(Image *img, int x, int y, Color c)
{
    (void)img; (void)x; (void)y; (void)c;
}
Image ImageFromImage(Image img, Rectangle r)
{
    (void)img;
    return (Image){ .width = (int)r.width, .height = (int)r.height };
}
/* an id above 0: ui.c takes its bitmap font as loaded */
Texture2D LoadTextureFromImage(Image img)
{
    return (Texture2D){ .id = tex_next++, .width = img.width,
                        .height = img.height };
}

void UpdateTexture(Texture2D t, const void *pixels)
{
    int slot = -1;
    size_t n = (size_t)t.width * (size_t)t.height;

    for (int i = 0; i < TEX_MAX; i++)
        if (tex[i].id == t.id || (slot < 0 && !tex[i].id))
            slot = i;
    for (int i = 0; i < TEX_MAX; i++)
        if (tex[i].id == t.id)
            slot = i;
    if (slot < 0 || !n)
        return;
    if (tex[slot].id != t.id || tex[slot].w != t.width ||
        tex[slot].h != t.height) {
        free(tex[slot].px);
        tex[slot].px = malloc(n * sizeof(Color));
        tex[slot].id = t.id;
        tex[slot].w = t.width;
        tex[slot].h = t.height;
    }
    if (tex[slot].px)
        memcpy(tex[slot].px, pixels, n * sizeof(Color));
}

void DrawTexture(Texture2D t, int x, int y, Color tint)
{
    for (int i = 0; i < TEX_MAX; i++) {
        if (tex[i].id != t.id || !tex[i].px)
            continue;
        size_t n = (size_t)tex[i].w * (size_t)tex[i].h;
        struct op *o = add(OP_IMAGE, tint);

        o->a = x; o->b = y; o->c = tex[i].w; o->d = tex[i].h;
        o->pixels = malloc(n * sizeof(Color));
        if (!o->pixels) {
            fprintf(stderr, "fart-field-ui-rec: out of memory\n");
            exit(1);
        }
        memcpy(o->pixels, tex[i].px, n * sizeof(Color));
        return;
    }
}
void SetTextureFilter(Texture2D t, int filter) { (void)t; (void)filter; }
void UnloadImage(Image img) { (void)img; }
Font GetFontDefault(void) { return (Font){ .baseSize = 12 }; }
void UnloadFont(Font f)
{
    free(f.recs);
    free(f.glyphs);
}

void BeginDrawing(void) { clear_ops(); }
void EndDrawing(void) {}
void rlDrawRenderBatchActive(void) {}

void ClearBackground(Color c)
{
    clear_ops();
    add(OP_CLEAR, c);
}

void DrawRectangle(int x, int y, int w, int h, Color c)
{
    struct op *o = add(OP_RECT, c);
    o->a = x; o->b = y; o->c = w; o->d = h;
}

void DrawRectangleLines(int x, int y, int w, int h, Color c)
{
    struct op *o = add(OP_FRAME, c);
    o->a = x; o->b = y; o->c = w; o->d = h;
}

void DrawLine(int x1, int y1, int x2, int y2, Color c)
{
    struct op *o = add(OP_LINE, c);
    o->a = x1; o->b = y1; o->c = x2; o->d = y2;
}

void DrawTextEx(Font f, const char *s, Vector2 pos, float size,
                float spacing, Color c)
{
    (void)spacing;
    if (!s || !*s)
        return;
    struct op *o = add(OP_TEXT, c);
    o->a = (int)pos.x;
    o->b = (int)pos.y;
    o->scale = f.baseSize > 0 ? (int)(size / (float)f.baseSize + 0.5f) : 1;
    o->text = strdup(s);
}

Image LoadImageFromScreen(void)
{
    static char frame;
    return (Image){ .data = &frame, .width = 160, .height = 128 };
}

static bool same(Color a, Color b)
{
    return a.r == b.r && a.g == b.g && a.b == b.b;
}

/* "palette" and "rows" of an image; false with more than 16 colours. */
static bool put_image(FILE *f, const struct op *o)
{
    Color pal[16];
    int npal = 0;
    size_t n = (size_t)o->c * (size_t)o->d;

    for (size_t i = 0; i < n; i++) {
        int k = 0;

        while (k < npal && !same(pal[k], o->pixels[i]))
            k++;
        if (k == npal) {
            if (npal == 16)
                return false;
            pal[npal++] = o->pixels[i];
        }
    }
    fputs(", \"palette\": [", f);
    for (int k = 0; k < npal; k++)
        fprintf(f, "%s\"%02x%02x%02x\"", k ? ", " : "", pal[k].r, pal[k].g,
                pal[k].b);
    fputs("], \"rows\": [", f);
    for (int y = 0; y < o->d; y++) {
        fputs(y ? ",\n    \"" : "\n    \"", f);
        for (int x = 0; x < o->c; x++) {
            Color c = o->pixels[(size_t)y * (size_t)o->c + (size_t)x];
            int k = 0;

            while (!same(pal[k], c))
                k++;
            fputc("0123456789abcdef"[k], f);
        }
        fputc('"', f);
    }
    fputc(']', f);
    return true;
}

static void put_string(FILE *f, const char *s)
{
    fputc('"', f);
    for (; *s; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\')
            fprintf(f, "\\%c", ch);
        else if (ch < 0x20)
            fprintf(f, "\\u%04x", ch);
        else
            fputc(ch, f);
    }
    fputc('"', f);
}

bool ExportImage(Image img, const char *path)
{
    static const char *const kind[] = { "clear", "rect", "frame", "line",
                                        "text", "image" };
    bool ok = true;
    char tmp[4096];
    FILE *f;

    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (!(f = fopen(tmp, "w")))
        return false;
    fprintf(f, "{\"width\": %d, \"height\": %d, \"ops\": [", img.width,
            img.height);
    for (size_t i = 0; i < n_ops; i++) {
        const struct op *o = &ops[i];
        fprintf(f, "%s\n  {\"op\": \"%s\"", i ? "," : "", kind[o->kind]);
        if (o->kind == OP_RECT || o->kind == OP_FRAME)
            fprintf(f, ", \"x\": %d, \"y\": %d, \"w\": %d, \"h\": %d",
                    o->a, o->b, o->c, o->d);
        else if (o->kind == OP_LINE)
            fprintf(f, ", \"x1\": %d, \"y1\": %d, \"x2\": %d, \"y2\": %d",
                    o->a, o->b, o->c, o->d);
        else if (o->kind == OP_TEXT)
            fprintf(f, ", \"x\": %d, \"y\": %d, \"scale\": %d", o->a, o->b,
                    o->scale);
        if (o->kind == OP_IMAGE) {
            fprintf(f, ", \"x\": %d, \"y\": %d, \"w\": %d, \"h\": %d",
                    o->a, o->b, o->c, o->d);
            ok = put_image(f, o) && ok;
            fputc('}', f);
            continue;
        }
        fprintf(f, ", \"color\": \"%02x%02x%02x\"", o->color.r, o->color.g,
                o->color.b);
        if (o->kind == OP_TEXT) {
            fputs(", \"text\": ", f);
            put_string(f, o->text);
        }
        fputc('}', f);
    }
    fputs("]}\n", f);
    if (fclose(f) != 0 || !ok || rename(tmp, path) != 0) {
        remove(tmp);
        return false;
    }
    return true;
}
