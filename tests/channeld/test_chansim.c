/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * libfartchannel (chansim.h) against fart-channeld: the same link, seed
 * and parameters must give the same samples, bit for bit, also with gaps
 * in the transmission, blanked blocks of the receiver and a run split over
 * two calls. Plus the plain properties of the
 * library: the FIR response, the noise power, the errors of ch_sim_set.
 * Usage: test_channeld_chansim TEST_NAME
 */
#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "chansim.h"
#include "harness.h"

#define L 128u
#define NBLK 1500u

/* TX of station A in step k of the medium (LCG symbols) */
static void tx_block(uint64_t *s, fart_cf32_t *x)
{
    for (unsigned i = 0; i < L; i++) {
        *s = *s * 6364136223846793005ull + 1442695040888963407ull;
        x[i] = (float)M_SQRT1_2 * (((*s >> 33) & 1 ? 1.0f : -1.0f) +
                                   I * ((*s >> 34) & 1 ? 1.0f : -1.0f));
    }
}

static bool a_keyed(unsigned k) { return k % 5 != 4; }
static bool b_keyed(unsigned k) { return k % 11 == 10; }

struct kv {
    const char *sec, *key, *val;
};

/* Run the medium with `ini` and the library with `kv`; compare. */
static void compare(const char *ini, const struct kv *kv, size_t nkv)
{
    static fart_cf32_t med[NBLK + 1][L], tx[NBLK + 1][L], lib[NBLK + 1][L];
    static uint8_t ton[NBLK + 1], ron[NBLK + 1];
    static const fart_cf32_t half[L] = { 0.5f };
    struct th_chan c;
    fart_radio_t *r[2];
    struct fart_radio_block b[2];
    const char *n[] = { "A", "B" };
    const char *args[] = { "-S", "5", NULL };
    uint64_t s = 12345;
    struct ch_sim *sim;
    char err[128];
    size_t bad = 0;

    if (th_chan_start(&c, ini, args) < 0 || th_open(&c, r, n, 2) < 0) {
        th_failures++;
        return;
    }
    /* Library block k is medium block k: the stations join at block 1,
     * so block 0 has no TX, and TX of step k is medium block k + 1. */
    memset(tx[0], 0, sizeof(tx[0]));
    ton[0] = 0;
    ron[0] = 1;
    for (unsigned k = 0; k < NBLK; k++) {
        const fart_cf32_t *t[2] = { NULL, NULL };
        tx_block(&s, tx[k + 1]);
        if (a_keyed(k))
            t[0] = tx[k + 1];
        if (b_keyed(k))
            t[1] = half;
        ton[k + 1] = a_keyed(k);
        ron[k + 1] = !b_keyed(k);
        CHECK(th_step(r, 2, t, b) == 0);
        if (b[1].blanked)
            memset(med[k], 0, sizeof(med[k]));
        else
            memcpy(med[k], b[1].iq, sizeof(med[k]));
    }
    fart_radio_close(r[0]);
    fart_radio_close(r[1]);
    CHECK(th_chan_stop(&c) == 0);

    sim = ch_sim_new(62500, L, 5, "A", "B");
    CHECK(sim != NULL);
    if (!sim)
        return;
    for (size_t i = 0; i < nkv; i++) {
        int rc = ch_sim_set(sim, kv[i].sec, kv[i].key, kv[i].val, err,
                            sizeof(err));
        if (rc)
            fprintf(stderr, "%s %s: %s\n", kv[i].key, kv[i].val, err);
        CHECK(rc == 0);
    }
    /* in two calls, so that the state carries over */
    CHECK(ch_sim_run(sim, tx[0], ton, ron, lib[0], 700) == 0);
    CHECK(ch_sim_run(sim, tx[700], ton + 700, ron + 700, lib[700],
                     NBLK - 700) == 0);
    CHECK(ch_sim_blocks(sim) == NBLK);
    for (unsigned k = 0; k < NBLK; k++)
        if (memcmp(med[k], lib[k], sizeof(med[k])))
            bad++;
    if (bad)
        fprintf(stderr, "%zu of %u blocks differ\n", bad, NBLK);
    CHECK(bad == 0);
    ch_sim_free(sim);
}

#define MED "[medium]\nmode = freerun\nsample_rate = 62500\nblock_len = 128\n" \
            "stats_interval_s = 0\nwait_stations = 2\n"

