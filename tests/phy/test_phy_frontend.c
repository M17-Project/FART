/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Front end of a zero-IF transceiver (fart/frontend.h): the fault model,
 * the corrections, and the carrier function of the burst receivers.
 */
#include "fart/frontend.h"
#include "phy_test_util.h"

struct fe_ctx {
    const uint8_t *frame;
    size_t len;
    unsigned ok, bad, with_carrier;
    double car_i, car_q, snr;
};

static void fe_cb(void *user, const uint8_t *frame, size_t len,
                  const struct fart_phy_rx_meta *m)
{
    struct fe_ctx *c = user;
    if (!m->crc_ok || len != c->len || memcmp(frame, c->frame, len)) {
        c->bad++;
        return;
    }
    c->ok++;
    c->snr += m->snr_db;
    if (m->carrier_valid) {
        c->with_carrier++;
        c->car_i += m->carrier_i;
        c->car_q += m->carrier_q;
    }
}

/* Mean level of a burst of the profile. */
static double burst_rms(unsigned id)
{
    const struct fart_phy_profile *pr = fart_phy_profile_get(id);
    const struct fart_phy_linear_profile *lin = fart_phy_linear_profile_get(id);
    (void)pr;
    return lin ? lin->tx_rms : 1.0;
}

/*
 * Send `frames` bursts of profile id through the fault model `imp` with
 * the carrier offset cfo and the noise of Es/N0 esn0. p is the PHY (or
 * its wrapper) that sends and receives.
 */
static void run(fart_phy_t *p, unsigned id, struct fe_ctx *c,
                const struct fart_rf_impair *imp, double esn0, double cfo,
                unsigned frames, uint64_t seed)
{
    const struct fart_phy_profile *pr = fart_phy_profile_get(id);
    uint8_t fr[200];
    size_t a = p->ops->airtime(p, sizeof(fr));
    size_t gap = 300 * pr->k, n = gap + a + 64;
    fart_cf32_t *x = malloc(n * sizeof(*x));
    double var = fart_phy_profile_symbol_energy(id) / pow(10.0, esn0 / 10.0);
    double ph = 0;
    fart_sample_t t = 0;
    struct fart_rf_impair cfg = *imp;
    struct fart_rf_impair_state st;
    uint64_t s = seed;

    cfg.sample_rate = pr->sample_rate;
    fart_rf_impair_init(&st, &cfg);
    memset(c, 0, sizeof(*c));
    c->frame = fr;
    c->len = sizeof(fr);
    for (unsigned f = 0; f < frames; f++) {
        rng_bytes(&s, fr, sizeof(fr));
        memset(x, 0, n * sizeof(*x));
        p->ops->modulate(p, fr, sizeof(fr), x + gap, a);
        fart_rf_impair_tx(&st, x + gap, a);
        apply_cfo(x, n, cfo, pr->sample_rate, &ph);
        add_awgn(&s, x, n, var);
        fart_rf_impair_rx(&st, x, n);
        p->ops->receive(p, x, n, t);
        t += n;
    }
    free(x);
}

static fart_phy_t *open_phy(unsigned id, struct fe_ctx *c)
{
    struct fart_phy_config cfg = { .profile = id, .rx_cb = fe_cb,
                                   .rx_user = c };
    fart_phy_t *p = fart_phy_create(&cfg);
    if (!p) {
        fprintf(stderr, "cannot create profile %u\n", id);
        exit(1);
    }
    return p;
}

/* ------------------------------------------------------------------ */

