/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Stand-in for libsx1255 (branch fast-turnaround) in the host test of
 * fart-linht-ctl: the same declarations, no hardware. hwstub.c keeps the
 * state of the chip and prints each change of the RF path to stderr.
 */
#ifndef SX1255_H
#define SX1255_H

#include <stdbool.h>
#include <stdint.h>

#define SX1255_CLK_FREQ 32000000ULL
#define SX1255_PLL_LOCK_TIMEOUT_US 5000U

typedef enum {
    SX1255_RATE_125K,
    SX1255_RATE_250K,
    SX1255_RATE_500K
} sx1255_rate_t;

#define SX1255_MODE_REF    (1 << 0)
#define SX1255_MODE_RX     (1 << 1)
#define SX1255_MODE_TX     (1 << 2)
#define SX1255_MODE_DRIVER (1 << 3)

int sx1255_init(const char *spi_device, const char *gpio_chip_path,
                int reset_pin_offset);
void sx1255_cleanup(void);
int sx1255_reset(void);
int sx1255_write_reg(uint8_t addr, uint8_t val);
int sx1255_read_reg_checked(uint8_t addr, uint8_t *val);
uint8_t sx1255_read_reg(uint8_t addr);
int sx1255_set_rx_freq(uint32_t freq);
int sx1255_set_tx_freq(uint32_t freq);
int8_t sx1255_set_rate(sx1255_rate_t rate);
int sx1255_set_lna_gain(uint8_t gain_db);
int sx1255_set_pga_gain(uint8_t gain_db);
int sx1255_set_dac_gain(int8_t gain_db);
int sx1255_set_mixer_gain(float gain_db);
int sx1255_enable_tx(bool enable);
int sx1255_enable_tx_pa(bool enable);
int sx1255_enable_tx_frontend(bool enable);
int sx1255_enable_rx(bool enable);
int sx1255_enable_rf_loopback(bool enable);
int sx1255_set_mode(uint8_t mode);
int sx1255_set_spi_speed(uint32_t hz);
int sx1255_get_pll_status(bool *tx_locked, bool *rx_locked);
int sx1255_wait_pll_lock(bool tx, bool rx, uint32_t timeout_us);
uint8_t sx1255_get_chip_version(void);

#endif
