/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Lookup table predistortion of the station (src/daemon/txdpd.c):
 * [radio] tx_dpd, the table of the current level on a linear profile
 * only, the head room of the DAC, and "fartctl dpd".
 */
#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "config.h"
#include "log.h"
#include "station.h"

static int failures;
#define CHECK(cond, ...)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            failures++;                                                    \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);           \
            fprintf(stderr, __VA_ARGS__);                                  \
            fprintf(stderr, "\n");                                         \
        }                                                                  \
    } while (0)

/* level 1: +3 dB at the top of the table (peak 1.41), limit 1.5 */
static const char table[] =
    "fart-dpd 1\n"
    "level 1 bins 2 max 1.0 lim 1.5\n"
    "0 0 0\n"
    "1 0 0\n"
    "2 3.0 10\n";

static void write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");

    if (!f) {
        perror(path);
        exit(1);
    }
    fputs(text, f);
    fclose(f);
}

static void test_station(const char *good, const char *bad)
{
    struct fd_station *st = calloc(1, sizeof(*st));
    char err[240], cmd[32], out[512];
    fart_cf32_t x[3] = { 0.25f, 0.5f * I, 1.0f };
    fart_cf32_t y[3];

    st->cfg.tx_level = 0.5;
    st->phy_info.phy_id = 4;          /* 16-QAM: linear */
    st->burst_peak_phy = 0.9;
    st->txidx = 1;
    CHECK(!strcmp(fd_dpd_state(st), "off"), "off without a file");
    CHECK(fd_dpd_load(st, good, err, sizeof(err)) == 1, "load: %s", err);
    CHECK(!strcmp(fd_dpd_state(st), "on"), "on: %s", fd_dpd_state(st));
    CHECK(fabs(st->burst_peak - 1.4125) < 1e-3, "burst peak %.3f",
          st->burst_peak);
    memcpy(y, x, sizeof(x));
    fd_dpd_apply(st, y, 3);
    CHECK(cabsf(y[0] - x[0]) < 1e-6f && cabsf(y[1] - x[1]) < 1e-6f,
          "small samples stay");
    CHECK(fabsf(cabsf(y[2]) - 1.4125f) < 1e-3f &&
          fabsf(cargf(y[2]) - 0.17453f) < 1e-3f, "top sample %.4f %.4f",
          cabsf(y[2]), cargf(y[2]));

    /* a level without a table, and profile 1 */
    st->txidx = 0;
    CHECK(!strcmp(fd_dpd_state(st), "no-table"), "level 0 has no table");
    memcpy(y, x, sizeof(x));
    fd_dpd_apply(st, y, 3);
    CHECK(!memcmp(y, x, sizeof(x)), "level 0 is sent as it is");
    st->txidx = 1;
    st->phy_info.phy_id = 1;
    fd_dpd_update_peak(st);
    CHECK(!strcmp(fd_dpd_state(st), "idle"), "profile 1: idle");
    CHECK(fabs(st->burst_peak - 0.9) < 1e-9, "profile 1: no extra peak");
    memcpy(y, x, sizeof(x));
    fd_dpd_apply(st, y, 3);
    CHECK(!memcmp(y, x, sizeof(x)), "profile 1 is sent as it is");
    st->phy_info.phy_id = 4;

    /* fartctl dpd */
    snprintf(cmd, sizeof(cmd), "dpd off");
    fd_ctl_exec(st, cmd, out, sizeof(out));
    CHECK(strstr(out, "dpd.state=disabled"), "dpd off: %s", out);
    CHECK(fabs(st->burst_peak - 0.9) < 1e-9, "off: no extra peak");
    memcpy(y, x, sizeof(x));
    fd_dpd_apply(st, y, 3);
    CHECK(!memcmp(y, x, sizeof(x)), "disabled");
    snprintf(cmd, sizeof(cmd), "dpd on");
    fd_ctl_exec(st, cmd, out, sizeof(out));
    CHECK(strstr(out, "dpd.state=on") && strstr(out, "dpd.burst_peak=1.413"),
          "dpd on: %s", out);
    snprintf(cmd, sizeof(cmd), "dpd reload");
    fd_ctl_exec(st, cmd, out, sizeof(out));
    CHECK(strstr(out, "dpd.state=on"), "dpd reload: %s", out);
    snprintf(cmd, sizeof(cmd), "dpd sideways");
    fd_ctl_exec(st, cmd, out, sizeof(out));
    CHECK(!strncmp(out, "error", 5), "bad argument: %s", out);

    /* a bad file keeps the tables of before */
    CHECK(fd_dpd_load(st, bad, err, sizeof(err)) < 0, "bad file");
    CHECK(!strcmp(fd_dpd_state(st), "on"), "the old tables stay");
    CHECK(fd_dpd_load(st, "", err, sizeof(err)) == 0 &&
          !strcmp(fd_dpd_state(st), "off"), "empty path: off");
    snprintf(cmd, sizeof(cmd), "dpd reload");
    fd_ctl_exec(st, cmd, out, sizeof(out));
    CHECK(!strncmp(out, "error", 5), "reload without a file: %s", out);
    free(st->dpd);
    free(st);
}

static void test_config(const char *good, const char *bad)
{
    struct fd_config c;
    char err[240];

    fd_config_defaults(&c);
    snprintf(c.callsign, sizeof(c.callsign), "N0CALL"); /* signs */
    CHECK(c.tx_dpd[0] == 0, "off by default");
    CHECK(fd_config_set(&c, "radio", "tx_dpd", good, err, sizeof(err)) == 0,
          "set: %s", err);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0, "good file: %s", err);
    fd_config_defaults(&c);
    snprintf(c.callsign, sizeof(c.callsign), "N0CALL"); /* signs */
    fd_config_set(&c, "radio", "tx_dpd", bad, err, sizeof(err));
    CHECK(fd_config_finish(&c, err, sizeof(err)) == -1 &&
          strstr(err, "tx_dpd"), "bad file: %s", err);
    fd_config_defaults(&c);
    snprintf(c.callsign, sizeof(c.callsign), "N0CALL"); /* signs */
    fd_config_set(&c, "radio", "tx_dpd", "/nonexistent/x.dpd", err,
                  sizeof(err));
    CHECK(fd_config_finish(&c, err, sizeof(err)) == -1, "missing file");
}

int main(void)
{
    char dir[] = "/tmp/fart-dpd.XXXXXX", good[64], bad[64];

    if (!mkdtemp(dir))
        return 1;
    snprintf(good, sizeof(good), "%s/good.dpd", dir);
    snprintf(bad, sizeof(bad), "%s/bad.dpd", dir);
    write_file(good, table);
    write_file(bad, "fart-dpd 1\nlevel 1 bins 2 max 1 lim 1.5\n0 0 0\n");
    fd_log_level = FD_LOG_ERROR;

    test_station(good, bad);
    test_config(good, bad);

    unlink(good);
    unlink(bad);
    rmdir(dir);
    if (failures) {
        printf("%d failures\n", failures);
        return 1;
    }
    printf("PASS\n");
    return 0;
}
