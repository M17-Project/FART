/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fart-fe: the receiver front end and the last stage of the transmitter
 * of one station in a process of their own, on the virtual medium of
 * fart-channeld. fartd runs it with the backend virtual-split (the split
 * backend of fart/radio.h): standard input and output are one socket
 * with the records of fart/fe_proto.h.
 *
 *   fart-fe --medium PATH --name NAME
 *
 * It waits for the first SETTINGS, joins the medium as NAME at the rate
 * of the settings and answers INFO. Then for each block of the medium:
 * the samples go to the front end of the profile (fart/fe.h), whose
 * events go out at once, the energy detector gives the block power, a
 * spectrum row goes out when one is due, and the BLOCK record ends the
 * block. It then reads records until the TICK of fartd for that block:
 * SETTINGS change the receiver (a new rate starts the stream again), TX
 * records queue a burst, SOURCE names the station of a stored channel of
 * the receiver (fart_fe_chan_source()), and the TICK says whether this
 * block of the
 * medium carries the next samples of the burst or is idle. Each burst
 * ends with TXDONE.
 *
 * The station gets the same events, powers and periodograms as from the
 * PHY and the spectrum in its own process, so its frames are the same,
 * bit for bit, as with the backend virtual.
 *
 *   fart-fe --event-lag N ...
 *
 * holds the events of each block back and sends them after the BLOCK
 * record N blocks later, as the M33 of the LinHT does when its receiver
 * runs behind its intake (platform/linht/m33/firmware/run.c), so that a
 * simulation shows what late events do to the MAC.
 */
#include <complex.h>
#include <errno.h>
#include <getopt.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "fart/dsp.h"
#include "fart/fe.h"
#include "fart/fe_proto.h"
#include "fart/phy.h"
#include "fart/radio.h"

/* The grid and the window of the periodograms: those of the spectrum of
 * fartd (src/daemon/spectrum.h), so that the rows have the indices of its
 * windows. */
#define FE_SPEC_STRIDE_US 4096u

struct fe {
    fart_radio_t *radio;
    struct fart_radio_info info;
    struct fart_fe_settings set;
    const char *medium, *name;
    /* receiver */
    void *fe_mem;
    fart_fe_t *fe;
    fart_fe_energy_t *energy;
    fart_cf32_t *zeros;
    bool prev_blanked;
    /* records out */
    uint32_t seq_out;
    /* --event-lag: the events held back, with the block after whose
     * BLOCK record they go out */
    unsigned lag;
    struct held {
        struct fart_fe_rec r;
        uint64_t after;
        uint8_t *data;
    } *held;
    size_t nheld, capheld;
    uint64_t blocks;
    /* records in */
    struct fart_fe_proto_reader rd;
    uint8_t *data;
    uint8_t in[65536];
    size_t in_pos, in_len;
    /* spectrum */
    fart_fft_t *fft;
    float win[FART_FE_SPECTRUM_N];
    fart_cf32_t buf[FART_FE_SPECTRUM_N];
    unsigned fill;
    bool win_bad;
    fart_sample_t win_index, next_row;
    uint32_t stride;
    float psd[FART_FE_SPECTRUM_N];
    /* the burst */
    fart_cf32_t *burst;
    size_t burst_cap, burst_len;
    bool burst_on, burst_last;
    uint32_t burst_id;
    fart_sample_t burst_start;
    size_t burst_sent;
    fart_cf32_t *txblock;
};

static void die(const char *what)
{
    fprintf(stderr, "fart-fe: %s\n", what);
    exit(1);
}

static void write_all(const void *p, size_t n)
{
    const uint8_t *q = p;

    while (n) {
        ssize_t w = write(STDOUT_FILENO, q, n);

        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            exit(0); /* fartd is gone */
        q += w;
        n -= (size_t)w;
    }
}

static void put_rec(struct fe *f, const struct fart_fe_rec *r,
                    const void *data)
{
    uint8_t rec[FART_FE_PROTO_RECORD];

    fart_fe_proto_put(r, f->seq_out++, rec);
    write_all(rec, sizeof(rec));
    if (r->len)
        write_all(data, r->len);
}

