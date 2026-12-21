/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The transmitter of the linear bursts (lburst.c) against the plain way to
 * do the same, on every linear profile: the symbols made one bit at a
 * time, and the waveform made one sample at a time. Both must be equal bit
 * for bit, whatever the length of the parts in which the waveform is made.
 */
#include "phy_test_util.h"
#include "fe/lburst.h"

#define MAX_ND   1500u
#define MAX_SYMS (LP_TRAIN_SYMS + 2u * MAX_ND + 1u)

/* Data symbols and pilots as lp_burst_symbols() makes them, bit by bit. */
static size_t ref_symbols(fart_cf32_t *a, const uint8_t *coded, size_t nbits,
                          size_t nd, unsigned bps, unsigned pp)
{
    unsigned pst = LP_PILOT_SEED;
    uint16_t pn = 0x1ff;
    size_t n = 0, bit = 0;

    for (size_t d = 0; d < nd; d++) {
        unsigned v = 0;
        for (unsigned j = 0; j < bps; j++, bit++) {
            unsigned b = bit < nbits ? (coded[bit / 8] >> (7 - bit % 8)) & 1u
                                     : 0u;
            v = (v << 1) | (b ^ pn9(&pn));
        }
        a[n++] = map_sym(v, bps);
        if ((d + 1) % pp == 0 || d + 1 == nd)
            a[n++] = pilot_sym(&pst);
    }
    return n;
}

static void test_profile(const struct fart_phy_profile *pr,
                         const struct fart_phy_linear_profile *lin,
                         uint64_t *s)
{
    static fart_cf32_t a[MAX_SYMS], r[MAX_SYMS];
    static uint8_t coded[MAX_ND], hdr[LP_HDR_BYTES];
    struct lp_pulse pu = { .m = pr->m, .spsq = lin->sps16 * (LP_Q / 16u),
                           .a = pr->bt };

    for (size_t i = 0; i < sizeof(coded); i++)
        coded[i] = (uint8_t)rng_next(s);

    /* symbols, also with the last one only partly filled by coded bits */
    const unsigned bps = lin->bits_per_symbol;
    size_t S = 0;
    for (unsigned k = 0; k < 8; k++) {
        size_t nd = 200 + k, nbits = nd * bps - k;
        unsigned pp = 7 + k;
        S = lp_burst_symbols(a, hdr, coded, nbits, nd, bps, pp);
        size_t n = ref_symbols(r, coded, nbits, nd, bps, pp);
        CHECK(S == LP_TRAIN_SYMS + n, "profile %u: %zu symbols", pr->id, S);
        CHECK(memcmp(a + LP_TRAIN_SYMS, r, n * sizeof(*r)) == 0,
              "profile %u: symbols of case %u differ", pr->id, k);
    }

    /* waveform */
    pu.n = lp_pulse_len(pu.m, pu.spsq);
    pu.tab = calloc(pu.n, sizeof(float));
    size_t N = lp_burst_samples(pu.m, pu.spsq, S) + 40u;
    fart_cf32_t *x = calloc(N, sizeof(*x)), *y = calloc(N, sizeof(*y));
    if (!pu.tab || !x || !y)
        abort();
    lp_pulse_build(&pu);
    for (unsigned k = 0; k < 6; k++) {
        unsigned sub = k ? rng_range(s, 1, LP_Q - 1u) : 0u;
        for (size_t i = 0; i < N; i++)
            lp_synth(&pu, a, S, sub, lin->tx_rms, i, 1, x + i);
        lp_synth(&pu, a, S, sub, lin->tx_rms, 0, N, y);
        CHECK(memcmp(x, y, N * sizeof(*x)) == 0,
              "profile %u, sub %u: the whole burst differs", pr->id, sub);
        memset(y, 0, N * sizeof(*y));
        for (size_t i = 0, n; i < N; i += n) {
            n = rng_range(s, 1, 300);
            n = n < N - i ? n : N - i;
            lp_synth(&pu, a, S, sub, lin->tx_rms, i, n, y + i);
        }
        CHECK(memcmp(x, y, N * sizeof(*x)) == 0,
              "profile %u, sub %u: the burst in parts differs", pr->id, sub);
    }
    free(pu.tab);
    free(x);
    free(y);
}

int main(void)
{
    uint64_t s = 1;
    unsigned n = 0;

    for (unsigned id = 1; id < 64; id++) {
        const struct fart_phy_profile *pr = fart_phy_profile_get(id);
        const struct fart_phy_linear_profile *lin =
            fart_phy_linear_profile_get(id);
        if (!pr || !lin)
            continue;
        test_profile(pr, lin, &s);
        n++;
    }
    CHECK(n > 0, "no linear profile");
    printf("%u linear profiles, %d failures\n", n, test_failures);
    return test_failures != 0;
}
