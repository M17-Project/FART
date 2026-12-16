/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Profile parameter sets: [profile N] sections, general keys, the
 * compiled-in values and the order between them. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "config.h"
#include "fart/phy.h"
#include "profile.h"

static int failures;

#define CHECK(cond) do { \
        if (!(cond)) { \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            failures++; \
        } \
    } while (0)

static int set(struct fd_config *c, const char *sec, const char *key,
               const char *val)
{
    char err[200] = "";
    int rc = fd_config_set(c, sec, key, val, err, sizeof(err));

    if (rc != 0 && !err[0])
        failures++; /* an error always has a text */
    return rc;
}

static void test_builtin(void)
{
    struct fd_config c;
    struct fd_profile_params p;

    fd_config_defaults(&c);
    snprintf(c.callsign, sizeof(c.callsign), "N0CALL"); /* signs */
    /* compiled in: the burst profiles aggregate, with an airtime limit */
    fd_profile_params_get(&c, 10, &p);
    CHECK(p.set == (FD_PP_AGG_FRAMES | FD_PP_AGG_AIRTIME | FD_PP_HC |
                    FD_PP_HARQ));
    CHECK(p.agg_max_frames == 16 && p.agg_max_airtime_ms == 250);
    /* header compression: on for the 25 kHz profiles */
    for (unsigned id = 1; id <= 13; id++) {
        const struct fart_phy_profile *pr = fart_phy_profile_get(id);

        fd_profile_params_get(&c, id, &p);
        CHECK((p.set & FD_PP_HC) && p.hc == (pr->sample_rate == 62500));
    }
    CHECK(p.cw_min == 0 && p.rts_threshold == 0 && p.eq_ff == 0);
    /* profile 0 is the default profile of the PHY (1) */
    fd_profile_params_get(&c, 0, &p);
    CHECK(p.agg_max_frames == 16);
    /* every profile 1 to 15 has a set; other ids have no set and no
     * [profile N] section */
    for (unsigned id = 1; id <= 15; id++)
        CHECK(fd_profile_builtin(id)->set != 0);
    CHECK(fd_profile_section("profile 13") == 13);
    CHECK(fd_profile_section("profile 15") == 15);
    CHECK(fd_profile_builtin(16)->set == 0);
    CHECK(fd_profile_section("profile 16") == -1);
    CHECK(fd_profile_builtin(31)->set == 0);
    CHECK(fd_profile_builtin(99)->set == 0);
}

