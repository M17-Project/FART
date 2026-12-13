/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Hardware stand-in for the host test of fart-linht-ctl: registers of the
 * SX1255 in memory, GPIO lines as variables. Each change of the PA enable
 * line, the T/R switch, the frequency, the mode, the loop-back bit, the
 * RX gains and the attenuators goes to stderr as one line "hw: ...", so
 * the test sees what the helper did to the hardware.
 * The registers: 0x00 mode, 0x08 TX DAC (bits 6:4) and mixer (3:0) gain,
 * 0x0C LNA (bits 7:5) and PGA (4:1) gain, 0x10 bit 2 rf_loopback_en,
 * 0x11 PLL lock (both locked).
 */
#include <stdio.h>

#include "liblinht-ctrl.h"
#include "sx1255.h"

static uint8_t reg[128];
static int pa_line, tr_line;

int sx1255_init(const char *spi, const char *chip, int line)
{
    (void)spi; (void)chip; (void)line;
    reg[0x11] = 3;
    return 0;
}
void sx1255_cleanup(void) {}
int sx1255_reset(void) { return 0; }
int sx1255_write_reg(uint8_t a, uint8_t v)
{
    if (a == 0x0C && reg[a] != v)
        fprintf(stderr, "hw: rxfe1 0x%02x\n", v);
    if (a == 0x0E && reg[a] != v)
        fprintf(stderr, "hw: rxfe3 0x%02x\n", v);
    reg[a & 127] = v;
    return 0;
}
int sx1255_read_reg_checked(uint8_t a, uint8_t *v) { *v = reg[a & 127]; return 0; }
uint8_t sx1255_read_reg(uint8_t a) { return reg[a & 127]; }

int sx1255_set_rx_freq(uint32_t f)
{
    fprintf(stderr, "hw: rx_freq %u\n", f);
    return 0;
}

int sx1255_set_tx_freq(uint32_t f)
{
    fprintf(stderr, "hw: tx_freq %u\n", f);
    return 0;
}

int8_t sx1255_set_rate(sx1255_rate_t r) { (void)r; return 0; }
/* LNA code 1 (48 dB) .. 6 (0 dB), as libsx1255 */
int sx1255_set_lna_gain(uint8_t g)
{
    int c = g > 45 ? 1 : g > 39 ? 2 : g > 30 ? 3 : g > 18 ? 4 : g > 6 ? 5 : 6;

    return sx1255_write_reg(0x0C, (uint8_t)((reg[0x0C] & 0x1f) | (c << 5)));
}

int sx1255_set_pga_gain(uint8_t g)
{
    int c = g > 30 ? 15 : g / 2;

    return sx1255_write_reg(0x0C, (uint8_t)((reg[0x0C] & 0xe1) | (c << 1)));
}

int sx1255_set_dac_gain(int8_t g)
{
    reg[8] = (uint8_t)((reg[8] & 0x0f) | (((g + 9) / 3) << 4));
    return 0;
}

int sx1255_set_mixer_gain(float g)
{
    reg[8] = (uint8_t)((reg[8] & 0x70) | ((int)((g + 37.5f) / 2.0f + 0.5f) & 15));
    return 0;
}

int sx1255_enable_tx(bool e) { (void)e; return 0; }
int sx1255_enable_tx_pa(bool e) { (void)e; return 0; }
int sx1255_enable_tx_frontend(bool e) { (void)e; return 0; }
int sx1255_enable_rx(bool e) { (void)e; return 0; }
int sx1255_enable_rf_loopback(bool e)
{
    if (e != ((reg[0x10] >> 2) & 1))
        fprintf(stderr, "hw: loopback %s\n", e ? "on" : "off");
    reg[0x10] = (uint8_t)((reg[0x10] & ~4) | (e ? 4 : 0));
    return 0;
}

int sx1255_set_mode(uint8_t m)
{
    if (m != reg[0])
        fprintf(stderr, "hw: mode 0x%02x\n", m);
    reg[0] = m;
    return 0;
}
int sx1255_set_spi_speed(uint32_t hz) { (void)hz; return 0; }

int sx1255_get_pll_status(bool *tx, bool *rx)
{
    if (tx)
        *tx = true;
    if (rx)
        *rx = true;
    return 0;
}

int sx1255_wait_pll_lock(bool tx, bool rx, uint32_t t)
{
    (void)tx; (void)rx; (void)t;
    return 0;
}

uint8_t sx1255_get_chip_version(void) { return 0x11; }

int linht_ctrl_red_led_set(bool s) { (void)s; return 0; }

int linht_ctrl_tx_rx_switch_set(bool tx)
{
    if (tx != tr_line)
        fprintf(stderr, "hw: tr %s\n", tx ? "tx" : "rx");
    tr_line = tx;
    return 0;
}

int linht_ctrl_pa_enable_set(bool s)
{
    if (s != pa_line)
        fprintf(stderr, "hw: pa %s\n", s ? "on" : "off");
    pa_line = s;
    return 0;
}

int linht_ctrl_atten_init(void) { return 0; }
void linht_ctrl_atten_cleanup(void) {}
int linht_ctrl_atten_set(uint8_t chip, double db)
{
    fprintf(stderr, "hw: att%u %.1f\n", chip, db);
    return 0;
}
