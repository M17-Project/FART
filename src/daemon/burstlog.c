/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Burst log of the station ([test] burst_log, "burstlog PATH"): the data
 * that a measurement or a training set of the receiver networks needs to
 * count and label every burst. With the logs of the sender and of the
 * receiver and the recording of the receiver (fartctl rec, whose
 * captures name the station sample index of their first sample), every
 * burst that was sent has an outcome (decoded, payload failed, header
 * failed, sync word only, missed), its header and MPDU as sent, and its
 * place in the samples.
 *
 * Text, one line per event, tab separated. The first line starts with
 * "# fart-burstlog 3" and names the station, the backend, the clock of
 * the sample indices and the part of the log; the second line names the
 * columns (burstlog_cols[]); a value that does not apply is "-".
 *
 * kind   tx    a burst of this station, when it is handed to the radio
 *        rx    a burst whose header decoded and whose PHY closed it, good
 *              or bad CRC
 *        drop  a burst whose sync word was found and that gave no frame;
 *              why: header (CRC or checks failed), length (longer than
 *              the profile), capture (given up for a stronger burst), gap
 *              (the samples stopped, or the PHY was replaced by a new
 *              profile), phy (the back end refused the header of the
 *              front end)
 *        gap   the PHY got no samples from start to end: the receiver
 *              slept, the stream was opened again or samples were lost.
 *              The station clock goes on, but its offset to the clock of
 *              another station can change here.
 *        fault count blocks or bursts that the radio damaged in this
 *              block (why: the counter of the backend, for example
 *              overrun, xrun, txlate, txdrop of alsa). A burst sent or
 *              received across it is damaged by the radio, not by the
 *              channel.
 * start, end, frac
 *        station sample index (clock_rate of the first line): tx the
 *        first sample on air and the one after the last (where the radio
 *        put the burst: a backend whose front end places the burst
 *        itself reports a later start, and the line waits for it); rx
 *        and drop the
 *        burst start of the sync word, start + frac, and for rx the end
 *        of the burst; gap and fault the block
 * time_ns  wall clock (CLOCK_REALTIME) when the line is written
 * profile  tx and rx the profile of the burst, the others the profile of
 *        the receiver
 * hdr    the 4 PHY header bytes in hex: tx as sent, rx as decoded, drop
 *        (header, length) what the decoder gave
 * train  the training of the equaliser over the header (fart/fe.h enum
 *        fart_fe_train): none (GMSK), cold (warm start off), warm, or
 *        cold because of nochan, level, cfo, age, failed, worse
 * nerr   channel errors of the header: hard decisions of its soft bits
 *        against the code word of the decoder output, 0 to 80
 * chan_row, chan_src  the stored channel of the warm start that started
 *        the training (1 to 8, also when the header then trained cold
 *        again) and the station that the receiver knew for it then
 *        (fart_fe_chan_source()); "-" for none
 * hdr_snr_db  gain^2 / noise of the equaliser output over the header
 * hdr_npu  the header of an NPU path of the front end; "-" while the front
 *        end has none
 * sync_db, sync_cfo_hz  level (20 log10 of the amplitude) and carrier
 *        offset of the sync word, from the detector
 * crc .. harq  struct fart_phy_rx_meta of the burst
 * eq_snr_db, demap  gain^2 / noise of the equaliser output at the end of
 *        the burst, and who made its soft bits (c, stage, mixed)
 * why, count  the reason of a drop, the counter of a fault, and the count
 *        of a gap or a fault
 * src .. fnv64  the MAC header and the test MSDU (testmsdu.h) of a tx line
 *        and of an rx line with a good CRC, and the FNV-1a 64 of the MPDU
 * txlevel .. tx_scale  the TX level in use
 * att1_db .. floor_dbfs  the receiver: attenuators, gains (- when not
 *        set), the noise floor of the carrier sense
 * mpdu   the MPDU in hex, on tx lines and on rx lines with a good CRC,
 *        unless the log runs without bytes
 *
 * The file is written with a buffer of the C library and flushed once a
 * second and at the end, so it costs the station loop no system call per
 * burst. At [test] burst_log_max_mb the file is renamed to PATH.1 (an
 * older PATH.1 to PATH.2, up to burst_log_files) and a new one with its
 * own first lines starts; the part number counts the files.
 */
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "backend.h"
#include "fart/frontend.h"
#include "log.h"
#include "station.h"
#include "testmsdu.h"

