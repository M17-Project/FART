/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Wire format of the front end events (fart/fe_proto.h): every type goes
 * through a record and back with all its fields, the bytes of the record
 * are the documented little-endian layout, and a record of another
 * version or of an unknown type is refused. The records of the streams
 * beside the events too, and the reader of a byte stream finds every
 * record with its data in pieces of any size and refuses a gap in the
 * sequence numbers.
 */
#include <stdio.h>
#include <string.h>

#include "fart/fe_proto.h"
#include "fart/phy.h"
#include "fart/radio.h"

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static int same(const struct fart_fe_event *a, const struct fart_fe_event *b)
{
    if (a->type != b->type || a->framing != b->framing ||
        a->burst != b->burst || a->index != b->index)
        return 0;
    switch (a->type) {
    case FART_FE_EV_SYNC:
        return memcmp(&a->u.sync, &b->u.sync, sizeof(a->u.sync)) == 0;
    case FART_FE_EV_HEADER:
        return memcmp(a->u.header.hdr, b->u.header.hdr, 4) == 0 &&
               a->u.header.profile == b->u.header.profile &&
               a->u.header.code == b->u.header.code &&
               a->u.header.rv == b->u.header.rv &&
               a->u.header.pilot_period == b->u.header.pilot_period &&
               a->u.header.len == b->u.header.len &&
               a->u.header.nsym == b->u.header.nsym &&
               a->u.header.nbits == b->u.header.nbits &&
               a->u.header.end == b->u.header.end &&
               a->u.header.train == b->u.header.train &&
               a->u.header.nerr == b->u.header.nerr &&
               a->u.header.row == b->u.header.row &&
               a->u.header.row_src == b->u.header.row_src &&
               a->u.header.gain == b->u.header.gain &&
               a->u.header.noise == b->u.header.noise;
    case FART_FE_EV_SOFT:
        return memcmp(&a->u.soft, &b->u.soft, sizeof(a->u.soft)) == 0;
    case FART_FE_EV_END:
        return a->u.end.power == b->u.end.power &&
               a->u.end.power_n == b->u.end.power_n &&
               a->u.end.carrier_valid == b->u.end.carrier_valid &&
               a->u.end.demap == b->u.end.demap &&
               a->u.end.carrier_i == b->u.end.carrier_i &&
               a->u.end.carrier_q == b->u.end.carrier_q &&
               a->u.end.noise == b->u.end.noise &&
               a->u.end.gain == b->u.end.gain;
    case FART_FE_EV_DROP:
        return a->u.drop.reason == b->u.drop.reason &&
               a->u.drop.train == b->u.drop.train &&
               a->u.drop.nerr == b->u.drop.nerr &&
               a->u.drop.row == b->u.drop.row &&
               a->u.drop.row_src == b->u.drop.row_src &&
               memcmp(a->u.drop.hdr, b->u.drop.hdr, 4) == 0;
    case FART_FE_EV_IQ:
        return a->u.iq.n == b->u.iq.n;
    }
    return 0;
}

static void roundtrip(const struct fart_fe_event *ev, uint32_t seq,
                      uint32_t len)
{
    uint8_t rec[FART_FE_PROTO_RECORD];
    struct fart_fe_event back;
    uint32_t s2 = 0, l2 = 0;
    fart_fe_proto_encode(ev, seq, len, rec);
    CHECK(fart_fe_proto_decode(rec, &back, &s2, &l2) == 0, "decode type %u",
          ev->type);
    CHECK(s2 == seq && l2 == len, "type %u: seq %u len %u", ev->type, s2, l2);
    CHECK(same(ev, &back), "type %u: fields differ", ev->type);
}

/* A record of the streams beside the events through put and get. */
static void rec_roundtrip(const struct fart_fe_rec *r, uint32_t seq)
{
    uint8_t rec[FART_FE_PROTO_RECORD];
    struct fart_fe_rec back;

    fart_fe_proto_put(r, seq, rec);
    CHECK(fart_fe_proto_get(rec, &back) == 0, "get type %u", r->type);
    CHECK(back.type == r->type && back.seq == seq && back.len == r->len,
          "type %u: header", r->type);
    /* the unions were zeroed before the fields were set */
    CHECK(memcmp(&back.u, &r->u, sizeof(r->u)) == 0, "type %u: fields",
          r->type);
}

