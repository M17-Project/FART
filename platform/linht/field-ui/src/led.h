/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Green LED of the LinHT (GPIO2_IO04, active low, liblinht-ctrl): the
 * link state of the field UI. The red LED is the transmitter; the RF path
 * helper drives it, the UI never touches it. Without liblinht-ctrl (a PC)
 * the functions do nothing.
 */
#ifndef FU_LED_H
#define FU_LED_H

#include <stdbool.h>

/* Set the LED; only a change goes to the GPIO line. */
void fu_led_set(bool on);
/* LED off and the line given back (program end). */
void fu_led_close(void);
/* The UI was built with the LED driver. */
bool fu_led_available(void);

#endif
