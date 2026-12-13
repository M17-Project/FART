/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Keypad input: evdev on the device, raylib keys on the host.
 * The keys that send KEY_LEFT and KEY_RIGHT are labelled P1 and P2 on the
 * C62 keypad.
 */
#ifndef FU_INPUT_H
#define FU_INPUT_H

#include "app.h"

/* Map a Linux input key code (linux/input.h) to a UI key. */
enum fu_key fu_key_from_evdev(unsigned code, int value);

/* Map a key name ("enter", "star", "7", ...) to a UI key. */
enum fu_key fu_key_from_name(const char *name);

/*
 * Open the evdev device. dev may be a path, or NULL to search
 * /dev/input/event* for the device named name ("matrix-keypad").
 * Returns a non-blocking fd or -1.
 */
int fu_input_open(const char *dev, const char *name);
/* Optional: every EV_KEY event as read (type, code, value), before the
 * mapping; for the log of the PA test. */
void fu_input_set_raw(void (*raw)(int type, int code, int value, void *ctx));

/* Optional: called for each key press (not for releases) with its time
 * (CLOCK_MONOTONIC, seconds); true drops the event. The UI drops presses
 * that came with a burst of the transmitter (false presses by its RF). */
void fu_input_set_guard(bool (*guard)(double t, int code, int value,
                                      void *ctx));
/*
 * The side button (KEY_O) and the PTT (KEY_P). The keypad driver of the
 * images before 2026-11-15 reports both inverted (0 = pressed) and holds
 * both as pressed at rest; the later one reports 1 = pressed like every
 * other key. fu_input_open() tells them apart by the key state of the
 * device at rest (both pressed: inverted). The UI gets 1 = pressed from
 * fu_input_read() for both drivers.
 */
bool fu_input_btn_guess_inverted(bool side_down, bool ptt_down);
void fu_input_set_btn_inverted(bool inverted);
bool fu_input_btn_inverted(void);
/* The value of an event as the UI uses it (1 = pressed, 0 = released). */
int fu_input_btn_value(int code, int value);
/* The event is a press (for the side button and the PTT with the
 * polarity of the driver). */
bool fu_input_is_press(int code, int value);

/*
 * Read all pending events; call fn for each key and btn for each value
 * of the side button (KEY_O) and the PTT (KEY_P): 1 = pressed, 0 =
 * released, whatever the driver. The guard gets the same value. Returns
 * -1 on error.
 */
int fu_input_read(int fd, void (*fn)(enum fu_key k, void *ctx),
                  void (*btn)(int code, int value, void *ctx), void *ctx);

#endif