static void test_model(void)
{
    /* image rejection of a gain error g and a phase error phi:
     * (1 + 2 g cos phi + g^2) / (1 - 2 g cos phi + g^2) */
    double g = pow(10.0, 1.0 / 20.0), ph = 3.0 * M_PI / 180.0;
    double irr = 10.0 * log10((1 + 2 * g * cos(ph) + g * g) /
                              (1 - 2 * g * cos(ph) + g * g));
    CHECK(fabs(fart_rf_image_rejection_db(1.0, 3.0) - irr) < 1e-6,
          "image rejection %.3f dB, expected %.3f",
          fart_rf_image_rejection_db(1.0, 3.0), irr);
    printf("image rejection: 0.5 dB 1 deg %.1f dB, 1 dB 3 deg %.1f dB\n",
           fart_rf_image_rejection_db(0.5, 1.0), irr);

    /* a tone at +f through the transmitter imbalance: image at -f with
     * this rejection; the LO leakage is the mean */
    struct fart_rf_impair cfg = { .tx_iq_gain_db = 1.0f, .tx_iq_phase_deg = 3.0f,
                                  .lo_leak_i = 0.1f, .lo_leak_q = -0.05f };
    struct fart_rf_impair_state st;
    enum { N = 4096 };
    static fart_cf32_t x[N];
    double complex up = 0, im = 0, dc = 0;
    fart_rf_impair_init(&st, &cfg);
    for (int i = 0; i < N; i++)
        x[i] = (fart_cf32_t)cexp(I * 2.0 * M_PI * 64.0 * i / N);
    fart_rf_impair_tx(&st, x, N);
    for (int i = 0; i < N; i++) {
        up += x[i] * cexp(-I * 2.0 * M_PI * 64.0 * i / N);
        im += x[i] * cexp(I * 2.0 * M_PI * 64.0 * i / N);
        dc += x[i];
    }
    CHECK(fabs(20.0 * log10(cabs(up) / cabs(im)) - irr) < 0.01,
          "image %.2f dB below the tone, expected %.2f",
          20.0 * log10(cabs(up) / cabs(im)), irr);
    CHECK(cabs(dc / N - (0.1 - 0.05 * I)) < 1e-5, "LO leakage level");

    /* Rapp: gain 1 for small signals, output never above the saturation
     * level; Saleh: gain 1 for small signals, a phase shift at high level */
    struct fart_rf_impair pa = { .pa_model = FART_RF_PA_RAPP,
                                 .pa_backoff_db = 6.0f, .pa_ref_rms = 0.5f };
    fart_cf32_t y[3] = { 0.001f, 1.0f, 100.0f };
    fart_rf_impair_init(&st, &pa);
    fart_rf_impair_tx(&st, y, 3);
    CHECK(fabsf(crealf(y[0]) - 0.001f) < 1e-6f, "Rapp small signal gain");
    CHECK(crealf(y[2]) <= st.pa_sat * 1.0001f && crealf(y[2]) > 0.99f * st.pa_sat,
          "Rapp saturation: %.4f, level %.4f", crealf(y[2]), st.pa_sat);
    CHECK(fabsf(st.pa_sat - 0.5f * powf(10.0f, 0.3f)) < 1e-4f, "back-off");
    pa.pa_model = FART_RF_PA_SALEH;
    y[0] = 0.001f;
    y[1] = st.pa_sat;
    fart_rf_impair_init(&st, &pa);
    fart_rf_impair_tx(&st, y, 2);
    CHECK(cabsf(y[0] - 0.001f) < 1e-5f, "Saleh small signal gain");
    CHECK(fabsf(cabsf(y[1]) - 0.5f * st.pa_sat) < 1e-3f * st.pa_sat,
          "Saleh: output at the saturation input is half the linear one");
    CHECK(cargf(y[1]) > 0.3f, "Saleh AM/PM: %.3f rad", cargf(y[1]));

    /* phase noise: the variance of the phase step gives the level */
    struct fart_rf_impair pn = { .sample_rate = 250000, .pn_dbc_hz = -80.0,
                                 .pn_offset_hz = 1e4, .seed = 5 };
    fart_rf_impair_init(&st, &pn);
    double want = 4.0 * M_PI * M_PI * 1e8 * 1e-8 / 250000.0;
    CHECK(fabs(st.pn_sigma * st.pn_sigma / want - 1.0) < 1e-6, "phase noise step");
}

static void test_shift_txdc(void)
{
    enum { N = 1000 };
    fart_cf32_t x[N], y[N];
    uint64_t s = 3;
    float ph = 0;
    for (int i = 0; i < N; i++)
        x[i] = y[i] = rng_cgauss(&s, 1.0);
    /* a quarter of the sample rate, in two pieces, and back: exact */
    fart_rf_shift(y, 333, 0.25, &ph);
    fart_rf_shift(y + 333, N - 333, 0.25, &ph);
    ph = 0;
    fart_rf_shift(y, N, -0.25, &ph);
    CHECK(memcmp(x, y, sizeof(x)) == 0, "shift by fs/4 and back is not exact");
    /* any other shift: a tone moves to the right place */
    for (int i = 0; i < N; i++)
        y[i] = 1.0f;
    ph = 0;
    fart_rf_shift(y, 500, 0.1, &ph);
    fart_rf_shift(y + 500, 500, 0.1, &ph);
    double err = 0;
    for (int i = 0; i < N; i++)
        err += cabs(y[i] - cexp(I * 2.0 * M_PI * 0.1 * i));
    CHECK(err / N < 1e-5, "shift by 0.1: error %.2e", err / N);

    struct fart_rf_txdc t;
    CHECK(fart_rf_txdc_parse(&t, "") == 0, "empty table");
    CHECK(fart_rf_txdc_parse(&t, "0.01:-0.02, -0.1:0.25") == 2, "two levels");
    CHECK(cabsf(fart_rf_txdc_get(&t, 1) - (-0.1f + 0.25f * I)) < 1e-7f &&
          fart_rf_txdc_get(&t, 2) == 0, "table values");
    CHECK(fart_rf_txdc_parse(&t, "1.1:0") < 0, "value out of range");
    CHECK(fart_rf_txdc_parse(&t, "0.1") < 0, "missing Q");
    CHECK(fart_rf_txdc_parse(&t, "0.1:0.1 0.2:0.2") < 0, "missing comma");
}