/* The next record of fartd into f->rd; exits at the end of the input. */
static void get_rec(struct fe *f)
{
    for (;;) {
        const uint8_t *p = f->in + f->in_pos;
        size_t n = f->in_len - f->in_pos;
        int rc = fart_fe_proto_read(&f->rd, &p, &n);

        f->in_pos = f->in_len - n;
        if (rc < 0)
            die("a bad record from fartd");
        if (rc == 1)
            return;
        ssize_t got = read(STDIN_FILENO, f->in, sizeof(f->in));

        if (got < 0 && errno == EINTR)
            got = 0;
        else if (got <= 0)
            exit(0); /* end of input: leave the medium */
        f->in_pos = 0;
        f->in_len = (size_t)got;
    }
}

static void fe_event(void *user, const struct fart_fe_event *ev,
                     const void *data, size_t len)
{
    struct fe *f = user;
    struct fart_fe_rec r;

    memset(&r, 0, sizeof(r));
    r.type = ev->type;
    r.len = (uint32_t)len;
    r.u.ev = *ev;
    if (!f->lag) {
        put_rec(f, &r, data);
        return;
    }
    if (f->nheld == f->capheld) {
        f->capheld = f->capheld ? 2 * f->capheld : 64;
        f->held = realloc(f->held, f->capheld * sizeof(*f->held));
        if (!f->held)
            die("out of memory");
    }
    struct held *h = &f->held[f->nheld++];
    h->r = r;
    h->after = f->blocks + f->lag;
    h->data = len ? malloc(len) : NULL;
    if (len && !h->data)
        die("out of memory");
    if (len)
        memcpy(h->data, data, len);
}

/* --event-lag: the held events whose block is far enough behind */
static void release(struct fe *f)
{
    size_t k = 0;
    if (f->nheld == 0)
        return;
    while (k < f->nheld && f->held[k].after <= f->blocks) {
        put_rec(f, &f->held[k].r, f->held[k].data);
        free(f->held[k].data);
        k++;
    }
    memmove(f->held, f->held + k, (f->nheld - k) * sizeof(*f->held));
    f->nheld -= k;
}

/* The receiver of the settings: a new one, as the PHY of fartd makes a
 * new front end for each new PHY. None when the profile does not run at
 * the rate of the stream (the next settings bring its profile). */
static void receiver_make(struct fe *f)
{
    const struct fart_phy_profile *pr =
        fart_phy_profile_get(f->set.profile);
    struct fart_fe_rx_config c = { .profile = f->set.profile,
                                   .block = f->set.fe_block };
    struct fart_fe_sink sink = { fe_event, f };
    size_t sz;

    free(f->fe_mem);
    f->fe_mem = NULL;
    f->fe = NULL;
    if (!pr || pr->sample_rate != f->info.sample_rate)
        return;
    sz = fart_fe_mem_size(&c);
    if (!sz || !(f->fe_mem = malloc(sz)))
        die("no front end for this profile");
    f->fe = fart_fe_init(f->fe_mem, sz, &c, &sink);
    if (!f->fe)
        die("the front end refuses the profile");
    /* as fartd with its own front end: a setting that the profile does
     * not have (carrier_cancel) is left out */
    if (fart_fe_settings_apply(f->fe, &f->set) != 0)
        fprintf(stderr, "fart-fe: profile %u: a setting is not taken\n",
                f->set.profile);
}

/* The stream of the radio: the energy detector, the spectrum grid and
 * the buffers of a block. */