static void test_records(void)
{
    struct fart_fe_rec r;

    memset(&r, 0, sizeof(r));
    r.type = FART_FE_REC_BLOCK;
    r.len = 500 * 8;
    r.u.block.index = 0x123456789aull;
    r.u.block.n = 500;
    r.u.block.power_db = -71.25f;
    r.u.block.flags = FART_FE_BLOCK_BUSY | FART_FE_BLOCK_SAMPLES;
    rec_roundtrip(&r, 1);

    memset(&r, 0, sizeof(r));
    r.type = FART_FE_REC_TICK;
    r.u.tick.index = 1000;
    r.u.tick.flags = FART_FE_TICK_TX;
    rec_roundtrip(&r, 2);

    memset(&r, 0, sizeof(r));
    r.type = FART_FE_REC_SETTINGS;
    r.u.settings.profile = 8;
    r.u.settings.fe_block = 4096;
    r.u.settings.sample_rate = 250000;
    r.u.settings.block_len = 500;
    r.u.settings.capture_db = 6.5f;
    r.u.settings.carrier_cancel = 1;
    r.u.settings.eq_ff = 9;
    r.u.settings.eq_fb = 3;
    r.u.settings.flags = FART_FE_SET_SPECTRUM;
    r.u.settings.spectrum_ms = 16;
    r.u.settings.demap = 1;
    rec_roundtrip(&r, 3);

    memset(&r, 0, sizeof(r));
    r.type = FART_FE_REC_SPECTRUM;
    r.len = FART_FE_SPECTRUM_N * 4;
    r.u.spectrum.index = 77;
    r.u.spectrum.n = FART_FE_SPECTRUM_N;
    rec_roundtrip(&r, 4);

    memset(&r, 0, sizeof(r));
    r.type = FART_FE_REC_TX;
    r.len = 2000 * 8;
    r.u.tx.start = 0xabcdef012345ull;
    r.u.tx.burst = 41;
    r.u.tx.offset = 4000;
    r.u.tx.n = 2000;
    r.u.tx.total = 6100;
    r.u.tx.form = FART_FE_TX_CF32;
    r.u.tx.flags = FART_FE_TX_LAST;
    r.u.tx.level = 0.5f;
    rec_roundtrip(&r, 5);

    memset(&r, 0, sizeof(r));
    r.type = FART_FE_REC_TXDONE;
    r.u.txdone.start = 99999;
    r.u.txdone.burst = 41;
    r.u.txdone.sent = 6100;
    r.u.txdone.late = 3;
    r.u.txdone.holes = 0;
    r.u.txdone.status = FART_FE_TXDONE_CUT;
    rec_roundtrip(&r, 6);

    memset(&r, 0, sizeof(r));
    r.type = FART_FE_REC_INFO;
    r.u.info.start_index = 5000;
    r.u.info.sample_rate = 62500;
    r.u.info.block_len = 125;
    r.u.info.radio_rate = 250000;
    r.u.info.station_id = 3;
    rec_roundtrip(&r, 7);

    memset(&r, 0, sizeof(r));
    r.type = FART_FE_REC_SOURCE;
    r.u.source.burst = 0xdeadbeefu;
    r.u.source.src = 0x4321;
    rec_roundtrip(&r, 9);

    memset(&r, 0, sizeof(r));
    r.type = FART_FE_REC_OBSERVE;
    r.u.observe.kind = FART_RADIO_OBS_BOOT;
    r.u.observe.corr_len = 256;
    r.u.observe.skip = 64;
    r.u.observe.lag_min = -16;
    r.u.observe.lag_max = 112;
    r.u.observe.n_max = 1024;
    r.u.observe.rot_i = 0.0f;
    r.u.observe.rot_q = -1.0f;
    r.u.observe.pair_i = -0.625f;
    r.u.observe.pair_q = 0.3125f;
    rec_roundtrip(&r, 10);

    memset(&r, 0, sizeof(r));
    r.type = FART_FE_REC_OBS;
    r.u.obs.start = 123456789;
    r.u.obs.burst = 77;
    r.u.obs.status = FART_FE_OBS_DONE;
    r.u.obs.kind = FART_RADIO_OBS_TXDC;
    r.u.obs.flags = 0x21;
    r.u.obs.lag = -3;
    r.u.obs.n = 1024;
    r.u.obs.peak = 0.0078125f;
    r.u.obs.v.txdc.residual_i = 0.001f;
    r.u.obs.v.txdc.residual_q = -0.002f;
    r.u.obs.v.txdc.gain_i = 0.008f;
    r.u.obs.v.txdc.gain_q = 0.004f;
    r.u.obs.v.txdc.evm = 0.0003f;
    rec_roundtrip(&r, 11);

    memset(&r, 0, sizeof(r));
    r.type = FART_FE_REC_OBS;
    r.u.obs.burst = 78;
    r.u.obs.status = FART_FE_OBS_DONE;
    r.u.obs.kind = FART_RADIO_OBS_TEMP;
    r.u.obs.n = 300;
    r.u.obs.v.temp.mean_i = 0.001f;
    r.u.obs.v.temp.mean_q = -0.7f;
    r.u.obs.v.temp.sd_q = 0.0001f;
    rec_roundtrip(&r, 12);

    /* an event through the same functions */
    memset(&r, 0, sizeof(r));
    r.type = FART_FE_EV_DROP;
    r.len = 0;
    r.u.ev.type = FART_FE_EV_DROP;
    r.u.ev.burst = 5;
    r.u.ev.index = 42;
    r.u.ev.u.drop.reason = FART_FE_DROP_GAP;
    rec_roundtrip(&r, 8);

    /* the block layout of the documentation */
    uint8_t rec[FART_FE_PROTO_RECORD];
    memset(&r, 0, sizeof(r));
    r.type = FART_FE_REC_BLOCK;
    r.u.block.index = 0x0102;
    r.u.block.n = 64;
    r.u.block.flags = FART_FE_BLOCK_BLANKED;
    fart_fe_proto_put(&r, 0, rec);
    CHECK(rec[1] == 16 && rec[16] == 0x02 && rec[17] == 0x01 &&
          rec[24] == 64 && rec[32] == FART_FE_BLOCK_BLANKED, "block layout");
}

