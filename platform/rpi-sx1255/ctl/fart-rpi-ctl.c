/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fart-rpi-ctl: RF path helper of fartd on a Raspberry Pi with the SX1255
 * HAT.
 *
 * The HAT has the SX1255 alone: the transmitter output and the receiver
 * input are on their own SMA connectors (TX and RX), with no T/R switch,
 * no external PA and no attenuators. This helper is the only FART program
 * that touches the SX1255 over SPI and its reset line. It sets the chip up
 * with libsx1255 and switches it between receive and transmit with one
 * write of the mode register. The I/Q samples go through the alsa backend
 * of fartd (ALSA card SX1255 of the device tree overlay of the HAT).
 *
 * Build it against libsx1255 with the fast-turnaround patch
 * (package/sources.conf), in which one SPI transfer switches the SX1255
 * mode.
 *
 * Protocol on standard input and output (fart/radio.h; the requests that
 * need hardware the HAT does not have are answered with err TEXT):
 *   "ready"            printed after the setup
 *   tx | rx            switch the SX1255         -> ok | err TEXT
 *   level PA MIX DAC   TX level: PA must be 0 (no external PA), SX1255
 *                      mixer gain and DAC gain in dB
 *                                                -> ok pa=0 mix=F dac=N
 *                                                   | err TEXT
 *   atten DB1 DB2      -> err no attenuators on this board
 *   rxgain LNA PGA     RX LNA 0..48 dB (steps 48, 42, 36, 24, 12, 0) and
 *                      PGA 0..30 dB              -> ok lna=N pga=N | err
 *   mute | unmute      SX1255 RX path off / on   -> ok | err TEXT
 *   status             -> ok mode=0xNN pll_tx=N pll_rx=N tx=N tx_us=N
 *                         tx_max_us=N rx_us=N rx_max_us=N pa=0 mix=F
 *                         dac=N link=N
 *   freq HZ            new carrier (RX and TX), in receive state only;
 *                      with --tx-allow it must be in the transmit range
 *                                                -> ok hz=F | err TEXT
 *   rate HZ            SX1255 sample rate 125000, 250000 or 500000, in
 *                      receive state only. The helper resets the SX1255
 *                      and sets it up as at the start
 *                                                -> ok rate=HZ | err TEXT
 *   span HZ            the occupied bandwidth of the signal of the new
 *                      PHY profile (as --tx-bw-hz); with --tx-allow the
 *                      signal must stay in the transmit range
 *                                                -> ok bw=HZ | err TEXT
 *   active 0|1 [tx|always]
 *                      the radio is idle or in use, and the HAT holds nothing
 *                      for it                    -> ok active=N
 *   link 0|1           a partner is associated   -> ok link=N
 *   tx observe STEPS   "tx" with the observation of the burst: the
 *                      receiver hears it through the RF loop-back of the
 *                      SX1255, its LO STEPS synthesizer steps of the
 *                      SX1255 (32 MHz / 2^20, 30.5 Hz) above the TX LO
 *                                                -> ok | err TEXT
 *   tx observe boot STEPS
 *                      the same (the HAT has no PA to hold off)
 *   tx observe temp    "tx" with the die temperature sensor of the SX1255
 *                      (datasheet 3.7.3) on the RX ADC during the burst
 *   rx                 after an observed "tx": -> ok pa=0 err=-|STEP
 *                      (the step of the observation that failed, then
 *                      the samples are spoiled)
 *   observe            the helper takes "tx observe" -> ok
 *
 * Transmit and receive state. The TX synthesizer and mixer run all the
 * time, so keying needs no PLL settling: "tx" is one SPI read (TX PLL
 * lock) and one SPI write (receiver off, driver on), and "rx" is one SPI
 * write and the wait for the RX PLL. With --rx-on-in-tx the receiver
 * stays on in transmit state (the station hears its own burst through
 * the two antennas).
 *
 * Observed bursts (the online TX DC calibration of fartd): the receiver
 * stays on in the transmit state and takes the RF loop-back of the SX1255
 * (rf_loopback_en, set before the mode write), which enters the receiver
 * at its mixer. After the answer to "tx" the RX gains and the RX LO are
 * set: LNA 0 dB, because the LNA only amplifies what comes in from the RX
 * connector, and the PGA from the drive, 30 dB at drive -36.5 dB and
 * lower by the dB the drive is higher, as on the LinHT. "rx" goes to
 * receive state and puts the loop-back bit, the RX gains and the RX LO
 * back. The TX connector radiates every burst, also an observed one, so
 * the bootstrap bursts of fartd go out on the air without their pair.
 *
 * Safety:
 *   - "tx" is refused unless --tx-allow is given. With --tx-allow the
 *     carrier must be inside --tx-min-hz ... --tx-max-hz, with half of
 *     --tx-bw-hz (the occupied bandwidth of the signal) on both sides,
 *     at the start and for each "freq".
 *   - The board has no PA: --pa-allow is refused at the start and a level
 *     with the PA is refused.
 *   - Receive state is restored when the input closes (the client is
 *     gone), on SIGINT/SIGTERM/SIGHUP, and when "tx" lasts longer than
 *     --max-tx-ms. At the exit the driver of the SX1255 is off.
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

