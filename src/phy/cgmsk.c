/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * FART burst PHY: GMSK with a coherent receiver (profile 1).
 *
 * Burst on air, in symbols (one symbol carries one bit):
 *
 *   lead     CG_PRE_SYMS    fixed bits, amplitude ramp up
 *   sync     CG_SYNC_SYMS   fixed word; detection, timing, CFO, phase
 *   header   CG_HDR_SYMS    profile id (8 bits), code bit, redundancy
 *                           version (2 bits), MPDU length (13 bits),
 *                           CRC-8; convolutional code
 *                           r = 1/2, K = 9
 *   payload  8 E(len)       MPDU + CRC-32, FEC and interleaver of the
 *                           profile (payload.h); or, with the
 *                           code bit, MPDU + CRC-32 in the LDPC code
 *                           (pfec.h)
 *   tail     CG_TAIL_SYMS   fixed bits, amplitude ramp down to zero
 *
 * Header and payload bits are whitened with a PN9 sequence and then
 * differentially precoded, so that the coherent receiver reads the bits
 * straight from the matched filter output (no differential decoding
 * loss). The symbols before the header are sent without precoding.
 *
 * Receiver:
 *   1. Search, for every sample: a short matched filter, the product d
 *      of its output with the conjugate of the output one symbol
 *      earlier, and the correlation of the products with the sign
 *      pattern of the sync word. A carrier offset only rotates the
 *      result, so there is no frequency search. The correlation runs
 *      first on the signs of d (XOR and bit count); the correlation of
 *      the values, against the mean power, runs only where the signs
 *      agree well enough.
 *   2. Verify, only after a hit: correlation of the samples with the
 *      known waveform of lead and sync gives the start to a fraction
 *      of a sample, the CFO, the phase and the amplitude. The
 *      second half of the reference must correlate in every part: the
 *      end of a burst (a few strong symbols, then noise) is not a new
 *      burst.
 *   3. Demodulate: matched filter of the main Laurent pulse at the
 *      symbol instants, decision-directed phase and timing loops, soft
 *      bits to the Viterbi decoder. The header is demodulated in one
 *      piece when its last symbol is in. The payload is demodulated
 *      while it comes in: each receive() call takes the symbols whose
 *      samples are in.
 *   4. Estimates: the burst is modulated again and compared with the
 *      samples (CFO, EVM, SNR). While the payload comes in, this runs
 *      on the decisions of the demodulator; after the decoder the
 *      samples of the symbols that the decoder corrected are made again
 *      (es_*), which gives the result of the burst made again in one
 *      piece, bit for bit. A burst with a bad CRC is compared in its
 *      lead, sync word and header only.
 *
 * Steps 1 to 3 are the front end (fe/gfe.c, fart/fe.h), which keeps no
 * burst. This file is the transmitter and the back end: it takes the
 * events of the front end, keeps the soft bits, the decisions and the
 * samples of the burst, makes the estimates while they come in, and at
 * END runs the decoder, finishes the estimates and calls rx_cb.
 *
 * Transmitter: modulate(), or mod_begin() and mod_pull() for a burst in
 * pieces (the same samples).
 */
#include <complex.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "fart/fe.h"
#include "fart/phy.h"
#include "phy_internal.h"
#include "payload.h"
#include "pfec.h"
#include "fe/carrier.h"
#include "fe/conv.h"
#include "fe/fe_mem.h"
#include "fe/gburst.h"

struct cgmsk_phy {
    struct fart_phy base;
    struct fart_fe_stats fe_ev;  /* of a front end elsewhere (events) */
    const struct fart_phy_profile *prof;
    unsigned k;
    uint32_t fs;
    fart_phy_rx_cb rx_cb;
    void *rx_user;
    fart_phy_event_fn ev_fn;   /* fart_phy_set_event_tap() */
    void *ev_user;
    fart_fe_t *fe;             /* the front end, in the same block */

    /* pulse tables */
    struct cg_pulse pulse;

    /* TX and shared coding */
    fart_payload_t *pl_tx, *pl_rx;
    int8_t *alpha;             /* frequency symbols of one burst (RX) */
    struct cg_whiten wh;       /* whitening of header and payload */
    fart_fe_mod_t *mod;        /* the modulator, in the same block */
    uint8_t *enc;              /* encoded payload */
    size_t max_syms, max_enc;
    /* payload code (pfec.h): FART_PHY_CODE_* of the bursts that the
     * station sends; decoder */
    int code;
    fart_pfec_t *pfec;

    /* the burst of the events of the front end */
    uint32_t b_burst;          /* its number */
    bool b_open;               /* its header came and no END yet */
    fart_sample_t b_start;     /* integer part of the burst start */
    unsigned b_sub;            /* fraction, 1/CG_QSUB sample */
    float b_f;                 /* CFO, cycles per sample */
    size_t b_len;              /* MPDU length from the header */
    const struct fart_phy_profile *b_prof;
    uint8_t b_hdr[CG_HDR_BYTES];
    int b_code;                /* FART_PHY_CODE_* */
    unsigned b_rv;             /* redundancy version */
    size_t b_S;                /* symbols */
    size_t d_next;             /* symbols that the front end demodulated */
    uint8_t *soft;             /* soft bits of the payload */
    uint8_t *msg;
    fart_cf32_t *rx;           /* samples of the burst from the end of the
                                  ramp up (IQ events) */
    /* c = r conj(s) and s of the estimates: refbuf and refbuf +
     * refbuf_len, refbuf_len samples each (the longest burst) */
    fart_cf32_t *refbuf;
    size_t refbuf_len;

