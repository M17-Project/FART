/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fart-channeld configuration parser and rule precedence. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "config.h"
#include "harness.h"

static int load_text(struct ch_config *c, const char *text, char *err,
                     size_t errlen)
{
    char path[] = "/tmp/fart-chcfg-XXXXXX";
    int fd = mkstemp(path), rc;
    FILE *f;

    if (fd < 0)
        return -1;
    f = fdopen(fd, "w");
    fputs(text, f);
    fclose(f);
    rc = ch_config_load(c, path, err, errlen);
    unlink(path);
    return rc;
}

int main(void)
{
    struct ch_config c;
    struct ch_link_params p;
    struct ch_station_params sp;
    char err[256];
    fart_cf32_t z;
    fart_cf32_t taps[CH_MAX_TAPS];
    uint32_t nt;
    char a[CH_NAME_MAX], b[CH_NAME_MAX];
    bool both;

    /* Values. */
    CHECK(ch_parse_complex("0.5", &z, NULL) == 0 && z == 0.5f);
    CHECK(ch_parse_complex("0.5-0.25j", &z, NULL) == 0 &&
          z == 0.5f - 0.25f * I);
    CHECK(ch_parse_complex("-2j", &z, NULL) == 0 && z == -2.0f * I);
    CHECK(ch_parse_complex("1e-1+1e-1i", &z, NULL) == 0 &&
          cabsf(z - (0.1f + 0.1f * I)) < 1e-7f);
    CHECK(ch_parse_complex("j", &z, NULL) < 0);
    CHECK(ch_parse_taps("1, 0.3-0.1j 0.05j", taps, &nt) == 0 && nt == 3);
    CHECK(taps[2] == 0.05f * I);
    CHECK(ch_parse_taps("1 x", taps, &nt) < 0);
    {
        double d;
        CHECK(ch_parse_db("none", &d) == 0 && isinf(d) && d < 0);
        CHECK(ch_parse_db("-3.5", &d) == 0 && d == -3.5);
        CHECK(ch_parse_db("loud", &d) < 0);
    }
    CHECK(ch_parse_link_spec("A -> B", a, b, &both) > 0 && !both &&
          !strcmp(a, "A") && !strcmp(b, "B"));
    CHECK(ch_parse_link_spec("node-1<->node-2", a, b, &both) > 0 && both &&
          !strcmp(a, "node-1") && !strcmp(b, "node-2"));
    CHECK(ch_parse_link_spec("A B", a, b, &both) < 0);

    /* Defaults. */
    ch_config_defaults(&c);
    CHECK(ch_config_finish(&c, err, sizeof(err)) == 0);
    CHECK(c.sample_rate == 250000 && c.block_len == 500);
    CHECK(!strcmp(c.control_path, "fart-channel.sock.ctl"));
    ch_config_link(&c, "A", "B", &p);
    CHECK(p.gain_db == 0.0 && p.delay == 0 && p.ntaps == 0 &&
          p.fading == CH_FADE_NONE);
    ch_config_free(&c);

    /* A file with all section kinds and precedence. */
    ch_config_defaults(&c);
    CHECK(load_text(&c,
        "# comment\n"
        "[medium]\n"
        "sample_rate = 125000 ; 125 kS/s\n"
        "block_ms = 1\n"
        "mode = freerun\n"
        "noise_dbfs = none\n"
        "[link * -> *]\n"
        "gain_db = -3\n"
        "[link * -> C]\n"
        "gain_db = -10\n"
        "delay = 4\n"
        "[link A <-> C]\n"
        "gain_db = none\n"
        "[link B -> *]\n"
        "fading = ge\n"
        "ge_bad_db = -20\n"
        "[link A -> D]\n"
        "fading = rice\n"
        "rice_k = 6\n"
        "doppler_hz = 3.5\n"
        "ramp_db = -30\n"
        "ramp_ms = 120000\n"
        "ramp_start_ms = 5000\n"
        "[station A]\n"
        "cfo_hz = -250.5\n",
        err, sizeof(err)) == 0);
    CHECK(ch_config_finish(&c, err, sizeof(err)) == 0);
    CHECK(c.sample_rate == 125000 && c.block_len == 125);
    CHECK(c.mode == CH_MODE_FREERUN && isinf(c.noise_dbfs));
    ch_config_link(&c, "A", "B", &p);
    CHECK(p.gain_db == -3.0);
    ch_config_link(&c, "B", "C", &p);
    CHECK(p.gain_db == -10.0 && p.delay == 4 && p.fading == CH_FADE_GE &&
          p.ge_bad_db == -20.0);
    ch_config_link(&c, "A", "D", &p);
    CHECK(p.fading == CH_FADE_RICE && p.rice_k == 6.0 &&
          p.doppler_hz == 3.5 && p.ramp_db == -30.0 &&
          p.ramp_ms == 120000.0 && p.ramp_start_ms == 5000.0);
    ch_config_link(&c, "A", "B", &p);
    CHECK(p.fading == CH_FADE_NONE && p.doppler_hz == 2.0 &&
          p.ramp_ms == 0.0);
    ch_config_link(&c, "A", "C", &p);
    CHECK(isinf(p.gain_db) && p.delay == 4);
    ch_config_link(&c, "C", "A", &p);
    CHECK(isinf(p.gain_db) && p.delay == 0);
    ch_config_station(&c, "A", &sp);
    CHECK(sp.cfo_hz == -250.5 && isnan(sp.noise_dbfs));
    ch_config_station(&c, "B", &sp);
    CHECK(sp.cfo_hz == 0.0);

    /* Runtime rules win over file rules, also less specific ones. */
    {
        struct ch_link_rule *r = ch_config_add_link(&c, "*", "*", true);
        CHECK(ch_link_rule_set(r, "gain_db", "-1", err, sizeof(err)) == 0);
        ch_config_link(&c, "A", "C", &p);
        CHECK(p.gain_db == -1.0 && p.delay == 4);
        ch_config_drop_runtime(&c, NULL, NULL);
        ch_config_link(&c, "A", "C", &p);
        CHECK(isinf(p.gain_db));
    }
    ch_config_free(&c);

    /* Errors carry file and line. */
    ch_config_defaults(&c);
    CHECK(load_text(&c, "[medium]\nsample_rate = 1\nfoo = 2\n", err,
                    sizeof(err)) < 0);
    CHECK(strstr(err, ":3: unknown medium key 'foo'") != NULL);
    ch_config_free(&c);
    ch_config_defaults(&c);
    CHECK(load_text(&c, "[link A B]\n", err, sizeof(err)) < 0);
    ch_config_free(&c);
    ch_config_defaults(&c);
    CHECK(load_text(&c, "[link A -> B]\ndelay = 99999999\n", err,
                    sizeof(err)) < 0);
    ch_config_free(&c);
    ch_config_defaults(&c);
    c.sample_rate = 500000;
    c.block_ms = 100; /* 50000 samples: too big */
    CHECK(ch_config_finish(&c, err, sizeof(err)) < 0);
    ch_config_free(&c);

    /* The example files in the repository load. */
    {
        const char *files[] = { "clean", "noisy", "hidden", "fading" };
        for (unsigned i = 0; i < 4; i++) {
            char path[512];
            snprintf(path, sizeof(path), "%s/configs/medium-%s.ini",
                     SOURCE_DIR, files[i]);
            ch_config_defaults(&c);
            if (ch_config_load(&c, path, err, sizeof(err)) < 0 ||
                ch_config_finish(&c, err, sizeof(err)) < 0) {
                fprintf(stderr, "%s\n", err);
                th_failures++;
            }
            ch_config_free(&c);
        }
    }
    return th_result("channeld_config");
}
