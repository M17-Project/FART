/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The part of the raylib API that fart-field-ui uses, for the screen
 * recorder (rec.c). fart-field-ui-rec is built from the same main.c and
 * ui.c as the UI, with this header in place of raylib's: it draws nothing
 * and keeps every rectangle, line, text and bitmap of a frame, and ExportImage()
 * writes them as JSON. The operator's manual draws its screens from these
 * files (docs/manual-operator/gen-screens.py), so it shows what the code
 * draws, and the recorder needs no raylib, no display and no GPU.
 */
#ifndef FU_REC_RAYLIB_H
#define FU_REC_RAYLIB_H

#include <stdbool.h>

typedef struct Color { unsigned char r, g, b, a; } Color;
typedef struct Vector2 { float x, y; } Vector2;
typedef struct Rectangle { float x, y, width, height; } Rectangle;
typedef struct Image {
    void *data;
    int width, height, mipmaps, format;
} Image;
typedef struct Texture2D {
    unsigned int id;
    int width, height, mipmaps, format;
} Texture2D;
typedef struct GlyphInfo {
    int value, offsetX, offsetY, advanceX;
    Image image;
} GlyphInfo;
typedef struct Font {
    int baseSize, glyphCount, glyphPadding;
    Texture2D texture;
    Rectangle *recs;
    GlyphInfo *glyphs;
} Font;

#define BLANK (Color){ 0, 0, 0, 0 }
#define WHITE (Color){ 255, 255, 255, 255 }
#define BLACK (Color){ 0, 0, 0, 255 }

enum { LOG_WARNING = 4 };
enum { TEXTURE_FILTER_POINT = 0 };
/* the keys of the PC keyboard that main.c reads (raylib's numbers) */
enum {
    KEY_ZERO = 48, KEY_NINE = 57, KEY_P = 80, KEY_S = 83,
    KEY_ESCAPE = 256, KEY_ENTER = 257, KEY_BACKSPACE = 259,
    KEY_RIGHT = 262, KEY_LEFT = 263, KEY_DOWN = 264, KEY_UP = 265,
    KEY_KP_0 = 320, KEY_KP_9 = 329, KEY_KP_ENTER = 335,
};

void SetTraceLogLevel(int level);
void InitWindow(int width, int height, const char *title);
void CloseWindow(void);
bool WindowShouldClose(void);
void PollInputEvents(void);
int GetKeyPressed(void);
bool IsKeyPressed(int key);
bool IsKeyReleased(int key);

void *MemAlloc(unsigned int size);
const char *TextFormat(const char *fmt, ...)
    __attribute__((format(printf, 1, 2)));

Image GenImageColor(int width, int height, Color c);
void ImageDrawPixel(Image *img, int x, int y, Color c);
Image ImageFromImage(Image img, Rectangle r);
Texture2D LoadTextureFromImage(Image img);
void SetTextureFilter(Texture2D t, int filter);
void UnloadImage(Image img);
Font GetFontDefault(void);
void UnloadFont(Font f);

void BeginDrawing(void);
void EndDrawing(void);
void ClearBackground(Color c);
void DrawRectangle(int x, int y, int w, int h, Color c);
void DrawRectangleLines(int x, int y, int w, int h, Color c);
void DrawLine(int x1, int y1, int x2, int y2, Color c);
void DrawTextEx(Font f, const char *s, Vector2 pos, float size,
                float spacing, Color c);
void UpdateTexture(Texture2D t, const void *pixels);
void DrawTexture(Texture2D t, int x, int y, Color tint);
Image LoadImageFromScreen(void);
bool ExportImage(Image img, const char *path);

#endif
