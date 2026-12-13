/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fart-pa-safe: drive the PA enable line of the LinHT (GPIO3_IO25,
 * gpiochip1 line 25) low, as an output.
 *
 *   fart-pa-safe           request the line as an output, low, and exit.
 *                          A released line keeps its direction and value
 *                          on the i.MX93 (check with the debugfs reading
 *                          below in the dry run), so it stays low until
 *                          the next owner takes it.
 *   fart-pa-safe --hold    the same, and keep the line until SIGTERM or
 *                          SIGINT: a guard while no other program owns it.
 *
 * It fails (exit 1) when another program holds the line (EBUSY): then
 * that program owns the PA and must be stopped first. It never reads the
 * line through a GPIO request: a plain gpioget makes it an input, and on
 * a LinHT the PA then turns on.
 * The state can be read without a change in /sys/kernel/debug/gpio.
 *
 * Used by fart-pa-test between the runs and in ExecStopPost of
 * fart-pa-test@.service, so that a crash of the test or of fartd leaves
 * the PA off.
 */
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <liblinht-ctrl.h>

static volatile sig_atomic_t stop;

static void on_signal(int sig)
{
    (void)sig;
    stop = 1;
}

int main(int argc, char **argv)
{
    bool hold = argc > 1 && !strcmp(argv[1], "--hold");

    if (argc > 1 && !hold) {
        fprintf(stderr, "usage: fart-pa-safe [--hold]\n");
        return 2;
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGHUP, on_signal);
    if (linht_ctrl_pa_enable_set(false) != 0) {
        fprintf(stderr, "fart-pa-safe: cannot drive the PA enable line low "
                "(another program holds it?)\n");
        return 1;
    }
    if (hold)
        while (!stop)
            pause();
    return 0;
}
