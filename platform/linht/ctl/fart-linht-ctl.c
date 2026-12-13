/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fart-linht-ctl: RF path helper of fartd on the LinHT.
 *
 * On LinHT one process must own the SX1255, the RF switch, the PA enable
 * line and the RX attenuators. That owner is linht-hwd. Until linht-hwd
 * is on the image, this helper takes its place for FART: it sets up the
 * SX1255 with libsx1255 and switches the RF path with liblinht-ctrl, with
 * the same calls as the stock GUI. It is the only FART program that
 * touches SPI or GPIO. Stop the stock GUI before you start it.
 *
 * Build it against libsx1255 and liblinht-ctrl with their
 * fast-turnaround patches (package/patches/; see the operator's manual, chapter "The LinHT hardware",
 * section "SX1255 and the I/Q interface"): one SPI transfer switches
 * the SX1255 mode, and the GPIO lines stay requested.
 *
 * Protocol on standard input and output (fart/radio.h):
 *   "ready"            printed after the setup
 *   tx | rx            switch the RF path        -> ok | err TEXT
 *   level PA MIX DAC   TX level: external PA 0|1, SX1255 mixer gain and
 *                      DAC gain in dB            -> ok | err TEXT
 *   atten DB1 DB2      RX attenuators, 0..31.5   -> ok | err TEXT
 *   rxgain LNA PGA     RX LNA 0..48 dB (steps 48, 42, 36, 24, 12, 0) and
 *                      PGA 0..30 dB              -> ok lna=N pga=N | err
 *   mute | unmute      SX1255 RX path off / on   -> ok | err TEXT
 *   status             -> ok mode=0xNN pll_tx=N pll_rx=N tx=N tx_us=N
 *                         tx_max_us=N rx_us=N rx_max_us=N (duration of the
 *                         last and the slowest "tx" and "rx") link=N
 *   freq HZ            new carrier (RX and TX), in receive state only;
 *                      with --tx-allow it must be in the transmit range
 *                                                -> ok hz=F | err TEXT
 *   rate HZ            SX1255 sample rate 125000, 250000 or 500000 (the
 *                      I2S stream of the backend; fartd stops its stream
 *                      for it), in receive state only. The helper resets
 *                      the SX1255 and sets it up as at the start: rate,
 *                      carrier, RX and TX gains, TX synthesizer, then it
 *                      waits for both PLLs. fartd sends it again when
 *                      the new stream is broken
 *                                                -> ok rate=HZ | err TEXT
 *   span HZ            the occupied bandwidth of the signal of the new
 *                      PHY profile (as --tx-bw-hz); with --tx-allow the
 *                      signal must stay in the transmit range
 *                                                -> ok bw=HZ | err TEXT
 *   charger            quiet lease of the charger daemon
 *                      -> ok charger=quiet|noisy|none|off soc=F mode=M
 *                         active=0|1
 *                      (quiet: lease held, noisy: no lease, none: no
 *                      daemon, off: --charger-quiet off)
 *   active 0|1 [tx|always]
 *                      the radio is idle (0) or in use (1), and why
 *                      ([radio] active of fartd): tx = the transmitter
 *                      switch (the link), always = a test session.
 *                      fartd sends it after the start and at each
 *                      change; any state, also transmit state
 *                                                -> ok charger=... (as
 *                                                   "charger") | err TEXT
 *   tx observe STEPS   "tx" with the observation of the burst (see
 *                      "Observe state" below): the receiver hears the
 *                      burst, its LO STEPS synthesizer steps of the
 *                      SX1255 (32 MHz / 2^20, 30.5 Hz) above the TX LO
 *                                                -> ok | err TEXT
 *   tx observe boot STEPS
 *                      the same with the PA held off (a bootstrap burst
 *                      of the online TX DC calibration)
 *   tx observe temp    "tx" with the die temperature sensor of the SX1255
 *                      (datasheet 3.7.3) on the RX ADC during the burst
 *   rx                 after an observed "tx": -> ok pa=0|1 err=-|STEP
 *                      (the PA was on; the step of the observation that
 *                      failed, then the samples are spoiled)
 *   observe            the helper takes "tx observe" -> ok
 *   link 0|1           a partner is associated (1) or not (0), so an
 *                      answer must come within the turnaround of the MAC.
 *                      The helper only keeps it for now (status link=N);
 *                      the idle modes of the i.MX93 that a linked station
 *                      may use come later      -> ok link=N | err TEXT
 *
 * Charger (linht_charger.h): with --charger-quiet on or auto (default
 * auto) the helper holds a quiet lease of linht-chargerd while the radio
 * is in use ("active 1"), so the BQ25792 charger is in HIZ and adds no
 * noise to the receiver. An idle radio ("active 0", also the state at
 * the start until fartd says otherwise) has no lease: the charger
 * charges. With --link-conf FILE and charge = yes in it (Charger:
 * charge in SET of the field UI) there is no lease for the transmitter
 * switch either; a test session ("active 1 always") stays quiet. auto
 * holds the lease only while the state of charge is at
 * least --charger-quiet-soc (default 50 %) and takes it again at
 * --charger-resume-soc (default 20 points more). The lease ends with
 * "active 0" and with the helper, also after a crash (the daemon sees
 * the bus name go). All D-Bus calls are asynchronous and wait while the
 * helper is in transmit state. Without the daemon the helper logs it
 * once and runs as before.
 *
 * Observe state (only for a "tx observe"): the receiver stays on in the
 * transmit state, so that fartd sees the burst as it left the transmitter
 * (the online TX DC calibration). The "tx" does what it always does (T/R
 * switch to the transmitter, TX PLL locked, driver on, the PA as the level
 * asks, or off with "boot"), and the same SPI write keeps the receiver on.
 * The receiver hears the burst on one of two paths. With the PA off it
 * takes the RF loop-back of the SX1255 (rf_loopback_en, set before the
 * write), which enters the receiver at its mixer. With the PA on the
 * loop-back stays off, and the receiver hears the output of the PA: the
 * loop-back of the SX1255 does not see what the PA adds to the carrier,
 * so a pair found there is off for the PA. The output reaches the
 * receiver on the board behind the attenuators (at 50 mW a gain of -42 dB
 * with them at 10, 20 or 31.5 dB); both stay at 31.5 dB so that the path
 * through the T/R switch adds nothing. After the answer, so
 * that the key comes no later, the RX gains, the RX LO and the
 * attenuators are set: LNA 0 dB and the PGA from the drive, 30 dB at the
 * 50 mW drive and lower by the dB the drive is higher (OBS_PGA_REF_DB).
 * "rx" goes to receive state as always and then puts back the loop-back
 * bit, the RX gains, the RX LO and the attenuators. "tx observe temp"
 * sets rx_adc_temp and the lowest LNA gain instead; the station is deaf
 * during its own burst anyway, so the reading costs no reception. Every
 * limit of a plain "tx" holds: --tx-allow, the range, --max-tx-ms (its
 * forced receive state restores the observe state too).
 *
 * "tx" and "rx" are short, because they run inside each turnaround of the
 * MAC: the GPIO lines stay requested (liblinht-ctrl), the TX synthesizer
 * of the SX1255 runs all the time, and one write of the mode register
 * switches the chip. "tx" is one GPIO write, one SPI read (TX PLL lock)
 * and one SPI write; "rx" is one SPI write, one GPIO write and the wait
 * for the RX PLL. This needs libsx1255 with sx1255_set_mode() and
 * liblinht-ctrl with held lines (the fast-turnaround patches of both).
 *
 * Safety:
 *   - The external PA enable line is driven low at start, on each return
 *     to receive and at exit. It goes high only in transmit state, only
 *     with --pa-allow, and only when the current level asks for the PA.
 *     Without --pa-allow a level with the PA is refused.
 *   - "tx" is refused unless --tx-allow is given. With --tx-allow the
 *     carrier must be inside --tx-min-hz ... --tx-max-hz, with half of
 *     --tx-bw-hz (the occupied bandwidth of the signal) on both sides,
 *     at the start and for each "freq".
 *   - A level with the PA whose drive (mixer + DAC gain) is above
 *     --pa-max-drive (default -20.5 dB, never above -18.5 dB) is refused:
 *     above -20.5 dB, RF from the bursts can cause ghost key presses on Rev C.
 *   - Receive state is restored when the input closes (the client is
 *     gone), on SIGINT/SIGTERM/SIGHUP, and when "tx" lasts longer than
 *     --max-tx-ms.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <getopt.h>