static void t_medium_all(void)
{
    static const struct kv kv[] = {
        { "medium", "noise_dbfs", "-40" },
        { "link", "gain_db", "-6" }, { "link", "delay", "5" },
        { "link", "fir", "0.9, 0.3-0.2j, -0.1+0.05j" },
        { "link", "fading", "rice" }, { "link", "doppler_hz", "20" },
        { "link", "rice_k", "2" }, { "link", "ramp_db", "-6" },
        { "link", "ramp_ms", "2000" }, { "link", "ramp_start_ms", "1000" },
        { "tx", "cfo_hz", "321.5" }, { "tx", "lo_leak_i", "0.01" },
        { "tx", "lo_leak_q", "-0.02" }, { "tx", "tx_iq_gain_db", "0.5" },
        { "tx", "tx_iq_phase_deg", "2" },
        { "rx", "rx_iq_gain_db", "-0.3" }, { "rx", "rx_iq_phase_deg", "1.5" },
        { "rx", "rx_dc_i", "0.003" }, { "rx", "rx_dc_q", "0.001" },
        { "rx", "phase_noise_dbc", "-90" },
        { "rx", "impulse_rate_hz", "200" }, { "rx", "impulse_us", "100" },
        { "rx", "impulse_dbfs", "-20" }, { "rx", "qrm_kind", "fm" },
        { "rx", "qrm_dbfs", "-30" }, { "rx", "qrm_offset_hz", "5000" },
        { "rx", "qrm_dev_hz", "2000" }, { "rx", "qrm_on_ms", "30" },
        { "rx", "qrm_period_ms", "70" },
    };
    compare(MED "noise_dbfs = -40\n"
            "[link A -> B]\ngain_db = -6\ndelay = 5\n"
            "fir = 0.9, 0.3-0.2j, -0.1+0.05j\n"
            "fading = rice\ndoppler_hz = 20\nrice_k = 2\n"
            "ramp_db = -6\nramp_ms = 2000\nramp_start_ms = 1000\n"
            "[station A]\ncfo_hz = 321.5\nlo_leak_i = 0.01\nlo_leak_q = -0.02\n"
            "tx_iq_gain_db = 0.5\ntx_iq_phase_deg = 2\n"
            "[station B]\nrx_iq_gain_db = -0.3\nrx_iq_phase_deg = 1.5\n"
            "rx_dc_i = 0.003\nrx_dc_q = 0.001\nphase_noise_dbc = -90\n"
            "impulse_rate_hz = 200\nimpulse_us = 100\nimpulse_dbfs = -20\n"
            "qrm_kind = fm\nqrm_dbfs = -30\nqrm_offset_hz = 5000\n"
            "qrm_dev_hz = 2000\nqrm_on_ms = 30\nqrm_period_ms = 70\n",
            kv, sizeof(kv) / sizeof(kv[0]));
}

static void t_medium_ge(void)
{
    static const struct kv kv[] = {
        { "medium", "noise_dbfs", "-30" },
        { "link", "fading", "gilbert-elliott" }, { "link", "ge_good_ms", "40" },
        { "link", "ge_bad_ms", "15" }, { "link", "ge_bad_db", "-20" },
        { "link", "delay", "300" },
        { "rx", "qrm_kind", "noise" }, { "rx", "qrm_dbfs", "-30" },
        { "rx", "qrm_on_ms", "5" }, { "rx", "qrm_period_ms", "50" },
        { "rx", "noise_dbfs", "-33" },
    };
    compare(MED "noise_dbfs = -30\n"
            "[link A -> B]\nfading = gilbert-elliott\nge_good_ms = 40\n"
            "ge_bad_ms = 15\nge_bad_db = -20\ndelay = 300\n"
            "[station B]\nqrm_kind = noise\nqrm_dbfs = -30\nqrm_on_ms = 5\n"
            "qrm_period_ms = 50\nnoise_dbfs = -33\n",
            kv, sizeof(kv) / sizeof(kv[0]));
}

static void t_medium_rayleigh(void)
{
    static const struct kv kv[] = {
        { "medium", "noise_dbfs", "-50" },
        { "link", "fading", "rayleigh" }, { "link", "doppler_hz", "50" },
        { "link", "fir", "0.5j, 0.5" },
        { "rx", "qrm_kind", "carrier" }, { "rx", "qrm_dbfs", "-25" },
        { "rx", "qrm_offset_hz", "-7000" },
    };
    compare(MED "noise_dbfs = -50\n"
            "[link A -> B]\nfading = rayleigh\ndoppler_hz = 50\n"
            "fir = 0.5j, 0.5\n"
            "[station B]\nqrm_kind = carrier\nqrm_dbfs = -25\n"
            "qrm_offset_hz = -7000\n",
            kv, sizeof(kv) / sizeof(kv[0]));
}

