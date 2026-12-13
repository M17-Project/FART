/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "input.h"

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/input.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

enum fu_key fu_key_from_evdev(unsigned code, int value)
{
    /* 1 = press, 2 = autorepeat (only for UP/DOWN). The side button
     * (KEY_O) and the PTT (KEY_P) go their own way, see fu_input_read():
     * they are not keys of the screens. */
    if (value == 2 && code != KEY_UP && code != KEY_DOWN)
        return FK_NONE;
    if (value != 1 && value != 2)
        return FK_NONE;
    switch (code) {
    case KEY_ENTER: return FK_ENTER;
    case KEY_ESC: return FK_ESC;
    case KEY_UP: return FK_UP;
    case KEY_DOWN: return FK_DOWN;
    case KEY_LEFT: return FK_LEFT;      /* labelled P1 */
    case KEY_RIGHT: return FK_RIGHT;    /* labelled P2 */
    case KEY_KPASTERISK: return FK_STAR;
    case KEY_BACKSLASH: return FK_HASH; /* '#' key of the keypad */
    case KEY_0: return FK_0;
    case KEY_1: case KEY_2: case KEY_3: case KEY_4: case KEY_5:
    case KEY_6: case KEY_7: case KEY_8: case KEY_9:
        return (enum fu_key)(FK_1 + (code - KEY_1));
    default:
        return FK_NONE;
    }
}

enum fu_key fu_key_from_name(const char *n)
{
    static const struct { const char *name; enum fu_key k; } t[] = {
        { "enter", FK_ENTER }, { "esc", FK_ESC }, { "up", FK_UP },
        { "down", FK_DOWN }, { "left", FK_LEFT }, { "right", FK_RIGHT },
        { "p1", FK_LEFT }, { "p2", FK_RIGHT },
        { "star", FK_STAR }, { "*", FK_STAR }, { "hash", FK_HASH },
        { "#", FK_HASH },
    };

    if (n[0] >= '0' && n[0] <= '9' && n[1] == '\0')
        return (enum fu_key)(FK_0 + (n[0] - '0'));
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++)
        if (!strcmp(n, t[i].name))
            return t[i].k;
    return FK_NONE;
}

/*
 * Polarity of the side button and the PTT. The keypad driver of the
 * images before 2026-11-15 (meta-linht-hardware before f5a29d5) reports
 * both inverted (0 = pressed) and holds both as pressed while they are
 * released; the later driver reports them as evdev expects (1 =
 * pressed). The UI works with 1 = pressed.
 */
static bool btn_inverted;

bool fu_input_btn_guess_inverted(bool side_down, bool ptt_down)
{
    /* the old driver: both "pressed" at rest. Nobody holds both buttons
     * while the UI starts; one of them held is the new driver. */
    return side_down && ptt_down;
}

void fu_input_set_btn_inverted(bool inverted)
{
    btn_inverted = inverted;
}

bool fu_input_btn_inverted(void)
{
    return btn_inverted;
}

int fu_input_btn_value(int code, int value)
{
    if (btn_inverted && (code == KEY_O || code == KEY_P) &&
        (value == 0 || value == 1))
        return !value;
    return value;
}

static void opened(int fd)
{
    unsigned char bits[KEY_MAX / 8 + 1];
    int clk = CLOCK_MONOTONIC;

    /* event times on the clock of the UI (key guard) */
    ioctl(fd, EVIOCSCLOCKID, &clk);
    memset(bits, 0, sizeof(bits));
    if (ioctl(fd, EVIOCGKEY(sizeof(bits)), bits) < 0)
        return;
    btn_inverted = fu_input_btn_guess_inverted(
        bits[KEY_O / 8] & (1 << (KEY_O % 8)),
        bits[KEY_P / 8] & (1 << (KEY_P % 8)));
    fprintf(stderr, "fart-field-ui: side button and PTT: %s\n",
            btn_inverted ? "inverted (old keypad driver)" : "1 = pressed");
}

int fu_input_open(const char *dev, const char *name)
{
    glob_t g;
    int fd = -1;

    if (dev) {
        fd = open(dev, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0)
            opened(fd);
        return fd;
    }
    if (glob("/dev/input/event*", 0, NULL, &g) != 0)
        return -1;
    for (size_t i = 0; i < g.gl_pathc && fd < 0; i++) {
        char n[64] = "";
        int f = open(g.gl_pathv[i], O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (f < 0)
            continue;
        if (ioctl(f, EVIOCGNAME(sizeof(n) - 1), n) >= 0 && !strcmp(n, name))
            fd = f;
        else
            close(f);
    }
    globfree(&g);
    if (fd >= 0)
        opened(fd);
    return fd;
}

static void (*raw_cb)(int type, int code, int value, void *ctx);
static bool (*guard_cb)(double t, int code, int value, void *ctx);

void fu_input_set_guard(bool (*guard)(double t, int code, int value,
                                      void *ctx))
{
    guard_cb = guard;
}

bool fu_input_is_press(int code, int value)
{
    return fu_input_btn_value(code, value) != 0;
}

void fu_input_set_raw(void (*raw)(int type, int code, int value, void *ctx))
{
    raw_cb = raw;
}

int fu_input_read(int fd, void (*fn)(enum fu_key k, void *ctx),
                  void (*btn)(int code, int value, void *ctx), void *ctx)
{
    struct input_event ev[16];

    for (;;) {
        ssize_t n = read(fd, ev, sizeof(ev));
        if (n < 0)
            return errno == EAGAIN || errno == EINTR ? 0 : -1;
        if (n == 0)
            return -1;
        for (size_t i = 0; i < (size_t)n / sizeof(ev[0]); i++) {
            enum fu_key k;
            int v;
            if (ev[i].type != EV_KEY && ev[i].type != EV_SW)
                continue;
            if (raw_cb)
                raw_cb(ev[i].type, ev[i].code, ev[i].value, ctx);
            if (ev[i].type != EV_KEY)
                continue;
            v = fu_input_btn_value(ev[i].code, ev[i].value);
            /* A press that came with a burst may be made by its RF: the
             * guard drops it. A release always passes. */
            if (guard_cb && v != 0 &&
                guard_cb((double)ev[i].input_event_sec +
                         1e-6 * (double)ev[i].input_event_usec, ev[i].code,
                         v, ctx))
                continue;
            if (ev[i].code == KEY_O || ev[i].code == KEY_P) {
                if (btn)
                    btn(ev[i].code, v, ctx);
                continue;
            }
            k = fu_key_from_evdev(ev[i].code, ev[i].value);
            if (k != FK_NONE)
                fn(k, ctx);
        }
    }
}
