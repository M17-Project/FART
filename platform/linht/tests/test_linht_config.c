/* SPDX-License-Identifier: GPL-3.0-or-later */
/* platform/linht/configs/fartd.ini: it loads, and the MAC timing of each
 * profile comes from its [profile N] section. Profile 1 keeps the long
 * receiver latency of its GMSK receiver. The linear profiles 2 to 13
 * have the short one measured on the units (the operator's manual, chapter
 * "The LinHT hardware", section "Timing"). With the field UI core: the
 * radio.ini and the role.ini that the UI writes, and role-client.ini and
 * role-hotspot.ini of the installer. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef FU_CORE
#include "radio.h"
#include "role.h"
#endif

#include "config.h"
#include "fart/iq.h"
#include "fart/mac.h"
#include "fart/phy.h"
#include "profile.h"

static int failures;

#define CHECK(cond) do { \
        if (!(cond)) { \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            failures++; \
        } \
    } while (0)

/* microseconds of a time in samples */
static double us(uint32_t samples, uint32_t rate)
{
    return 1e6 * samples / rate;
}

int main(void)
{
    struct fd_config c;
    char err[256] = "";

    fd_config_defaults(&c);
    CHECK(fd_config_load(&c, SOURCE_DIR "/platform/linht/configs/fartd.ini",
                         err, sizeof(err)) == 0);
    if (err[0])
        fprintf(stderr, "%s\n", err);
    CHECK(c.turnaround_us == 3500);
    /* recordings of the waterfall next to the field logger sessions; no
     * automatic snapshots outside the field test */
    CHECK(!strcmp(c.rec_dir, "/var/lib/fart-field/iq") &&
          c.rec_budget_mb == 200 && !c.busy_snapshot);
    /* the whole 70 cm band of IARU Region 1, with the bandwidth of the
     * profile inside (%b) */
    CHECK(strstr(c.ctl_cmd, "--tx-min-hz 430000000 --tx-max-hz 440000000 "
                            "--tx-bw-hz %b") != NULL);
    CHECK(c.center_hz == 438100000.0);
    {
        struct fd_txlevel lv[FD_TXLEVELS_MAX];
        int n = fd_txpower_parse(c.txpower_levels, c.tx_level,
                                 c.pa_off_loss_db, lv);

        /* bench, bench + 9 dB, 50 mW ... 2 W and 3 W */
        CHECK(n == 8);
        CHECK(c.pa_max_drive_db == -20.5 && !c.pa_allow);
        for (int i = 0; i < n; i++) {
            /* the PA levels are measured (CAL = yes), the
             * levels without the PA estimates of fartd */
            CHECK(lv[i].pa ? lv[i].calibrated : lv[i].estimated);
            CHECK(!lv[i].pa || lv[i].mixer_db + lv[i].dac_db <= -18.5);
        }
        if (n == 8) {
            CHECK(lv[5].mixer_db + lv[5].dac_db == -23.5);  /* 1 W */
            CHECK(lv[6].mixer_db + lv[6].dac_db == -20.5);  /* 2 W */
            CHECK(lv[7].mixer_db + lv[7].dac_db == -18.5);  /* 3 W */
            CHECK(!strcmp(lv[5].name, "1W") && !strcmp(lv[7].name, "3W"));
        }
    }
    CHECK(c.phy_rx_latency_us == 0); /* only in the profile sections */

    for (uint32_t id = 1; id <= 15; id++) {
        const struct fart_phy_profile *pr = fart_phy_profile_get(id);
        struct fd_profile_params pp;
        struct fart_mac_config mc;
        struct fart_mac_timing t;
        /* the GMSK profile 1 */
        uint32_t want = id == 1 ? 10000 : 5120;

        CHECK(pr != NULL);
        if (!pr)
            continue;
        fd_profile_params_get(&c, id, &pp);
        CHECK(pp.set & FD_PP_RX_LATENCY);
        CHECK(pp.phy_rx_latency_us == want);

        /* the timing of the units: blocks of 1.024 ms at the profile rate */
        memset(&mc, 0, sizeof(mc));
        mc.sample_rate = pr->sample_rate;
        mc.turnaround_us = c.turnaround_us;
        mc.phy_rx_latency_us = pp.phy_rx_latency_us;
        fart_mac_derive_timing(&mc, (uint32_t)fart_us_to_samples(1024, pr->sample_rate),
                               0, 0, &t);
        CHECK(t.slot == 5 * t.block);             /* 5.12 ms, not changed */
        CHECK(t.sifs == t.turnaround);
        /* a response is visible to a third station before DIFS ends */
        CHECK(t.difs >= t.resp_gap + t.block);
        if (id == 1) {
            CHECK(t.difs == 20 * t.block);        /* 20.48 ms */
        } else {
            CHECK(t.difs == 15 * t.block);        /* 15.36 ms */
            CHECK(us(t.resp_gap, pr->sample_rate) < 13200.0);
        }
    }

#ifdef FU_CORE
    /*
     * The field UI changes the profile through radio.ini, which fartd.ini
     * includes at its end. For a profile of the other sample rate the file
     * also gets the radio keys of that rate (fu_radio_rate_keys()). Load
     * fartd.ini and the file of the UI as fartd does, for a 110 kHz profile
     * and back: the keys of the rate win, and the decimation of the
     * backend fits (1 or 2), with blocks of 1.024 ms (0.512 ms for the
     * 350 kHz profiles).
     */
    {
        static char ini[32768];
        FILE *f = fopen(SOURCE_DIR "/platform/linht/configs/fartd.ini", "r");
        size_t n = f ? fread(ini, 1, sizeof(ini) - 1, f) : 0;
        static const unsigned prof[] = { 8, 11, 14, 1, 4 };

        if (f)
            fclose(f);
        ini[n] = '\0';
        CHECK(n > 0);
        for (size_t i = 0; i < sizeof(prof) / sizeof(prof[0]); i++) {
            const struct fart_phy_profile *pr =
                fart_phy_profile_get(prof[i]);
            struct fu_radio r;
            char text[2048];
            struct fd_config d;
            FILE *o;

            fu_radio_init(&r);
            r.center_hz = 435000000;
            r.profile = prof[i];
            r.pa_allow = (int)(i % 2);      /* the PA lock of SET */
            CHECK(pr != NULL);
            if (!pr)
                continue;
            CHECK(fu_radio_rate_keys(&r, pr->sample_rate, ini) == 0);
            CHECK(r.rate_set == (pr->sample_rate > 125000));
            fu_radio_ini_text(&r, text, sizeof(text));
            o = fopen("linht-config-radio.ini", "w");
            CHECK(o != NULL);
            if (!o)
                continue;
            fputs(text, o);
            fclose(o);
            fd_config_defaults(&d);
            CHECK(fd_config_load(&d, SOURCE_DIR
                                 "/platform/linht/configs/fartd.ini", err,
                                 sizeof(err)) == 0);
            CHECK(fd_config_load(&d, "linht-config-radio.ini", err,
                                 sizeof(err)) == 0);
            CHECK(d.profile == prof[i] && d.center_hz == 435000000.0);
            /* the level chosen last: radio.ini has no index */
            CHECK(d.txpower_last &&
                  !strcmp(d.level_file, "/etc/fart/txpower-level"));
            CHECK(d.pa_allow == (r.pa_allow == 1));
            CHECK(d.radio_rate % pr->sample_rate == 0 &&
                  d.radio_rate / pr->sample_rate <= 2);
            CHECK(d.block_len == (uint32_t)fart_us_to_samples(
                      pr->sample_rate > 250000 ? 512 : 1024, pr->sample_rate));
            CHECK(strstr(d.ctl_cmd, d.radio_rate > 250000 ? "--rate 500 " :
                         d.radio_rate > 125000 ? "--rate 250 " : "--rate 125 "));
            /* the rest of the helper command is the one of fartd.ini */
            CHECK(strstr(d.ctl_cmd, "--tx-bw-hz %b") &&
                  strstr(d.ctl_cmd, "--charger-quiet"));
            remove("linht-config-radio.ini");
        }
    }

    /*
     * The roles of SET, Role: fartd.ini, then role.ini as the UI writes
     * it (the last include line of fartd.ini), which includes
     * role-client.ini or role-hotspot.ini of the installer from its
     * directory. fartd takes every role and every uplink of SET.
     */
    for (int role = 0; role < FU_ROLE_N; role++) {
        int nup = role == FU_ROLE_HOTSPOT ? FU_UPLINK_N : 1;

        for (int up = 0; up < nup; up++) {
            struct fu_roleconf rc;
            struct fd_config d;
            char text[1024];
            FILE *o;

            fu_roleconf_init(&rc);
            rc.role = (enum fu_role)role;
            rc.uplink = (enum fu_uplink)up;
            CHECK(fu_roleconf_text(&rc, SOURCE_DIR "/platform/linht/configs",
                                   "N0CALL", text, sizeof(text)) == 0);
            o = fopen("linht-config-role.ini", "w");
            CHECK(o != NULL);
            if (!o)
                continue;
            fputs(text, o);
            fclose(o);
            fd_config_defaults(&d);
            CHECK(fd_config_load(&d, SOURCE_DIR
                                 "/platform/linht/configs/fartd.ini", err,
                                 sizeof(err)) == 0);
            CHECK(fd_config_load(&d, "linht-config-role.ini", err,
                                 sizeof(err)) == 0);
            CHECK(fd_config_finish(&d, err, sizeof(err)) == 0);
            if (err[0])
                fprintf(stderr, "role %s, uplink %s: %s\n",
                        fu_role_name[role], fu_uplink_text[up], err);
            err[0] = '\0';
            remove("linht-config-role.ini");
            if (role == FU_ROLE_PEER) {
                /* fartd.ini as it is: the link mode of fart-link */
                CHECK(d.role == FART_MAC_ROLE_PEER && !d.lan_if[0] &&
                      !d.uplink_if[0] && d.lan_ipv4 == FD_FWD_OFF);
            } else if (role == FU_ROLE_CLIENT) {
                /* the laptop behind the address of the client */
                CHECK(d.role == FART_MAC_ROLE_CLIENT && d.ipv4_prefix == 0 &&
                      !strcmp(d.lan_if, "usb0") && d.lan_ipv4 == FD_FWD_NAT &&
                      !d.uplink_if[0] && !d.net_want[0] &&
                      d.relay == FD_RELAY_AUTO);
            } else {
                /* closed, 10.73.0.1/24 with 90 addresses, the network
                 * named after the callsign, the laptop as the uplink */
                CHECK(d.role == FART_MAC_ROLE_HOTSPOT && !d.hotspot_open &&
                      d.auth_mode == FART_MAC_AUTH_REQUIRE &&
                      d.pool_ipv4_count == 90 && !strcmp(d.net_name, "N0CALL") &&
                      d.beacon_mode == FART_MAC_BEACON_SILENT &&
                      !strcmp(d.lan_if, "usb0") && d.uplink_ipv6 == FD_FWD_OFF &&
                      d.relay == FD_RELAY_AUTO);
                CHECK(!strcmp(d.uplink_if, up == FU_UPLINK_OFF ? "" : "usb0"));
                if (up != FU_UPLINK_OFF)
                    CHECK(d.uplink_ipv4 == (up == FU_UPLINK_NAT ? FD_FWD_NAT
                                                                : FD_FWD_ROUTED));
            }
        }
    }
#endif

    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("linht config: ok\n");
    return 0;
}