static void stream_setup(struct fe *f)
{
    struct fart_fe_rec r;
    double sum = 0.0;

    if (fart_radio_get_info(f->radio, &f->info) != 0)
        die("no stream");
    if (f->energy)
        fart_fe_energy_destroy(f->energy);
    f->energy = fart_fe_energy_create(f->info.block_len);
    free(f->zeros);
    free(f->txblock);
    f->zeros = calloc(f->info.block_len, sizeof(*f->zeros));
    f->txblock = calloc(f->info.block_len, sizeof(*f->txblock));
    if (!f->energy || !f->zeros || !f->txblock)
        die("out of memory");
    f->prev_blanked = false;
    for (unsigned i = 0; i < FART_FE_SPECTRUM_N; i++) {
        f->win[i] = (float)(0.5 - 0.5 * cos(2.0 * M_PI * i /
                                            FART_FE_SPECTRUM_N));
        sum += f->win[i];
    }
    for (unsigned i = 0; i < FART_FE_SPECTRUM_N; i++)
        f->win[i] = (float)(f->win[i] / sum);
    f->stride = (uint32_t)((uint64_t)f->info.sample_rate * FE_SPEC_STRIDE_US /
                           1000000u);
    if (f->stride < FART_FE_SPECTRUM_N)
        f->stride = FART_FE_SPECTRUM_N;
    f->fill = 0;
    f->next_row = 0;
    f->burst_on = false;
    memset(&r, 0, sizeof(r));
    r.type = FART_FE_REC_INFO;
    r.u.info.start_index = f->info.start_index;
    r.u.info.sample_rate = f->info.sample_rate;
    r.u.info.block_len = f->info.block_len;
    r.u.info.radio_rate = f->info.radio_rate;
    r.u.info.station_id = f->info.station_id;
    put_rec(f, &r, NULL);
}

/* The periodograms of the windows on the grid of the stride, the window
 * and the scale of src/daemon/spectrum.c; a row when one is due. */
static void spectrum(struct fe *f, const fart_cf32_t *x, uint32_t n,
                     fart_sample_t index, bool blanked)
{
    uint32_t i = 0;

    if (!(f->set.flags & FART_FE_SET_SPECTRUM) || !f->fft)
        return;
    while (i < n) {
        fart_sample_t at = index + i;
        uint32_t k;

        if (f->fill == 0) {
            uint32_t r = (uint32_t)(at % f->stride);

            if (r) {
                i += f->stride - r < n - i ? f->stride - r : n - i;
                continue;
            }
            f->win_index = at;
            f->win_bad = false;
        }
        if (blanked)
            f->win_bad = true;
        k = FART_FE_SPECTRUM_N - f->fill < n - i ? FART_FE_SPECTRUM_N - f->fill
                                                  : n - i;
        memcpy(f->buf + f->fill, x + i, k * sizeof(*x));
        f->fill += k;
        i += k;
        if (f->fill < FART_FE_SPECTRUM_N)
            continue;
        f->fill = 0;
        if (f->win_bad || f->win_index < f->next_row)
            continue;
        for (unsigned j = 0; j < FART_FE_SPECTRUM_N; j++)
            f->buf[j] = f->win[j] * f->buf[j];
        fart_fft_run(f->fft, f->buf);
        for (unsigned j = 0; j < FART_FE_SPECTRUM_N; j++) {
            unsigned b = (j + FART_FE_SPECTRUM_N / 2) % FART_FE_SPECTRUM_N;

            f->psd[j] = crealf(f->buf[b]) * crealf(f->buf[b]) +
                        cimagf(f->buf[b]) * cimagf(f->buf[b]);
        }
        struct fart_fe_rec r;

        memset(&r, 0, sizeof(r));
        r.type = FART_FE_REC_SPECTRUM;
        r.len = sizeof(f->psd);
        r.u.spectrum.index = f->win_index;
        r.u.spectrum.n = FART_FE_SPECTRUM_N;
        put_rec(f, &r, f->psd);
        f->next_row = f->win_index + (uint64_t)f->info.sample_rate *
                                     f->set.spectrum_ms / 1000u;
    }
}

static void txdone(struct fe *f, uint8_t status)
{
    struct fart_fe_rec r;

    memset(&r, 0, sizeof(r));
    r.type = FART_FE_REC_TXDONE;
    r.u.txdone.start = f->burst_start;
    r.u.txdone.burst = f->burst_id;
    r.u.txdone.sent = (uint32_t)f->burst_sent;
    r.u.txdone.status = status;
    put_rec(f, &r, NULL);
    f->burst_on = false;
}