    /* Estimates while the payload comes in (es_*): c and s of the
     * estimates are made from the decisions of the demodulator. After
     * the decoder, the symbols that the decisions got wrong are put
     * right (es_finish). */
    int8_t *alpha_t;           /* symbols: lead, sync and header as
                                  decoded, payload from the decisions */
    float es_bprev;            /* decision of the symbol before */
    size_t es_n;               /* samples compared (estimates(): n) */
    size_t es_i;               /* c and s are made up to here */
    struct cg_synth_cnt es_cnt;
    fart_cf32_t *es_lag;       /* sums of lag_block(), one per block */
    size_t es_lag_n;           /* blocks summed */
    uint8_t *es_dirty;         /* blocks to sum again (es_finish) */

    uint64_t crc_ok, crc_fail;
};

static struct cgmsk_phy *to_cg(fart_phy_t *p)
{
    return (struct cgmsk_phy *)p;
}

/* exp(j a) */
static inline fart_cf32_t cis(float a)
{
    return cosf(a) + I * sinf(a);
}

/* ------------------------------------------------------------------ */
/* Burst assembly                                                      */

/* Encode the payload of a burst with the header hdr to g->enc. Returns
 * the number of coded bits. */
static size_t encode(struct cgmsk_phy *g, const struct fart_phy_profile *pr,
                     const uint8_t *hdr, const uint8_t *payload, size_t len,
                     fart_payload_t *pl)
{
    /* the code of this burst is in its header */
    int code = (hdr[1] & 0x80u) ? FART_PHY_CODE_LDPC : FART_PHY_CODE_CONV;
    if (fart_pfec_is_ldpc(code, pr)) {
        fart_pfec_ldpc_encode(g->pfec, pr, payload, len,
                              (hdr[1] >> 5) & 3u, g->enc);
    } else {
        fart_payload_encode(pl, pr->fec, payload, len, g->enc);
    }
    return fart_coded_bits(code, pr, len);
}

/* All symbols of a burst to g->alpha (the reference of the estimates).
 * If payload is NULL, only lead, sync and header (for the reference of
 * a burst with a bad payload). Returns the count. */
static size_t build_alpha(struct cgmsk_phy *g,
                          const struct fart_phy_profile *pr,
                          const uint8_t *hdr, const uint8_t *payload,
                          size_t len, fart_payload_t *pl)
{
    if (!payload)
        return cg_burst_alpha(&g->wh, g->alpha, hdr, NULL, 0);
    size_t nbits = encode(g, pr, hdr, payload, len, pl);
    return cg_burst_alpha(&g->wh, g->alpha, hdr, g->enc, nbits / 8);
}

static size_t cg_airtime(fart_phy_t *p, size_t len)
{
    struct cgmsk_phy *g = to_cg(p);
    return cg_burst_syms(g->code, g->prof, len) * g->k;
}

static int cg_get_info(fart_phy_t *p, struct fart_phy_info *info)
{
    const struct fart_phy_profile *pr = to_cg(p)->prof;
    info->name = pr->name;
    info->phy_id = pr->id;
    info->symbol_rate = pr->sample_rate / pr->k;
    info->raw_bit_rate = (float)pr->sample_rate / (float)pr->k;
    info->max_frame_len = pr->max_frame_len;
    info->occupied_bw_hz = pr->occupied_bw_hz;
    return 0;
}

/*
 * Transmitter in pieces (mod_begin, mod_pull): the payload is coded at
 * the start (coding and interleaver, a small part of the work), and the
 * modulator of the front end library makes the samples when they are
 * asked for. modulate() is the same in one piece.
 */
static long cg_mod_begin(fart_phy_t *p, const uint8_t *frame, size_t len)
{
    struct cgmsk_phy *g = to_cg(p);
    const struct fart_phy_profile *pr = g->prof;
    if (len == 0 || len > pr->max_frame_len || frame == NULL) {
        /* too many bits: no burst, mod_pull() gives nothing */
        fart_fe_mod_begin(g->mod, NULL, NULL, SIZE_MAX);
        return -1;
    }
    uint8_t hdr[CG_HDR_BYTES];
    cg_make_header(pr, len, g->code, fart_pfec_tx_rv(g->pfec), hdr);
    size_t nbits = encode(g, pr, hdr, frame, len, g->pl_tx);
    return fart_fe_mod_begin(g->mod, hdr, g->enc, nbits);
}

static size_t cg_mod_pull(fart_phy_t *p, fart_cf32_t *out, size_t n)
{
    return fart_fe_mod_pull(to_cg(p)->mod, out, n);
}

