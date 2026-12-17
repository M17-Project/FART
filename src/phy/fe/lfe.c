/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Front end of the linear burst PHY (fart/fe.h): the stages det, sync,
 * hdr, demod and demap of the receiver that lphy.c describes, with the
 * burst on air. The front end works on windows of a constant size and
 * keeps no burst: it hands the equaliser output, the carrier phase and
 * the soft bits of the symbols to the back end in SOFT events while it
 * makes them, and the back end (lphy.c) decodes the payload and makes the
 * estimates at END.
 *
 * The state machine, the sample history and the detector structure
 * follow cgmsk.c.
 */
#include <complex.h>
#include <math.h>
#include <string.h>

#include "carrier.h"
#include "conv.h"
#include "fe_internal.h"
#include "fe_mem.h"
#include "fsum.h"
#include "geom.h"
#include "kernels.h"
#include "lburst.h"

#define LP_MAX_LAG     32u    /* detector lag, samples, largest */
#define LP_MAX_RES     16u    /* symbols in the detector lag, largest */
#define LP_DET_SPAN    2u     /* search filter: +- symbols */
#define LP_DET_MAX_MT  (2u * LP_DET_SPAN * LP_MAX_SPS + 4u)
#define LP_SEG_SYMS    8u     /* coherent segment of the verify step */
#define LP_CFO_GRID    32     /* fine CFO grid of the verify step: +- steps */
/* Channel errors accepted in the header. The CRC-8 and the field checks
 * pass 6e-6 of random decoder inputs. The false candidates of 700 h of
 * simulated noise, of cable measurements and of noise recorded in the
 * field had 12 to 22 errors, as random input, and none of them passed. A
 * limit of 9 dropped 17 % of the right headers at the edge on the cable
 * (10 to 24 errors), 16 drops about 1 %. */
#define LP_HDR_MAX_ERR 16u
#define LP_MAX_FF      33u    /* equaliser: forward taps, T/2 spaced */
#define LP_MAX_FB      8u     /* feedback taps, T spaced */
#define LP_MAX_TAPS    (LP_MAX_FF + LP_MAX_FB + 1u) /* + carrier tap */
/* Carrier of the transmitter (carrier.h): share of the power of the sync
 * window from which its mean is taken as a first estimate of the carrier. */
#define LP_CC_PRE     0.1f
/* The verify step runs again without the carrier if it is above this
 * level relative to the signal. */
#define LP_CC_AGAIN    0.1f
#define LP_CC_MIN      0.05f
#define LP_DEF_FF      7u
#define LP_DEF_FB      3u
#define LP_TAU_MAX     3.0f   /* timing loop range, samples */
/* Windows of the demodulator: half symbols of the matched filter output
 * and decisions of the feedback taps. The header is demodulated twice:
 * pass 3 starts at symbol 64 with the z of pass 2 and the decisions of
 * the symbols before 64, which pass 2 must not have overwritten, so z
 * holds the header and more, and dec the header and the feedback. */
#define LP_Z_RING      256u
#define LP_DEC_RING    128u
/* Checkpoints of the header training (header_train()): symbols apart, at
 * most */
#define LP_CP_STEP     16u
#define LP_CP_MAX      (LP_HDR_SYMS / LP_CP_STEP)
/* Bytes of a checkpoint of the tracker with nt taps: phi, omega, tau, the
 * taps and the triangle of P, the parts that the equaliser uses. */
#define LP_TRACK_BYTES(nt) \
    ((3u * 4u + ((nt) + (nt) * ((nt) + 1u) / 2u) * 8u + 7u) & ~7u)
_Static_assert(LP_DEC_RING >= LP_HDR_SYMS + 8u + 1u, "dec ring");
/* Symbols of the payload in one SOFT event, at most. */
#define LFE_CHUNK      256u
/* Symbols of the passes 1 and 2 of the header in one step of the state
 * machine while the header comes in (header_progress()), at most. */
#define LFE_TRAIN_STEP 48u

/* Detector threshold: |C| against the mean power, relative to the value
 * of a clean burst. Verify thresholds: normalised correlation. */
#define LP_DET_REL      0.42f
#define LP_DET_SIGN_REL 0.355f /* pre-test on the signs: share of the products */
#define LP_COARSE_MIN   0.36f
#define LP_VERIFY_MIN   0.15f

/* Loop gains per symbol. Phase: second order, for known symbols (sync,
 * header, pilots) and for decisions. Timing: first order. */
#define LP_PLL_K1_KNOWN 0.08f
#define LP_PLL_K2_KNOWN 0.0016f
#define LP_PLL_K1_DD    0.03f   /* decisions of the header, QPSK and 16QAM */
#define LP_PLL_K2_DD    0.0003f
#define LP_PLL_K1_DDQ   0.06f   /* 64QAM: few wrong decisions at its working
                                 * point; a faster loop against phase noise */
#define LP_PLL_K2_DDQ   0.001f
#define LP_TIM_K        0.004f
#define LP_NLMS_MU      0.01f
#define LP_RLS_DELTA    4.0f    /* weight of the start value of the taps */

#define LP_SOFT_GAIN_HDR 0.55f  /* header soft bits, as in cgmsk.c */
#define LP_S2_BETA       0.02f   /* noise estimate: weight of a new pilot */
#define LP_GAIN_MIN      0.1f    /* lowest gain of the equaliser output */

/* Warm start of the header training (fart_fe_set_warm_start()). The
 * channel of a sender changes from one of its bursts to the next by less
 * than the noise of the RLS estimate over one header, so the training
 * starts from the taps of the last good header and follows them with a
 * slow NLMS, which averages the noise of the estimate over many bursts and
 * costs a tenth of an RLS update. Only for symbols that are long against
 * the echoes of a handheld link (the 25 kHz profiles): with echoes of
 * several microseconds that change between bursts, the slow NLMS does not
 * reach the new channel within one header. */
#define LP_WARM_MAX_RATE  25000u  /* symbol rate, at most */
#define LP_WARM_MU        0.02f   /* NLMS step over the sync word and header */
#define LP_WARM_ALIGN     32u     /* known symbols of the phase alignment */
/* A decoded header that fits the stored taps 3 dB worse than the stored
 * burst did trains cold again: the channel has changed. The MSE of the
 * stored burst is scaled by the level ratio squared when the new burst is
 * weaker (the noise being the same), but a stronger burst is not expected
 * to fit better than the stored one, since a station is limited by the
 * noise of its own transmitter as well. */
#define LP_WARM_MSE_RATIO 1.9952623f
/* The stored channels (struct lp_chan): rows, and the taps of a row, those
 * of the default equaliser of the 25 kHz profiles with the carrier tap. A
 * burst starts from the row nearest to it in carrier offset and level, by
 * the distance |dCFO| / LP_CHAN_HZ + |dlevel| / LP_CHAN_DB, and only from
 * a row within LP_WARM_DF_HZ and LP_WARM_DB and not older than
 * LP_WARM_AGE_S: another station, a false detection, or a station that was
 * switched off or updated in between. In streams of up to eight
 * stations put together from recorded bursts, also with one common
 * carrier offset (GNSS disciplined oscillators), this row was that of the
 * sender in 99.9 % of the warm starts, and 8 rows with the station of
 * each row (fart_fe_chan_source()) did as well as one row per station. */
#define LP_CHAN_ROWS      8u
#define LP_CHAN_TAPS      (LP_DEF_FF + LP_DEF_FB + 1u)
#define LP_CHAN_HZ        60.0f
#define LP_CHAN_DB        3.0f
#define LP_WARM_DB        6.0f
#define LP_WARM_DF_HZ     150.0f
#define LP_WARM_AGE_S     300u
/* Functions of the header stage that run once per burst and are not
 * inlined (LP_ONCE): the code TCM of the LinHT M33 has no room for the
 * copies. */
#define LP_ONCE __attribute__((noinline))

enum lp_state { LP_SEARCH, LP_HEADER, LP_PAYLOAD };

/* Carrier, timing and equaliser state of the demodulator. */
struct lp_track {
    float phi, omega;          /* carrier phase, rad; step per symbol */
    float tau;                 /* timing correction, samples */
    fart_cf32_t w[LP_MAX_TAPS];
    /* RLS, Hermitian: the upper triangle, row by row (P[i][i] at
     * lp_prow(i, nt)); the lower half is its conjugate */
    fart_cf32_t P[LP_MAX_TAPS * (LP_MAX_TAPS + 1u) / 2u];
};

/* A stored channel of the warm start: the taps after a good header and
 * what a new burst is compared with. A front end keeps LP_CHAN_ROWS of
 * them, for its receiver and symbol rate. chan_select() takes the row of
 * a new burst, and hdr_finish() stores the channel of a good header into
 * the row that started it, or after a cold training into a free row or
 * the one used least recently. A link of two stations needs one row (the
 * taps of one direction fit the other one too), a hotspot one per client. */
struct lp_chan {
    fart_cf32_t w[LP_CHAN_TAPS];
    fart_sample_t at;          /* b_start of its burst */
    float amp;                 /* b_amp of its burst */
    float f;                   /* b_f of its burst */
    float mse;                 /* mean |error|^2 over its header, at the end */
    uint32_t used;             /* chan_tick when a burst last started from
                                * it or stored it */
    uint32_t burst;            /* base.burst of the burst that stored it */
    uint16_t src;              /* its station, FART_FE_SRC_NONE */
    bool valid;
};

/* Index of P[i][i] in lp_track.P for nt taps: row i holds P[i][i .. nt - 1]. */
static inline size_t lp_prow(unsigned i, unsigned nt)
{
    return (size_t)i * (2u * nt + 1u - i) / 2u;
}

struct lfe {
    struct fart_fe base;
    const struct fart_phy_profile *prof;
    const struct fart_phy_linear_profile *lin;
    unsigned m;                /* pulse half length, symbols */
    unsigned spsq;             /* one symbol in 1/LP_Q sample */
    size_t block;              /* piece of the state machine, samples */
    unsigned ff, fb;           /* equaliser taps */
    float cap_ratio;           /* capture: level ratio; 0 = off */
    /* capture: power gate of the detector (cap_gate()) */
    fart_sample_t cap_burst;   /* start of the open burst of the gate */
    fart_sample_t cap_pos;     /* next sample of the power sum */
    fart_sample_t cap_last;    /* last sample with the sum above cap_thr */
    struct fart_fsum cap_sum;  /* |x|^2 over cap_win samples */
    float cap_thr;             /* its threshold */
    unsigned cap_win;
    bool cap_on;               /* the detector runs */

    /* pulse */
    struct lp_pulse pulse;
    unsigned half;             /* matched filter: centre tap */
    unsigned mt;               /* matched filter taps */
    unsigned mf_nv;            /* groups of 4 floats in the filter loop */
    float *mf2;                /* [LP_Q][4 mf_nv], taps doubled (re, im) */

    /* header decoder, known symbols */
    fart_viterbi_t *hdr_vit;
    fart_cf32_t sync_sym[LP_SYNC_SYMS];

    /* reference waveform of the sync word (start fraction 0) */
    fart_cf32_t *ref0;
    size_t nref;

    /* RX history, ring indexed by absolute sample index */
    fart_cf32_t *hist;
    size_t hist_mask;
    fart_sample_t wr;          /* index of the next sample to store */
    fart_sample_t proc;        /* next sample for the state machine */
    fart_sample_t valid_from;  /* oldest sample of the stream without a gap */
    bool have_next;
    enum lp_state state;
    fart_sample_t busy_until;

    /* detector */
    unsigned det_mt;                    /* search filter taps */
    unsigned det_nv;
    float det_h0[2 * LP_DET_MAX_MT + 8];  /* sample instants, doubled */
    float det_h1[2 * LP_DET_MAX_MT + 8];  /* half a sample earlier */
    float xc[2 * (LP_DET_MAX_MT + 64) + 8];
    unsigned xc_n;
    unsigned det_p;                     /* lag of the products, samples */
    unsigned det_r;                     /* symbols in the lag */
    unsigned det_nr;                    /* products per residue (one has
                                         * weight 0): LP_SYNC_SYMS / det_r */
    unsigned det_span;                  /* samples that a peak must last */
    bool det_two;                       /* the second filter is in use */
    int det_sign_min;
    unsigned det_back[LP_MAX_RES];      /* residue: age of its newest product */
    unsigned det_str[LP_MAX_RES];       /* residue: filter (stream) 0 or 1 */
    float det_pat[LP_MAX_RES][32];      /* signs of the products, oldest first */
    uint32_t det_bits[LP_MAX_RES];      /* 1 = -1; bit 0 is the newest */
    uint32_t det_mask;
    fart_cf32_t yh[2][LP_MAX_LAG];      /* filter outputs one lag ago */
    float *dring[2][2];                 /* [stream][re, im][det_p][2 det_nr] */
    unsigned dpos[LP_MAX_LAG];
    uint32_t dsgn[2][2][LP_MAX_LAG];    /* signs of the products */
    float *pw;                          /* |y|^2 of the last sync word */
    unsigned pwlen, pwpos;
    struct fart_fsum psum;              /* sum of pw[] */
    unsigned phase;
    uint64_t det_n;                     /* samples since the detector reset */
    fart_sample_t det_from;             /* no hit before this index */
    bool det_cal;                       /* calibration: no pre-test */
    float det_last_ratio;
    fart_cf32_t det_last_c;
    bool cand;
    /* the candidate came from the det stage: its start, and its carrier
     * offset if the stage knows it */
    bool cand_ext, cand_cfo_valid;
    float cand_cfo;
    bool det_failed;           /* the det stage failed: C until a burst */
    float cand_ratio;
    fart_sample_t cand_idx;
    fart_cf32_t cand_c;
    float det_thr2;                     /* threshold on |C|^2 / psum^2 */
    float det_arg0;                     /* arg(C) of a clean burst, CFO 0 */
    long det_delay;                     /* peak index - burst start */

    /* open burst */
    fart_sample_t b_start;     /* integer part of the burst start */
    unsigned b_sub;            /* fraction, 1/LP_Q sample */
    float b_f;                 /* CFO, cycles per sample */
    float b_amp;
    float b_theta;
    fart_sample_t b_need;      /* decode when wr reaches this index */
    fart_sample_t b_peak;
    size_t b_len;              /* MPDU length from the header */
    const struct fart_phy_profile *b_prof;
    const struct fart_phy_linear_profile *b_lin;
    uint8_t b_hdr[LP_HDR_BYTES];
    int b_code;                /* FART_PHY_CODE_* of the open burst */
    unsigned b_rv;             /* redundancy version of the open burst */
    size_t b_S;                /* its symbols */

