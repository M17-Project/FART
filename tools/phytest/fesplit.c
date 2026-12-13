/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fart-phytest fe-split: the receiver front end and its back end in two
 * processes, with the events in the wire format of fart/fe_proto.h over a
 * pipe, against the PHY in one process (path R2 of the replay).
 *
 *   fart-phytest fe-split [--profile N] [--frames N] [--len L] [--from DB]
 *                         [--to DB] [--seed S] [--cc] [--capture DB]
 *                         [--iq FILE]
 *
 * A stream of bursts of random length (1 to L bytes, some of the largest
 * length), random Es/N0 (from .. to), carrier offset (+-300 Hz), phase,
 * fractional delay and gaps, some bursts inside the one before, in white
 * noise; or the samples of FILE (complex float pairs at the profile rate,
 * --profile needed). The PHY of the profile receives it in blocks of
 * random size. A child process feeds the same blocks to a front end alone
 * (fart_fe_init) and writes its events to a pipe; the parent decodes them
 * and gives them to the back end of a PHY (fart_phy_rx_event()). Every
 * frame and every field of its metadata must be the same, bit for bit.
 * One CSV line per profile; the exit code is 1 if a profile differs.
 */
#include <errno.h>
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "fart/fe.h"
#include "fart/fe_proto.h"
#include "fart/phy.h"
#include "phy_test_util.h"
#include "fesplit.h"

struct fs_opts {
    unsigned frames;
    size_t len;
    double from, to;
    uint64_t seed;
    bool cc;
    float capture;
    const char *iq;
};

/* Everything that rx_cb gets, as bytes. */
struct fs_log {
    uint8_t *b;
    size_t n, cap;
    unsigned frames, ok;
};

static void log_put(struct fs_log *l, const void *p, size_t n)
{
    if (l->n + n > l->cap) {
        l->cap = 2 * (l->n + n) + 4096;
        l->b = realloc(l->b, l->cap);
        if (!l->b) {
            perror("realloc");
            exit(1);
        }
    }
    memcpy(l->b + l->n, p, n);
    l->n += n;
}

static void fs_cb(void *user, const uint8_t *frame, size_t len,
                  const struct fart_phy_rx_meta *m)
{
    struct fs_log *l = user;
    l->frames++;
    l->ok += m->crc_ok;
    /* field by field: the padding of the struct is not compared */
    log_put(l, &len, sizeof(len));
    log_put(l, frame, len);
    log_put(l, &m->start, sizeof(m->start));
    log_put(l, &m->end, sizeof(m->end));
    log_put(l, &m->rssi_db, sizeof(float));
    log_put(l, &m->snr_db, sizeof(float));
    log_put(l, &m->evm_db, sizeof(float));
    log_put(l, &m->cfo_hz, sizeof(float));
    log_put(l, &m->crc_ok, sizeof(bool));
    log_put(l, &m->phy_id, sizeof(uint8_t));
    log_put(l, &m->carrier_valid, sizeof(bool));
    log_put(l, &m->carrier_i, sizeof(float));
    log_put(l, &m->carrier_q, sizeof(float));
    log_put(l, &m->ber_valid, sizeof(bool));
    log_put(l, &m->ber, sizeof(float));
    log_put(l, &m->ber_post, sizeof(float));
    log_put(l, &m->harq, sizeof(bool));
}

static fart_phy_t *fs_phy(unsigned id, const struct fs_opts *o,
                          struct fs_log *l)
{
    struct fart_phy_config c = { .profile = id, .rx_cb = fs_cb, .rx_user = l };
    fart_phy_t *p = fart_phy_create(&c);
    if (!p) {
        fprintf(stderr, "cannot create profile %u\n", id);
        exit(1);
    }
    if (o->cc)
        fart_phy_set_carrier_cancel(p, true);
    if (o->capture > 0)
        fart_phy_set_capture(p, o->capture);
    return p;
}