static long cg_modulate(fart_phy_t *p, const uint8_t *frame, size_t len,
                        fart_cf32_t *out, size_t out_cap)
{
    struct cgmsk_phy *g = to_cg(p);
    if (len == 0 || len > g->prof->max_frame_len || frame == NULL)
        return -1;
    size_t n = cg_airtime(p, len);
    if (out_cap < n)
        return -1;
    if (cg_mod_begin(p, frame, len) != (long)n)
        return -1;
    cg_mod_pull(p, out, n);
    return (long)n;
}

/* ------------------------------------------------------------------ */
/* Estimates against the re-modulated burst */

/* sum c[i + L] conj(c[i]) over i = b .. e - 1; one block of lag_sum()
 * (also streaming, es_*) */
#define LAG_BLOCK 256u
#define LAG_L2 64u
static __attribute__((noinline)) fart_cf32_t lag_block(const fart_cf32_t *c,
                                                      size_t b, size_t e,
                                                      size_t L)
{
    fart_cf32_t a = 0;
    for (size_t i = b; i < e; i++)
        a += c[i + L] * conjf(c[i]);
    return a;
}

/* sum c[i + L] conj(c[i]) */
static fart_cf32_t lag_sum(const fart_cf32_t *c, size_t n, size_t L)
{
    fart_cf32_t z = 0;
    for (size_t b = 0; b + L < n; b += LAG_BLOCK) {
        size_t e = b + LAG_BLOCK < n - L ? b + LAG_BLOCK : n - L;
        z += lag_block(c, b, e, L);
    }
    return z;
}

/* CFO from the lag sum z of c over LAG_L2 samples (see est_cfo) */
static float est_cfo_z(fart_cf32_t z, float f1)
{
    const size_t L2 = LAG_L2;
    float p2 = cargf(z) / (2.0f * (float)M_PI);
    /* choose the alias of the fine estimate nearest to the coarse one */
    float j = roundf(f1 * (float)L2 - p2);
    return (p2 + j) / (float)L2;
}

/* CFO in cycles per sample from c = r conj(s). f1 is the estimate of
 * the verify step; it selects the alias of the fine estimate. */
static float est_cfo(const fart_cf32_t *c, size_t n, float f1)
{
    const size_t L2 = LAG_L2;
    if (n <= 2 * L2)
        return f1;
    return est_cfo_z(lag_sum(c, n, L2), f1);
}

/*
 * EVM (linear power ratio) from c = r conj(s), |s| = 1, after CFO
 * correction. The complex gain is fitted per block of EVM_BLOCK symbols,
 * so a small residual CFO or phase noise does not count as error.
 *
 * *evm_sym: the same ratio with the noise in the band of the signal. The
 * error goes back to the samples (times s) and is summed over two
 * symbols (2 k samples) before its power is taken, a filter with about
 * the bandwidth of the main pulse of the signal. In white noise both values are equal. The
 * decimation filter of a real receiver makes the noise density lower at
 * the band edges than at the centre: there the full band EVM gives a
 * too high SNR (test phy_snr_colour). NaN if the burst is too short.
 */
#define EVM_BLOCK 32u
#define EVM_SYM_SYMS 2u /* in-band error: sums over 2 symbols */
static float est_evm(const fart_cf32_t *c, const fart_cf32_t *s, size_t n,
                     unsigned k, float f, float *power, float *evm_sym)
{
    size_t B = EVM_BLOCK * k;
    float err = 0, ps = 0, pw = 0, errs = 0;
    fart_cf32_t w = cis(-2.0f * (float)M_PI * f);
    /* the CFO rotation of a block, the same in each block; c times it */
    fart_cf32_t rt[EVM_BLOCK * CG_MAX_K], cr[EVM_BLOCK * CG_MAX_K];
    fart_cf32_t rot = 1.0f;
    for (size_t i = 0; i < B; i++) {
        rt[i] = rot;
        rot *= w;
    }
    for (size_t b = 0; b < n; b += B) {
        size_t e = b + B < n ? b + B : n;
        if (e - b < B / 2 && b > 0)
            break; /* short last block: skip */
        /* the start phase of the block does not matter: the gain is free */
        /* The complex products are written out (x y = (xr yr - xi yi) +
         * (xr yi + xi yr) j, the order of the compiler for fart_cf32_t):
         * the same values without the checks for NaN. */
        const float *cf = (const float *)(c + b), *rf = (const float *)rt;
        float *crf = (float *)cr;
        float nr = 0, ni = 0, er = 0;
        for (size_t i = 0; i < e - b; i++) {
            float xr = cf[2 * i], xi = cf[2 * i + 1];
            float yr = rf[2 * i], yi = rf[2 * i + 1];
            float pr = xr * yr - xi * yi, pi = xr * yi + xi * yr;
            crf[2 * i] = pr;
            crf[2 * i + 1] = pi;
            nr += pr;
            ni += pi;
            er += xr * xr + xi * xi;
        }
        fart_cf32_t num = nr + I * ni;
        float es = (float)(e - b);
        /* |r - g s|^2 summed = er - |num|^2 / es  for the best g */
        float gp = crealf(num * conjf(num)) / es;
        err += er - gp > 0 ? er - gp : 0;
        ps += gp;
        pw += er;
        /* in-band error: sums of W samples of the error times s. The
         * fit of g removed the part along s: r of the M sums. */
        fart_cf32_t g = num / es, acc = 0, sacc = 0;
        float es_sym = 0, r = 0;
        size_t W = EVM_SYM_SYMS * k, M = (e - b) / W, wi = 0;
        const float *sf = (const float *)(s + b);
        float gr = crealf(g), gi = cimagf(g);
        float ar = 0, ai = 0, sr = 0, si = 0;
        for (size_t i = 0; i < M * W; i++) {
            float xr = crf[2 * i] - gr, xi = crf[2 * i + 1] - gi;
            float yr = sf[2 * i], yi = sf[2 * i + 1];
            ar += xr * yr - xi * yi;
            ai += xr * yi + xi * yr;
            sr += yr;
            si += yi;
            if (++wi == W) {
                wi = 0;
                acc = ar + I * ai;
                sacc = sr + I * si;
                es_sym += crealf(acc * conjf(acc)) / (float)W;
                r += crealf(sacc * conjf(sacc)) / ((float)W * es);
                ar = ai = sr = si = 0;
            }
        }
        if (M > 1 && (float)M - r > 0.5f)
            errs += es_sym * es / ((float)M - r);
    }
    *power = pw / (float)n;
    if (ps <= 0) {
        *evm_sym = NAN;
        return NAN;
    }
    *evm_sym = errs > 0 ? errs / ps : NAN;
    return err / ps;
}