    /* demodulator: fixed windows (rings), whatever the burst length */
    fart_cf32_t *rot;          /* burst samples, CFO removed, scaled: the
                                * sample j at j % rot_ring and again at
                                * j % rot_ring + rot_ring, so that the
                                * filter reads one piece */
    size_t rot_ring;           /* window of rot, samples (power of 2) */
    size_t rot_cap, rot_n;     /* longest burst; samples made */
    fart_cf32_t rot_cur, rot_w; /* rot_fill(): phasor at rot_n, step */
    float rot_f;               /* rot_fill(): b_f of rot_w */
    float rot_inv;             /* rot_fill(): 1 / b_amp of rot_cur */
    unsigned rot_pre;          /* samples in rot before the burst start */
    fart_cf32_t *z;            /* matched filter output, T/2 spaced: the
                                * half symbol k at (k + z_off) % LP_Z_RING */
    long z_off;
    long z_next;               /* next half symbol to compute */
    fart_cf32_t *dec;          /* symbols for the feedback, with phase,
                                * symbol n at n % LP_DEC_RING */
    /* sync word and header: the known symbols (training), the
     * equaliser output and the carrier phase */
    fart_cf32_t tsym[LP_TRAIN_SYMS];
    fart_cf32_t tsy[LP_TRAIN_SYMS];
    float tsphi[LP_TRAIN_SYMS];
    /* payload: the symbols of the next SOFT event (c_n from symbol
     * c_first on) and their soft bits (c_nbits) */
    fart_cf32_t *cy;
    float *cphi;
    uint8_t *csoft;
    uint8_t *cout;             /* the event data, packed */
    size_t c_first, c_n, c_nbits;
    /* demap stage of the open burst (NULL: soft bits in demod()): the
     * data symbols of the next SOFT event wait here for it */
    const struct fart_fe_stage_ops *dm_ops;
    void *dm_ctx;
    bool dm_failed;            /* it failed: the C demapper from now on */
    unsigned dm_stage, dm_c;   /* SOFT events made by the stage, by C */
    fart_cf32_t *dy;
    float *dgain, *dnoise;
    uint8_t *dwhite;
    size_t c_nd;
    size_t d_sent;             /* soft bits of the burst in events */
    struct lp_track tr;
    /* warm start of the header training */
    bool warm_on;              /* fart_fe_set_warm_start() and a 25 kHz
                                * profile */
    struct lp_chan chan[LP_CHAN_ROWS];
    uint32_t chan_tick;        /* counts the uses of the rows */
    uint8_t h_row;             /* row + 1 that started the open training,
                                * FART_FE_ROW_NONE */
    uint16_t h_src;            /* the station of that row then */
    bool h_warm;               /* the open training started from h_row */
    bool h_cold;               /* the open burst trains cold (again) */
    uint8_t h_why;             /* enum fart_fe_train of the open training */
    uint8_t h_nerr;            /* channel errors of the last decoded header */
    float h_mu;                /* NLMS step of the header training, 0 = RLS */
    size_t d_next;             /* next symbol to demodulate */
    /* The equaliser is trained to the least mean square error, so its
     * output is the symbol times a gain below 1 (about SNR / (1 + SNR)
     * on a flat channel) plus noise. The soft bits use the grid of the
     * constellation times d_gain and the noise power d_s2 around it. */
    float d_gain;              /* gain of the equaliser output */
    float d_s2;                /* noise power around d_gain times the symbol */
    uint16_t d_pn;
    unsigned d_pilot_pn;
    /* power of the samples of the open burst (rssi_db), summed while
     * they come in: samples b_pw_next .. b_pw_end - 1 are still to add */
    float b_pw;
    size_t b_pw_n;
    fart_sample_t b_pw_next, b_pw_end;

    /* carrier of the transmitter (LO leakage), see carrier.h. The
     * equaliser has one more tap for it: its input is the constant 1 in
     * the frame of the symbols (exp(j phi) before the carrier loop). */
    bool cc_on;                /* estimate and remove it */
    fart_cf32_t b_rho;         /* carrier over the signal, from the sync */

    /* checkpoints of pass 2: the tracker after the sync word and every
     * LP_CP_STEP symbols of the header, packed for the taps in use
     * (track_bytes()), as many as fit; pass 3 starts from the last one
     * before the first wrong decision */
    uint8_t h_cp[LP_TRACK_BYTES(LP_MAX_TAPS)] __attribute__((aligned(8)));
    unsigned h_ncp;            /* checkpoints made */
    bool h_train;              /* the tracker belongs to the open burst:
                                * header_train() has begun */
    /* the soft bits of the header from pass 2, h_nsoft of them so far,
     * which hdr_feed() gives to the Viterbi decoder as they come; h_pn:
     * the scrambler after them */
    uint8_t h_soft[LP_HDR_SYMS];
    unsigned h_nsoft;
    uint16_t h_pn;
    /* verify(): the samples around the sync word (vr, and vr0 as they
     * came in), the reference at the fraction of the start and the
     * segment sums */
    fart_cf32_t *vr, *vr0, *vref, *vs;
    /* the phasors of the fine CFO grid: row q (0 .. LP_CFO_GRID) holds
     * cis(-dph(q) i) for the segments i (vns of them); a row of -q is its
     * conjugate */
    fart_cf32_t *vcis;
    unsigned vns;
};

/* ------------------------------------------------------------------ */
/* Pulse                                                               */

/* Search filter taps (build_tables()). */
static unsigned det_taps(const struct lfe *l)
{
    unsigned dh = (LP_DET_SPAN * l->spsq + LP_Q - 1u) / LP_Q;
    return 2u * dh + 2u;
}

static void build_tables(struct lfe *l)
{
    unsigned spsq = l->spsq;
    lp_pulse_build(&l->pulse);

    /* matched filter p / sps for every timing fraction: tap t is at
     * t - half - q / LP_Q samples from the symbol centre */
    float sc = (float)LP_Q / (float)spsq;
    long centre = (long)(l->m * spsq);
    for (unsigned q = 0; q < LP_Q; q++) {
        float *h = l->mf2 + (size_t)q * 4u * l->mf_nv;
        for (unsigned t = 0; t < l->mt; t++) {
            long u = ((long)t - (long)l->half) * (long)LP_Q - (long)q + centre;
            h[2 * t] = h[2 * t + 1] = sc * lp_p_at(&l->pulse, u);
        }
    }

    /* search filters: +- LP_DET_SPAN symbols. Window of det_mt samples,
     * the newest is the last. h0 is centred dh samples before the
     * newest, h1 half a sample earlier. */
    unsigned dh = (LP_DET_SPAN * spsq + LP_Q - 1u) / LP_Q;
    l->det_mt = det_taps(l);
    l->det_nv = (2u * l->det_mt + 3u) / 4u;
    memset(l->det_h0, 0, sizeof(l->det_h0));
    memset(l->det_h1, 0, sizeof(l->det_h1));
    float e0 = 0, e1 = 0;
    for (unsigned t = 0; t < l->det_mt; t++) {
        long u0 = ((long)t - (long)(dh + 1u)) * (long)LP_Q + centre;
        long u1 = u0 + (long)LP_Q / 2;
        float v0 = lp_p_at(&l->pulse, u0), v1 = lp_p_at(&l->pulse, u1);
        l->det_h0[2 * t] = l->det_h0[2 * t + 1] = v0;
        l->det_h1[2 * t] = l->det_h1[2 * t + 1] = v1;
        e0 += v0 * v0;
        e1 += v1 * v1;
    }
    for (unsigned t = 0; t < 2u * l->det_mt; t++) {
        l->det_h0[t] /= sqrtf(e0);
        l->det_h1[t] /= sqrtf(e1);
    }
}

/* ------------------------------------------------------------------ */
/* Burst assembly                                                      */


/* ------------------------------------------------------------------ */
/* History                                                             */

static void hist_copy(const struct lfe *l, fart_sample_t i, size_t n,
                      fart_cf32_t *dst)
{
    size_t o = i & l->hist_mask, size = l->hist_mask + 1;
    size_t a = size - o < n ? size - o : n;
    memcpy(dst, l->hist + o, a * sizeof(*dst));
    if (a < n)
        memcpy(dst + a, l->hist, (n - a) * sizeof(*dst));
}

/* Oldest sample that the history holds (and that is after the last gap). */
static fart_sample_t hist_oldest(const struct lfe *l)
{
    fart_sample_t o = l->wr > l->hist_mask + 1 ? l->wr - (l->hist_mask + 1) : 0;
    return o > l->valid_from ? o : l->valid_from;
}

/* ------------------------------------------------------------------ */
/* Detector                                                            */

static inline int popcount32(uint32_t x)
{
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_popcount(x);
#else
    x = x - ((x >> 1) & 0x55555555u);
    x = (x & 0x33333333u) + ((x >> 2) & 0x33333333u);
    x = (x + (x >> 4)) & 0x0f0f0f0fu;
    return (int)((x * 0x01010101u) >> 24);
#endif
}

static void det_reset(struct lfe *l, fart_sample_t from)
{
    size_t rn = 2u * l->det_nr * l->det_p * sizeof(float);
    l->xc_n = 0;
    memset(l->yh, 0, sizeof(l->yh));
    for (unsigned s = 0; s < 2; s++)
        for (unsigned c = 0; c < 2; c++)
            memset(l->dring[s][c], 0, rn);
    memset(l->dpos, 0, sizeof(l->dpos));
    memset(l->dsgn, 0, sizeof(l->dsgn));
    memset(l->pw, 0, l->pwlen * sizeof(float));
    l->pwpos = 0;
    l->psum = (struct fart_fsum){ 0.0f, 0.0f };
    l->phase = 0;
    l->det_n = 0;
    l->det_from = from;
    l->cand = false;
}

/* Samples that the detector must see before its output is valid. */
static size_t det_warm(const struct lfe *l)
{
    /* the sync word and the filter: the products of the first det_r
     * symbols have no weight */
    return (LP_SYNC_SYMS * l->spsq) / LP_Q + l->det_mt + 1u;
}

/*
 * One sample into the detector. xnew points to the newest of det_mt
 * samples in a linear buffer (interleaved re, im). Returns true when a
 * candidate is complete (l->cand_* hold it).
 *
 * The products of two filter outputs that are one lag apart (det_r
 * symbols, det_p samples) go to one ring per sample phase. The symbols
 * with the same residue (index modulo det_r) as the newest symbol are at
 * the sample instants of this phase. The symbols of another residue are
 * a fixed time earlier, rounded to half a sample: at the sample instants
 * of another phase (stream 0), or between two samples (stream 1, the
 * second filter).
 */
static inline __attribute__((always_inline)) bool
det_sample(struct lfe *l, const float *xnew, fart_sample_t idx,
           const float *ypre)
{
    unsigned P = l->det_p, R = l->det_r, nr = l->det_nr;
    const float *x = xnew - 2 * (l->det_mt - 1);
    unsigned ph = l->phase;
    unsigned pos = l->dpos[ph];
    unsigned ns = l->det_two ? 2u : 1u;
    float y[2][2];

    if (ypre) {
        y[0][0] = ypre[0];
        y[0][1] = ypre[1];
        y[1][0] = ypre[2];
        y[1][1] = ypre[3];
    } else if (ns == 2)
        fart_kern_firc2(x, l->det_h0, l->det_h1, l->det_nv, y[0], y[1]);
    else
        fart_kern_firc(x, l->det_h0, l->det_nv, y[0]);
    for (unsigned s = 0; s < ns; s++) {
        float yr = y[s][0], yi = y[s][1];
        float pr = crealf(l->yh[s][ph]), pi = cimagf(l->yh[s][ph]);
        l->yh[s][ph] = yr + I * yi;
        float dr = yr * pr + yi * pi, di = yi * pr - yr * pi;
        float *rr = l->dring[s][0] + 2u * nr * ph;
        float *ri = l->dring[s][1] + 2u * nr * ph;
        rr[pos] = rr[pos + nr] = dr;
        ri[pos] = ri[pos + nr] = di;
        l->dsgn[s][0][ph] = (l->dsgn[s][0][ph] << 1) | (dr < 0 ? 1u : 0u);
        l->dsgn[s][1][ph] = (l->dsgn[s][1][ph] << 1) | (di < 0 ? 1u : 0u);
        if (s == 0) {
            float p = yr * yr + yi * yi;
            fart_fsum_add(&l->psum, p);
            fart_fsum_add(&l->psum, -l->pw[l->pwpos]);
            l->pw[l->pwpos] = p;
            l->pwpos = l->pwpos + 1 == l->pwlen ? 0 : l->pwpos + 1;
            /* the sum again from its window: no rounding error stays
             * longer than one window */
            if (l->pwpos == 0)
                l->psum = fart_fsum_of(l->pw, l->pwlen);
        }
    }
    l->dpos[ph] = pos + 1 == nr ? 0 : pos + 1;
    l->phase = ph + 1 == P ? 0 : ph + 1;
    l->det_n++;

    /* pre-test on the signs of the products, as in cgmsk.c */
    unsigned phr[LP_MAX_RES];
    int hr = 0, hi = 0;
    for (unsigned r = 0; r < R; r++) {
        unsigned q = ph + P - l->det_back[r];
        phr[r] = q >= P ? q - P : q;
        unsigned s = l->det_str[r];
        hr += popcount32((l->dsgn[s][0][phr[r]] ^ l->det_bits[r]) & l->det_mask);
        hi += popcount32((l->dsgn[s][1][phr[r]] ^ l->det_bits[r]) & l->det_mask);
    }
    hr = (int)(LP_SYNC_SYMS - R) - 2 * hr;
    hi = (int)(LP_SYNC_SYMS - R) - 2 * hi;
    if (hr * hr + hi * hi < l->det_sign_min * l->det_sign_min && !l->cand &&
        !l->det_cal)
        return false;

    float c_r = 0, c_i = 0;
    for (unsigned r = 0; r < R; r++) {
        unsigned s = l->det_str[r];
        size_t o = 2u * nr * phr[r] + l->dpos[phr[r]];
        c_r += fart_kern_corr1(l->dring[s][0] + o, l->det_pat[r], nr);
        c_i += fart_kern_corr1(l->dring[s][1] + o, l->det_pat[r], nr);
    }
    float c2 = c_r * c_r + c_i * c_i;
    float ps = fart_fsum_get(&l->psum);
    float lim = l->det_thr2 * ps * ps;
    if (l->det_cal) {
        l->det_last_ratio = ps > 0 ? c2 / (ps * ps) : 0;
        l->det_last_c = c_r + I * c_i;
    }

    if (l->cand) {
        if (c2 > l->cand_ratio * ps * ps) {
            l->cand_ratio = c2 / (ps * ps);
            l->cand_idx = idx;
            l->cand_c = c_r + I * c_i;
        } else if (idx - l->cand_idx >= l->det_span) {
            l->cand = false;
            return true;
        }
        return false;
    }
    if (c2 > lim && ps > 0 && idx >= l->det_from &&
        l->det_n >= det_warm(l)) {
        l->cand = true;
        l->cand_ratio = c2 / (ps * ps);
        l->cand_idx = idx;
        l->cand_c = c_r + I * c_i;
    }
    return false;
}

/*
 * Run the detector on the history from l->proc up to `end`. Stops after
 * a complete candidate (returns true, l->proc is the next sample).
 */
static bool det_run(struct lfe *l, fart_sample_t end)
{
    const unsigned mt = l->det_mt, blk = 64;
    while (l->proc < end) {
        size_t n = end - l->proc < blk ? (size_t)(end - l->proc) : blk;
        /* linear buffer: carry (mt - 1 samples) + block */
        if (l->xc_n < mt - 1) {
            memset(l->xc, 0, 2 * (mt - 1) * sizeof(float));
            l->xc_n = mt - 1;
        }
        hist_copy(l, l->proc, n, (fart_cf32_t *)(l->xc + 2 * (mt - 1)));
        /* zeros after the block for the 4-lane filter loop */
        memset(l->xc + 2 * (mt - 1 + n), 0, 4 * sizeof(float));
        size_t used = n;
        bool hit = false;
        float yb[4 * 64];
        if (l->det_two)
            fart_kern_firc2_blk(l->xc, l->det_h0, l->det_h1, l->det_nv,
                                (unsigned)n, yb);
        for (size_t i = 0; i < n; i++) {
            if (det_sample(l, l->xc + 2 * (mt - 1 + i), l->proc + i,
                           l->det_two ? yb + 4 * i : NULL)) {
                used = i + 1;
                hit = true;
                break;
            }
        }
        /* keep the last mt - 1 samples as the carry */
        memmove(l->xc, l->xc + 2 * used, 2 * (mt - 1) * sizeof(float));
        l->proc += used;
        if (hit)
            return true;
    }
    return false;
}