/* Impulse through delay and taps, no noise: exact taps at the delay. */
static void t_fir(void)
{
    struct ch_sim *s = ch_sim_new(62500, 64, 1, NULL, NULL);
    static fart_cf32_t x[3 * 64], y[3 * 64];
    const fart_cf32_t taps[3] = { 0.9f, 0.3f - 0.2f * I, -0.1f + 0.05f * I };
    char err[64];

    CHECK(ch_sim_set(s, "medium", "noise_dbfs", "none", err, sizeof(err)) == 0);
    CHECK(ch_sim_set(s, "link", "delay", "70", err, sizeof(err)) == 0);
    CHECK(ch_sim_set(s, "link", "gain_db", "-6.0206", err, sizeof(err)) == 0);
    CHECK(ch_sim_set(s, "link", "fir", "0.9, 0.3-0.2j, -0.1+0.05j", err,
                     sizeof(err)) == 0);
    x[3] = 1.0f;
    CHECK(ch_sim_run(s, x, NULL, NULL, y, 3) == 0);
    for (unsigned n = 0; n < 3 * 64; n++) {
        fart_cf32_t want = n >= 73 && n < 76 ? 0.5f * taps[n - 73] : 0.0f;
        CHECK(cabsf(y[n] - want) < 1e-6f);
    }
    ch_sim_free(s);
}

/* Noise power per complex sample and the split into I and Q. */
static void t_noise(void)
{
    struct ch_sim *s = ch_sim_new(62500, 1000, 3, NULL, NULL);
    static fart_cf32_t x[200 * 1000], y[200 * 1000];
    double pi = 0, pq = 0, cr = 0;
    char err[64];

    CHECK(ch_sim_set(s, "medium", "noise_dbfs", "-20", err, sizeof(err)) == 0);
    CHECK(ch_sim_run(s, x, NULL, NULL, y, 200) == 0);
    for (size_t n = 0; n < 200 * 1000; n++) {
        pi += crealf(y[n]) * crealf(y[n]);
        pq += cimagf(y[n]) * cimagf(y[n]);
        cr += crealf(y[n]) * cimagf(y[n]);
    }
    pi /= 2e5;
    pq /= 2e5;
    cr /= 2e5;
    CHECK_NEAR(pi + pq, 0.01, 0.01 * 0.01);       /* 4.5 sigma */
    CHECK_NEAR(pi, 0.005, 0.005 * 0.015);
    CHECK_NEAR(cr, 0.0, 0.005 * 0.015);
    ch_sim_free(s);
}

static void t_errors(void)
{
    struct ch_sim *s = ch_sim_new(62500, 64, 1, NULL, NULL);
    char err[128] = "";

    CHECK(ch_sim_new(0, 64, 1, NULL, NULL) == NULL);
    CHECK(ch_sim_new(62500, 64, 1, "A", "A") == NULL);
    CHECK(ch_sim_set(s, "link", "fading", "sometimes", err, sizeof(err)) < 0);
    CHECK(err[0] != 0);
    CHECK(ch_sim_set(s, "medium", "seed", "3", err, sizeof(err)) < 0);
    CHECK(ch_sim_set(s, "nowhere", "gain_db", "3", err, sizeof(err)) < 0);
    CHECK(ch_sim_set(s, "rx", "bogus_key", "3", err, sizeof(err)) < 0);
    CHECK(ch_sim_api_version() == CH_SIM_API_VERSION);
    ch_sim_free(s);
}

static const struct {
    const char *name;
    void (*fn)(void);
} tests[] = {
    { "medium_all", t_medium_all },
    { "medium_ge", t_medium_ge },
    { "medium_rayleigh", t_medium_rayleigh },
    { "fir", t_fir },
    { "noise", t_noise },
    { "errors", t_errors },
};

int main(int argc, char **argv)
{
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++)
        if (argc < 2 || !strcmp(argv[1], tests[i].name)) {
            tests[i].fn();
            if (argc >= 2)
                return th_result(tests[i].name);
        }
    return th_result("chansim");
}