/* A part of a burst of fartd. */
static void tx_part(struct fe *f, const struct fart_fe_tx_rec *t,
                    const uint8_t *data)
{
    if (t->form != FART_FE_TX_CF32)
        die("a burst in a form other than CF32");
    if (t->flags & FART_FE_TX_FIRST) {
        if (f->burst_on)
            txdone(f, FART_FE_TXDONE_CUT);
        f->burst_on = true;
        f->burst_last = false;
        f->burst_id = t->burst;
        f->burst_start = t->start;
        f->burst_len = 0;
        f->burst_sent = 0;
    }
    if (!f->burst_on || t->burst != f->burst_id || t->offset != f->burst_len)
        die("a burst part out of order");
    if (f->burst_len + t->n > f->burst_cap) {
        size_t cap = 2 * (f->burst_len + t->n);
        fart_cf32_t *b = realloc(f->burst, cap * sizeof(*b));

        if (!b)
            die("out of memory");
        f->burst = b;
        f->burst_cap = cap;
    }
    memcpy(f->burst + f->burst_len, data, t->n * sizeof(fart_cf32_t));
    f->burst_len += t->n;
    f->burst_last = (t->flags & FART_FE_TX_LAST) != 0;
}

/* The TX block of the medium that answers the RX block `index`: its
 * samples leave at index + L, after the RX block (the start index of a
 * burst is this time). */
static void tx_block(struct fe *f, fart_sample_t index, bool tx)
{
    const uint32_t L = f->info.block_len;
    const fart_sample_t at = index + L;

    if (tx && f->burst_on && at >= f->burst_start) {
        size_t pos = (size_t)(at - f->burst_start), left;

        left = pos < f->burst_len ? f->burst_len - pos : 0;
        if (left > L)
            left = L;
        memcpy(f->txblock, f->burst + pos, left * sizeof(*f->txblock));
        memset(f->txblock + left, 0, (L - left) * sizeof(*f->txblock));
        f->burst_sent = pos + left;
        if (fart_radio_send(f->radio, true, f->txblock) != 0)
            die("medium: send");
        if (f->burst_last && f->burst_sent >= f->burst_len)
            txdone(f, FART_FE_TXDONE_COMPLETE);
        return;
    }
    if (f->burst_on && (!tx || at >= f->burst_start))
        txdone(f, FART_FE_TXDONE_CUT); /* fartd ended the burst early */
    if (fart_radio_send(f->radio, tx, tx ? f->zeros : NULL) != 0)
        die("medium: send");
}

/* New settings. Returns true when they start a new stream. */
static bool settings(struct fe *f, const struct fart_fe_settings *s)
{
    struct fart_fe_settings old = f->set;
    bool rx;

    f->set = *s;
    if (s->sample_rate != old.sample_rate || s->block_len != old.block_len)
        return true;
    rx = s->profile != old.profile || s->fe_block != old.fe_block ||
         s->capture_db != old.capture_db ||
         s->carrier_cancel != old.carrier_cancel || s->eq_ff != old.eq_ff ||
         s->eq_fb != old.eq_fb || s->det != old.det || s->demap != old.demap ||
         ((s->flags ^ old.flags) & FART_FE_SET_COLD);
    if (rx)
        receiver_make(f);
    return false;
}

static void restart(struct fe *f)
{
    struct fart_radio_stream st = { .sample_rate = f->set.sample_rate,
                                    .block_len = f->set.block_len };

    if (fart_radio_reopen(&f->radio, &st, NULL, NULL) != 0)
        die("medium: the stream did not start again");
    stream_setup(f);
    receiver_make(f);
}