/* Start the search again so that hits are possible from `from` on. The
 * detector is first fed with the history before `from`. */
static void search_restart(struct lfe *l, fart_sample_t from)
{
    size_t warm = det_warm(l);
    fart_sample_t oldest = hist_oldest(l);
    fart_sample_t begin = from > warm ? from - warm : 0;
    if (begin < oldest)
        begin = oldest;
    if (begin > l->wr)
        begin = l->wr;
    det_reset(l, from);
    l->proc = begin;
    l->state = LP_SEARCH;
}

/* ------------------------------------------------------------------ */
/* Verify: start, CFO, phase and amplitude from the sync word          */

static float wrap_pi(float x)
{
    while (x > (float)M_PI)
        x -= 2.0f * (float)M_PI;
    while (x < -(float)M_PI)
        x += 2.0f * (float)M_PI;
    return x;
}

/*
 * sin and cos of the carrier phase for demod(), once per symbol: the
 * reduction to an octant and the polynomials of the Cephes library
 * (sinf.c, cosf.c), in float operations only: within 7.8e-8 of sin and
 * cos for |x| <= pi, faster than cosf and sinf of newlib on the M33, and
 * the same bits on every machine, which libm does not give.
 */
static inline void lp_sincos(float x, float *s, float *c)
{
    float ss = 1.0f, cs = 1.0f;
    if (x < 0.0f) {
        x = -x;
        ss = -1.0f;
    }
    unsigned j = (unsigned)(1.27323954473516f * x);
    float y = (float)j;
    if (j & 1u) {
        j++;
        y += 1.0f;
    }
    j &= 7u;
    if (j > 3u) {
        j -= 4u;
        ss = -ss;
        cs = -cs;
    }
    if (j > 1u)
        cs = -cs;
    x = ((x - y * 0.78515625f) - y * 2.4187564849853515625e-4f) - y * 3.77489497744594108e-8f;
    float z = x * x;
    float ps = ((-1.9515295891e-4f * z + 8.3321608736e-3f) * z - 1.6666654611e-1f) * z * x + x;
    float pc = ((2.443315711809948e-5f * z - 1.388731625493765e-3f) * z + 4.166664568298827e-2f) *
                   z * z - 0.5f * z + 1.0f;
    if (j == 1u || j == 2u) {
        *s = ss * pc;
        *c = cs * ps;
    } else {
        *s = ss * ps;
        *c = cs * pc;
    }
}

/* exp(j a) */
static inline fart_cf32_t cis(float a)
{
    return cosf(a) + I * sinf(a);
}

/* The complex number re + j im with exactly these parts (re + I * im
 * would add the product 0 im to re). */
static inline fart_cf32_t cplx(float re, float im)
{
    float r[2] = { re, im };
    fart_cf32_t z;
    memcpy(&z, r, sizeof(z));
    return z;
}

/* |a|^2 as crealf(a conj(a)) */
static inline float cnorm(fart_cf32_t a)
{
    return crealf(a) * crealf(a) + cimagf(a) * cimagf(a);
}

/* Phase step of the fine CFO grid point q per segment. */
static inline float grid_dph(int q)
{
    return (float)M_PI * 0.9f * (float)q / (float)LP_CFO_GRID;
}

/* The phasors of the grid (lfe.vcis). cosf is even and sinf odd, so the
 * row of -q is the conjugate of the row of q, bit for bit. */
static void build_grid(struct lfe *l)
{
    for (int q = 0; q <= LP_CFO_GRID; q++) {
        float dph = grid_dph(q);
        for (unsigned i = 0; i < l->vns; i++)
            l->vcis[(size_t)q * l->vns + i] = cis(-dph * (float)i);
    }
}

/* Segment sums of r conj(ref) exp(-j 2 pi f i). Returns the count. */
static unsigned seg_sums(const fart_cf32_t *r, const fart_cf32_t *ref,
                         size_t n, size_t seg, float f, fart_cf32_t *s)
{
    unsigned ns = 0;
    fart_cf32_t w = cis(-2.0f * (float)M_PI * f);
    const float wr = crealf(w), wi = cimagf(w);
    const float *x = (const float *)r, *y = (const float *)ref;
    float rr = 1.0f, ri = 0.0f;
    for (size_t b = 0; b + seg <= n; b += seg) {
        float zr = 0.0f, zi = 0.0f;
        for (size_t i = b; i < b + seg; i++) {
            /* z += r conj(ref) rot; rot *= w */
            float xr = x[2 * i], xi = x[2 * i + 1];
            float yr = y[2 * i], yi = y[2 * i + 1];
            float pr = xr * yr + xi * yi, pi = xi * yr - xr * yi;
            zr += pr * rr - pi * ri;
            zi += pr * ri + pi * rr;
            float tr = rr * wr - ri * wi;
            ri = rr * wi + ri * wr;
            rr = tr;
        }
        fart_cf32_t rot = cplx(rr, ri);
        rot /= cabsf(rot);
        rr = crealf(rot);
        ri = cimagf(rot);
        s[ns++] = cplx(zr, zi);
    }
    return ns;
}

