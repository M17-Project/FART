/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Capture of a stronger burst (fart_phy_set_capture) in the GMSK receiver
 * (profile 1) and in the linear
 * receiver (profiles 8 and 10):
 *   - a burst B that starts inside a weaker burst A and is 9 dB (QPSK,
 *     GMSK) or 15 dB (16QAM) stronger decodes with capture and not
 *     without it, and the counter `captured` counts it;
 *   - a weaker B inside a stronger A does not disturb A;
 *   - single bursts decode as before and are never given up (no capture
 *     of the burst by its own data);
 *   - the same for B 80 symbols after A (in the header of A);
 *   - the same with a weak A (the power gate of the search opens);
 *   - the margin: B only 1 dB above A is not taken with a margin of 3 dB.
 */
#include "phy_test_util.h"

struct cap_ctx {
    const uint8_t *a, *b;
    size_t len;
    int a_ok, b_ok;
};

static void cap_cb(void *user, const uint8_t *frame, size_t len,
                   const struct fart_phy_rx_meta *m)
{
    struct cap_ctx *c = user;
    if (!m->crc_ok || len != c->len)
        return;
    c->a_ok += !memcmp(frame, c->a, len);
    c->b_ok += !memcmp(frame, c->b, len);
}

static fart_phy_t *open_phy(unsigned id, struct cap_ctx *c)
{
    const struct fart_phy_profile *pr = fart_phy_profile_get(id);
    struct fart_phy_config cfg = { .sample_rate = pr->sample_rate,
                                   .profile = id, .rx_cb = c ? cap_cb : NULL,
                                   .rx_user = c };
    return fart_phy_create(&cfg);
}

struct result {
    int na, nb;
    uint64_t captured;
};

/*
 * 20 pairs: B starts at 20 to 80 % of A with B / A = sir dB (sir = NAN:
 * no B). A at Es/N0 esn0 dB. Each burst has its own phase and CFO.
 */
static struct result pairs(unsigned id, double sir, float margin,
                           double esn0, unsigned early)
{
    struct result r = { 0, 0, 0 };
    struct cap_ctx c = { 0 };
    fart_phy_t *rx = open_phy(id, &c);
    fart_phy_t *tx = open_phy(id, NULL);
    CHECK(fart_phy_set_capture(rx, margin) == 0, "set_capture");
    const struct fart_phy_profile *pr = fart_phy_profile_get(id);
    const size_t len = 300;
    size_t a = tx->ops->airtime(tx, len), gap = 2000, n = 2 * gap + 2 * a;
    fart_cf32_t *buf = malloc(n * sizeof(*buf)), *bb = malloc(a * sizeof(*bb));
    uint8_t fa[300], fb[300];
    uint64_t s = 77;
    double var = fart_phy_profile_symbol_energy(id) / pow(10.0, esn0 / 10.0);
    fart_sample_t t = 0;
    for (int f = 0; f < 20; f++) {
        rng_bytes(&s, fa, len);
        rng_bytes(&s, fb, len);
        memset(buf, 0, n * sizeof(*buf));
        tx->ops->modulate(tx, fa, len, buf + gap, a);
        double ph = 2 * M_PI * rng_unit(&s);
        apply_cfo(buf + gap, a, 200.0 * (2 * rng_unit(&s) - 1),
                  pr->sample_rate, &ph);
        size_t off = gap + (size_t)((0.2 + 0.6 * rng_unit(&s)) * a);
        if (early) /* B starts `early` symbols after A */
            off = gap + (size_t)(early * fart_phy_profile_get(id)->k +
                                 rng_unit(&s) * 2);
        if (!isnan(sir)) {
            tx->ops->modulate(tx, fb, len, bb, a);
            ph = 2 * M_PI * rng_unit(&s);
            apply_cfo(bb, a, 200.0 * (2 * rng_unit(&s) - 1), pr->sample_rate,
                      &ph);
            float g = (float)pow(10.0, sir / 20.0);
            for (size_t i = 0; i < a; i++)
                buf[off + i] += g * bb[i];
        }
        add_awgn(&s, buf, n, var);
        c.a = fa;
        c.b = fb;
        c.len = len;
        c.a_ok = c.b_ok = 0;
        for (size_t k = 0; k < n; k += 1000)
            rx->ops->receive(rx, buf + k, n - k < 1000 ? n - k : 1000, t + k);
        t += n;
        r.na += c.a_ok > 0;
        r.nb += c.b_ok > 0;
    }
    struct fart_phy_stats st;
    fart_phy_get_stats(rx, &st);
    r.captured = st.captured;
    free(buf);
    free(bb);
    rx->ops->destroy(rx);
    tx->ops->destroy(tx);
    return r;
}

