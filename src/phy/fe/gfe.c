/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Front end of the GMSK burst PHY (fart/fe.h): the stages det, sync, hdr,
 * demod and demap of the receiver that cgmsk.c describes, with the burst
 * on air. The front end keeps a history of a constant size and no burst:
 * while it demodulates the payload, it hands the soft bits and the
 * decisions of the symbols to the back end in SOFT events, and the
 * samples of the burst, which the estimates compare with the burst made
 * again, in IQ events. The back end (cgmsk.c) decodes the payload and
 * makes the estimates at END.
 */
#include <complex.h>
#include <math.h>
#include <string.h>

#include "carrier.h"
#include "conv.h"
#include "fe_internal.h"
#include "fe_mem.h"
#include "fsum.h"
#include "gburst.h"
#include "geom.h"
#include "kernels.h"

#define CG_MAX_MT     (3u * CG_MAX_K + 2u)
#define CG_SEG_SYMS   8u     /* coherent segment of the verify step */
/* Channel errors accepted in the header. The CRC-8 and the field checks
 * pass about 2e-6 of false candidates in white noise, whose errors lie
 * around 16 as for random input. A lower limit dropped right headers at
 * the edge on the cable (15 to 19 errors), so the limit leaves the check
 * only against inputs with more errors. */
#define CG_HDR_MAX_ERR 20u
#define CG_NO_LIMIT   UINT64_MAX /* demod(): all symbols */
/* Symbols of the payload in one SOFT event, samples in one IQ event, at
 * most. */
#define GFE_CHUNK     256u
#define GFE_IQ_CHUNK  512u

/* Detector threshold: |C| against the mean power, relative to the value
 * of a clean burst. The products of the detector fall with S / (S + N):
 * 0.42 is the value of a burst at Es/N0 = -1.4 dB, so that the detector
 * does not hold back a burst whose code still decodes. A threshold at
 * the value of a burst at 1 dB lost more frames near the sensitivity
 * limit in simulation. In noise alone the verify step stops the hits.
 * Verify threshold: normalised correlation power. */
#define CG_DET_REL    0.42f
#define CG_DET_SIGN_MIN 14   /* of CG_SYNC_SYMS, pre-test on the signs */
#define CG_SYNC_MASK  ((UINT64_C(1) << CG_SYNC_SYMS) - 1u)
#define CG_COARSE_MIN 0.36f
#define CG_VERIFY_MIN 0.15f
/* Verify: the correlation must reach to the end of the sync word.
 * Smallest ratio of the weakest segment (CG_SEG_SYMS symbols) of the
 * second half to the mean of all segments. In a burst all segments are
 * equal; at the lowest working SNR the weakest is still above 0.5. The
 * last symbols of a burst followed by noise give a high correlation
 * against the power in the window, but the segments in the noise have
 * none. */
#define CG_BALANCE_MIN 0.3f

/* Loop gains per symbol (phase: second order; timing: first order). */
#define CG_PLL_K1     0.04f
#define CG_PLL_K2     0.0008f
#define CG_TIM_K      (-0.004f)

#define CG_SOFT_GAIN  0.55f

/* Carrier of the transmitter (carrier.h): share of the power of the sync
 * window from which its mean is taken as a first estimate of the carrier. */
#define CG_CC_PRE     0.1f
/* The verify step runs again without the carrier if it is above this
 * level relative to the signal. */
#define CG_CC_AGAIN   0.1f
/* Detector with the carrier function: the mean of the filter output over
 * this many symbols around a sample is taken away from it. */
#define CG_HP_SYMS    12u

enum cg_state { CG_SEARCH, CG_HEADER, CG_PAYLOAD };

struct gfe {
    struct fart_fe base;
    const struct fart_phy_profile *prof;
    unsigned k;
    size_t block;              /* piece of the state machine, samples */

    /* pulse tables */
    struct cg_pulse pulse;
    unsigned mt;               /* matched filter taps */
    unsigned j_lo;             /* pulse sample of the first tap */
    float mf[CG_QSUB][CG_MAX_MT];
    float mf2[2 * CG_MAX_MT + 8];  /* search filter, taps doubled (re, im) */
    float g0, g1;              /* pulse autocorrelation at 0 and T */

    /* header decoder, known symbols */
    fart_viterbi_t *hdr_vit;
    int8_t alpha[CG_PRE_SYMS + CG_SYNC_SYMS + 16]; /* lead and sync, and
                                                    * the calibration */
    float pat[CG_SYNC_SYMS];
    fart_cf32_t *cal;          /* scratch of the calibration */
    size_t cal_n;

    /* reference waveform of lead + sync (start fraction 0) */
    fart_cf32_t *ref0;
    size_t nref;
    /* verify(): the samples around lead and sync (vr, and vr0 as they
     * came in), the reference at the fraction of the start and the
     * segment sums */
    fart_cf32_t *vr, *vr0, *vref, *vs;

    /* RX history, ring indexed by absolute sample index */
    fart_cf32_t *hist;
    size_t hist_mask;
    fart_sample_t wr;          /* index of the next sample to store */
    fart_sample_t proc;        /* next sample for the state machine */
    fart_sample_t valid_from;  /* oldest sample of the stream without a gap */
    bool have_next;
    enum cg_state state;
    fart_sample_t busy_until;

    /* detector */
    float xc[2 * (CG_MAX_MT + 64)];     /* carry + block, interleaved */
    unsigned xc_n;                      /* samples in the carry */
    fart_cf32_t yk[CG_MAX_K];           /* y of the last k samples */
    float *dre, *dim;                   /* k rings, each 2 * SYNC */
    unsigned dpos[CG_MAX_K];
    uint64_t sgn_r[CG_MAX_K], sgn_i[CG_MAX_K];  /* signs of the products */
    uint64_t pat_bits;                  /* 1 = pattern element is -1; bit 0
                                         * is the newest symbol */
    float *pw;                          /* |y|^2 of the last SYNC*k samples */
    unsigned pwpos;
    struct fart_fsum psum;              /* sum of pw[] */
    unsigned phase;
    uint64_t det_n;                     /* samples since the detector reset */
    fart_sample_t det_from;             /* no hit before this index */
    bool cand;
    /* the candidate came from the det stage: its start, and its carrier
     * offset if the stage knows it */
    bool cand_ext, cand_cfo_valid;
    float cand_cfo;
    bool det_failed;           /* the det stage failed: C until a burst */
    float cand_ratio;
    fart_sample_t cand_idx;
    fart_cf32_t cand_c;
    fart_cf32_t hp_ring[CG_HP_SYMS * CG_MAX_K]; /* last filter outputs */
    unsigned hp_pos;
    struct fart_fsum hp_re, hp_im;      /* their sum */
    float det_thr2;                     /* threshold on |C|^2 / (psum/k)^2 */
    float det_arg0;                     /* arg(C) of a clean burst, CFO 0 */
    long det_delay;                     /* peak index - burst start */

    /* open burst */
    fart_sample_t b_start;     /* integer part of the burst start */
    unsigned b_sub;            /* fraction, 1/CG_QSUB sample */
    float b_f;                 /* CFO, cycles per sample */
    float b_amp;
    fart_sample_t b_need;      /* decode when wr reaches this index */
    fart_sample_t b_peak;
    size_t b_len;              /* MPDU length from the header */
    const struct fart_phy_profile *b_prof;
    uint8_t b_hdr[CG_HDR_BYTES];
    int b_code;                /* FART_PHY_CODE_* of the open burst */
    unsigned b_rv;             /* redundancy version of the open burst */
    size_t b_S;                /* its symbols */
    /* demodulator state */
    float d_theta, d_omega;    /* carrier phase at the symbol, rad; per symbol */
    float d_tau;               /* timing correction, samples */
    long d_shift;              /* integer part of the timing correction */
    unsigned d_sub;
    fart_cf32_t d_h[CG_MAX_MT];/* matched filter with CFO rotation */
    unsigned d_h_sub;
    float d_zim_prev;          /* Im z of the symbol before */
    float d_b1, d_b2;          /* last two decisions */
    uint16_t d_pn;
    size_t d_next;             /* next symbol to demodulate */

    /* carrier of the transmitter (LO leakage), see carrier.h */
    bool cc_on;                /* estimate and remove it */
    fart_cf32_t b_rho;         /* carrier over the signal, from lead + sync */
    fart_cf32_t d_dc;          /* its part in z, before the symbol rotation */