static void test_iqcomp(void)
{
    /* noise through a receiver with 1 dB and 3 degrees: the blind
     * estimate finds the correction, the image goes down by 20 dB */
    enum { N = 1 << 18 };
    fart_cf32_t *x = malloc(N * sizeof(*x));
    struct fart_rf_impair cfg = { .rx_iq_gain_db = 1.0f, .rx_iq_phase_deg = 3.0f };
    struct fart_rf_impair_state st;
    struct fart_rf_iqcomp q, fixed;
    uint64_t s = 11;
    double c2 = 0, p2 = 0;
    for (int i = 0; i < N; i++)
        x[i] = rng_cgauss(&s, 1.0);
    fart_rf_impair_init(&st, &cfg);
    fart_rf_impair_rx(&st, x, N);
    fart_rf_iqcomp_init(&q, 1e6);
    fart_rf_iqcomp_learn(&q, x, N);
    fart_rf_iqcomp_init(&fixed, 1e6);
    fart_rf_iqcomp_set(&fixed, 1.0, 3.0);
    printf("iqcomp: blind w = %.4f %+.4fj, exact %.4f %+.4fj (image "
           "rejection of the receiver %.1f dB)\n", crealf(q.w), cimagf(q.w),
           crealf(fixed.w), cimagf(fixed.w), fart_rf_iqcomp_irr_db(&fixed));
    CHECK(cabsf(q.w - fixed.w) < 0.006f, "blind estimate is off by %.4f",
          cabsf(q.w - fixed.w));
    fart_rf_iqcomp_apply(&q, x, N);
    for (int i = 0; i < N; i++) {
        c2 += creal((double complex)x[i] * x[i]);
        p2 += creal((double complex)x[i] * conjf(x[i]));
    }
    /* E[x^2] / E|x|^2 = 2 nu / mu about: -6 dB less than the image */
    CHECK(fabs(c2) / p2 < 0.01, "not circular after the correction: %.4f",
          fabs(c2) / p2);
    free(x);
}

/* The receiver reports the carrier of the transmitter, and decodes with
 * a carrier that stops the plain receiver. */
