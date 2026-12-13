/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Stage table of the receiver front end (fart_fe_set_stage()): a front
 * end alone, whose events go to the back end of a PHY of the same
 * profile (fart_phy_rx_event()), on a stream of bursts:
 *   - the C implementations are the default; a demap stage that runs the
 *     C demapper itself (fart_fe_demap_c()) gives the same frames and
 *     metadata bit for bit, and END names the stage;
 *   - a demap stage that fails, at once or after its first call, and a
 *     det stage that fails, give the frames of the C implementation bit
 *     for bit (the front end falls back to it);
 *   - a second demapper, the exact LLR (log-sum-exp over the
 *     constellation) in place of max-log, decodes the same bursts at a
 *     high Es/N0;
 *   - a det stage that knows the burst starts (but not the carrier
 *     offset) finds the same bursts;
 *   - the GMSK framing has no demap stage;
 *   - the back end counts the detections, header errors, long headers
 *     and captures of the front end from its events, also near the edge
 *     where headers fail.
 */
#include "phy_test_util.h"
#include "fart/fe.h"

struct flog {
    uint64_t hash;
    unsigned frames, ok;
    unsigned demap[3];
    uint64_t detected, header_errors;  /* of the front end */
};

static void log_cb(void *user, const uint8_t *frame, size_t len,
                   const struct fart_phy_rx_meta *m)
{
    struct flog *l = user;
    uint64_t h = l->hash ? l->hash : 1469598103934665603ull;
#define MIX(p, n)                                                       \
    for (size_t i_ = 0; i_ < (n); i_++)                                 \
        h = (h ^ ((const uint8_t *)(p))[i_]) * 1099511628211ull
    MIX(frame, len);
    MIX(&m->start, sizeof(m->start));
    MIX(&m->end, sizeof(m->end));
    MIX(&m->rssi_db, 4);
    MIX(&m->snr_db, 4);
    MIX(&m->evm_db, 4);
    MIX(&m->cfo_hz, 4);
    MIX(&m->crc_ok, 1);
    MIX(&m->carrier_i, 4);
    MIX(&m->carrier_q, 4);
    MIX(&m->ber, 4);
    MIX(&m->ber_post, 4);
#undef MIX
    l->hash = h;
    l->frames++;
    l->ok += m->crc_ok;
}

struct pair {
    fart_phy_t *be;
    struct flog *log;
};

static void to_be(void *user, const struct fart_fe_event *ev,
                  const void *data, size_t len)
{
    struct pair *p = user;
    if (ev->type == FART_FE_EV_END && ev->u.end.demap < 3)
        p->log->demap[ev->u.end.demap]++;
    fart_phy_rx_event(p->be, ev, data, len);
}

/* ---- demap stages ---- */
static unsigned dm_calls;

static int dm_copy(void *ctx, const struct fart_fe_demap_job *job,
                   fart_sample_t deadline)
{
    (void)ctx;
    (void)deadline;
    dm_calls++;
    fart_fe_demap_c(job);
    return 0;
}

static int dm_fail(void *ctx, const struct fart_fe_demap_job *job,
                   fart_sample_t deadline)
{
    (void)deadline;
    unsigned *after = ctx;
    if (dm_calls++ >= *after) {
        /* a late result: the front end must not use what was written */
        memset(job->soft, 0x55, job->n * job->bps);
        return -1;
    }
    fart_fe_demap_c(job);
    return 0;
}