#include <math.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <liblinht-ctrl.h>
#include <sx1255.h>

#include "linht_charger.h"
#include "sx1255_obs.h"

#define REG_MODE     0x00
#define REG_TXFE1    0x08   /* bits 6:4 TX DAC gain, bits 3:0 TX mixer gain */
#define REG_RXFE1    0x0C   /* bits 7:5 LNA gain, 4:1 PGA gain, 0 input Z */
#define MODE_RX      (1u << 1)
#define MODE_TX_FE   (1u << 2)
#define MODE_TX_DRV  (1u << 3)

/* Mode register in receive and in transmit state. The TX front end and
 * its PLL are on in both, so keying needs no PLL settling. */
#define MODE_STATE_RX (SX1255_MODE_REF | SX1255_MODE_RX | SX1255_MODE_TX)
#define MODE_STATE_TX (SX1255_MODE_REF | SX1255_MODE_TX | SX1255_MODE_DRIVER)

/* The attenuators of the T/R switch path during an observed burst, which
 * keep the antenna out (the RX gains are in sx1255_obs.h). */
#define OBS_ATT_DB           31.5
/* Drive (TX mixer + DAC gain) of the PA levels: the default limit and the
 * highest value that --pa-max-drive takes (the top of the measured transfer
 * curve of a LinHT Rev C, 34.7 dBm or 3 W). */
#define PA_DRIVE_DEFAULT_DB (-20.5)
#define PA_DRIVE_HARD_DB    (-18.5)

static volatile sig_atomic_t stop;

static double att_cur[2] = { -1, -1 };   /* RX attenuators, < 0 = not known */
static uint32_t f_tuned;                 /* carrier in the SX1255, Hz */
static bool in_tx;
static bool linked; /* "link 1": a partner is associated */
static bool pa_allow;   /* --pa-allow                          */
static double pa_max_drive = PA_DRIVE_DEFAULT_DB;   /* --pa-max-drive */
static bool level_pa;   /* the current TX level uses the PA    */
static bool rx_on_in_tx; /* --rx-on-in-tx                      */
static bool pa_is_on;   /* this helper drove the PA enable high */
static uint32_t tx_us, tx_max_us, rx_us, rx_max_us;
static double drive_db;  /* mixer + DAC gain of the level now           */

/* Observe state ("tx observe", see the file header). */
static struct {
    int kind;            /* of the transmit state now, OBS_NONE = plain  */
    long steps;          /* RX LO above the TX LO, synthesizer steps     */
    bool pa_off;         /* "boot": the PA held off                      */
    bool pa;             /* the PA is on                                 */
    bool done;           /* go_rx() ended it: the answer to "rx" has it  */
    uint8_t rxfe1;       /* RX gain register before the observation      */
    bool att_set;        /* the attenuators were changed                 */
    char err[16];        /* "-", or the step that failed                 */
} obs;

/* --tx-min-hz, --tx-max-hz, --tx-bw-hz */
static double tx_range[3];
/* RX gains now (--lna, --pga, "rxgain") and the SPI clock, for "rate" */
static int rx_lna, rx_pga, spi_clock_hz;

/* The signal at carrier f stays inside the transmit range. */
static bool in_tx_range(double f)
{
    return f - tx_range[2] / 2 >= tx_range[0] &&
           f + tx_range[2] / 2 <= tx_range[1];
}

static void on_signal(int sig)
{
    (void)sig;
    stop = 1;
}