static void test_carrier(void)
{
    static const struct {
        unsigned id;
        double esn0;       /* 4 to 8 dB above the PER threshold */
        double leak_dbc;
        double cfo;
    } t[] = {
        { 1, 12.0, -4.0, 60.0 },
        { 1, 12.0, -10.0, -400.0 },
        { 10, 17.0, 0.0, 800.0 },
        { 11, 27.0, -4.0, -300.0 },
        { 4, 15.5, -4.0, 100.0 },
    };
    for (unsigned j = 0; j < sizeof(t) / sizeof(t[0]); j++) {
        struct fe_ctx c;
        double a0 = burst_rms(t[j].id) * pow(10.0, t[j].leak_dbc / 20.0);
        struct fart_rf_impair imp = {
            .lo_leak_i = (float)(a0 * cos(0.7 + j)),
            .lo_leak_q = (float)(a0 * sin(0.7 + j)),
        };
        unsigned ok_off;
        /* without the function: default */
        fart_phy_t *p = open_phy(t[j].id, &c);
        run(p, t[j].id, &c, &imp, t[j].esn0, t[j].cfo, 40, 100 + j);
        ok_off = c.ok;
        CHECK(c.with_carrier == 0, "carrier reported with the function off");
        CHECK(fart_phy_set_carrier_cancel(p, true) == 0, "set_carrier_cancel");
        run(p, t[j].id, &c, &imp, t[j].esn0, t[j].cfo, 40, 100 + j);
        double ci = c.with_carrier ? c.car_i / c.with_carrier : NAN;
        double cq = c.with_carrier ? c.car_q / c.with_carrier : NAN;
        double err = hypot(ci - imp.lo_leak_i, cq - imp.lo_leak_q);
        printf("profile %u, carrier %.0f dBc, cfo %+.0f Hz, Es/N0 %.0f dB: "
               "ok %u/40 off, %u/40 on; carrier %.4f %+.4fj, estimate %.4f "
               "%+.4fj; snr %.1f dB\n", t[j].id, t[j].leak_dbc, t[j].cfo,
               t[j].esn0, ok_off, c.ok, imp.lo_leak_i, imp.lo_leak_q, ci, cq,
               c.ok ? c.snr / c.ok : NAN);
        CHECK(c.ok == 40 && c.bad == 0, "profile %u: %u of 40 with the "
              "carrier function", t[j].id, c.ok);
        CHECK(c.with_carrier == c.ok, "carrier not reported");
        CHECK(err < 0.03 * a0 + 0.003, "profile %u: carrier estimate off by "
              "%.4f", t[j].id, err);
        /* the SNR estimate is that of the burst without the carrier */
        CHECK(c.ok && fabs(c.snr / c.ok - t[j].esn0) < 2.0,
              "profile %u: snr %.1f dB with the carrier", t[j].id,
              c.snr / c.ok);
        /* the 110 kHz 16-QAM burst with a 0 dBc carrier loses 2 to 10 of 40
         * without the function, depending on the seed */
        if (t[j].leak_dbc >= -4.0 && t[j].id != 1)
            CHECK(ok_off < 39, "profile %u: %u of 40 without the carrier "
                  "function: the test shows nothing", t[j].id, ok_off);
        p->ops->destroy(p);
    }
    /* a clean burst: the estimate is zero */
    {
        struct fe_ctx c;
        struct fart_rf_impair none = { 0 };
        fart_phy_t *p = open_phy(1, &c);
        fart_phy_set_carrier_cancel(p, true);
        run(p, 1, &c, &none, 15.0, 0.0, 30, 7);
        CHECK(c.ok == 30, "clean: %u of 30", c.ok);
        CHECK(c.ok && hypot(c.car_i, c.car_q) / c.ok < 0.003,
              "clean burst: carrier %.4f", hypot(c.car_i, c.car_q) / c.ok);
        p->ops->destroy(p);
    }
}

/* Low IF: carrier and receiver DC as strong as the burst are out of the
 * band; the wrapper keeps airtime and metadata. */
static void test_low_if(void)
{
    static const unsigned ids[] = { 1, 4 };
    for (unsigned j = 0; j < 2; j++) {
        struct fe_ctx c;
        unsigned id = ids[j];
        const struct fart_phy_profile *pr = fart_phy_profile_get(id);
        double a0 = burst_rms(id);
        struct fart_rf_impair imp = {
            .lo_leak_i = (float)a0, .rx_dc_q = (float)(0.5 * a0),
            .tx_iq_gain_db = 1.0f, .tx_iq_phase_deg = 3.0f,
        };
        struct fart_rf_config fc = { .low_if_hz = pr->sample_rate / 4.0 };
        fart_phy_t *in = open_phy(id, &c);
        size_t a = in->ops->airtime(in, 200);
        fart_phy_t *p = fart_phy_frontend_wrap(in, pr->sample_rate, &fc);
        CHECK(p != NULL, "wrap");
        if (!p)
            continue;
        CHECK(fart_phy_frontend_inner(p) == in, "inner");
        CHECK(p->ops->airtime(p, 200) == a, "airtime changed");
        run(p, id, &c, &imp, id == 1 ? 12.0 : 22.0, 150.0, 40, 40 + j);
        printf("profile %u, low IF %.0f Hz, carrier 0 dBc, RX DC -6 dBc, "
               "I/Q 1 dB 3 deg: ok %u/40\n", id, fc.low_if_hz, c.ok);
        CHECK(c.ok == 40, "profile %u low IF: %u of 40", id, c.ok);
        p->ops->destroy(p);
    }
    /* the band must fit */
    {
        struct fe_ctx c;
        struct fart_rf_config fc = { .low_if_hz = 25000.0 };
        fart_phy_t *in = open_phy(1, &c);
        CHECK(fart_phy_frontend_wrap(in, 62500, &fc) == NULL,
              "21.5 kHz at 25 kHz in 62.5 kS/s must not fit");
        in->ops->destroy(in);
    }
}

int main(void)
{
    test_model();
    test_shift_txdc();
    test_iqcomp();
    test_carrier();
    test_low_if();
    if (test_failures) {
        printf("%d failures\n", test_failures);
        return 1;
    }
    printf("PASS\n");
    return 0;
}
