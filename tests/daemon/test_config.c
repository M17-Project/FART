/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fartd configuration parser: sample files, overrides, error messages. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "backend.h"
#include "config.h"
#include "log.h"
#include "station.h"

static int failures;

#define CHECK(cond) do { \
        if (!(cond)) { \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            failures++; \
        } \
    } while (0)

/* A stand-in for the RF path helper: it answers "level" with the gains
 * it "applied". With FIXED it ignores the request and keeps its own. */
#define HELPER(fixed) \
    "echo ready; M=-37.5; D=-9; while read a b c d; do case $a in " \
    "level) [ " #fixed " = 1 ] || { M=$c; D=$d; }; " \
    "echo \"ok pa=$b mix=$M dac=$D\";; " \
    "status) echo \"ok mode=0x00 tx=0 pa=0 mix=$M dac=$D\";; " \
    "*) echo ok;; esac; done"

/* The level name comes from the gains that the radio reports, and a
 * radio that does not take the level of the table is an error. */
static void test_txpower(void)
{
    static struct fd_station st;
    struct fd_txlevel lv[FD_TXLEVELS_MAX];
    char err[200];

    /* P = 5 + (mixer + 7.5) + DAC + 20 log10(level) - loss of the path
     * through the disabled PA */
    CHECK(fabs(fd_txpower_estimate_dbm(-7.5, -9, 0.5, 0) - (-10.02)) < 0.01);
    CHECK(fabs(fd_txpower_estimate_dbm(-37.5, -9, 0.5, 0) - (-40.02)) < 0.01);
    CHECK(fabs(fd_txpower_estimate_dbm(-7.5, 0, 1.0, 0) - 5.0) < 0.01);
    CHECK(fabs(fd_txpower_estimate_dbm(-7.5, -9, 0.5, 53) - (-63.02)) < 0.01);
    CHECK(fd_txpower_parse("est:0:-7.5:-9:no, 20:1:-37.5:-9:no", 0.5, 0, lv) == 2);
    CHECK(!strcmp(lv[0].name, "-10dBm*") && !strcmp(lv[1].name, "100mW*"));
    /* the loss applies to the estimate of the PA-off level only */
    CHECK(fd_txpower_parse("est:0:-7.5:-9:no, 20:1:-37.5:-9:no", 0.5, 53, lv) == 2);
    CHECK(!strcmp(lv[0].name, "-63dBm*") && !strcmp(lv[1].name, "100mW*"));

    /* the helper applies the level: the name is the one of the table */
    memset(&st, 0, sizeof(st));
    fd_config_defaults(&st.cfg);
    st.cfg.tx_level = 0.5;
    st.cfg.att1_db = st.cfg.att2_db = -1;
    snprintf(st.cfg.txpower_levels, sizeof(st.cfg.txpower_levels),
             "est:0:-7.5:-9:no, est:0:-17.5:-6:no");
    st.radio_ctl = fart_radio_ctl_cmd_open(HELPER(0), 3000);
    CHECK(st.radio_ctl != NULL);
    if (st.radio_ctl) {
        CHECK(fd_txpower_init(&st, err, sizeof(err)) == 0);
        CHECK(st.ntxlevel == 2 && st.txidx == 0 && st.tx_gain_readback);
        CHECK(st.tx_mixer_db == -7.5 && st.tx_dac_db == -9);
        CHECK(!strcmp(st.txlevel[0].name, "-10dBm*"));
        CHECK(fd_txpower_next(&st, err, sizeof(err)) == 0);
        CHECK(st.txidx == 1 && st.tx_mixer_db == -17.5 && st.tx_dac_db == -6);
        CHECK(!strcmp(st.txlevel[1].name, "-17dBm*"));
        st.radio_ctl->ops->close(st.radio_ctl);
    }

    /* the helper keeps -37.5 dB: the level is refused, not shown */
    memset(&st, 0, sizeof(st));
    fd_config_defaults(&st.cfg);
    st.cfg.tx_level = 0.5;
    st.cfg.att1_db = st.cfg.att2_db = -1;
    snprintf(st.cfg.txpower_levels, sizeof(st.cfg.txpower_levels),
             "est:0:-7.5:-9:no");
    st.radio_ctl = fart_radio_ctl_cmd_open(HELPER(1), 3000);
    CHECK(st.radio_ctl != NULL);
    if (st.radio_ctl) {
        CHECK(fd_txpower_init(&st, err, sizeof(err)) == -1);
        CHECK(strstr(err, "-37.5") != NULL);
        st.radio_ctl->ops->close(st.radio_ctl);
    }

    /* no table: one level from the gains that the helper has */
    memset(&st, 0, sizeof(st));
    fd_config_defaults(&st.cfg);
    st.cfg.tx_level = 0.5;
    st.cfg.att1_db = st.cfg.att2_db = -1;
    st.radio_ctl = fart_radio_ctl_cmd_open(HELPER(1), 3000);
    CHECK(st.radio_ctl != NULL);
    if (st.radio_ctl) {
        CHECK(fd_txpower_init(&st, err, sizeof(err)) == 0);
        CHECK(st.ntxlevel == 1 && st.tx_mixer_db == -37.5);
        CHECK(!strcmp(st.txlevel[0].name, "-40dBm*"));
        /* with the loss of the PA-off path of the board */
        st.cfg.pa_off_loss_db = 53;
        st.ntxlevel = 0;
        CHECK(fd_txpower_init(&st, err, sizeof(err)) == 0);
        CHECK(!strcmp(st.txlevel[0].name, "-93dBm*"));
        st.radio_ctl->ops->close(st.radio_ctl);
    }

    /* the temperature limit has a default */
    fd_config_defaults(&st.cfg);
    CHECK(st.cfg.max_cpu_temp_c == 85.0);
}

/* [txpower] index = last: the level chosen last comes back at the start,
 * but never above what the configuration of this start allows. */
