/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The GMSK burst of FART: see gburst.h. */
#include <string.h>

#include "conv.h"
#include "fsum.h"
#include "geom.h"
#include "gburst.h"

const char cg_sync_bits[CG_SYNC_SYMS + 1] =
    "100111011100000011110001100100110011111001011000";

static float qfunc(float x)
{
    return 0.5f * erfcf(x / (float)M_SQRT2);
}

/* Phase pulse q(t), t in samples: 0 for t <= 0, 1/2 for t >= GL k. */
float cg_q_at(const struct cg_pulse *g, float t)
{
    if (t <= 0)
        return 0.0f;
    float x = t * CG_QFINE;
    size_t i = (size_t)x;
    if (i + 1 >= g->qfine_n)
        return 0.5f;
    float fr = x - (float)i;
    return g->qfine[i] * (1.0f - fr) + g->qfine[i + 1] * fr;
}

/* Main Laurent pulse C0(t), t in samples, support 0 .. (GL + 1) k. */
float cg_c0_at(const struct cg_pulse *g, float t)
{
    float lk = (float)(CG_GL * g->k);
    if (t <= 0 || t >= lk + (float)g->k)
        return 0.0f;
    float v = 1.0f;
    for (unsigned i = 0; i < CG_GL; i++) {
        float u = t + (float)(i * g->k);
        if (u <= lk)
            v *= sinf((float)M_PI * cg_q_at(g, u));
        else
            v *= cosf((float)M_PI * cg_q_at(g, u - lk));
    }
    return v;
}

/*
 * Waveform of a burst of S symbols alpha[]: samples i0 .. i0 + n - 1 of
 * a burst that starts at the sample position sub / CG_QSUB (0 <= sub <
 * CG_QSUB). This is the exact form, used for the ramps.
 */
static void cg_synth_exact(const struct cg_pulse *g, const int8_t *alpha,
                           size_t S, unsigned sub, size_t i0, size_t n,
                           fart_cf32_t *out)
{
    unsigned k = g->k;
    float rk = (float)(CG_RAMP_SYMS * k);
    float fr = (float)sub / CG_QSUB;
    /* cnt = sum of alpha of the symbols that are complete */
    long cnt = 0;
    size_t done = 0; /* symbols 0 .. done-1 are in cnt */
    for (size_t i = i0; i < i0 + n; i++) {
        /* the time since the burst start is t = i - fr; the times below
         * are taken from integer differences, so that a long burst
         * loses no digits in float */
        if (i * CG_QSUB < sub) {
            out[i - i0] = 0;
            continue;
        }
        /* newest symbol that has started */
        size_t nn = (i * CG_QSUB - sub) / ((size_t)k * CG_QSUB);
        if (nn >= S)
            nn = S - 1;
        /* symbols up to nn - GL are complete */
        while (done + CG_GL <= nn) {
            cnt += alpha[done];
            done++;
        }
        float ph = 0.5f * (float)(cnt & 3);
        for (size_t m = done; m <= nn; m++)
            ph += (float)alpha[m] *
                  cg_q_at(g, (float)((long)i - (long)(m * k)) - fr);
        float w = 1.0f;
        if (i < CG_RAMP_SYMS * k + 1) {
            float t = (float)i - fr;
            if (t < rk) {
                float sn = sinf(0.5f * (float)M_PI * t / rk);
                w = sn * sn;
            }
        }
        /* total - 1 - t, total = S k */
        float x = ((float)((long)(S * k) - 1 - (long)i) + fr) / rk;
        if (x < 1.0f) {
            float sn = x > 0 ? sinf(0.5f * (float)M_PI * x) : 0.0f;
            w *= sn * sn;
        }
        ph *= (float)M_PI;
        out[i - i0] = w * cosf(ph) + I * (w * sinf(ph));
    }
}