int main(int argc, char **argv)
{
    static struct fe f;
    static const struct option lo[] = {
        { "medium", 1, 0, 's' }, { "name", 1, 0, 'n' },
        { "event-lag", 1, 0, 'l' }, { "help", 0, 0, 'h' }, { 0, 0, 0, 0 } };
    int ch;

    while ((ch = getopt_long(argc, argv, "s:n:l:h", lo, NULL)) != -1) {
        switch (ch) {
        case 's': f.medium = optarg; break;
        case 'n': f.name = optarg; break;
        case 'l': f.lag = (unsigned)strtoul(optarg, NULL, 10); break;
        default:
            fprintf(stderr, "usage: fart-fe [--event-lag N] --medium PATH --name NAME\n"
                    "  (started by fartd with [radio] backend = "
                    "virtual-split)\n");
            return ch == 'h' ? 0 : 2;
        }
    }
    if (!f.medium || !f.name) {
        fprintf(stderr, "fart-fe: --medium and --name are needed\n");
        return 2;
    }
    if (!(f.data = malloc(1u << 20)))
        die("out of memory");
    fart_fe_proto_reader_init(&f.rd, f.data, 1u << 20);
    f.fft = fart_fft_create(FART_FE_SPECTRUM_N);
    get_rec(&f);
    if (f.rd.r.type != FART_FE_REC_SETTINGS)
        die("the first record is not SETTINGS");
    f.set = f.rd.r.u.settings;
    f.radio = fart_radio_virtual_open_rate(f.medium, f.name,
                                           f.set.sample_rate);
    if (!f.radio) {
        fprintf(stderr, "fart-fe: medium %s: %s\n", f.medium,
                strerror(errno));
        return 1;
    }
    stream_setup(&f);
    f.set.sample_rate = f.info.sample_rate;
    f.set.block_len = f.info.block_len;
    receiver_make(&f);

    for (;;) {
        struct fart_radio_block blk;
        struct fart_fe_rec r;
        const uint32_t L = f.info.block_len;
        const fart_cf32_t *x;
        float power;
        bool busy = false, again = false;

        if (fart_radio_recv(f.radio, &blk) != 0)
            die("medium closed");
        /* the receiver is muted while the station sends: silence with
         * continuous indices, as fartd gives its own PHY */
        x = blk.blanked ? f.zeros : blk.iq;
        if (f.fe)
            fart_fe_samples(f.fe, x, L, blk.sample_index);
        if (blk.blanked) {
            if (!f.prev_blanked)
                fart_fe_energy_reset(f.energy);
            power = -150.0f;
        } else {
            power = fart_fe_energy_process(f.energy, blk.iq, L);
            busy = f.fe && fart_fe_busy(f.fe);
        }
        f.prev_blanked = blk.blanked;
        spectrum(&f, blk.iq, L, blk.sample_index, blk.blanked);
        memset(&r, 0, sizeof(r));
        r.type = FART_FE_REC_BLOCK;
        r.u.block.index = blk.sample_index;
        r.u.block.n = L;
        r.u.block.power_db = power;
        r.u.block.flags = (blk.blanked ? FART_FE_BLOCK_BLANKED : 0) |
                          (busy ? FART_FE_BLOCK_BUSY : 0);
        if (f.set.flags & FART_FE_SET_SAMPLES) {
            r.u.block.flags |= FART_FE_BLOCK_SAMPLES;
            r.len = L * (uint32_t)sizeof(fart_cf32_t);
        }
        put_rec(&f, &r, blk.iq);
        release(&f);
        f.blocks++;

        /* the records of fartd up to the TICK of this block */
        for (;;) {
            const struct fart_fe_rec *in = &f.rd.r;

            get_rec(&f);
            if (in->type == FART_FE_REC_TX) {
                tx_part(&f, &in->u.tx, f.rd.data);
            } else if (in->type == FART_FE_REC_SETTINGS) {
                if (settings(&f, &in->u.settings)) {
                    /* fartd reopens its stream and waits for INFO: this
                     * block of the medium is idle, then the new stream */
                    tx_block(&f, blk.sample_index, false);
                    again = true;
                    break;
                }
            } else if (in->type == FART_FE_REC_SOURCE) {
                if (f.fe)
                    (void)fart_fe_chan_source(f.fe, in->u.source.burst, in->u.source.src);
            } else if (in->type == FART_FE_REC_TICK) {
                if (in->u.tick.index != blk.sample_index)
                    die("a TICK of another block");
                tx_block(&f, blk.sample_index,
                         (in->u.tick.flags & FART_FE_TICK_TX) != 0);
                break;
            } else {
                die("an unexpected record from fartd");
            }
        }
        if (again) {
            /* the events of the old stream go out before its end */
            for (size_t k = 0; k < f.nheld; k++)
                f.held[k].after = 0;
            release(&f);
            restart(&f);
        }
    }
}