/* The stream of bursts; the caller frees it. */
static fart_cf32_t *fs_stream(unsigned id, const struct fs_opts *o,
                              size_t *n_out)
{
    const struct fart_phy_profile *pr = fart_phy_profile_get(id);
    struct fart_phy_config c = { .profile = id };
    fart_phy_t *tx = fart_phy_create(&c);
    size_t maxlen = o->len < pr->max_frame_len ? o->len : pr->max_frame_len;
    size_t amax = tx->ops->airtime(tx, pr->max_frame_len);
    size_t cap = (size_t)o->frames * (tx->ops->airtime(tx, maxlen) + 3100) +
                 amax + 8000;
    fart_cf32_t *x = calloc(cap, sizeof(*x));
    fart_cf32_t *b = calloc(amax + 8, sizeof(*b));
    fart_cf32_t *y = calloc(amax + 8, sizeof(*y));
    uint8_t *fr = malloc(pr->max_frame_len);
    uint64_t s = o->seed * 1000003u + id;
    float es = fart_phy_profile_symbol_energy(id);
    size_t pos = 3000, end = pos;
    for (unsigned i = 0; i < o->frames; i++) {
        size_t len = 1 + rng_range(&s, 0, (uint32_t)maxlen - 1);
        if (i % 9 == 4)
            len = maxlen;
        rng_bytes(&s, fr, len);
        long a = tx->ops->modulate(tx, fr, len, b, amax + 8);
        double esn0 = o->from + (o->to - o->from) * rng_unit(&s);
        /* noise power 1 per sample */
        double amp = sqrt(pow(10.0, esn0 / 10.0) / es);
        double ph = 6.283185307 * rng_unit(&s);
        double cfo = (rng_unit(&s) - 0.5) * 600.0;
        size_t seg = (size_t)a + 4;
        frac_resample(b, (size_t)a, rng_unit(&s), 0.0, y, seg);
        apply_cfo(y, seg, cfo, pr->sample_rate, &ph);
        if (pos + seg + 4 >= cap)
            break;
        for (size_t j = 0; j < seg; j++)
            x[pos + j] += (float)amp * y[j];
        if (pos + seg > end)
            end = pos + seg;
        if (i % 7 == 3)
            pos += seg / 2; /* the next burst starts inside this one */
        else
            pos += seg + rng_range(&s, 100, 3000);
    }
    end += 3000;
    if (end > cap)
        end = cap;
    add_awgn(&s, x, end, 1.0);
    tx->ops->destroy(tx);
    free(b);
    free(y);
    free(fr);
    *n_out = end;
    return x;
}

static fart_cf32_t *fs_read(const char *path, size_t *n_out)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        exit(1);
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    size_t n = (size_t)sz / sizeof(fart_cf32_t);
    fart_cf32_t *x = malloc(n * sizeof(*x) + 1);
    if (!x || fread(x, sizeof(*x), n, f) != n) {
        fprintf(stderr, "%s: cannot read\n", path);
        exit(1);
    }
    fclose(f);
    *n_out = n;
    return x;
}

/* Blocks of random size 1 .. 6000 samples from a seed. */
static size_t fs_block(uint64_t *s)
{
    return 1 + rng_range(s, 0, 5999);
}

static int write_all(int fd, const void *p, size_t n)
{
    const uint8_t *q = p;
    while (n) {
        ssize_t w = write(fd, q, n);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return -1;
        q += w;
        n -= (size_t)w;
    }
    return 0;
}

struct fs_wire {
    int fd;
    uint32_t seq;
    unsigned long long events, bytes;
};

static void wire_event(void *user, const struct fart_fe_event *ev,
                       const void *data, size_t len)
{
    struct fs_wire *w = user;
    uint8_t rec[FART_FE_PROTO_RECORD];
    fart_fe_proto_encode(ev, w->seq++, (uint32_t)len, rec);
    if (write_all(w->fd, rec, sizeof(rec)) != 0 ||
        (len && write_all(w->fd, data, len) != 0)) {
        perror("write");
        _exit(1);
    }
}

/* The child: the front end alone, its events into fd. */
static void fs_front(unsigned id, const struct fs_opts *o,
                     const fart_cf32_t *x, size_t n, int fd)
{
    struct fart_fe_rx_config c = { .profile = id };
    struct fs_wire w = { .fd = fd };
    struct fart_fe_sink sink = { wire_event, &w };
    size_t sz = fart_fe_mem_size(&c);
    void *mem = malloc(sz);
    fart_fe_t *fe = mem ? fart_fe_init(mem, sz, &c, &sink) : NULL;
    if (!fe) {
        fprintf(stderr, "profile %u: no front end\n", id);
        _exit(1);
    }
    if (o->cc)
        fart_fe_set_carrier_cancel(fe, true);
    if (o->capture > 0)
        fart_fe_set_capture(fe, o->capture);
    uint64_t s = o->seed + 77;
    for (size_t off = 0; off < n;) {
        size_t m = fs_block(&s);
        if (m > n - off)
            m = n - off;
        fart_fe_samples(fe, x + off, m, 1000 + off);
        off += m;
    }
    free(mem);
    close(fd);
    _exit(0);
}

