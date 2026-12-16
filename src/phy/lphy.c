/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * FART linear burst PHY: QPSK, 16QAM, 64QAM and 256QAM with a root
 * raised cosine pulse (profiles with the framing
 * FART_PHY_FRAMING_LINEAR).
 *
 * Burst on air, in symbols:
 *
 *   sync     LP_SYNC_SYMS   fixed word, pi/2-BPSK; detection, timing,
 *                           CFO, phase, amplitude, equaliser training
 *   header   LP_HDR_SYMS    profile id (8 bits), code bit, redundancy
 *                           version (2 bits), MPDU length (13 bits),
 *                           CRC-8; pi/2-BPSK, convolutional
 *                           code r = 1/2, K = 9. With the code bit the
 *                           payload has the LDPC code (pfec.h) in place
 *                           of the code of the profile.
 *   payload                 MPDU + CRC-32, FEC and interleaver of the
 *                           profile (payload.h), whitened with
 *                           PN9, Gray mapped to the constellation of the
 *                           profile. After every pilot_period data
 *                           symbols, and after the last data symbol,
 *                           there is one known pilot symbol.
 *
 * The pulse is a root raised cosine, cut at +-m symbols. The burst
 * starts with the first m symbols of the pulse of the first symbol and
 * ends with the last m symbols of the pulse of the last symbol: this is
 * the ramp up and the ramp down. The number of samples per symbol is a
 * multiple of 1/2 (2.5 at 100 kBd and 250 kS/s).
 *
 * All symbols have the mean power 1. The mean level of the burst is
 * tx_rms of the profile, so that the peaks stay below full scale.
 *
 * Receiver:
 *   1. Search, for every sample: a short matched filter (two filters if
 *      a symbol is not a whole number of samples: one for the sample
 *      instants and one for the instants between them), the product d of
 *      its output with the conjugate of the output two symbols earlier,
 *      and the correlation of the products with their known signs. A
 *      carrier offset only rotates the result, so there is no frequency
 *      search. As in cgmsk.c, the correlation runs first on the signs
 *      (XOR and bit count), and on the values only where the signs agree.
 *   2. Verify, only after a hit: correlation of the samples with the
 *      waveform of the sync word gives the start to a fraction of a
 *      sample, the CFO, the phase and the amplitude.
 *   3. Demodulate: the samples of the burst are rotated back by the CFO
 *      and scaled. The matched filter gives two values per symbol. An
 *      equaliser with forward taps half a symbol apart and decision
 *      feedback taps one symbol apart is trained on the sync word and
 *      on the header with RLS (the header twice: first with decisions,
 *      then, after it is decoded, with its known symbols), and follows
 *      the channel in the payload with NLMS. A second order loop on the
 *      known and the decided symbols follows the carrier phase, a first
 *      order loop the symbol timing. Max-log soft bits go to the payload
 *      decoder (pfec.h); they use the constellation times the gain of the
 *      equaliser output, which is below 1 because the equaliser
 *      minimises the mean square error, and the noise around it, both
 *      measured on the header and followed on the pilots. The payload is
 *      demodulated while its samples come in; the decoder runs at the end
 *      of the burst.
 *   4. Estimates: EVM of the equaliser output against the symbols of
 *      the decoded burst (against sync and header only, if the CRC
 *      fails), CFO from the phase of the same symbols.
 *
 * Steps 1 to 3 are the front end (fe/lfe.c, fart/fe.h), which keeps no
 * burst. This file is the transmitter and the back end: it takes the
 * events of the front end, keeps the equaliser output, the carrier phase
 * and the soft bits of the burst, and at END runs the decoder and the
 * estimates and calls rx_cb.
 *
 * With a worker (fart_phy_linear_set_rx_worker()) the decoder and the
 * estimates run where the worker wants, for example in a thread of its
 * own. END hands the buffers of the burst over to it, and a later
 * receive() calls rx_cb, so all callbacks stay in the thread of the
 * caller and keep their order. rx_busy() is true until the last burst is
 * delivered. This file has no thread and no lock: the worker has them.
 */