static void test_profile(unsigned id, double sir_strong)
{
    const double esn0 = 20.0;
    struct result r;

    r = pairs(id, sir_strong, 0.0f, esn0, 0);
    printf("p%u capture off, B +%.0f dB: A %d/20, B %d/20, captured %llu\n",
           id, sir_strong, r.na, r.nb, (unsigned long long)r.captured);
    CHECK(r.nb <= 2, "p%u without capture B should be lost: %d", id, r.nb);
    CHECK(r.captured == 0, "p%u capture off but captured %llu", id,
          (unsigned long long)r.captured);

    r = pairs(id, sir_strong, 3.0f, esn0, 0);
    printf("p%u capture on, B +%.0f dB: A %d/20, B %d/20, captured %llu\n",
           id, sir_strong, r.na, r.nb, (unsigned long long)r.captured);
    CHECK(r.nb >= 18, "p%u with capture B should decode: %d", id, r.nb);
    CHECK(r.captured >= (uint64_t)r.nb && r.captured <= 20,
          "p%u captured %llu for %d bursts B", id,
          (unsigned long long)r.captured, r.nb);

    r = pairs(id, -sir_strong, 3.0f, esn0, 0);
    printf("p%u capture on, B -%.0f dB: A %d/20, B %d/20, captured %llu\n",
           id, sir_strong, r.na, r.nb, (unsigned long long)r.captured);
    CHECK(r.na >= 19, "p%u a weaker B must not disturb A: %d", id, r.na);
    CHECK(r.captured == 0, "p%u a weaker B was captured: %llu", id,
          (unsigned long long)r.captured);

    r = pairs(id, 1.0, 3.0f, esn0, 0);
    printf("p%u capture on, B +1 dB: captured %llu\n", id,
           (unsigned long long)r.captured);
    CHECK(r.captured <= 2, "p%u B 1 dB above A taken with a 3 dB margin: "
          "%llu", id, (unsigned long long)r.captured);

    /* B starts 80 symbols after A, in the header of A (two stations in
     * one backoff slot). GMSK: the header of A fails and the search
     * finds B again without capture; linear: capture takes B. */
    r = pairs(id, sir_strong, 3.0f, esn0, 80);
    printf("p%u capture on, B +%.0f dB 80 symbols after A: B %d/20, "
           "captured %llu\n", id, sir_strong, r.nb,
           (unsigned long long)r.captured);
    CHECK(r.nb >= 18, "p%u B in the header of A should decode: %d", id, r.nb);

    /* the power gate of the capture search: a weak open burst (A at
     * Es/N0 7 dB on QPSK and GMSK, 14 dB on 16QAM, its signal near the
     * noise per sample) still opens it for B */
    r = pairs(id, sir_strong, 3.0f, id == 10 ? 14.0 : 7.0, 0);
    printf("p%u capture on, weak A, B +%.0f dB: B %d/20, captured %llu\n",
           id, sir_strong, r.nb, (unsigned long long)r.captured);
    CHECK(r.nb >= 18, "p%u weak A: B should decode with capture: %d", id,
          r.nb);

    r = pairs(id, NAN, 3.0f, esn0, 0);
    printf("p%u capture on, single bursts: %d/20, captured %llu\n", id,
           r.na, (unsigned long long)r.captured);
    CHECK(r.na == 20, "p%u single bursts with capture: %d/20", id, r.na);
    CHECK(r.captured == 0, "p%u a single burst was given up: %llu", id,
          (unsigned long long)r.captured);
}

int main(void)
{
    test_profile(1, 9.0);
    test_profile(8, 9.0);
    test_profile(10, 15.0);
    if (test_failures) {
        printf("%d failures\n", test_failures);
        return 1;
    }
    printf("PASS\n");
    return 0;
}