void cg_synth_c(const struct cg_pulse *g, const int8_t *alpha, size_t S,
                unsigned sub, size_t i0, size_t n, fart_cf32_t *out,
                struct cg_synth_cnt *cc)
{
    static const fart_cf32_t jpow[4] = { 1, I, -1, -I };
    unsigned k = g->k;
    size_t total = S * k;
    size_t lo = CG_RAMP_SYMS * k + 1;          /* first sample of the table part */
    size_t hi = total - CG_RAMP_SYMS * k - 1;  /* first sample of the ramp down */
    size_t end = i0 + n;
    size_t a = i0;
    if (a < lo) {
        size_t m = (end < lo ? end : lo) - a;
        cg_synth_exact(g, alpha, S, sub, a, m, out);
        a += m;
    }
    if (a < end && a < hi) {
        size_t stop = end < hi ? end : hi;
        /* sample i is at the time ti + fraction, ti = i or i - 1 */
        size_t ti = sub ? a - 1 : a;
        size_t nn = ti / k, j = ti % k;
        long cnt = 0;
        size_t m = 0;
        if (cc && cc->m + CG_GL <= nn + 1) {
            m = cc->m;
            cnt = cc->cnt;
        }
        for (; m + CG_GL <= nn; m++)
            cnt += alpha[m];
        const fart_cf32_t *tab = g->wav + (size_t)sub * 8u * k;
        for (; a < stop; a++) {
            unsigned pat = (alpha[nn] > 0 ? 1u : 0u) |
                           (alpha[nn - 1] > 0 ? 2u : 0u) |
                           (alpha[nn - 2] > 0 ? 4u : 0u);
            out[a - i0] = tab[pat * k + j] * jpow[cnt & 3];
            if (++j == k) {
                j = 0;
                cnt += alpha[nn - 2];
                nn++;
            }
        }
        if (cc) {
            cc->m = nn + 1 - CG_GL;
            cc->cnt = cnt;
        }
    }
    if (a < end)
        cg_synth_exact(g, alpha, S, sub, a, end - a, out + (a - i0));
}

void cg_synth(const struct cg_pulse *g, const int8_t *alpha, size_t S,
              unsigned sub, size_t i0, size_t n, fart_cf32_t *out)
{
    cg_synth_c(g, alpha, S, sub, i0, n, out, NULL);
}

void cg_pulse_build(struct cg_pulse *g, float *acc)
{
    unsigned k = g->k;
    float bt = g->bt;
    size_t n = g->qfine_n;
    /* Gaussian frequency pulse, centre at GL k / 2, by the midpoint rule
     * (a compensated sum, the area is the sum of n small parts). acc
     * holds the partial sums and is zero again at the end. */
    float c = 2.0f * (float)M_PI * bt / sqrtf((float)M_LN2);
    struct fart_fsum sum = { 0.0f, 0.0f };
    for (size_t i = 1; i < n; i++) {
        float t = ((float)i - 0.5f) / (CG_QFINE * (float)k) - CG_GL / 2.0f;
        fart_fsum_add(&sum, qfunc(c * (t - 0.5f)) - qfunc(c * (t + 0.5f)));
        acc[i] = fart_fsum_get(&sum);
    }
    float total = fart_fsum_get(&sum);
    for (size_t i = 0; i < n; i++)
        g->qfine[i] = 0.5f * acc[i] / total;
    memset(acc, 0, n * sizeof(*acc));

    /* waveform of three symbols (bit 0 = newest) for every fraction */
    for (unsigned s = 0; s < CG_QSUB; s++) {
        float f = s ? 1.0f - (float)s / CG_QSUB : 0.0f;
        for (unsigned pat = 0; pat < 8; pat++)
            for (unsigned j = 0; j < k; j++) {
                float ph = 0;
                for (unsigned m = 0; m < CG_GL; m++)
                    ph += ((pat >> m) & 1u ? 1.0f : -1.0f) *
                          cg_q_at(g, (float)(j + m * k) + f);
                float a = (float)M_PI * ph;
                g->wav[((size_t)s * 8u + pat) * k + j] = cosf(a) + I * sinf(a);
            }
    }
}

size_t cg_burst_syms(int code, const struct fart_phy_profile *pr,
                     size_t len)
{
    return CG_PRE_SYMS + CG_SYNC_SYMS + CG_HDR_SYMS +
           fart_coded_bits(code, pr, len) + CG_TAIL_SYMS;
}