#define BLOG_VERSION 3
#define BLOG_FLUSH_MS 1000u
/* The fault counters of the backend are read at most 20 times a second
 * of the station clock: on linht-m33 a reading copies the status page of
 * the M33, which costs more than a line of the log. A fault line spans
 * the samples since the reading before. */
#define BLOG_FAULT_HZ 20u
/* the longest line: the MPDU in hex and the other columns */
#define BLOG_LINE (2u * 2400u + 1024u)

static const char burstlog_cols[] =
    "kind\tstart\tend\tfrac\ttime_ns\tprofile\tlen\thdr\ttrain\tnerr"
    "\tchan_row\tchan_src\thdr_snr_db\thdr_npu\tsync_db\tsync_cfo_hz\tcrc\trssi_db\tsnr_db"
    "\tevm_db\tcfo_hz\tber\tber_post\tharq\teq_snr_db\tdemap\twhy\tcount"
    "\tsrc\tdst\tmac_seq\tretry\ttest\ttest_seq\ttest_ok\tfnv64\ttxlevel"
    "\ttxlevel_name\ttxlevel_dbm\tpa\tmixer_db\tdac_db\ttx_scale\tatt1_db"
    "\tatt2_db\tlna_db\tpga_db\tfloor_dbfs\tmpdu";

static const char *const train_name[] = {
    "none", "cold", "warm", "nochan", "level", "cfo", "age", "failed", "worse",
};
static const char *const drop_name[] = {
    "-", "header", "length", "capture", "gap",
};
static const char *const demap_name[] = { "c", "stage", "mixed" };

/* ------------------------------------------------------------ a line */

struct line {
    char b[BLOG_LINE];
    size_t n;
};

/* The tx line of the burst handed over last, while the radio has not
 * said where it started the burst (struct fd_backend.tx_moved). */
struct fd_blog_held {
    bool on;
    fart_sample_t start, end;  /* as fart_radio_send_burst() gave them */
    unsigned profile;
    long len;
    struct line rest;          /* hdr .. the end of the line */
};
/* A start that the radio has not reported in this time (station clock)
 * is written as it was asked for. */
#define BLOG_HOLD_S 2u