static void test_order(void)
{
    struct fd_config c;
    struct fd_profile_params p;
    struct fart_mac_params mp;
    char err[200];

    fd_config_defaults(&c);
    snprintf(c.callsign, sizeof(c.callsign), "N0CALL"); /* signs */
    /* general keys: for every profile without its own value */
    CHECK(set(&c, "mac", "cw_min", "15") == 0);
    CHECK(set(&c, "mac", "agg_max_frames", "4") == 0);
    CHECK(set(&c, "mac", "phy_rx_latency_us", "5000") == 0);
    CHECK(set(&c, "radio", "tx_level", "0.5") == 0);
    CHECK(set(&c, "phy", "eq_taps", "9,2") == 0);
    /* one profile with its own set */
    CHECK(set(&c, "profile 10", "agg_max_frames", "16") == 0);
    CHECK(set(&c, "profile 10", "agg_max_airtime_ms", "800") == 0);
    CHECK(set(&c, "profile 10", "cw_min", "7") == 0);
    CHECK(set(&c, "profile 10", "cw_max", "63") == 0);
    CHECK(set(&c, "profile 10", "retry_limit", "5") == 0);
    CHECK(set(&c, "profile 10", "frag_threshold", "800") == 0);
    CHECK(set(&c, "profile 10", "rts_threshold", "3000") == 0);
    CHECK(set(&c, "profile 10", "phy_rx_latency_us", "8000") == 0);
    CHECK(set(&c, "profile 10", "harq_rx_latency_us", "40000") == 0);
    CHECK(set(&c, "profile 10", "harq_rx_combines", "3") == 0);
    CHECK(set(&c, "profile 10", "harq_rx_combines", "0") != 0);
    CHECK(set(&c, "profile 10", "harq_rx_combines", "65") != 0);
    CHECK(set(&c, "profile 10", "tx_level", "0.35") == 0);
    CHECK(set(&c, "profile 10", "eq_taps", "11, 4") == 0);
    /* -o profile11.cw_min=3 and -o "profile 11.cw_min=3" */
    CHECK(set(&c, NULL, "profile11.cw_min", "3") == 0);
    CHECK(set(&c, NULL, "profile 11.rts_threshold", "0") == 0);

    fd_profile_params_get(&c, 10, &p);
    CHECK(p.agg_max_frames == 16 && p.agg_max_airtime_ms == 800);
    CHECK(p.cw_min == 7 && p.cw_max == 63 && p.retry_limit == 5);
    CHECK(p.frag_threshold == 800 && p.rts_threshold == 3000);
    CHECK(p.phy_rx_latency_us == 8000 && p.tx_level == 0.35);
    CHECK(p.harq_rx_latency_us == 40000 && p.harq_rx_combines == 3);
    CHECK(p.eq_ff == 11 && p.eq_fb == 4);
    fd_profile_mac_params(&p, &mp);
    CHECK(mp.agg_max_frames == 16 && mp.agg_max_airtime_us == 800000);
    CHECK(mp.cw_min == 7 && mp.cw_max == 63 && mp.retry_limit == 5);
    CHECK(mp.frag_threshold == 800 && mp.rts_threshold == 3000);

    /* profile 11: its own cw_min, the rest from the general keys, the
     * airtime limit from the compiled-in set */
    fd_profile_params_get(&c, 11, &p);
    CHECK(p.cw_min == 3 && p.agg_max_frames == 4);
    CHECK(p.agg_max_airtime_ms == 250);
    CHECK(p.phy_rx_latency_us == 5000 && p.tx_level == 0.5);
    CHECK(p.harq_rx_latency_us == 0); /* only in [profile N] */
    CHECK(p.harq_rx_combines == 0);
    CHECK(p.eq_ff == 9 && p.eq_fb == 2);
    CHECK((p.set & FD_PP_RTS) && p.rts_threshold == 0);
    /* profile 1: general keys only */
    fd_profile_params_get(&c, 1, &p);
    CHECK(p.cw_min == 15 && p.agg_max_frames == 4 && p.cw_max == 0);

    /* the station starts with profile 10: its level is the level of
     * the radio */
    c.profile = 10;
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    CHECK(c.tx_level == 0.35);
    c.profile = 1;
    c.tx_level = 0.5;
    CHECK(fd_config_finish(&c, err, sizeof(err)) == 0);
    CHECK(c.tx_level == 0.5);
}

/* hc: [profile N] before [net] hc before the profile */
static void test_hc(void)
{
    struct fd_config c;
    struct fd_profile_params p;
    char err[200];

    fd_config_defaults(&c);
    snprintf(c.callsign, sizeof(c.callsign), "N0CALL"); /* signs */
    CHECK(c.hc == FD_HC_AUTO);
    CHECK(set(&c, "net", "hc", "on") == 0);
    fd_profile_params_get(&c, 11, &p);
    CHECK(p.hc);
    CHECK(set(&c, "profile 11", "hc", "off") == 0);
    fd_profile_params_get(&c, 11, &p);
    CHECK(!p.hc);
    fd_profile_params_get(&c, 10, &p);
    CHECK(p.hc);
    CHECK(set(&c, "net", "hc", "off") == 0);
    fd_profile_params_get(&c, 1, &p);
    CHECK(!p.hc);
    CHECK(set(&c, "profile 1", "hc", "on") == 0);
    fd_profile_params_get(&c, 1, &p);
    CHECK(p.hc);
    CHECK(set(&c, "profile 1", "hc", "auto") == 0); /* back to [net] hc */
    fd_profile_params_get(&c, 1, &p);
    CHECK(!p.hc);
    CHECK(set(&c, "net", "hc", "auto") == 0);
    fd_profile_params_get(&c, 1, &p);
    CHECK(p.hc);
    CHECK(fd_config_set(&c, "net", "hc", "maybe", err, sizeof(err)) != 0);
    CHECK(fd_config_set(&c, "profile 2", "hc", "1x", err, sizeof(err)) != 0);
}

