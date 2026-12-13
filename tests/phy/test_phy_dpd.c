/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Lookup table predistortion (fart/dpd.h): table file, measured PA
 * table, alignment of an observation, the learning through a PA table
 * with an observation receiver that has its own oscillator, and the
 * learning through the Rapp PA of the RF fault model.
 */
#include "fart/dpd.h"
#include "fart/frontend.h"
#include "phy_test_util.h"

static FILE *text(const char *s)
{
    FILE *f = tmpfile();
    fputs(s, f);
    rewind(f);
    return f;
}

static int read_str(struct fart_dpd_set *s, const char *str)
{
    char err[160];
    FILE *f = text(str);
    int r = fart_dpd_set_read(s, f, err, sizeof(err));
    fclose(f);
    return r;
}

static void test_file(void)
{
    struct fart_dpd_set s, r;
    uint64_t rs = 7;
    FILE *f;
    char err[160];

    fart_dpd_set_init(&s);
    CHECK(fart_dpd_set_get(&s, 0) == NULL, "empty set has no table");
    fart_rf_dpd_init(&s.lut[2], 16, 1.0f, 1.8f);
    fart_rf_dpd_init(&s.lut[5], 4, 0.8f, 1.2f);
    s.have[2] = s.have[5] = true;
    for (unsigned k = 0; k <= 16; k++)
        s.lut[2].g[k] = (fart_cf32_t)((1.0 + 0.3 * rng_unit(&rs)) *
                                      cexp(I * 0.1 * (rng_unit(&rs) - 0.5)));
    f = tmpfile();
    CHECK(fart_dpd_set_write(&s, f, "test") == 0, "write");
    rewind(f);
    CHECK(fart_dpd_set_read(&r, f, err, sizeof(err)) == 2, "read back: %s",
          err);
    fclose(f);
    CHECK(fart_dpd_set_get(&r, 2) && fart_dpd_set_get(&r, 5) &&
          !fart_dpd_set_get(&r, 3), "levels 2 and 5");
    CHECK(r.lut[2].nbins == 16 && fabsf(r.lut[2].max_in - 1.0f) < 1e-4f &&
          fabsf(r.lut[2].lim_in - 1.8f) < 1e-4f, "header of level 2");
    double emax = 0;
    for (unsigned k = 0; k <= 16; k++) {
        double e = cabsf(r.lut[2].g[k] - s.lut[2].g[k]);
        if (e > emax)
            emax = e;
    }
    CHECK(emax < 2e-4, "gains survive the text form (error %g)", emax);
    CHECK(r.lut[5].nbins == 4 && cabsf(r.lut[5].g[4] - 1.0f) < 1e-4f,
          "level 5 is the identity");

    /* bad files */
    CHECK(read_str(&r, "") < 0, "empty file");
    CHECK(read_str(&r, "fart-dpd 2\n") < 0, "unknown version");
    CHECK(read_str(&r, "fart-dpd 1\n# nothing\n") == 0, "no tables is valid");
    CHECK(read_str(&r, "fart-dpd 1\nlevel 0 bins 2 max 1 lim 1.5\n"
                       "0 0 0\n1 0 0\n2 0.5 -3\n") == 1, "a small table");
    CHECK(cabsf(r.lut[0].g[2]) > 1.05f && cargf(r.lut[0].g[2]) < -0.04f,
          "gain and phase of the last row");
    CHECK(read_str(&r, "fart-dpd 1\nlevel 0 bins 2 max 1 lim 1.5\n"
                       "0 0 0\n1 0 0\n") < 0, "a row missing");
    CHECK(read_str(&r, "fart-dpd 1\nlevel 0 bins 2 max 1 lim 1.5\n"
                       "0 0 0\n2 0 0\n1 0 0\n") < 0, "rows out of order");
    CHECK(read_str(&r, "fart-dpd 1\nlevel 12 bins 2 max 1 lim 1.5\n"
                       "0 0 0\n1 0 0\n2 0 0\n") < 0, "level out of range");
    CHECK(read_str(&r, "fart-dpd 1\nlevel 0 bins 1 max 1 lim 1.5\n"
                       "0 0 0\n1 0 0\n") < 0, "one bin");
    CHECK(read_str(&r, "fart-dpd 1\nlevel 0 bins 2 max 0 lim 1.5\n"
                       "0 0 0\n1 0 0\n2 0 0\n") < 0, "max 0");
    CHECK(read_str(&r, "fart-dpd 1\nlevel 0 bins 2 max 1 lim 1.5\n"
                       "0 0 0\n1 0 0\n2 50 0\n") < 0, "gain of 50 dB");
    CHECK(read_str(&r, "fart-dpd 1\nlevel 0 bins 2 max 1 lim 1.5\n"
                       "0 0 0\n1 0 0\n2 0 0\nlevel 0 bins 2 max 1 lim 1.5\n"
                       "0 0 0\n1 0 0\n2 0 0\n") < 0, "a level twice");
    CHECK(fart_dpd_set_load(&r, "/nonexistent/x.dpd", err, sizeof(err)) < 0,
          "missing file");

    /* the peak of a table is limited by lim */
    fart_rf_dpd_init(&s.lut[0], 8, 1.0f, 1.3f);
    for (unsigned k = 0; k <= 8; k++)
        s.lut[0].g[k] = 1.0f + 0.1f * (float)k;
    float pk = fart_dpd_peak(&s.lut[0], 1.0f);
    CHECK(fabsf(pk - 1.3f) < 1e-3f, "peak %.3f at the limit 1.3", pk);
    fart_rf_dpd_init(&s.lut[0], 8, 1.0f, 3.0f);
    pk = fart_dpd_peak(&s.lut[0], 1.0f);
    CHECK(fabsf(pk - 1.0f) < 1e-3f, "identity: peak %.3f", pk);
}