static float lin_to_db_clamped(float x)
{
    if (!(x > 1e-12f))
        return -120.0f;
    return 10.0f * log10f(x);
}

/* c = r conj(s) for the compared samples i0 .. i1 - 1 (index 0 is the
 * sample skip = CG_RAMP_SYMS k + 1 of the burst), r from the samples of
 * the IQ events, s in the second half of refbuf */
static __attribute__((noinline)) void est_conj(struct cgmsk_phy *g, size_t i0,
                                               size_t i1)
{
    fart_cf32_t *c = g->refbuf;
    const fart_cf32_t *sv = g->refbuf + g->refbuf_len;
    for (size_t i = i0; i < i1; i++)
        c[i] = g->rx[i] * conjf(sv[i]);
}

static void est_meta(struct cgmsk_phy *g, size_t n, float f, bool cc,
                     struct fart_phy_rx_meta *meta);

/* Fill meta from the samples of the burst. S symbols are in g->alpha;
 * the first nsym of them are compared (the ramp up is left out). */
static void estimates(struct cgmsk_phy *g, size_t S, size_t nsym, bool cc,
                      struct fart_phy_rx_meta *meta)
{
    unsigned k = g->k;
    size_t skip = CG_RAMP_SYMS * k + 1;
    size_t n = nsym * k - skip;
    if (n > g->refbuf_len)
        return;
    fart_cf32_t *c = g->refbuf;
    /* s, also for the carrier fit and the in-band noise */
    cg_synth(&g->pulse, g->alpha, S, g->b_sub, skip, n, c + g->refbuf_len);
    est_conj(g, 0, n);
    est_meta(g, n, est_cfo(c, n, g->b_f), cc, meta);
}

/* The estimates from c and s (refbuf) of n samples and the CFO f. */
static void est_meta(struct cgmsk_phy *g, size_t n, float f, bool cc,
                     struct fart_phy_rx_meta *meta)
{
    unsigned k = g->k;
    fart_cf32_t *c = g->refbuf;
    float pw = 0;
    meta->cfo_hz = f * (float)g->fs;
    float evm, evm_sym;
    if (cc) {
        fart_cf32_t rho;
        evm = fart_carrier_evm(c, c + g->refbuf_len, n, EVM_BLOCK * k, k, f,
                               &pw, &rho, &evm_sym);
        meta->carrier_valid = true;
        meta->carrier_i = crealf(rho);
        meta->carrier_q = cimagf(rho);
    } else {
        evm = est_evm(c, c + g->refbuf_len, n, k, f, &pw, &evm_sym);
    }
    meta->evm_db = lin_to_db_clamped(evm);
    if (evm == evm) {
        /* SNR over fs -> Es/N0: one symbol holds k samples. The noise
         * density is the one in the band of the signal. */
        float ev = evm_sym == evm_sym ? evm_sym : evm;
        float snr = (ev > 1e-12f) ? 1.0f / ev : 1e12f;
        meta->snr_db = 10.0f * log10f(snr * (float)k);
    }
    meta->rssi_db = lin_to_db_clamped(pw);
}


/* ------------------------------------------------------------------ */
/* Streaming estimates                                                 */