    /* payload: the symbols of the next SOFT event (c_n from symbol
     * c_first on), their soft bits and decisions (+-1) */
    bool d_pay;                /* demod() makes payload symbols */
    uint8_t *csoft;
    int8_t *cdec;
    uint8_t *cout;             /* the event data, packed */
    size_t c_first, c_n;
    /* samples of the burst for the estimates of the back end: from the
     * end of the ramp up (iq_next) to the start of the tail (iq_end) */
    fart_sample_t iq_next, iq_end;

    float cap_ratio;           /* capture: level ratio; 0 = off */
    /* capture: power gate of the detector (cap_gate()) */
    fart_sample_t cap_burst;   /* start of the open burst of the gate */
    fart_sample_t cap_pos;     /* next sample of the power sum */
    fart_sample_t cap_last;    /* last sample with the sum above cap_thr */
    struct fart_fsum cap_sum;  /* |x|^2 over cap_win samples */
    float cap_thr;             /* its threshold */
    unsigned cap_win;
    bool cap_on;               /* the detector runs */
};

/* ------------------------------------------------------------------ */
/* Pulses                                                              */

static void build_tables(struct gfe *g)
{
    unsigned k = g->k;
    /* the partial sums of the pulse in the scratch of the calibration */
    cg_pulse_build(&g->pulse, (float *)g->cal);

    /* matched filter: C0 from 0.5 T to 3.5 T, all timing fractions */
    g->j_lo = (k + 1) / 2;
    unsigned j_hi = (7 * k) / 2;
    g->mt = j_hi - g->j_lo + 1;
    float e = 0;
    for (unsigned t = 0; t < g->mt; t++) {
        float v = cg_c0_at(&g->pulse, (float)(g->j_lo + t));
        e += v * v;
    }
    float sc = 1.0f / sqrtf(e);
    for (unsigned s = 0; s < CG_QSUB; s++)
        for (unsigned t = 0; t < g->mt; t++)
            g->mf[s][t] = sc * cg_c0_at(&g->pulse, (float)(g->j_lo + t) -
                                        (float)s / CG_QSUB);
    memset(g->mf2, 0, sizeof(g->mf2));
    for (unsigned t = 0; t < g->mt; t++)
        g->mf2[2 * t] = g->mf2[2 * t + 1] = g->mf[0][t];
    /* response of the filter to the pulse of the same and the next symbol */
    float g0 = 0, g1 = 0;
    for (unsigned t = 0; t < g->mt; t++) {
        g0 += g->mf[0][t] * cg_c0_at(&g->pulse, (float)(g->j_lo + t));
        g1 += g->mf[0][t] * cg_c0_at(&g->pulse, (float)(g->j_lo + t + k));
    }
    g->g0 = g0;
    g->g1 = g1;
}

/* ------------------------------------------------------------------ */
/* History                                                             */

static void hist_copy(const struct gfe *g, fart_sample_t i, size_t n,
                      fart_cf32_t *dst)
{
    size_t o = i & g->hist_mask, size = g->hist_mask + 1;
    size_t a = size - o < n ? size - o : n;
    memcpy(dst, g->hist + o, a * sizeof(*dst));
    if (a < n)
        memcpy(dst + a, g->hist, (n - a) * sizeof(*dst));
}

/* Oldest sample that the history holds (and that is after the last gap). */
static fart_sample_t hist_oldest(const struct gfe *g)
{
    fart_sample_t o = g->wr > g->hist_mask + 1 ? g->wr - (g->hist_mask + 1) : 0;
    return o > g->valid_from ? o : g->valid_from;
}

/* ------------------------------------------------------------------ */
/* Detector                                                            */

static inline int popcount64(uint64_t x)
{
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_popcountll(x);
#else
    x = x - ((x >> 1) & UINT64_C(0x5555555555555555));
    x = (x & UINT64_C(0x3333333333333333)) +
        ((x >> 2) & UINT64_C(0x3333333333333333));
    x = (x + (x >> 4)) & UINT64_C(0x0f0f0f0f0f0f0f0f);
    return (int)((x * UINT64_C(0x0101010101010101)) >> 56);
#endif
}

static void det_reset(struct gfe *g, fart_sample_t from)
{
    unsigned k = g->k;
    g->xc_n = 0;
    memset(g->yk, 0, sizeof(g->yk));
    memset(g->dre, 0, 2u * CG_SYNC_SYMS * k * sizeof(float));
    memset(g->dim, 0, 2u * CG_SYNC_SYMS * k * sizeof(float));
    memset(g->dpos, 0, sizeof(g->dpos));
    memset(g->sgn_r, 0, sizeof(g->sgn_r));
    memset(g->sgn_i, 0, sizeof(g->sgn_i));
    memset(g->pw, 0, CG_SYNC_SYMS * k * sizeof(float));
    g->pwpos = 0;
    g->psum = (struct fart_fsum){ 0.0f, 0.0f };
    memset(g->hp_ring, 0, sizeof(g->hp_ring));
    g->hp_pos = 0;
    g->hp_re = g->hp_im = (struct fart_fsum){ 0.0f, 0.0f };
    g->phase = 0;
    g->det_n = 0;
    g->det_from = from;
    g->cand = false;
}

/* Samples that the detector must see before its output is valid. */
static size_t det_warm(const struct gfe *g)
{
    return (CG_SYNC_SYMS + 1u + (g->cc_on ? CG_HP_SYMS : 0u)) * g->k + g->mt;
}

/*
 * One sample into the detector. x points to the newest of mt samples in
 * a linear buffer (interleaved re, im; x[-2 (mt-1)] is the oldest).
 * Returns true when a candidate is complete (g->cand_* hold it).
 */