static const char *pa_text =
    "fart-pa 1\n"
    "# a PA that compresses by 3 dB at -10 dB and then saturates\n"
    "gain_db 50\n"
    "-40 0 0\n"
    "-20 0 0\n"
    "-10 -3 -5\n";

static void test_pa_table(void)
{
    struct fart_pa_table t;
    char err[160];
    FILE *f = text(pa_text);

    CHECK(fart_pa_table_read(&t, f, err, sizeof(err)) == 3, "read: %s", err);
    fclose(f);
    CHECK(t.gain_db == 50, "linear gain");
    CHECK(cabsf(fart_pa_table_gain(&t, -60) - 1.0f) < 1e-6f, "below the table");
    fart_cf32_t g = fart_pa_table_gain(&t, -15);
    CHECK(fabs(20 * log10(cabsf(g)) + 1.5) < 1e-3 &&
          fabs(cargf(g) * 180 / M_PI + 2.5) < 1e-3, "interpolation");
    /* saturation: the output above the last row is that of the last row */
    double o1 = -10 + 20 * log10(cabsf(fart_pa_table_gain(&t, -10)));
    double o2 = -4 + 20 * log10(cabsf(fart_pa_table_gain(&t, -4)));
    CHECK(fabs(o1 - o2) < 1e-3, "saturated output %.3f %.3f", o1, o2);
    fart_cf32_t x[2] = { 0.1f, 0.0f };
    fart_pa_table_apply(&t, -10, x, 2);
    CHECK(cabsf(x[0] - 0.1f) < 1e-6f && x[1] == 0, "linear part at |x| 0.1");

    f = text("fart-pa 1\ngain_db 50\n-10 0 0\n-20 0 0\n");
    CHECK(fart_pa_table_read(&t, f, err, sizeof(err)) < 0, "falling drive");
    fclose(f);
    f = text("fart-pa 1\n-10 0 0\n-5 0 0\n");
    CHECK(fart_pa_table_read(&t, f, err, sizeof(err)) < 0, "no gain line");
    fclose(f);
}

/* A burst of profile 4 (16-QAM), n samples of the burst in x. */
static size_t qam_burst(fart_phy_t *p, uint64_t *rs, fart_cf32_t *x)
{
    uint8_t fr[300];
    rng_bytes(rs, fr, sizeof(fr));
    size_t a = p->ops->airtime(p, sizeof(fr));
    p->ops->modulate(p, fr, sizeof(fr), x, a);
    return a;
}