/* A stream of records with data, read in pieces of 1 to 97 bytes. */
static void test_reader(void)
{
    static uint8_t stream[20000], buf[4096];
    size_t len = 0;
    struct fart_fe_proto_reader rd;
    unsigned got = 0, bad = 0;

    for (uint32_t i = 0; i < 40; i++) {
        struct fart_fe_rec r;

        memset(&r, 0, sizeof(r));
        r.type = FART_FE_REC_SPECTRUM;
        r.len = (i % 3) * 100u;   /* records without data too */
        r.u.spectrum.index = i;
        r.u.spectrum.n = r.len / 4;
        fart_fe_proto_put(&r, i, stream + len);
        len += FART_FE_PROTO_RECORD;
        for (uint32_t k = 0; k < r.len; k++)
            stream[len + k] = (uint8_t)(i + k);
        len += r.len;
    }
    fart_fe_proto_reader_init(&rd, buf, sizeof(buf));
    for (size_t off = 0, step = 1; off < len; step = step % 97 + 1) {
        const uint8_t *p = stream + off;
        size_t n = step < len - off ? step : len - off;

        off += n;
        for (;;) {
            int rc = fart_fe_proto_read(&rd, &p, &n);

            if (rc < 0) {
                bad++;
                break;
            }
            if (rc == 0)
                break;
            uint32_t i = (uint32_t)rd.r.u.spectrum.index;
            CHECK(i == got && rd.r.len == (i % 3) * 100u, "record %u", got);
            for (uint32_t k = 0; k < rd.r.len; k++)
                if (rd.data[k] != (uint8_t)(i + k)) {
                    CHECK(0, "data of record %u", i);
                    break;
                }
            got++;
        }
    }
    CHECK(got == 40 && !bad, "40 records read, %u bad", bad);

    /* a gap in the sequence numbers, and data beyond the buffer */
    struct fart_fe_rec r = { .type = FART_FE_REC_TICK };
    uint8_t rec[FART_FE_PROTO_RECORD];
    const uint8_t *p = rec;
    size_t n = sizeof(rec);
    fart_fe_proto_reader_init(&rd, buf, sizeof(buf));
    fart_fe_proto_put(&r, 1, rec);
    CHECK(fart_fe_proto_read(&rd, &p, &n) == -1, "sequence gap refused");
    fart_fe_proto_reader_init(&rd, buf, 16);
    r.type = FART_FE_REC_SPECTRUM;
    r.len = 32;
    fart_fe_proto_put(&r, 0, rec);
    p = rec;
    n = sizeof(rec);
    CHECK(fart_fe_proto_read(&rd, &p, &n) == -1, "data beyond the buffer");
}