static void put(struct line *l, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void put(struct line *l, const char *fmt, ...)
{
    va_list ap;
    int r;

    if (l->n >= sizeof(l->b))
        return;
    va_start(ap, fmt);
    r = vsnprintf(l->b + l->n, sizeof(l->b) - l->n, fmt, ap);
    va_end(ap);
    if (r > 0)
        l->n += (size_t)r < sizeof(l->b) - l->n ? (size_t)r : sizeof(l->b) - l->n - 1;
}

static void none(struct line *l, unsigned k)
{
    while (k--)
        put(l, "\t-");
}

static void num(struct line *l, double v, const char *fmt)
{
    if (isnan(v) || isinf(v)) {
        put(l, "\t-");
    } else {
        put(l, "\t");
        put(l, fmt, v);
    }
}

static void hex(struct line *l, const uint8_t *p, size_t n)
{
    static const char d[] = "0123456789abcdef";

    put(l, "\t");
    if (l->n + 2 * n + 2 > sizeof(l->b))
        n = (sizeof(l->b) - l->n - 2) / 2;
    for (size_t i = 0; i < n; i++) {
        l->b[l->n++] = d[p[i] >> 4];
        l->b[l->n++] = d[p[i] & 15];
    }
    l->b[l->n] = 0;
}

static uint64_t wall_ns(void)
{
    struct timespec t;

    clock_gettime(CLOCK_REALTIME, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static uint64_t fnv64(const uint8_t *p, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;

    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

static double db10(double x)
{
    return x > 0 ? 10.0 * log10(x) : NAN;
}

static const char *magic_name(uint32_t m)
{
    switch (m) {
    case FD_TEST_MAGIC:     return "ftst";
    case FD_TEST_MAGIC_REQ: return "freq";
    case FD_TEST_MAGIC_REP: return "frep";
    default:                return "-";
    }
}

/* A radio index with a fraction on the station clock: integer part and
 * fraction. */
static void clk_frac(const struct fd_station *st, fart_sample_t idx,
                     double f, fart_sample_t *i, double *frac)
{
    double d = ((double)(int64_t)(idx - st->idx_base) + f) * st->clk_rate /
               st->info.sample_rate;
    double fl = floor(d);

    *i = (fart_sample_t)((int64_t)st->clk_base + (int64_t)fl);
    *frac = d - fl;
}

/* kind, start, end, frac, time_ns, profile, len */
static void head(struct line *l, const char *kind, fart_sample_t a,
                 const fart_sample_t *b, double frac, unsigned profile,
                 long len)
{
    put(l, "%s\t%llu", kind, (unsigned long long)a);
    if (b)
        put(l, "\t%llu", (unsigned long long)*b);
    else
        put(l, "\t-");
    num(l, frac, "%.4f");
    put(l, "\t%llu\t%u", (unsigned long long)wall_ns(), profile);
    if (len >= 0)
        put(l, "\t%ld", len);
    else
        put(l, "\t-");
}

/* hdr .. hdr_npu: the header of the front end; train < 0: none given */
static void hdr_cols(struct line *l, const uint8_t *h, int train,
                     unsigned nerr, unsigned row, unsigned row_src, double snr_db)
{
    if (h)
        hex(l, h, 4);
    else
        put(l, "\t-");
    if (train < 0)
        put(l, "\t-");
    else if ((unsigned)train < sizeof(train_name) / sizeof(train_name[0]))
        put(l, "\t%s", train_name[train]);
    else
        put(l, "\t%d", train);
    if (nerr != FART_FE_NERR_NONE)
        put(l, "\t%u", nerr);
    else
        put(l, "\t-");
    if (row != FART_FE_ROW_NONE)
        put(l, "\t%u", row);
    else
        put(l, "\t-");
    if (row_src != FART_FE_SRC_NONE)
        put(l, "\t0x%04x", row_src);
    else
        put(l, "\t-");
    num(l, snr_db, "%.2f");
    put(l, "\t-");
}

/* sync_db, sync_cfo_hz */
static void sync_cols(struct line *l, const struct fd_station *st,
                      const struct fd_blog_burst *b)
{
    const struct fart_phy_profile *pr =
        fart_phy_profile_get(st->phy_info.phy_id);

    num(l, b->sync.amp > 0 ? 20.0 * log10(b->sync.amp) : NAN, "%.2f");
    num(l, pr ? b->sync.cfo * (double)pr->sample_rate : NAN, "%.1f");
}

/* src .. fnv64 of an MPDU that is known to be right */
static void frame_cols(struct line *l, const uint8_t *mpdu, size_t len)
{
    struct fd_test_info ti;

    if (!mpdu) {
        none(l, 8);
        return;
    }
    fd_test_parse_mpdu(mpdu, len, &ti);
    if (len >= 10)
        put(l, "\t0x%04x\t0x%04x", mpdu[6] | mpdu[7] << 8, mpdu[4] | mpdu[5] << 8);
    else
        none(l, 2);
    if (len >= 13 && (mpdu[0] & 0x1f) == 0) /* DATA: seqctl, RETRY flag */
        put(l, "\t%u\t%d", (unsigned)((mpdu[10] | mpdu[11] << 8) >> 4), mpdu[1] & 1);
    else
        none(l, 2);
    if (ti.found)
        put(l, "\t%s\t%u\t%d", magic_name(ti.magic), ti.seq, ti.payload_ok ? 1 : 0);
    else
        none(l, 3);
    put(l, "\t%016llx", (unsigned long long)fnv64(mpdu, len));
}

static void rotate(struct fd_station *st);
static void held_write(struct fd_station *st, bool now);

/* txlevel .. mpdu and the end of the line */
static void tail_cols(struct fd_station *st, struct line *l, const uint8_t *mpdu,
                      size_t len)
{
    struct fd_blog *g = &st->blog;
    const struct fd_txlevel *t = st->ntxlevel ? &st->txlevel[st->txidx] : NULL;

    if (t) {
        put(l, "\t%u\t%s", st->txidx, t->name);
        num(l, t->dbm, "%.1f");
        put(l, "\t%d", t->pa ? 1 : 0);
        num(l, t->mixer_db, "%.1f");
        put(l, "\t%d", t->dac_db);
    } else {
        none(l, 6);
    }
    num(l, st->cfg.tx_level, "%.4f");
    num(l, st->att_db[0] >= 0.0 ? st->att_db[0] : NAN, "%.1f");
    num(l, st->att_db[1] >= 0.0 ? st->att_db[1] : NAN, "%.1f");
    num(l, st->rx_lna_db >= 0 ? (double)st->rx_lna_db : NAN, "%.0f");
    num(l, st->rx_pga_db >= 0 ? (double)st->rx_pga_db : NAN, "%.0f");
    num(l, st->cca.floor_db, "%.1f");
    if (mpdu && g->bytes)
        hex(l, mpdu, len);
    else
        put(l, "\t-");
    put(l, "\n");
}

/* The line to the file. */
static void emit(struct fd_station *st, const struct line *l)
{
    struct fd_blog *g = &st->blog;

    if (g->max_bytes && g->size + l->n > g->max_bytes && g->size > 0)
        rotate(st);
    if (!g->f)
        return;
    fwrite(l->b, 1, l->n, g->f);
    g->size += l->n;
    g->lines++;
    if (fd_mono_ms() - g->flush_ms >= BLOG_FLUSH_MS) {
        fflush(g->f);
        g->flush_ms = fd_mono_ms();
    }
}

/* txlevel .. mpdu, the end of the line, and the line to the file. */
static void tail(struct fd_station *st, struct line *l, const uint8_t *mpdu,
                 size_t len)
{
    tail_cols(st, l, mpdu, len);
    emit(st, l);
}

/* ------------------------------------------------------- the file */

static int open_part(struct fd_station *st, char *err, size_t errlen)
{
    struct fd_blog *g = &st->blog;
    FILE *f = fopen(g->path, "w");
    int n;

    if (!f) {
        snprintf(err, errlen, "burstlog %s: %s", g->path, strerror(errno));
        return -1;
    }
    setvbuf(f, NULL, _IOFBF, 1 << 16);
    g->f = f;
    g->flush_ms = fd_mono_ms();
    n = fprintf(f, "# fart-burstlog %d station=0x%04x callsign=%s name=%s "
                "backend=%s clock_rate=%u sample_rate=%u profile=%u "
                "version=%s part=%u start_index=%llu start_time_ns=%llu\n%s\n",
                BLOG_VERSION, fart_mac_get_addr(st->mac),
                st->cfg.callsign[0] ? st->cfg.callsign : "-",
                st->cfg.name[0] ? st->cfg.name : "-", st->cfg.backend,
                st->clk_rate, st->info.sample_rate, st->phy_info.phy_id,
                fd_version, g->part, (unsigned long long)st->now,
                (unsigned long long)wall_ns(), burstlog_cols);
    g->size = n > 0 ? (uint64_t)n : 0;
    fflush(f);
    return 0;
}

/* The file is full: PATH.k to PATH.k+1, PATH to PATH.1, a new PATH. */
static void rotate(struct fd_station *st)
{
    struct fd_blog *g = &st->blog;
    char a[300], b[300], err[300];

    if (fclose(g->f) != 0)
        fd_log(FD_LOG_WARN, "burstlog %s: %s", g->path, strerror(errno));
    g->f = NULL;
    if (g->files == 0) {
        remove(g->path);
    } else {
        for (unsigned k = g->files; k > 1; k--) {
            snprintf(a, sizeof(a), "%s.%u", g->path, k - 1);
            snprintf(b, sizeof(b), "%s.%u", g->path, k);
            rename(a, b);
        }
        snprintf(b, sizeof(b), "%s.1", g->path);
        rename(g->path, b);
    }
    g->part++;
    if (open_part(st, err, sizeof(err)) != 0)
        fd_log(FD_LOG_ERROR, "%s: the burst log stops", err);
    else
        fd_log(FD_LOG_INFO, "burstlog: %s part %u", g->path, g->part);
}

int fd_blog_start(struct fd_station *st, const char *path, bool bytes,
                  char *err, size_t errlen)
{
    struct fd_blog *g = &st->blog;
    const struct fd_backend *bk = fd_backend_find(st->cfg.backend);

    if (!path[0] || strlen(path) >= sizeof(g->path)) {
        snprintf(err, errlen, "burstlog: path is empty or too long");
        return -1;
    }
    fd_blog_stop(st);
    memset(g, 0, sizeof(*g));
    snprintf(g->path, sizeof(g->path), "%s", path);
    g->bytes = bytes;
    g->max_bytes = (uint64_t)(st->cfg.burst_log_max_mb * 1048576.0);
    g->files = st->cfg.burst_log_files;
    g->faults = bk ? bk->faults : NULL;
    g->tx_moved = bk ? bk->tx_moved : NULL;
    if (open_part(st, err, errlen) != 0)
        return -1;
    if (g->tx_moved && !(g->held = calloc(1, sizeof(*g->held)))) {
        snprintf(err, errlen, "burstlog: %s", strerror(errno));
        fclose(g->f);
        g->f = NULL;
        return -1;
    }
    fd_log(FD_LOG_INFO, "burstlog: %s%s", path, bytes ? "" : ", no bytes");
    return 0;
}

/* A burst that is still open is not written: its line would say less
 * than the burst did. */
void fd_blog_stop(struct fd_station *st)
{
    struct fd_blog *g = &st->blog;

    if (!g->f)
        return;
    held_write(st, true);
    free(g->held);
    g->held = NULL;
    if (fclose(g->f) != 0)
        fd_log(FD_LOG_WARN, "burstlog %s: %s", g->path, strerror(errno));
    g->f = NULL;
    fd_log(FD_LOG_INFO, "burstlog: %s closed, %llu lines", g->path,
           (unsigned long long)g->lines);
}

/* ------------------------------------------------------- the lines */

/* The held tx line to the file when the radio has said where the burst
 * started, or with the start as asked for when `now` is set, the radio
 * cannot say, or it did not say in BLOG_HOLD_S. */
static void held_write(struct fd_station *st, bool now)
{
    struct fd_blog *g = &st->blog;
    struct fd_blog_held *h = g->held;
    uint32_t moved = 0;
    fart_sample_t d = 0, end;
    struct line l;
    int r;

    if (!h || !h->on)
        return;
    r = g->tx_moved(st->radio, &moved);
    if (r == 0 && !now && st->now - h->start < (fart_sample_t)BLOG_HOLD_S * st->clk_rate)
        return;
    if (r == 1)
        d = (fart_sample_t)fd_clk_len(st, moved);
    end = h->end + d;
    l.n = 0;
    head(&l, "tx", h->start + d, &end, NAN, h->profile, h->len);
    if (l.n + h->rest.n < sizeof(l.b)) {
        memcpy(l.b + l.n, h->rest.b, h->rest.n);
        l.n += h->rest.n;
    }
    h->on = false;
    emit(st, &l);
}

void fd_blog_tx(struct fd_station *st, fart_phy_t *phy, const uint8_t *mpdu,
                size_t len, fart_sample_t start, size_t nsamples, uint8_t phy_id)
{
    struct fd_blog *g = &st->blog;
    struct line l, *r = &l;
    fart_sample_t end = start + nsamples;
    uint8_t h[4];

    if (!g->f)
        return;
    held_write(st, true);
    l.n = 0;
    if (g->held) {
        r = &g->held->rest;
        r->n = 0;
    } else {
        head(&l, "tx", start, &end, NAN, phy_id, (long)len);
    }
    hdr_cols(r, fart_phy_tx_header(phy, len, h) == 0 ? h : NULL, -1,
             FART_FE_NERR_NONE, FART_FE_ROW_NONE, FART_FE_SRC_NONE, NAN);
    none(r, 2 + 8 + 2);            /* sync_db .. harq, eq_snr_db, demap */
    none(r, 1);                    /* why */
    put(r, "\t1");
    frame_cols(r, mpdu, len);
    tail_cols(st, r, mpdu, len);
    if (!g->held) {
        emit(st, &l);
        return;
    }
    /* the radio says later where the burst started: fd_blog_block() */
    g->held->start = start;
    g->held->end = end;
    g->held->profile = phy_id;
    g->held->len = (long)len;
    g->held->on = true;
}

/* A drop line of the open burst; why: a word of drop_name[] or "phy". */
static void drop_line(struct fd_station *st, const char *why,
                      const struct fart_fe_drop *d)
{
    struct fd_blog_burst *b = &st->blog.b;
    bool h = d && (d->reason == FART_FE_DROP_HEADER || d->reason == FART_FE_DROP_LENGTH);
    struct line l;
    fart_sample_t i;
    double frac;

    clk_frac(st, b->start, b->sync.sub_steps ? (double)b->sync.sub / b->sync.sub_steps : 0.0,
             &i, &frac);
    l.n = 0;
    head(&l, "drop", i, NULL, frac, st->phy_info.phy_id, b->have_hdr ? (long)b->hdr.len : -1);
    if (h)
        hdr_cols(&l, d->hdr, d->train, d->nerr, d->row, d->row_src, NAN);
    else if (b->have_hdr)
        hdr_cols(&l, b->hdr.hdr, b->hdr.train, b->hdr.nerr, b->hdr.row, b->hdr.row_src,
                 b->hdr.noise > 0 ? db10(b->hdr.gain * b->hdr.gain / b->hdr.noise) : NAN);
    else
        hdr_cols(&l, NULL, -1, FART_FE_NERR_NONE, FART_FE_ROW_NONE, FART_FE_SRC_NONE, NAN);
    sync_cols(&l, st, b);
    none(&l, 8 + 2);               /* crc .. harq, eq_snr_db, demap */
    put(&l, "\t%s\t1", why);
    frame_cols(&l, NULL, 0);
    tail(st, &l, NULL, 0);
    b->open = false;
}

/* The open burst gave no rx line (its header did not reach rx_cb). */
static void burst_flush(struct fd_station *st)
{
    if (st->blog.b.open)
        drop_line(st, "phy", NULL);
}

void fd_blog_phy_gone(struct fd_station *st)
{
    if (st->blog.f && st->blog.b.open)
        drop_line(st, "gap", NULL);
}

void fd_blog_event(void *user, const struct fart_fe_event *ev)
{
    struct fd_station *st = user;
    struct fd_blog_burst *b = &st->blog.b;

    if (!st->blog.f)
        return;
    switch (ev->type) {
    case FART_FE_EV_SYNC:
        burst_flush(st);
        memset(b, 0, sizeof(*b));
        b->open = true;
        b->burst = ev->burst;
        b->start = ev->index;
        b->sync = ev->u.sync;
        break;
    case FART_FE_EV_HEADER:
        if (b->open && ev->burst == b->burst) {
            b->hdr = ev->u.header;
            b->have_hdr = true;
        }
        break;
    case FART_FE_EV_END:
        if (b->open && ev->burst == b->burst) {
            b->end = ev->u.end;
            b->have_end = true;
        }
        break;
    case FART_FE_EV_DROP:
        if (b->open && ev->burst == b->burst) {
            unsigned r = ev->u.drop.reason;
            drop_line(st, r < sizeof(drop_name) / sizeof(drop_name[0]) ? drop_name[r] : "-",
                      &ev->u.drop);
        }
        break;
    default:
        break;
    }
}

void fd_blog_rx(struct fd_station *st, const uint8_t *frame, size_t len,
                const struct fart_phy_rx_meta *m)
{
    struct fd_blog_burst *b = &st->blog.b;
    bool ours = b->open && b->have_hdr;
    const uint8_t *ok = m->crc_ok ? frame : NULL;
    fart_sample_t i, end = fd_clk(st, m->end);
    double frac = NAN;
    struct line l;

    if (!st->blog.f)
        return;
    if (ours)
        clk_frac(st, b->start,
                 b->sync.sub_steps ? (double)b->sync.sub / b->sync.sub_steps : 0.0, &i, &frac);
    else
        i = fd_clk(st, m->start);
    l.n = 0;
    head(&l, "rx", i, &end, frac, m->phy_id, (long)len);
    if (ours)
        hdr_cols(&l, b->hdr.hdr, b->hdr.train, b->hdr.nerr, b->hdr.row, b->hdr.row_src,
                 b->hdr.noise > 0 ? db10(b->hdr.gain * b->hdr.gain / b->hdr.noise) : NAN);
    else
        hdr_cols(&l, NULL, -1, FART_FE_NERR_NONE, FART_FE_ROW_NONE, FART_FE_SRC_NONE, NAN);
    if (ours)
        sync_cols(&l, st, b);
    else
        none(&l, 2);
    put(&l, "\t%d", m->crc_ok ? 1 : 0);
    num(&l, m->rssi_db, "%.2f");
    num(&l, m->snr_db, "%.2f");
    num(&l, m->evm_db, "%.2f");
    num(&l, m->cfo_hz, "%.1f");
    num(&l, m->ber_valid ? m->ber : NAN, "%.3e");
    num(&l, m->ber_valid ? m->ber_post : NAN, "%.3e");
    put(&l, "\t%d", m->harq ? 1 : 0);
    if (ours && b->have_end && b->end.noise > 0) {
        num(&l, db10(b->end.gain * b->end.gain / b->end.noise), "%.2f");
        put(&l, "\t%s", b->end.demap < 3 ? demap_name[b->end.demap] : "-");
    } else {
        none(&l, 2);
    }
    put(&l, "\t-\t1");
    frame_cols(&l, ok, len);
    tail(st, &l, ok, len);
    b->open = false;
}

static void fault_line(struct fd_station *st, const char *name, uint64_t n,
                       fart_sample_t i0, fart_sample_t i1, const char *kind)
{
    struct line l;

    l.n = 0;
    head(&l, kind, i0, &i1, NAN, st->phy_info.phy_id, -1);
    hdr_cols(&l, NULL, -1, FART_FE_NERR_NONE, FART_FE_ROW_NONE, FART_FE_SRC_NONE, NAN);
    none(&l, 2 + 8 + 2);
    put(&l, "\t%s\t%llu", name, (unsigned long long)n);
    frame_cols(&l, NULL, 0);
    tail(st, &l, NULL, 0);
}

void fd_blog_block(struct fd_station *st, fart_sample_t i0, fart_sample_t i1)
{
    struct fd_blog *g = &st->blog;
    struct fd_fault f[FD_FAULTS_MAX];
    unsigned n;

    if (!g->f)
        return;
    held_write(st, false);
    if (g->have_next && i0 != g->next)
        fault_line(st, "-", 1, g->next, i0, "gap");
    g->next = i1;
    g->have_next = true;
    if (!g->faults || (g->fault_ok && i1 - g->fault_from < st->clk_rate / BLOG_FAULT_HZ))
        return;
    n = g->faults(st->radio, f, FD_FAULTS_MAX);
    /* a new stream starts its counters from 0 */
    if (g->fault_ok && n == g->nfault) {
        bool down = false;

        for (unsigned k = 0; k < n; k++)
            down |= f[k].n < g->fault[k];
        for (unsigned k = 0; k < n && !down; k++)
            if (f[k].n > g->fault[k])
                fault_line(st, f[k].name, f[k].n - g->fault[k], g->fault_from, i1, "fault");
    }
    for (unsigned k = 0; k < n; k++)
        g->fault[k] = f[k].n;
    g->nfault = n;
    g->fault_ok = true;
    g->fault_from = i1;
}
