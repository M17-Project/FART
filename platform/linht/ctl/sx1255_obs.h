/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The observation of an own burst in the RF path helpers of the SX1255,
 * fart-linht-ctl and fart-rpi-ctl of the SX1255 HAT, which share it so
 * that both take the same request and set the receiver up in the same
 * way: the request "tx observe", the RX LO of the observation and its RX
 * gains. What a helper does around it (the PA, the attenuators, the
 * restore after the burst) stays in the helper. Included after
 * <sx1255.h>.
 */
#ifndef FART_SX1255_OBS_H
#define FART_SX1255_OBS_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REG_RXFE3    0x0E   /* bit 0 rx_adc_temp                       */

/* The RX gains of an observed burst: LNA 0 dB, and the PGA lower by the
 * dB that the drive of the level is above the 50 mW level of a LinHT
 * (mixer -27.5 dB, DAC -9 dB), where PGA 30 dB gave a loop gain of -40.8
 * and -41.3 dB through the loop-back of two Rev C, in 2 dB steps and 0
 * dB at least. */
#define OBS_LNA_DB       0
#define OBS_PGA_REF_DB   30
#define OBS_DRIVE_REF_DB (-36.5)

/* The kind of an observation, where OBS_NONE is a plain "tx". */
enum { OBS_NONE, OBS_TXDC, OBS_TEMP };

/* The frequency in Hz that libsx1255 rounds to the synthesizer register
 * of freq_hz plus `steps` steps (reference / 2^20, 30.5 Hz at 32 MHz), so
 * that the RX synthesizer stands exactly that many steps away. */
static inline uint32_t obs_step_freq(uint32_t freq_hz, long steps)
{
    const double step = (double)SX1255_CLK_FREQ / 1048576.0;
    /* the frequency register of the carrier, as libsx1255 rounds it */
    uint64_t reg = ((uint64_t)freq_hz * 1048576ULL + SX1255_CLK_FREQ / 2) /
                   SX1255_CLK_FREQ;

    return (uint32_t)llround((double)((int64_t)reg + steps) * step);
}

/* The PGA gain of an observation at the drive (mixer + DAC gain) of the
 * level now. */
static inline int obs_pga(double drive_db)
{
    double g = OBS_PGA_REF_DB - (drive_db - OBS_DRIVE_REF_DB);
    int even = 2 * (int)floor(g / 2.0 + 1e-6);

    return even < 0 ? 0 : even > 30 ? 30 : even;
}

/* The request req, "tx" or "tx observe ...": OBS_NONE for "tx", OBS_TXDC
 * with *steps and *boot for "tx observe [boot ]STEPS", OBS_TEMP for "tx
 * observe temp", or -1 for a bad observe request. */
static inline int obs_parse(const char *req, long *steps, bool *boot)
{
    const char *a = req + 11;
    char *end;

    *steps = 0;
    *boot = false;
    if (!strcmp(req, "tx"))
        return OBS_NONE;
    if (strncmp(req, "tx observe ", 11) != 0)
        return -1;
    if (!strcmp(a, "temp"))
        return OBS_TEMP;
    if (!strncmp(a, "boot ", 5)) {
        *boot = true;
        a += 5;
    }
    *steps = strtol(a, &end, 10);
    return end == a || *end || labs(*steps) > 8192 ? -1 : OBS_TXDC;
}

/* The receiver of an observation of kind `kind`, after the answer to the
 * "tx": the sensor for OBS_TEMP, else the RX gains for the drive of the
 * level and the RX LO `steps` steps above f_tuned. 0, or -1 with the step
 * that failed in err ("sensor", "rxgain", "rxlo"). */
static inline int obs_rx_setup_sx1255(int kind, long steps, uint32_t f_tuned,
                                      double drive_db, char *err, size_t len)
{
    uint8_t v;

    if (kind == OBS_TEMP) {
        if (sx1255_set_lna_gain(0) != 0 ||
            sx1255_read_reg_checked(REG_RXFE3, &v) != 0 ||
            sx1255_write_reg(REG_RXFE3, (uint8_t)(v | 1u)) != 0) {
            snprintf(err, len, "sensor");
            return -1;
        }
        return 0;
    }
    if (sx1255_set_lna_gain(OBS_LNA_DB) != 0 ||
        sx1255_set_pga_gain((uint8_t)obs_pga(drive_db)) != 0) {
        snprintf(err, len, "rxgain");
        return -1;
    }
    if (steps && sx1255_set_rx_freq(obs_step_freq(f_tuned, steps)) != 0) {
        snprintf(err, len, "rxlo");
        return -1;
    }
    return 0;
}

#endif /* FART_SX1255_OBS_H */