#include <sx1255.h>

/* the request "tx observe" and the receiver of an observation, shared
 * with fart-linht-ctl */
#include "sx1255_obs.h"


#define REG_MODE     0x00
#define REG_TXFE1    0x08   /* bits 6:4 TX DAC gain, bits 3:0 TX mixer gain */
#define REG_RXFE1    0x0C   /* bits 7:5 LNA gain, 4:1 PGA gain, 0 input Z */

/* Mode register in receive and in transmit state. The TX front end and
 * its PLL are on in both, so keying needs no PLL settling. */
#define MODE_STATE_RX (SX1255_MODE_REF | SX1255_MODE_RX | SX1255_MODE_TX)
#define MODE_STATE_TX (SX1255_MODE_REF | SX1255_MODE_TX | SX1255_MODE_DRIVER)

/* Tuning range of the HAT (README of SX1255_HAT-hw: 400 to 510 MHz in
 * the specification of the SX1255). */
#define FREQ_MIN_HZ 400e6
#define FREQ_MAX_HZ 510e6

static volatile sig_atomic_t stop;
static uint32_t f_tuned;                 /* carrier in the SX1255, Hz */
static bool in_tx;
static bool active; /* "active 1": the radio is in use */
static bool linked; /* "link 1": a partner is associated */
static bool rx_on_in_tx; /* --rx-on-in-tx */
static uint32_t tx_us, tx_max_us, rx_us, rx_max_us;
static double drive_db;  /* mixer + DAC gain of the level now */