#include <complex.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "fart/fe.h"
#include "fart/frontend.h"
#include "fart/phy.h"
#include "phy_internal.h"
#include "payload.h"
#include "pfec.h"
#include "fe/fe_mem.h"
#include "fe/lburst.h"

struct lp_ring;

struct lphy {
    struct fart_phy base;
    struct fart_fe_stats fe_ev;  /* of a front end elsewhere (events) */
    const struct fart_phy_profile *prof;
    const struct fart_phy_linear_profile *lin;
    unsigned m;                /* pulse half length, symbols */
    unsigned spsq;             /* one symbol in 1/LP_Q sample */
    uint32_t fs;
    fart_phy_rx_cb rx_cb;
    void *rx_user;
    fart_phy_event_fn ev_fn;   /* fart_phy_set_event_tap() */
    void *ev_user;
    size_t cb_syms;            /* symbols of the burst in rx_cb, CRC ok */
    fart_fe_t *fe;             /* the front end, in the same block */
    fart_fe_mod_t *mod;        /* the modulator, in the same block */

    /* transmitter, decoder and estimates */
    struct lp_pulse pulse;
    fart_payload_t *pl_tx, *pl_rx;
    fart_cf32_t *sym;          /* symbols of one burst */
    uint8_t *enc;              /* encoded payload */
    size_t max_syms, max_enc;
    /* payload code (pfec.h): FART_PHY_CODE_* of the bursts that the
     * station sends; decoder */
    int code;
    fart_pfec_t *pfec;
    fart_pfec_t *pfec_tx;      /* encoder of the transmitter            */
    uint8_t *enc_rx;           /* encoded payload of a received burst   */
    uint8_t *msg;
    struct lp_ring *ring;      /* jobs of the worker, or NULL           */
    const struct lphy *cb_l;   /* the burst in rx_cb                    */

    /* the burst of the events of the front end */
    uint32_t b_burst;          /* its number */
    bool b_open;               /* its header came and no END yet */
    fart_sample_t b_start;     /* integer part of the burst start */
    unsigned b_sub;            /* fraction, 1/LP_Q sample */
    float b_f;                 /* CFO, cycles per sample */
    uint8_t b_hdr[LP_HDR_BYTES];
    const struct fart_phy_profile *b_prof;
    const struct fart_phy_linear_profile *b_lin;
    size_t b_len;              /* MPDU bytes */
    int b_code;                /* FART_PHY_CODE_* */
    unsigned b_rv;             /* redundancy version */
    size_t b_S;                /* symbols */
    fart_cf32_t *sy;           /* equaliser output of every symbol */
    float *sphi;               /* carrier phase of every symbol */
    uint8_t *soft;             /* soft bits of the payload */
    size_t soft_n;

    uint64_t crc_ok, crc_fail;
};

/*
 * Jobs of the receive worker. A job is a copy of the burst state of
 * struct lphy with buffers of its own, which END swaps with the filled
 * ones. The jobs are a ring: the caller fills at put and delivers at get,
 * and the worker decodes between them, in order.
 */
#define LP_JOBS 4u
struct lp_job {
    struct lphy l;
    struct fart_fe_end end;
    struct fart_phy_rx_meta meta;
    void *mem;
};
struct lp_ring {
    struct fart_phy_rx_worker w;
    unsigned put, get;         /* count up, the slot is the rest by LP_JOBS */
    struct lp_job job[LP_JOBS];
};

static struct lphy *to_lp(fart_phy_t *p)
{
    return (struct lphy *)p;
}

/* exp(j a) */
static inline fart_cf32_t cis(float a)
{
    return cosf(a) + I * sinf(a);
}

static size_t burst_samples(const struct lphy *l, size_t S)
{
    return lp_burst_samples(l->m, l->spsq, S);
}

/* ------------------------------------------------------------------ */
/* Transmitter                                                         */

/* Encode the payload of a burst with the header hdr to enc. Returns
 * the number of coded bits. */
static size_t encode(fart_pfec_t *pf, const struct fart_phy_profile *pr,
                     const uint8_t *hdr, const uint8_t *payload, size_t len,
                     fart_payload_t *pl, uint8_t *enc)
{
    /* the code of this burst is in its header */
    int code = (hdr[1] & 0x80u) ? FART_PHY_CODE_LDPC : FART_PHY_CODE_CONV;
    if (fart_pfec_is_ldpc(code, pr)) {
        fart_pfec_ldpc_encode(pf, pr, payload, len, (hdr[1] >> 5) & 3u, enc);
    } else {
        fart_payload_encode(pl, pr->fec, payload, len, enc);
    }
    return fart_coded_bits(code, pr, len);
}