static void test_align(void)
{
    struct fart_phy_config cfg = { .sample_rate = 62500, .profile = 4 };
    fart_phy_t *p = fart_phy_create(&cfg);
    fart_cf32_t *x = malloc(4000 * sizeof(*x));
    fart_cf32_t *y = malloc(4400 * sizeof(*y));
    fart_cf32_t *o = malloc(4000 * sizeof(*o));
    uint64_t rs = 11;
    size_t n = qam_burst(p, &rs, x);
    struct fart_dpd_align_info ai;

    CHECK(n < 4000, "burst fits");
    frac_resample(x, n, 37.3, 0, y, n + 300);
    for (size_t i = 0; i < n + 300; i++)
        y[i] *= (fart_cf32_t)(0.4 * cexp(I * (1.0 + 2.0 * M_PI * 0.004 * i)));
    add_awgn(&rs, y, n + 300, 0.16 * 0.185 * 1e-4);
    CHECK(fart_dpd_align(x, n, y, n + 300, 200, o, &ai) == 0, "align");
    CHECK(fabs(ai.delay - 37.3) < 0.05, "delay %.3f", ai.delay);
    CHECK(fabs(ai.cfo - 0.004) < 2e-6, "cfo %.6f", ai.cfo);
    CHECK(fabs(cabsf(ai.gain) - 0.4) < 0.01, "gain %.3f", cabsf(ai.gain));
    CHECK(ai.nmse_db < -30, "nmse after alignment %.1f dB", ai.nmse_db);
    CHECK(fart_dpd_align(x, n, y, n + 100, 200, o, &ai) < 0,
          "recording too short");
    free(x);
    free(y);
    free(o);
    p->ops->destroy(p);
}

/* In-band error of y against x after the best gain, dB. */
static double nmse(const fart_cf32_t *x, const fart_cf32_t *y, size_t n)
{
    double complex num = 0;
    double den = 0, e = 0;
    for (size_t i = 0; i < n; i++) {
        num += (double complex)y[i] * conj((double complex)x[i]);
        den += crealf(x[i] * conjf(x[i]));
    }
    double complex g = num / den;
    for (size_t i = 0; i < n; i++) {
        double complex d = (double complex)y[i] - g * x[i];
        e += creal(d * conj(d));
    }
    return 10 * log10(e / (creal(g * conj(g)) * den));
}

/*
 * The learning loop of the bench: a burst through the predistorter and a
 * PA table near its knee, observed by a second station with a carrier
 * offset, delay and noise, aligned, and learned. The error after the PA
 * must fall by more than 10 dB, and the table must survive the file.
 */
static void test_learn(void)
{
    struct fart_phy_config cfg = { .sample_rate = 62500, .profile = 4 };
    fart_phy_t *p = fart_phy_create(&cfg);
    struct fart_pa_table t;
    struct fart_dpd_set set;
    char err[160];
    FILE *f = text("fart-pa 1\ngain_db 50\n-40 0 0\n-24 0 0\n-18 -0.5 -2\n"
                   "-14 -2 -6\n-12 -3.5 -9\n");
    const double drive = -13;
    fart_cf32_t *x = malloc(4000 * sizeof(*x)), *u = malloc(4000 * sizeof(*u));
    fart_cf32_t *y = malloc(4400 * sizeof(*y)), *o = malloc(4000 * sizeof(*o));
    uint64_t rs = 3;
    double e0 = 0, e1 = 0;

    CHECK(fart_pa_table_read(&t, f, err, sizeof(err)) == 5, "pa: %s", err);
    fclose(f);
    fart_dpd_set_init(&set);
    struct fart_rf_dpd *d = &set.lut[1];
    set.have[1] = true;
    fart_rf_dpd_init(d, 32, 1.0f, 1.9f);
    for (int it = 0; it < 9; it++) {
        size_t n = qam_burst(p, &rs, x);
        memcpy(u, x, n * sizeof(*u));
        fart_rf_dpd_apply(d, u, n);
        fart_pa_table_apply(&t, drive, u, n);
        if (it == 0)
            e0 = nmse(x, u, n);
        if (it == 8) {
            e1 = nmse(x, u, n);
            break;
        }
        frac_resample(u, n, 20.6, 0, y, n + 100);
        for (size_t i = 0; i < n + 100; i++)
            y[i] *= (fart_cf32_t)(0.2 * cexp(I * (2.0 * M_PI * 0.003 * i)));
        add_awgn(&rs, y, n + 100, 0.04 * 0.185 * pow(10.0, -3.6));
        struct fart_dpd_align_info ai;
        CHECK(fart_dpd_align(x, n, y, n + 100, 60, o, &ai) == 0, "align");
        fart_rf_dpd_learn(d, x, o, n);
    }
    CHECK(e1 < e0 - 10, "error after the PA %.1f dB -> %.1f dB", e0, e1);
    /* the learned table through the file gives the same error */
    FILE *g = tmpfile();
    struct fart_dpd_set back;
    fart_dpd_set_write(&set, g, NULL);
    rewind(g);
    CHECK(fart_dpd_set_read(&back, g, err, sizeof(err)) == 1, "read: %s",
          err);
    fclose(g);
    {
        size_t n = qam_burst(p, &rs, x);
        memcpy(u, x, n * sizeof(*u));
        fart_rf_dpd_apply(fart_dpd_set_get(&back, 1), u, n);
        fart_pa_table_apply(&t, drive, u, n);
        double e2 = nmse(x, u, n);
        CHECK(e2 < e0 - 10, "error with the table from the file %.1f dB",
              e2);
    }
    free(x);
    free(u);
    free(y);
    free(o);
    p->ops->destroy(p);
}