void cg_make_header(const struct fart_phy_profile *pr, size_t len,
                    int code, unsigned rv, uint8_t *h)
{
    bool ldpc = fart_pfec_is_ldpc(code, pr);
    h[0] = pr->id;
    h[1] = (uint8_t)((ldpc ? 0x80u : 0u) | (ldpc ? (rv & 3u) << 5 : 0u) |
                     ((len >> 8) & 0x1fu));
    h[2] = (uint8_t)(len & 0xff);
    h[3] = fart_hdr_crc8(h, 3, CG_HDR_CRC_INIT);
}

size_t cg_lead_sync(int8_t *alpha)
{
    size_t n = 0;
    alpha[n++] = 1;
    alpha[n++] = -1;
    for (unsigned i = 0; i < CG_SYNC_SYMS; i++)
        alpha[n++] = cg_sync_bits[i] == '1' ? 1 : -1;
    return n;
}

void cg_whiten_build(struct cg_whiten *w, size_t npn)
{
    uint16_t pn = 0x1ff;
    for (size_t i = 0; i < npn; i++)
        for (int j = 0; j < 8; j++)
            w->pnseq[i] = (uint8_t)((w->pnseq[i] << 1) | pn9(&pn));
    for (unsigned x = 0; x < 256; x++)
        for (unsigned j = 0; j < 8; j++)
            w->sym8[x][j] = (int8_t)((x >> (7 - j)) & 1u ? -1 : 1);
}

/* Whiten and precode bytes to frequency symbols. *pos is the byte of
 * the whitening sequence (w->pnseq) for d[0], and *b the last bit value
 * (+-1) before; both are updated. Bit v of the whitened data gives
 * nb = +1 for v = 1 and -1 for v = 0; the symbol is nb times the nb
 * before, so -1 where v differs from the bit before (w->sym8). */
static size_t put_bytes(const struct cg_whiten *w, int8_t *alpha,
                        const uint8_t *d, size_t nbytes, size_t *pos, int *b)
{
    unsigned pv = *b > 0 ? 1u : 0u;
    const uint8_t *pn = w->pnseq + *pos;
    for (size_t i = 0; i < nbytes; i++) {
        unsigned v = d[i] ^ pn[i];
        memcpy(alpha + 8 * i, w->sym8[v ^ ((v >> 1) | (pv << 7))], 8);
        pv = v & 1u;
    }
    *b = pv ? 1 : -1;
    *pos += nbytes;
    return 8u * nbytes;
}

size_t cg_put_head(const struct cg_whiten *w, int8_t *a, const uint8_t *hdr,
                   size_t *pn, int *b)
{
    size_t n = cg_lead_sync(a);
    uint8_t he[CG_HDR_SYMS / 8];
    fart_conv_encode(FART_CONV_K9_R12, hdr, CG_HDR_BYTES, he);
    *pn = 0;
    *b = 1;
    n += put_bytes(w, a + n, he, sizeof(he), pn, b);
    return n;
}

size_t cg_burst_alpha(const struct cg_whiten *w, int8_t *a,
                      const uint8_t *hdr, const uint8_t *coded,
                      size_t nbytes)
{
    size_t pn;
    int b;
    size_t n = cg_put_head(w, a, hdr, &pn, &b);
    if (!coded)
        return n;
    n += put_bytes(w, a + n, coded, nbytes, &pn, &b);
    for (unsigned i = 0; i < CG_TAIL_SYMS; i++)
        a[n++] = (i & 1) ? -1 : 1;
    return n;
}

const struct fart_phy_profile *cg_family_profile(
    const struct fart_phy_profile *ref, unsigned id)
{
    const struct fart_phy_profile *pr = id ? fart_phy_profile_get(id)
                                                : NULL;
    if (!pr || pr->framing != FART_PHY_FRAMING_GMSK)
        return NULL;
    if (pr->k != ref->k || pr->sample_rate != ref->sample_rate)
        return NULL;
    return pr;
}