/*
 * While the payload comes in, the demodulator writes its decisions as
 * symbols, which the back end puts into g->alpha_t, and es_step() makes s (synth) and c = r conj(s)
 * of each sample whose symbols are known, and the blocks of the lag sum
 * of the CFO estimate whose samples are complete. At the end, with the
 * decoded frame, es_finish() makes s and c again for the samples whose
 * symbols differ from the decisions, sums those blocks again and takes
 * the rest of the estimates as estimates() does. The result is the same,
 * bit for bit: the same functions compute each value from the same
 * inputs.
 */

static size_t es_blocks(size_t n)
{
    return n > 2 * LAG_L2 ? (n - LAG_L2 + LAG_BLOCK - 1) / LAG_BLOCK : 0;
}

/* The block q of the lag sum of the n samples of c. */
static void es_lag(struct cgmsk_phy *g, size_t q)
{
    size_t b = q * LAG_BLOCK, e = b + LAG_BLOCK;
    if (e > g->es_n - LAG_L2)
        e = g->es_n - LAG_L2;
    g->es_lag[q] = lag_block(g->refbuf, b, e, LAG_L2);
}

/* Start the estimates of a burst with S symbols whose header is h, at
 * the first payload symbol. */
static void es_start(struct cgmsk_phy *g, size_t S, const uint8_t *h)
{
    unsigned k = g->k;
    size_t pn;
    int b;
    cg_put_head(&g->wh, g->alpha_t, h, &pn, &b);
    g->es_bprev = (float)b;
    g->es_n = (S - CG_TAIL_SYMS) * k - (CG_RAMP_SYMS * k + 1);
    g->es_i = 0;
    g->es_cnt.m = 0;
    g->es_cnt.cnt = 0;
    g->es_lag_n = 0;
}

/* c and s of the samples whose symbols are known (the demodulator is at
 * symbol g->d_next), and the complete blocks of the lag sum. */
static void es_step(struct cgmsk_phy *g)
{
    unsigned k = g->k;
    size_t skip = CG_RAMP_SYMS * k + 1;
    size_t lim = g->d_next * k + (g->b_sub ? 1u : 0u);
    lim = lim > skip ? lim - skip : 0;
    if (lim > g->es_n)
        lim = g->es_n;
    if (lim > g->es_i) {
        size_t S = cg_burst_syms(g->b_code, g->b_prof, g->b_len);
        cg_synth_c(&g->pulse, g->alpha_t, S, g->b_sub, skip + g->es_i, lim - g->es_i,
                g->refbuf + g->refbuf_len + g->es_i, &g->es_cnt);
        est_conj(g, g->es_i, lim);
        g->es_i = lim;
    }
    size_t nb = es_blocks(g->es_n);
    while (g->es_lag_n < nb) {
        size_t e = (g->es_lag_n + 1) * LAG_BLOCK;
        if (e > g->es_n - LAG_L2)
            e = g->es_n - LAG_L2;
        if (e + LAG_L2 > g->es_i)
            break;
        es_lag(g, g->es_lag_n++);
    }
}

/* Mark the lag blocks that use the samples i0 .. i1 - 1 of c. */
static void es_mark(struct cgmsk_phy *g, size_t i0, size_t i1, size_t nb)
{
    size_t lo = i0 > LAG_L2 ? i0 - LAG_L2 : 0;
    for (size_t q = lo / LAG_BLOCK; q < nb && q * LAG_BLOCK < i1; q++)
        g->es_dirty[q] = 1;
}

/* The estimates of a burst with a good CRC: the S symbols of the
 * decoded burst are in g->alpha. */
static void es_finish(struct cgmsk_phy *g, size_t S, bool carrier,
                      struct fart_phy_rx_meta *meta)
{
    unsigned k = g->k;
    size_t skip = CG_RAMP_SYMS * k + 1;
    size_t send = S - CG_TAIL_SYMS, n = g->es_n;
    size_t sub1 = g->b_sub ? 1u : 0u, nb = es_blocks(n);
    es_step(g);
    /* The decisions are wrong where the decoder put bits right. The
     * sample at the time t = nn k + j + fraction uses the symbols nn,
     * nn - 1, nn - 2 and the sum of the symbols before them (mod 4). */
    const size_t p0 = CG_PRE_SYMS + CG_SYNC_SYMS + CG_HDR_SYMS;
    size_t m0 = p0;
    while (m0 < send && g->alpha[m0] == g->alpha_t[m0])
        m0++;
    if (m0 < send) {
        memset(g->es_dirty, 0, nb);
        struct cg_synth_cnt cc = { 0, 0 };
        long diff = 0;   /* sum of alpha_t - alpha before nn - 2 */
        size_t r0 = 0, r1 = 0;  /* open range of samples to make again */
        for (size_t nn = m0; nn < send; nn++) {
            if (nn >= m0 + 3)
                diff += g->alpha_t[nn - 3] - g->alpha[nn - 3];
            bool bad = (diff & 3) != 0;
            for (size_t m = nn >= 2 ? nn - 2 : 0; m <= nn && !bad; m++)
                bad = g->alpha[m] != g->alpha_t[m];
            if (!bad)
                continue;
            size_t a = nn * k + sub1, b = a + k;
            a = a > skip ? a - skip : 0;
            b = b > skip ? b - skip : 0;
            if (b > n)
                b = n;
            if (a >= b)
                continue;
            if (r1 == a) {
                r1 = b;
                continue;
            }
            if (r1 > r0) {
                cg_synth_c(&g->pulse, g->alpha, S, g->b_sub, skip + r0, r1 - r0,
                        g->refbuf + g->refbuf_len + r0, &cc);
                est_conj(g, r0, r1);
                es_mark(g, r0, r1, nb);
            }
            r0 = a;
            r1 = b;
        }
        if (r1 > r0) {
            cg_synth_c(&g->pulse, g->alpha, S, g->b_sub, skip + r0, r1 - r0,
                    g->refbuf + g->refbuf_len + r0, &cc);
            est_conj(g, r0, r1);
            es_mark(g, r0, r1, nb);
        }
        for (size_t q = 0; q < nb; q++)
            if (g->es_dirty[q])
                es_lag(g, q);
    }
    float f = g->b_f;
    if (nb) {
        fart_cf32_t z = 0;
        for (size_t q = 0; q < nb; q++)
            z += g->es_lag[q];
        f = est_cfo_z(z, g->b_f);
    }
    est_meta(g, n, f, carrier, meta);
}