/*
 * All symbols of a burst into l->sym (the reference of the estimates).
 * If payload is NULL, only sync and header. Returns the count.
 */
static size_t build_syms(struct lphy *l, const struct fart_phy_profile *pr,
                         const struct fart_phy_linear_profile *lin,
                         const uint8_t *hdr, const uint8_t *payload,
                         size_t len, fart_payload_t *pl)
{
    if (!payload)
        return lp_burst_symbols(l->sym, hdr, NULL, 0, 0, 0, 1);
    int code = (hdr[1] & 0x80u) ? FART_PHY_CODE_LDPC : FART_PHY_CODE_CONV;
    size_t nbits = encode(l->pfec, pr, hdr, payload, len, pl, l->enc_rx);
    return lp_burst_symbols(l->sym, hdr, l->enc_rx, nbits,
                            lp_data_syms(code, pr, lin, len),
                            lin->bits_per_symbol, lin->pilot_period);
}

static size_t lp_airtime(fart_phy_t *p, size_t len)
{
    struct lphy *l = to_lp(p);
    return burst_samples(l, lp_burst_syms(l->code, l->prof, l->lin, len,
                                          l->lin->pilot_period));
}

static int lp_get_info(fart_phy_t *p, struct fart_phy_info *info)
{
    struct lphy *l = to_lp(p);
    const struct fart_phy_profile *pr = l->prof;
    info->name = pr->name;
    info->phy_id = pr->id;
    info->symbol_rate = l->lin->symbol_rate;
    info->raw_bit_rate = (float)((uint64_t)LP_Q * pr->sample_rate *
                                 l->lin->bits_per_symbol) / (float)l->spsq;
    info->max_frame_len = pr->max_frame_len;
    info->occupied_bw_hz = pr->occupied_bw_hz;
    return 0;
}

static long lp_modulate(fart_phy_t *p, const uint8_t *frame, size_t len,
                        fart_cf32_t *out, size_t out_cap)
{
    struct lphy *l = to_lp(p);
    const struct fart_phy_profile *pr = l->prof;
    if (len == 0 || len > pr->max_frame_len || frame == NULL)
        return -1;
    size_t n = lp_airtime(p, len);
    if (out_cap < n)
        return -1;
    uint8_t hdr[LP_HDR_BYTES];
    lp_make_header(pr, len, l->code, fart_pfec_tx_rv(l->pfec), hdr);
    size_t nbits = encode(l->pfec_tx, pr, hdr, frame, len, l->pl_tx, l->enc);
    if (fart_fe_mod_begin(l->mod, hdr, l->enc, nbits) != (long)n)
        return -1;
    fart_fe_mod_pull(l->mod, out, n);
    return (long)n;
}

/* ------------------------------------------------------------------ */
/* Estimates                                                           */

static float lin_to_db_clamped(float x)
{
    if (!(x > 1e-12f))
        return -120.0f;
    return 10.0f * log10f(x);
}

/*
 * Fill meta from the symbols n0 .. n1 - 1: l->sym holds the symbols that
 * were sent, l->sy the equaliser output, l->sphi the carrier phase; e is
 * the END event of the front end.
 */
