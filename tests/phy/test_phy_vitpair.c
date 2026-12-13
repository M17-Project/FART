/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The Viterbi decoder with two 16 bit path metrics per word (vit.h,
 * used on cores with the DSP extension) against the 32 bit one, on this
 * host with the DSP instructions emulated in C: every decision of every
 * state at every step, the decoded bytes, and the path metrics, which
 * must differ from the 32 bit ones by the same amount in all states.
 * Inputs: noise around a code word, random soft values, only 0 and 255
 * (the largest branch metrics, long runs of them), runs of equal values
 * and 127 or 128 (many equal metrics, ties), for all codes, at the
 * length of the PHY header and at lengths that pass the normalisation
 * of the 16 bit metrics many times.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fe/conv.h"
#include "fe/vit.h"

static int failures;
#define CHECK(c, ...)                                                       \
    do {                                                                    \
        if (!(c)) {                                                         \
            failures++;                                                     \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);            \
            fprintf(stderr, __VA_ARGS__);                                   \
            fprintf(stderr, "\n");                                          \
        }                                                                   \
    } while (0)

static uint64_t rng_next(uint64_t *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 7;
    *s ^= *s << 17;
    return *s;
}

enum { MAXB = 100 };

static int32_t pm32[2][VIT_MAX_STATES];
static uint32_t pm16[2][VIT_MAX_STATES / 2];
static uint64_t dec32[(8 * MAXB + 8) * VIT_MAX_STATES / 64];
static uint32_t dec16[(8 * MAXB + 8) * VIT_MAX_STATES / 32];

static void make_soft(uint64_t *s, int mode, const uint8_t *enc, size_t nbits,
                      uint8_t *soft)
{
    unsigned run = 0, val = 0;
    for (size_t i = 0; i < nbits; i++) {
        unsigned bit = (enc[i / 8] >> (7 - i % 8)) & 1u;
        uint64_t r = rng_next(s);
        switch (mode) {
        case 0: /* noise around the code word */
            soft[i] = (uint8_t)(bit ? 160 + r % 96 : r % 96);
            if (r % 7 == 0)
                soft[i] = (uint8_t)(255 - soft[i]);
            break;
        case 1: /* random */
            soft[i] = (uint8_t)r;
            break;
        case 2: /* only the extremes */
            soft[i] = r & 1 ? 255 : 0;
            break;
        case 3: /* the code word at full scale: every branch metric 510 */
            soft[i] = bit ? 255 : 0;
            break;
        case 4: /* runs of one value, also 0, 127, 128 and 255 */
            if (!run) {
                static const uint8_t v[] = { 0, 127, 128, 255 };
                run = 1 + (unsigned)(r >> 8) % 40;
                val = r & 4 ? v[r % 4] : (unsigned)(r >> 16) & 255u;
            }
            soft[i] = (uint8_t)val;
            run--;
            break;
        default: /* many equal metrics */
            soft[i] = (uint8_t)(127 + r % 2);
            break;
        }
    }
}

/* One message: both decoders, compared. Returns 1 on a difference. */
static int one(fart_viterbi_t *v, int code, size_t nb, int mode, uint64_t *s)
{
    const struct conv_def *c = fart_conv_def(code);
    unsigned S = 1u << (c->k - 1);
    size_t ne = fart_conv_enc_bytes(code, nb), steps = 8u * nb + c->k - 1u;
    uint8_t msg[MAXB], enc[2 * MAXB + 8], soft[8 * (2 * MAXB + 8)];
    uint8_t o32[MAXB], o16[MAXB], opub[MAXB];
    for (size_t i = 0; i < nb; i++)
        msg[i] = (uint8_t)rng_next(s);
    fart_conv_encode(code, msg, nb, enc);
    make_soft(s, mode, enc, 8u * ne, soft);

    struct vit_tab tab;
    vit_make_tab(c, &tab);
    if (S == 64u)
        vit_run32(c, 64u, &tab, soft, steps, pm32, dec32);
    else
        vit_run32(c, 256u, &tab, soft, steps, pm32, dec32);
    vit_pair_run(c, &tab, soft, steps, pm16, dec16);

    unsigned bad = 0;
    for (size_t t = 0; t < steps; t++)
        for (unsigned st = 0; st < S; st++)
            bad += vit_bit32(dec32, S, t, st) != vit_pair_bit(dec16, S, t, st);
    CHECK(!bad, "code %d, %zu bytes, mode %d: %u decisions differ", code, nb,
          mode, bad);

    /* the metrics after the last step: one offset for all states, and
     * within the bound of vit.h */
    const int32_t *m32 = pm32[steps % 2];
    const uint32_t *m16 = pm16[steps % 2];
    int32_t off = m32[0] - vit_pair_metric(m16, 0);
    unsigned moff = 0, mbig = 0;
    for (unsigned st = 0; st < S; st++) {
        int32_t m = vit_pair_metric(m16, st);
        moff += m32[st] - m != off;
        mbig += m > 24990 || m < -24990;
    }
    CHECK(!moff && !mbig, "code %d, %zu bytes, mode %d: metrics (%u, %u)",
          code, nb, mode, moff, mbig);

    vit_trace(c, steps, nb, dec32, vit_bit32, o32);
    vit_trace(c, steps, nb, dec16, vit_pair_bit, o16);
    fart_viterbi_decode(v, code, soft, nb, opub);
    CHECK(!memcmp(o32, o16, nb) && !memcmp(o32, opub, nb),
          "code %d, %zu bytes, mode %d: decoded bytes differ", code, nb, mode);
    return bad || moff || mbig || memcmp(o32, o16, nb);
}

int main(void)
{
    static const int codes[] = { FART_CONV_K9_R12, FART_PHY_FEC_CONV_R12,
                                 FART_PHY_FEC_CONV_R34 };
    size_t vn = fart_viterbi_mem_size(MAXB);
    void *vm = malloc(vn);
    fart_viterbi_t *v = fart_viterbi_init(vm, vn, MAXB);
    uint64_t s = 0x9e3779b97f4a7c15u;
    unsigned runs = 0, bad = 0;
    /* the PHY header: 4 bytes of the K = 9 code */
    for (int it = 0; it < 20000; it++, runs++)
        bad += one(v, FART_CONV_K9_R12, 4, it % 6, &s);
    /* all codes at lengths of 1 to MAXB bytes */
    for (int it = 0; it < 2000; it++, runs++) {
        size_t nb = 1 + rng_next(&s) % MAXB;
        bad += one(v, codes[it % 3], nb, (it / 3) % 6, &s);
    }
    free(vm);
    printf("viterbi: %u runs, 16 bit pairs and 32 bit decoder %s\n", runs,
           bad ? "differ" : "equal");
    return failures ? 1 : 0;
}