static bool verify(struct lfe *l)
{
    size_t nref = l->nref, seg = (LP_SEG_SYMS * l->spsq + LP_Q / 2u) / LP_Q;
    long span = (long)((l->spsq + LP_Q - 1u) / LP_Q);
    int64_t s0 = (int64_t)l->cand_idx - l->det_delay;
    fart_sample_t oldest = hist_oldest(l);
    if (s0 + (int64_t)nref / 2 < (int64_t)oldest)
        return false;
    /* samples s0 - span .. s0 + span + nref + 1; samples before the
     * history count as zero */
    size_t nr = nref + 2 * (size_t)span + 2;
    fart_cf32_t *r = l->vr, *r0 = l->vr0, *ref = l->vref, *s = l->vs;
    {
        int64_t first = s0 - span, skip = 0;
        if (first < (int64_t)oldest)
            skip = (int64_t)oldest - first;
        memset(r, 0, (size_t)skip * sizeof(*r));
        hist_copy(l, (fart_sample_t)(first + skip), nr - (size_t)skip, r + skip);
    }
    int cc_pass = 0;           /* 1: r is without a first estimate of the
                                * carrier; r0 holds the samples as they
                                * came in */
    if (l->cc_on)
        memcpy(r0, r, nr * sizeof(*r));
cc_again:;

    /* the detector products are det_p samples apart */
    float fc = l->cand_ext ? (l->cand_cfo_valid ? l->cand_cfo : 0.0f)
                           : wrap_pi(cargf(l->cand_c) - l->det_arg0) /
                                 (2.0f * (float)M_PI * (float)l->det_p);
    if (l->cc_on && cc_pass == 0) {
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
        if (crealf(m * conjf(m)) > LP_CC_PRE * pw) {
            fart_carrier_sub(r, nr, fc, -span, m);
            cc_pass = 1;
        }
    }
    /* integer start: best sum of segment magnitudes */
    float m[2 * LP_MAX_SPS + 3];
    long best = 0;
    float bestm = -1.0f;
    for (long o = -span; o <= span; o++) {
        unsigned ns = seg_sums(r + (o + span), l->ref0, nref, seg, fc, s);
        float a = 0;
        for (unsigned i = 0; i < ns; i++)
            a += cabsf(s[i]);
        m[o + span] = a;
        if (a > bestm) {
            bestm = a;
            best = o;
        }
    }
    /* early exit: most candidates in noise end here */
    {
        float er0 = 0, es0 = 0;
        const fart_cf32_t *q = r + (best + span);
        for (size_t i = 0; i < nref; i++) {
            er0 += cnorm(q[i]);
            es0 += cnorm(l->ref0[i]);
        }
        if (bestm * bestm < LP_COARSE_MIN * LP_COARSE_MIN * er0 * es0)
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
    unsigned sub = (unsigned)lroundf((frac - ffl) * LP_Q);
    if (sub >= LP_Q) {
        sub = 0;
        si++;
    }
    if (si < s0 - span)
        si = s0 - span;
    /* reference at this fraction; r index of the burst start */
    const fart_cf32_t *rr = r + (si - (s0 - span));
    if (sub == 0)
        memcpy(ref, l->ref0, nref * sizeof(*ref));
    else
        lp_synth(&l->pulse, l->sync_sym, LP_SYNC_SYMS, sub, 1.0f, 0, nref, ref);

    /* fine CFO: best coherent sum of the segments over a grid */
    unsigned ns = seg_sums(rr, ref, nref, seg, fc, s);
    float bestp = -1;
    int bq = 0;
    const int grid = LP_CFO_GRID;
    float pw[2 * LP_CFO_GRID + 1];
    for (int q = -grid; q <= grid; q++) {
        /* phase step per segment: cis(-grid_dph(q) i) */
        const float *ph = (const float *)(l->vcis + (size_t)(q < 0 ? -q : q) * l->vns);
        const float *sf = (const float *)s;
        float zr = 0.0f, zi = 0.0f;
        if (q < 0) {
            for (unsigned i = 0; i < ns; i++) {
                float ar = sf[2 * i], ai = sf[2 * i + 1];
                float br = ph[2 * i], bi = ph[2 * i + 1];
                zr += ar * br + ai * bi;
                zi += ai * br - ar * bi;
            }
        } else {
            for (unsigned i = 0; i < ns; i++) {
                float ar = sf[2 * i], ai = sf[2 * i + 1];
                float br = ph[2 * i], bi = ph[2 * i + 1];
                zr += ar * br - ai * bi;
                zi += ar * bi + ai * br;
            }
        }
        float pwr = zr * zr + zi * zi;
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
    float er = 0, es = 0, zr = 0.0f, zi = 0.0f;
    {
        fart_cf32_t w = cis(-2.0f * (float)M_PI * f);
        const float wr = crealf(w), wi = cimagf(w);
        const float *x = (const float *)rr, *y = (const float *)ref;
        float or_ = 1.0f, oi = 0.0f;
        for (size_t i = 0; i < nref; i++) {
            /* z += rr conj(ref) rot; rot *= w */
            float xr = x[2 * i], xi = x[2 * i + 1];
            float yr = y[2 * i], yi = y[2 * i + 1];
            float pr = xr * yr + xi * yi, pi = xi * yr - xr * yi;
            zr += pr * or_ - pi * oi;
            zi += pr * oi + pi * or_;
            float t = or_ * wr - oi * wi;
            oi = or_ * wi + oi * wr;
            or_ = t;
            er += xr * xr + xi * xi;
            es += yr * yr + yi * yi;
        }
    }
    fart_cf32_t z = cplx(zr, zi);
    if (er <= 0 || es <= 0)
        return false;
    float rho = (zr * zr + zi * zi) / (er * es);
    if (rho < LP_VERIFY_MIN)
        return false;
    l->b_start = (fart_sample_t)si;
    l->b_sub = sub;
    l->b_f = f;
    l->b_amp = cabsf(z) / es;
    l->b_theta = cargf(z);
    l->b_rho = 0;
    if (l->cc_on) {
        /* joint fit of the gain and of the carrier of the transmitter */
        fart_cf32_t h, d;
        long o = (long)(rr - r);
        if (fart_carrier_fit(r0 + o, ref, nref, f, &h, &d) && cabsf(h) > 0) {
            if (cc_pass == 0 && cabsf(d) > LP_CC_AGAIN * cabsf(h)) {
                /* a strong carrier: start, CFO and gain once more
                 * without it */
                fart_carrier_sub(r, nr, f, -o, d);
                cc_pass = 1;
                goto cc_again;
            }
            /* a weak carrier: the values of the correlation stay, and
             * the carrier tap of the equaliser starts at zero */
            if (cc_pass || cabsf(d) > LP_CC_MIN * cabsf(h)) {
                l->b_amp = cabsf(h);
                l->b_theta = cargf(h);
                l->b_rho = d / h;
            }
        }
    }
    return l->b_amp > 0;
}

/* ------------------------------------------------------------------ */
/* Demodulator                                                         */

/* Half symbols of the matched filter output that the equaliser needs
 * after the symbol centre (one more for the timing error). */
static inline unsigned lp_ahead(const struct lfe *l)
{
    return l->ff / 2u + 1u;
}

/* Centre of the half symbol k, in 1/LP_Q sample from rot[0]. */
static inline long half_pos(const struct lfe *l, long k)
{
    return (long)l->rot_pre * (long)LP_Q + (long)l->b_sub +
           (long)(l->m * l->spsq) + k * (long)(l->spsq / 2u);
}

/* Samples needed (index after the last one) to demodulate symbol n. */
static fart_sample_t demod_need(const struct lfe *l, size_t n)
{
    long u = half_pos(l, 2 * (long)n + (long)lp_ahead(l)) -
             (long)l->rot_pre * (long)LP_Q;
    return l->b_start + (fart_sample_t)(u / (long)LP_Q) + l->half + 3u +
           (fart_sample_t)LP_TAU_MAX + 1u;
}

/* Fill rot[] up to n samples: history, CFO removed, level 1. */
static void rot_fill(struct lfe *l, size_t n)
{
    if (n > l->rot_cap)
        n = l->rot_cap;
    fart_sample_t oldest = hist_oldest(l);
    float inv = 1.0f / l->b_amp;
    /* z_fill() asks for a few samples per half symbol. The phasor is
     * computed exactly at the start of every 256 samples and carried
     * between the calls, so a call does not pay two cexp() for a few
     * samples. */
    if (l->rot_f != l->b_f || l->rot_n == 0) {
        l->rot_w = cis(-2.0f * (float)M_PI * l->b_f);
        l->rot_f = l->b_f;
        l->rot_inv = 0;
    }
    while (l->rot_n < n) {
        size_t j = l->rot_n, end = (j / 256u + 1u) * 256u;
        size_t m = (n < end ? n : end) - j;
        long rel = (long)j - (long)l->rot_pre;
        fart_cf32_t rot, w = l->rot_w;
        if (j % 256u == 0 || l->rot_inv != inv) {
            /* the phase -b_f rel in cycles, its fraction: rel = 256 a +
             * b, -b_f 256 is exact in float, and its fraction times a
             * keeps more digits than b_f times a long rel */
            long a = rel >= 0 ? rel / 256 : -((255 - rel) / 256);
            float s256 = -256.0f * l->b_f, sb = -l->b_f * (float)(rel - 256 * a);
            float c = (s256 - floorf(s256)) * (float)a;
            c = (c - floorf(c)) + (sb - floorf(sb));
            rot = inv * cis(2.0f * (float)M_PI * c);
        } else {
            rot = l->rot_cur;
        }
        for (size_t i = 0; i < m; i++) {
            int64_t abs_i = (int64_t)l->b_start + rel + (int64_t)i;
            fart_cf32_t x = 0;
            if (abs_i >= (int64_t)oldest && (fart_sample_t)abs_i < l->wr)
                x = l->hist[(fart_sample_t)abs_i & l->hist_mask];
            fart_cf32_t v = x * rot;
            size_t q = (j + i) & (l->rot_ring - 1u);
            l->rot[q] = v;
            l->rot[q + l->rot_ring] = v;
            rot *= w;
        }
        l->rot_cur = rot;
        l->rot_inv = inv;
        l->rot_n += m;
    }
}

/* Matched filter output for the half symbols up to k_hi. */
static void z_fill(struct lfe *l, long k_hi)
{
    long tq = lroundf(l->tr.tau * (float)LP_Q);
    for (; l->z_next <= k_hi; l->z_next++) {
        long u = half_pos(l, l->z_next) + tq;
        long ic = u >> 5;
        unsigned q = (unsigned)(u & (long)(LP_Q - 1u));
        long first = ic - (long)l->half;
        fart_cf32_t zz = 0;
        if (first >= 0 && (size_t)first + 2u * l->mf_nv <= l->rot_cap) {
            float y[2];
            rot_fill(l, (size_t)first + 2u * l->mf_nv);
            fart_kern_firc((const float *)(l->rot + ((size_t)first &
                                                     (l->rot_ring - 1u))),
                           l->mf2 + (size_t)q * 4u * l->mf_nv, l->mf_nv, y);
            zz = y[0] + I * y[1];
        }
        l->z[(size_t)(l->z_next + l->z_off) & (LP_Z_RING - 1u)] = zz;
    }
}

/* The carrier tap is a part of the equaliser: there is none when the
 * equaliser is off (one tap, for experiments). */
static inline bool lp_cc(const struct lfe *l)
{
    return l->cc_on && (l->ff > 1u || l->fb > 0u);
}

/* Number of equaliser taps: forward, feedback and the carrier tap. */
static inline unsigned lp_ntaps(const struct lfe *l)
{
    return l->ff + l->fb + (lp_cc(l) ? 1u : 0u);
}

/* Gain of the matched filter for a constant. */
static float lp_dc_gain(const struct lfe *l)
{
    float sum = 0;
    for (unsigned i = 0; i < l->mt; i++)
        sum += l->mf2[2u * i];
    return sum;
}

/* Carrier of the transmitter in the burst, relative to the level of the
 * symbols, from the carrier tap of the equaliser. */
static fart_cf32_t lp_carrier(const struct lfe *l)
{
    if (!lp_cc(l))
        return 0;
    /* the tap gives conj(w) at the output; the forward taps turn the
     * constant rho g into rho g sum(conj(w_j)) */
    fart_cf32_t fw = 0;
    for (unsigned j = 0; j < l->ff; j++)
        fw += conjf(l->tr.w[j]);
    fw *= lp_dc_gain(l);
    if (cabsf(fw) < 1e-6f)
        return 0;
    return -conjf(l->tr.w[l->ff + l->fb]) / fw;
}

static inline size_t track_bytes(unsigned nt)
{
    return LP_TRACK_BYTES(nt);
}

/* Checkpoints that fit for nt taps (at least the one after the sync word,
 * as h_cp holds the largest tracker). */
static inline unsigned track_slots(unsigned nt)
{
    size_t n = (size_t)LP_TRACK_BYTES(LP_MAX_TAPS) / track_bytes(nt);
    return n < LP_CP_MAX ? (unsigned)n : LP_CP_MAX;
}

static void track_save(uint8_t *d, const struct lp_track *s, unsigned nt)
{
    float v[3] = { s->phi, s->omega, s->tau };
    memcpy(d, v, sizeof(v));
    d += sizeof(v);
    memcpy(d, s->w, nt * sizeof(s->w[0]));
    d += nt * sizeof(s->w[0]);
    memcpy(d, s->P, lp_prow(nt, nt) * sizeof(s->P[0]));
}

static void track_load(struct lp_track *d, const uint8_t *s, unsigned nt)
{
    float v[3];
    memcpy(v, s, sizeof(v));
    d->phi = v[0];
    d->omega = v[1];
    d->tau = v[2];
    s += sizeof(v);
    memcpy(d->w, s, nt * sizeof(d->w[0]));
    s += nt * sizeof(d->w[0]);
    memcpy(d->P, s, lp_prow(nt, nt) * sizeof(d->P[0]));
}

static void track_start(struct lfe *l)
{
    struct lp_track *t = &l->tr;
    unsigned nt = lp_ntaps(l);
    memset(t->w, 0, nt * sizeof(t->w[0]));
    memset(t->P, 0, lp_prow(nt, nt) * sizeof(t->P[0]));
    t->omega = 0;
    t->tau = 0;
    t->phi = l->b_theta;
    t->w[l->ff / 2u] = 1.0f;
    if (lp_cc(l))
        t->w[l->ff + l->fb] = -conjf(l->b_rho * lp_dc_gain(l));
    for (unsigned i = 0; i < nt; i++)
        t->P[lp_prow(i, nt)] = 1.0f / LP_RLS_DELTA;
    l->rot_n = 0;
    l->z_next = -(long)l->ff - 1;
    l->d_next = 0;
    l->d_s2 = 1.0f;
    l->d_gain = 1.0f;
}

/* Nearest point of the constellation. */
static inline fart_cf32_t slice(fart_cf32_t y, unsigned bps)
{
    int lv = 1 << (bps / 2u);
    float sc = pam_scale(bps);
    float v[2] = { crealf(y), cimagf(y) };
    for (int a = 0; a < 2; a++) {
        int i = (int)floorf((v[a] / sc + (float)lv) * 0.5f);
        i = i < 0 ? 0 : i >= lv ? lv - 1 : i;
        v[a] = sc * (float)(2 * i - lv + 1);
    }
    return v[0] + I * v[1];
}

static inline float min2(float a, float b)
{
    return a < b ? a : b;
}

/* One soft bit from the nearest levels with a 0 and with a 1 in it. */
static inline uint8_t soft_bit(float d0, float d1, float g, uint8_t white)
{
    /* also what a distance that is no number gives */
    d0 = min2(d0, 1e30f);
    d1 = min2(d1, 1e30f);
    float v = 127.5f + g * (d0 - d1);
    if (white)
        v = 255.0f - v;
    return v < 0 ? 0 : v > 255.0f ? 255 : (uint8_t)v;
}

/* soft_axis() for 8 levels (64-QAM). Level i has the bits i ^ (i >> 1):
 * 000 001 011 010 110 111 101 100, so the minima are shared. */
static inline uint8_t *soft_axis_8(float x, float sc, float g,
                                   const uint8_t *white, uint8_t *out)
{
    float d[8];
    for (int i = 0; i < 8; i++) {
        float e = x - sc * (float)(2 * i - 7);
        d[i] = e * e;
    }
    float m01 = min2(d[0], d[1]), m23 = min2(d[2], d[3]);
    float m45 = min2(d[4], d[5]), m67 = min2(d[6], d[7]);
    out[0] = soft_bit(min2(m01, m23), min2(m45, m67), g, white[0]);
    out[1] = soft_bit(min2(m01, m67), min2(m23, m45), g, white[1]);
    out[2] = soft_bit(min2(min2(d[0], d[7]), min2(d[3], d[4])),
                      min2(min2(d[1], d[2]), min2(d[5], d[6])), g, white[2]);
    return out + 3;
}

/* Max-log soft bits of one axis (nb bits) to out; returns out + nb. */
static inline uint8_t *soft_axis(float x, unsigned nb, float sc, float g,
                                 const uint8_t *white, uint8_t *out)
{
    if (nb == 3u)
        return soft_axis_8(x, sc, g, white, out);
    unsigned lv = 1u << nb;
    float d[16];
    for (unsigned i = 0; i < lv; i++) {
        float e = x - sc * (float)(2 * (int)i - (int)lv + 1);
        d[i] = e * e;
    }
    for (unsigned j = 0; j < nb; j++) {
        float d0 = 1e30f, d1 = 1e30f;
        unsigned mask = 1u << (nb - 1u - j);
        for (unsigned i = 0; i < lv; i++) {
            if ((i ^ (i >> 1)) & mask)
                d1 = d[i] < d1 ? d[i] : d1;
            else
                d0 = d[i] < d0 ? d[i] : d0;
        }
        float v = 127.5f + g * (d0 - d1);
        if (white[j])
            v = 255.0f - v;
        *out++ = v < 0 ? 0 : v > 255.0f ? 255 : (uint8_t)v;
    }
    return out;
}

/* Max-log soft bits of a run of data symbols (stage demap in C). sc and
 * g are those of demod() for the gain and the noise of each symbol. */
void fart_fe_demap_c(const struct fart_fe_demap_job *job)
{
    unsigned bps = job->bps, nb = bps / 2u;
    uint8_t *soft = job->soft;
    for (size_t i = 0; i < job->n; i++) {
        float sc = pam_scale(bps) * job->gain[i];
        float g = LP_LLR_GAIN / job->noise[i];
        const uint8_t *w = job->white + i * bps;
        soft = soft_axis(crealf(job->y[i]), nb, sc, g, w, soft);
        soft = soft_axis(cimagf(job->y[i]), nb, sc, g, w + nb, soft);
    }
}

/* The payload symbols since the last SOFT event, and their soft bits, to
 * the back end. */
static void soft_flush(struct lfe *l)
{
    if (l->c_n == 0)
        return;
    if (l->dm_ops && l->c_nd) {
        struct fart_fe_demap_job job = {
            .bps = l->b_lin->bits_per_symbol, .n = l->c_nd, .y = l->dy,
            .gain = l->dgain, .noise = l->dnoise, .white = l->dwhite,
            .soft = l->csoft };
        if (!l->dm_failed &&
            l->dm_ops->demap(l->dm_ctx, &job, l->b_need) == 0) {
            l->dm_stage++;
        } else {
            /* the C implementation for the rest of the burst */
            l->dm_failed = true;
            fart_fe_demap_c(&job);
            l->dm_c++;
        }
        l->c_nbits = l->c_nd * job.bps;
        l->c_nd = 0;
    }
    struct fart_fe_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = FART_FE_EV_SOFT;
    ev.index = l->b_start;
    ev.u.soft.first_sym = (uint32_t)l->c_first;
    ev.u.soft.nsym = (uint32_t)l->c_n;
    ev.u.soft.first_bit = (uint32_t)l->d_sent;
    ev.u.soft.nbits = (uint32_t)l->c_nbits;
    uint8_t *o = l->cout;
    memcpy(o, l->cy, l->c_n * sizeof(fart_cf32_t));
    o += l->c_n * sizeof(fart_cf32_t);
    memcpy(o, l->cphi, l->c_n * sizeof(float));
    o += l->c_n * sizeof(float);
    memcpy(o, l->csoft, l->c_nbits);
    o += l->c_nbits;
    l->d_sent += l->c_nbits;
    l->c_n = 0;
    l->c_nbits = 0;
    fe_emit(&l->base, &ev, l->cout, (size_t)(o - l->cout));
}

/*
 * One RLS step of the equaliser: regressor u, error e2 (desired - output,
 * before the carrier loop). The complex products are written out in
 * their real and imaginary parts as C computes them, so the results are
 * the same bits. C adds a test of the result and a call to __mulsc3() for
 * infinite values to every complex product, which costs as much as the
 * product on the M33. demod() writes them out too.
 *
 * P u in one pass over the upper triangle: the element P[j][i], read once,
 * adds P[j][i] u[i] to pu[j] and, below the diagonal, conj(P[j][i]) u[j]
 * to pu[i]. Row j completes pu[j], and every pu[i] gets its terms in the
 * order of j, as from the whole matrix row by row.
 */
static void rls_update(struct lp_track *t, unsigned nt, const fart_cf32_t *u,
                       fart_cf32_t e2)
{
    float pu[2 * LP_MAX_TAPS], kv[2 * LP_MAX_TAPS];
    const float *uf = (const float *)u;
    float *P = (float *)t->P, *w = (float *)t->w;
    float den = 1.0f;
    memset(pu, 0, 2u * nt * sizeof(float));
    /* Two rows at a time, j and j + 1, so that u[i] and pu[i] are loaded
     * once for both: every sum gets the same terms in the same order as
     * row by row (row j gives its term to pu[j + 1] before row j + 1
     * starts with it). */
    const float *p = P;
    unsigned j = 0;
    for (; j + 1 < nt; j += 2) {
        const float *p1 = p + 2u * (nt - j);    /* P[j + 1][j + 1] */
        float ur = uf[2 * j], ui = uf[2 * j + 1];
        float vr1 = uf[2 * j + 2], vi1 = uf[2 * j + 3];
        float ar = pu[2 * j], ai = pu[2 * j + 1];
        ar += p[0] * ur - p[1] * ui;
        ai += p[0] * ui + p[1] * ur;
        /* P[j][j + 1] */
        float pr = p[2], pi = p[3];
        ar += pr * vr1 - pi * vi1;
        ai += pr * vi1 + pi * vr1;
        float br = pu[2 * j + 2] + (pr * ur + pi * ui);
        float bi = pu[2 * j + 3] + (pr * ui - pi * ur);
        br += p1[0] * vr1 - p1[1] * vi1;
        bi += p1[0] * vi1 + p1[1] * vr1;
        p += 4;
        p1 += 2;
        for (unsigned i = j + 2; i < nt; i++, p += 2, p1 += 2) {
            float vr = uf[2 * i], vi = uf[2 * i + 1];
            float qr = pu[2 * i], qi = pu[2 * i + 1];
            float p0r = p[0], p0i = p[1], p1r = p1[0], p1i = p1[1];
            ar += p0r * vr - p0i * vi;
            ai += p0r * vi + p0i * vr;
            br += p1r * vr - p1i * vi;
            bi += p1r * vi + p1i * vr;
            qr += p0r * ur + p0i * ui;
            qi += p0r * ui - p0i * ur;
            qr += p1r * vr1 + p1i * vi1;
            qi += p1r * vi1 - p1i * vr1;
            pu[2 * i] = qr;
            pu[2 * i + 1] = qi;
        }
        p = p1;
        pu[2 * j] = ar;
        pu[2 * j + 1] = ai;
        pu[2 * j + 2] = br;
        pu[2 * j + 3] = bi;
        /* den = 1 + u^H P u */
        den += ur * ar + ui * ai;
        den += vr1 * br + vi1 * bi;
    }
    if (j < nt) {
        /* the last row: its diagonal element alone */
        float ur = uf[2 * j], ui = uf[2 * j + 1];
        float ar = pu[2 * j], ai = pu[2 * j + 1];
        ar += p[0] * ur - p[1] * ui;
        ai += p[0] * ui + p[1] * ur;
        pu[2 * j] = ar;
        pu[2 * j + 1] = ai;
        den += ur * ar + ui * ai;
    }
    /* one division: 14 cycles each on the M33, 2 nt of them before */
    float er = crealf(e2), ei = cimagf(e2), rden = 1.0f / den;
    for (unsigned i = 0; i < nt; i++) {
        float kr = pu[2 * i] * rden, ki = pu[2 * i + 1] * rden;
        kv[2 * i] = kr;
        kv[2 * i + 1] = ki;
        w[2 * i] += kr * er + ki * ei;
        w[2 * i + 1] += ki * er - kr * ei;
    }
    /* P -= k (P u)^H. In float the two halves of P would drift apart, and
     * RLS goes wrong when P is no longer Hermitian: the upper half is
     * kept, and the diagonal is real. Two rows at a time again, for one
     * load of pu[j]. */
    float *q = P;
    unsigned i = 0;
    for (; i + 1 < nt; i += 2) {
        float *q1 = q + 2u * (nt - i);         /* P[i + 1][i + 1] */
        float kr = kv[2 * i], ki = kv[2 * i + 1];
        float lr = kv[2 * i + 2], li = kv[2 * i + 3];
        float sr = pu[2 * i + 2], si = pu[2 * i + 3];
        q[0] -= kr * pu[2 * i] + ki * pu[2 * i + 1];
        q[1] = 0.0f;
        q[2] -= kr * sr + ki * si;
        q[3] -= ki * sr - kr * si;
        q1[0] -= lr * sr + li * si;
        q1[1] = 0.0f;
        q += 4;
        q1 += 2;
        for (unsigned jj = i + 2; jj < nt; jj++, q += 2, q1 += 2) {
            float qr = pu[2 * jj], qi = pu[2 * jj + 1];
            q[0] -= kr * qr + ki * qi;
            q[1] -= ki * qr - kr * qi;
            q1[0] -= lr * qr + li * qi;
            q1[1] -= li * qr - lr * qi;
        }
        q = q1;
    }
    if (i < nt) {
        float kr = kv[2 * i], ki = kv[2 * i + 1];
        q[0] -= kr * pu[2 * i] + ki * pu[2 * i + 1];
        q[1] = 0.0f;
    }
}

/*
 * Demodulate the symbols d_next .. to - 1.
 *   known: symbols of l->tsym that the receiver knows (training); the
 *          others are decided. The pilots of the payload are always known.
 *   mu:    train the equaliser with NLMS with this step, or with RLS
 *          when it is 0.
 *   bps:   bits per symbol of the payload (0: header, pi/2-BPSK).
 *   last:  the last symbol of the burst (a pilot), for the payload.
 */
static void demod(struct lfe *l, size_t to, size_t known_to, float mu,
                  unsigned bps, unsigned pp, size_t last)
{
    struct lp_track *t = &l->tr;
    unsigned ff = l->ff, fb = l->fb, nt = lp_ntaps(l), c = ff / 2u;
    float sc = bps ? pam_scale(bps) * l->d_gain : 1.0f;
    float g = bps ? LP_LLR_GAIN / l->d_s2 : 0.0f;
    uint8_t *soft = l->csoft + l->c_nbits;

    const size_t zm = LP_Z_RING - 1u;
    for (size_t n = l->d_next; n < to; n++) {
        size_t k0 = (size_t)(2 * (long)n + l->z_off);
        z_fill(l, 2 * (long)n + (long)c + 1);
        /* regressor: z of the half symbols 2n + c .. 2n + c - ff + 1,
         * then the symbols n - 1 .. n - fb */
        fart_cf32_t u[LP_MAX_TAPS];
        const fart_cf32_t *z = l->z;
        size_t kc = k0 + c;
        /* v = w^H u, and the same with the half symbols one later
         * (vp) and one earlier (vm) for the timing error, in the parts of
         * conj(w_j) u_j (see rls_update()) */
        const float *wf = (const float *)t->w;
        float vr = 0.0f, vi = 0.0f, vpr = 0.0f, vpi = 0.0f;
        float vmr = 0.0f, vmi = 0.0f;
        for (unsigned j = 0; j < ff; j++) {
            float wr = wf[2 * j], wi = wf[2 * j + 1];
            fart_cf32_t z0 = z[(kc - j) & zm];
            fart_cf32_t z1 = z[(kc + 1u - j) & zm];
            fart_cf32_t z2 = z[(kc - 1u - j) & zm];
            u[j] = z0;
            vr += crealf(z0) * wr + cimagf(z0) * wi;
            vi += cimagf(z0) * wr - crealf(z0) * wi;
            vpr += crealf(z1) * wr + cimagf(z1) * wi;
            vpi += cimagf(z1) * wr - crealf(z1) * wi;
            vmr += crealf(z2) * wr + cimagf(z2) * wi;
            vmi += cimagf(z2) * wr - crealf(z2) * wi;
        }
        for (unsigned j = ff; j < ff + fb; j++) {
            u[j] = n > j - ff ? l->dec[(n - 1u - (j - ff)) & (LP_DEC_RING - 1u)]
                              : 0;
            float wr = wf[2 * j], wi = wf[2 * j + 1];
            vr += crealf(u[j]) * wr + cimagf(u[j]) * wi;
            vi += cimagf(u[j]) * wr - crealf(u[j]) * wi;
        }
        float cs, sn;
        lp_sincos(t->phi, &sn, &cs);
        fart_cf32_t rot = cs - I * sn;
        float rr = crealf(rot), ri = cimagf(rot);
        if (nt > ff + fb) {
            /* carrier tap: a constant in the frame of the symbols */
            unsigned j = ff + fb;
            float wr = wf[2 * j], wi = wf[2 * j + 1];
            u[j] = conjf(rot);
            vr += crealf(u[j]) * wr + cimagf(u[j]) * wi;
            vi += cimagf(u[j]) * wr - crealf(u[j]) * wi;
        }
        float yr = vr * rr - vi * ri, yi = vr * ri + vi * rr;
        fart_cf32_t y = cplx(yr, yi);

        bool pilot = false, known = n < known_to;
        fart_cf32_t a;
        if (bps) {
            size_t rel = n - LP_TRAIN_SYMS;
            pilot = (rel + 1u) % (pp + 1u) == 0 || n == last;
        }
        if (known) {
            a = l->tsym[n];
        } else if (pilot) {
            a = pilot_sym(&l->d_pilot_pn);
            known = true;
        } else if (bps) {
            a = slice(y, bps);
        } else {
            fart_cf32_t jn = lp_jpow[n & 3u];
            a = yr * crealf(jn) + yi * cimagf(jn) >= 0 ? jn : -jn;
        }
        fart_cf32_t e = a - y;
        if (pilot) {
            /* gain and noise follow the channel: the soft bits of the
             * next symbols use them (pilots have the power 1) */
            float gp = yr * crealf(a) + yi * cimagf(a);
            l->d_gain += LP_S2_BETA * (gp - l->d_gain);
            l->d_gain = l->d_gain < LP_GAIN_MIN ? LP_GAIN_MIN : l->d_gain;
            fart_cf32_t en = y - l->d_gain * a;
            float e2p = crealf(en) * crealf(en) + cimagf(en) * cimagf(en);
            l->d_s2 += LP_S2_BETA * (e2p - l->d_s2);
            if (l->d_s2 < 1e-3f)
                l->d_s2 = 1e-3f;
            g = LP_LLR_GAIN / l->d_s2;
            sc = pam_scale(bps) * l->d_gain;
        }

        /* soft bits: here, or in the demap stage at the next SOFT event */
        if (bps && !pilot) {
            uint8_t wb[8];
            for (unsigned j = 0; j < bps; j++)
                wb[j] = (uint8_t)pn9(&l->d_pn);
            if (l->dm_ops) {
                l->dy[l->c_nd] = y;
                l->dgain[l->c_nd] = l->d_gain;
                l->dnoise[l->c_nd] = l->d_s2;
                memcpy(l->dwhite + l->c_nd * bps, wb, bps);
                l->c_nd++;
            } else {
                soft = soft_axis(crealf(y), bps / 2u, sc, g, wb, soft);
                soft = soft_axis(cimagf(y), bps / 2u, sc, g, wb + bps / 2u,
                                 soft);
            }
        }
        if (n < LP_TRAIN_SYMS) {
            l->tsy[n] = y;
            l->tsphi[n] = t->phi;
        } else {
            /* payload: into the next SOFT event */
            if (l->c_n == 0)
                l->c_first = n;
            l->cy[l->c_n] = y;
            l->cphi[l->c_n] = t->phi;
            l->c_n++;
            l->c_nbits = (size_t)(soft - l->csoft);
            if (l->c_n == LFE_CHUNK) {
                soft_flush(l);
                soft = l->csoft;
            }
        }
        float ar = crealf(a), ai = cimagf(a);
        l->dec[n & (LP_DEC_RING - 1u)] = cplx(ar * rr + ai * ri, ai * rr - ar * ri);

        /* equaliser: e2 = desired - output, before the carrier loop */
        float er = crealf(e), ei = cimagf(e);
        fart_cf32_t e2 = cplx(er * rr + ei * ri, ei * rr - er * ri);
        if (mu == 0.0f) {
            rls_update(t, nt, u, e2);
        } else {
            float pw = 1e-3f;
            for (unsigned j = 0; j < nt; j++)
                pw += crealf(u[j]) * crealf(u[j]) + cimagf(u[j]) * cimagf(u[j]);
            fart_cf32_t st = (mu / pw) * conjf(e2);
            float sr = crealf(st), si = cimagf(st);
            float *w = (float *)t->w;
            for (unsigned j = 0; j < nt; j++) {
                float ur = crealf(u[j]), ui = cimagf(u[j]);
                w[2 * j] += sr * ur - si * ui;
                w[2 * j + 1] += sr * ui + si * ur;
            }
        }

        /* carrier and timing loops */
        float ep = yi * ar - yr * ai;
        float dr = vpr - vmr, di = vpi - vmi;
        float et = er * (dr * rr - di * ri) + ei * (dr * ri + di * rr);
        /* the decisions of the header (pass 2) have the gains of known
         * symbols, as pass 3 has them: pass 3 is then pass 2 up to the
         * first wrong decision of pass 2 (do_header()) */
        bool kg = known || !bps;
        float k1 = kg ? LP_PLL_K1_KNOWN : bps > 4 ? LP_PLL_K1_DDQ : LP_PLL_K1_DD;
        float k2 = kg ? LP_PLL_K2_KNOWN : bps > 4 ? LP_PLL_K2_DDQ : LP_PLL_K2_DD;
        t->phi += t->omega + k1 * ep;
        t->omega += k2 * ep;
        if (t->phi > (float)M_PI)
            t->phi -= 2.0f * (float)M_PI;
        else if (t->phi < -(float)M_PI)
            t->phi += 2.0f * (float)M_PI;
        t->tau += LP_TIM_K * ((float)l->spsq / (float)LP_Q) * et;
        if (t->tau > LP_TAU_MAX)
            t->tau = LP_TAU_MAX;
        else if (t->tau < -LP_TAU_MAX)
            t->tau = -LP_TAU_MAX;
    }
    l->d_next = to;
}

/* ------------------------------------------------------------------ */
/* State machine                                                       */

/* SYNC of a new burst. */
static void emit_sync(struct lfe *l)
{
    struct fart_fe_event ev;
    memset(&ev, 0, sizeof(ev));
    l->base.burst++;
    l->det_failed = false;
    l->h_train = false;
    l->h_cold = false;
    ev.type = FART_FE_EV_SYNC;
    ev.index = l->b_start;
    ev.u.sync.sub = l->b_sub;
    ev.u.sync.sub_steps = LP_Q;
    ev.u.sync.cfo = l->b_f;
    ev.u.sync.amp = l->b_amp;
    ev.u.sync.phase = l->b_theta;
    ev.u.sync.carrier_i = crealf(l->b_rho);
    ev.u.sync.carrier_q = cimagf(l->b_rho);
    fe_emit(&l->base, &ev, NULL, 0);
}

/* h: the header that failed (HEADER, LENGTH), or NULL. */
static void emit_drop(struct lfe *l, int reason, const uint8_t *h)
{
    struct fart_fe_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = FART_FE_EV_DROP;
    ev.index = l->b_start;
    ev.u.drop.reason = (uint8_t)reason;
    ev.u.drop.nerr = FART_FE_NERR_NONE;
    if (h) {
        ev.u.drop.train = l->h_why;
        ev.u.drop.nerr = l->h_nerr;
        ev.u.drop.row = l->h_row;
        ev.u.drop.row_src = l->h_src;
        memcpy(ev.u.drop.hdr, h, LP_HDR_BYTES);
    }
    fe_emit(&l->base, &ev, NULL, 0);
}

/* Add the power of the samples of the open burst that are in, up to
 * `upto`: the same sum, in the same order, as over the whole burst at its
 * end. Samples before the stream start (valid_from) do not count. */
static void pw_fill(struct lfe *l, fart_sample_t upto)
{
    if (upto > l->b_pw_end)
        upto = l->b_pw_end;
    for (; l->b_pw_next < upto; l->b_pw_next++) {
        if (l->b_pw_next < l->valid_from)
            continue;
        fart_cf32_t x = l->hist[l->b_pw_next & l->hist_mask];
        l->b_pw += crealf(x) * crealf(x) + cimagf(x) * cimagf(x);
        l->b_pw_n++;
    }
}

/*
 * The header in three passes of the equaliser with RLS: (1) trained on
 * the sync word, (2) on from there with the symbols of the header
 * decided, which the Viterbi decoder decodes, and (3) trained on the
 * header again from the state after the sync word, now that its symbols
 * are known. header_train() makes the passes 1 and 2 up to symbol `to`,
 * so that they run while the samples come in (header_progress()) and the
 * block in which the header is complete has only the decoder and pass 3
 * left. demod() goes on where it stopped, so the result is that of one
 * call with all samples in.
 *
 * Pass 2 has the loop gains of pass 3, so up to its first wrong decision
 * it computes what pass 3 would compute. header_train() saves the tracker
 * after the sync word and every LP_CP_STEP symbols of the header, and
 * hdr_finish() runs pass 3 only from the last checkpoint before the first
 * wrong decision, or not at all.
 *
 * With the warm start the passes start from the stored channel instead
 * of the centre tap and train with NLMS (warm_begin()); do_header() trains
 * cold as above when that header fails or fits worse than the stored one.
 */

/* Whether the taps of the equaliser fit a row of the stored channels. */
static bool chan_fits(const struct lfe *l)
{
    return l->warm_on && lp_ntaps(l) <= LP_CHAN_TAPS;
}

static void chan_clear(struct lfe *l)
{
    for (unsigned i = 0; i < LP_CHAN_ROWS; i++)
        l->chan[i].valid = false;
}

/* The row that may start the training of the open burst, in l->h_row and
 * l->h_src: FART_FE_TRAIN_WARM, or the reason why none (enum
 * fart_fe_train). Of the rows that are not too old, the one nearest to
 * the burst in carrier offset and level within LP_WARM_DF_HZ and
 * LP_WARM_DB; when none is within them, the nearest one gives the reason.
 * Once per burst, before its training begins. */
static LP_ONCE uint8_t chan_select(struct lfe *l)
{
    uint32_t rate = l->prof->sample_rate;
    uint8_t why = FART_FE_TRAIN_NOCHAN;
    float best = 0, near = 0, near_db = 0;
    unsigned row = 0;
    bool out = false;
    l->h_row = FART_FE_ROW_NONE;
    l->h_src = FART_FE_SRC_NONE;
    if (!chan_fits(l))
        return FART_FE_TRAIN_COLD;
    for (unsigned i = 0; i < LP_CHAN_ROWS; i++) {
        const struct lp_chan *c = &l->chan[i];
        if (!c->valid)
            continue;
        if (l->b_start < c->at ||
            l->b_start - c->at > (fart_sample_t)LP_WARM_AGE_S * rate) {
            why = FART_FE_TRAIN_AGE;
            continue;
        }
        float hz = fabsf(l->b_f - c->f) * (float)rate;
        float db = fabsf(20.0f * log10f(l->b_amp / c->amp));
        float d = hz / LP_CHAN_HZ + db / LP_CHAN_DB;
        if (hz <= LP_WARM_DF_HZ && db <= LP_WARM_DB) {
            if (!row || d < best) {
                row = i + 1u;
                best = d;
            }
        } else if (!out || d < near) {
            near = d;
            near_db = db;
            out = true;
        }
    }
    if (row) {
        l->h_row = (uint8_t)row;
        l->h_src = l->chan[row - 1u].src;
        return FART_FE_TRAIN_WARM;
    }
    if (!out)
        return why;
    return near_db > LP_WARM_DB ? FART_FE_TRAIN_LEVEL : FART_FE_TRAIN_CFO;
}

/* The row for the channel of a header trained cold: a free one, else the
 * one used least recently. */
static struct lp_chan *chan_new(struct lfe *l)
{
    struct lp_chan *c = &l->chan[0];
    for (unsigned i = 0; i < LP_CHAN_ROWS; i++) {
        if (!l->chan[i].valid) {
            c = &l->chan[i];
            break;
        }
        if (l->chan[i].used - c->used > UINT32_MAX / 2u)
            c = &l->chan[i];
    }
    l->base.st.chan_new++;
    if (c->valid)
        l->base.st.chan_replaced++;
    c->src = FART_FE_SRC_NONE;
    return c;
}

/*
 * After track_start(): the taps of the stored channel, and the carrier
 * phase from the first LP_WARM_ALIGN known symbols. The phase of the
 * detection (b_theta) and the stored taps leave a constant error. The
 * output of the forward taps before the carrier loop, v, is the known
 * symbol a minus the feedback part times exp(j phi), so the least squares
 * phase is arg(sum v conj(a)). Only the phase: the taps keep their gain,
 * which is that of the least mean square error and below 1 at a low SNR;
 * scaling them to the gain 1 would raise it from burst to burst.
 */
static void warm_begin(struct lfe *l)
{
    struct lp_track *t = &l->tr;
    unsigned nt = lp_ntaps(l), ff = l->ff, fb = l->fb, c = ff / 2u;
    const size_t zm = LP_Z_RING - 1u;
    memcpy(t->w, l->chan[l->h_row - 1u].w, nt * sizeof(t->w[0]));
    const float *w = (const float *)t->w;
    float sr = 0, si = 0;
    for (unsigned n = 0; n < LP_WARM_ALIGN; n++) {
        z_fill(l, 2 * (long)n + (long)c + 1);
        size_t kc = (size_t)(2 * (long)n + l->z_off) + c;
        float vr = 0, vi = 0;
        float ar = crealf(l->sync_sym[n]), ai = cimagf(l->sync_sym[n]);
        for (unsigned j = 0; j < ff; j++) {
            fart_cf32_t z = l->z[(kc - j) & zm];
            vr += w[2 * j] * crealf(z) + w[2 * j + 1] * cimagf(z);
            vi += w[2 * j] * cimagf(z) - w[2 * j + 1] * crealf(z);
        }
        for (unsigned j = 0; j < fb + (nt > ff + fb ? 1u : 0u); j++) {
            /* the feedback taps on the known symbols before, and the
             * carrier tap on the constant 1 */
            unsigned k = ff + j;
            float dr = 1.0f, di = 0.0f;
            if (j < fb) {
                if (j >= n)
                    continue;
                dr = crealf(l->sync_sym[n - 1u - j]);
                di = cimagf(l->sync_sym[n - 1u - j]);
            }
            ar -= w[2 * k] * dr + w[2 * k + 1] * di;
            ai -= w[2 * k] * di - w[2 * k + 1] * dr;
        }
        sr += vr * ar + vi * ai;
        si += vi * ar - vr * ai;
    }
    if (sr != 0.0f || si != 0.0f)
        t->phi = atan2f(si, sr);
}

static void header_passes(struct lfe *l, size_t to)
{
    unsigned nt = lp_ntaps(l);
    if (!l->h_train) {
        /* a cold training again keeps the reason and the row of
         * do_header() */
        uint8_t why = l->h_cold ? l->h_why : chan_select(l);
        bool warm = why == FART_FE_TRAIN_WARM;
        /* the alignment needs the first known symbols */
        if (warm && to < LP_WARM_ALIGN)
            return;
        track_start(l);
        memcpy(l->tsym, l->sync_sym, sizeof(l->sync_sym));
        l->h_train = true;
        l->h_ncp = 0;
        l->h_nsoft = 0;
        l->h_pn = 0x1ff;
        fart_viterbi_begin(l->hdr_vit, FART_CONV_K9_R12, LP_HDR_BYTES);
        l->h_warm = warm;
        l->h_why = why;
        l->h_mu = warm ? LP_WARM_MU : 0.0f;
        if (warm) {
            l->chan[l->h_row - 1u].used = ++l->chan_tick;
            warm_begin(l);
            l->base.st.warm++;
        }
    }
    if (l->d_next < LP_SYNC_SYMS) {
        size_t a = to < LP_SYNC_SYMS ? to : LP_SYNC_SYMS;
        if (a > l->d_next)
            demod(l, a, LP_SYNC_SYMS, l->h_mu, 0, 0, 0);
        if (l->d_next < LP_SYNC_SYMS)
            return;
    }
    unsigned slots = track_slots(nt);
    for (;;) {
        size_t cp = LP_SYNC_SYMS + l->h_ncp * LP_CP_STEP;
        if (l->h_ncp < slots && l->d_next == cp) {
            track_save(l->h_cp + l->h_ncp * track_bytes(nt), &l->tr, nt);
            l->h_ncp++;
            continue;
        }
        if (to <= l->d_next)
            return;
        size_t end = l->h_ncp < slots && cp < to ? cp : to;
        demod(l, end, LP_SYNC_SYMS, l->h_mu, 0, 0, 0);
    }
}

/*
 * The soft bits of the header symbols that pass 2 has decided since the
 * last call, and the steps of the Viterbi decoder that they complete, so
 * that the block in which the header is complete has only the last steps
 * and the trace back left. The soft bits and the decoded bytes are those
 * of one decoder call after pass 2.
 */
static void hdr_feed(struct lfe *l)
{
    if (!l->h_train || l->d_next <= LP_SYNC_SYMS + l->h_nsoft)
        return;
    size_t end = l->d_next < LP_TRAIN_SYMS ? l->d_next : LP_TRAIN_SYMS;
    unsigned i = l->h_nsoft;
    uint16_t pn = l->h_pn;
    for (; LP_SYNC_SYMS + i < end; i++) {
        unsigned n = LP_SYNC_SYMS + i;
        float x = crealf(l->tsy[n] * conjf(lp_jpow[n & 3u]));
        float v = 127.5f + 127.5f * LP_SOFT_GAIN_HDR * x;
        if (pn9(&pn))
            v = 255.0f - v;
        l->h_soft[i] = v < 0 ? 0 : v > 255.0f ? 255 : (uint8_t)v;
    }
    l->h_nsoft = i;
    l->h_pn = pn;
    fart_viterbi_feed(l->hdr_vit, l->h_soft, i);
}

/* The passes 1 and 2 up to symbol `to`, and the decoder as far as they
 * decided the header. */
static void header_train(struct lfe *l, size_t to)
{
    header_passes(l, to);
    hdr_feed(l);
}

/*
 * The passes 1 and 2 of the header over the symbols whose samples are in,
 * at most LFE_TRAIN_STEP of them. When the sync word is found, its 64
 * symbols are in. With pieces of 64 samples, as on the M33, the header
 * brings 21 symbols per piece on the 25 kHz profiles and 26 on the 110 kHz
 * ones, so the passes have caught up with the sync word after two or
 * three pieces, before the end of the header, and the step that finds the
 * sync word does not get all of it.
 */
static void header_progress(struct lfe *l)
{
    fart_sample_t first = demod_need(l, 0);
    if (l->wr < first)
        return;
    size_t n = (size_t)(((l->wr - first) * LP_Q) / l->spsq) + 1u;
    size_t done = l->h_train ? l->d_next : 0;
    if (n > done + LFE_TRAIN_STEP)
        n = done + LFE_TRAIN_STEP;
    if (n > LP_TRAIN_SYMS)
        n = LP_TRAIN_SYMS;
    while (n > 0 && demod_need(l, n - 1) > l->wr)
        n--;
    header_train(l, n);
}

/*
 * The header stage in three parts, so that a part can be replaced (for
 * example the soft bits by a network) and the C code keeps the rest:
 *
 *   hdr_soft()    the passes 1 and 2 and the 80 soft bits of the header
 *   hdr_decode()  the Viterbi decoder, the CRC, the count of the channel
 *                 errors, the profile, the code and the length
 *   hdr_finish()  pass 3 on the known header, the gain and the noise of
 *                 the equaliser output, the burst length and the events
 */
static const uint8_t *hdr_soft(struct lfe *l)
{
    header_train(l, LP_TRAIN_SYMS);
    return l->h_soft;
}

/* The header bytes h, the profile and the MPDU length of the burst from
 * the soft bits. Returns 0, or FART_FE_DROP_HEADER / FART_FE_DROP_LENGTH;
 * sets b_code and b_rv. */
static int hdr_decode(struct lfe *l, const uint8_t soft[LP_HDR_SYMS],
                      uint8_t h[LP_HDR_BYTES],
                      const struct fart_phy_profile **prof, size_t *len)
{
    /* the decoder has the soft bits of hdr_soft() up to the last steps */
    if (soft == l->h_soft && l->h_nsoft == LP_HDR_SYMS)
        fart_viterbi_end(l->hdr_vit, soft, h);
    else
        fart_viterbi_decode(l->hdr_vit, FART_CONV_K9_R12, soft, LP_HDR_BYTES, h);
    const struct fart_phy_profile *pr = NULL;
    /* as in cgmsk.c: a real header has few channel errors; counted for
     * every header, for the HEADER and DROP events */
    uint8_t he[LP_HDR_SYMS / 8];
    unsigned nerr = 0;
    fart_conv_encode(FART_CONV_K9_R12, h, LP_HDR_BYTES, he);
    for (unsigned i = 0; i < LP_HDR_SYMS; i++)
        nerr += ((he[i / 8] >> (7 - i % 8)) & 1u) != (soft[i] > 127 ? 1u : 0u);
    l->h_nerr = (uint8_t)nerr;
    bool ok = fart_hdr_crc8(h, 3, LP_HDR_CRC_INIT) == h[3] &&
              nerr <= LP_HDR_MAX_ERR;
    if (ok) {
        pr = lp_family_profile(l->prof, h[0]);
        *len = ((size_t)(h[1] & 0x1fu) << 8) | h[2];
        l->b_code = (h[1] & 0x80u) ? FART_PHY_CODE_LDPC : FART_PHY_CODE_CONV;
        /* RV bits: 0 for the convolutional code */
        l->b_rv = (h[1] >> 5) & 3u;
        if (!l->b_code && l->b_rv)
            ok = false;
        /* the LDPC bit on a profile that has no such code: not a header */
        if (!pr || (l->b_code && !fart_pfec_ldpc_rate(pr)))
            ok = false;
        /* no LDPC bit on a profile without a convolutional code */
        if (pr && !l->b_code && !fart_pfec_has_conv(pr))
            ok = false;
    }
    if (!ok)
        return FART_FE_DROP_HEADER;
    if (*len == 0 || *len > l->prof->max_frame_len)
        return FART_FE_DROP_LENGTH;
    *prof = pr;
    return 0;
}

/* Mean |error|^2 of the equaliser output over the header against its
 * known symbols. */
static LP_ONCE float hdr_mse(const struct lfe *l)
{
    float m = 0;
    for (unsigned n = LP_SYNC_SYMS; n < LP_TRAIN_SYMS; n++)
        m += cnorm(l->tsy[n] - l->tsym[n]);
    return m / (float)LP_HDR_SYMS;
}

static void hdr_finish(struct lfe *l, const uint8_t h[LP_HDR_BYTES],
                       const struct fart_phy_profile *pr, size_t len)
{
    memcpy(l->b_hdr, h, LP_HDR_BYTES);
    l->b_prof = pr;
    l->b_lin = fart_phy_linear_profile_get(pr->id);
    l->b_len = len;

    /* the header is known now: train on it again (pass 3) from the last
     * checkpoint before the first wrong decision of pass 2, which demod()
     * made from the same output (header_train()) */
    lp_hdr_syms(h, l->tsym + LP_SYNC_SYMS);
    size_t f = LP_SYNC_SYMS;
    for (; f < LP_TRAIN_SYMS; f++) {
        fart_cf32_t y = l->tsy[f], jn = lp_jpow[f & 3u];
        bool pos = crealf(y) * crealf(jn) + cimagf(y) * cimagf(jn) >= 0;
        /* the known symbol is +-j^n */
        bool kpos = crealf(l->tsym[f]) * crealf(jn) + cimagf(l->tsym[f]) * cimagf(jn) > 0;
        if (pos != kpos)
            break;
    }
    if (f < LP_TRAIN_SYMS) {
        unsigned nt = lp_ntaps(l);
        unsigned k = (unsigned)((f - LP_SYNC_SYMS) / LP_CP_STEP);
        if (k >= l->h_ncp)
            k = l->h_ncp - 1u;
        track_load(&l->tr, l->h_cp + k * track_bytes(nt), nt);
        l->d_next = LP_SYNC_SYMS + k * LP_CP_STEP;
        demod(l, LP_TRAIN_SYMS, LP_TRAIN_SYMS, l->h_mu, 0, 0, 0);
    }
    /* gain and noise of the equaliser output from the known header (its
     * symbols have the power 1) */
    float gs = 0, ns = 0;
    for (unsigned n = LP_SYNC_SYMS; n < LP_TRAIN_SYMS; n++)
        gs += crealf(l->tsy[n] * conjf(l->tsym[n]));
    gs /= LP_HDR_SYMS;
    l->d_gain = gs < LP_GAIN_MIN ? LP_GAIN_MIN : gs;
    for (unsigned n = LP_SYNC_SYMS; n < LP_TRAIN_SYMS; n++) {
        fart_cf32_t en = l->tsy[n] - l->d_gain * l->tsym[n];
        ns += crealf(en) * crealf(en) + cimagf(en) * cimagf(en);
    }
    l->d_s2 = ns / LP_HDR_SYMS;
    if (l->d_s2 < 1e-3f)
        l->d_s2 = 1e-3f;
    if (chan_fits(l)) {
        /* the channel of this header for the next bursts of its station:
         * into the row that started a warm training, which keeps its
         * station, else into a new row */
        struct lp_chan *c = l->h_warm ? &l->chan[l->h_row - 1u] : chan_new(l);
        memcpy(c->w, l->tr.w, lp_ntaps(l) * sizeof(c->w[0]));
        c->amp = l->b_amp;
        c->f = l->b_f;
        c->mse = hdr_mse(l);
        c->at = l->b_start;
        c->used = ++l->chan_tick;
        c->burst = l->base.burst;
        c->valid = true;
    }

    /* decode at the burst end: the equaliser taps that look past it get
     * zeros */
    size_t S = lp_burst_syms(l->b_code, pr, l->b_lin, len,
                             l->b_lin->pilot_period);
    l->busy_until = l->b_start + lp_burst_samples(l->m, l->spsq, S);
    l->b_need = demod_need(l, S - 1);
    if (l->b_need > l->busy_until)
        l->b_need = l->busy_until;
    l->d_pn = 0x1ff;
    l->d_pilot_pn = LP_PILOT_SEED;
    l->c_n = 0;
    l->c_nbits = 0;
    l->c_nd = 0;
    l->d_sent = 0;
    l->dm_ops = l->base.demap_ops;
    l->dm_ctx = l->base.demap_ctx;
    l->dm_failed = false;
    l->dm_stage = l->dm_c = 0;
    l->b_S = S;
    l->b_pw = 0;
    l->b_pw_n = 0;
    l->b_pw_next = l->b_start;
    l->b_pw_end = l->busy_until;
    pw_fill(l, l->wr);
    l->state = LP_PAYLOAD;

    /* the header and its symbols to the back end */
    struct fart_fe_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = FART_FE_EV_HEADER;
    ev.index = l->b_start;
    memcpy(ev.u.header.hdr, h, LP_HDR_BYTES);
    ev.u.header.profile = pr->id;
    ev.u.header.code = (uint8_t)l->b_code;
    ev.u.header.rv = (uint8_t)l->b_rv;
    ev.u.header.pilot_period = (uint8_t)l->b_lin->pilot_period;
    ev.u.header.len = (uint16_t)len;
    ev.u.header.nsym = (uint32_t)S;
    ev.u.header.nbits = (uint32_t)(lp_data_syms(l->b_code, pr, l->b_lin, len) *
                                   l->b_lin->bits_per_symbol);
    ev.u.header.end = l->busy_until;
    ev.u.header.train = l->h_why;
    ev.u.header.nerr = l->h_nerr;
    ev.u.header.row = l->h_row;
    ev.u.header.row_src = l->h_src;
    ev.u.header.gain = l->d_gain;
    ev.u.header.noise = l->d_s2;
    fe_emit(&l->base, &ev, NULL, 0);
    memset(&ev, 0, sizeof(ev));
    ev.type = FART_FE_EV_SOFT;
    ev.index = l->b_start;
    ev.u.soft.first_sym = LP_SYNC_SYMS;
    ev.u.soft.nsym = LP_HDR_SYMS;
    uint8_t *o = l->cout;
    memcpy(o, l->tsy + LP_SYNC_SYMS, LP_HDR_SYMS * sizeof(fart_cf32_t));
    o += LP_HDR_SYMS * sizeof(fart_cf32_t);
    memcpy(o, l->tsphi + LP_SYNC_SYMS, LP_HDR_SYMS * sizeof(float));
    o += LP_HDR_SYMS * sizeof(float);
    fe_emit(&l->base, &ev, l->cout, (size_t)(o - l->cout));
}

static LP_ONCE void do_header(struct lfe *l)
{
    uint8_t h[LP_HDR_BYTES];
    const struct fart_phy_profile *pr = NULL;
    size_t len = 0;
    int drop;
    for (;;) {
        const uint8_t *soft = hdr_soft(l);
        drop = hdr_decode(l, soft, h, &pr, &len);
        if (!l->h_warm)
            break;
        /* the stored channel did not fit the header, or it fits it worse
         * than the stored burst (LP_WARM_MSE_RATIO): train cold over the
         * same samples, and store that channel in a new row. A failed
         * header may mean another sender, so the row that started it goes;
         * a worse one stays for its own station. */
        struct lp_chan *c = &l->chan[l->h_row - 1u];
        if (drop == FART_FE_DROP_HEADER) {
            l->base.st.warm_failed++;
            c->valid = false;
            l->h_why = FART_FE_TRAIN_FAILED;
        } else if (!drop) {
            /* the known header, as hdr_finish() takes it */
            float r = c->amp / l->b_amp, r2 = r * r < 1.0f ? 1.0f : r * r;
            lp_hdr_syms(h, l->tsym + LP_SYNC_SYMS);
            if (hdr_mse(l) <= c->mse * r2 * LP_WARM_MSE_RATIO)
                break;
            l->base.st.warm_worse++;
            l->h_why = FART_FE_TRAIN_WORSE;
        } else {
            break;
        }
        l->h_cold = true;
        l->h_train = false;
    }
    l->base.st.detected++;
    if (drop) {
        if (drop == FART_FE_DROP_HEADER)
            l->base.st.header_errors++;
        else
            l->base.st.too_long++;
        search_restart(l, l->b_peak + l->det_span);
        emit_drop(l, drop, h);
        return;
    }
    hdr_finish(l, h, pr, len);
}

/*
 * Demodulate the payload symbols whose samples are in, so that only the
 * last symbols and the decoder are left for the end of the burst.
 */
static void payload_progress(struct lfe *l)
{
    const struct fart_phy_linear_profile *lin = l->b_lin;
    size_t S = l->b_S;
    /* index after the last sample that symbol 0 needs */
    fart_sample_t first = demod_need(l, 0);
    if (l->wr <= first)
        return;
    size_t n = (size_t)(((l->wr - first) * LP_Q) / l->spsq);
    if (n > S - 1)
        n = S - 1;
    if (n < l->d_next + 32u)
        return;
    while (n > l->d_next && demod_need(l, n - 1) > l->wr)
        n--;
    demod(l, n, LP_TRAIN_SYMS, LP_NLMS_MU, lin->bits_per_symbol,
          lin->pilot_period, S - 1);
    soft_flush(l);
}

static void do_payload(struct lfe *l)
{
    const struct fart_phy_linear_profile *lin = l->b_lin;
    size_t S = l->b_S;
    demod(l, S, LP_TRAIN_SYMS, LP_NLMS_MU, lin->bits_per_symbol,
          lin->pilot_period, S - 1);
    pw_fill(l, l->wr);
    soft_flush(l);

    struct fart_fe_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = FART_FE_EV_END;
    ev.u.end.power = l->b_pw;
    ev.u.end.power_n = (uint32_t)l->b_pw_n;
    if (lp_cc(l)) {
        /* in units of the symbols; the back end scales it to the
         * modulator output of the sender */
        fart_cf32_t rho = lp_carrier(l);
        ev.u.end.carrier_valid = 1;
        ev.u.end.carrier_i = crealf(rho);
        ev.u.end.carrier_q = cimagf(rho);
    }
    ev.u.end.noise = l->d_s2;
    ev.u.end.gain = l->d_gain;
    ev.u.end.demap = !l->dm_ops || l->dm_stage == 0 ? FART_FE_DEMAP_C
                     : l->dm_c ? FART_FE_DEMAP_MIXED : FART_FE_DEMAP_STAGE;
    /* the frame of the back end ends here (fart_phy_rx_meta.end) */
    fart_sample_t start = l->b_start + (l->b_sub >= LP_Q / 2 ? 1 : 0);
    fart_sample_t end = start + lp_burst_samples(l->m, l->spsq, S);
    ev.index = end;
    if (end > l->busy_until)
        l->busy_until = end;
    /* the next burst cannot start before the last symbol of this one */
    search_restart(l, l->b_start + ((S + l->m) * l->spsq) / LP_Q);
    fe_emit(&l->base, &ev, NULL, 0);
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
static bool cap_gate(struct lfe *l, fart_sample_t end)
{
    const unsigned W = l->cap_win;
    if (l->cap_burst != l->b_start) {
        /* a new open burst: P0 from its sync word */
        if (l->wr < l->b_start + W || l->b_start < hist_oldest(l))
            return false;
        struct fart_fsum s = { 0.0f, 0.0f };
        for (fart_sample_t i = l->b_start; i < l->b_start + W; i++) {
            fart_cf32_t x = l->hist[i & l->hist_mask];
            fart_fsum_add(&s, crealf(x) * crealf(x) + cimagf(x) * cimagf(x));
        }
        l->cap_burst = l->b_start;
        l->cap_pos = l->b_start + W;
        l->cap_sum = s;
        l->cap_thr = fart_fsum_get(&s) *
                     (1.0f + 0.25f * l->cap_ratio * l->cap_ratio);
        l->cap_on = false;
    }
    if (l->cap_pos < hist_oldest(l) + W)
        l->cap_pos = hist_oldest(l) + W; /* cannot happen in the burst */
    for (; l->cap_pos < end; l->cap_pos++) {
        fart_cf32_t x = l->hist[l->cap_pos & l->hist_mask];
        fart_cf32_t y = l->hist[(l->cap_pos - W) & l->hist_mask];
        fart_fsum_add(&l->cap_sum, crealf(x) * crealf(x) + cimagf(x) * cimagf(x));
        fart_fsum_add(&l->cap_sum,
                      -(crealf(y) * crealf(y) + cimagf(y) * cimagf(y)));
        if (fart_fsum_get(&l->cap_sum) < l->cap_thr)
            continue;
        l->cap_last = l->cap_pos;
        if (!l->cap_on) {
            /* start the detector one window and its warm-up earlier */
            fart_sample_t from = l->cap_pos > W ? l->cap_pos - W : 0;
            size_t warm = det_warm(l);
            fart_sample_t begin = from > warm ? from - warm : 0;
            if (begin < hist_oldest(l))
                begin = hist_oldest(l);
            det_reset(l, from);
            l->proc = begin;
            l->cap_on = true;
        }
    }
    if (l->cap_on && l->cap_pos > l->cap_last + 2u * W) {
        /* quiet again: this call still runs the detector to `end` */
        l->cap_on = false;
        return true;
    }
    return l->cap_on;
}

/*
 * Capture (fart_phy_set_capture): the detector runs on during an open
 * burst (behind the power gate cap_gate()). A candidate that verifies,
 * starts more than det_span samples (about a symbol) after the open
 * burst and has a level of cap_ratio times the level of the open burst
 * or more replaces the open burst, which cannot decode under it anyway. Returns true if it did; the state is then LP_HEADER for the
 * new burst. A weaker candidate leaves the open burst as it was (verify()
 * writes only the b_* fields saved here). The search runs up to `end`:
 * the samples that are in, or the end of the open burst before it is
 * decoded (a sync word that ends inside the burst is not found by the
 * search after it, which starts again behind the burst).
 */
static bool capture(struct lfe *l, fart_sample_t end)
{
    if (l->cap_ratio <= 0 || !cap_gate(l, end))
        return false;
    while (det_run(l, end)) {
        fart_sample_t start = l->b_start, peak = l->b_peak;
        unsigned sub = l->b_sub;
        float f = l->b_f, theta = l->b_theta;
        float amp = l->b_amp;
        fart_cf32_t rho = l->b_rho;
        l->b_peak = l->cand_idx;
        l->cand_ext = false;
        if (verify(l) && l->b_start > start + l->det_span &&
            l->b_amp >= amp * l->cap_ratio) {
            l->base.st.captured++;
            l->b_need = demod_need(l, LP_TRAIN_SYMS - 1);
            l->state = LP_HEADER;
            if (l->b_need > l->busy_until)
                l->busy_until = l->b_need;
            emit_drop(l, FART_FE_DROP_CAPTURE, NULL);
            emit_sync(l);
            return true;
        }
        l->b_start = start;
        l->b_peak = peak;
        l->b_sub = sub;
        l->b_f = f;
        l->b_theta = theta;
        l->b_amp = amp;
        l->b_rho = rho;
    }
    return false;
}

/*
 * The det stage on the samples from l->proc to wr, in the pieces of the
 * history. Returns 1 with a candidate (cand_idx, cand_ext, cand_cfo*), 0
 * when all samples are used without one, -1 when the stage failed.
 */
static int det_stage(struct lfe *l)
{
    const struct fart_fe_stage_ops *ops = l->base.det_ops;
    size_t size = l->hist_mask + 1;
    while (l->proc < l->wr) {
        size_t o = l->proc & l->hist_mask;
        size_t n = l->wr - l->proc < size - o ? (size_t)(l->wr - l->proc)
                                                 : size - o;
        struct fart_fe_hit hit;
        memset(&hit, 0, sizeof(hit));
        int r = ops->det(l->base.det_ctx, l->hist + o, n, l->proc,
                         l->proc + n + l->block, &hit);
        if (r < 0 || (r > 0 && hit.used > n))
            return -1;
        if (r == 0) {
            l->proc += n;
            continue;
        }
        l->proc += hit.used;
        /* as the C detector: the peak is det_delay after the start, and
         * none before det_from */
        fart_sample_t peak = hit.start + (fart_sample_t)l->det_delay;
        if (peak < l->det_from)
            continue;
        l->cand_idx = peak;
        l->cand_ext = true;
        l->cand_cfo_valid = hit.cfo_valid;
        l->cand_cfo = hit.cfo;
        return 1;
    }
    return 0;
}

static void advance(struct lfe *l)
{
    for (;;) {
        switch (l->state) {
        case LP_SEARCH:
            if (l->base.det_ops && !l->det_failed) {
                int r = det_stage(l);
                if (r < 0) {
                    /* the C detector from here, until a burst */
                    l->det_failed = true;
                    search_restart(l, l->proc);
                    break;
                }
                if (r == 0)
                    return;
            } else {
                l->cand_ext = false;
                if (!det_run(l, l->wr))
                    return;
            }
            l->b_peak = l->cand_idx;
            if (!verify(l))
                break;
            l->b_need = demod_need(l, LP_TRAIN_SYMS - 1);
            l->state = LP_HEADER;
            l->busy_until = l->b_need;
            emit_sync(l);
            break;
        case LP_HEADER:
            if (l->wr < l->b_need) {
                if (capture(l, l->wr))
                    break;
                header_progress(l);
                return;
            }
            if (capture(l, l->b_need))
                break;
            do_header(l);
            break;
        case LP_PAYLOAD:
            pw_fill(l, l->wr);
            if (l->wr < l->b_need) {
                payload_progress(l);
                if (capture(l, l->wr))
                    break;
                return;
            }
            if (capture(l, l->b_need))
                break;
            do_payload(l);
            break;
        }
    }
}

static void lp_reset(struct lfe *l)
{
    bool open = l->state != LP_SEARCH;
    det_reset(l, 0);
    l->proc = l->wr;
    l->valid_from = l->wr;
    l->state = LP_SEARCH;
    l->busy_until = 0;
    l->base.st.gaps++;
    if (open)
        emit_drop(l, FART_FE_DROP_GAP, NULL);
}

static struct lfe *to_lfe(fart_fe_t *fe)
{
    return (struct lfe *)fe;
}

static void lfe_samples(fart_fe_t *fe, const fart_cf32_t *iq, size_t n,
                        fart_sample_t first_sample)
{
    struct lfe *l = to_lfe(fe);
    if (l->have_next && first_sample != l->wr) {
        l->wr = first_sample;
        lp_reset(l);
    } else if (!l->have_next) {
        l->wr = first_sample;
        l->proc = first_sample;
        l->valid_from = first_sample;
        l->det_from = first_sample;
    }
    l->have_next = true;
    size_t size = l->hist_mask + 1;
    const size_t piece = l->block;
    while (n > 0) {
        size_t m = n < piece ? n : piece;
        size_t o = l->wr & l->hist_mask;
        size_t a = size - o < m ? size - o : m;
        memcpy(l->hist + o, iq, a * sizeof(*iq));
        if (a < m)
            memcpy(l->hist, iq + a, (m - a) * sizeof(*iq));
        l->wr += m;
        iq += m;
        n -= m;
        advance(l);
    }
}

static void lfe_gap(fart_fe_t *fe)
{
    lp_reset(to_lfe(fe));
}

static bool lfe_busy(const fart_fe_t *fe)
{
    const struct lfe *l = (const struct lfe *)fe;
    if (l->state != LP_SEARCH)
        return true;
    return l->have_next && l->wr <= l->busy_until;
}

static int lfe_set_carrier_cancel(fart_fe_t *fe, bool on)
{
    struct lfe *l = to_lfe(fe);
    /* the carrier tap changes the taps: a header in training starts
     * again with them */
    if (l->cc_on != on) {
        l->h_train = false;
        chan_clear(l);
    }
    l->cc_on = on;
    return 0;
}

static int lfe_set_capture(fart_fe_t *fe, float margin_db)
{
    struct lfe *l = to_lfe(fe);
    l->cap_ratio = margin_db > 0 ? powf(10.0f, margin_db / 20.0f) : 0;
    l->cap_win = (unsigned)((LP_SYNC_SYMS * l->spsq) / LP_Q);
    l->cap_burst = (fart_sample_t)-1;
    return 0;
}

static int lfe_set_equaliser(fart_fe_t *fe, unsigned ff, unsigned fb)
{
    struct lfe *l = to_lfe(fe);
    if (ff < 1 || ff > LP_MAX_FF || (ff & 1u) == 0 || fb > LP_MAX_FB)
        return -1;
    /* an open burst keeps its sample demand: start the search again */
    if (ff != l->ff || fb != l->fb)
        chan_clear(l);
    l->ff = ff;
    l->fb = fb;
    if (l->have_next)
        lp_reset(l);
    return 0;
}

static int lfe_set_warm_start(fart_fe_t *fe, bool on)
{
    struct lfe *l = to_lfe(fe);
    /* an open burst keeps its training */
    l->warm_on = on && l->lin->symbol_rate <= LP_WARM_MAX_RATE;
    if (!l->warm_on)
        chan_clear(l);
    return 0;
}

static int lfe_chan_source(fart_fe_t *fe, uint32_t burst, uint16_t src)
{
    struct lfe *l = to_lfe(fe);
    struct lp_chan *c = NULL;
    for (unsigned i = 0; i < LP_CHAN_ROWS; i++)
        if (l->chan[i].valid && l->chan[i].burst == burst)
            c = &l->chan[i];
    if (!c)
        return 0;
    c->src = src;
    l->base.st.chan_tagged++;
    for (unsigned i = 0; i < LP_CHAN_ROWS; i++) {
        struct lp_chan *o = &l->chan[i];
        if (o != c && o->valid && o->src == src) {
            o->valid = false;
            l->base.st.chan_merged++;
        }
    }
    return 0;
}

static const struct fe_ops lfe_ops = {
    .samples = lfe_samples,
    .gap = lfe_gap,
    .busy = lfe_busy,
    .set_carrier_cancel = lfe_set_carrier_cancel,
    .set_capture = lfe_set_capture,
    .set_equaliser = lfe_set_equaliser,
    .set_warm_start = lfe_set_warm_start,
    .chan_source = lfe_chan_source,
};

/*
 * Detector constants from a clean burst: the peak value, its angle and
 * its delay from the burst start.
 */
static int calibrate(struct lfe *l)
{
    fart_cf32_t a[LP_SYNC_SYMS + 8];
    static const int8_t after[8] = { 1, 1, -1, 1, -1, -1, 1, -1 };
    memcpy(a, l->sync_sym, sizeof(l->sync_sym));
    for (unsigned i = 0; i < 8; i++)
        a[LP_SYNC_SYMS + i] = (float)after[i] * lp_jpow[(LP_SYNC_SYMS + i) & 3u];
    size_t S = LP_SYNC_SYMS + 8;
    size_t lead = det_warm(l) + 8, nb = lp_burst_samples(l->m, l->spsq, S), n = lead + nb;
    /* the burst in the history, which is not in use yet; it is cleared
     * again at the end */
    fart_cf32_t *buf = l->hist;
    if (n + l->det_mt > l->hist_mask + 1)
        return -1;
    lp_synth(&l->pulse, a, S, 0, 1.0f, 0, nb, buf + lead);
    /* a very low noise floor in front, so that psum is not zero */
    for (size_t i = 0; i < lead; i++)
        buf[i] = 1e-4f * ((i & 1) ? 1.0f : -1.0f) * (1.0f + I);
    det_reset(l, 0);
    l->det_thr2 = 1e30f; /* no hits */
    l->det_cal = true;
    float best = 0;
    size_t first = lead + ((l->m + LP_SYNC_SYMS - 4u) * l->spsq) / LP_Q;
    size_t last = lead + ((l->m + LP_SYNC_SYMS + 4u + LP_DET_SPAN) * l->spsq) / LP_Q;
    for (size_t i = 0; i < n; i++) {
        float x[2 * LP_DET_MAX_MT + 8] = { 0 };
        for (unsigned t = 0; t < l->det_mt; t++) {
            size_t j = i + t;
            fart_cf32_t v = j >= l->det_mt - 1 ? buf[j - (l->det_mt - 1)] : 0;
            x[2 * t] = crealf(v);
            x[2 * t + 1] = cimagf(v);
        }
        det_sample(l, x + 2 * (l->det_mt - 1), i, NULL);
        if (i >= first && i <= last && l->det_last_ratio > best) {
            best = l->det_last_ratio;
            l->det_delay = (long)i - (long)lead;
            l->det_arg0 = cargf(l->det_last_c);
        }
    }
    l->det_cal = false;
    memset(buf, 0, (n + l->det_mt) * sizeof(*buf));
    if (!(best > 0))
        return -1;
    l->det_thr2 = best * LP_DET_REL * LP_DET_REL;
    return 0;
}

/* Parameters of the front end of a profile, before its block exists:
 * all that its size depends on. */
struct lfe_params {
    const struct fart_phy_profile *prof;
    const struct fart_phy_linear_profile *lin;
    unsigned m, spsq, half, mt, mf_nv;
    unsigned det_r, det_p, det_nr, det_span;
    size_t pulse_n, block, max_syms, hist_mask, pwlen, nref;
    size_t rot_ring, rot_cap, rot_pre;
    size_t vnr, vns;           /* verify(): samples, segment sums */
};

static int lfe_params(const struct fart_fe_rx_config *cfg, struct lfe_params *q)
{
    memset(q, 0, sizeof(*q));
    const struct fart_phy_profile *pr =
        cfg ? fart_phy_profile_get(cfg->profile) : NULL;
    const struct fart_phy_linear_profile *lin =
        pr ? fart_phy_linear_profile_get(pr->id) : NULL;
    if (!pr || pr->framing != FART_PHY_FRAMING_LINEAR)
        return -1;
    if (!lin || lin->sps16 < 24 || lin->sps16 > 16u * LP_MAX_SPS || pr->m < 3 ||
        pr->m > LP_MAX_M || !(pr->bt > 0.0f && pr->bt <= 1.0f) ||
        (lin->bits_per_symbol != 2 && lin->bits_per_symbol != 4 &&
         lin->bits_per_symbol != 6 && lin->bits_per_symbol != 8) ||
        lin->pilot_period == 0)
        return -1;
    if (fart_conv_enc_bytes(FART_CONV_K9_R12, LP_HDR_BYTES) * 8u !=
        LP_HDR_SYMS)
        return -1;
    q->prof = pr;
    q->lin = lin;
    q->m = pr->m;
    q->spsq = lin->sps16 * (LP_Q / 16u);
    q->block = cfg->block ? cfg->block : FE_BLOCK_DEFAULT;
    unsigned spsq = q->spsq;
    /* detector lag: the fewest symbols (2, 4, 8 or 16) that are a whole
     * number of samples */
    q->det_r = 2;
    while ((q->det_r * spsq) % LP_Q != 0)
        q->det_r *= 2;
    q->det_p = q->det_r * spsq / LP_Q;
    q->det_nr = LP_SYNC_SYMS / q->det_r;
    q->det_span = (spsq + LP_Q - 1u) / LP_Q + 1u;
    if (q->det_r > LP_MAX_RES || q->det_p > LP_MAX_LAG)
        return -1;
    q->pulse_n = lp_pulse_len(q->m, spsq);
    q->half = (q->m * spsq + LP_Q - 1u) / LP_Q;
    q->mt = 2u * q->half + 2u;
    q->mf_nv = (2u * q->mt + 3u) / 4u;
    /* longest burst of any profile of this family */
    for (unsigned id = 1; id <= fart_phy_profile_count(); id++) {
        const struct fart_phy_profile *f = lp_family_profile(pr, id);
        if (!f)
            continue;
        const struct fart_phy_linear_profile *fl =
            fart_phy_linear_profile_get(f->id);
        /* with the convolutional and with the LDPC code (geom.h) */
        for (int code = 0; code < 2; code++) {
            size_t n = lp_burst_syms(code, f, fl, pr->max_frame_len,
                                     fl->pilot_period);
            if (n > q->max_syms)
                q->max_syms = n;
        }
    }
    if (q->max_syms == 0)
        return -1;
    size_t max_samples = lp_burst_samples(q->m, spsq, q->max_syms);
    q->pwlen = (LP_SYNC_SYMS * spsq) / LP_Q;
    q->nref = ((q->m + LP_SYNC_SYMS) * spsq) / LP_Q;
    q->vnr = q->nref + 2u * ((spsq + LP_Q - 1u) / LP_Q) + 2u;
    q->vns = q->nref / ((LP_SEG_SYMS * spsq + LP_Q / 2u) / LP_Q) + 1u;
    /* demodulator: samples before the burst for the first filter and
     * the first equaliser taps, half symbols before the first symbol */
    q->rot_pre = q->half + (LP_MAX_FF * spsq) / (2u * LP_Q) +
                 (unsigned)LP_TAU_MAX + 5u;
    q->rot_cap = q->rot_pre + max_samples + (LP_MAX_FF * spsq) / (2u * LP_Q) +
                 2u * q->half + 16u;
    /* the filter reads 2 mf_nv samples; the timing loop moves its start
     * back by up to a few samples */
    q->rot_ring = 64;
    while (q->rot_ring < 2u * q->mf_nv + 4u * (unsigned)LP_TAU_MAX + 32u)
        q->rot_ring <<= 1;
    /* The history: a piece of samples (block) and the samples behind it
     * that the stages read. The detector restarts up to its warm-up and
     * a sync word behind the end of a header or of a burst, the verify
     * step reads a sync word and its search span behind a hit, and the
     * demodulator starts at the burst start when the header is
     * complete. */
    {
        unsigned dh = (LP_DET_SPAN * spsq + LP_Q - 1u) / LP_Q;
        size_t warm = (LP_SYNC_SYMS * spsq) / LP_Q + (2u * dh + 2u) + 1u;
        size_t reach = q->rot_pre + q->nref + warm +
                       ((LP_TRAIN_SYMS + 4u * q->m + LP_MAX_FF + 64u) * spsq) /
                           LP_Q + 256u;
        size_t h = 1;
        while (h < q->block + reach)
            h <<= 1;
        q->hist_mask = h - 1;
    }
    return 0;
}

/* The front end and all its buffers in one block, also for counting (the
 * block of m is NULL, the result too). */
static struct lfe *lfe_layout(struct fe_mem *m, const struct lfe_params *q)
{
    struct lfe *l = fe_mem_take(m, sizeof(*l));
#define LFE_TAKE(ptr, type, count)                                        \
    do {                                                                  \
        void *q_ = fe_mem_take(m, (size_t)(count) * sizeof(type));        \
        if (l)                                                            \
            l->ptr = q_;                                                  \
    } while (0)
    LFE_TAKE(pulse.tab, float, q->pulse_n);
    LFE_TAKE(mf2, float, (size_t)LP_Q * 4u * q->mf_nv);
    LFE_TAKE(hist, fart_cf32_t, q->hist_mask + 1);
    for (unsigned a = 0; a < 2; a++)
        for (unsigned c = 0; c < 2; c++)
            LFE_TAKE(dring[a][c], float, 2u * q->det_nr * q->det_p);
    LFE_TAKE(pw, float, q->pwlen);
    LFE_TAKE(ref0, fart_cf32_t, q->nref);
    LFE_TAKE(rot, fart_cf32_t, 2u * q->rot_ring);
    LFE_TAKE(z, fart_cf32_t, LP_Z_RING);
    LFE_TAKE(dec, fart_cf32_t, LP_DEC_RING);
    LFE_TAKE(cy, fart_cf32_t, LFE_CHUNK);
    LFE_TAKE(cphi, float, LFE_CHUNK);
    LFE_TAKE(csoft, uint8_t, 8u * LFE_CHUNK);
    LFE_TAKE(cout, uint8_t, (sizeof(fart_cf32_t) + sizeof(float) + 8u) *
                                LFE_CHUNK);
    LFE_TAKE(dy, fart_cf32_t, LFE_CHUNK);
    LFE_TAKE(dgain, float, LFE_CHUNK);
    LFE_TAKE(dnoise, float, LFE_CHUNK);
    LFE_TAKE(dwhite, uint8_t, 8u * LFE_CHUNK);
    LFE_TAKE(vr, fart_cf32_t, q->vnr);
    LFE_TAKE(vr0, fart_cf32_t, q->vnr);
    LFE_TAKE(vref, fart_cf32_t, q->nref);
    LFE_TAKE(vs, fart_cf32_t, q->vns);
    LFE_TAKE(vcis, fart_cf32_t, (size_t)(LP_CFO_GRID + 1) * q->vns);
#undef LFE_TAKE
    size_t vn = fart_viterbi_mem_size(LP_HDR_BYTES);
    void *vm = fe_mem_take(m, vn);
    if (l)
        l->hdr_vit = vm ? fart_viterbi_init(vm, vn, LP_HDR_BYTES) : NULL;
    return l;
}

size_t lfe_mem_size(const struct fart_fe_rx_config *cfg)
{
    struct lfe_params q;
    struct fe_mem m;
    if (lfe_params(cfg, &q) != 0)
        return 0;
    fe_mem_start(&m, NULL, 0);
    lfe_layout(&m, &q);
    return fe_mem_size(&m);
}

fart_fe_t *lfe_init(void *mem, size_t size, const struct fart_fe_rx_config *cfg,
                    const struct fart_fe_sink *sink)
{
    struct lfe_params q;
    struct fe_mem mm;
    if (lfe_params(cfg, &q) != 0 || size < lfe_mem_size(cfg))
        return NULL;
    fe_mem_start(&mm, mem, size);
    struct lfe *l = lfe_layout(&mm, &q);
    if (!l || mm.short_ || !l->hdr_vit)
        return NULL;
    l->base.ops = &lfe_ops;
    if (sink)
        l->base.sink = *sink;
    l->base.framing = FART_PHY_FRAMING_LINEAR;
    l->prof = q.prof;
    l->lin = q.lin;
    l->m = q.m;
    l->spsq = q.spsq;
    l->block = q.block;
    l->cc_on = false;   /* fart_fe_set_carrier_cancel() */
    l->ff = LP_DEF_FF;
    l->fb = LP_DEF_FB;
    l->warm_on = q.lin->symbol_rate <= LP_WARM_MAX_RATE;
    l->det_r = q.det_r;
    l->det_p = q.det_p;
    l->det_nr = q.det_nr;
    l->det_span = q.det_span;
    l->pulse.m = q.m;
    l->pulse.spsq = q.spsq;
    l->pulse.a = q.prof->bt;
    l->pulse.n = q.pulse_n;
    l->half = q.half;
    l->mt = q.mt;
    l->mf_nv = q.mf_nv;
    l->hist_mask = q.hist_mask;
    l->pwlen = (unsigned)q.pwlen;
    l->nref = q.nref;
    l->rot_pre = (unsigned)q.rot_pre;
    l->rot_cap = q.rot_cap;
    l->rot_ring = q.rot_ring;
    l->vns = (unsigned)q.vns;
    l->z_off = (long)LP_MAX_FF + 2;
    unsigned spsq = l->spsq;
    build_tables(l);
    build_grid(l);

    lp_sync_syms(l->sync_sym);
    /* signs of the products s[n] conj(s[n - R]) = b[n] b[n - R] j^R. The
     * newest product of residue r is the one of symbol 63 - r; the
     * oldest element of each window has no product (weight 0). */
    {
        unsigned R = l->det_r, nr = l->det_nr;
        float c = (R & 3u) == 2u ? -1.0f : 1.0f;
        l->det_mask = (nr >= 32u ? 0xffffffffu : (1u << nr) - 1u) >> 1;
        l->det_sign_min = (int)(LP_DET_SIGN_REL * (float)(LP_SYNC_SYMS - R) + 0.5f);
        for (unsigned r = 0; r < R; r++) {
            /* age of symbol 63 - r in half samples, rounded */
            unsigned hs = (r * spsq + LP_Q / 4u) / (LP_Q / 2u);
            l->det_str[r] = hs & 1u;
            l->det_back[r] = hs / 2u;
            if (hs & 1u)
                l->det_two = true;
            for (unsigned j = 0; j < nr; j++) {
                int n = (int)LP_SYNC_SYMS - 1 - (int)r - (int)(R * (nr - 1u - j));
                float v = 0;
                if (n >= (int)R)
                    v = (lp_sync_bits[n] == lp_sync_bits[n - (int)R]) ? c : -c;
                l->det_pat[r][j] = v;
                if (v < 0)
                    l->det_bits[r] |= 1u << (nr - 1u - j);
            }
        }
    }
    lp_synth(&l->pulse, l->sync_sym, LP_SYNC_SYMS, 0, 1.0f, 0, l->nref, l->ref0);
    if (calibrate(l) != 0)
        return NULL;
    det_reset(l, 0);
    l->state = LP_SEARCH;
    memset(&l->base.st, 0, sizeof(l->base.st));
    return &l->base;
}