/* Observe state ("tx observe", see the file header). */
static struct {
    int kind;            /* of the transmit state now, OBS_NONE = plain  */
    long steps;          /* RX LO above the TX LO, synthesizer steps     */
    uint8_t rxfe1;       /* RX gain register before the observation      */
    bool done;           /* go_rx() ended it: the answer to "rx" has it  */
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
        /* The client is gone, and the main loop sees it on the input. */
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

/* The receiver as before the observation, part of go_rx(): the sensor
 * off before the mode write, the rest after it. */
static int obs_leave(bool before)
{
    uint8_t v = 0;
    int rc = 0;

    if (before) {
        if (obs.kind == OBS_TEMP) {
            rc |= sx1255_read_reg_checked(REG_RXFE3, &v);
            rc |= sx1255_write_reg(REG_RXFE3, (uint8_t)(v & ~1u));
        }
        return rc;
    }
    rc |= sx1255_enable_rf_loopback(false);
    rc |= sx1255_write_reg(REG_RXFE1, obs.rxfe1);
    if (obs.steps)
        rc |= sx1255_set_rx_freq(f_tuned);
    if (rc && !strcmp(obs.err, "-"))
        snprintf(obs.err, sizeof(obs.err), "restore");
    obs.kind = OBS_NONE;
    obs.done = true;
    return rc;
}

/* Receive state: one SPI write turns the driver off and the receiver
 * on, the receiver of an observation as before, then the wait for the RX
 * PLL. */
static int go_rx(void)
{
    int64_t t0 = now_us();
    int rc = 0;

    if (obs.kind != OBS_NONE)
        rc |= obs_leave(true);
    rc |= sx1255_set_mode(MODE_STATE_RX);
    if (obs.kind != OBS_NONE)
        rc |= obs_leave(false);
    rc |= sx1255_wait_pll_lock(false, true, SX1255_PLL_LOCK_TIMEOUT_US);
    in_tx = false;
    took(t0, &rx_us, &rx_max_us);
    return rc == 0 ? 0 : -1;
}

/* Transmit state: the TX PLL must be locked, then one SPI write turns the
 * receiver off (unless --rx-on-in-tx) and the driver on. */
static int go_tx(void)
{
    int64_t t0 = now_us();
    bool tx_locked = false;

    in_tx = true;
    /* No carrier from an unlocked synthesizer. */
    if (sx1255_get_pll_status(&tx_locked, NULL) != 0 || !tx_locked)
        return -1;
    if (sx1255_set_mode(MODE_STATE_TX |
                        (rx_on_in_tx ? SX1255_MODE_RX : 0)) != 0)
        return -1;
    took(t0, &tx_us, &tx_max_us);
    return 0;
}

/* Transmit state with an observation of kind OBS_TXDC or OBS_TEMP: as
 * go_tx(), and the same SPI write that turns the driver on keeps the
 * receiver on, with the loop-back bit set before for OBS_TXDC. 0, or -1
 * (the caller goes to receive state, which restores what was changed). */
static int obs_go_tx(int kind, long steps)
{
    int64_t t0 = now_us();
    bool tx_locked = false;

    in_tx = true;
    obs.steps = kind == OBS_TXDC ? steps : 0;
    obs.done = false;
    snprintf(obs.err, sizeof(obs.err), "-");
    if (sx1255_read_reg_checked(REG_RXFE1, &obs.rxfe1) != 0)
        return -1;
    obs.kind = kind;  /* from here go_rx() puts the receiver back */
    if (sx1255_get_pll_status(&tx_locked, NULL) != 0 || !tx_locked)
        return -1;
    if (sx1255_enable_rf_loopback(kind == OBS_TXDC) != 0 ||
        sx1255_set_mode(MODE_STATE_TX | SX1255_MODE_RX) != 0)
        return -1;
    took(t0, &tx_us, &tx_max_us);
    return 0;
}

/* The receiver part of the observation, after the answer to "tx": RX
 * gains and RX LO, or the sensor. A failure spoils only the observation
 * (err= in the answer to "rx"); the burst goes on. */
static void obs_rx_setup(void)
{
    obs_rx_setup_sx1255(obs.kind, obs.steps, f_tuned, drive_db, obs.err,
                        sizeof(obs.err));
}

/* The set-up of the start after a reset: rate, carrier, RX and TX gains
 * and the TX front end. 0, or -1. */
static int setup(sx1255_rate_t r, double mix, int dac)
{
    sx1255_set_spi_speed((uint32_t)spi_clock_hz);
    if (sx1255_set_rate(r) != 0)
        return -1;
    if (sx1255_set_rx_freq(f_tuned) != 0 || sx1255_set_tx_freq(f_tuned) != 0 ||
        sx1255_set_lna_gain((uint8_t)rx_lna) != 0 ||
        sx1255_set_pga_gain((uint8_t)rx_pga) != 0 ||
        sx1255_set_dac_gain((int8_t)dac) != 0 ||
        sx1255_set_mixer_gain((float)mix) != 0)
        return -1;
    /* The TX synthesizer and mixer run all the time, so keying needs no
     * PLL settling and only the driver is switched. */
    if (sx1255_enable_tx_frontend(true) != 0 || sx1255_enable_tx_pa(false) != 0)
        return -1;
    return 0;
}

/* A new sample rate of the SX1255, in receive state. As in
 * fart-linht-ctl, this is the whole set-up of the start from a reset,
 * because with only the rate registers changed the I2S frame of the
 * SX1255 did not always line up with the PCM device again. 0, or -1 (the
 * old rate is set again, as far as it goes). */
static int rate_apply(sx1255_rate_t r, sx1255_rate_t old)
{
    double mix;
    int dac;

    if (tx_gain_readback(&mix, &dac) != 0)
        return -1;
    sx1255_reset();
    if (setup(r, mix, dac) != 0) {
        sx1255_reset();
        setup(old, mix, dac);
        go_rx();
        return -1;
    }
    return go_rx();
}

/* Timing of the parts of a T/R change, without a transmission: the
 * driver stays off. */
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
"Usage: fart-rpi-ctl --freq HZ [OPTIONS]\n"
"RF path helper of fartd on a Raspberry Pi with the SX1255 HAT. The protocol\n"
"on standard input is described at the top of fart-rpi-ctl.c.\n\n"
"  --freq HZ          carrier, RX and TX (zero IF), 400..510 MHz\n"
"  --ppm PPM          reference correction, default 0\n"
"  --rate KHZ         SX1255 sample rate 125, 250 or 500, default 250\n"
"  --lna DB           RX LNA gain 0..48, default 24\n"
"  --pga DB           RX PGA gain 0..30, default 24\n"
"  --dac DB           TX DAC gain -9, -6, -3 or 0, default -9\n"
"  --mix DB           TX mixer gain -37.5..-7.5, default -37.5\n"
"  --tx-allow         accept \"tx\" (default: receive only)\n"
"  --tx-min-hz HZ, --tx-max-hz HZ   allowed range of the signal for \"tx\"\n"
"  --tx-bw-hz HZ      occupied bandwidth of the signal around the carrier\n"
"                     (fartd: \"%%b\"), so the carrier keeps half of it\n"
"                     away from both ends of the range, default 0\n"
"  --max-tx-ms MS     longest transmit state, default 1500\n"
"  --rx-on-in-tx      keep the SX1255 receiver on in transmit state (the\n"
"                     station hears its own burst)\n"
"  --spi-hz HZ        SPI clock, default 4000000\n"
"  --rt-prio N        run with SCHED_FIFO priority N (1..99), default off\n"
"  --bench            measure the parts of a T/R change at start (no\n"
"                     transmission)\n"
"  --spi DEV          default /dev/spidev0.0\n"
"  --gpiochip DEV     chip of the SX1255 reset line, default /dev/gpiochip0\n"
"  --reset-line N     default 25 (GPIO25, line SX1255_RESET of the HAT)\n");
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
        { "tx-allow", no_argument, NULL, 'T' },
        { "pa-allow", no_argument, NULL, 'A' },
        { "pa-max-drive", required_argument, NULL, 'D' },
        { "tx-min-hz", required_argument, NULL, 'a' },
        { "tx-max-hz", required_argument, NULL, 'b' },
        { "tx-bw-hz", required_argument, NULL, 'W' },
        { "max-tx-ms", required_argument, NULL, 'w' },
        { "rx-on-in-tx", no_argument, NULL, 'X' },
        { "spi-hz", required_argument, NULL, 'Z' },
        { "rt-prio", required_argument, NULL, 'P' },
        { "bench", no_argument, NULL, 'B' },
        { "spi", required_argument, NULL, 'S' },
        { "gpiochip", required_argument, NULL, 'G' },
        { "reset-line", required_argument, NULL, 'R' },
        { "help", no_argument, NULL, 'h' },
        { NULL, 0, NULL, 0 },
    };
    const char *spi = "/dev/spidev0.0", *chip = "/dev/gpiochip0";
    double freq = 0, ppm = 0, mix = -37.5;
    double tx_min = 0, tx_max = 0, tx_bw = 0;
    int rate = 250, lna = 24, pga = 24, dac = -9, reset_line = 25;
    int max_tx_ms = 1500, opt, spi_hz = 4000000, rt_prio = 0;
    bool tx_allow = false, do_bench = false, pa_asked = false;
    struct sigaction sa;
    sx1255_rate_t srate;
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
        case 'T': tx_allow = true; break;
        case 'A': pa_asked = true; break;
        case 'D': break; /* the limit of a PA, which the HAT does not have */
        case 'a': tx_min = atof(optarg); break;
        case 'b': tx_max = atof(optarg); break;
        case 'W': tx_bw = atof(optarg); break;
        case 'w': max_tx_ms = atoi(optarg); break;
        case 'X': rx_on_in_tx = true; break;
        case 'Z': spi_hz = atoi(optarg); break;
        case 'P': rt_prio = atoi(optarg); break;
        case 'B': do_bench = true; break;
        case 'S': spi = optarg; break;
        case 'G': chip = optarg; break;
        case 'R': reset_line = atoi(optarg); break;
        default: usage(); return opt == 'h' ? 0 : 2;
        }
    }
    if (pa_asked) {
        fprintf(stderr, "fart-rpi-ctl: the SX1255 HAT has no PA, so set "
                "[txpower] pa_allow = no in fartd.ini\n");
        return 2;
    }
    if (freq < FREQ_MIN_HZ || freq > FREQ_MAX_HZ || lna < 0 || lna > 48 ||
        pga < 0 || pga > 30 || (dac != 0 && dac != -3 && dac != -6 &&
        dac != -9) || mix < -37.5 || mix > -7.5 || max_tx_ms < 10 ||
        max_tx_ms > 10000 || spi_hz < 100000 || spi_hz > 10000000 ||
        rt_prio < 0 || rt_prio > 99 || tx_bw < 0 || tx_bw > 1e6 ||
        reset_line < 0) {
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
        fprintf(stderr, "fart-rpi-ctl: --tx-allow needs --tx-min-hz and "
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

    if (sx1255_init(spi, chip, reset_line) != 0) {
        fprintf(stderr, "fart-rpi-ctl: cannot open the SX1255 (%s, reset "
                "line %d of %s), check that the HAT overlay is loaded\n", spi,
                reset_line, chip);
        return 1;
    }
    sx1255_reset();
    sx1255_set_spi_speed((uint32_t)spi_hz);
    ver = sx1255_get_chip_version();
    if (ver != 0x11) {
        fprintf(stderr, "fart-rpi-ctl: SX1255 version 0x%02x, expected "
                "0x11\n", ver);
        sx1255_cleanup();
        return 1;
    }
    f_tuned = (uint32_t)(freq * (1.0 + ppm * 1e-6) + 0.5);
    if (setup(srate, mix, dac) != 0) {
        fprintf(stderr, "fart-rpi-ctl: SX1255 setup failed (rate, carrier, "
                "gains or the TX synthesizer)\n");
        sx1255_enable_tx(false);
        sx1255_cleanup();
        return 1;
    }
    if (go_rx() != 0) {
        fprintf(stderr, "fart-rpi-ctl: SX1255 does not enter receive "
                "state (mode 0x%02x)\n", sx1255_read_reg(REG_MODE));
        sx1255_cleanup();
        return 1;
    }
    fprintf(stderr, "fart-rpi-ctl: %.0f Hz (%+.2f ppm), %d kS/s, LNA %d dB, "
            "PGA %d dB, DAC %d dB, mixer %.1f dB, TX %s, mode 0x%02x, PLL "
            "0x%02x\n", freq, ppm, rate, lna, pga, dac, mix,
            tx_allow ? "allowed" : "refused", sx1255_read_reg(REG_MODE),
            sx1255_read_reg(0x11));
    if (do_bench)
        bench();
    tx_max_us = rx_max_us = 0;
    if (rt_prio > 0) {
        /* A T/R change must not wait behind the receiver of fartd. */
        struct sched_param sp = { .sched_priority = rt_prio };

        if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0)
            fprintf(stderr, "fart-rpi-ctl: SCHED_FIFO %d: %s\n", rt_prio,
                    strerror(errno));
    }
    reply("ready\n");

    while (!stop) {
        struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN };
        int timeout = -1, rc;
        char *nl;

        if (in_tx) {
            int64_t left = tx_since + max_tx_ms - now_ms();

            if (left <= 0) {
                if (obs.kind != OBS_NONE)
                    snprintf(obs.err, sizeof(obs.err), "maxtx");
                go_rx();
                fprintf(stderr, "fart-rpi-ctl: transmit state longer than "
                        "%d ms, receive state forced\n", max_tx_ms);
                continue;
            }
            timeout = (int)left;
        }
        rc = poll(&pfd, 1, timeout);
        if (rc < 0 && errno != EINTR)
            break;
        if (rc <= 0 || !(pfd.revents & (POLLIN | POLLHUP | POLLERR)))
            continue;
        if (len == sizeof(buf) - 1)
            len = 0;
        rc = (int)read(STDIN_FILENO, buf + len, sizeof(buf) - 1 - len);
        if (rc <= 0)
            break; /* the client is gone */
        len += (size_t)rc;
        while ((nl = memchr(buf, '\n', len)) != NULL) {
            char out[160];

            *nl = '\0';
            if (strcmp(buf, "tx") == 0 || strncmp(buf, "tx observe ", 11) == 0) {
                const bool was_tx = in_tx;
                bool boot;   /* no PA to hold off */
                long steps;
                int kind = obs_parse(buf, &steps, &boot);

                obs.done = false;
                if (kind < 0) {
                    reply("err bad observe request\n");
                } else if (!tx_allow) {
                    reply("err transmit not allowed\n");
                } else if (kind != OBS_NONE && in_tx) {
                    reply("err in transmit state\n");
                } else if (kind != OBS_NONE ? obs_go_tx(kind, steps) != 0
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
                    snprintf(out, sizeof(out), "ok pa=0 err=%s\n", obs.err);
                else
                    snprintf(out, sizeof(out), "ok\n");
                obs.done = false;
                reply(out);
            } else if (strcmp(buf, "observe") == 0) {
                reply("ok\n");
            } else if (strncmp(buf, "level ", 6) == 0) {
                int pa = -1, d = 1;
                float m = 0;
                double am;
                int ad;

                if (sscanf(buf + 6, "%d %f %d", &pa, &m, &d) != 3 ||
                    (pa != 0 && pa != 1) || m < -37.5f || m > -7.5f ||
                    (d != 0 && d != -3 && d != -6 && d != -9)) {
                    reply("err bad level\n");
                } else if (pa) {
                    reply("err no PA on this board\n");
                } else if (in_tx) {
                    reply("err in transmit state\n");
                } else if (sx1255_set_mixer_gain(m) != 0 ||
                           sx1255_set_dac_gain((int8_t)d) != 0) {
                    reply("err SX1255\n");
                } else if (tx_gain_readback(&am, &ad) != 0) {
                    reply("err SX1255 readback\n");
                } else {
                    drive_db = am + ad;
                    /* What the SX1255 holds now, so that the client shows
                     * the applied gain, not the asked one. */
                    snprintf(out, sizeof(out), "ok pa=0 mix=%.1f dac=%d\n",
                             am, ad);
                    reply(out);
                }
            } else if (strncmp(buf, "atten ", 6) == 0) {
                reply("err no attenuators on this board\n");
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
            } else if (strcmp(buf, "mute") == 0 ||
                       strcmp(buf, "unmute") == 0) {
                if (in_tx) {
                    reply("err in transmit state\n");
                } else {
                    sx1255_enable_rx(strcmp(buf, "unmute") == 0);
                    reply("ok\n");
                }
            } else if (strncmp(buf, "freq ", 5) == 0) {
                char *end;
                double f = strtod(buf + 5, &end);

                if (end == buf + 5 || *end || f < FREQ_MIN_HZ ||
                    f > FREQ_MAX_HZ) {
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
                        fprintf(stderr, "fart-rpi-ctl: %d kS/s\n", rate);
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
            } else if (strncmp(buf, "active ", 7) == 0 &&
                       (buf[7] == '0' || buf[7] == '1') &&
                       (!buf[8] || !strcmp(buf + 8, " tx") ||
                        !strcmp(buf + 8, " always"))) {
                active = buf[7] == '1';
                snprintf(out, sizeof(out), "ok active=%d\n", active);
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
                         "rx_max_us=%u pa=0 mix=%.1f dac=%d link=%d\n",
                         sx1255_read_reg(REG_MODE),
                         pll & 1, (pll >> 1) & 1, in_tx, tx_us, tx_max_us,
                         rx_us, rx_max_us, am, ad, linked);
                reply(out);
            } else {
                reply("err unknown request\n");
            }
            len -= (size_t)(nl - buf) + 1;
            memmove(buf, nl + 1, len);
        }
    }

    go_rx();
    sx1255_enable_tx_pa(false);
    sx1255_cleanup();
    return 0;
}