/* ------------------------------------------------------------------ */
/* Back end: the events of the front end                               */

/* END: decode the payload, finish the estimates, call rx_cb. */
static void burst_end(struct cgmsk_phy *g, const struct fart_fe_end *e)
{
    const struct fart_phy_profile *pr = g->b_prof;
    size_t S = g->b_S;
    bool cc = e->carrier_valid != 0;
    /* decoder of the profile and of the code in use, bit error rate
     * estimate, Chase combining (pfec.h); the soft bits have no known
     * LLR scale (0) */
    struct fart_pfec_result fr;
    int valid = fart_pfec_decode(g->pfec, g->b_code, g->b_rv, pr, g->b_len, g->soft,
                                 0.0f, g->b_start + S * g->k, g->msg, &fr);

    struct fart_phy_rx_meta meta;
    memset(&meta, 0, sizeof(meta));
    meta.crc_ok = valid != 0;
    meta.phy_id = pr->id;
    meta.snr_db = NAN;
    meta.evm_db = NAN;
    meta.cfo_hz = NAN;
    meta.start = g->b_start + (g->b_sub >= CG_QSUB / 2 ? 1 : 0);
    meta.burst = g->b_burst;
    meta.end = meta.start + S * g->k;
    meta.ber_valid = !isnan(fr.ber);
    meta.ber = fr.ber;
    meta.ber_post = fr.ber_post;
    meta.harq = fr.harq;
    if (meta.crc_ok) {
        size_t s2 = build_alpha(g, pr, g->b_hdr, g->msg, g->b_len,
                                g->pl_rx);
        es_finish(g, s2, cc, &meta);
        g->crc_ok++;
    } else {
        size_t s2 = build_alpha(g, pr, g->b_hdr, NULL, 0, NULL);
        /* the last header symbols depend on unknown payload symbols */
        estimates(g, s2, s2 - CG_GL, cc, &meta);
        g->crc_fail++;
    }
    if (g->rx_cb)
        g->rx_cb(g->rx_user, g->msg, g->b_len, &meta);
}

static void cg_event(void *user, const struct fart_fe_event *ev,
                     const void *data, size_t len)
{
    struct cgmsk_phy *g = user;
    const size_t skip = CG_RAMP_SYMS * g->k + 1;
    if (g->ev_fn && ev->type != FART_FE_EV_SOFT && ev->type != FART_FE_EV_IQ)
        g->ev_fn(g->ev_user, ev);
    switch (ev->type) {
    case FART_FE_EV_SYNC:
        g->b_burst = ev->burst;
        g->b_open = false;
        g->b_start = ev->index;
        g->b_sub = ev->u.sync.sub;
        g->b_f = ev->u.sync.cfo;
        break;
    case FART_FE_EV_HEADER: {
        const struct fart_fe_header *h = &ev->u.header;
        const struct fart_phy_profile *pr = cg_family_profile(g->prof,
                                                                   h->profile);
        g->b_open = false;
        if (ev->burst != g->b_burst || !pr || h->nsym > g->max_syms ||
            h->nbits > 8u * g->max_enc)
            break;
        memcpy(g->b_hdr, h->hdr, sizeof(g->b_hdr));
        g->b_prof = pr;
        g->b_len = h->len;
        g->b_code = h->code;
        g->b_rv = h->rv;
        g->b_S = h->nsym;
        g->d_next = CG_PRE_SYMS + CG_SYNC_SYMS + CG_HDR_SYMS;
        g->b_open = true;
        es_start(g, g->b_S, g->b_hdr);
        /* the tables of the deinterleaver, while the payload comes in */
        fart_pfec_prepare(g->pfec, g->b_code, pr, g->b_len);
        break;
    }
    case FART_FE_EV_IQ: {
        fart_sample_t first = g->b_start + skip;
        size_t n = ev->u.iq.n;
        if (!g->b_open || ev->burst != g->b_burst || ev->index < first ||
            len < n * sizeof(fart_cf32_t) ||
            ev->index - first + n > g->refbuf_len)
            break;
        memcpy(g->rx + (ev->index - first), data, n * sizeof(fart_cf32_t));
        break;
    }
    case FART_FE_EV_SOFT: {
        const struct fart_fe_soft *s = &ev->u.soft;
        const uint8_t *soft = data;
        const int8_t *dec = (const int8_t *)data + s->nbits;
        if (!g->b_open || ev->burst != g->b_burst || s->nbits != s->nsym ||
            len < 2u * (size_t)s->nsym || s->first_sym != g->d_next ||
            (size_t)s->first_sym + s->nsym > g->b_S ||
            (size_t)s->first_bit + s->nbits > 8u * g->max_enc)
            break;
        memcpy(g->soft + s->first_bit, soft, s->nbits);
        for (uint32_t i = 0; i < s->nsym; i++) {
            /* the symbol from the decisions: alpha_n = B_n B_(n-1) */
            float b = (float)dec[i];
            g->alpha_t[s->first_sym + i] = (int8_t)(b * g->es_bprev);
            g->es_bprev = b;
        }
        g->d_next = (size_t)s->first_sym + s->nsym;
        es_step(g);
        break;
    }
    case FART_FE_EV_END:
        if (g->b_open && ev->burst == g->b_burst) {
            g->b_open = false;
            burst_end(g, &ev->u.end);
        }
        break;
    case FART_FE_EV_DROP:
        g->b_open = false;
        break;
    }
}