static void test_txlevel_last(void)
{
    static struct fd_station st;
    struct fd_config c;
    struct fd_txlevel lv[FD_TXLEVELS_MAX];
    char err[256], why[200], name[32], path[256], text[300];
    const char *table = "est:0:-7.5:-9:no, est:0:-7.5:0:no, "
                        "20:1:-23.5:-9:yes, 30:1:-17.5:-6:yes, "
                        "33:1:-11.5:-9:yes, 34.8:1:-9.5:-9:yes";
    bool lim;
    double dbm;
    int idx;
    FILE *f;

    fd_config_defaults(&c);
    c.pa_allow = true;
    CHECK(fd_txpower_parse(table, 0.5, 53, lv) == 6);
    CHECK(!strcmp(lv[4].name, "2W") && !strcmp(lv[5].name, "3W"));
    /* the stored level is allowed: it is the start level */
    CHECK(fd_txpower_pick_start(lv, 6, &c, 4, "2W", 33, why, sizeof(why),
                                &lim) == 4 && !lim);
    /* 3 W is above pa_max_drive_db (-20.5 dB): 2 W, and the log says why */
    CHECK(fd_txpower_pick_start(lv, 6, &c, 5, "3W", 34.8, why, sizeof(why),
                                &lim) == 4 && lim);
    CHECK(strstr(why, "3W") && strstr(why, "pa_max_drive_db") &&
          strstr(why, "2W instead"));
    /* the PA lock closed: the highest level without the PA */
    c.pa_allow = false;
    CHECK(fd_txpower_pick_start(lv, 6, &c, 4, "2W", 33, why, sizeof(why),
                                &lim) == 1 && lim);
    CHECK(strstr(why, "pa_allow") != NULL);
    c.pa_allow = true;
    /* nothing stored: level 0 */
    CHECK(fd_txpower_pick_start(lv, 6, &c, -1, "", NAN, why, sizeof(why),
                                &lim) == 0 && !lim);
    /* by name when the index moved, by the power when the name is gone */
    CHECK(fd_txpower_pick_start(lv, 6, &c, 1, "1W", 30, why, sizeof(why),
                                &lim) == 3 && !lim);
    CHECK(fd_txpower_pick_start(lv, 6, &c, 2, "500mW", 27, why, sizeof(why),
                                &lim) == 2 && lim);
    CHECK(strstr(why, "not in the level table") != NULL);
    /* below every allowed level: the lowest one */
    CHECK(fd_txpower_pick_start(lv, 6, &c, -1, "", -90, why, sizeof(why),
                                &lim) == 0 && lim);
    /* only PA levels, PA not allowed: none */
    CHECK(fd_txpower_parse("20:1:-23.5:-9:yes", 0.5, 53, lv) == 1);
    c.pa_allow = false;
    CHECK(fd_txpower_pick_start(lv, 1, &c, 0, "100mW", 20, NULL, 0,
                                NULL) == -1);

    /* the key: a number or last; last needs level_file */
    fd_config_defaults(&c);
    snprintf(c.callsign, sizeof(c.callsign), "N0CALL"); /* signs */
    snprintf(c.txpower_levels, sizeof(c.txpower_levels), "%s", table);
    c.pa_off_loss_db = 53;
    CHECK(fd_config_set(&c, "txpower", "index", "last", err,
                        sizeof(err)) == 0 && c.txpower_last);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == -1);
    CHECK(strstr(err, "level_file") != NULL);
    CHECK(fd_config_set(&c, "txpower", "level_file", "/tmp/x", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    /* a later "index = N" (radio.ini, a tool) switches it off */
    CHECK(fd_config_set(&c, "txpower", "index", "1", err, sizeof(err)) == 0);
    CHECK(!c.txpower_last && c.txpower_index == 1);
    CHECK(fd_config_set(&c, "txpower", "index", "high", err,
                        sizeof(err)) == -1);
    CHECK(strstr(err, "last") != NULL);

    /* the file: written whole, read back */
    snprintf(path, sizeof(path), "test-txlevel-%d.txt", (int)getpid());
    unlink(path);
    CHECK(fd_level_file_read(path, &idx, name, sizeof(name), &dbm) == -1);
    CHECK(fd_txpower_parse(table, 0.5, 53, lv) == 6);
    CHECK(fd_level_file_write(path, 4, &lv[4]) == 0);
    CHECK(fd_level_file_read(path, &idx, name, sizeof(name), &dbm) == 0);
    CHECK(idx == 4 && !strcmp(name, "2W") && fabs(dbm - 33) < 1e-9);
    f = fopen(path, "w");
    if (f) {
        fputs("# garbage\nindex=x\n", f);
        fclose(f);
    }
    CHECK(fd_level_file_read(path, &idx, name, sizeof(name), &dbm) == -1);

    /* the station: start on the stored level, store the choice */
    memset(&st, 0, sizeof(st));
    fd_config_defaults(&st.cfg);
    st.cfg.tx_level = 0.5;
    st.cfg.att1_db = st.cfg.att2_db = -1;
    st.cfg.pa_off_loss_db = 53;
    st.cfg.pa_allow = true;
    st.cfg.txpower_last = true;
    snprintf(st.cfg.level_file, sizeof(st.cfg.level_file), "%s", path);
    snprintf(st.cfg.txpower_levels, sizeof(st.cfg.txpower_levels), "%s",
             table);
    CHECK(fd_level_file_write(path, 3, &lv[3]) == 0);
    st.radio_ctl = fart_radio_ctl_cmd_open(HELPER(0), 3000);
    CHECK(st.radio_ctl != NULL);
    if (st.radio_ctl) {
        CHECK(fd_txpower_init(&st, err, sizeof(err)) == 0);
        CHECK(st.txidx == 3 && !strcmp(st.txstart_source, "stored"));
        /* the start itself writes nothing; a choice does */
        CHECK(fd_txpower_set(&st, 4, err, sizeof(err)) == 0);
        CHECK(fd_level_file_read(path, &idx, name, sizeof(name), &dbm) == 0 &&
              idx == 3);
        fd_txlevel_store(&st);
        CHECK(fd_level_file_read(path, &idx, name, sizeof(name), &dbm) == 0 &&
              idx == 4 && !strcmp(name, "2W"));
        /* a new start with the PA lock closed: b+9, the file keeps 2 W */
        st.cfg.pa_allow = false;
        CHECK(fd_txpower_init(&st, err, sizeof(err)) == 0);
        CHECK(st.txidx == 1 && !strcmp(st.txstart_source, "limited"));
        CHECK(fd_level_file_read(path, &idx, name, sizeof(name), &dbm) == 0 &&
              idx == 4);
        /* a numeric index neither reads nor writes the file */
        st.cfg.pa_allow = true;
        st.cfg.txpower_last = false;
        st.cfg.txpower_index = 2;
        CHECK(fd_txpower_init(&st, err, sizeof(err)) == 0);
        CHECK(st.txidx == 2 && !strcmp(st.txstart_source, "config"));
        fd_txlevel_store(&st);
        CHECK(fd_level_file_read(path, &idx, name, sizeof(name), &dbm) == 0 &&
              idx == 4);
        st.radio_ctl->ops->close(st.radio_ctl);
    }
    snprintf(text, sizeof(text), "%s.tmp", path);
    CHECK(access(text, F_OK) != 0);
    unlink(path);
}

static void write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");

    CHECK(f != NULL);
    if (f) {
        fputs(text, f);
        fclose(f);
    }
}

/* "include = PATH": values in order, relative paths, optional files,
 * the section after the line, errors. */
static void test_include(void)
{
    struct fd_config c;
    char err[256] = "", dir[] = "/tmp/fart-test-include-XXXXXX", p[300];

    CHECK(mkdtemp(dir) != NULL);
    snprintf(p, sizeof(p), "%s/radio.ini", dir);
    write_file(p, "# written by a UI\n[radio]\ncenter_hz = 435000000\n"
                  "freq_corr_hz = -350\n[phy]\nprofile = 2\n");
    snprintf(p, sizeof(p), "%s/main.ini", dir);
    write_file(p, "[station]\nname = x\n[radio]\ncenter_hz = 438100000\n"
                  "freq_corr_hz = 12\n[phy]\nprofile = 1\n"
                  "include = radio.ini\nlow_if_hz = 0\n"
                  "include = -missing.ini\n");
    fd_config_defaults(&c);
    CHECK(fd_config_load(&c, p, err, sizeof(err)) == 0);
    if (err[0])
        fprintf(stderr, "%s\n", err);
    CHECK(c.center_hz == 435000000.0 && c.freq_corr_hz == -350.0);
    CHECK(c.profile == 2);
    /* the line after the include is in the section of the main file
     * ([phy]), not in the last section of the included one */
    CHECK(c.low_if_hz == 0.0);
    CHECK(c.capture_db == 0.0);  /* capture is off by default */
    /* a later line replaces the included value */
    write_file(p, "[station]\nname = x\ninclude = radio.ini\n[phy]\n"
                  "profile = 3\n");
    fd_config_defaults(&c);
    CHECK(fd_config_load(&c, p, err, sizeof(err)) == 0);
    CHECK(c.profile == 3 && c.center_hz == 435000000.0);
    /* a missing file without "-" is an error with its name */
    write_file(p, "[station]\ninclude = nothere.ini\n");
    fd_config_defaults(&c);
    CHECK(fd_config_load(&c, p, err, sizeof(err)) == -1);
    CHECK(strstr(err, "nothere.ini") != NULL);
    /* an error inside the included file names that file */
    snprintf(p, sizeof(p), "%s/bad.ini", dir);
    write_file(p, "[radio]\nnokey = 1\n");
    snprintf(p, sizeof(p), "%s/main.ini", dir);
    write_file(p, "include = bad.ini\n");
    fd_config_defaults(&c);
    CHECK(fd_config_load(&c, p, err, sizeof(err)) == -1);
    CHECK(strstr(err, "bad.ini:2") != NULL);
    /* a loop ends at the depth limit */
    write_file(p, "include = main.ini\n");
    fd_config_defaults(&c);
    CHECK(fd_config_load(&c, p, err, sizeof(err)) == -1);
    CHECK(strstr(err, "nested") != NULL);
    snprintf(p, sizeof(p), "rm -rf %s", dir);
    CHECK(system(p) == 0);
}

/* [radio] backend names an entry of the table of the backends, and the
 * keys of the simulated medium need that backend. */
