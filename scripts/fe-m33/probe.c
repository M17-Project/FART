/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The front end library as firmware on the Cortex-M33 would use it: every
 * function of fart/fe.h and fart/fe_proto.h is called once, so that the
 * link with --gc-sections keeps all of it. It is linked, never run;
 * scripts/fe-m33/build.sh reports the size of what it keeps.
 */
#include <string.h>

#include "fart/fe.h"
#include "fart/fe_proto.h"
#include "fart/rf.h"

static uint8_t rec[FART_FE_PROTO_RECORD];

static void sink(void *user, const struct fart_fe_event *ev, const void *data,
                 size_t len)
{
    (void)user;
    (void)data;
    fart_fe_proto_encode(ev, 0, (uint32_t)len, rec);
}

static void blocks(void *user, const fart_cf32_t *iq, bool blank)
{
    (void)iq;
    (void)blank;
    fart_fe_t *fe = user;
    fart_fe_samples(fe, iq, 64, 0);
}

/* memory of the front end of the firmware: the caller gives it */
extern uint8_t fe_mem[], cond_mem[], en_mem[], txc_mem[], mod_mem[];
extern volatile int32_t txraw[];
extern volatile size_t fe_size;
extern volatile uint32_t profile;
extern volatile int32_t raw[];

static int demap(void *ctx, const struct fart_fe_demap_job *job,
                 fart_sample_t deadline)
{
    (void)ctx;
    (void)deadline;
    fart_fe_demap_c(job);
    return 0;
}

static int det(void *ctx, const fart_cf32_t *iq, size_t n, fart_sample_t first,
               fart_sample_t deadline, struct fart_fe_hit *hit)
{
    (void)ctx; (void)iq; (void)n; (void)first; (void)deadline; (void)hit;
    return 0;
}

int main(void)
{
    struct fart_fe_rx_config c = { .profile = profile, .block = 256 };
    struct fart_fe_sink s = { sink, NULL };
    static const struct fart_fe_stage_ops ops = { .demap = demap, .det = det };
    fe_size = fart_fe_mem_size(&c);
    fart_fe_t *fe = fart_fe_init(fe_mem, fe_size, &c, &s);
    if (!fe)
        return 1;
    fart_fe_set_carrier_cancel(fe, true);
    fart_fe_set_capture(fe, 3.0f);
    fart_fe_set_equaliser(fe, 7, 3);
    fart_fe_set_stage(fe, FART_FE_STAGE_DEMAP, &ops, NULL);
    fart_fe_set_stage(fe, FART_FE_STAGE_DET, &ops, NULL);

    struct fart_fe_cond_config cc = { .decim = 2, .fir_m = 10, .fir_as = 70.0f,
                                      .block_len = 64, .cal_blocks = 50,
                                      .dc_beta = 0.06f, .bad_dc = 0.5f };
    fart_fe_cond_t *cond = fart_fe_cond_init(cond_mem,
                                             fart_fe_cond_mem_size(&cc), &cc);
    if (!cond)
        return 1;
    fart_fe_cond_period(cond, (const int32_t *)raw, 128, false, true, blocks,
                        fe);
    fart_fe_cond_restart(cond);
    float di, dq;
    fart_fe_cond_dc(cond, &di, &dq);
    (void)fart_fe_cond_cal_bad(cond);
    (void)fart_fe_cond_broken(cond);
    fart_fe_energy_t *en = fart_fe_energy_init(en_mem,
                                               fart_fe_energy_mem_size(64), 64);
    if (!en)
        return 1;
    fart_fe_energy_reset(en);
    float pw = fart_fe_energy_process(en, (const fart_cf32_t *)raw, 64);
    struct fart_fe_txcond_config tc = { .interp = 2, .fir_m = 10,
                                        .fir_as = 70.0f, .max_in = 64,
                                        .level = 0.5f };
    fart_fe_txcond_t *txc = fart_fe_txcond_init(
        txc_mem, fart_fe_txcond_mem_size(&tc), &tc);
    if (!txc)
        return 1;
    /* the stages mod, txrf and txcond of the transmitter */
    struct fart_fe_mod_config mc = { .profile = profile };
    fart_fe_mod_t *mod = fart_fe_mod_init(mod_mem,
                                          fart_fe_mod_mem_size(&mc), &mc);
    if (!mod)
        return 1;
    if (fart_fe_mod_begin(mod, rec, rec + 4, 256) < 0)
        return 1;
    fart_fe_mod_pull(mod, (fart_cf32_t *)raw, 64);
    /* the stage txrf and the receiver corrections */
    static struct fart_rf_dpd dpd;
    static struct fart_rf_txdc txdc;
    static struct fart_rf_iqcomp iqc;
    static struct fart_rf_shift_stream sh;
    fart_cf32_t *x = (fart_cf32_t *)raw;
    fart_rf_shift_begin(&sh, 0.1f);
    fart_rf_shift_pull(&sh, x, 64);
    fart_rf_dpd_init(&dpd, 64, 1.2f, 1.0f);
    fart_rf_dpd_apply(&dpd, x, 64);
    fart_rf_txdc_apply(x, 64, fart_rf_txdc_get(&txdc, 3));
    fart_rf_iqcomp_init(&iqc, 1e5f);
    fart_rf_iqcomp_set(&iqc, 0.1f, 1.0f);
    fart_rf_iqcomp_learn(&iqc, x, 64);
    fart_rf_iqcomp_apply(&iqc, x, 64);
    pw += fart_rf_iqcomp_irr_db(&iqc);
    fart_fe_txcond_start(txc);
    fart_fe_txcond_run(txc, (const fart_cf32_t *)raw, 64, (int32_t *)txraw);
    fart_fe_txcond_end(txc, (int32_t *)txraw);
    fart_fe_gap(fe);
    (void)fart_fe_busy(fe);
    struct fart_fe_stats st;
    fart_fe_get_stats(fe, &st);
    struct fart_fe_event ev;
    uint32_t seq, len;
    /* the streams beside the events: block, settings, bursts */
    static struct fart_fe_proto_reader rd;
    static uint8_t data[4096];
    struct fart_fe_rec r;
    const uint8_t *p = rec;
    size_t n = sizeof(rec);
    memset(&r, 0, sizeof(r));
    r.type = FART_FE_REC_BLOCK;
    fart_fe_proto_put(&r, 1, rec);
    fart_fe_proto_reader_init(&rd, data, sizeof(data));
    int got = fart_fe_proto_read(&rd, &p, &n);
    if (got == 1 && rd.r.type == FART_FE_REC_SETTINGS)
        got += fart_fe_settings_apply(fe, &rd.r.u.settings);
    got += fart_fe_proto_get(rec, &r);
    return fart_fe_proto_decode(rec, &ev, &seq, &len) + (int)st.gaps +
           (int)(di + dq + pw) + got;
}
