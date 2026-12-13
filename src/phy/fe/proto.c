/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Wire format of the front end events: see fart/fe_proto.h. */
#include <string.h>

#include "fart/fe_proto.h"
#include "fart/phy.h"
#include "fart/radio.h"
#include "fe_internal.h"

#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "the data of the events are the bytes of a little-endian host"
#endif

static void put8(uint8_t *p, unsigned v) { p[0] = (uint8_t)v; }

static void put16(uint8_t *p, unsigned v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static void put64(uint8_t *p, uint64_t v)
{
    for (unsigned i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static void putf(uint8_t *p, float f)
{
    uint32_t v;
    memcpy(&v, &f, sizeof(v));
    put32(p, v);
}

static unsigned get16(const uint8_t *p)
{
    return (unsigned)p[0] | ((unsigned)p[1] << 8);
}

static uint32_t get32(const uint8_t *p)
{
    uint32_t v = 0;
    for (unsigned i = 0; i < 4; i++)
        v |= (uint32_t)p[i] << (8 * i);
    return v;
}

static uint64_t get64(const uint8_t *p)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; i++)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static float getf(const uint8_t *p)
{
    uint32_t v = get32(p);
    float f;
    memcpy(&f, &v, sizeof(f));
    return f;
}

void fart_fe_proto_encode(const struct fart_fe_event *ev, uint32_t seq,
                          uint32_t data_len, uint8_t rec[FART_FE_PROTO_RECORD])
{
    memset(rec, 0, FART_FE_PROTO_RECORD);
    put8(rec, FART_FE_PROTO_VERSION);
    put8(rec + 1, ev->type);
    put8(rec + 2, ev->framing);
    put32(rec + 4, data_len);
    put32(rec + 8, seq);
    put32(rec + 12, ev->burst);
    put64(rec + 16, ev->index);
    uint8_t *f = rec + 24;
    switch (ev->type) {
    case FART_FE_EV_SYNC:
        put32(f, ev->u.sync.sub);
        put32(f + 4, ev->u.sync.sub_steps);
        putf(f + 8, ev->u.sync.cfo);
        putf(f + 12, ev->u.sync.amp);
        putf(f + 16, ev->u.sync.phase);
        putf(f + 20, ev->u.sync.carrier_i);
        putf(f + 24, ev->u.sync.carrier_q);
        break;
    case FART_FE_EV_HEADER:
        memcpy(f, ev->u.header.hdr, 4);
        put8(f + 4, ev->u.header.profile);
        put8(f + 5, ev->u.header.code);
        put8(f + 6, ev->u.header.rv);
        put8(f + 7, ev->u.header.pilot_period);
        put16(f + 8, ev->u.header.len);
        put16(f + 10, ev->u.header.row_src);
        put32(f + 12, ev->u.header.nsym);
        put32(f + 16, ev->u.header.nbits);
        put64(f + 20, ev->u.header.end);
        put8(f + 28, ev->u.header.train);
        put8(f + 29, ev->u.header.nerr);
        put8(f + 30, ev->u.header.row);
        putf(f + 32, ev->u.header.gain);
        putf(f + 36, ev->u.header.noise);
        break;
    case FART_FE_EV_SOFT:
        put32(f, ev->u.soft.first_sym);
        put32(f + 4, ev->u.soft.nsym);
        put32(f + 8, ev->u.soft.first_bit);
        put32(f + 12, ev->u.soft.nbits);
        break;
    case FART_FE_EV_END:
        putf(f, ev->u.end.power);
        put32(f + 4, ev->u.end.power_n);
        put8(f + 8, ev->u.end.carrier_valid);
        put8(f + 9, ev->u.end.demap);
        putf(f + 12, ev->u.end.carrier_i);
        putf(f + 16, ev->u.end.carrier_q);
        putf(f + 20, ev->u.end.noise);
        putf(f + 24, ev->u.end.gain);
        break;
    case FART_FE_EV_DROP:
        put8(f, ev->u.drop.reason);
        put8(f + 1, ev->u.drop.train);
        put8(f + 2, ev->u.drop.nerr);
        put8(f + 3, ev->u.drop.row);
        memcpy(f + 4, ev->u.drop.hdr, 4);
        put16(f + 8, ev->u.drop.row_src);
        break;
    case FART_FE_EV_IQ:
        put32(f, ev->u.iq.n);
        break;
    default:
        break;
    }
}

int fart_fe_proto_decode(const uint8_t rec[FART_FE_PROTO_RECORD],
                         struct fart_fe_event *ev, uint32_t *seq,
                         uint32_t *data_len)
{
    if (rec[0] != FART_FE_PROTO_VERSION)
        return -1;
    memset(ev, 0, sizeof(*ev));
    ev->type = rec[1];
    ev->framing = rec[2];
    *data_len = get32(rec + 4);
    *seq = get32(rec + 8);
    ev->burst = get32(rec + 12);
    ev->index = get64(rec + 16);
    const uint8_t *f = rec + 24;
    switch (ev->type) {
    case FART_FE_EV_SYNC:
        ev->u.sync.sub = get32(f);
        ev->u.sync.sub_steps = get32(f + 4);
        ev->u.sync.cfo = getf(f + 8);
        ev->u.sync.amp = getf(f + 12);
        ev->u.sync.phase = getf(f + 16);
        ev->u.sync.carrier_i = getf(f + 20);
        ev->u.sync.carrier_q = getf(f + 24);
        return 0;
    case FART_FE_EV_HEADER:
        memcpy(ev->u.header.hdr, f, 4);
        ev->u.header.profile = f[4];
        ev->u.header.code = f[5];
        ev->u.header.rv = f[6];
        ev->u.header.pilot_period = f[7];
        ev->u.header.len = (uint16_t)get16(f + 8);
        ev->u.header.row_src = (uint16_t)get16(f + 10);
        ev->u.header.nsym = get32(f + 12);
        ev->u.header.nbits = get32(f + 16);
        ev->u.header.end = get64(f + 20);
        ev->u.header.train = f[28];
        ev->u.header.nerr = f[29];
        ev->u.header.row = f[30];
        ev->u.header.gain = getf(f + 32);
        ev->u.header.noise = getf(f + 36);
        return 0;
    case FART_FE_EV_SOFT:
        ev->u.soft.first_sym = get32(f);
        ev->u.soft.nsym = get32(f + 4);
        ev->u.soft.first_bit = get32(f + 8);
        ev->u.soft.nbits = get32(f + 12);
        return 0;
    case FART_FE_EV_END:
        ev->u.end.power = getf(f);
        ev->u.end.power_n = get32(f + 4);
        ev->u.end.carrier_valid = f[8];
        ev->u.end.demap = f[9];
        ev->u.end.carrier_i = getf(f + 12);
        ev->u.end.carrier_q = getf(f + 16);
        ev->u.end.noise = getf(f + 20);
        ev->u.end.gain = getf(f + 24);
        return 0;
    case FART_FE_EV_DROP:
        ev->u.drop.reason = f[0];
        ev->u.drop.train = f[1];
        ev->u.drop.nerr = f[2];
        ev->u.drop.row = f[3];
        memcpy(ev->u.drop.hdr, f + 4, 4);
        ev->u.drop.row_src = (uint16_t)get16(f + 8);
        return 0;
    case FART_FE_EV_IQ:
        ev->u.iq.n = get32(f);
        return 0;
    default:
        return -1;
    }
}

/* ------------------------------------------------ the streams beside */

void fart_fe_proto_put(const struct fart_fe_rec *r, uint32_t seq,
                       uint8_t rec[FART_FE_PROTO_RECORD])
{
    uint8_t *f = rec + 24;

    if (r->type < FART_FE_REC_BLOCK) {
        fart_fe_proto_encode(&r->u.ev, seq, r->len, rec);
        return;
    }
    memset(rec, 0, FART_FE_PROTO_RECORD);
    put8(rec, FART_FE_PROTO_VERSION);
    put8(rec + 1, r->type);
    put32(rec + 4, r->len);
    put32(rec + 8, seq);
    switch (r->type) {
    case FART_FE_REC_BLOCK:
        put64(rec + 16, r->u.block.index);
        put32(f, r->u.block.n);
        putf(f + 4, r->u.block.power_db);
        put8(f + 8, r->u.block.flags);
        break;
    case FART_FE_REC_TICK:
        put64(rec + 16, r->u.tick.index);
        put8(f, r->u.tick.flags);
        break;
    case FART_FE_REC_SETTINGS: {
        const struct fart_fe_settings *s = &r->u.settings;

        put32(f, s->profile);
        put32(f + 4, s->fe_block);
        put32(f + 8, s->sample_rate);
        put32(f + 12, s->block_len);
        putf(f + 16, s->capture_db);
        put8(f + 20, s->carrier_cancel);
        put8(f + 21, s->eq_ff);
        put8(f + 22, s->eq_fb);
        put8(f + 23, s->flags);
        put16(f + 24, s->spectrum_ms);
        put8(f + 26, s->det);
        put8(f + 27, s->demap);
        break;
    }
    case FART_FE_REC_SPECTRUM:
        put64(rec + 16, r->u.spectrum.index);
        put32(f, r->u.spectrum.n);
        break;
    case FART_FE_REC_TX:
        put32(rec + 12, r->u.tx.burst);
        put64(rec + 16, r->u.tx.start);
        put32(f, r->u.tx.offset);
        put32(f + 4, r->u.tx.n);
        put32(f + 8, r->u.tx.total);
        put8(f + 12, r->u.tx.form);
        put8(f + 13, r->u.tx.flags);
        putf(f + 16, r->u.tx.level);
        break;
    case FART_FE_REC_TXDONE:
        put32(rec + 12, r->u.txdone.burst);
        put64(rec + 16, r->u.txdone.start);
        put32(f, r->u.txdone.sent);
        put32(f + 4, r->u.txdone.late);
        put32(f + 8, r->u.txdone.holes);
        put8(f + 12, r->u.txdone.status);
        break;
    case FART_FE_REC_INFO:
        put64(rec + 16, r->u.info.start_index);
        put32(f, r->u.info.sample_rate);
        put32(f + 4, r->u.info.block_len);
        put32(f + 8, r->u.info.radio_rate);
        put32(f + 12, r->u.info.station_id);
        break;
    case FART_FE_REC_SOURCE:
        put32(rec + 12, r->u.source.burst);
        put16(f, r->u.source.src);
        break;
    case FART_FE_REC_OBSERVE:
        put8(f, r->u.observe.kind);
        put16(f + 2, r->u.observe.corr_len);
        put16(f + 4, r->u.observe.skip);
        put32(f + 8, (uint32_t)r->u.observe.lag_min);
        put32(f + 12, (uint32_t)r->u.observe.lag_max);
        put32(f + 16, r->u.observe.n_max);
        putf(f + 20, r->u.observe.rot_i);
        putf(f + 24, r->u.observe.rot_q);
        putf(f + 28, r->u.observe.pair_i);
        putf(f + 32, r->u.observe.pair_q);
        break;
    case FART_FE_REC_OBS:
        put32(rec + 12, r->u.obs.burst);
        put64(rec + 16, r->u.obs.start);
        put8(f, r->u.obs.status);
        put8(f + 1, r->u.obs.kind);
        put16(f + 2, r->u.obs.flags);
        put32(f + 4, (uint32_t)r->u.obs.lag);
        put32(f + 8, r->u.obs.n);
        putf(f + 12, r->u.obs.peak);
        if (r->u.obs.kind == FART_RADIO_OBS_TEMP) {
            putf(f + 16, r->u.obs.v.temp.mean_i);
            putf(f + 20, r->u.obs.v.temp.mean_q);
            putf(f + 24, r->u.obs.v.temp.sd_q);
        } else {
            putf(f + 16, r->u.obs.v.txdc.residual_i);
            putf(f + 20, r->u.obs.v.txdc.residual_q);
            putf(f + 24, r->u.obs.v.txdc.gain_i);
            putf(f + 28, r->u.obs.v.txdc.gain_q);
            putf(f + 32, r->u.obs.v.txdc.evm);
        }
        break;
    default:
        break;
    }
}

int fart_fe_proto_get(const uint8_t rec[FART_FE_PROTO_RECORD],
                      struct fart_fe_rec *r)
{
    const uint8_t *f = rec + 24;

    memset(r, 0, sizeof(*r));
    if (rec[0] != FART_FE_PROTO_VERSION)
        return -1;
    r->type = rec[1];
    if (r->type < FART_FE_REC_BLOCK)
        return fart_fe_proto_decode(rec, &r->u.ev, &r->seq, &r->len);
    r->len = get32(rec + 4);
    r->seq = get32(rec + 8);
    switch (r->type) {
    case FART_FE_REC_BLOCK:
        r->u.block.index = get64(rec + 16);
        r->u.block.n = get32(f);
        r->u.block.power_db = getf(f + 4);
        r->u.block.flags = f[8];
        return 0;
    case FART_FE_REC_TICK:
        r->u.tick.index = get64(rec + 16);
        r->u.tick.flags = f[0];
        return 0;
    case FART_FE_REC_SETTINGS: {
        struct fart_fe_settings *s = &r->u.settings;

        s->profile = get32(f);
        s->fe_block = get32(f + 4);
        s->sample_rate = get32(f + 8);
        s->block_len = get32(f + 12);
        s->capture_db = getf(f + 16);
        s->carrier_cancel = f[20];
        s->eq_ff = f[21];
        s->eq_fb = f[22];
        s->flags = f[23];
        s->spectrum_ms = (uint16_t)get16(f + 24);
        s->det = f[26];
        s->demap = f[27];
        return 0;
    }
    case FART_FE_REC_SPECTRUM:
        r->u.spectrum.index = get64(rec + 16);
        r->u.spectrum.n = get32(f);
        return 0;
    case FART_FE_REC_TX:
        r->u.tx.burst = get32(rec + 12);
        r->u.tx.start = get64(rec + 16);
        r->u.tx.offset = get32(f);
        r->u.tx.n = get32(f + 4);
        r->u.tx.total = get32(f + 8);
        r->u.tx.form = f[12];
        r->u.tx.flags = f[13];
        r->u.tx.level = getf(f + 16);
        return 0;
    case FART_FE_REC_TXDONE:
        r->u.txdone.burst = get32(rec + 12);
        r->u.txdone.start = get64(rec + 16);
        r->u.txdone.sent = get32(f);
        r->u.txdone.late = get32(f + 4);
        r->u.txdone.holes = get32(f + 8);
        r->u.txdone.status = f[12];
        return 0;
    case FART_FE_REC_INFO:
        r->u.info.start_index = get64(rec + 16);
        r->u.info.sample_rate = get32(f);
        r->u.info.block_len = get32(f + 4);
        r->u.info.radio_rate = get32(f + 8);
        r->u.info.station_id = get32(f + 12);
        return 0;
    case FART_FE_REC_SOURCE:
        r->u.source.burst = get32(rec + 12);
        r->u.source.src = (uint16_t)get16(f);
        return 0;
    case FART_FE_REC_OBSERVE:
        r->u.observe.kind = f[0];
        r->u.observe.corr_len = (uint16_t)get16(f + 2);
        r->u.observe.skip = (uint16_t)get16(f + 4);
        r->u.observe.lag_min = (int32_t)get32(f + 8);
        r->u.observe.lag_max = (int32_t)get32(f + 12);
        r->u.observe.n_max = get32(f + 16);
        r->u.observe.rot_i = getf(f + 20);
        r->u.observe.rot_q = getf(f + 24);
        r->u.observe.pair_i = getf(f + 28);
        r->u.observe.pair_q = getf(f + 32);
        return 0;
    case FART_FE_REC_OBS:
        r->u.obs.burst = get32(rec + 12);
        r->u.obs.start = get64(rec + 16);
        r->u.obs.status = f[0];
        r->u.obs.kind = f[1];
        r->u.obs.flags = (uint16_t)get16(f + 2);
        r->u.obs.lag = (int32_t)get32(f + 4);
        r->u.obs.n = get32(f + 8);
        r->u.obs.peak = getf(f + 12);
        if (r->u.obs.kind == FART_RADIO_OBS_TEMP) {
            r->u.obs.v.temp.mean_i = getf(f + 16);
            r->u.obs.v.temp.mean_q = getf(f + 20);
            r->u.obs.v.temp.sd_q = getf(f + 24);
        } else {
            r->u.obs.v.txdc.residual_i = getf(f + 16);
            r->u.obs.v.txdc.residual_q = getf(f + 20);
            r->u.obs.v.txdc.gain_i = getf(f + 24);
            r->u.obs.v.txdc.gain_q = getf(f + 28);
            r->u.obs.v.txdc.evm = getf(f + 32);
        }
        return 0;
    default:
        return -1;
    }
}

void fart_fe_proto_reader_init(struct fart_fe_proto_reader *rd, void *data,
                               size_t cap)
{
    memset(rd, 0, sizeof(*rd));
    rd->data = data;
    rd->cap = cap;
}

int fart_fe_proto_read(struct fart_fe_proto_reader *rd, const uint8_t **p,
                       size_t *n)
{
    while (*n) {
        size_t want, k;

        if (!rd->in_data) {
            want = FART_FE_PROTO_RECORD - rd->have;
            k = *n < want ? *n : want;
            memcpy(rd->rec + rd->have, *p, k);
            rd->have += k;
            *p += k;
            *n -= k;
            if (rd->have < FART_FE_PROTO_RECORD)
                return 0;
            if (fart_fe_proto_get(rd->rec, &rd->r) != 0 ||
                rd->r.seq != rd->seq || rd->r.len > rd->cap)
                return -1;
            rd->seq++;
            rd->have = 0;
            if (rd->r.len == 0)
                return 1;
            rd->in_data = 1;
            continue;
        }
        want = rd->r.len - rd->have;
        k = *n < want ? *n : want;
        memcpy(rd->data + rd->have, *p, k);
        rd->have += k;
        *p += k;
        *n -= k;
        if (rd->have == rd->r.len) {
            rd->have = 0;
            rd->in_data = 0;
            return 1;
        }
    }
    return 0;
}

int fart_fe_settings_apply(fart_fe_t *fe, const struct fart_fe_settings *s)
{
    int rc = 0;

    /* only the C implementations of the stages exist in a front end that
     * the back end configures */
    if (s->det || s->demap)
        rc = -1;
    if (s->carrier_cancel && fart_fe_set_carrier_cancel(fe, true) != 0)
        rc = -1;
    if (s->capture_db > 0.0f && fart_fe_set_capture(fe, s->capture_db) != 0)
        rc = -1;
    if ((s->eq_ff || s->eq_fb) &&
        fart_fe_set_equaliser(fe, s->eq_ff, s->eq_fb) != 0)
        rc = -1;
    /* the GMSK framing has no warm start: its training is always cold */
    if ((s->flags & FART_FE_SET_COLD) && fe->framing == FART_PHY_FRAMING_LINEAR &&
        fart_fe_set_warm_start(fe, false) != 0)
        rc = -1;
    return rc;
}