int main(void)
{
    struct fart_fe_event ev;

    memset(&ev, 0, sizeof(ev));
    ev.type = FART_FE_EV_SYNC;
    ev.framing = FART_PHY_FRAMING_LINEAR;
    ev.burst = 0x01020304u;
    ev.index = 0x1122334455667788ull;
    ev.u.sync.sub = 17;
    ev.u.sync.sub_steps = 32;
    ev.u.sync.cfo = -1.25e-3f;
    ev.u.sync.amp = 0.5f;
    ev.u.sync.phase = -3.1f;
    ev.u.sync.carrier_i = 1e-30f;
    ev.u.sync.carrier_q = -0.0f;
    roundtrip(&ev, 7, 0);

    /* the layout of the common fields */
    uint8_t rec[FART_FE_PROTO_RECORD];
    fart_fe_proto_encode(&ev, 0xa1b2c3d4u, 0x10203u, rec);
    static const uint8_t head[24] = {
        FART_FE_PROTO_VERSION, FART_FE_EV_SYNC, FART_PHY_FRAMING_LINEAR, 0,
        0x03, 0x02, 0x01, 0x00, 0xd4, 0xc3, 0xb2, 0xa1, 0x04, 0x03, 0x02, 0x01,
        0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11 };
    CHECK(memcmp(rec, head, sizeof(head)) == 0, "common fields");
    CHECK(rec[24] == 17 && rec[28] == 32, "sync fields");

    memset(&ev, 0, sizeof(ev));
    ev.type = FART_FE_EV_HEADER;
    ev.framing = FART_PHY_FRAMING_GMSK;
    ev.burst = 9;
    ev.index = 123456789;
    memcpy(ev.u.header.hdr, "\x01\x85\xdc\x5a", 4);
    ev.u.header.profile = 1;
    ev.u.header.code = 1;
    ev.u.header.rv = 3;
    ev.u.header.pilot_period = 16;
    ev.u.header.len = 1500;
    ev.u.header.nsym = 21000;
    ev.u.header.nbits = 20866;
    ev.u.header.end = 0xfffffffffull;
    ev.u.header.train = FART_FE_TRAIN_WORSE;
    ev.u.header.nerr = 7;
    ev.u.header.row = 5;
    ev.u.header.row_src = 0xa55a;
    ev.u.header.gain = 0.93f;
    ev.u.header.noise = 0.051f;
    roundtrip(&ev, 8, 0);
    /* the new fields fill the record up to its last byte */
    fart_fe_proto_encode(&ev, 8, 0, rec);
    CHECK(rec[52] == FART_FE_TRAIN_WORSE && rec[53] == 7 && rec[54] == 5 && rec[55] == 0 &&
          rec[34] == 0x5a && rec[35] == 0xa5 &&
          memcmp(rec + 60, &ev.u.header.noise, 4) == 0, "header training fields");

    memset(&ev, 0, sizeof(ev));
    ev.type = FART_FE_EV_SOFT;
    ev.u.soft.first_sym = 144;
    ev.u.soft.nsym = 256;
    ev.u.soft.first_bit = 4096;
    ev.u.soft.nbits = 2048;
    roundtrip(&ev, 9, 256u * 12u + 2048u);

    memset(&ev, 0, sizeof(ev));
    ev.type = FART_FE_EV_END;
    ev.u.end.power = 1234.5f;
    ev.u.end.power_n = 40000;
    ev.u.end.carrier_valid = 1;
    ev.u.end.carrier_i = 0.01f;
    ev.u.end.carrier_q = -0.02f;
    ev.u.end.noise = 0.003f;
    ev.u.end.gain = 0.97f;
    ev.u.end.demap = FART_FE_DEMAP_MIXED;
    roundtrip(&ev, 10, 0);

    memset(&ev, 0, sizeof(ev));
    ev.type = FART_FE_EV_DROP;
    ev.u.drop.reason = FART_FE_DROP_CAPTURE;
    ev.u.drop.nerr = FART_FE_NERR_NONE;
    roundtrip(&ev, 11, 0);
    ev.u.drop.reason = FART_FE_DROP_HEADER;
    ev.u.drop.train = FART_FE_TRAIN_FAILED;
    ev.u.drop.nerr = 23;
    ev.u.drop.row = 8;
    ev.u.drop.row_src = 0x0102;
    memcpy(ev.u.drop.hdr, "\x02\x80\x40\x11", 4);
    roundtrip(&ev, 12, 0);
    fart_fe_proto_encode(&ev, 12, 0, rec);
    CHECK(rec[24] == FART_FE_DROP_HEADER && rec[25] == FART_FE_TRAIN_FAILED &&
          rec[26] == 23 && rec[27] == 8 && rec[28] == 0x02 && rec[31] == 0x11 &&
          rec[32] == 0x02 && rec[33] == 0x01, "drop fields");

    memset(&ev, 0, sizeof(ev));
    ev.type = FART_FE_EV_IQ;
    ev.u.iq.n = 512;
    roundtrip(&ev, 0xffffffffu, 4096);

    struct fart_fe_event back;
    uint32_t s, l;
    fart_fe_proto_encode(&ev, 1, 0, rec);
    rec[0] = FART_FE_PROTO_VERSION + 1;
    CHECK(fart_fe_proto_decode(rec, &back, &s, &l) == -1, "other version");
    rec[0] = FART_FE_PROTO_VERSION;
    rec[1] = 99;
    CHECK(fart_fe_proto_decode(rec, &back, &s, &l) == -1, "unknown type");

    test_records();
    test_reader();

    if (failures)
        fprintf(stderr, "%d failures\n", failures);
    else
        printf("fe_proto: ok\n");
    return failures ? 1 : 0;
}