static int64_t now_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int64_t now_us(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

static void took(int64_t t0, uint32_t *last, uint32_t *max)
{
    int64_t d = now_us() - t0;

    *last = d < 0 ? 0 : (uint32_t)d;
    if (*last > *max)
        *max = *last;
}

static void reply(const char *s)
{
    size_t l = strlen(s);

    if (write(STDOUT_FILENO, s, l) != (ssize_t)l) {
        /* The client is gone; the main loop sees it on the input. */
    }
}

/* The TX gains that the SX1255 has now, read from its register: DAC
 * gain -9 + 3 n dB (n = 0..3), mixer gain -37.5 + 2 n dB (n = 0..15). */
static int tx_gain_readback(double *mix_db, int *dac_db)
{
    uint8_t v;

    if (sx1255_read_reg_checked(REG_TXFE1, &v) != 0)
        return -1;
    *dac_db = -9 + 3 * (int)((v >> 4) & 0x07u);
    *mix_db = -37.5 + 2.0 * (double)(v & 0x0fu);
    return 0;
}

static int atten_apply(double a1, double a2);

/* The sensor off, part of go_rx() before the mode register turns the
 * driver off, so that no sensor value reaches the receive state. */
static int obs_sensor_off(void)
{
    uint8_t v = 0;
    int rc = 0;

    rc |= sx1255_read_reg_checked(REG_RXFE3, &v);
    rc |= sx1255_write_reg(REG_RXFE3, (uint8_t)(v & ~1u));
    return rc;
}

/* The receiver as before the observation: loop-back bit, RX gains, RX LO
 * and attenuators. Part of go_rx(), after the PA, the driver and the
 * switch. */
static int obs_leave(void)
{
    int rc = 0;

    rc |= sx1255_enable_rf_loopback(false);
    rc |= sx1255_write_reg(REG_RXFE1, obs.rxfe1);
    if (obs.steps)
        rc |= sx1255_set_rx_freq(f_tuned);
    if (obs.att_set)
        rc |= atten_apply(att_cur[0], att_cur[1]);
    if (rc && !strcmp(obs.err, "-"))
        snprintf(obs.err, sizeof(obs.err), "restore");
    return rc == 0 ? 0 : -1;
}

/* Receive state. Order: external PA off, driver off (the same SPI write
 * turns the receiver on), antenna to the receiver, the receiver of an
 * observation as before, wait for the RX PLL. */
static int go_rx(void)
{
    int64_t t0 = now_us();
    int rc = 0;

    /* Every step runs, also after an error: the aim is receive state. */
    rc |= linht_ctrl_pa_enable_set(false);
    pa_is_on = false;
    if (obs.kind == OBS_TEMP)
        rc |= obs_sensor_off();
    rc |= sx1255_set_mode(MODE_STATE_RX);
    rc |= linht_ctrl_tx_rx_switch_set(false);
    linht_ctrl_red_led_set(false);
    if (obs.kind != OBS_NONE) {
        rc |= obs_leave();
        obs.kind = OBS_NONE;
        obs.done = true;
    }
    rc |= sx1255_wait_pll_lock(false, true, SX1255_PLL_LOCK_TIMEOUT_US);
    in_tx = false;
    took(t0, &rx_us, &rx_max_us);
    return rc == 0 ? 0 : -1;
}

/* Transmit state. Order: antenna to the transmitter, then one SPI write
 * turns the receiver off and the driver on, then the external PA. */
static int go_tx(void)
{
    int64_t t0 = now_us();
    bool tx_locked = false;

    in_tx = true;
    if (pa_is_on && linht_ctrl_pa_enable_set(false) != 0)
        return -1;
    pa_is_on = false;
    if (linht_ctrl_tx_rx_switch_set(true) != 0)
        return -1;
    /* No carrier from an unlocked synthesizer. */
    if (sx1255_get_pll_status(&tx_locked, NULL) != 0 || !tx_locked)
        return -1;
    if (sx1255_set_mode(MODE_STATE_TX |
                        (rx_on_in_tx ? SX1255_MODE_RX : 0)) != 0)
        return -1;
    /* External PA last, when the path and the driver stand. */
    if (pa_allow && level_pa) {
        if (linht_ctrl_pa_enable_set(true) != 0)
            return -1;
        pa_is_on = true;
    }
    linht_ctrl_red_led_set(true);
    took(t0, &tx_us, &tx_max_us);
    return 0;
}

/* Transmit state with an observation of kind OBS_TXDC or OBS_TEMP: as
 * go_tx(), and the same SPI write that turns the driver on keeps the
 * receiver on, with the loop-back bit set before when the PA stays off.
 * 0, or -1 (the caller goes to receive state, which restores what was
 * changed). */
static int obs_go_tx(int kind, long steps, bool pa_off)
{
    int64_t t0 = now_us();
    bool tx_locked = false, pa;

    in_tx = true;
    if (pa_is_on && linht_ctrl_pa_enable_set(false) != 0)
        return -1;
    pa_is_on = false;
    pa = pa_allow && level_pa && !pa_off;
    obs.steps = kind == OBS_TXDC ? steps : 0;
    obs.pa_off = pa_off;
    obs.att_set = false;
    obs.done = false;
    snprintf(obs.err, sizeof(obs.err), "-");
    if (sx1255_read_reg_checked(REG_RXFE1, &obs.rxfe1) != 0)
        return -1;
    obs.kind = kind;  /* from here go_rx() puts the receiver back */
    if (linht_ctrl_tx_rx_switch_set(true) != 0)
        return -1;
    if (sx1255_get_pll_status(&tx_locked, NULL) != 0 || !tx_locked)
        return -1;
    if (sx1255_enable_rf_loopback(kind == OBS_TXDC && !pa) != 0 ||
        sx1255_set_mode(MODE_STATE_TX | SX1255_MODE_RX) != 0)
        return -1;
    if (pa) {
        if (linht_ctrl_pa_enable_set(true) != 0)
            return -1;
        pa_is_on = true;
    }
    obs.pa = pa_is_on;
    linht_ctrl_red_led_set(true);
    took(t0, &tx_us, &tx_max_us);
    return 0;
}

/* The receiver part of the observation, after the answer to "tx": RX
 * gains, RX LO and attenuators, or the sensor. A failure spoils only the
 * observation (err= in the answer to "rx"); the burst goes on, and "rx"
 * restores the receiver. */
static void obs_rx_setup(void)
{
    if (obs_rx_setup_sx1255(obs.kind, obs.steps, f_tuned, drive_db, obs.err,
                            sizeof(obs.err)) != 0 || obs.kind == OBS_TEMP)
        return;
    if (att_cur[0] >= 0 && att_cur[1] >= 0) {
        obs.att_set = true;
        if (atten_apply(OBS_ATT_DB, OBS_ATT_DB) != 0)
            snprintf(obs.err, sizeof(obs.err), "atten");
    }
}

/* A new sample rate of the SX1255, in receive state: the rate registers,
 * then the carrier, the RX and TX gains again (the same values) and the
 * TX front end, then receive state with both PLLs locked. 0, or -1 (the
 * old rate is set again, as far as it goes). */
static int rate_apply(sx1255_rate_t r, sx1255_rate_t old)
{
    double mix;
    int dac;

    if (tx_gain_readback(&mix, &dac) != 0)
        return -1;
    /* The whole set-up of the start, from a reset: with only the rate
     * registers changed, the I2S frame of the SX1255 did not always line
     * up with the PCM device again (Q stuck at full scale on the LinHT).
     * The PA and the RF switch stay in receive state meanwhile. */
    linht_ctrl_pa_enable_set(false);
    pa_is_on = false;
    linht_ctrl_tx_rx_switch_set(false);
    sx1255_reset();
    sx1255_set_spi_speed((uint32_t)spi_clock_hz);
    if (sx1255_set_rate(r) != 0) {
        sx1255_set_rate(old);
        go_rx();
        return -1;
    }
    if (sx1255_set_rx_freq(f_tuned) != 0 || sx1255_set_tx_freq(f_tuned) != 0 ||
        sx1255_set_lna_gain((uint8_t)rx_lna) != 0 ||
        sx1255_set_pga_gain((uint8_t)rx_pga) != 0 ||
        sx1255_set_dac_gain((int8_t)dac) != 0 ||
        sx1255_set_mixer_gain((float)mix) != 0 ||
        sx1255_enable_tx_frontend(true) != 0 ||
        sx1255_enable_tx_pa(false) != 0)
        return -1;
    return go_rx();
}

/* Set both RX attenuators. 0, or -1. */
/* The lines of the attenuators stay requested from the first use to the
 * exit: requesting them took most of the 754 us of a change on a LinHT
 * Rev C, and the return from an observed burst sets them back inside
 * the turnaround. */
static int atten_apply(double a1, double a2)
{
    int rc;

    if (linht_ctrl_atten_init() != 0)
        return -1;
    rc = linht_ctrl_atten_set(1, a1);
    rc |= linht_ctrl_atten_set(2, a2);
    return rc == 0 ? 0 : -1;
}

/* Timing of the parts of a T/R change, without a transmission: the
 * driver stays off and the antenna stays on the receiver. */
static void bench(void)
{
    enum { N = 200 };
    int64_t t0, worst = 0, sum = 0;
    uint8_t v;

    t0 = now_us();
    for (int i = 0; i < N; i++)
        sx1255_read_reg_checked(0x11, &v);
    fprintf(stderr, "bench: SPI read            %6.1f us\n",
            (double)(now_us() - t0) / N);
    t0 = now_us();
    for (int i = 0; i < N; i++)
        sx1255_set_mode(MODE_STATE_RX);
    fprintf(stderr, "bench: SPI write           %6.1f us\n",
            (double)(now_us() - t0) / N);
    t0 = now_us();
    for (int i = 0; i < N; i++)
        linht_ctrl_tx_rx_switch_set(false);
    fprintf(stderr, "bench: GPIO write          %6.1f us\n",
            (double)(now_us() - t0) / N);
    /* RX part off for 2 ms, then on: time to the RX PLL lock. */
    for (int i = 0; i < 50; i++) {
        int64_t d;

        sx1255_set_mode(SX1255_MODE_REF | SX1255_MODE_TX);
        usleep(2000);
        t0 = now_us();
        sx1255_set_mode(MODE_STATE_RX);
        if (sx1255_wait_pll_lock(false, true, 100000) != 0)
            fprintf(stderr, "bench: RX PLL does not lock\n");
        d = now_us() - t0;
        sum += d;
        if (d > worst)
            worst = d;
    }
    fprintf(stderr, "bench: RX on to PLL lock   %6.1f us, worst %lld us\n",
            (double)sum / 50, (long long)worst);
    /* TX front end off for 2 ms, then on: time to the TX PLL lock. */
    sum = worst = 0;
    for (int i = 0; i < 50; i++) {
        int64_t d;

        sx1255_set_mode(SX1255_MODE_REF | SX1255_MODE_RX);
        usleep(2000);
        t0 = now_us();
        sx1255_set_mode(MODE_STATE_RX);
        if (sx1255_wait_pll_lock(true, false, 100000) != 0)
            fprintf(stderr, "bench: TX PLL does not lock\n");
        d = now_us() - t0;
        sum += d;
        if (d > worst)
            worst = d;
    }
    fprintf(stderr, "bench: TX FE on to PLL lock %5.1f us, worst %lld us\n",
            (double)sum / 50, (long long)worst);
}

static void usage(void)
{
    fprintf(stderr,
"Usage: fart-linht-ctl --freq HZ [OPTIONS]\n"
"RF path helper of fartd on the LinHT (see the file header).\n\n"
"  --freq HZ          carrier, RX and TX (zero IF)\n"
"  --ppm PPM          reference correction, default 0\n"
"  --rate KHZ         SX1255 sample rate 125, 250 or 500, default 500\n"
"  --lna DB           RX LNA gain 0..48, default 24\n"
"  --pga DB           RX PGA gain 0..30, default 24\n"
"  --dac DB           TX DAC gain -9, -6, -3 or 0, default -9\n"
"  --mix DB           TX mixer gain -37.5..-7.5, default -37.5\n"
"  --att1 DB, --att2 DB   RX attenuators 0..31.5; not set when absent\n"
"  --tx-allow         accept \"tx\" (default: receive only)\n"
"  --pa-allow         accept TX levels with the external PA (default: the\n"
"                     PA stays off)\n"
"  --tx-min-hz HZ, --tx-max-hz HZ   allowed range of the signal for \"tx\"\n"
"  --tx-bw-hz HZ      occupied bandwidth of the signal around the carrier\n"
"                     (fartd: \"%%b\"); the carrier keeps half of it from\n"
"                     both ends of the range, default 0\n"
"  --pa-max-drive DB  highest drive (mixer + DAC gain) of a level with the\n"
"                     PA, default -20.5, at most -18.5\n"
"  --max-tx-ms MS     longest transmit state, default 1500\n"
"  --rx-on-in-tx      keep the SX1255 receiver on in transmit state (the\n"
"                     station hears its own burst; not with the PA)\n"
"  --spi-hz HZ        SPI clock, default 4000000\n"
"  --rt-prio N        run with SCHED_FIFO priority N (1..99), default off\n"
"  --bench            measure the parts of a T/R change at start (no\n"
"                     transmission)\n"
"  --spi DEV          default /dev/spidev0.0\n"
"  --gpiochip DEV     chip of the SX1255 reset line, default /dev/gpiochip0\n"
"  --reset-line N     default 22\n"
"  --charger-quiet off|on|auto\n"
"                     quiet lease of linht-chargerd (charger in HIZ) while the\n"
"                     radio is in use (request \"active 1\") for the\n"
"                     session; auto: while the battery is at least\n"
"                     --charger-quiet-soc, default auto\n"
"  --charger-quiet-soc PCT    default 50\n"
"  --charger-resume-soc PCT   auto: take the lease again at PCT after a low\n"
"                     end, default the quiet SoC plus 20\n"
"  --link-conf FILE   link.conf of the link mode: with charge = yes no lease\n"
"                     for the link (only a test session stays quiet),\n"
"                     default /etc/fart/link.conf, \"\" for none\n");
}

int main(int argc, char **argv)
{
    static const struct option opts[] = {
        { "freq", required_argument, NULL, 'f' },
        { "ppm", required_argument, NULL, 'c' },
        { "rate", required_argument, NULL, 's' },
        { "lna", required_argument, NULL, 'l' },
        { "pga", required_argument, NULL, 'p' },
        { "dac", required_argument, NULL, 'd' },
        { "mix", required_argument, NULL, 'm' },
        { "att1", required_argument, NULL, '1' },
        { "att2", required_argument, NULL, '2' },
        { "tx-allow", no_argument, NULL, 'T' },
        { "pa-allow", no_argument, NULL, 'A' },
        { "tx-min-hz", required_argument, NULL, 'a' },
        { "tx-max-hz", required_argument, NULL, 'b' },
        { "tx-bw-hz", required_argument, NULL, 'W' },
        { "pa-max-drive", required_argument, NULL, 'D' },
        { "max-tx-ms", required_argument, NULL, 'w' },
        { "rx-on-in-tx", no_argument, NULL, 'X' },
        { "spi-hz", required_argument, NULL, 'Z' },
        { "rt-prio", required_argument, NULL, 'P' },
        { "bench", no_argument, NULL, 'B' },
        { "spi", required_argument, NULL, 'S' },
        { "gpiochip", required_argument, NULL, 'G' },
        { "reset-line", required_argument, NULL, 'R' },
        { "charger-quiet", required_argument, NULL, 'Q' },
        { "charger-quiet-soc", required_argument, NULL, 'q' },
        { "charger-resume-soc", required_argument, NULL, 'r' },
        { "link-conf", required_argument, NULL, 'L' },
        { "help", no_argument, NULL, 'h' },
        { NULL, 0, NULL, 0 },
    };
    const char *spi = "/dev/spidev0.0", *chip = "/dev/gpiochip0";
    double freq = 0, ppm = 0, mix = -37.5, att1 = -1, att2 = -1;
    double tx_min = 0, tx_max = 0, tx_bw = 0;
    int rate = 500, lna = 24, pga = 24, dac = -9, reset_line = 22;
    int max_tx_ms = 1500, opt, spi_hz = 4000000, rt_prio = 0;
    bool tx_allow = false, do_bench = false;
    enum lc_mode chg_mode = LC_AUTO;
    double chg_soc = 50, chg_resume = -1;
    const char *link_conf = "/etc/fart/link.conf"; /* "" turns it off */
    struct lc_policy chg_pol;
    struct lc_client *chg;
    struct sigaction sa;
    sx1255_rate_t srate;
    uint32_t f_set;
    int64_t tx_since = 0;
    char buf[256];
    size_t len = 0;
    uint8_t ver;

    while ((opt = getopt_long(argc, argv, "h", opts, NULL)) != -1) {
        switch (opt) {
        case 'f': freq = atof(optarg); break;
        case 'c': ppm = atof(optarg); break;
        case 's': rate = atoi(optarg); break;
        case 'l': lna = atoi(optarg); break;
        case 'p': pga = atoi(optarg); break;
        case 'd': dac = atoi(optarg); break;
        case 'm': mix = atof(optarg); break;
        case '1': att1 = atof(optarg); break;
        case '2': att2 = atof(optarg); break;
        case 'T': tx_allow = true; break;
        case 'A': pa_allow = true; break;
        case 'a': tx_min = atof(optarg); break;
        case 'b': tx_max = atof(optarg); break;
        case 'W': tx_bw = atof(optarg); break;
        case 'D': pa_max_drive = atof(optarg); break;
        case 'w': max_tx_ms = atoi(optarg); break;
        case 'X': rx_on_in_tx = true; break;
        case 'Z': spi_hz = atoi(optarg); break;
        case 'P': rt_prio = atoi(optarg); break;
        case 'B': do_bench = true; break;
        case 'S': spi = optarg; break;
        case 'G': chip = optarg; break;
        case 'R': reset_line = atoi(optarg); break;
        case 'Q':
            if (lc_mode_parse(optarg, &chg_mode) != 0) {
                usage();
                return 2;
            }
            break;
        case 'q': chg_soc = atof(optarg); break;
        case 'r': chg_resume = atof(optarg); break;
        case 'L': link_conf = optarg; break;
        default: usage(); return opt == 'h' ? 0 : 2;
        }
    }
    if (freq < 420e6 || freq > 470e6 || lna < 0 || lna > 48 || pga < 0 ||
        pga > 30 || (dac != 0 && dac != -3 && dac != -6 && dac != -9) ||
        mix < -37.5 || mix > -7.5 || max_tx_ms < 10 || max_tx_ms > 10000 ||
        att1 > 31.5 || att2 > 31.5 || spi_hz < 100000 || spi_hz > 10000000 ||
        rt_prio < 0 || rt_prio > 99 || chg_soc < 0 || chg_soc > 100 ||
        chg_resume > 100 || tx_bw < 0 || tx_bw > 1e6 ||
        !(pa_max_drive <= PA_DRIVE_HARD_DB + 1e-9) ||
        pa_max_drive < -46.5) {
        usage();
        return 2;
    }
    switch (rate) {
    case 125: srate = SX1255_RATE_125K; break;
    case 250: srate = SX1255_RATE_250K; break;
    case 500: srate = SX1255_RATE_500K; break;
    default: usage(); return 2;
    }
    rx_lna = lna;
    rx_pga = pga;
    spi_clock_hz = spi_hz;
    tx_range[0] = tx_min;
    tx_range[1] = tx_max;
    tx_range[2] = tx_bw;
    if (tx_allow && !(tx_min > 0 && tx_max > tx_min && in_tx_range(freq))) {
        fprintf(stderr, "fart-linht-ctl: --tx-allow needs --tx-min-hz and "
                "--tx-max-hz around the carrier, with half of --tx-bw-hz "
                "inside on both sides\n");
        return 2;
    }

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    /* The external PA stays off, whatever happens next. */
    linht_ctrl_pa_enable_set(false);
    linht_ctrl_tx_rx_switch_set(false);

    if (sx1255_init(spi, chip, reset_line) != 0) {
        fprintf(stderr, "fart-linht-ctl: cannot open the SX1255\n");
        return 1;
    }
    sx1255_reset();
    sx1255_set_spi_speed((uint32_t)spi_hz);
    ver = sx1255_get_chip_version();
    if (ver != 0x11) {
        fprintf(stderr, "fart-linht-ctl: SX1255 version 0x%02x, expected "
                "0x11\n", ver);
        sx1255_cleanup();
        return 1;
    }
    if (sx1255_set_rate(srate) != 0) {
        fprintf(stderr, "fart-linht-ctl: cannot set the sample rate\n");
        sx1255_cleanup();
        return 1;
    }
    f_set = (uint32_t)(freq * (1.0 + ppm * 1e-6) + 0.5);
    f_tuned = f_set;
    drive_db = mix + dac;
    if (sx1255_set_rx_freq(f_set) != 0 || sx1255_set_tx_freq(f_set) != 0 ||
        sx1255_set_lna_gain((uint8_t)lna) != 0 ||
        sx1255_set_pga_gain((uint8_t)pga) != 0 ||
        sx1255_set_dac_gain((int8_t)dac) != 0 ||
        sx1255_set_mixer_gain((float)mix) != 0) {
        fprintf(stderr, "fart-linht-ctl: SX1255 setup failed\n");
        sx1255_cleanup();
        return 1;
    }
    /* As the stock GUI: the TX synthesizer and mixer run all the time,
     * so keying needs no PLL settling; only the driver is switched. */
    if (sx1255_enable_tx_frontend(true) != 0 ||
        sx1255_enable_tx_pa(false) != 0) {
        fprintf(stderr, "fart-linht-ctl: TX synthesizer does not lock\n");
        sx1255_enable_tx(false);
        sx1255_cleanup();
        return 1;
    }
    if (att1 >= 0 || att2 >= 0) {
        if (linht_ctrl_atten_init() != 0) {
            fprintf(stderr, "fart-linht-ctl: attenuator init failed\n");
        } else {
            if (att1 >= 0 && linht_ctrl_atten_set(1, att1) == 0)
                att_cur[0] = att1;
            if (att2 >= 0 && linht_ctrl_atten_set(2, att2) == 0)
                att_cur[1] = att2;
        }
    }
    if (go_rx() != 0) {
        fprintf(stderr, "fart-linht-ctl: SX1255 does not enter receive "
                "state (mode 0x%02x)\n", sx1255_read_reg(REG_MODE));
        sx1255_cleanup();
        return 1;
    }
    fprintf(stderr, "fart-linht-ctl: %.0f Hz (%+.2f ppm), %d kS/s, LNA %d "
            "dB, PGA %d dB, DAC %d dB, mixer %.1f dB, TX %s, PA %s (drive "
            "up to %.1f dB), mode 0x%02x, PLL 0x%02x\n", freq, ppm, rate,
            lna, pga, dac, mix, tx_allow ? "allowed" : "refused",
            pa_allow ? "allowed" : "refused", pa_max_drive,
            sx1255_read_reg(REG_MODE), sx1255_read_reg(0x11));
    if (do_bench)
        bench();
    tx_max_us = rx_max_us = 0;   /* the first calls request the lines */
    if (rt_prio > 0) {
        /* A T/R change must not wait behind the receiver of fartd. */
        struct sched_param sp = { .sched_priority = rt_prio };

        if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0)
            fprintf(stderr, "fart-linht-ctl: SCHED_FIFO %d: %s\n", rt_prio,
                    strerror(errno));
    }
    if (chg_resume < 0)
        chg_resume = chg_soc + 20 > 100 ? 100 : chg_soc + 20;
    lc_policy_init(&chg_pol, chg_mode, chg_soc, chg_resume);
    chg = lc_open(&chg_pol, now_ms());
    lc_set_link_conf(chg, link_conf);
    if (chg_mode == LC_AUTO)
        fprintf(stderr, "fart-linht-ctl: charger quiet auto, at %.0f %% and "
                "above, again at %.0f %%\n", chg_soc, chg_pol.resume_soc);
    else
        fprintf(stderr, "fart-linht-ctl: charger quiet %s\n",
                lc_mode_name(chg_mode));
    reply("ready\n");

    while (!stop) {
        struct pollfd pfd[2] = { { .fd = STDIN_FILENO, .events = POLLIN },
                                 { .fd = -1 } };
        int timeout = 1000, rc, chg_timeout;
        char *nl;

        if (in_tx) {
            int64_t left = tx_since + max_tx_ms - now_ms();

            if (left <= 0) {
                if (obs.kind != OBS_NONE)
                    snprintf(obs.err, sizeof(obs.err), "maxtx");
                go_rx();
                fprintf(stderr, "fart-linht-ctl: transmit state longer "
                        "than %d ms, receive state forced\n", max_tx_ms);
                continue;
            }
            timeout = (int)left;
        }
        /* The charger waits while the helper transmits. */
        if (!in_tx) {
            lc_poll_fds(chg, now_ms(), &pfd[1].fd, &pfd[1].events,
                        &chg_timeout);
            if (chg_timeout >= 0 && chg_timeout < timeout)
                timeout = chg_timeout;
        }
        rc = poll(pfd, 2, timeout);
        if (rc < 0 && errno != EINTR)
            break;
        if (rc <= 0 || !(pfd[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            if (!in_tx)
                lc_process(chg, now_ms());
            continue;
        }
        if (len == sizeof(buf) - 1)
            len = 0;
        rc = (int)read(STDIN_FILENO, buf + len, sizeof(buf) - 1 - len);
        if (rc <= 0)
            break; /* the client is gone */
        len += (size_t)rc;
        while ((nl = memchr(buf, '\n', len)) != NULL) {
            char out[200];

            *nl = '\0';
            if (strcmp(buf, "tx") == 0 || strncmp(buf, "tx observe ", 11) == 0) {
                const bool was_tx = in_tx;
                bool boot;
                long steps;
                int kind = obs_parse(buf, &steps, &boot);

                obs.done = false;
                if (kind < 0) {
                    reply("err bad observe request\n");
                } else if (!tx_allow) {
                    reply("err transmit not allowed\n");
                } else if (kind != OBS_NONE && in_tx) {
                    reply("err in transmit state\n");
                } else if (kind != OBS_NONE ? obs_go_tx(kind, steps, boot) != 0
                                            : go_tx() != 0) {
                    go_rx();
                    obs.done = false;
                    reply("err SX1255 mode\n");
                } else {
                    /* a "tx" in transmit state keeps the start, so that
                     * --max-tx-ms limits the whole transmit state */
                    if (!was_tx)
                        tx_since = now_ms();
                    reply("ok\n");
                    if (kind != OBS_NONE)
                        obs_rx_setup();
                }
            } else if (strcmp(buf, "rx") == 0) {
                rc = go_rx();
                if (rc != 0)
                    snprintf(out, sizeof(out), "err SX1255 mode\n");
                else if (obs.done)
                    snprintf(out, sizeof(out), "ok pa=%d err=%s\n", obs.pa,
                             obs.err);
                else
                    snprintf(out, sizeof(out), "ok\n");
                obs.done = false;
                reply(out);
            } else if (strcmp(buf, "observe") == 0) {
                reply("ok\n");
            } else if (strncmp(buf, "level ", 6) == 0) {
                int pa = -1, d = 1;
                float m = 0;

                if (sscanf(buf + 6, "%d %f %d", &pa, &m, &d) != 3 ||
                    (pa != 0 && pa != 1) || m < -37.5f || m > -7.5f ||
                    (d != 0 && d != -3 && d != -6 && d != -9)) {
                    reply("err bad level\n");
                } else if (pa && !pa_allow) {
                    reply("err PA not allowed\n");
                } else if (pa && m + d > pa_max_drive + 1e-6) {
                    reply("err PA drive above the limit\n");
                } else if (in_tx) {
                    reply("err in transmit state\n");
                } else if (sx1255_set_mixer_gain(m) != 0 ||
                           sx1255_set_dac_gain((int8_t)d) != 0) {
                    reply("err SX1255\n");
                } else {
                    double am;
                    int ad;

                    level_pa = pa != 0;
                    drive_db = m + d;
                    /* The answer has what the SX1255 holds now, so the
                     * client shows the applied gain, not the asked one. */
                    if (tx_gain_readback(&am, &ad) != 0) {
                        reply("err SX1255 readback\n");
                    } else {
                        snprintf(out, sizeof(out), "ok pa=%d mix=%.1f "
                                 "dac=%d\n", level_pa, am, ad);
                        reply(out);
                    }
                }
            } else if (strncmp(buf, "atten ", 6) == 0) {
                float a1 = -1, a2 = -1;

                if (sscanf(buf + 6, "%f %f", &a1, &a2) != 2 || a1 < 0 ||
                    a1 > 31.5f || a2 < 0 || a2 > 31.5f) {
                    reply("err bad attenuation\n");
                } else if (atten_apply(a1, a2) != 0) {
                    att_cur[0] = att_cur[1] = -1;
                    reply("err attenuator\n");
                } else {
                    att_cur[0] = a1;
                    att_cur[1] = a2;
                    reply("ok\n");
                }
            } else if (strncmp(buf, "rxgain ", 7) == 0) {
                int l = -1, g = -1;

                if (sscanf(buf + 7, "%d %d", &l, &g) != 2 || l < 0 ||
                    l > 48 || g < 0 || g > 30) {
                    reply("err bad gain\n");
                } else if (in_tx) {
                    reply("err in transmit state\n");
                } else if (sx1255_set_lna_gain((uint8_t)l) != 0 ||
                           sx1255_set_pga_gain((uint8_t)g) != 0) {
                    reply("err SX1255\n");
                } else {
                    rx_lna = l;
                    rx_pga = g;
                    snprintf(out, sizeof(out), "ok lna=%d pga=%d\n", l, g);
                    reply(out);
                }
            } else if (strcmp(buf, "mute") == 0) {
                if (in_tx) {
                    reply("err in transmit state\n");
                } else {
                    sx1255_enable_rx(false);
                    reply("ok\n");
                }
            } else if (strcmp(buf, "unmute") == 0) {
                if (in_tx) {
                    reply("err in transmit state\n");
                } else {
                    sx1255_enable_rx(true);
                    reply("ok\n");
                }
            } else if (strncmp(buf, "freq ", 5) == 0) {
                char *end;
                double f = strtod(buf + 5, &end);

                if (end == buf + 5 || *end || f < 420e6 || f > 470e6) {
                    reply("err bad frequency\n");
                } else if (in_tx) {
                    reply("err in transmit state\n");
                } else if (tx_allow && !in_tx_range(f)) {
                    reply("err outside the transmit range\n");
                } else {
                    uint32_t fs = (uint32_t)(f * (1.0 + ppm * 1e-6) + 0.5);

                    if (sx1255_set_rx_freq(fs) != 0 ||
                        sx1255_set_tx_freq(fs) != 0) {
                        /* the old frequency again, as far as it goes */
                        sx1255_set_rx_freq(f_tuned);
                        sx1255_set_tx_freq(f_tuned);
                        reply("err SX1255\n");
                    } else {
                        f_tuned = fs;
                        freq = f;
                        snprintf(out, sizeof(out), "ok hz=%.0f\n", f);
                        reply(out);
                    }
                }
            } else if (strncmp(buf, "rate ", 5) == 0) {
                char *end;
                long hz = strtol(buf + 5, &end, 10);
                sx1255_rate_t nr;

                if (end == buf + 5 || *end ||
                    (hz != 125000 && hz != 250000 && hz != 500000)) {
                    reply("err bad rate (125000, 250000 or 500000)\n");
                } else if (in_tx) {
                    reply("err in transmit state\n");
                } else {
                    nr = hz == 125000 ? SX1255_RATE_125K :
                         hz == 250000 ? SX1255_RATE_250K : SX1255_RATE_500K;
                    /* also for the same rate: a new set-up */
                    if (rate_apply(nr, srate) != 0) {
                        reply("err SX1255 rate\n");
                    } else {
                        srate = nr;
                        rate = (int)(hz / 1000);
                        fprintf(stderr, "fart-linht-ctl: %d kS/s\n", rate);
                        snprintf(out, sizeof(out), "ok rate=%ld\n", hz);
                        reply(out);
                    }
                }
            } else if (strncmp(buf, "span ", 5) == 0) {
                char *end;
                double bw = strtod(buf + 5, &end), old = tx_range[2];

                if (end == buf + 5 || *end || bw < 0 || bw > 1e6) {
                    reply("err bad span\n");
                } else {
                    tx_range[2] = bw;
                    if (tx_allow && !in_tx_range(freq)) {
                        tx_range[2] = old;
                        reply("err outside the transmit range\n");
                    } else {
                        snprintf(out, sizeof(out), "ok bw=%.0f\n", bw);
                        reply(out);
                    }
                }
            } else if (strcmp(buf, "charger") == 0) {
                char d[96];

                lc_describe(chg, d, sizeof(d));
                snprintf(out, sizeof(out), "ok %s\n", d);
                reply(out);
            } else if (strncmp(buf, "active ", 7) == 0 &&
                       (buf[7] == '0' || buf[7] == '1') &&
                       (!buf[8] || !strcmp(buf + 8, " tx") ||
                        !strcmp(buf + 8, " always"))) {
                char d[112];

                /* Only the state: the lease follows in lc_process(),
                 * after the transmit state. */
                lc_set_session(chg, !strcmp(buf + 8, " always"));
                lc_set_active(chg, buf[7] == '1', now_ms());
                lc_describe(chg, d, sizeof(d));
                snprintf(out, sizeof(out), "ok %s\n", d);
                reply(out);
            } else if (strncmp(buf, "link ", 5) == 0 &&
                       (buf[5] == '0' || buf[5] == '1') && !buf[6]) {
                linked = buf[5] == '1';
                snprintf(out, sizeof(out), "ok link=%d\n", linked);
                reply(out);
            } else if (strcmp(buf, "status") == 0) {
                uint8_t pll = sx1255_read_reg(0x11);
                double am = 0;
                int ad = 0;

                tx_gain_readback(&am, &ad);
                snprintf(out, sizeof(out), "ok mode=0x%02x pll_tx=%d "
                         "pll_rx=%d tx=%d tx_us=%u tx_max_us=%u rx_us=%u "
                         "rx_max_us=%u pa=%d mix=%.1f dac=%d link=%d\n",
                         sx1255_read_reg(REG_MODE),
                         pll & 1, (pll >> 1) & 1, in_tx, tx_us, tx_max_us,
                         rx_us, rx_max_us, level_pa, am, ad, linked);
                reply(out);
            } else {
                reply("err unknown request\n");
            }
            len -= (size_t)(nl - buf) + 1;
            memmove(buf, nl + 1, len);
        }
        if (!in_tx)
            lc_process(chg, now_ms());
    }

    go_rx();
    linht_ctrl_atten_cleanup();
    lc_close(chg);
    sx1255_cleanup();
    return 0;
}