/* ------------------------------------------------------------------ */
/* PHY                                                                 */

static int cg_receive(fart_phy_t *p, const fart_cf32_t *iq, size_t n,
                      fart_sample_t first_sample)
{
    fart_fe_samples(to_cg(p)->fe, iq, n, first_sample);
    return 0;
}

static void cg_rx_gap(fart_phy_t *p)
{
    fart_fe_gap(to_cg(p)->fe);
}

static bool cg_rx_busy(fart_phy_t *p)
{
    return fart_fe_busy(to_cg(p)->fe);
}

static void cg_destroy(fart_phy_t *p)
{
    struct cgmsk_phy *g = to_cg(p);
    if (!g)
        return;
    fart_payload_destroy(g->pl_tx);
    fart_payload_destroy(g->pl_rx);
    fart_pfec_destroy(g->pfec);
    /* the receiver is at the start of its block */
    free(g);
}

int fart_phy_cgmsk_set_capture(fart_phy_t *p, float margin_db)
{
    return fart_fe_set_capture(to_cg(p)->fe, margin_db);
}

void fart_phy_cgmsk_get_stats(fart_phy_t *p, struct fart_phy_stats *st)
{
    struct cgmsk_phy *g = to_cg(p);
    struct fart_fe_stats fs;
    fart_fe_get_stats(g->fe, &fs);
    fs.detected += g->fe_ev.detected;
    fs.header_errors += g->fe_ev.header_errors;
    fs.too_long += g->fe_ev.too_long;
    fs.captured += g->fe_ev.captured;
    memset(st, 0, sizeof(*st));
    st->detected = fs.detected;
    st->header_errors = fs.header_errors;
    st->too_long = fs.too_long;
    st->gaps = fs.gaps;
    st->captured = fs.captured;
    st->crc_ok = g->crc_ok;
    st->crc_fail = g->crc_fail;
}

static const struct fart_phy_ops cg_ops = {
    .get_info = cg_get_info,
    .airtime = cg_airtime,
    .modulate = cg_modulate,
    .receive = cg_receive,
    .rx_gap = cg_rx_gap,
    .rx_busy = cg_rx_busy,
    .destroy = cg_destroy,
    .mod_begin = cg_mod_begin,
    .mod_pull = cg_mod_pull,
};

bool fart_phy_is_cgmsk(const fart_phy_t *p)
{
    return p->ops == &cg_ops;
}

fart_pfec_t *fart_phy_cgmsk_pfec(fart_phy_t *p)
{
    return to_cg(p)->pfec;
}

int *fart_phy_cgmsk_code(fart_phy_t *p)
{
    return &to_cg(p)->code;
}

void fart_phy_cgmsk_set_event_tap(fart_phy_t *p, fart_phy_event_fn fn, void *user)
{
    struct cgmsk_phy *g = to_cg(p);
    g->ev_fn = fn;
    g->ev_user = user;
}

void fart_phy_cgmsk_set_carrier_cancel(fart_phy_t *p, bool on)
{
    fart_fe_set_carrier_cancel(to_cg(p)->fe, on);
}

/*
 * The back end, its buffers and the front end in one block, also for
 * counting (the block of m is NULL, the result too). p holds the
 * parameters; they are copied into the block.
 */