/* harq: [profile N] before [phy] harq, which is yes by default on every
 * profile; msdu_lifetime_ms: [profile N] before [mac] before the profile
 * (30 s on profile 1) */
static void test_harq_lifetime(void)
{
    struct fd_config c;
    struct fd_profile_params p;
    struct fart_mac_params mp;
    char err[200];

    fd_config_defaults(&c);
    snprintf(c.callsign, sizeof(c.callsign), "N0CALL"); /* signs */
    CHECK(c.harq);
    for (unsigned id = 1; id <= 13; id++) {
        fd_profile_params_get(&c, id, &p);
        CHECK(p.harq);
        CHECK(p.msdu_lifetime_ms == (id == 1 ? 30000u : 0u));
    }
    fd_profile_params_get(&c, 1, &p);
    fd_profile_mac_params(&p, &mp);
    CHECK(mp.msdu_lifetime_ms == 30000);
    CHECK(set(&c, "phy", "harq", "no") == 0);
    fd_profile_params_get(&c, 1, &p);
    CHECK(!p.harq);
    CHECK(set(&c, "profile 2", "harq", "yes") == 0);
    fd_profile_params_get(&c, 2, &p);
    CHECK(p.harq);
    fd_profile_params_get(&c, 3, &p);
    CHECK(!p.harq);
    CHECK(set(&c, "phy", "harq", "yes") == 0);
    CHECK(set(&c, "profile 11", "harq", "no") == 0);
    fd_profile_params_get(&c, 11, &p);
    CHECK(!p.harq);
    CHECK(fd_config_set(&c, "phy", "harq", "auto", err, sizeof(err)) != 0);
    CHECK(fd_config_set(&c, "profile 2", "harq", "auto", err, sizeof(err)) != 0);
    CHECK(set(&c, "mac", "msdu_lifetime_ms", "20000") == 0);
    fd_profile_params_get(&c, 1, &p);
    CHECK(p.msdu_lifetime_ms == 20000);
    CHECK(set(&c, "profile 1", "msdu_lifetime_ms", "60000") == 0);
    fd_profile_params_get(&c, 1, &p);
    CHECK(p.msdu_lifetime_ms == 60000);
    fd_profile_params_get(&c, 3, &p);
    CHECK(p.msdu_lifetime_ms == 20000);
}

/* phy_stream: off by default; yes only for a profile whose PHY makes a
 * burst in parts (profile 1), only in a profile section */