static void estimates(struct lphy *l, size_t n0, size_t n1,
                      const struct fart_fe_end *e,
                      struct fart_phy_rx_meta *meta)
{
    float err = 0, ref = 0;
    for (size_t n = n0; n < n1; n++) {
        fart_cf32_t d = l->sy[n] - l->sym[n];
        err += crealf(d) * crealf(d) + cimagf(d) * cimagf(d);
        ref += crealf(l->sym[n]) * crealf(l->sym[n]) +
               cimagf(l->sym[n]) * cimagf(l->sym[n]);
    }
    if (ref > 0) {
        float evm = err / ref;
        meta->evm_db = lin_to_db_clamped(evm);
        meta->snr_db = -meta->evm_db;
    }
    /* CFO: the phase of sy conj(sym) with the phase of the carrier loop
     * put back, at a lag of L symbols */
    size_t N = n1 - n0, L = N / 2 < 64 ? N / 2 : 64;
    float f = l->b_f;
    if (L >= 8) {
        fart_cf32_t zl = 0;
        for (size_t n = n0; n + L < n1; n++) {
            fart_cf32_t c0 = l->sy[n] * conjf(l->sym[n]);
            fart_cf32_t c1 = l->sy[n + L] * conjf(l->sym[n + L]);
            float dph = l->sphi[n + L] - l->sphi[n];
            zl += c1 * conjf(c0) * cis(dph);
        }
        /* cycles per symbol -> cycles per sample */
        f += cargf(zl) / (2.0f * (float)M_PI * (float)L) * (float)LP_Q /
             (float)l->spsq;
    }
    meta->cfo_hz = f * (float)l->fs;
    if (e->carrier_valid) {
        /* in units of the modulator output of the transmitter */
        fart_cf32_t rho = (e->carrier_i + I * e->carrier_q) * l->b_lin->tx_rms;
        meta->carrier_valid = true;
        meta->carrier_i = crealf(rho);
        meta->carrier_q = cimagf(rho);
    }
    meta->rssi_db = lin_to_db_clamped(e->power_n ? e->power / (float)e->power_n
                                                 : 0);
}

/* ------------------------------------------------------------------ */
/* Back end: the events of the front end                               */

/* Decode the payload of the burst in l and make the estimates. */
static void burst_decode(struct lphy *l, const struct fart_fe_end *e,
                         struct fart_phy_rx_meta *out)
{
    const struct fart_phy_profile *pr = l->b_prof;
    const struct fart_phy_linear_profile *lin = l->b_lin;
    size_t S = l->b_S;
    /* decoder of the profile and of the code in use, bit error rate
     * estimate, Chase combining (pfec.h) */
    struct fart_pfec_result fr;
    int valid = fart_pfec_decode(l->pfec, l->b_code, l->b_rv, pr, l->b_len, l->soft,
                                 1.0f / LP_LLR_GAIN,
                                 l->b_start + burst_samples(l, S), l->msg,
                                 &fr);

    struct fart_phy_rx_meta meta;
    memset(&meta, 0, sizeof(meta));
    meta.crc_ok = valid != 0;
    meta.phy_id = pr->id;
    meta.snr_db = NAN;
    meta.evm_db = NAN;
    meta.cfo_hz = NAN;
    meta.start = l->b_start + (l->b_sub >= LP_Q / 2 ? 1 : 0);
    meta.burst = l->b_burst;
    meta.end = meta.start + burst_samples(l, S);
    meta.ber_valid = !isnan(fr.ber);
    meta.ber = fr.ber;
    meta.ber_post = fr.ber_post;
    meta.harq = fr.harq;
    if (meta.crc_ok) {
        build_syms(l, pr, lin, l->b_hdr, l->msg, l->b_len, l->pl_rx);
        estimates(l, LP_SYNC_SYMS, S, e, &meta);
    } else {
        build_syms(l, pr, lin, l->b_hdr, NULL, 0, NULL);
        estimates(l, LP_SYNC_SYMS, LP_TRAIN_SYMS, e, &meta);
    }
    *out = meta;
}

/* Count the decoded burst in b and give it to rx_cb. */
static void burst_deliver(struct lphy *l, const struct lphy *b,
                          const struct fart_phy_rx_meta *meta)
{
    if (meta->crc_ok)
        l->crc_ok++;
    else
        l->crc_fail++;
    if (l->rx_cb) {
        l->cb_l = b;
        l->cb_syms = meta->crc_ok ? b->b_S : 0;
        l->rx_cb(l->rx_user, b->msg, b->b_len, meta);
        l->cb_syms = 0;
    }
}

void fart_phy_linear_rx_job(fart_phy_t *p, unsigned n)
{
    p = fart_phy_frontend_inner(p);
    struct lp_job *j = &to_lp(p)->ring->job[n % LP_JOBS];
    burst_decode(&j->l, &j->end, &j->meta);
}