/*
 * The learning loop through the PA model of the RF fault model
 * (fart/frontend.h): through a Rapp PA with 6 dB of back-off the
 * predistorter brings the error of the loop-back below -35 dB, from
 * about -26 dB without it.
 */
static void test_rapp(void)
{
    const unsigned id = 11;
    struct fart_phy_config cfg = {
        .sample_rate = fart_phy_profile_get(id)->sample_rate,
        .profile = id };
    fart_phy_t *tx = fart_phy_create(&cfg);
    const size_t len = 600;
    size_t a = tx->ops->airtime(tx, len);
    fart_cf32_t *x = malloc(a * sizeof(*x)), *u = malloc(a * sizeof(*u));
    uint8_t fr[600];
    uint64_t s = 5;
    double rms = sqrt(fart_phy_profile_symbol_energy(id) / 2.5);
    struct fart_rf_impair imp = { .pa_model = FART_RF_PA_RAPP,
                                  .pa_backoff_db = 6.0f,
                                  .pa_ref_rms = (float)rms };
    struct fart_rf_impair_state fes;
    fart_rf_impair_init(&fes, &imp);
    struct fart_rf_dpd d;
    fart_rf_dpd_init(&d, 64, (float)(3.0 * rms), 2.0f * fes.pa_sat);
    double first = 0, last = 0;
    for (int it = 0; it < 10; it++) {
        rng_bytes(&s, fr, len);
        tx->ops->modulate(tx, fr, len, x, a);
        memcpy(u, x, a * sizeof(*u));
        fart_rf_dpd_apply(&d, u, a);
        struct fart_rf_impair_state f2 = fes;
        fart_rf_impair_tx(&f2, u, a);
        /* a loop with another gain and phase, and noise */
        for (size_t i = 0; i < a; i++)
            u[i] *= 0.3f * cexpf(I * 1.1f);
        add_awgn(&s, u, a, 0.09 * rms * rms * 1e-5);
        double e = fart_rf_dpd_learn(&d, x, u, a);
        if (it == 0)
            first = e;
        last = e;
    }
    printf("dpd, Rapp 6 dB back-off: NMSE %.1f dB -> %.1f dB\n", first, last);
    CHECK(first > -30.0 && last < -35.0, "dpd NMSE %.1f -> %.1f", first, last);
    free(x);
    free(u);
    tx->ops->destroy(tx);
}

int main(void)
{
    test_file();
    test_pa_table();
    test_align();
    test_learn();
    test_rapp();
    if (test_failures) {
        printf("%d failures\n", test_failures);
        return 1;
    }
    printf("PASS\n");
    return 0;
}