static void test_phy_stream(void)
{
    struct fd_config c;
    struct fd_profile_params p;
    char err[200] = "";

    fd_config_defaults(&c);
    snprintf(c.callsign, sizeof(c.callsign), "N0CALL"); /* signs */
    for (unsigned id = 0; id <= 13; id++) {
        fd_profile_params_get(&c, id, &p);
        CHECK(!p.phy_stream && !(p.set & FD_PP_STREAM));
    }
    CHECK(set(&c, "profile 1", "phy_stream", "yes") == 0);
    fd_profile_params_get(&c, 1, &p);
    CHECK(p.phy_stream && (p.set & FD_PP_STREAM));
    fd_profile_params_get(&c, 0, &p);       /* the default profile, 1 */
    CHECK(p.phy_stream);
    CHECK(set(&c, NULL, "profile1.phy_stream", "no") == 0);
    fd_profile_params_get(&c, 1, &p);
    CHECK(!p.phy_stream && (p.set & FD_PP_STREAM));
    CHECK(set(&c, "profile 1", "phy_stream", "on") == 0);
    CHECK(c.profile_params[1].phy_stream);
    CHECK(set(&c, "profile 1", "phy_stream", "maybe") != 0);
    CHECK(c.profile_params[1].phy_stream);  /* unchanged */
    /* the linear profiles: no is accepted, yes is a configuration error */
    CHECK(set(&c, "profile 8", "phy_stream", "no") == 0);
    CHECK(fd_config_set(&c, "profile 8", "phy_stream", "yes", err,
                        sizeof(err)) != 0);
    CHECK(strstr(err, "phy_stream") && strstr(err, "profile 8"));
    fd_profile_params_get(&c, 8, &p);
    CHECK(!p.phy_stream);
    CHECK(set(&c, "profile 11", "phy_stream", "yes") != 0);
    /* no general key */
    CHECK(set(&c, "phy", "phy_stream", "yes") != 0);
    CHECK(set(&c, NULL, "phy_stream", "yes") != 0);
}

static void test_errors(void)
{
    struct fd_config c;

    fd_config_defaults(&c);
    snprintf(c.callsign, sizeof(c.callsign), "N0CALL"); /* signs */
    CHECK(set(&c, "profile 99", "cw_min", "7") != 0);  /* no such profile */
    CHECK(set(&c, "profile 0", "cw_min", "7") != 0);
    CHECK(set(&c, "profile x", "cw_min", "7") != 0);
    CHECK(set(&c, "profiles", "cw_min", "7") != 0);
    CHECK(set(&c, "profile 10", "slot_us", "7") != 0); /* not a profile key */
    CHECK(set(&c, "profile 10", "agg_max_frames", "0") != 0);
    CHECK(set(&c, "profile 10", "agg_max_frames", "65") != 0);
    CHECK(set(&c, "profile 10", "agg_max_airtime_ms", "0") != 0);
    CHECK(set(&c, "profile 10", "cw_min", "x") != 0);
    CHECK(set(&c, "profile 10", "tx_level", "1.5") != 0);
    CHECK(set(&c, "profile 10", "tx_level", "0") != 0);
    /* the code of the payload: only in a profile section */
    CHECK(set(&c, "profile 8", "code", "ldpc") == 0);
    CHECK((c.profile_params[8].set & FD_PP_CODE) &&
          c.profile_params[8].code == FART_PHY_CODE_LDPC);
    CHECK(set(&c, "profile 8", "code", "conv") == 0);
    CHECK(c.profile_params[8].code == FART_PHY_CODE_CONV);
    CHECK(set(&c, "profile 8", "code", "turbo") != 0);
    CHECK(set(&c, "phy", "code", "ldpc") != 0);
    CHECK(set(&c, "profile 10", "eq_taps", "8,3") != 0);  /* even */
    CHECK(set(&c, "profile 10", "eq_taps", "7,9") != 0);
    CHECK(set(&c, "profile 10", "eq_taps", "7") != 0);
    CHECK(set(&c, "phy", "eq_taps", "35,0") != 0);
    CHECK(set(&c, "mac", "agg_max_frames", "300") != 0);
    CHECK(c.profile_params[10].set == 0);
    CHECK(fd_profile_section("mac") == 0);
    CHECK(fd_profile_section("profile 10") == 10);
    CHECK(fd_profile_section("profile10") == 10);
    CHECK(fd_profile_section("profile 40") == -1);
}