static struct cgmsk_phy *cg_layout(struct fe_mem *m, const struct cgmsk_phy *p,
                                   const struct fart_fe_rx_config *fc)
{
    struct cgmsk_phy *g = fe_mem_take(m, sizeof(*g));
    unsigned k = p->k;
    if (g)
        *g = *p;
#define CG_TAKE(field, count)                                            \
    do {                                                                 \
        void *q_ = fe_mem_take(m, (size_t)(count) * sizeof(*p->field));  \
        if (g)                                                           \
            g->field = q_;                                               \
    } while (0)
    CG_TAKE(pulse.qfine, cg_qfine_len(k));
    CG_TAKE(pulse.wav, cg_wav_len(k));
    CG_TAKE(alpha, p->max_syms + 16);
    CG_TAKE(wh.pnseq, CG_HDR_SYMS / 8 + p->max_enc + 1);
    CG_TAKE(enc, p->max_enc + 1);
    CG_TAKE(soft, p->max_enc * 8 + 8);
    CG_TAKE(msg, p->prof->max_frame_len + 8);
    CG_TAKE(rx, p->refbuf_len);
    CG_TAKE(refbuf, 2 * p->refbuf_len);
    CG_TAKE(alpha_t, p->max_syms + 16);
    CG_TAKE(es_lag, es_blocks(p->refbuf_len) + 1);
    CG_TAKE(es_dirty, es_blocks(p->refbuf_len) + 1);
#undef CG_TAKE
    size_t fn = fart_fe_mem_size(fc);
    void *fm = fe_mem_take(m, fn);
    struct fart_fe_mod_config mc = { .profile = p->prof->id };
    size_t mn = fart_fe_mod_mem_size(&mc);
    void *mm = fe_mem_take(m, mn);
    if (g) {
        struct fart_fe_sink sink = { cg_event, g };
        g->fe = fm ? fart_fe_init(fm, fn, fc, &sink) : NULL;
        g->mod = mm ? fart_fe_mod_init(mm, mn, &mc) : NULL;
    }
    return g;
}

fart_phy_t *fart_phy_cgmsk_create(const struct fart_phy_config *cfg,
                                  const struct fart_phy_profile *pr)
{
    struct fart_fe_rx_config fc = { .profile = pr->id };
    if (pr->k < 2 || pr->k > CG_MAX_K || fart_fe_mem_size(&fc) == 0)
        return NULL;
    /* the parameters first, then the block */
    struct cgmsk_phy p;
    memset(&p, 0, sizeof(p));
    struct cgmsk_phy *g = &p;
    g->base.ops = &cg_ops;
    g->prof = pr;
    g->k = pr->k;
    g->fs = pr->sample_rate;
    g->rx_cb = cfg->rx_cb;
    g->code = fart_pfec_ldpc_rate(pr) ? pr->code : FART_PHY_CODE_CONV;
    g->rx_user = cfg->rx_user;
    unsigned k = g->k;
    g->pulse.k = k;
    g->pulse.bt = pr->bt;
    g->pulse.qfine_n = cg_qfine_len(k);

    /* longest burst of any profile of this family and symbol rate */
    for (unsigned id = 1; id <= fart_phy_profile_count(); id++) {
        const struct fart_phy_profile *q = cg_family_profile(pr, id);
        if (!q)
            continue;
        /* with the convolutional and with the LDPC code (pfec.h) */
        for (int code = 0; code < 2; code++) {
            size_t s = cg_burst_syms(code, q, pr->max_frame_len);
            if (s > g->max_syms)
                g->max_syms = s;
            if (fart_coded_bits(code, q, pr->max_frame_len) / 8 > g->max_enc)
                g->max_enc = fart_coded_bits(code, q, pr->max_frame_len) / 8;
        }
    }
    /* estimates: c and s of the longest burst */
    g->refbuf_len = g->max_syms * k;

    struct fe_mem mm;
    fe_mem_start(&mm, NULL, 0);
    cg_layout(&mm, &p, &fc);
    size_t size = fe_mem_size(&mm);
    void *mem = malloc(size);
    if (!mem)
        return NULL;
    fe_mem_start(&mm, mem, size);
    g = cg_layout(&mm, &p, &fc);
    if (!g->fe || !g->mod || g->pulse.qfine_n > 2 * g->refbuf_len)
        goto fail;
    /* the partial sums of the pulse in the buffer of the estimates */
    cg_pulse_build(&g->pulse, (float *)g->refbuf);
    g->pl_tx = fart_payload_create(pr->max_frame_len);
    g->pl_rx = fart_payload_create(pr->max_frame_len);
    g->pfec = fart_pfec_create(g->fs, pr->max_frame_len, g->max_enc * 8u);
    if (!g->pl_tx || !g->pl_rx || !g->pfec)
        goto fail;
    cg_whiten_build(&g->wh, CG_HDR_SYMS / 8 + g->max_enc + 1);
    cg_lead_sync(g->alpha);
    return &g->base;
fail:
    cg_destroy(&g->base);
    return NULL;
}

void fart_phy_cgmsk_event(fart_phy_t *p, const struct fart_fe_event *ev,
                          const void *data, size_t len)
{
    fart_phy_fe_count(&to_cg(p)->fe_ev, ev);
    cg_event(to_cg(p), ev, data, len);
}