/* Exact LLR of each bit: log-sum-exp over the levels of one axis. */
static int dm_exact(void *ctx, const struct fart_fe_demap_job *job,
                    fart_sample_t deadline)
{
    (void)ctx;
    (void)deadline;
    unsigned nb = job->bps / 2u, lv = 1u << nb;
    float sc0 = job->bps == 2 ? 0.70710678f : job->bps == 4 ? 0.31622776f
              : job->bps == 6 ? 0.15430335f : 0.07669650f;
    uint8_t *o = job->soft;
    dm_calls++;
    for (size_t i = 0; i < job->n; i++) {
        float sc = sc0 * job->gain[i], s2 = job->noise[i];
        for (unsigned ax = 0; ax < 2; ax++) {
            float x = ax ? cimagf(job->y[i]) : crealf(job->y[i]);
            for (unsigned j = 0; j < nb; j++) {
                unsigned mask = 1u << (nb - 1u - j);
                double p0 = 0, p1 = 0;
                for (unsigned v = 0; v < lv; v++) {
                    double e = x - sc * (float)(2 * (int)v - (int)lv + 1);
                    double pr = exp(-e * e / s2);
                    if ((v ^ (v >> 1)) & mask)
                        p1 += pr;
                    else
                        p0 += pr;
                }
                double L = log((p1 + 1e-300) / (p0 + 1e-300));
                float val = 127.5f + 6.0f * (float)L;
                if (job->white[i * job->bps + ax * nb + j])
                    val = 255.0f - val;
                *o++ = val < 0 ? 0 : val > 255.0f ? 255 : (uint8_t)val;
            }
        }
    }
    return 0;
}

/* ---- det stages ---- */
static int det_fail(void *ctx, const fart_cf32_t *iq, size_t n,
                    fart_sample_t first, fart_sample_t deadline,
                    struct fart_fe_hit *hit)
{
    (void)ctx; (void)iq; (void)n; (void)first; (void)deadline; (void)hit;
    return -1;
}

/* knows where the bursts start */
struct genie {
    const fart_sample_t *start;
    unsigned n, next;
    size_t need;     /* samples after the start that verify reads */
};

static int det_genie(void *ctx, const fart_cf32_t *iq, size_t n,
                     fart_sample_t first, fart_sample_t deadline,
                     struct fart_fe_hit *hit)
{
    (void)iq;
    (void)deadline;
    struct genie *g = ctx;
    while (g->next < g->n && g->start[g->next] + g->need <= first)
        g->next++;
    if (g->next == g->n)
        return 0;
    fart_sample_t s = g->start[g->next];
    if (s + g->need > first + n)
        return 0;
    hit->start = s;
    hit->cfo_valid = false;
    hit->used = (size_t)(s + g->need - first);
    g->next++;
    return 1;
}

static uint8_t fe_mem[1u << 20];

/* Bursts at Es/N0 es with a carrier offset of 200 Hz in noise; starts[]
 * gets their first samples. */
static size_t make(unsigned id, double es, unsigned nb, uint64_t seed,
                   fart_sample_t t0, fart_sample_t *starts, fart_cf32_t **out)
{
    struct fart_phy_config c = { .profile = id };
    fart_phy_t *tx = fart_phy_create(&c);
    const struct fart_phy_profile *pr = fart_phy_profile_get(id);
    uint64_t s = seed;
    size_t cap = 3000, pos = 2000;
    for (unsigned b = 0; b < nb; b++)
        cap += tx->ops->airtime(tx, 300) + 2500;
    fart_cf32_t *x = calloc(cap, sizeof(*x));
    for (unsigned b = 0; b < nb; b++) {
        uint8_t fr[300];
        size_t len = 20 + rng_range(&s, 0, 279);
        rng_bytes(&s, fr, len);
        size_t a = tx->ops->airtime(tx, len);
        tx->ops->modulate(tx, fr, len, x + pos, a);
        double ph = 6.28 * rng_unit(&s);
        apply_cfo(x + pos, a, 200.0, pr->sample_rate, &ph);
        starts[b] = t0 + pos;
        pos += a + 500 + rng_range(&s, 0, 1500);
    }
    add_awgn(&s, x, cap, fart_phy_profile_symbol_energy(id) /
                             pow(10.0, es / 10.0));
    tx->ops->destroy(tx);
    *out = x;
    return cap;
}