static void test_backend(void)
{
    struct fd_config c;
    char err[256] = "";

    CHECK(fd_backend_find("virtual") == &fd_backend_virtual &&
          (fd_backend_flags("virtual") & FD_BACKEND_MEDIUM));
    CHECK(fd_backend_find("nothere") == NULL &&
          fd_backend_flags("nothere") == 0);
    fd_config_defaults(&c);
    c.auth_sign = false;
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    fd_config_defaults(&c);
    CHECK(fd_config_set(&c, "radio", "backend", "nothere", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == -1 &&
          strstr(err, "\"nothere\"") && strstr(err, "virtual"));
#ifdef FART_HAVE_ALSA
    CHECK(fd_backend_find("alsa") == &fd_backend_alsa &&
          (fd_backend_flags("alsa") & FD_BACKEND_RECOVER) &&
          !(fd_backend_flags("alsa") & FD_BACKEND_MEDIUM));
    fd_config_defaults(&c);
    c.auth_sign = false;
    CHECK(fd_config_set(&c, "radio", "backend", "alsa", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, "radio", "sim_helper", "yes", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == -1 &&
          strstr(err, "sim_helper"));
#endif
}

/* tx_dc_lo_steps: at least four periods of the tone of the RX DC in the
 * 256 samples of the shortest estimate at 250 kS/s. */
static void test_tx_dc_lo_steps(void)
{
    struct fd_config c;
    char err[256] = "";

    fd_config_defaults(&c);
    c.auth_sign = false;
    CHECK(fd_config_set(&c, "radio", "tx_dc_lo_steps", "127", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == -1 &&
          strstr(err, "128..8192"));
    fd_config_defaults(&c);
    c.auth_sign = false;
    CHECK(fd_config_set(&c, "radio", "tx_dc_lo_steps", "128", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    /* tx_dc_every = 0 turns the online TX DC calibration off */
    fd_config_defaults(&c);
    c.auth_sign = false;
    CHECK(fd_config_set(&c, "radio", "tx_dc_every", "0", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0 && c.tx_dc_every == 0);
}

/* PA levels above the drive limit are refused unless the limit is
 * raised; the helper gets the limit with --pa-allow. */
static void test_pa_drive(void)
{
    struct fd_config c;
    struct fd_txlevel lv[FD_TXLEVELS_MAX];
    char err[256], cmd[600];

    fd_config_defaults(&c);
    CHECK(c.pa_max_drive_db == -20.5);
    CHECK(fd_txpower_parse("est:0:-7.5:-9:no, 33.4:1:-11.5:-9:yes, "
                           "34:1:-13.5:-6:yes, 34.6:1:-9.5:-9:yes", 0.5, 53,
                           lv) == 4);
    CHECK(fd_txpower_allowed(&lv[0], &c));
    CHECK(!fd_txpower_allowed(&lv[1], &c));        /* pa_allow = no */
    c.pa_allow = true;
    CHECK(fd_txpower_allowed(&lv[1], &c));         /* -20.5 dB */
    CHECK(!fd_txpower_allowed(&lv[2], &c));        /* -19.5 dB */
    CHECK(strstr(fd_txpower_refusal(&lv[2], &c), "pa_max_drive_db"));
    c.pa_max_drive_db = -18.5;
    CHECK(fd_txpower_allowed(&lv[2], &c) && fd_txpower_allowed(&lv[3], &c));
    /* the start level is checked too */
    fd_config_defaults(&c);
    snprintf(c.callsign, sizeof(c.callsign), "N0CALL"); /* signs */
    snprintf(c.txpower_levels, sizeof(c.txpower_levels),
             "est:0:-7.5:-9:no, 34:1:-13.5:-6:yes");
    c.txpower_index = 1;
    c.pa_allow = true;
    CHECK(fd_config_finish(&c, err, sizeof(err)) == -1);
    CHECK(strstr(err, "pa_max_drive_db") != NULL);
    CHECK(fd_config_set(&c, "txpower", "pa_max_drive_db", "-19.5", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    /* twelve levels fit */
    CHECK(fd_txpower_parse("est:0:-7.5:-9:no, est:0:-7.5:-6:no, "
                           "est:0:-7.5:-3:no, est:0:-7.5:0:no, "
                           "16.5:1:-27.5:-9:no, 20.5:1:-23.5:-9:no, "
                           "26.5:1:-17.5:-9:no, 30.5:1:-13.5:-9:no, "
                           "33.4:1:-11.5:-9:no, 34:1:-13.5:-6:no, "
                           "34.6:1:-9.5:-9:no, est:0:-9.5:-9:no", 0.5, 53,
                           lv) == 12);

    /* "%f" (LO) and "%b" (span of the profile around the LO) */
    fd_config_defaults(&c);
    c.center_hz = 438100000;
    c.freq_corr_hz = -350;
    c.profile = 1;
    snprintf(c.ctl_cmd, sizeof(c.ctl_cmd), "h --freq %%f --tx-bw-hz %%b x");
    CHECK(fd_ctl_cmd_expand(&c, cmd, sizeof(cmd)) == 0);
    CHECK(!strcmp(cmd, "h --freq 438099650 --tx-bw-hz 21484 x"));
    c.profile = 7;
    c.low_if_hz = 15625;
    c.pa_allow = true;
    CHECK(fd_ctl_cmd_expand(&c, cmd, sizeof(cmd)) == 0);
    CHECK(!strcmp(cmd, "h --freq 438084025 --tx-bw-hz 141540 x --pa-allow "
                       "--pa-max-drive -20.5"));
    CHECK(fd_ctl_cmd_expand(&c, cmd, 20) == -1);
}

/* Frequency change at run time: the helper gets "freq LO"; a refusal
 * leaves the configuration as it was. */
static void test_freq(void)
{
    static struct fd_station st;
    char err[200];

    memset(&st, 0, sizeof(st));
    fd_config_defaults(&st.cfg);
    st.cfg.center_hz = 438100000;
    st.radio_ctl = fart_radio_ctl_cmd_open(
        "echo ready; while read a b; do case $a in "
        "freq) if [ $b -gt 440000000 ]; then echo 'err outside the transmit "
        "range'; else echo \"ok hz=$b\"; fi;; *) echo ok;; esac; done", 3000);
    CHECK(st.radio_ctl != NULL);
    if (!st.radio_ctl)
        return;
    CHECK(fd_freq_set(&st, 438100000, -400, err, sizeof(err)) == 0);
    CHECK(st.cfg.freq_corr_hz == -400 && st.cfg.center_hz == 438100000);
    CHECK(fd_freq_set(&st, 438100000, -400, err, sizeof(err)) == 0);
    CHECK(fd_freq_set(&st, 435000000, -400, err, sizeof(err)) == 0);
    CHECK(st.cfg.center_hz == 435000000);
    CHECK(fd_freq_set(&st, 445000000, 0, err, sizeof(err)) == -1);
    CHECK(strstr(err, "transmit range") != NULL);
    CHECK(st.cfg.center_hz == 435000000 && st.cfg.freq_corr_hz == -400);
    st.burst_active = true;
    CHECK(fd_freq_set(&st, 436000000, 0, err, sizeof(err)) == FD_BUSY);
    st.burst_active = false;
    st.radio_ctl->ops->close(st.radio_ctl);
}

/* The node address at the start, its file, and ipv4 = auto. */
static void test_node_address(void)
{
    struct fd_config c;
    char err[160], path[] = "/tmp/fart-test-addr.XXXXXX";
    fart_addr_t addr = 0;
    bool automatic = false;
    const char *source = "";
    int fd = mkstemp(path);

    CHECK(fd >= 0);
    close(fd);
    unlink(path);
    fd_config_defaults(&c);
    CHECK(c.address == FART_ADDR_NONE && c.seed == 0 && !c.ipv4_auto);
    /* no callsign: a random address from the seed, the same for the
     * same seed */
    c.seed = 5;
    fd_addr_start(&c, &addr, &automatic, &source);
    CHECK(addr != FART_ADDR_NONE && addr != FART_ADDR_BROADCAST && automatic &&
          !strcmp(source, "random"));
    {
        fart_addr_t again;

        fd_addr_start(&c, &again, &automatic, &source);
        CHECK(again == addr);
        c.seed = 6;
        fd_addr_start(&c, &again, &automatic, &source);
        CHECK(again != addr);
    }
    /* with a callsign: its hash */
    CHECK(fd_config_set(&c, "station", "callsign", "N0CALL", err,
                        sizeof(err)) == 0);
    fd_addr_start(&c, &addr, &automatic, &source);
    CHECK(addr == 0x16FD && automatic && !strcmp(source, "callsign"));
    /* a stored address wins, but only for this callsign */
    CHECK(fd_config_set(&c, "station", "address_file", path, err,
                        sizeof(err)) == 0);
    fd_addr_start(&c, &addr, &automatic, &source);
    CHECK(addr == 0x16FD);                       /* no file yet */
    CHECK(fd_addr_file_write(path, "N0CALL", 0x1234) == 0);
    CHECK(fd_addr_file_read(path, "n0call", &addr) == 0 && addr == 0x1234);
    fd_addr_start(&c, &addr, &automatic, &source);
    CHECK(addr == 0x1234 && automatic && !strcmp(source, "stored"));
    /* a hotspot takes the address of its callsign, the file stays */
    c.role = FART_MAC_ROLE_HOTSPOT;
    fd_addr_start(&c, &addr, &automatic, &source);
    CHECK(addr == 0x16FD && !automatic && !strcmp(source, "callsign"));
    CHECK(fd_addr_file_read(path, "N0CALL", &addr) == 0 && addr == 0x1234);
    c.role = FART_MAC_ROLE_PEER;
    CHECK(fd_addr_file_read(path, "N1CALL", &addr) == -1);
    CHECK(fd_config_set(&c, "station", "callsign", "N1CALL", err,
                        sizeof(err)) == 0);
    fd_addr_start(&c, &addr, &automatic, &source);
    CHECK(addr == 0x2B6A && !strcmp(source, "callsign"));
    /* a configured address wins over everything and is fixed */
    CHECK(fd_addr_file_write(path, "N1CALL", 0x1234) == 0);
    CHECK(fd_config_set(&c, "station", "address", "0x0042", err,
                        sizeof(err)) == 0);
    fd_addr_start(&c, &addr, &automatic, &source);
    CHECK(addr == 0x42 && !automatic && !strcmp(source, "config"));
    /* removing the file; a broken file is no address */
    CHECK(fd_addr_file_write(path, "N1CALL", FART_ADDR_NONE) == 0);
    CHECK(fd_addr_file_read(path, "N1CALL", &addr) == -1);
    CHECK(fd_addr_file_write(path, "N1CALL", FART_ADDR_NONE) == 0);
    {
        FILE *f = fopen(path, "w");

        CHECK(f != NULL);
        if (f) {
            fputs("address=0xFFFF\ncallsign=N1CALL\n", f);
            fclose(f);
        }
        CHECK(fd_addr_file_read(path, "N1CALL", &addr) == -1);
        unlink(path);
    }
    CHECK(fd_addr_file_write("", "N1CALL", 0x1234) == 0); /* no file: nothing */

    /* ipv4 = auto: 10.73.H.L/16 */
    CHECK(fd_config_set(&c, "net", "ipv4", "auto", err, sizeof(err)) == 0);
    CHECK(c.ipv4_auto && c.ipv4[0] == 10 && c.ipv4[1] == 73 &&
          c.ipv4_prefix == 16);
    CHECK(fd_addr_ipv4(0x16FD) == 0x0A4916FDu);
    CHECK(fd_addr_ipv4(0x0001) == 0x0A490001u);
    CHECK(fd_config_set(&c, "net", "ipv4", "10.73.0.7/24", err,
                        sizeof(err)) == 0);
    CHECK(!c.ipv4_auto && c.ipv4_prefix == 24);
    /* a client that asks the hotspot for an address has none of its own */
    CHECK(fd_config_set(&c, "station", "role", "client", err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, "net", "ipv4", "auto", err, sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == -1);
}

/* The seed of the MAC keeps stations apart that differ in one input. */
static void test_mac_seed(void)
{
    /* seed 3 with name C and seed 4 with name D: the old mix XORed both
     * into one byte (3 ^ 'C' == 4 ^ 'D') and gave the two one UID */
    CHECK(fd_mac_seed(3, "C", "N0SOAK", 0x1550) !=
          fd_mac_seed(4, "D", "N0SOAK", 0x1550));
    CHECK(fd_mac_seed(1, "A", "N0CALL", 7) != fd_mac_seed(2, "B", "N0CALL", 7));
    /* the border between name and callsign counts */
    CHECK(fd_mac_seed(1, "AB", "C", 7) != fd_mac_seed(1, "A", "BC", 7));
    CHECK(fd_mac_seed(1, "A", "N0CALL", 7) != fd_mac_seed(1, "A", "N0CALL", 8));
    CHECK(fd_mac_seed(1, "A", "N0CALL", 7) != fd_mac_seed(0x101, "A", "N0CALL", 7));
    /* repeatable */
    CHECK(fd_mac_seed(5, "A", "N0CALL", 7) == fd_mac_seed(5, "A", "N0CALL", 7));
}

/* config_keys.def: the documented default of every key is the default
 * that fartd starts with. Setting it on a fresh configuration is accepted
 * and changes nothing. "-" marks a key without one default value. */
static void test_key_defaults(void)
{
    static const struct {
        const char *section, *name, *def;
    } k[] = {
#define SECTION(sec, doc)
#define DIRECTIVE(name, values, doc)
#define KEY(sec, nm, ty, field, def, values, unit, doc) { sec, nm, def },
#define KEYS(sec, nm, def, values, unit, doc) { sec, nm, def },
#include "config_keys.def"
#undef SECTION
#undef DIRECTIVE
#undef KEY
#undef KEYS
    };
    static struct fd_config c, ref;
    char err[256];

    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        if (!strcmp(k[i].def, "-"))
            continue;
        fd_config_defaults(&ref);
        fd_config_defaults(&c);
        err[0] = '\0';
        if (fd_config_set(&c, k[i].section, k[i].name, k[i].def, err,
                          sizeof(err)) != 0) {
            fprintf(stderr, "FAIL: [%s] %s: the default '%s' of "
                    "config_keys.def is refused: %s\n", k[i].section,
                    k[i].name, k[i].def, err);
            failures++;
        } else if (memcmp(&c, &ref, sizeof(c)) != 0) {
            fprintf(stderr, "FAIL: [%s] %s: the default '%s' of "
                    "config_keys.def is not the built-in default\n",
                    k[i].section, k[i].name, k[i].def);
            failures++;
        }
    }
}

/* The keys of the roles: [hotspot] open and dns, [client] network. */
static void test_role_keys(void)
{
    struct fd_config c;
    char err[200];

    /* a hotspot is closed by default, whatever [auth] mode says */
    fd_config_defaults(&c);
    CHECK(!c.hotspot_open && c.net_want[0] == '\0');
    snprintf(c.callsign, sizeof(c.callsign), "N0CALL");
    CHECK(fd_config_set(&c, "station", "role", "hotspot", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_set(&c, "auth", "mode", "off", err, sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    CHECK(c.auth_mode == FART_MAC_AUTH_REQUIRE && c.known_keys[0]);
    /* open: [auth] mode decides, and require is an error */
    CHECK(fd_config_set(&c, "hotspot", "open", "yes", err, sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == -1);
    CHECK(strstr(err, "open") != NULL);
    CHECK(fd_config_set(&c, "auth", "mode", "off", err, sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    CHECK(c.auth_mode == FART_MAC_AUTH_OFF);
    /* open does not touch the policy of a peer or a client */
    fd_config_defaults(&c);
    snprintf(c.callsign, sizeof(c.callsign), "N0CALL");
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    CHECK(c.auth_mode == FART_MAC_AUTH_IF_KNOWN);

    /* dns: self, IPv4 and IPv6 addresses, limits */
    fd_config_defaults(&c);
    CHECK(fd_config_set(&c, "hotspot", "dns", "self, 44.1.1.1,2001:db8::53",
                        err, sizeof(err)) == 0);
    CHECK(c.dns4_n == 2 && c.dns6_n == 1);
    CHECK(c.dns4[0][0] == 0 && c.dns4[1][0] == 44 && c.dns4[1][3] == 1);
    CHECK(c.dns6[0][0] == 0x20 && c.dns6[0][15] == 0x53);
    CHECK(fd_config_set(&c, "hotspot", "dns", "1.1.1.1,1.0.0.1,9.9.9.9,8.8.8.8",
                        err, sizeof(err)) == -1);
    CHECK(fd_config_set(&c, "hotspot", "dns", "::1,::2,::3", err,
                        sizeof(err)) == -1);
    CHECK(fd_config_set(&c, "hotspot", "dns", "resolver", err,
                        sizeof(err)) == -1);
    CHECK(fd_config_set(&c, "hotspot", "dns", "0.0.0.0", err,
                        sizeof(err)) == -1);
    CHECK(c.dns4_n == 2 && c.dns6_n == 1); /* a refused value changes nothing */
    CHECK(fd_config_set(&c, "hotspot", "dns", "none", err, sizeof(err)) == 0);
    CHECK(c.dns4_n == 0 && c.dns6_n == 0);
    /* IPv4 servers need the IPv4 pool, IPv6 servers the IPv6 pool */
    snprintf(c.callsign, sizeof(c.callsign), "N0CALL");
    CHECK(fd_config_set(&c, "station", "role", "hotspot", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_set(&c, "net", "ipv4", "10.73.0.1/24", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_set(&c, "hotspot", "dns", "self", err, sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == -1);
    CHECK(strstr(err, "ipv4_pool") != NULL);
    CHECK(fd_config_set(&c, "hotspot", "ipv4_pool", "10.73.0.10-10.73.0.99",
                        err, sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, "hotspot", "dns", "self,fd00:73::1", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == -1);
    CHECK(strstr(err, "ipv6_pool") != NULL);

    /* network: any, a name, and what a name may hold */
    fd_config_defaults(&c);
    CHECK(fd_config_set(&c, "client", "network", "FART-NET_1", err,
                        sizeof(err)) == 0);
    CHECK(!strcmp(c.net_want, "FART-NET_1"));
    /* no blank: the name goes into the answers of the control socket */
    CHECK(fd_config_set(&c, "client", "network", "FART NET-1", err,
                        sizeof(err)) == -1);
    CHECK(strstr(err, "blank") != NULL);
    CHECK(!strcmp(c.net_want, "FART-NET_1"));
    CHECK(fd_config_set(&c, "client", "network", "any", err, sizeof(err)) == 0);
    CHECK(c.net_want[0] == '\0');
    CHECK(fd_config_set(&c, "client", "network",
                        "123456789012345678901234567890123", err,
                        sizeof(err)) == -1);
    CHECK(fd_config_set(&c, "client", "network", "tab\there", err,
                        sizeof(err)) == -1);

    /* the default route of a backhaul: a prefix of length 0 */
    CHECK(fd_config_set(&c, "net", "peer", "0.0.0.0/0 0x1234", err,
                        sizeof(err)) == 0);
    CHECK(c.npeers == 1 && !c.peer[0].v6 && c.peer[0].len4 == 0 &&
          c.peer[0].addr == 0x1234);
    CHECK(fd_config_set(&c, "net", "peer", "::/0 0x1234", err,
                        sizeof(err)) == 0);
    CHECK(c.npeers == 2 && c.peer[1].v6 && c.peer[1].len6 == 0);
}

/* [uplink], [lan] ipv4 and [net] netfilter_cmd: the values and the
 * checks of fd_config_finish(). */
static void test_uplink_config(void)
{
    static struct fd_config c;
    char err[256];

    fd_config_defaults(&c);
    CHECK(!c.uplink_if[0] && !c.uplink_auto && c.uplink_forward);
    CHECK(c.uplink_ipv4 == FD_FWD_ROUTED && c.uplink_ipv6 == FD_FWD_ROUTED);
    CHECK(c.lan_ipv4 == FD_FWD_OFF && !strcmp(c.netfilter_cmd, "fart-uplink"));
    CHECK(fd_config_set(&c, "uplink", "ipv4", "nat", err, sizeof(err)) == 0 &&
          c.uplink_ipv4 == FD_FWD_NAT);
    CHECK(fd_config_set(&c, "uplink", "ipv4", "off", err, sizeof(err)) == 0 &&
          c.uplink_ipv4 == FD_FWD_OFF);
    CHECK(fd_config_set(&c, "uplink", "ipv4", "masquerade", err,
                        sizeof(err)) < 0);
    CHECK(fd_config_set(&c, "uplink", "ipv6", "nat", err, sizeof(err)) < 0);
    CHECK(fd_config_set(&c, "uplink", "ipv6", "off", err, sizeof(err)) == 0 &&
          c.uplink_ipv6 == FD_FWD_OFF);
    CHECK(fd_config_set(&c, "uplink", "interface", "auto", err,
                        sizeof(err)) == 0 && c.uplink_auto && !c.uplink_if[0]);
    CHECK(fd_config_set(&c, "uplink", "interface", "eth0", err,
                        sizeof(err)) == 0 && !c.uplink_auto &&
          !strcmp(c.uplink_if, "eth0"));
    CHECK(fd_config_set(&c, "uplink", "interface", "a-very-long-name0", err,
                        sizeof(err)) < 0);
    CHECK(fd_config_set(&c, "lan", "ipv4", "nat", err, sizeof(err)) == 0 &&
          c.lan_ipv4 == FD_FWD_NAT);
    CHECK(fd_config_set(&c, "lan", "ipv4", "routed", err, sizeof(err)) < 0);
    CHECK(c.lan_ula_subnet == 1);
    CHECK(fd_config_set(&c, "lan", "ula_subnet", "2", err, sizeof(err)) == 0 &&
          c.lan_ula_subnet == 2);
    /* "ipv4" is a key of three sections now */
    CHECK(fd_config_set(&c, NULL, "ipv4", "none", err, sizeof(err)) < 0);

    /* the checks */
    fd_config_defaults(&c);
    snprintf(c.callsign, sizeof(c.callsign), "N0CALL");
    CHECK(fd_config_set(&c, "uplink", "interface", "eth0", err, sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) < 0);      /* a peer */
    c.role = FART_MAC_ROLE_HOTSPOT;
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, "uplink", "interface", "radio0", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) < 0);      /* tun_name */
    CHECK(fd_config_set(&c, "uplink", "interface", "usb0", err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, "lan", "interface", "usb0", err, sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) < 0);      /* ipv6 routed */
    CHECK(fd_config_set(&c, "uplink", "ipv6", "off", err, sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, "uplink", "ipv4", "nat", err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, "net", "netfilter_cmd", "", err, sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) < 0);      /* NAT, no program */
    CHECK(fd_config_set(&c, "uplink", "ipv4", "routed", err, sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);     /* routed needs none */
    CHECK(fd_config_set(&c, "lan", "ipv4", "nat", err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, "net", "netfilter_cmd", "fart-uplink", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) < 0);      /* not a client */
    c.role = FART_MAC_ROLE_CLIENT;
    CHECK(fd_config_set(&c, "uplink", "interface", "none", err, sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    c.lan_ula_subnet = 0;
    CHECK(fd_config_finish(&c, err, sizeof(err)) < 0);  /* subnet 0: the station */
    c.lan_ula_subnet = 2;
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, "lan", "interface", "none", err, sizeof(err)) == 0 &&
          !c.lan_if[0]);
    CHECK(fd_config_finish(&c, err, sizeof(err)) < 0);      /* NAT, no lan */
    CHECK(fd_config_set(&c, "lan", "ipv4", "off", err, sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
}

/* [lan] interface: none or an interface name, as [uplink] interface. */
/* The example stations of configs/ have their own callsigns, so that they
 * can verify each other's keys and get their own ULA prefixes. */
static void test_node_callsigns(void)
{
    static const char *const files[][2] = {
        { "node-a", "N0CALL" }, { "node-b", "N1CALL" },
        { "node-c", "N2CALL" }, { "node-d", "N3CALL" },
        { "node-a-qam", "N0CALL" }, { "node-b-qam", "N1CALL" },
    };
    struct fd_config c;
    char err[256], path[512];

    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        fd_config_defaults(&c);
        snprintf(path, sizeof(path), SOURCE_DIR "/configs/%s.ini",
                 files[i][0]);
        CHECK(fd_config_load(&c, path, err, sizeof(err)) == 0);
        CHECK(!strcmp(c.callsign, files[i][1]));
    }
}

static void test_lan_interface(void)
{
    static struct fd_config c;
    char err[256];

    fd_config_defaults(&c);
    CHECK(!c.lan_if[0]);
    CHECK(fd_config_set(&c, "lan", "interface", "eth0", err, sizeof(err)) == 0 &&
          !strcmp(c.lan_if, "eth0"));
    CHECK(fd_config_set(&c, "lan", "interface", "none", err, sizeof(err)) == 0 &&
          !c.lan_if[0]);
    CHECK(fd_config_set(&c, "lan", "interface", "usb0", err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, "lan", "interface", "", err, sizeof(err)) < 0 &&
          !strcmp(c.lan_if, "usb0"));
    CHECK(fd_config_set(&c, "lan", "interface", "a-very-long-name0", err,
                        sizeof(err)) < 0);
    CHECK(fd_config_set(&c, "lan", "interface", "123456789012345", err,
                        sizeof(err)) == 0 && strlen(c.lan_if) == 15);
    CHECK(fd_config_set(&c, "lan", "interface", "a/b", err, sizeof(err)) < 0);
    CHECK(fd_config_set(&c, "lan", "interface", "a b", err, sizeof(err)) < 0);
}

int main(void)
{
    struct fd_config c;
    struct fd_traffic t;
    char err[256] = "";
    uint32_t ip;
    uint16_t a;

    test_key_defaults();
    test_include();
    test_backend();
    test_tx_dc_lo_steps();
    test_pa_drive();
    test_freq();
    test_node_address();
    test_mac_seed();
    test_role_keys();
    test_uplink_config();
    test_lan_interface();
    test_node_callsigns();
    fd_config_defaults(&c);
    CHECK(fd_config_load(&c, SOURCE_DIR "/configs/node-a.ini", err,
                         sizeof(err)) == 0);
    if (err[0])
        fprintf(stderr, "%s\n", err);
    CHECK(!strcmp(c.name, "A"));
    CHECK(!strcmp(c.callsign, "N0CALL"));
    CHECK(c.address == 1 && c.network_id == 0x4D17);
    CHECK(c.profile == 1 && c.cca_auto && c.cca_margin_db == 10.0);
    CHECK(c.ipv4[0] == 10 && c.ipv4[3] == 1 && c.ipv4_prefix == 24);
    CHECK(c.tun && c.configure_if && c.tx_enable && c.hello && c.eifs);
    CHECK(c.qos && c.rdg && !c.qos_agg_cap_ms && !c.qos_target_ms);
    CHECK(!c.ack_filter);
    CHECK(!c.traffic.on && c.npeers == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    CHECK(!strcmp(c.control, "fartd-A.ctl"));

    /* relay through the hotspot and COPE */
    CHECK(c.relay == FD_RELAY_OFF && !c.cope);
    CHECK(fd_config_set(&c, "mac", "relay", "auto", err, sizeof(err)) == 0);
    CHECK(c.relay == FD_RELAY_AUTO);
    CHECK(fd_config_set(&c, "mac", "relay", "all", err, sizeof(err)) == 0);
    CHECK(c.relay == FD_RELAY_ALL);
    CHECK(fd_config_set(&c, "mac", "relay", "off", err, sizeof(err)) == 0);
    CHECK(c.relay == FD_RELAY_OFF);
    CHECK(fd_config_set(&c, "mac", "relay", "sometimes", err,
                        sizeof(err)) == -1);
    CHECK(strstr(err, "relay") != NULL);
    CHECK(fd_config_set(&c, "mac", "cope", "yes", err, sizeof(err)) == 0);
    CHECK(c.cope);

    for (const char *n = "bcd"; *n; n++) {
        char path[256];
        snprintf(path, sizeof(path), SOURCE_DIR "/configs/node-%c.ini", *n);
        fd_config_defaults(&c);
        CHECK(fd_config_load(&c, path, err, sizeof(err)) == 0);
        CHECK(c.address == (uint16_t)(*n - 'a' + 1));
        CHECK(c.ipv4[3] == (uint8_t)(*n - 'a' + 1));
    }

    /* overrides, with and without the section */
    fd_config_defaults(&c);
    CHECK(fd_config_set(&c, NULL, "mac.rts_threshold", "256", err, sizeof(err)) == 0);
    CHECK(c.rts_threshold == 256);
    CHECK(fd_config_set(&c, NULL, "qos", "no", err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, "mac", "rdg", "no", err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, NULL, "qos_agg_cap_ms", "60", err, sizeof(err)) == 0);
    CHECK(!c.qos && !c.rdg && c.qos_agg_cap_ms == 60);
    CHECK(fd_config_set(&c, NULL, "ack_filter", "yes", err, sizeof(err)) == 0);
    CHECK(c.ack_filter);
    CHECK(fd_config_set(&c, NULL, "address", "auto", err, sizeof(err)) == 0);
    CHECK(c.address == FART_ADDR_NONE);
    CHECK(c.harq && !c.harq_ir); /* Chase combining on by default */
    CHECK(fd_config_set(&c, "phy", "harq", "no", err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, "phy", "harq_ir", "yes", err, sizeof(err)) == 0);
    CHECK(c.harq_ir && !c.harq);
    CHECK(fd_config_set(&c, NULL, "cca_threshold_dbfs", "-42.5", err, sizeof(err)) == 0);
    CHECK(!c.cca_auto && c.cca_threshold_dbfs == -42.5);
    CHECK(c.cca_min_busy_us < 0.0 && !c.cca_floor_min);
    CHECK(fd_config_set(&c, "phy", "cca_min_busy_us", "600", err, sizeof(err)) == 0);
    CHECK(c.cca_min_busy_us == 600.0);
    CHECK(fd_config_set(&c, NULL, "cca_min_busy_us", "auto", err, sizeof(err)) == 0);
    CHECK(c.cca_min_busy_us < 0.0);
    CHECK(fd_config_set(&c, NULL, "cca_min_busy_us", "-1", err, sizeof(err)) < 0);
    CHECK(fd_config_set(&c, NULL, "phy.capture_db", "3", err, sizeof(err)) == 0);
    CHECK(c.capture_db == 3.0);
    CHECK(fd_config_set(&c, NULL, "capture_db", "x", err, sizeof(err)) < 0);
    CHECK(fd_config_set(&c, NULL, "cca_noise_floor", "min", err, sizeof(err)) == 0);
    CHECK(c.cca_floor_min);
    CHECK(fd_config_set(&c, NULL, "cca_noise_floor", "median", err, sizeof(err)) < 0);
    CHECK(fd_config_set(&c, "net", "peer", "10.73.0.9 0x0009", err, sizeof(err)) == 0);
    CHECK(c.npeers == 1 && c.peer[0].ipv4 == 0x0a490009u && c.peer[0].addr == 9);
    CHECK(fd_config_set(&c, "net", "peer", "2001:db8::/32 0x0009", err, sizeof(err)) == 0);
    CHECK(c.npeers == 2 && c.peer[1].v6 && c.peer[1].len6 == 32 &&
          c.peer[1].ipv6[1] == 0x01 && c.peer[1].addr == 9);
    CHECK(fd_config_set(&c, "net", "peer", "fd00::7 0x0007", err, sizeof(err)) == 0);
    CHECK(c.npeers == 3 && c.peer[2].v6 && c.peer[2].len6 == 128);
    CHECK(fd_config_set(&c, "net", "peer", "fd00::7/129 0x0007", err, sizeof(err)) < 0);
    /* an IPv4 prefix behind a node; the host bits are cleared */
    CHECK(c.peer[0].len4 == 32);
    CHECK(fd_config_set(&c, "net", "peer", "10.73.2.7/24 0x0002", err, sizeof(err)) == 0);
    CHECK(c.npeers == 4 && !c.peer[3].v6 && c.peer[3].ipv4 == 0x0a490200u &&
          c.peer[3].len4 == 24 && c.peer[3].addr == 2);
    CHECK(fd_config_set(&c, "net", "peer", "10.73.2.0/33 0x0002", err, sizeof(err)) < 0);
    c.npeers = 3;
    CHECK(fd_config_set(&c, "net", "peer", "fd00::7 broadcast", err, sizeof(err)) < 0);
    /* IPv6: on by default with the link-local address only */
    CHECK(c.ipv6_mode == FD_IPV6_ON && !c.ipv6_has_prefix);
    CHECK(fd_config_set(&c, "net", "ipv6", "fd00:73::/64", err, sizeof(err)) == 0);
    CHECK(c.ipv6_has_prefix && c.ipv6_prefix[0] == 0xfd && c.ipv6_prefix[3] == 0x73);
    CHECK(fd_config_set(&c, "net", "ipv6", "fd00:73::/48", err, sizeof(err)) < 0);
    CHECK(fd_config_set(&c, "net", "ipv6", "fe80::/64", err, sizeof(err)) < 0);
    CHECK(fd_config_set(&c, "net", "ipv6", "ff02::/64", err, sizeof(err)) < 0);
    CHECK(fd_config_set(&c, "net", "ipv6", "off", err, sizeof(err)) == 0);
    CHECK(c.ipv6_mode == FD_IPV6_OFF && !c.ipv6_has_prefix);
    CHECK(fd_config_set(&c, "net", "ipv6", "auto", err, sizeof(err)) == 0);
    CHECK(c.ipv6_mode == FD_IPV6_ON);
    /* the unique local prefix of the callsign and the wired network */
    CHECK(c.ula && c.nd_filter && !c.lan_if[0] && c.lan_forward);
    CHECK(c.lan_ra_interval_s == 30 && c.lan_default == FD_LAN_DEFAULT_AUTO);
    CHECK(fd_config_set(&c, "net", "ula", "no", err, sizeof(err)) == 0 && !c.ula);
    CHECK(fd_config_set(&c, "net", "ula", "yes", err, sizeof(err)) == 0 && c.ula);
    CHECK(fd_config_set(&c, "lan", "interface", "usb0", err, sizeof(err)) == 0);
    CHECK(!strcmp(c.lan_if, "usb0"));
    CHECK(fd_config_set(&c, "lan", "prefix", "2001:db8:1:2::/64", err,
                        sizeof(err)) == 0);
    CHECK(c.lan_has_prefix && c.lan_prefix[0] == 0x20 && c.lan_prefix[7] == 2);
    CHECK(fd_config_set(&c, "lan", "prefix", "2001:db8:1::/48", err,
                        sizeof(err)) < 0);
    CHECK(fd_config_set(&c, "lan", "prefix", "fe80::/64", err, sizeof(err)) < 0);
    CHECK(fd_config_set(&c, "lan", "prefix", "auto", err, sizeof(err)) == 0);
    CHECK(!c.lan_has_prefix);
    CHECK(fd_config_set(&c, "lan", "default_route", "yes", err, sizeof(err)) == 0);
    CHECK(c.lan_default == FD_LAN_DEFAULT_YES);
    CHECK(fd_config_set(&c, "lan", "default_route", "no", err, sizeof(err)) == 0);
    CHECK(c.lan_default == FD_LAN_DEFAULT_NO);
    CHECK(fd_config_set(&c, "lan", "default_route", "maybe", err, sizeof(err)) < 0);
    CHECK(fd_config_set(&c, "lan", "default_route", "auto", err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, "lan", "ra_interval_s", "10", err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, "lan", "interface", "none", err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, "net", "ipv6_gateway", "0x0002", err, sizeof(err)) == 0);
    CHECK(c.ipv6_gateway == 2);
    CHECK(fd_config_set(&c, "net", "ipv6_gateway", "none", err, sizeof(err)) == 0);
    CHECK(c.ipv6_gateway == FART_ADDR_NONE);
    CHECK(fd_config_set(&c, "net", "ipv6_gateway", "broadcast", err, sizeof(err)) < 0);
    CHECK(fd_config_set(&c, NULL, "traffic", "0x0002,12.5,300,7", err, sizeof(err)) == 0);
    CHECK(c.traffic.on && c.traffic.dst == 2 && c.traffic.rate_pps == 12.5 &&
          c.traffic.size == 300 && c.traffic.count == 7);
    /* channel access: ordered slots by default */
    CHECK(c.access == FART_MAC_ACCESS_ORDER);
    CHECK(fd_config_set(&c, "mac", "access", "random", err, sizeof(err)) == 0);
    CHECK(c.access == FART_MAC_ACCESS_RANDOM);
    CHECK(fd_config_set(&c, "mac", "access", "token", err, sizeof(err)) < 0);
    CHECK(fd_config_set(&c, "mac", "access", "order", err, sizeof(err)) == 0);
    CHECK(c.access == FART_MAC_ACCESS_ORDER);
    CHECK(fd_config_set(&c, "mac", "access_active_ms", "3000", err,
                        sizeof(err)) == 0 && c.access_active_ms == 3000);
    CHECK(fd_config_set(&c, "mac", "access_open", "4", err, sizeof(err)) == 0 &&
          c.access_open == 4);
    CHECK(fd_config_set(&c, "mac", "rdg_chain_ms", "250", err,
                        sizeof(err)) == 0 && c.rdg_chain_ms == 250);
    CHECK(fd_config_set(&c, NULL, "log_level", "trace", err, sizeof(err)) == 0);
    CHECK(c.log_level == FD_LOG_TRACE);

    /* errors name the key */
    CHECK(fd_config_set(&c, NULL, "bogus", "1", err, sizeof(err)) == -1);
    CHECK(strstr(err, "bogus") != NULL);
    CHECK(fd_config_set(&c, "phy", "name", "x", err, sizeof(err)) == -1);
    CHECK(fd_config_set(&c, NULL, "address", "0xFFFF", err, sizeof(err)) == -1);
    CHECK(fd_config_set(&c, NULL, "address", "0", err, sizeof(err)) == -1);
    CHECK(fd_config_set(&c, "net", "ipv4", "10.0.0.300/24", err, sizeof(err)) == -1);
    CHECK(fd_config_set(&c, NULL, "retry_limit", "256", err, sizeof(err)) == -1);
    CHECK(fd_config_set(&c, NULL, "hello", "maybe", err, sizeof(err)) == -1);
    CHECK(fd_config_set(&c, NULL, "traffic", "2,1,8", err, sizeof(err)) == -1);
    CHECK(fd_config_set(&c, NULL, "mtu", "40", err, sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == -1);

    /* hotspot and client sample files */
    fd_config_defaults(&c);
    CHECK(c.role == FART_MAC_ROLE_PEER &&
          c.auth_mode == FART_MAC_AUTH_IF_KNOWN && c.auth_sign &&
          c.join_request == FART_REQ_IPV4);
    CHECK(fd_config_load(&c, SOURCE_DIR "/configs/hotspot.ini", err,
                         sizeof(err)) == 0);
    CHECK(c.role == FART_MAC_ROLE_HOTSPOT && !c.hotspot_open &&
          c.address == FART_ADDR_NONE && c.dns4_n == 0 && c.dns6_n == 0);
    CHECK(!strcmp(c.net_name, "FART-NET") && !strcmp(c.auth_key, "hotspot.key"));
    /* the example hotspot and client form a closed network: two
     * callsigns, each with its own known_keys file */
    CHECK(!strcmp(c.callsign, "N0CALL") &&
          !strcmp(c.known_keys, "hotspot.known_keys"));
    CHECK(c.pool_ipv4_first == 0x0a49000au && c.pool_ipv4_count == 90);
    CHECK(!c.gateway_set && c.pool_ipn_first == 7300 && c.pool_ipn_count == 100);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    /* closed: the policy is require */
    CHECK(c.auth_mode == FART_MAC_AUTH_REQUIRE);
    /* the network name and the DTN domain go on the air and into the
     * answers of the other stations: no blank */
    CHECK(fd_config_set(&c, "hotspot", "network_name", "FART NET", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == -1);
    CHECK(strstr(err, "network_name") != NULL);
    CHECK(fd_config_set(&c, "hotspot", "network_name", "FART-NET", err,
                        sizeof(err)) == 0);
    /* the DTN domain is a host name in lower case */
    {
        static const char *const bad[] = { "fart test", "Fart.test",
                                           "fart/test", "n0call@fart",
                                           "fart_test", "fart..test",
                                           ".fart", "fart.", "-fart.test",
                                           "fart-.test", "fart.-test",
                                           "fart.test-", ".", "-" };

        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            CHECK(fd_config_set(&c, "hotspot", "dtn_domain", bad[i], err,
                                sizeof(err)) == 0);
            CHECK(fd_config_finish(&c, err, sizeof(err)) == -1);
            CHECK(strstr(err, "dtn_domain") != NULL &&
                  strstr(err, "a-z") != NULL);
        }
    }
    CHECK(fd_config_set(&c, "hotspot", "dtn_domain", "a", err, sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, "hotspot", "dtn_domain", "fart-1.example", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, "hotspot", "dtn_domain", "fart.test", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    /* silent hotspot: the default and the three modes */
    CHECK(c.beacon_mode == FART_MAC_BEACON_SILENT);
    CHECK(fd_config_set(&c, NULL, "beacon_mode", "periodic", err,
                        sizeof(err)) == 0);
    CHECK(c.beacon_mode == FART_MAC_BEACON_PERIODIC);
    CHECK(fd_config_set(&c, "hotspot", "beacon_mode", "silent-id", err,
                        sizeof(err)) == 0);
    CHECK(c.beacon_mode == FART_MAC_BEACON_SILENT_ID);
    CHECK(fd_config_set(&c, NULL, "beacon_mode", "quiet", err,
                        sizeof(err)) == -1);
    CHECK(fd_config_set(&c, NULL, "id_interval_s", "300", err,
                        sizeof(err)) == 0 && c.id_interval_s == 300);
    CHECK(fd_config_set(&c, NULL, "presence_timeout_ms", "10000", err,
                        sizeof(err)) == 0 && c.presence_timeout_ms == 10000);
    /* the pool must be inside the subnet. A hotspot with address = auto
     * takes the address of its callsign and keeps it. */
    CHECK(fd_config_set(&c, NULL, "ipv4_pool", "10.74.0.10-10.74.0.20", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == -1);
    CHECK(strstr(err, "subnet") != NULL);
    CHECK(fd_config_set(&c, NULL, "ipv4_pool", "10.73.0.10-10.73.0.99", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_set(&c, NULL, "address", "auto", err, sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    {
        fart_addr_t addr;
        bool automatic;
        const char *source;

        fd_addr_start(&c, &addr, &automatic, &source);
        CHECK(addr == fart_mac_addr_from_callsign(c.callsign) && !automatic &&
              !strcmp(source, "callsign"));
    }
    CHECK(fd_config_set(&c, NULL, "address", "1", err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, NULL, "ipv6_pool", "fd00:73::/48", err,
                        sizeof(err)) == 0);
    CHECK(c.pool_ipv6[0] == 0xfd && c.pool_ipv6[3] == 0x73 &&
          c.pool_ipv6_len == 48 && c.pool_ipv6_client_len == 64);
    CHECK(fd_config_set(&c, NULL, "ipv6_client_len", "40", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == -1);
    CHECK(fd_config_set(&c, NULL, "gateway", "10.73.0.254", err,
                        sizeof(err)) == 0);
    CHECK(c.gateway_set && c.gateway == 0x0a4900feu);
    CHECK(fd_config_set(&c, NULL, "gateway", "none", err, sizeof(err)) == 0);
    CHECK(c.gateway_set && c.gateway == 0);
    CHECK(fd_config_set(&c, NULL, "ipv4_pool", "10.73.0.9", err,
                        sizeof(err)) == -1);
    CHECK(fd_config_set(&c, NULL, "ipv4_pool", "10.73.0.9-10.73.0.1", err,
                        sizeof(err)) == -1);
    CHECK(fd_config_set(&c, NULL, "dtn_ipn", "0-5", err, sizeof(err)) == -1);
    CHECK(fd_config_set(&c, NULL, "ipv6_pool", "fd00::/200", err,
                        sizeof(err)) == -1);
    /* IPv6 on the radio link: the pool must be /64 or shorter, its
     * sub-prefix 0 is the radio prefix, net.ipv6 can not differ */
    CHECK(fd_config_set(&c, NULL, "ipv6_pool", "fd00:73::/48", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_set(&c, NULL, "ipv6_client_len", "64", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, "net", "ipv6", "fd00:99::/64", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == -1);
    CHECK(fd_config_set(&c, "net", "ipv6", "fd00:73::/64", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, "net", "ipv6", "auto", err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, NULL, "ipv6_pool", "fd00:73::/72", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_set(&c, NULL, "ipv6_client_len", "80", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == -1);
    CHECK(fd_config_set(&c, "net", "ipv6", "off", err, sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    /* a hotspot gives only what a client takes (FART_MAC_POOL_* in
     * fart/mac.h): an IPv6 pool of /32 or longer with client prefixes
     * of /48 or longer, and an IPv4 subnet of /16 or longer */
    CHECK(fd_config_set(&c, NULL, "ipv6_pool", "fd00::/31", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_set(&c, NULL, "ipv6_client_len", "64", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == -1);
    CHECK(strstr(err, "/32") != NULL);
    CHECK(fd_config_set(&c, NULL, "ipv6_pool", "fd00:73::/32", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_set(&c, NULL, "ipv6_client_len", "47", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == -1);
    CHECK(fd_config_set(&c, NULL, "ipv6_client_len", "48", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, "net", "ipv4", "10.73.0.1/15", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == -1);
    CHECK(strstr(err, "/16") != NULL);
    CHECK(fd_config_set(&c, "net", "ipv4", "10.73.0.1/16", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);

    /* the LinHT files of the roles hotspot and client */
    fd_config_defaults(&c);
    snprintf(c.callsign, sizeof(c.callsign), "N0CALL");
    CHECK(fd_config_load(&c, SOURCE_DIR
                         "/platform/linht/configs/role-hotspot.ini", err,
                         sizeof(err)) == 0);
    CHECK(c.role == FART_MAC_ROLE_HOTSPOT &&
          c.beacon_mode == FART_MAC_BEACON_SILENT && c.pool_ipv4_count == 90);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    fd_config_defaults(&c);
    snprintf(c.callsign, sizeof(c.callsign), "N0CALL");
    CHECK(fd_config_load(&c, SOURCE_DIR
                         "/platform/linht/configs/role-client.ini", err,
                         sizeof(err)) == 0);
    CHECK(c.role == FART_MAC_ROLE_CLIENT && c.ipv4_prefix == 0 &&
          c.scan_max_ms == 30000 && c.assoc_hello_interval_ms == 60000);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);

    fd_config_defaults(&c);
    CHECK(fd_config_load(&c, SOURCE_DIR "/configs/client.ini", err,
                         sizeof(err)) == 0);
    CHECK(c.role == FART_MAC_ROLE_CLIENT && c.ipv4_prefix == 0 &&
          c.address == FART_ADDR_NONE);
    CHECK(c.join_request == (FART_REQ_IPV4 | FART_REQ_DTN_IPN));
    CHECK(c.net_want[0] == '\0'); /* any */
    CHECK(!strcmp(c.callsign, "N1CALL") &&
          !strcmp(c.known_keys, "client.known_keys"));
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, NULL, "scan_max_ms", "30000", err,
                        sizeof(err)) == 0 && c.scan_max_ms == 30000);
    CHECK(fd_config_set(&c, "client", "assoc_hello_interval_ms", "60000", err,
                        sizeof(err)) == 0 && c.assoc_hello_interval_ms == 60000);
    /* beacon_mode leaves an interval set before it alone */
    CHECK(fd_config_set(&c, "client", "assoc_hello_interval_ms", "20000", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_set(&c, "hotspot", "beacon_mode", "silent", err,
                        sizeof(err)) == 0 && c.assoc_hello_interval_ms == 20000);
    CHECK(fd_config_set(&c, NULL, "request", "ipv4, ipv6,dtn", err,
                        sizeof(err)) == 0);
    CHECK(c.join_request == (FART_REQ_IPV4 | FART_REQ_IPV6 | FART_REQ_DTN_EID));
    CHECK(fd_config_set(&c, NULL, "request", "ipx", err, sizeof(err)) == -1);
    CHECK(fd_config_set(&c, NULL, "route", "44.0.0.0/8", err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, NULL, "route", "default", err, sizeof(err)) == 0);
    CHECK(c.nroutes == 2 && c.route[0].net == 0x2c000000u &&
          c.route[0].prefix == 8 && c.route[1].prefix == 0);
    CHECK(fd_config_set(&c, NULL, "route", "44.0.0.0", err, sizeof(err)) == -1);
    CHECK(fd_config_set(&c, NULL, "route", "2001:db8::/32", err, sizeof(err)) == 0);
    CHECK(c.nroutes == 3 && c.route[2].v6 && c.route[2].prefix == 32 &&
          c.route[2].net6[1] == 0x01);
    CHECK(fd_config_set(&c, NULL, "route", "::/0", err, sizeof(err)) == 0);
    CHECK(c.nroutes == 4 && c.route[3].v6 && c.route[3].prefix == 0);
    CHECK(fd_config_set(&c, NULL, "route", "none", err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, NULL, "route", "44.0.0.0/8", err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, NULL, "route", "default", err, sizeof(err)) == 0);
    /* the routes through the hotspot stay behind the default route of
     * DHCP unless the operator asks otherwise; the IPv4 ioctl takes the
     * metric + 1 in a short */
    CHECK(c.route_metric == 2048);
    CHECK(fd_config_set(&c, "client", "route_metric", "32767", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == -1 &&
          strstr(err, "route_metric") != NULL);
    CHECK(fd_config_set(&c, "client", "route_metric", "0", err,
                        sizeof(err)) == 0 && c.route_metric == 0);
    /* a client that asks for an address must not have one of its own */
    CHECK(fd_config_set(&c, "net", "ipv4", "10.73.0.7/24", err, sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == -1);
    CHECK(fd_config_set(&c, "net", "ipv4", "none", err, sizeof(err)) == 0);
    /* signatures by default: the files of the keys get the name of the
     * station, in the working directory */
    CHECK(fd_config_set(&c, NULL, "known_keys", "", err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, NULL, "key", "", err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, NULL, "auth.mode", "verify-if-known", err,
                        sizeof(err)) == 0);
    CHECK(c.auth_mode == FART_MAC_AUTH_IF_KNOWN);
    CHECK(fd_config_set(&c, NULL, "auth.mode", "maybe", err, sizeof(err)) == -1);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    {
        char want[FD_FILE_MAX];

        snprintf(want, sizeof(want), "fartd-%s.key", c.name);
        CHECK(!strcmp(c.auth_key, want));
        snprintf(want, sizeof(want), "fartd-%s.known_keys", c.name);
        CHECK(!strcmp(c.known_keys, want));
    }
    /* keys of the other stations at run time */
    CHECK(c.auth_enroll && c.auth_state_file[0] == '\0');
    CHECK(fd_config_set(&c, NULL, "auth.enroll", "no", err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, NULL, "auth.state_file", "/tmp/s", err,
                        sizeof(err)) == 0);
    CHECK(!c.auth_enroll && !strcmp(c.auth_state_file, "/tmp/s"));
    /* all off: no key, no file, nothing checked */
    CHECK(fd_config_set(&c, NULL, "sign", "auto", err, sizeof(err)) == -1);
    CHECK(fd_config_set(&c, NULL, "sign", "no", err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, NULL, "auth.mode", "off", err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, NULL, "known_keys", "", err, sizeof(err)) == 0);
    CHECK(fd_config_set(&c, NULL, "key", "", err, sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    CHECK(!c.auth_sign && !c.auth_key[0] && !c.known_keys[0]);
    /* a station that signs needs a callsign */
    fd_config_defaults(&c);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == -1);
    CHECK(strstr(err, "callsign") != NULL);
    CHECK(fd_config_set(&c, NULL, "sign", "no", err, sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    CHECK(fd_config_load(&c, SOURCE_DIR "/configs/client.ini", err,
                         sizeof(err)) == 0);
    CHECK(fd_config_set(&c, NULL, "role", "master", err, sizeof(err)) == -1);
    /* The radio in use for the helper: with the transmitter by default */
    CHECK(!strcmp(c.radio_active, "tx"));
    CHECK(fd_config_set(&c, "radio", "active", "yes", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == -1);
    CHECK(fd_config_set(&c, NULL, "radio.active", "always", err,
                        sizeof(err)) == 0);
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    CHECK(!strcmp(c.radio_active, "always"));
    CHECK(fd_config_set(&c, "radio", "active", "permanently", err,
                        sizeof(err)) == -1);   /* longer than the field */

    CHECK(fd_parse_ipv4("10.73.0.2", &ip) == 0 && ip == 0x0a490002u);
    CHECK(fd_parse_ipv4("10.73.0", &ip) == -1);
    CHECK(fd_parse_addr("broadcast", &a) == 0 && a == FART_ADDR_BROADCAST);
    CHECK(fd_parse_traffic("off", &t) == 0 && !t.on);
    CHECK(fd_parse_traffic("2,4,84,8,echo", &t) == 0 && t.echo && !t.udp);
    /* udp: a datagram of 44 bytes or more through the IP adapter */
    CHECK(fd_parse_traffic("2,4,84,8,udp", &t) == 0 && t.on && t.udp &&
          !t.echo && t.dst == 2 && t.size == 84 && t.count == 8);
    CHECK(fd_parse_traffic("2,4,43,8,udp", &t) == -1);
    CHECK(fd_parse_traffic("2,4,84,8,tcp", &t) == -1);

    test_txpower();
    test_txlevel_last();

    if (failures) {
        fprintf(stderr, "daemon config: %d failures\n", failures);
        return 1;
    }
    puts("daemon config: ok");
    return 0;
}