/* Deliver the decoded bursts in order. Waits until at most left bursts
 * are in the ring (LP_JOBS: do not wait). */
static void ring_deliver(struct lphy *l, unsigned left)
{
    struct lp_ring *t = l->ring;
    if (t->get == t->put)
        return;
    unsigned need = t->put - t->get > left ? t->put - t->get - left : 0;
    unsigned done = t->w.done(t->w.ctx, t->get + need);
    while (t->get != done) {
        struct lp_job *j = &t->job[t->get % LP_JOBS];
        burst_deliver(l, &j->l, &j->meta);
        t->get++;
    }
}

#define LP_SWAP(T, a, b) do { T x_ = (a); (a) = (b); (b) = x_; } while (0)

/* END: the burst goes to the decoder. */
static void burst_end(struct lphy *l, const struct fart_fe_end *e)
{
    struct lp_ring *t = l->ring;
    if (!t) {
        struct fart_phy_rx_meta meta;
        burst_decode(l, e, &meta);
        burst_deliver(l, l, &meta);
        return;
    }
    ring_deliver(l, LP_JOBS - 1u);   /* a free slot */
    struct lp_job *j = &t->job[t->put % LP_JOBS];
    struct lphy *b = &j->l;
    b->b_burst = l->b_burst;
    b->b_start = l->b_start;
    b->b_sub = l->b_sub;
    b->b_f = l->b_f;
    memcpy(b->b_hdr, l->b_hdr, sizeof(b->b_hdr));
    b->b_prof = l->b_prof;
    b->b_lin = l->b_lin;
    b->b_len = l->b_len;
    b->b_code = l->b_code;
    b->b_rv = l->b_rv;
    b->b_S = l->b_S;
    LP_SWAP(fart_cf32_t *, b->sy, l->sy);
    LP_SWAP(float *, b->sphi, l->sphi);
    LP_SWAP(uint8_t *, b->soft, l->soft);
    j->end = *e;
    t->put++;
    t->w.post(t->w.ctx, t->put);
}

static void lp_event(void *user, const struct fart_fe_event *ev,
                     const void *data, size_t len)
{
    struct lphy *l = user;
    if (l->ev_fn && ev->type != FART_FE_EV_SOFT)
        l->ev_fn(l->ev_user, ev);
    switch (ev->type) {
    case FART_FE_EV_SYNC:
        l->b_burst = ev->burst;
        l->b_open = false;
        l->b_start = ev->index;
        l->b_sub = ev->u.sync.sub;
        l->b_f = ev->u.sync.cfo;
        break;
    case FART_FE_EV_HEADER: {
        const struct fart_fe_header *h = &ev->u.header;
        const struct fart_phy_profile *pr = lp_family_profile(l->prof,
                                                                   h->profile);
        l->b_open = false;
        if (ev->burst != l->b_burst || !pr || h->nsym > l->max_syms ||
            h->nbits > 8u * l->max_enc + 16u)
            break;
        memcpy(l->b_hdr, h->hdr, sizeof(l->b_hdr));
        l->b_prof = pr;
        l->b_lin = fart_phy_linear_profile_get(pr->id);
        l->b_len = h->len;
        l->b_code = h->code;
        l->b_rv = h->rv;
        l->b_S = h->nsym;
        l->soft_n = 0;
        l->b_open = true;
        break;
    }
    case FART_FE_EV_SOFT: {
        const struct fart_fe_soft *s = &ev->u.soft;
        const uint8_t *d = data;
        size_t need = (size_t)s->nsym * (sizeof(fart_cf32_t) + sizeof(float)) +
                      s->nbits;
        if (!l->b_open || ev->burst != l->b_burst || len < need ||
            (size_t)s->first_sym + s->nsym > l->b_S ||
            (size_t)s->first_bit + s->nbits > 8u * l->max_enc + 16u)
            break;
        memcpy(l->sy + s->first_sym, d, s->nsym * sizeof(fart_cf32_t));
        d += s->nsym * sizeof(fart_cf32_t);
        memcpy(l->sphi + s->first_sym, d, s->nsym * sizeof(float));
        d += s->nsym * sizeof(float);
        memcpy(l->soft + s->first_bit, d, s->nbits);
        l->soft_n = (size_t)s->first_bit + s->nbits;
        break;
    }
    case FART_FE_EV_END:
        if (l->b_open && ev->burst == l->b_burst) {
            l->b_open = false;
            burst_end(l, &ev->u.end);
        }
        break;
    case FART_FE_EV_DROP:
        l->b_open = false;
        break;
    }
}