/* The stream through a front end with the stages, events to a PHY. */
static void run(unsigned id, const fart_cf32_t *x, size_t n, fart_sample_t t0,
                const struct fart_fe_stage_ops *det, void *det_ctx,
                const struct fart_fe_stage_ops *dm, void *dm_ctx,
                struct flog *log)
{
    struct fart_phy_config pc = { .profile = id, .rx_cb = log_cb,
                                  .rx_user = log };
    memset(log, 0, sizeof(*log));
    struct pair pp = { fart_phy_create(&pc), log };
    struct fart_fe_rx_config c = { .profile = id };
    struct fart_fe_sink sink = { to_be, &pp };
    size_t sz = fart_fe_mem_size(&c);
    fart_fe_t *fe = fart_fe_init(fe_mem, sz, &c, &sink);
    CHECK(fe != NULL && sz <= sizeof(fe_mem), "front end of profile %u", id);
    if (det)
        CHECK(fart_fe_set_stage(fe, FART_FE_STAGE_DET, det, det_ctx) == 0,
              "det stage");
    if (dm)
        CHECK(fart_fe_set_stage(fe, FART_FE_STAGE_DEMAP, dm, dm_ctx) == 0,
              "demap stage");
    for (size_t o = 0; o < n; o += 3000)
        fart_fe_samples(fe, x + o, n - o < 3000 ? n - o : 3000, t0 + o);
    /* the back end counts the headers from the events as the front end
     * does (fartd with linht-m33) */
    struct fart_fe_stats fs;
    struct fart_phy_stats bs;
    fart_fe_get_stats(fe, &fs);
    fart_phy_get_stats(pp.be, &bs);
    CHECK(bs.detected == fs.detected && bs.header_errors == fs.header_errors &&
          bs.too_long == fs.too_long && bs.captured == fs.captured,
          "p%u: back end counts %llu/%llu/%llu/%llu, front end %llu/%llu/%llu/%llu", id,
          (unsigned long long)bs.detected, (unsigned long long)bs.header_errors,
          (unsigned long long)bs.too_long, (unsigned long long)bs.captured,
          (unsigned long long)fs.detected, (unsigned long long)fs.header_errors,
          (unsigned long long)fs.too_long, (unsigned long long)fs.captured);
    log->detected = fs.detected;
    log->header_errors = fs.header_errors;
    pp.be->ops->destroy(pp.be);
}

static void test_linear(unsigned id, double es)
{
    enum { NB = 12 };
    fart_sample_t starts[NB];
    fart_cf32_t *x;
    const fart_sample_t t0 = 5000;
    size_t n = make(id, es, NB, id * 7, t0, starts, &x);
    struct flog ref, l;
    run(id, x, n, t0, NULL, NULL, NULL, NULL, &ref);
    CHECK(ref.ok == NB, "p%u: %u of %u bursts decode", id, ref.ok, NB);
    CHECK(ref.demap[FART_FE_DEMAP_C] == ref.frames, "p%u: C demapper", id);

    static const struct fart_fe_stage_ops copy = { .demap = dm_copy };
    dm_calls = 0;
    run(id, x, n, t0, NULL, NULL, &copy, NULL, &l);
    CHECK(l.hash == ref.hash && l.frames == ref.frames,
          "p%u: copy of max-log differs", id);
    CHECK(dm_calls >= NB && l.demap[FART_FE_DEMAP_STAGE] == l.frames,
          "p%u: the stage was not used (%u calls)", id, dm_calls);

    static const struct fart_fe_stage_ops fail = { .demap = dm_fail };
    unsigned after = 0;
    dm_calls = 0;
    run(id, x, n, t0, NULL, NULL, &fail, &after, &l);
    CHECK(l.hash == ref.hash, "p%u: failing demap stage differs", id);
    CHECK(l.demap[FART_FE_DEMAP_C] == l.frames, "p%u: END after a failure",
          id);
    after = 1;
    dm_calls = 0;
    run(id, x, n, t0, NULL, NULL, &fail, &after, &l);
    CHECK(l.hash == ref.hash, "p%u: demap stage failing later differs", id);

    static const struct fart_fe_stage_ops exact = { .demap = dm_exact };
    run(id, x, n, t0, NULL, NULL, &exact, NULL, &l);
    CHECK(l.ok == ref.ok, "p%u: exact LLR decodes %u, max-log %u", id, l.ok,
          ref.ok);
    CHECK(l.demap[FART_FE_DEMAP_STAGE] == l.frames, "p%u: exact LLR used", id);

    static const struct fart_fe_stage_ops dfail = { .det = det_fail };
    run(id, x, n, t0, &dfail, NULL, NULL, NULL, &l);
    CHECK(l.hash == ref.hash, "p%u: failing det stage differs", id);

    struct genie g = { starts, NB, 0, 800 };
    static const struct fart_fe_stage_ops genie = { .det = det_genie };
    run(id, x, n, t0, &genie, &g, NULL, NULL, &l);
    CHECK(l.ok == NB, "p%u: det stage finds %u of %u", id, l.ok, NB);
    printf("p%u: %u frames; demap copy, failing, exact LLR (%u ok); det "
           "failing, genie (%u ok)\n", id, ref.frames, ref.ok, l.ok);
    free(x);
}