static inline __attribute__((always_inline)) bool
det_sample(struct gfe *g, const float *xnew, fart_sample_t idx,
           const float *ypre)
{
    unsigned k = g->k, mt = g->mt;
    const float *x = xnew - 2 * (mt - 1);
    float y[2];
    if (ypre) {
        y[0] = ypre[0];
        y[1] = ypre[1];
    } else {
        fart_kern_firc(x, g->mf2, (2 * mt + 3) / 4, y);
    }
    float yr = y[0], yi = y[1];
    if (g->cc_on) {
        /*
         * A carrier with the burst (carrier.h) is a slow tone here. Its
         * products with the signal do not average out over the sync
         * word, and its power counts in psum. Take the mean of the
         * window of CG_HP_SYMS symbols around a sample away from the
         * sample: the tone goes, the signal loses little. The output is
         * half a window late.
         */
        const unsigned W = CG_HP_SYMS * k;
        fart_cf32_t old = g->hp_ring[g->hp_pos];
        g->hp_ring[g->hp_pos] = yr + I * yi;
        fart_fsum_add(&g->hp_re, yr);
        fart_fsum_add(&g->hp_re, -crealf(old));
        fart_fsum_add(&g->hp_im, yi);
        fart_fsum_add(&g->hp_im, -cimagf(old));
        g->hp_pos = g->hp_pos + 1 == W ? 0 : g->hp_pos + 1;
        if (g->hp_pos == 0) {
            /* the sums again from the window: no error stays longer
             * than one window */
            g->hp_re = g->hp_im = (struct fart_fsum){ 0.0f, 0.0f };
            for (unsigned j = 0; j < W; j++) {
                fart_fsum_add(&g->hp_re, crealf(g->hp_ring[j]));
                fart_fsum_add(&g->hp_im, cimagf(g->hp_ring[j]));
            }
        }
        fart_cf32_t mid = g->hp_ring[(g->hp_pos + W / 2) % W];
        yr = crealf(mid) - fart_fsum_get(&g->hp_re) / (float)W;
        yi = cimagf(mid) - fart_fsum_get(&g->hp_im) / (float)W;
    }

    unsigned ph = g->phase;
    float pr = crealf(g->yk[ph]), pi = cimagf(g->yk[ph]);
    g->yk[ph] = yr + I * yi;
    /* d = y conj(y one symbol earlier) */
    float dr = yr * pr + yi * pi, di = yi * pr - yr * pi;
    float *ring_r = g->dre + 2u * CG_SYNC_SYMS * ph;
    float *ring_i = g->dim + 2u * CG_SYNC_SYMS * ph;
    unsigned pos = g->dpos[ph];
    ring_r[pos] = ring_r[pos + CG_SYNC_SYMS] = dr;
    ring_i[pos] = ring_i[pos + CG_SYNC_SYMS] = di;
    pos = pos + 1 == CG_SYNC_SYMS ? 0 : pos + 1;
    g->dpos[ph] = pos;
    g->phase = ph + 1 == k ? 0 : ph + 1;

    float p = yr * yr + yi * yi;
    fart_fsum_add(&g->psum, p);
    fart_fsum_add(&g->psum, -g->pw[g->pwpos]);
    g->pw[g->pwpos] = p;
    g->pwpos = g->pwpos + 1 == CG_SYNC_SYMS * k ? 0 : g->pwpos + 1;
    if (g->pwpos == 0)
        g->psum = fart_fsum_of(g->pw, CG_SYNC_SYMS * k);
    g->det_n++;

    /* correlation with the sign pattern: window pos .. pos + SYNC - 1 */
    /*
     * Pre-test on the signs of the products: two shift registers per
     * sample phase, XOR with the sign pattern and a bit count give the
     * correlation of the signs. It needs no power estimate and takes a
     * few operations. Only the samples that pass it (a few percent in
     * noise) get the correlation of the values.
     */
    uint64_t sr = (g->sgn_r[ph] << 1) | (dr < 0 ? 1u : 0u);
    uint64_t si = (g->sgn_i[ph] << 1) | (di < 0 ? 1u : 0u);
    g->sgn_r[ph] = sr;
    g->sgn_i[ph] = si;
    int hr = (int)CG_SYNC_SYMS - 2 * popcount64((sr ^ g->pat_bits) & CG_SYNC_MASK);
    int hi = (int)CG_SYNC_SYMS - 2 * popcount64((si ^ g->pat_bits) & CG_SYNC_MASK);
    if (hr * hr + hi * hi < CG_DET_SIGN_MIN * CG_DET_SIGN_MIN && !g->cand)
        return false;

    float ps = fart_fsum_get(&g->psum);
    float lim = g->det_thr2 * ps * ps;
    float c_r = fart_kern_corr1(ring_r + pos, g->pat, CG_SYNC_SYMS);
    float c_i = fart_kern_corr1(ring_i + pos, g->pat, CG_SYNC_SYMS);
    float c2 = c_r * c_r + c_i * c_i;

    if (g->cand) {
        if (c2 > g->cand_ratio * ps * ps) {
            g->cand_ratio = c2 / (ps * ps);
            g->cand_idx = idx;
            g->cand_c = c_r + I * c_i;
        } else if (idx - g->cand_idx >= k + 1) {
            g->cand = false;
            return true;
        }
        return false;
    }
    if (c2 > lim && ps > 0 && idx >= g->det_from &&
        g->det_n >= det_warm(g)) {
        g->cand = true;
        g->cand_ratio = c2 / (ps * ps);
        g->cand_idx = idx;
        g->cand_c = c_r + I * c_i;
    }
    return false;
}

/*
 * Run the detector on the history from g->proc up to `end`. Stops after
 * a complete candidate (returns true, g->proc is the next sample).
 */
static bool det_run(struct gfe *g, fart_sample_t end)
{
    const unsigned mt = g->mt, blk = 64;
    while (g->proc < end) {
        size_t n = end - g->proc < blk ? (size_t)(end - g->proc) : blk;
        /* linear buffer: carry (mt - 1 samples) + block */
        if (g->xc_n < mt - 1) {
            memset(g->xc, 0, 2 * (mt - 1) * sizeof(float));
            g->xc_n = mt - 1;
        }
        hist_copy(g, g->proc, n, (fart_cf32_t *)(g->xc + 2 * (mt - 1)));
        /* zeros after the block for the 4-lane filter loop */
        memset(g->xc + 2 * (mt - 1 + n), 0, 4 * sizeof(float));
        size_t used = n;
        bool hit = false;
        float yb[2 * 64];
        fart_kern_firc_blk(g->xc, g->mf2, (2 * mt + 3) / 4, (unsigned)n, yb);
        for (size_t i = 0; i < n; i++) {
            if (det_sample(g, g->xc + 2 * (mt - 1 + i), g->proc + i,
                           yb + 2 * i)) {
                used = i + 1;
                hit = true;
                break;
            }
        }
        /* keep the last mt - 1 samples as the carry */
        memmove(g->xc, g->xc + 2 * used, 2 * (mt - 1) * sizeof(float));
        g->proc += used;
        if (hit)
            return true;
    }
    return false;
}

/* Start the search again so that hits are possible from `from` on. The
 * detector is first fed with the history before `from`. */
static void search_restart(struct gfe *g, fart_sample_t from)
{
    size_t warm = det_warm(g);
    fart_sample_t oldest = hist_oldest(g);
    fart_sample_t begin = from > warm ? from - warm : 0;
    if (begin < oldest)
        begin = oldest;
    if (begin > g->wr)
        begin = g->wr;
    det_reset(g, from);
    g->proc = begin;
    g->state = CG_SEARCH;
}

/* ------------------------------------------------------------------ */
/* Verify: start, CFO, phase and amplitude from lead + sync            */

static float wrap_pi(float x)
{
    while (x > (float)M_PI)
        x -= 2.0f * (float)M_PI;
    while (x < -(float)M_PI)
        x += 2.0f * (float)M_PI;
    return x;
}

/* exp(j a) */
static inline fart_cf32_t cis(float a)
{
    return cosf(a) + I * sinf(a);
}

/* Segment sums of r conj(ref) exp(-j 2 pi f i). Returns the count. */
static unsigned seg_sums(const fart_cf32_t *r, const fart_cf32_t *ref,
                         size_t n, size_t seg, float f, fart_cf32_t *s)
{
    unsigned ns = 0;
    fart_cf32_t w = cis(-2.0f * (float)M_PI * f);
    fart_cf32_t rot = 1.0f;
    for (size_t b = 0; b + seg <= n; b += seg) {
        fart_cf32_t z = 0;
        for (size_t i = b; i < b + seg; i++) {
            z += r[i] * conjf(ref[i]) * rot;
            rot *= w;
        }
        rot /= cabsf(rot);
        s[ns++] = z;
    }
    return ns;
}