/* ------------------------------------------------------------------ */
/* PHY                                                                 */

static int lp_receive(fart_phy_t *p, const fart_cf32_t *iq, size_t n,
                      fart_sample_t first_sample)
{
    struct lphy *l = to_lp(p);
    fart_fe_samples(l->fe, iq, n, first_sample);
    if (l->ring)
        ring_deliver(l, LP_JOBS);
    return 0;
}

static void lp_rx_gap(fart_phy_t *p)
{
    fart_fe_gap(to_lp(p)->fe);
}

static bool lp_rx_busy(fart_phy_t *p)
{
    struct lphy *l = to_lp(p);
    return fart_fe_busy(l->fe) || (l->ring && l->ring->get != l->ring->put);
}

static void ring_free(struct lp_ring *t)
{
    for (unsigned i = 0; i < LP_JOBS; i++)
        free(t->job[i].mem);
    free(t);
}

static void lp_destroy(fart_phy_t *p)
{
    struct lphy *l = to_lp(p);
    if (!l)
        return;
    if (l->ring) {
        /* the worker must not touch a job any more */
        if (l->ring->put != l->ring->get)
            (void)l->ring->w.done(l->ring->w.ctx, l->ring->put);
        l->ring->w.destroy(l->ring->w.ctx);
        ring_free(l->ring);
    }
    fart_payload_destroy(l->pl_tx);
    fart_payload_destroy(l->pl_rx);
    fart_pfec_destroy(l->pfec);
    fart_pfec_destroy(l->pfec_tx);
    /* the receiver is at the start of its block */
    free(l);
}

void fart_phy_lphy_get_stats(fart_phy_t *p, struct fart_phy_stats *st)
{
    struct lphy *l = to_lp(p);
    struct fart_fe_stats fs;
    fart_fe_get_stats(l->fe, &fs);
    fs.detected += l->fe_ev.detected;
    fs.header_errors += l->fe_ev.header_errors;
    fs.too_long += l->fe_ev.too_long;
    fs.captured += l->fe_ev.captured;
    memset(st, 0, sizeof(*st));
    st->detected = fs.detected;
    st->header_errors = fs.header_errors;
    st->too_long = fs.too_long;
    st->gaps = fs.gaps;
    st->captured = fs.captured;
    st->crc_ok = l->crc_ok;
    st->crc_fail = l->crc_fail;
}

static const struct fart_phy_ops lp_ops = {
    .get_info = lp_get_info,
    .airtime = lp_airtime,
    .modulate = lp_modulate,
    .receive = lp_receive,
    .rx_gap = lp_rx_gap,
    .rx_busy = lp_rx_busy,
    .destroy = lp_destroy,
};

bool fart_phy_is_lphy(const fart_phy_t *p)
{
    return p->ops == &lp_ops;
}

fart_pfec_t *fart_phy_lphy_pfec(fart_phy_t *p)
{
    return to_lp(p)->pfec;
}

int *fart_phy_lphy_code(fart_phy_t *p)
{
    return &to_lp(p)->code;
}

void fart_phy_lphy_set_event_tap(fart_phy_t *p, fart_phy_event_fn fn, void *user)
{
    struct lphy *l = to_lp(p);
    l->ev_fn = fn;
    l->ev_user = user;
}

void fart_phy_lphy_set_carrier_cancel(fart_phy_t *p, bool on)
{
    fart_fe_set_carrier_cancel(to_lp(p)->fe, on);
}

int fart_phy_lphy_set_capture(fart_phy_t *p, float margin_db)
{
    return fart_fe_set_capture(to_lp(p)->fe, margin_db);
}