static int fs_profile(unsigned id, const struct fs_opts *o)
{
    size_t n;
    fart_cf32_t *x = o->iq ? fs_read(o->iq, &n) : fs_stream(id, o, &n);

    /* one process */
    struct fs_log a = { 0 };
    fart_phy_t *p = fs_phy(id, o, &a);
    uint64_t s = o->seed + 77;
    for (size_t off = 0; off < n;) {
        size_t m = fs_block(&s);
        if (m > n - off)
            m = n - off;
        p->ops->receive(p, x + off, m, 1000 + off);
        off += m;
    }
    p->ops->destroy(p);

    /* front end and back end over a pipe */
    int fds[2];
    if (pipe(fds) != 0) {
        perror("pipe");
        exit(1);
    }
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        exit(1);
    }
    if (pid == 0) {
        close(fds[0]);
        fs_front(id, o, x, n, fds[1]);
    }
    close(fds[1]);
    struct fs_log b = { 0 };
    p = fs_phy(id, o, &b);
    /* the records in pieces of any size, as a socket gives them */
    size_t dcap = 1 << 20;
    uint8_t *data = malloc(dcap), chunk[4096];
    struct fart_fe_proto_reader rd;
    unsigned long long events = 0, bytes = 0, bad = 0;
    fart_fe_proto_reader_init(&rd, data, dcap);
    for (;;) {
        ssize_t got = read(fds[0], chunk, sizeof(chunk));
        if (got < 0 && errno == EINTR)
            continue;
        if (got <= 0)
            break;
        const uint8_t *q = chunk;
        size_t left = (size_t)got;
        int rc;
        bytes += left;
        while ((rc = fart_fe_proto_read(&rd, &q, &left)) == 1) {
            events++;
            if (rd.r.type >= FART_FE_REC_BLOCK ||
                fart_phy_rx_event(p, &rd.r.u.ev, rd.data, rd.r.len) != 0)
                bad++;
        }
        if (rc < 0) {
            bad++;
            break;
        }
    }
    if (rd.have || rd.in_data)
        bad++; /* a record cut off at the end */
    close(fds[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    p->ops->destroy(p);
    bool same = !bad && WIFEXITED(st) && WEXITSTATUS(st) == 0 &&
                a.n == b.n && memcmp(a.b, b.b, a.n) == 0;
    printf("%u,%zu,%u,%u,%llu,%llu,%s\n", id, n, a.frames, a.ok, events,
           bytes, same ? "identical" : "DIFFERENT");
    if (!same)
        fprintf(stderr, "profile %u: one process %u frames, two %u frames, "
                        "%llu bad records\n", id, a.frames, b.frames, bad);
    free(a.b);
    free(b.b);
    free(data);
    free(x);
    return same ? 0 : 1;
}

int fart_phytest_fesplit(int argc, char **argv)
{
    struct fs_opts o = { .frames = 200, .len = 400, .from = -2, .to = 25,
                         .seed = 1 };
    unsigned profile = 0;
    static const struct option lo[] = {
        { "profile", 1, 0, 'p' }, { "frames", 1, 0, 'n' },
        { "len", 1, 0, 'l' },     { "from", 1, 0, 'f' },
        { "to", 1, 0, 't' },      { "seed", 1, 0, 'S' },
        { "cc", 0, 0, 'c' },      { "capture", 1, 0, 'C' },
        { "iq", 1, 0, 'i' },
        { 0, 0, 0, 0 } };
    int ch;
    optind = 1;
    while ((ch = getopt_long(argc, argv, "", lo, NULL)) != -1) {
        switch (ch) {
        case 'p': profile = (unsigned)atoi(optarg); break;
        case 'n': o.frames = (unsigned)atoi(optarg); break;
        case 'l': o.len = (size_t)atoi(optarg); break;
        case 'f': o.from = atof(optarg); break;
        case 't': o.to = atof(optarg); break;
        case 'S': o.seed = strtoull(optarg, NULL, 0); break;
        case 'c': o.cc = true; break;
        case 'C': o.capture = (float)atof(optarg); break;
        case 'i': o.iq = optarg; break;
        default: return 2;
        }
    }
    if ((o.iq && !profile) || o.len == 0 || o.frames == 0) {
        fprintf(stderr, "fe-split: --iq needs --profile; --len and --frames "
                        "at least 1\n");
        return 2;
    }
    printf("profile,samples,frames,crc_ok,events,bytes,result\n");
    int rc = 0;
    for (unsigned id = 1; id <= fart_phy_profile_count(); id++)
        if (!profile || id == profile)
            rc |= fs_profile(id, &o);
    return rc;
}