static bool verify(struct gfe *g)
{
    unsigned k = g->k;
    size_t nref = g->nref, seg = CG_SEG_SYMS * k;
    long span = (long)k;
    int64_t s0 = (int64_t)g->cand_idx - g->det_delay;
    fart_sample_t oldest = hist_oldest(g);
    if (s0 + (int64_t)nref / 2 < (int64_t)oldest)
        return false;
    /* samples s0 - span .. s0 + span + nref + 1: the newest is before
     * the candidate index; samples before the history count as zero */
    size_t nr = nref + 2 * (size_t)span + 2;
    fart_cf32_t *r = g->vr, *r0 = g->vr0, *ref = g->vref, *s = g->vs;
    {
        int64_t first = s0 - span, skip = 0;
        if (first < (int64_t)oldest)
            skip = (int64_t)oldest - first;
        memset(r, 0, (size_t)skip * sizeof(*r));
        hist_copy(g, (fart_sample_t)(first + skip), nr - (size_t)skip, r + skip);
    }
    int cc_pass = 0;           /* 1: r is without a first estimate of the
                                * carrier; r0 holds the samples as they
                                * came in */
    if (g->cc_on)
        memcpy(r0, r, nr * sizeof(*r));
cc_again:;

    float fc = g->cand_ext ? (g->cand_cfo_valid ? g->cand_cfo : 0.0f)
                           : wrap_pi(cargf(g->cand_c) - g->det_arg0) /
                                 (2.0f * (float)M_PI * (float)k);
    if (g->cc_on && cc_pass == 0) {
        /* A strong carrier spoils the search for the start and the
         * tests below. First estimate: the mean of the samples with the
         * coarse carrier offset removed (the sync word alone has a small
         * mean). The fit at the end corrects it. */
        fart_cf32_t m = 0, w = cis(-2.0f * (float)M_PI * fc), rot = 1.0f;
        float pw = 0;
        for (size_t i = 0; i < nref; i++) {
            m += r[i + (size_t)span] * rot;
            rot *= w;
            pw += crealf(r[i + (size_t)span] * conjf(r[i + (size_t)span]));
        }
        m /= (float)nref;
        pw /= (float)nref;
        if (crealf(m * conjf(m)) > CG_CC_PRE * pw) {
            fart_carrier_sub(r, nr, fc, -span, m);
            cc_pass = 1;
        }
    }
    /* integer start: best sum of segment magnitudes */
    float m[2 * CG_MAX_K + 1];
    long best = 0;
    float bestm = -1.0f;
    for (long o = -span; o <= span; o++) {
        unsigned ns = seg_sums(r + (o + span), g->ref0, nref, seg, fc, s);
        float a = 0;
        for (unsigned i = 0; i < ns; i++)
            a += cabsf(s[i]);
        m[o + span] = a;
        if (a > bestm) {
            bestm = a;
            best = o;
        }
    }
    /* early exit: most candidates in noise end here. A burst gives
     * about sqrt(S / (S + N)) (per sample), noise about 0.2. */
    {
        float er0 = 0, es0 = 0;
        const fart_cf32_t *q = r + (best + span);
        for (size_t i = 0; i < nref; i++) {
            er0 += crealf(q[i] * conjf(q[i]));
            es0 += crealf(g->ref0[i] * conjf(g->ref0[i]));
        }
        if (bestm * bestm < CG_COARSE_MIN * CG_COARSE_MIN * er0 * es0)
            return false;
    }
    /* fraction by a parabola through the peak and its neighbours */
    float frac = 0;
    if (best > -span && best < span) {
        float a = m[best + span - 1], b = m[best + span], c = m[best + span + 1];
        float den = a - 2 * b + c;
        if (den < 0)
            frac = 0.5f * (a - c) / den;
    }
    /* start s0 + best + frac: the integer part apart, a sample index
     * does not fit into a float */
    float ffl = floorf(frac);
    int64_t si = s0 + best + (int64_t)ffl;
    unsigned sub = (unsigned)lroundf((frac - ffl) * CG_QSUB);
    if (sub >= CG_QSUB) {
        sub = 0;
        si++;
    }
    /* reference at this fraction; r index of the burst start */
    const fart_cf32_t *rr = r + (si - (s0 - span));
    if (sub == 0)
        memcpy(ref, g->ref0, nref * sizeof(*ref));
    else
        cg_synth(&g->pulse, g->alpha, CG_PRE_SYMS + CG_SYNC_SYMS + CG_GL, sub, 0, nref, ref);

    /* fine CFO: best coherent sum of the segments over a grid */
    unsigned ns = seg_sums(rr, ref, nref, seg, fc, s);
    {
        /* The later segments must carry their part of the correlation.
         * The first ones need not: a burst whose first symbols are lost
         * (receiver not yet on, a hole in the transmitter) still decodes,
         * because the header comes after the sync word. */
        float amin = 0, asum = 0;
        for (unsigned i = 0; i < ns; i++) {
            float e = 0, a;
            for (size_t q = i * seg; q < (i + 1) * seg; q++)
                e += crealf(ref[q] * conjf(ref[q]));
            a = e > 0 ? cabsf(s[i]) / e : 0;
            asum += a;
            if (i >= ns / 2 && (i == ns / 2 || a < amin))
                amin = a;
        }
        if (amin * (float)ns < CG_BALANCE_MIN * asum)
            return false;
    }
    float bestp = -1;
    int bq = 0;
    const int grid = 32;
    float pw[2 * 32 + 1];
    for (int q = -grid; q <= grid; q++) {
        /* phase step per segment */
        float dph = (float)M_PI * 0.9f * (float)q / (float)grid;
        fart_cf32_t z = 0;
        for (unsigned i = 0; i < ns; i++)
            z += s[i] * cis(-dph * (float)i);
        float pwr = crealf(z * conjf(z));
        pw[q + grid] = pwr;
        if (pwr > bestp) {
            bestp = pwr;
            bq = q;
        }
    }
    float fq = (float)bq;
    if (bq > -grid && bq < grid) {
        float a = pw[bq + grid - 1], b = pw[bq + grid], c = pw[bq + grid + 1];
        float den = a - 2 * b + c;
        if (den < 0)
            fq += 0.5f * (a - c) / den;
    }
    float f = fc + 0.9f * fq / (float)grid / (2.0f * (float)seg);

    /* coherent sum over the whole reference */
    fart_cf32_t z = 0;
    float er = 0, es = 0;
    fart_cf32_t w = cis(-2.0f * (float)M_PI * f), rot = 1.0f;
    for (size_t i = 0; i < nref; i++) {
        z += rr[i] * conjf(ref[i]) * rot;
        rot *= w;
        er += crealf(rr[i] * conjf(rr[i]));
        es += crealf(ref[i] * conjf(ref[i]));
    }
    if (er <= 0 || es <= 0)
        return false;
    float rho = crealf(z * conjf(z)) / (er * es);
    if (rho < CG_VERIFY_MIN)
        return false;
    g->b_start = (fart_sample_t)si;
    g->b_sub = sub;
    g->b_f = f;
    g->b_amp = cabsf(z) / es;
    g->d_theta = cargf(z);
    g->b_rho = 0;
    if (g->cc_on) {
        /* joint fit of the gain and of the carrier of the transmitter */
        fart_cf32_t h, d;
        long o = (long)(rr - r);
        if (fart_carrier_fit(r0 + o, ref, nref, f, &h, &d) && cabsf(h) > 0) {
            if (cc_pass == 0 && cabsf(d) > CG_CC_AGAIN * cabsf(h)) {
                /* a strong carrier: start, CFO and gain once more
                 * without it */
                fart_carrier_sub(r, nr, f, -o, d);
                cc_pass = 1;
                goto cc_again;
            }
            g->b_amp = cabsf(h);
            g->d_theta = cargf(h);
            g->b_rho = d / h;
        }
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* Demodulator                                                         */

static void demod_set_filter(struct gfe *g)
{
    /* taps for the current timing fraction, with the CFO rotation
     * relative to the symbol centre (pulse sample 2 k) */
    for (unsigned t = 0; t < g->mt; t++) {
        float ph = -2.0f * (float)M_PI * g->b_f *
                   (float)((int)(g->j_lo + t) - 2 * (int)g->k);
        g->d_h[t] = g->mf[g->d_sub][t] * cis(ph);
    }
    /* the carrier of the transmitter at the filter output: a constant
     * with the symbol rotation (the filter has the gain sum / g0) */
    {
        float sum = 0;
        for (unsigned t = 0; t < g->mt; t++)
            sum += g->mf[g->d_sub][t];
        g->d_dc = g->b_rho * (sum / g->g0);
    }
    g->d_h_sub = g->d_sub;
}

static void demod_start(struct gfe *g)
{
    unsigned k = g->k;
    /* phase at the centre of symbol n: theta0 + 2 pi f (n k + 2 k) */
    g->d_omega = 2.0f * (float)M_PI * g->b_f * (float)k;
    g->d_theta += 2.0f * (float)M_PI * g->b_f * (float)(2 * k);
    g->d_tau = 0;
    g->d_shift = 0;
    g->d_sub = g->b_sub;
    g->d_h_sub = CG_QSUB; /* force the first filter set-up */
    g->d_next = 0;
    g->d_zim_prev = 0;
    g->d_b1 = g->d_b2 = 0;
    g->d_pn = 0x1ff;
}

/* Samples needed (index after the last one) to demodulate symbol n. */
static fart_sample_t demod_need(const struct gfe *g, size_t n)
{
    return g->b_start + n * g->k + g->j_lo + g->mt + 2;
}

/* The samples of the burst up to `upto` (IQ events). */
static void ship_iq(struct gfe *g, fart_sample_t upto)
{
    if (upto > g->iq_end)
        upto = g->iq_end;
    while (g->iq_next < upto) {
        size_t n = upto - g->iq_next < GFE_IQ_CHUNK ?
                       (size_t)(upto - g->iq_next) : GFE_IQ_CHUNK;
        struct fart_fe_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = FART_FE_EV_IQ;
        ev.index = g->iq_next;
        ev.u.iq.n = (uint32_t)n;
        hist_copy(g, g->iq_next, n, (fart_cf32_t *)g->cout);
        g->iq_next += n;
        fe_emit(&g->base, &ev, g->cout, n * sizeof(fart_cf32_t));
    }
}

/* The payload symbols since the last SOFT event, with their soft bits and
 * decisions, to the back end; first the samples that the estimates of
 * the back end compare up to them. */
static void soft_flush(struct gfe *g)
{
    if (g->c_n == 0)
        return;
    size_t to = g->c_first + g->c_n;
    ship_iq(g, g->b_start + to * g->k + (g->b_sub ? 1u : 0u));
    struct fart_fe_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = FART_FE_EV_SOFT;
    ev.index = g->b_start;
    ev.u.soft.first_sym = (uint32_t)g->c_first;
    ev.u.soft.nsym = (uint32_t)g->c_n;
    ev.u.soft.first_bit = (uint32_t)(g->c_first - (CG_PRE_SYMS + CG_SYNC_SYMS +
                                                   CG_HDR_SYMS));
    ev.u.soft.nbits = (uint32_t)g->c_n;
    memcpy(g->cout, g->csoft, g->c_n);
    memcpy(g->cout + g->c_n, g->cdec, g->c_n);
    g->c_n = 0;
    fe_emit(&g->base, &ev, g->cout, 2 * ev.u.soft.nsym);
}

/*
 * Demodulate symbols d_next .. to - 1. Symbols before the header are
 * known (data-aided loops). Soft bits of the symbols from `first_out`
 * on go to out (whitening removed), or into the next SOFT event while
 * d_pay is set.
 */
static void demod(struct gfe *g, size_t to, size_t first_out,
                  uint8_t *out, fart_sample_t limit)
{
    unsigned k = g->k, mt = g->mt;
    const size_t e = CG_PRE_SYMS + CG_SYNC_SYMS - 1; /* last sync symbol */
    float inv_a = 1.0f / (g->b_amp * g->g0);
    float g1n = g->g1 / g->g0;
    /*
     * Laurent: the burst is close to sum c_n C0(t - n T), with
     * c_n = j^(alpha_0 + .. + alpha_n). With rot_n = c_e j^(n - e) the
     * value c_n / rot_n is real: B_n = +-1, B_e = 1, B_(n-1) = B_n alpha_n.
     * After the sync word B_n is the precoded bit.
     */
    static const fart_cf32_t jpow[4] = { 1, I, -1, -I };
    fart_cf32_t x[CG_MAX_MT + 1];
    long cnt_e = 0;
    for (size_t n = 0; n <= e; n++)
        cnt_e += g->alpha[n];
    int8_t known[CG_PRE_SYMS + CG_SYNC_SYMS];
    known[e] = 1;
    for (size_t n = e; n > 0; n--)
        known[n - 1] = (int8_t)(known[n] * g->alpha[n]);

    size_t n;
    for (n = g->d_next; n < to; n++) {
        fart_sample_t base = g->b_start + n * k + g->j_lo + (fart_sample_t)g->d_shift;
        /* streaming: stop at the first symbol whose samples are not all
         * in; the loops go on from it in the next call */
        if (base + mt > limit)
            break;
        if (g->d_sub != g->d_h_sub)
            demod_set_filter(g);
        hist_copy(g, base, mt, x);
        fart_cf32_t y = 0;
        for (unsigned t = 0; t < mt; t++)
            y += x[t] * g->d_h[t];
        /* remove the carrier and the known rotation of the symbol */
        fart_cf32_t rot = jpow[(cnt_e + (long)n - (long)e) & 3];
        float bk = n <= e ? (float)known[n] : 0; /* 0 = not known */
        float th = g->d_theta;
        fart_cf32_t z = y * conjf(rot) * (cosf(th) - I * sinf(th)) * inv_a;
        if (g->cc_on)
            z -= g->d_dc * conjf(rot);
        float zr = crealf(z), zi = cimagf(z);
        float b = bk != 0 ? bk : (zr >= 0 ? 1.0f : -1.0f);

        /* Im z_(n-1) = g1 (b_n - b_(n-2)) + phase error * b_(n-1);
         * the part with (b_n + b_(n-2)) is the timing error. */
        float ep = 0, et = 0;
        if (n >= 2 && g->d_b1 != 0 && g->d_b2 != 0) {
            float isi = g1n * (b - g->d_b2);
            ep = (g->d_zim_prev - isi) * g->d_b1;
            et = g->d_zim_prev * 0.5f * (b + g->d_b2);
        }
        g->d_theta += g->d_omega + CG_PLL_K1 * ep;
        g->d_omega += CG_PLL_K2 * ep;
        if (g->d_theta > (float)M_PI)
            g->d_theta -= 2.0f * (float)M_PI;
        else if (g->d_theta < -(float)M_PI)
            g->d_theta += 2.0f * (float)M_PI;
        g->d_tau += CG_TIM_K * (float)k * et;
        /* apply the timing correction in steps of 1/QSUB sample */
        if (et != 0) {
            float st = (float)g->b_sub + g->d_tau * CG_QSUB + 0.5f;
            long q = (long)floorf(st);
            long fl = q >= 0 ? q / (long)CG_QSUB
                             : -(((long)CG_QSUB - 1 - q) / (long)CG_QSUB);
            g->d_shift = fl;
            g->d_sub = (unsigned)(q - fl * (long)CG_QSUB);
        }
        g->d_zim_prev = zi;
        g->d_b2 = g->d_b1;
        g->d_b1 = b;

        if (n >= first_out) {
            float v = 127.5f + 127.5f * CG_SOFT_GAIN * zr;
            if (pn9(&g->d_pn))
                v = 255.0f - v;
            uint8_t sb = v < 0 ? 0 : v > 255.0f ? 255 : (uint8_t)v;
            if (g->d_pay) {
                if (g->c_n == 0)
                    g->c_first = n;
                g->csoft[g->c_n] = sb;
                g->cdec[g->c_n] = (int8_t)b;
                if (++g->c_n == GFE_CHUNK) {
                    soft_flush(g);
                }
            } else {
                out[n - first_out] = sb;
            }
        }
    }
    g->d_next = n;
}

/* ------------------------------------------------------------------ */
/* State machine                                                       */

/* SYNC of a new burst. */
static void emit_sync(struct gfe *g)
{
    struct fart_fe_event ev;
    memset(&ev, 0, sizeof(ev));
    g->base.burst++;
    g->det_failed = false;
    ev.type = FART_FE_EV_SYNC;
    ev.index = g->b_start;
    ev.u.sync.sub = g->b_sub;
    ev.u.sync.sub_steps = CG_QSUB;
    ev.u.sync.cfo = g->b_f;
    ev.u.sync.amp = g->b_amp;
    ev.u.sync.phase = g->d_theta;
    ev.u.sync.carrier_i = crealf(g->b_rho);
    ev.u.sync.carrier_q = cimagf(g->b_rho);
    fe_emit(&g->base, &ev, NULL, 0);
}

/* h: the header that failed (HEADER, LENGTH) with its channel errors,
 * or NULL. */
static void emit_drop(struct gfe *g, int reason, const uint8_t *h,
                      unsigned nerr)
{
    struct fart_fe_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = FART_FE_EV_DROP;
    ev.index = g->b_start;
    ev.u.drop.reason = (uint8_t)reason;
    ev.u.drop.nerr = FART_FE_NERR_NONE;
    if (h) {
        ev.u.drop.nerr = (uint8_t)nerr;
        memcpy(ev.u.drop.hdr, h, CG_HDR_BYTES);
    }
    fe_emit(&g->base, &ev, NULL, 0);
}

static void do_header(struct gfe *g)
{
    const size_t h0 = CG_PRE_SYMS + CG_SYNC_SYMS;
    uint8_t soft[CG_HDR_SYMS];
    cg_lead_sync(g->alpha);
    demod_start(g);
    g->d_pay = false;
    demod(g, h0 + CG_HDR_SYMS, h0, soft, CG_NO_LIMIT);
    uint8_t h[CG_HDR_BYTES];
    fart_viterbi_decode(g->hdr_vit, FART_CONV_K9_R12, soft, CG_HDR_BYTES, h);
    g->base.st.detected++;
    const struct fart_phy_profile *pr = NULL;
    size_t len = 0;
    /* The decoder finds a code word near any input, and the CRC has only
     * 8 bits. A real header has few channel errors, a false detection has
     * about 1 in 5: count them (for every header, for the events). */
    uint8_t he[CG_HDR_SYMS / 8];
    unsigned nerr = 0;
    fart_conv_encode(FART_CONV_K9_R12, h, CG_HDR_BYTES, he);
    for (unsigned i = 0; i < CG_HDR_SYMS; i++)
        nerr += ((he[i / 8] >> (7 - i % 8)) & 1u) != (soft[i] > 127 ? 1u : 0u);
    bool ok = fart_hdr_crc8(h, 3, CG_HDR_CRC_INIT) == h[3] &&
              nerr <= CG_HDR_MAX_ERR;
    if (ok) {
        pr = cg_family_profile(g->prof, h[0]);
        len = ((size_t)(h[1] & 0x1fu) << 8) | h[2];
        g->b_code = (h[1] & 0x80u) ? FART_PHY_CODE_LDPC : FART_PHY_CODE_CONV;
        /* RV bits: 0 for the convolutional code */
        g->b_rv = (h[1] >> 5) & 3u;
        if (!g->b_code && g->b_rv)
            ok = false;
        /* the LDPC bit on a profile that has no such code: not a header */
        if (!pr || (g->b_code && !fart_pfec_ldpc_rate(pr)))
            ok = false;
        /* no LDPC bit on a profile without a convolutional code */
        if (pr && !g->b_code && !fart_pfec_has_conv(pr))
            ok = false;
    }
    if (!ok) {
        g->base.st.header_errors++;
        search_restart(g, g->b_peak + 2 * g->k);
        emit_drop(g, FART_FE_DROP_HEADER, h, nerr);
        return;
    }
    if (len == 0 || len > g->prof->max_frame_len) {
        g->base.st.too_long++;
        search_restart(g, g->b_peak + 2 * g->k);
        emit_drop(g, FART_FE_DROP_LENGTH, h, nerr);
        return;
    }
    memcpy(g->b_hdr, h, sizeof(h));
    g->b_prof = pr;
    g->b_len = len;
    size_t S = cg_burst_syms(g->b_code, pr, len);
    g->b_need = demod_need(g, S - CG_TAIL_SYMS - 1);
    g->busy_until = g->b_start + S * g->k;
    g->state = CG_PAYLOAD;
    g->b_S = S;
    g->d_pay = true;
    g->c_n = 0;
    g->iq_next = g->b_start + CG_RAMP_SYMS * g->k + 1;
    g->iq_end = g->b_start + (S - CG_TAIL_SYMS) * g->k;

    struct fart_fe_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = FART_FE_EV_HEADER;
    ev.index = g->b_start;
    memcpy(ev.u.header.hdr, h, sizeof(h));
    ev.u.header.profile = pr->id;
    ev.u.header.code = (uint8_t)g->b_code;
    ev.u.header.rv = (uint8_t)g->b_rv;
    ev.u.header.len = (uint16_t)len;
    ev.u.header.nsym = (uint32_t)S;
    ev.u.header.nbits = (uint32_t)fart_coded_bits(g->b_code, pr, len);
    ev.u.header.end = g->busy_until;
    ev.u.header.nerr = (uint8_t)nerr;
    fe_emit(&g->base, &ev, NULL, 0);
}

/* Payload symbols as far as the samples are in. */
static void payload_step(struct gfe *g)
{
    demod(g, g->b_S - CG_TAIL_SYMS, 0, NULL, g->wr);
    soft_flush(g);
}

static void do_payload(struct gfe *g)
{
    size_t S = g->b_S;
    demod(g, S - CG_TAIL_SYMS, 0, NULL, CG_NO_LIMIT);
    soft_flush(g);
    ship_iq(g, g->iq_end);
    g->d_pay = false;

    struct fart_fe_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = FART_FE_EV_END;
    /* the back end estimates the carrier of the sender itself */
    ev.u.end.carrier_valid = g->cc_on;
    /* the frame of the back end ends here (fart_phy_rx_meta.end) */
    fart_sample_t start = g->b_start + (g->b_sub >= CG_QSUB / 2 ? 1 : 0);
    fart_sample_t end = start + S * g->k;
    ev.index = end;
    if (end > g->busy_until)
        g->busy_until = end;
    /* The next burst cannot start before the last payload symbol ends,
     * so the detector cannot peak before the end of its sync word. A hit
     * before that is the end of this burst against the noise after it. */
    search_restart(g, g->b_start + (S - CG_TAIL_SYMS) * g->k +
                          (fart_sample_t)(g->det_delay - (long)g->k));
    fe_emit(&g->base, &ev, NULL, 0);
}

/*
 * Power gate of the capture search. The detector costs as much per
 * sample as a large part of the demodulator, so inside an open burst it
 * runs only while the power over one sync word (cap_win samples) is above
 * P0 (1 + r^2 / 4): P0 is the power over the sync word of the open burst
 * (signal and noise), r the level ratio of the margin. A burst r times
 * stronger raises the power to P0 + r^2 S (S: signal part of P0), so it
 * opens the gate while it fills a quarter of the window or more, also
 * for an open burst with a signal 5 dB under the noise per sample. When
 * the gate opens, the detector starts again one window and its warm-up
 * before the sample that opened it, so it sees the whole sync word of
 * the new burst. It closes after two windows below the threshold.
 * Returns true while the detector must run, up to `end`.
 */
static bool cap_gate(struct gfe *g, fart_sample_t end)
{
    const unsigned W = g->cap_win;
    if (g->cap_burst != g->b_start) {
        /* a new open burst: P0 from its sync word */
        if (g->wr < g->b_start + W || g->b_start < hist_oldest(g))
            return false;
        struct fart_fsum s = { 0.0f, 0.0f };
        for (fart_sample_t i = g->b_start; i < g->b_start + W; i++) {
            fart_cf32_t x = g->hist[i & g->hist_mask];
            fart_fsum_add(&s, crealf(x) * crealf(x) + cimagf(x) * cimagf(x));
        }
        g->cap_burst = g->b_start;
        g->cap_pos = g->b_start + W;
        g->cap_sum = s;
        g->cap_thr = fart_fsum_get(&s) *
                     (1.0f + 0.25f * g->cap_ratio * g->cap_ratio);
        g->cap_on = false;
    }
    if (g->cap_pos < hist_oldest(g) + W)
        g->cap_pos = hist_oldest(g) + W; /* cannot happen in the burst */
    for (; g->cap_pos < end; g->cap_pos++) {
        fart_cf32_t x = g->hist[g->cap_pos & g->hist_mask];
        fart_cf32_t y = g->hist[(g->cap_pos - W) & g->hist_mask];
        fart_fsum_add(&g->cap_sum, crealf(x) * crealf(x) + cimagf(x) * cimagf(x));
        fart_fsum_add(&g->cap_sum,
                      -(crealf(y) * crealf(y) + cimagf(y) * cimagf(y)));
        if (fart_fsum_get(&g->cap_sum) < g->cap_thr)
            continue;
        g->cap_last = g->cap_pos;
        if (!g->cap_on) {
            /* start the detector one window and its warm-up earlier */
            fart_sample_t from = g->cap_pos > W ? g->cap_pos - W : 0;
            size_t warm = det_warm(g);
            fart_sample_t begin = from > warm ? from - warm : 0;
            if (begin < hist_oldest(g))
                begin = hist_oldest(g);
            det_reset(g, from);
            g->proc = begin;
            g->cap_on = true;
        }
    }
    if (g->cap_on && g->cap_pos > g->cap_last + 2u * W) {
        /* quiet again: this call still runs the detector to `end` */
        g->cap_on = false;
        return true;
    }
    return g->cap_on;
}

/*
 * Capture (fart_phy_set_capture): the detector runs on during an open
 * burst. A candidate that verifies, starts more than two symbols after
 * the open burst (an earlier one is the open burst itself) and has a
 * level of cap_ratio times the level of the open burst or more replaces
 * the open burst, which cannot decode under it.
 * Returns true if it did; the state is then CG_HEADER for the new burst.
 * A weaker candidate leaves the open burst as it was: verify() writes
 * the b_* fields and the carrier phase d_theta, which are saved here.
 * The search runs up to `end`: the samples that are in, or the end of
 * the open burst before it is decoded (search_restart() after the
 * burst starts the search again behind it).
 */
static bool capture(struct gfe *g, fart_sample_t end)
{
    if (g->cap_ratio <= 0 || !cap_gate(g, end))
        return false;
    while (det_run(g, end)) {
        fart_sample_t start = g->b_start, peak = g->b_peak;
        unsigned sub = g->b_sub;
        float f = g->b_f, theta = g->d_theta;
        float amp = g->b_amp;
        fart_cf32_t rho = g->b_rho;
        g->b_peak = g->cand_idx;
        g->cand_ext = false;
        if (verify(g) && g->b_start > start + 2 * g->k &&
            g->b_amp >= amp * g->cap_ratio) {
            g->base.st.captured++;
            g->d_pay = false;
            g->b_need = demod_need(g, CG_PRE_SYMS + CG_SYNC_SYMS +
                                          CG_HDR_SYMS - 1);
            g->state = CG_HEADER;
            if (g->b_need > g->busy_until)
                g->busy_until = g->b_need;
            emit_drop(g, FART_FE_DROP_CAPTURE, NULL, 0);
            emit_sync(g);
            return true;
        }
        g->b_start = start;
        g->b_peak = peak;
        g->b_sub = sub;
        g->b_f = f;
        g->d_theta = theta;
        g->b_amp = amp;
        g->b_rho = rho;
    }
    return false;
}

/*
 * The det stage on the samples from g->proc to wr, in the pieces of the
 * history. Returns 1 with a candidate (cand_idx, cand_ext, cand_cfo*), 0
 * when all samples are used without one, -1 when the stage failed.
 */
static int det_stage(struct gfe *g)
{
    const struct fart_fe_stage_ops *ops = g->base.det_ops;
    size_t size = g->hist_mask + 1;
    while (g->proc < g->wr) {
        size_t o = g->proc & g->hist_mask;
        size_t n = g->wr - g->proc < size - o ? (size_t)(g->wr - g->proc)
                                                 : size - o;
        struct fart_fe_hit hit;
        memset(&hit, 0, sizeof(hit));
        int r = ops->det(g->base.det_ctx, g->hist + o, n, g->proc,
                         g->proc + n + g->block, &hit);
        if (r < 0 || (r > 0 && hit.used > n))
            return -1;
        if (r == 0) {
            g->proc += n;
            continue;
        }
        g->proc += hit.used;
        /* as the C detector: the peak is det_delay after the start, and
         * none before det_from */
        fart_sample_t peak = hit.start + (fart_sample_t)g->det_delay;
        if (peak < g->det_from)
            continue;
        g->cand_idx = peak;
        g->cand_ext = true;
        g->cand_cfo_valid = hit.cfo_valid;
        g->cand_cfo = hit.cfo;
        return 1;
    }
    return 0;
}

static void advance(struct gfe *g)
{
    for (;;) {
        switch (g->state) {
        case CG_SEARCH: {
            /* a candidate needs the samples up to the end of the sync
             * word plus the search span; they are before cand_idx + k */
            if (g->base.det_ops && !g->det_failed) {
                int r = det_stage(g);
                if (r < 0) {
                    /* the C detector from here, until a burst */
                    g->det_failed = true;
                    search_restart(g, g->proc);
                    break;
                }
                if (r == 0)
                    return;
            } else {
                g->cand_ext = false;
                if (!det_run(g, g->wr))
                    return;
            }
            g->b_peak = g->cand_idx;
            /* verify needs samples up to start + span + nref + 1 */
            if (!verify(g))
                break;
            g->b_need = demod_need(g, CG_PRE_SYMS + CG_SYNC_SYMS +
                                          CG_HDR_SYMS - 1);
            g->state = CG_HEADER;
            g->busy_until = g->b_need;
            emit_sync(g);
            break;
        }
        case CG_HEADER:
            if (g->wr < g->b_need) {
                if (capture(g, g->wr))
                    break;
                return;
            }
            if (capture(g, g->b_need))
                break;
            do_header(g);
            break;
        case CG_PAYLOAD:
            if (g->wr < g->b_need) {
                payload_step(g);
                if (capture(g, g->wr))
                    break;
                return;
            }
            if (capture(g, g->b_need))
                break;
            do_payload(g);
            break;
        }
    }
}

static void cg_reset(struct gfe *g)
{
    bool open = g->state != CG_SEARCH;
    det_reset(g, 0);
    g->proc = g->wr;
    g->valid_from = g->wr;
    g->state = CG_SEARCH;
    g->busy_until = 0;
    g->d_pay = false;
    g->base.st.gaps++;
    if (open)
        emit_drop(g, FART_FE_DROP_GAP, NULL, 0);
}

static struct gfe *to_gfe(fart_fe_t *fe)
{
    return (struct gfe *)fe;
}

static void gfe_samples(fart_fe_t *fe, const fart_cf32_t *iq, size_t n,
                        fart_sample_t first_sample)
{
    struct gfe *g = to_gfe(fe);
    if (g->have_next && first_sample != g->wr) {
        g->wr = first_sample;
        cg_reset(g);
    } else if (!g->have_next) {
        g->wr = first_sample;
        g->proc = first_sample;
        g->valid_from = first_sample;
        g->det_from = first_sample;
    }
    g->have_next = true;
    size_t size = g->hist_mask + 1;
    /* in pieces, so that the state machine never falls behind by more
     * than a part of the history */
    const size_t piece = g->block;
    while (n > 0) {
        size_t m = n < piece ? n : piece;
        size_t o = g->wr & g->hist_mask;
        size_t a = size - o < m ? size - o : m;
        memcpy(g->hist + o, iq, a * sizeof(*iq));
        if (a < m)
            memcpy(g->hist, iq + a, (m - a) * sizeof(*iq));
        g->wr += m;
        iq += m;
        n -= m;
        advance(g);
    }
}

static void gfe_gap(fart_fe_t *fe)
{
    cg_reset(to_gfe(fe));
}

static bool gfe_busy(const fart_fe_t *fe)
{
    const struct gfe *g = (const struct gfe *)fe;
    if (g->state != CG_SEARCH)
        return true;
    return g->have_next && g->wr <= g->busy_until;
}

static int gfe_set_capture(fart_fe_t *fe, float margin_db)
{
    struct gfe *g = to_gfe(fe);
    g->cap_ratio = margin_db > 0 ? powf(10.0f, margin_db / 20.0f) : 0;
    g->cap_win = (CG_PRE_SYMS + CG_SYNC_SYMS) * g->k;
    g->cap_burst = (fart_sample_t)-1;
    return 0;
}

/*
 * Detector constants from a clean burst: the peak value, its angle and
 * its delay from the burst start.
 */
static int calibrate(struct gfe *g)
{
    unsigned k = g->k;
    size_t S = cg_lead_sync(g->alpha);
    /* a few symbols after the sync word, as a header would follow */
    static const int8_t after[8] = { 1, 1, -1, 1, -1, -1, 1, -1 };
    for (unsigned i = 0; i < 8; i++)
        g->alpha[S++] = after[i];
    size_t lead = det_warm(g) + 8, n = lead + S * k;
    /* the burst in the scratch of the calibration, cleared again at the
     * end */
    fart_cf32_t *buf = g->cal;
    if (n > g->cal_n)
        return -1;
    memset(buf, 0, n * sizeof(*buf));
    cg_synth(&g->pulse, g->alpha, S + CG_RAMP_SYMS + 1, 0, 0, S * k, buf + lead);
    /* a very low noise floor in front, so that psum is not zero */
    for (size_t i = 0; i < lead; i++)
        buf[i] = 1e-4f * ((i & 1) ? 1.0f : -1.0f) * (1.0f + I);
    det_reset(g, 0);
    g->det_thr2 = 1e30f; /* no hits */
    float best = 0;
    for (size_t i = 0; i < n; i++) {
        float x[2 * CG_MAX_MT + 4] = { 0 };
        for (unsigned t = 0; t < g->mt; t++) {
            size_t j = i + t;
            fart_cf32_t v = j >= g->mt - 1 ? buf[j - (g->mt - 1)] : 0;
            x[2 * t] = crealf(v);
            x[2 * t + 1] = cimagf(v);
        }
        det_sample(g, x + 2 * (g->mt - 1), i, NULL);
        /* read the detector output again from its state */
        unsigned ph = (g->phase + k - 1) % k;
        unsigned pos = g->dpos[ph];
        const float *wr = g->dre + 2u * CG_SYNC_SYMS * ph + pos;
        const float *wi = g->dim + 2u * CG_SYNC_SYMS * ph + pos;
        float cr = 0, ci = 0;
        for (unsigned j = 0; j < CG_SYNC_SYMS; j++) {
            cr += wr[j] * g->pat[j];
            ci += wi[j] * g->pat[j];
        }
        float ps = fart_fsum_get(&g->psum);
        float ratio = ps > 0 ? (cr * cr + ci * ci) / (ps * ps) : 0;
        /* the peak is after the end of the sync word */
        if (i >= lead + g->nref && ratio > best) {
            best = ratio;
            g->det_delay = (long)i - (long)lead;
            g->det_arg0 = atan2f(ci, cr);
        }
    }
    memset(buf, 0, n * sizeof(*buf));
    if (!(best > 0))
        return -1;
    g->det_thr2 = best * CG_DET_REL * CG_DET_REL;
    return 0;
}

static int gfe_set_carrier_cancel(fart_fe_t *fe, bool on)
{
    struct gfe *g = to_gfe(fe);
    if (g->cc_on == on)
        return 0;
    g->cc_on = on;
    /* the detector constants (threshold, delay) change with it */
    calibrate(g);
    cg_reset(g);
    g->base.st.gaps--;
    return 0;
}

static const struct fe_ops gfe_ops = {
    .samples = gfe_samples,
    .gap = gfe_gap,
    .busy = gfe_busy,
    .set_carrier_cancel = gfe_set_carrier_cancel,
    .set_capture = gfe_set_capture,
};

/* Parameters of the front end of a profile, before its block exists:
 * all that its size depends on. */
struct gfe_params {
    const struct fart_phy_profile *prof;
    unsigned k, mt;
    size_t block, hist_mask, nref, cal_n;
};

static int gfe_params(const struct fart_fe_rx_config *cfg, struct gfe_params *q)
{
    memset(q, 0, sizeof(*q));
    const struct fart_phy_profile *pr =
        cfg ? fart_phy_profile_get(cfg->profile) : NULL;
    if (!pr || pr->framing != FART_PHY_FRAMING_GMSK || pr->k < 2 ||
        pr->k > CG_MAX_K)
        return -1;
    if (fart_conv_enc_bytes(FART_CONV_K9_R12, CG_HDR_BYTES) * 8u !=
        CG_HDR_SYMS)
        return -1;
    unsigned k = pr->k;
    q->prof = pr;
    q->k = k;
    q->block = cfg->block ? cfg->block : FE_BLOCK_DEFAULT;
    q->mt = (7 * k) / 2 - (k + 1) / 2 + 1;
    q->nref = (CG_PRE_SYMS + CG_SYNC_SYMS) * k;
    /* calibration: a sync word, 8 symbols and the warm-up of the detector
     * with the carrier function; also the scratch of the pulse */
    size_t warm = (CG_SYNC_SYMS + 1u + CG_HP_SYMS) * k + q->mt;
    q->cal_n = warm + 8 + (CG_PRE_SYMS + CG_SYNC_SYMS + 8) * k;
    if (q->cal_n * 2 < cg_qfine_len(k))
        q->cal_n = (cg_qfine_len(k) + 1) / 2;
    /* The history: a piece of samples (block) and the samples behind it
     * that the stages read. The detector restarts up to its warm-up
     * behind the end of a header or of a burst, the verify step reads
     * lead, sync and its search span behind a hit, the capture gate a
     * sync word, and the demodulator starts at the burst start when the
     * header is complete. */
    size_t reach = (2u * (CG_PRE_SYMS + CG_SYNC_SYMS + CG_HDR_SYMS) +
                    CG_HP_SYMS + 64u) * k + 4u * q->mt + 256u;
    size_t h = 1;
    while (h < q->block + reach)
        h <<= 1;
    q->hist_mask = h - 1;
    return 0;
}

/* The front end and all its buffers in one block, also for counting (the
 * block of m is NULL, the result too). */
static struct gfe *gfe_layout(struct fe_mem *m, const struct gfe_params *q)
{
    struct gfe *g = fe_mem_take(m, sizeof(*g));
    unsigned k = q->k;
#define GFE_TAKE(ptr, type, count)                                        \
    do {                                                                  \
        void *q_ = fe_mem_take(m, (size_t)(count) * sizeof(type));        \
        if (g)                                                            \
            g->ptr = q_;                                                  \
    } while (0)
    GFE_TAKE(pulse.qfine, float, cg_qfine_len(k));
    GFE_TAKE(pulse.wav, fart_cf32_t, cg_wav_len(k));
    GFE_TAKE(hist, fart_cf32_t, q->hist_mask + 1);
    GFE_TAKE(dre, float, 2u * CG_SYNC_SYMS * k);
    GFE_TAKE(dim, float, 2u * CG_SYNC_SYMS * k);
    GFE_TAKE(pw, float, CG_SYNC_SYMS * k);
    GFE_TAKE(ref0, fart_cf32_t, q->nref);
    GFE_TAKE(cal, fart_cf32_t, q->cal_n);
    GFE_TAKE(csoft, uint8_t, GFE_CHUNK);
    GFE_TAKE(cdec, int8_t, GFE_CHUNK);
    GFE_TAKE(cout, uint8_t, GFE_IQ_CHUNK * sizeof(fart_cf32_t) > 2u * GFE_CHUNK ?
                                GFE_IQ_CHUNK * sizeof(fart_cf32_t) :
                                2u * GFE_CHUNK);
    GFE_TAKE(vr, fart_cf32_t, q->nref + 2u * k + 2u);
    GFE_TAKE(vr0, fart_cf32_t, q->nref + 2u * k + 2u);
    GFE_TAKE(vref, fart_cf32_t, q->nref + 1u);
    GFE_TAKE(vs, fart_cf32_t, (CG_PRE_SYMS + CG_SYNC_SYMS) / CG_SEG_SYMS + 1u);
#undef GFE_TAKE
    size_t vn = fart_viterbi_mem_size(CG_HDR_BYTES);
    void *vm = fe_mem_take(m, vn);
    if (g)
        g->hdr_vit = vm ? fart_viterbi_init(vm, vn, CG_HDR_BYTES) : NULL;
    return g;
}

size_t gfe_mem_size(const struct fart_fe_rx_config *cfg)
{
    struct gfe_params q;
    struct fe_mem m;
    if (gfe_params(cfg, &q) != 0)
        return 0;
    fe_mem_start(&m, NULL, 0);
    gfe_layout(&m, &q);
    return fe_mem_size(&m);
}

fart_fe_t *gfe_init(void *mem, size_t size, const struct fart_fe_rx_config *cfg,
                    const struct fart_fe_sink *sink)
{
    struct gfe_params q;
    struct fe_mem mm;
    if (gfe_params(cfg, &q) != 0 || size < gfe_mem_size(cfg))
        return NULL;
    fe_mem_start(&mm, mem, size);
    struct gfe *g = gfe_layout(&mm, &q);
    if (!g || mm.short_ || !g->hdr_vit)
        return NULL;
    g->base.ops = &gfe_ops;
    if (sink)
        g->base.sink = *sink;
    g->base.framing = FART_PHY_FRAMING_GMSK;
    g->prof = q.prof;
    g->k = q.k;
    g->block = q.block;
    g->cc_on = false;   /* fart_fe_set_carrier_cancel() */
    g->pulse.k = q.k;
    g->pulse.bt = q.prof->bt;
    g->pulse.qfine_n = cg_qfine_len(q.k);
    g->hist_mask = q.hist_mask;
    g->nref = q.nref;
    g->cal_n = q.cal_n;
    build_tables(g);
    for (unsigned i = 0; i < CG_SYNC_SYMS; i++) {
        g->pat[i] = cg_sync_bits[i] == '1' ? 1.0f : -1.0f;
        if (cg_sync_bits[i] != '1')
            g->pat_bits |= UINT64_C(1) << (CG_SYNC_SYMS - 1 - i);
    }
    cg_lead_sync(g->alpha);
    cg_synth(&g->pulse, g->alpha, CG_PRE_SYMS + CG_SYNC_SYMS + CG_GL, 0, 0,
             g->nref, g->ref0);
    if (calibrate(g) != 0)
        return NULL;
    det_reset(g, 0);
    g->state = CG_SEARCH;
    memset(&g->base.st, 0, sizeof(g->base.st));
    return &g->base;
}