size_t fart_phy_linear_rx_symbols(fart_phy_t *p, const fart_cf32_t **y,
                                  const fart_cf32_t **sent)
{
    if (!p || !fart_phy_is_lphy(p))
        return 0;
    struct lphy *l = to_lp(p);
    if (l->cb_syms <= LP_TRAIN_SYMS)
        return 0;
    *y = l->cb_l->sy + LP_TRAIN_SYMS;
    *sent = l->cb_l->sym + LP_TRAIN_SYMS;
    return l->cb_syms - LP_TRAIN_SYMS;
}

int fart_phy_linear_set_equaliser(fart_phy_t *p, unsigned ff, unsigned fb)
{
    if (!p || !fart_phy_is_lphy(p))
        return -1;
    return fart_fe_set_equaliser(to_lp(p)->fe, ff, fb);
}

int fart_phy_linear_set_warm_start(fart_phy_t *p, bool on)
{
    if (!p || !fart_phy_is_lphy(p))
        return -1;
    return fart_fe_set_warm_start(to_lp(p)->fe, on);
}

int fart_phy_linear_rx_source(fart_phy_t *p, uint32_t burst, uint16_t src)
{
    if (!p || !fart_phy_is_lphy(p))
        return -1;
    return fart_fe_chan_source(to_lp(p)->fe, burst, src);
}

/*
 * The back end, its buffers and the front end in one block, also for
 * counting (the block of m is NULL, the result too). p holds the
 * parameters; they are copied into the block.
 */
static struct lphy *lp_layout(struct fe_mem *m, const struct lphy *p,
                              const struct fart_fe_rx_config *fc)
{
    struct lphy *l = fe_mem_take(m, sizeof(*l));
    if (l)
        *l = *p;
#define LP_TAKE(field, count)                                            \
    do {                                                                 \
        void *q_ = fe_mem_take(m, (size_t)(count) * sizeof(*p->field));  \
        if (l)                                                           \
            l->field = q_;                                               \
    } while (0)
    LP_TAKE(pulse.tab, p->pulse.n);
    LP_TAKE(sym, p->max_syms + 16);
    LP_TAKE(enc, p->max_enc + 1);
    LP_TAKE(enc_rx, p->max_enc + 1);
    LP_TAKE(soft, p->max_enc * 8 + 16);
    LP_TAKE(msg, p->prof->max_frame_len + 8);
    LP_TAKE(sy, p->max_syms + 1);
    LP_TAKE(sphi, p->max_syms + 1);
#undef LP_TAKE
    size_t fn = fart_fe_mem_size(fc);
    void *fm = fe_mem_take(m, fn);
    struct fart_fe_mod_config mc = { .profile = p->prof->id };
    size_t mn = fart_fe_mod_mem_size(&mc);
    void *mm = fe_mem_take(m, mn);
    if (l) {
        struct fart_fe_sink sink = { lp_event, l };
        l->fe = fm ? fart_fe_init(fm, fn, fc, &sink) : NULL;
        l->mod = mm ? fart_fe_mod_init(mm, mn, &mc) : NULL;
    }
    return l;
}

