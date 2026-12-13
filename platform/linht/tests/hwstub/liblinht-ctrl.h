/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Stand-in for liblinht-ctrl in the host test of fart-linht-ctl. */
#ifndef LIBLINHT_CTRL_H
#define LIBLINHT_CTRL_H

#include <stdbool.h>
#include <stdint.h>

int linht_ctrl_red_led_set(bool state);
int linht_ctrl_tx_rx_switch_set(bool tx_mode);
int linht_ctrl_pa_enable_set(bool state);
int linht_ctrl_atten_init(void);
void linht_ctrl_atten_cleanup(void);
int linht_ctrl_atten_set(uint8_t chip, double db);

#endif