static void test_file(void)
{
    char path[] = "/tmp/fartd-profile-XXXXXX";
    int fd = mkstemp(path);
    struct fd_config c;
    struct fd_profile_params p;
    char err[300] = "";
    FILE *f;

    CHECK(fd >= 0);
    if (fd < 0)
        return;
    f = fdopen(fd, "w");
    fputs("[phy]\nprofile = 10\n"
          "[mac]\ncw_min = 7\n"
          "[profile 10]\n"
          "agg_max_frames = 16     # MPDUs\n"
          "agg_max_airtime_ms = 60\n"
          "eq_taps = 7,3\n"
          "[profile 1]\n"
          "agg_max_frames = 1\n"
          "phy_stream = yes        # experimental\n", f);
    fclose(f);
    fd_config_defaults(&c);
    snprintf(c.callsign, sizeof(c.callsign), "N0CALL"); /* signs */
    CHECK(fd_config_load(&c, path, err, sizeof(err)) == 0);
    fd_profile_params_get(&c, c.profile, &p);
    CHECK(p.agg_max_frames == 16 && p.agg_max_airtime_ms == 60);
    CHECK(p.cw_min == 7 && p.eq_ff == 7 && p.eq_fb == 3);
    fd_profile_params_get(&c, 1, &p);
    CHECK(p.agg_max_frames == 1 && p.cw_min == 7 && p.phy_stream);
    fd_profile_params_get(&c, 10, &p);
    CHECK(!p.phy_stream);

    f = fopen(path, "w");
    fputs("[profile 10]\nbogus = 1\n", f);
    fclose(f);
    fd_config_defaults(&c);
    snprintf(c.callsign, sizeof(c.callsign), "N0CALL"); /* signs */
    CHECK(fd_config_load(&c, path, err, sizeof(err)) != 0);
    CHECK(strstr(err, ":2:") && strstr(err, "bogus"));
    unlink(path);
}

/* The radio stream of a profile: only in [profile N], with ranges. */
static void test_radio_keys(void)
{
    struct fd_config c;
    struct fd_profile_params p;
    char err[200];

    fd_config_defaults(&c);
    snprintf(c.callsign, sizeof(c.callsign), "N0CALL"); /* signs */
    CHECK(set(&c, "profile 8", "radio_rate", "250000") == 0);
    CHECK(set(&c, "profile 8", "block_len", "256") == 0);
    CHECK(set(&c, "profile 8", "tx_buffer_us", "2000") == 0);
    fd_profile_params_get(&c, 8, &p);
    CHECK((p.set & (FD_PP_RADIO_RATE | FD_PP_BLOCK_LEN | FD_PP_TX_BUFFER))
          == (FD_PP_RADIO_RATE | FD_PP_BLOCK_LEN | FD_PP_TX_BUFFER));
    CHECK(p.radio_rate == 250000 && p.block_len == 256 &&
          p.tx_buffer_us == 2000);
    /* the [radio] keys are not a source of the profile keys */
    CHECK(set(&c, "radio", "radio_rate", "125000") == 0);
    fd_profile_params_get(&c, 1, &p);
    CHECK(!(p.set & FD_PP_RADIO_RATE) && p.radio_rate == 0);
    /* the ALSA period is fixed in the backend, no key sets it */
    CHECK(fd_config_set(&c, "profile 8", "period_frames", "128", err,
                        sizeof(err)) == -1);
    CHECK(fd_config_set(&c, "radio", "period_frames", "128", err,
                        sizeof(err)) == -1 && strstr(err, "unknown key"));
    CHECK(fd_config_set(&c, "profile 8", "block_len", "0", err,
                        sizeof(err)) == -1);
    CHECK(fd_config_set(&c, NULL, "profile 2.radio_rate", "125000", err,
                        sizeof(err)) == 0);
    fd_profile_params_get(&c, 2, &p);
    CHECK(p.radio_rate == 125000);
}

int main(void)
{
    test_builtin();
    test_order();
    test_hc();
    test_harq_lifetime();
    test_phy_stream();
    test_errors();
    test_file();
    test_radio_keys();
    printf("%s\n", failures ? "FAILED" : "ok");
    return failures ? 1 : 0;
}