fart_phy_t *fart_phy_lphy_create(const struct fart_phy_config *cfg,
                                 const struct fart_phy_profile *pr)
{
    const struct fart_phy_linear_profile *lin =
        fart_phy_linear_profile_get(pr->id);
    struct fart_fe_rx_config fc = { .profile = pr->id };
    if (!lin || fart_fe_mem_size(&fc) == 0)
        return NULL;
    /* the parameters first, then the block */
    struct lphy p;
    memset(&p, 0, sizeof(p));
    struct lphy *l = &p;
    l->base.ops = &lp_ops;
    l->prof = pr;
    l->lin = lin;
    l->m = pr->m;
    l->spsq = lin->sps16 * (LP_Q / 16u);
    l->fs = pr->sample_rate;
    l->rx_cb = cfg->rx_cb;
    l->code = fart_pfec_ldpc_rate(pr) ? pr->code : FART_PHY_CODE_CONV;
    l->rx_user = cfg->rx_user;
    l->pulse.m = l->m;
    l->pulse.spsq = l->spsq;
    l->pulse.a = pr->bt;
    l->pulse.n = lp_pulse_len(l->m, l->spsq);

    /* longest burst of any profile of this family */
    for (unsigned id = 1; id <= fart_phy_profile_count(); id++) {
        const struct fart_phy_profile *q = lp_family_profile(pr, id);
        if (!q)
            continue;
        const struct fart_phy_linear_profile *ql =
            fart_phy_linear_profile_get(q->id);
        /* with the convolutional and with the LDPC code (pfec.h) */
        for (int code = 0; code < 2; code++) {
            size_t s = lp_burst_syms(code, q, ql, pr->max_frame_len,
                                     ql->pilot_period);
            if (s > l->max_syms)
                l->max_syms = s;
            size_t e = fart_coded_bits(code, q, pr->max_frame_len) / 8u;
            if (e > l->max_enc)
                l->max_enc = e;
        }
    }
    if (l->max_syms == 0)
        return NULL;

    struct fe_mem mm;
    fe_mem_start(&mm, NULL, 0);
    lp_layout(&mm, &p, &fc);
    size_t size = fe_mem_size(&mm);
    void *mem = malloc(size);
    if (!mem)
        return NULL;
    fe_mem_start(&mm, mem, size);
    l = lp_layout(&mm, &p, &fc);
    if (!l->fe || !l->mod)
        goto fail;
    lp_pulse_build(&l->pulse);
    l->pl_tx = fart_payload_create(pr->max_frame_len);
    l->pl_rx = fart_payload_create(pr->max_frame_len);
    /* the soft bits of a burst fill whole symbols: up to 5 bits more */
    l->pfec = fart_pfec_create(pr->sample_rate, pr->max_frame_len,
                               l->max_enc * 8u + 8u);
    l->pfec_tx = fart_pfec_create(pr->sample_rate, pr->max_frame_len,
                                  l->max_enc * 8u + 8u);
    if (!l->pl_tx || !l->pl_rx || !l->pfec || !l->pfec_tx)
        goto fail;
    return &l->base;
fail:
    lp_destroy(&l->base);
    return NULL;
}

/* The buffers of a job in one block, also for counting. */
static void job_layout(struct fe_mem *m, const struct lphy *l, struct lphy *b)
{
    b->sym = fe_mem_take(m, (l->max_syms + 16) * sizeof(*b->sym));
    b->enc_rx = fe_mem_take(m, l->max_enc + 1);
    b->soft = fe_mem_take(m, l->max_enc * 8 + 16);
    b->msg = fe_mem_take(m, l->prof->max_frame_len + 8);
    b->sy = fe_mem_take(m, (l->max_syms + 1) * sizeof(*b->sy));
    b->sphi = fe_mem_take(m, (l->max_syms + 1) * sizeof(*b->sphi));
}

int fart_phy_linear_set_rx_worker(fart_phy_t *p,
                                  const struct fart_phy_rx_worker *w)
{
    if (!p || !w || !w->post || !w->done || !w->destroy)
        return -1;
    p = fart_phy_frontend_inner(p);
    if (!fart_phy_is_lphy(p))
        return -1;
    struct lphy *l = to_lp(p);
    if (l->ring)
        return -1;
    struct lp_ring *t = calloc(1, sizeof(*t));
    if (!t)
        return -1;
    for (unsigned i = 0; i < LP_JOBS; i++) {
        struct lp_job *j = &t->job[i];
        struct fe_mem m;
        j->l = *l;
        fe_mem_start(&m, NULL, 0);
        job_layout(&m, l, &j->l);
        size_t size = fe_mem_size(&m);
        j->mem = malloc(size);
        if (!j->mem)
            goto fail;
        fe_mem_start(&m, j->mem, size);
        job_layout(&m, l, &j->l);
    }
    t->w = *w;
    l->ring = t;
    return 0;
fail:
    ring_free(t);
    return -1;
}

void fart_phy_linear_rx_flush(fart_phy_t *p)
{
    p = fart_phy_frontend_inner(p);
    if (fart_phy_is_lphy(p) && to_lp(p)->ring)
        ring_deliver(to_lp(p), 0);
}

void fart_phy_lphy_event(fart_phy_t *p, const struct fart_fe_event *ev,
                         const void *data, size_t len)
{
    fart_phy_fe_count(&to_lp(p)->fe_ev, ev);
    lp_event(to_lp(p), ev, data, len);
}
