/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The backlight of the display and of the keypad, on or off together.
 *
 * Display: on the LinHT (Rev B and Rev C alike) the SoM pin 99,
 * GPIO2_IO24, drives the gate of the BSS138 Q3 that switches the LED
 * cathode of the LCD (J5 pin 20, R37 10 ohm), with R35 47 kOhm pulling
 * the gate down. The device tree of the LinHT image muxes the pad as
 * TPM3_CH3, so the line is not a GPIO but channel 3 of the PWM chip of
 * TPM3 (424e0000.pwm).
 *
 * Keypad: the SoM pin 95, GPIO2_IO25, drives the net KBD_PWM through
 * R45 100 ohm to the gate of the N-MOSFET Q5, the low-side switch of the
 * keypad LEDs, with R44 pulling the gate down: high is lit. The device
 * tree muxes the pad as TPM4_CH3, so it is channel 3 of the PWM chip of
 * TPM4 (424f0000.pwm). Until the UI writes the channel, the keypad stays
 * lit as the image leaves it.
 *
 * For both, duty 0 is off and duty = period is full brightness. The
 * writes are those of liblinht-ctrl (linht_ctrl_lcd_backlight_on/off:
 * period 50 us, sysfs), but each chip is found by its device instead of a
 * fixed pwmchipN, because the number depends on the kernel.
 *
 * The functions take the sysfs directories as arguments, so the tests
 * and the screen recorder run against a directory of plain files.
 */
#ifndef FU_BACKLIGHT_H
#define FU_BACKLIGHT_H

#include <stdbool.h>
#include <stddef.h>

#define FU_BL_PWM_CLASS "/sys/class/pwm"
#define FU_BL_PWM_DEV "424e0000.pwm"   /* TPM3 of the i.MX93: the LCD   */
#define FU_BL_KBD_DEV "424f0000.pwm"   /* TPM4: the keypad              */
#define FU_BL_PWM_CHANNEL 3            /* TPM3_CH3 LCD_PWM, TPM4_CH3
                                          KBD_PWM                       */
#define FU_BL_PERIOD_NS 50000          /* 20 kHz, as liblinht-ctrl */

/* The outputs, in this order. */
enum { FU_BL_LCD, FU_BL_KBD, FU_BL_OUTS };

struct fu_pwm_out {
    char chip[200];            /* the pwmchip directory, "" = none */
    int channel;
};

struct fu_backlight {
    struct fu_pwm_out out[FU_BL_OUTS];
    int state;                 /* 1 on, 0 off, -1 not set by the UI */
};

/*
 * The pwmchip directory under class_dir whose device is dev (its link
 * goes through ".../dev/pwm/pwmchipN"). Returns 0, or -1 when there is
 * none.
 */
int fu_backlight_find(char *out, size_t len, const char *class_dir,
                      const char *dev);
/*
 * spec "auto": the PWM chips of TPM3 (display) and TPM4 (keypad) in
 * /sys/class/pwm; "": no backlight control; anything else: a directory
 * like /sys/class/pwm in which both are found. Nothing is written yet.
 * Returns 0 when the display chip was found (the keypad chip may be
 * missing), or -1 (fu_backlight_set() then does nothing).
 */
int fu_backlight_open(struct fu_backlight *b, const char *spec);
/* The display is dark: the program before this one switched it off. A
 * channel that nobody exported is lit. */
bool fu_backlight_dark(const struct fu_backlight *b);
/* Both on (full) or both off: export each channel when needed, period,
 * duty, enable. Returns 0 when every output that was found took it, or
 * -1. */
int fu_backlight_set(struct fu_backlight *b, bool on);

#endif