static void test_gmsk(void)
{
    enum { NB = 12 };
    fart_sample_t starts[NB];
    fart_cf32_t *x;
    const fart_sample_t t0 = 0;
    size_t n = make(1, 15.0, NB, 3, t0, starts, &x);
    struct flog ref, l;
    run(1, x, n, t0, NULL, NULL, NULL, NULL, &ref);
    CHECK(ref.ok == NB, "p1: %u of %u bursts decode", ref.ok, NB);
    static const struct fart_fe_stage_ops dfail = { .det = det_fail };
    run(1, x, n, t0, &dfail, NULL, NULL, NULL, &l);
    CHECK(l.hash == ref.hash, "p1: failing det stage differs");
    struct genie g = { starts, NB, 0, 400 };
    static const struct fart_fe_stage_ops genie = { .det = det_genie };
    run(1, x, n, t0, &genie, &g, NULL, NULL, &l);
    CHECK(l.ok == NB, "p1: det stage finds %u of %u", l.ok, NB);

    struct fart_fe_rx_config c = { .profile = 1 };
    fart_fe_t *fe = fart_fe_init(fe_mem, fart_fe_mem_size(&c), &c, NULL);
    static const struct fart_fe_stage_ops copy = { .demap = dm_copy };
    CHECK(fe && fart_fe_set_stage(fe, FART_FE_STAGE_DEMAP, &copy, NULL) == -1,
          "p1 has no demap stage");
    printf("p1: %u frames; det failing, genie (%u ok)\n", ref.frames, l.ok);
    free(x);
}

/* Bursts near the edge, where headers fail: the back end alone counts
 * the detections and the header errors of the front end (run()). */
static void test_counts(unsigned id, double es)
{
    enum { NB = 40 };
    fart_sample_t starts[NB];
    fart_cf32_t *x;
    size_t n = make(id, es, NB, 11, 0, starts, &x);
    struct flog l;
    run(id, x, n, 0, NULL, NULL, NULL, NULL, &l);
    CHECK(l.detected > 0 && l.header_errors > 0,
          "p%u at %.1f dB: %llu headers, %llu header errors", id, es,
          (unsigned long long)l.detected, (unsigned long long)l.header_errors);
    printf("p%u at %.1f dB: %llu headers, %llu header errors, %u frames ok\n", id, es,
           (unsigned long long)l.detected, (unsigned long long)l.header_errors, l.ok);
    free(x);
}

int main(void)
{
    test_counts(3, -1.5);
    test_counts(1, -1.5);
    test_linear(3, 25.0);
    test_linear(9, 25.0);
    test_gmsk();
    if (test_failures)
        fprintf(stderr, "%d failures\n", test_failures);
    else
        printf("fe_stage: ok\n");
    return test_failures ? 1 : 0;
}
