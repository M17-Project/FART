/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Split backend (fart/radio.h): the front end in a second process, the
 * records of fart/fe_proto.h over a socket. The station side only: it
 * reads the records of one block in fart_radio_recv(), gives the events
 * to the sink, and writes TICK, TX and SETTINGS records.
 *
 * The socket is read record by record, the header and then exactly its
 * data, so that no byte of the next block is taken before poll() says it
 * is there.
 *
 * The TICK of a block goes out at the next fart_radio_recv(), not in
 * fart_radio_send(): the process makes the next block as soon as it has
 * the TICK, and settings that the station changes between two blocks (a
 * profile change) must reach it before that block, as they reach the PHY
 * of a station with its own front end. The fd of the radio is an epoll
 * set of the socket and an eventfd that is readable while a TICK waits,
 * so that poll() returns at once then.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "fart/fe_proto.h"
#include "radio_internal.h"

/* The largest data of a record: the events of a long burst, a block of
 * samples, a burst part. */
#define SPLIT_DATA_MAX (1u << 20)

struct radio_split {
    struct fart_radio base;
    int fd;
    int ep_fd, ev_fd;             /* the fd of the radio, see above      */
    bool tick_pending;
    struct fart_fe_rec tick;      /* the TICK of the last block          */
    pid_t pid;
    struct fart_fe_sink sink;
    struct fart_radio_info info;
    struct fart_fe_settings set;
    struct fart_fe_proto_reader rd;
    uint8_t *data;
    uint8_t *raw;                 /* the data of a record as read        */
    uint32_t seq_out;
    fart_sample_t next_index;     /* index of the next BLOCK            */
    fart_sample_t cur_index;      /* index of the block received last   */
    fart_cf32_t *iq;              /* samples of the block, if any       */
    size_t iq_cap;
    float psd[FART_FE_SPECTRUM_N];
    /* the burst that the station hands over */
    uint32_t burst;
    fart_sample_t burst_start;
    uint32_t burst_off;
    struct fart_radio_split_stats st;
};

static struct radio_split *to_split(fart_radio_t *r)
{
    return (struct radio_split *)r;
}

static int write_all(struct radio_split *s, const void *p, size_t n)
{
    const uint8_t *q = p;

    while (n) {
        ssize_t w = send(s->fd, q, n, MSG_NOSIGNAL);

        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0) {
            if (w == 0)
                errno = EPIPE;
            return -1;
        }
        q += w;
        n -= (size_t)w;
        s->st.bytes_out += (uint64_t)w;
    }
    return 0;
}

static int put_rec(struct radio_split *s, const struct fart_fe_rec *r,
                   const void *data)
{
    uint8_t rec[FART_FE_PROTO_RECORD];

    fart_fe_proto_put(r, s->seq_out++, rec);
    if (write_all(s, rec, sizeof(rec)) != 0)
        return -1;
    return r->len ? write_all(s, data, r->len) : 0;
}

static int read_exact(struct radio_split *s, uint8_t *p, size_t n,
                      int timeout_ms)
{
    while (n) {
        struct pollfd pfd = { .fd = s->fd, .events = POLLIN };
        ssize_t got;
        int rc = poll(&pfd, 1, timeout_ms);

        if (rc < 0 && errno == EINTR)
            continue;
        if (rc < 0)
            return -1;
        if (rc == 0) {
            errno = ETIMEDOUT;
            return -1;
        }
        got = recv(s->fd, p, n, 0);
        if (got < 0 && errno == EINTR)
            continue;
        if (got <= 0) {
            errno = got == 0 ? EPIPE : errno;
            return -1;
        }
        p += got;
        n -= (size_t)got;
        s->st.bytes_in += (uint64_t)got;
    }
    return 0;
}

/* The next record with its data into s->rd. 0, or -1 with errno
 * (EPROTO: a record that the reader refuses). */
static int get_rec(struct radio_split *s, int timeout_ms)
{
    uint8_t buf[FART_FE_PROTO_RECORD];
    const uint8_t *p;
    size_t n;
    int rc;

    if (read_exact(s, buf, sizeof(buf), timeout_ms) != 0)
        return -1;
    p = buf;
    n = sizeof(buf);
    rc = fart_fe_proto_read(&s->rd, &p, &n);
    if (rc == 0) {
        /* the header wants data: exactly that many bytes */
        size_t len = s->rd.r.len;

        if (read_exact(s, s->raw, len, timeout_ms) != 0)
            return -1;
        p = s->raw;
        n = len;
        rc = fart_fe_proto_read(&s->rd, &p, &n);
    }
    if (rc != 1) {
        errno = EPROTO;
        return -1;
    }
    return 0;
}

static int split_get_info(fart_radio_t *r, struct fart_radio_info *info)
{
    *info = to_split(r)->info;
    return 0;
}

static int split_fd(fart_radio_t *r)
{
    return to_split(r)->ep_fd;
}

/* The TICK of the last block, if it waits */
static int tick_flush(struct radio_split *s)
{
    uint64_t v;

    if (!s->tick_pending)
        return 0;
    s->tick_pending = false;
    while (read(s->ev_fd, &v, sizeof(v)) == (ssize_t)sizeof(v))
        ;
    return put_rec(s, &s->tick, NULL);
}

/* A TICK that will not go out: a new stream starts with the settings */
static void tick_drop(struct radio_split *s)
{
    uint64_t v;

    s->tick_pending = false;
    while (read(s->ev_fd, &v, sizeof(v)) == (ssize_t)sizeof(v))
        ;
}

/* A TXDONE of the process. */
static void txdone(struct radio_split *s, const struct fart_fe_txdone_rec *t)
{
    s->st.tx_done++;
    if (t->status == FART_FE_TXDONE_CUT)
        s->st.tx_cut++;
    if (t->late) {
        s->st.tx_late++;
        if (t->late > s->st.tx_late_max)
            s->st.tx_late_max = t->late;
    }
}

static int split_recv(fart_radio_t *r, struct fart_radio_block *blk)
{
    struct radio_split *s = to_split(r);
    bool row = false;

    if (tick_flush(s) != 0)
        return -1;
    for (;;) {
        const struct fart_fe_rec *rec = &s->rd.r;

        if (get_rec(s, 10000) != 0)
            return -1;
        if (rec->type < FART_FE_REC_BLOCK) {
            s->st.events++;
            s->st.event_bytes += rec->len;
            s->sink.event(s->sink.user, &rec->u.ev, s->rd.data, rec->len);
            continue;
        }
        switch (rec->type) {
        case FART_FE_REC_SPECTRUM:
            if (rec->u.spectrum.n != FART_FE_SPECTRUM_N ||
                rec->len != FART_FE_SPECTRUM_N * sizeof(float)) {
                errno = EPROTO;
                return -1;
            }
            memcpy(s->psd, s->rd.data, sizeof(s->psd));
            blk->psd_index = rec->u.spectrum.index;
            row = true;
            s->st.rows++;
            continue;
        case FART_FE_REC_TXDONE:
            txdone(s, &rec->u.txdone);
            continue;
        case FART_FE_REC_BLOCK:
            break;
        default:
            errno = EPROTO;
            return -1;
        }
        /* BLOCK: the end of the records of this block */
        const struct fart_fe_block_rec *b = &rec->u.block;

        if (b->index != s->next_index || b->n != s->info.block_len) {
            errno = EPROTO;
            return -1;
        }
        blk->sample_index = b->index;
        blk->blanked = (b->flags & FART_FE_BLOCK_BLANKED) != 0;
        blk->power_db = b->power_db;
        blk->fe_busy = (b->flags & (FART_FE_BLOCK_BUSY | FART_FE_BLOCK_LAG)) != 0;
        blk->psd = row ? s->psd : NULL;
        blk->iq = NULL;
        if (b->flags & FART_FE_BLOCK_SAMPLES) {
            if (rec->len != b->n * sizeof(fart_cf32_t) || b->n > s->iq_cap) {
                errno = EPROTO;
                return -1;
            }
            memcpy(s->iq, s->rd.data, rec->len);
            blk->iq = s->iq;
            s->st.sample_blocks++;
        }
        s->cur_index = b->index;
        s->next_index = b->index + b->n;
        s->st.blocks++;
        return 0;
    }
}

static int split_send(fart_radio_t *r, bool tx_active, const fart_cf32_t *iq)
{
    struct radio_split *s = to_split(r);
    const uint64_t one = 1;

    (void)iq; /* the samples went ahead in TX records */
    if (tick_flush(s) != 0)
        return -1;
    memset(&s->tick, 0, sizeof(s->tick));
    s->tick.type = FART_FE_REC_TICK;
    s->tick.u.tick.index = s->cur_index;
    s->tick.u.tick.flags = tx_active ? FART_FE_TICK_TX : 0;
    s->tick_pending = true;
    return write(s->ev_fd, &one, sizeof(one)) == (ssize_t)sizeof(one) ? 0 : -1;
}

static int split_send_burst(fart_radio_t *r, fart_sample_t start,
                            const fart_cf32_t *iq, size_t n, bool first,
                            bool last)
{
    struct radio_split *s = to_split(r);
    struct fart_fe_rec rec;

    if (first && start != s->next_index) {
        errno = EINVAL;
        return -1;
    }
    if (first) {
        s->burst++;
        s->burst_start = start;
        s->burst_off = 0;
        s->st.tx_bursts++;
    }
    memset(&rec, 0, sizeof(rec));
    rec.type = FART_FE_REC_TX;
    rec.len = (uint32_t)(n * sizeof(*iq));
    rec.u.tx.start = s->burst_start;
    rec.u.tx.burst = s->burst;
    rec.u.tx.offset = s->burst_off;
    rec.u.tx.n = (uint32_t)n;
    rec.u.tx.total = last ? s->burst_off + (uint32_t)n : 0;
    rec.u.tx.form = FART_FE_TX_CF32;
    rec.u.tx.flags = (first ? FART_FE_TX_FIRST : 0) |
                     (last ? FART_FE_TX_LAST : 0);
    s->burst_off += (uint32_t)n;
    if (put_rec(s, &rec, iq) != 0)
        return -1;
    /* the process reports a late start with TXDONE */
    return 0;
}

/* Settings, then INFO when they start a new stream. */
static int settings_send(struct radio_split *s,
                         const struct fart_fe_settings *set, bool wait_info,
                         int timeout_ms)
{
    struct fart_fe_rec rec;

    memset(&rec, 0, sizeof(rec));
    rec.type = FART_FE_REC_SETTINGS;
    rec.u.settings = *set;
    if (put_rec(s, &rec, NULL) != 0)
        return -1;
    s->set = *set;
    if (!wait_info)
        return 0;
    for (;;) {
        /* the records of a block that the process made before it saw the
         * settings belong to the old stream */
        if (get_rec(s, timeout_ms) != 0)
            return -1;
        if (s->rd.r.type == FART_FE_REC_TXDONE)
            txdone(s, &s->rd.r.u.txdone);
        if (s->rd.r.type != FART_FE_REC_INFO)
            continue;
        const struct fart_fe_info_rec *in = &s->rd.r.u.info;
        fart_cf32_t *iq;

        if (!in->sample_rate || !in->block_len ||
            in->block_len > SPLIT_DATA_MAX / sizeof(fart_cf32_t)) {
            errno = EPROTO;
            return -1;
        }
        if (in->block_len > s->iq_cap) {
            iq = realloc(s->iq, in->block_len * sizeof(*iq));
            if (!iq) {
                errno = ENOMEM;
                return -1;
            }
            s->iq = iq;
            s->iq_cap = in->block_len;
        }
        s->info.sample_rate = in->sample_rate;
        s->info.block_len = in->block_len;
        s->info.radio_rate = in->radio_rate;
        s->info.station_id = in->station_id;
        s->info.start_index = in->start_index;
        s->set.sample_rate = in->sample_rate;
        s->set.block_len = in->block_len;
        s->next_index = 0;
        s->cur_index = 0;
        return 0;
    }
}

static bool settings_equal(const struct fart_fe_settings *a,
                           const struct fart_fe_settings *b)
{
    return a->profile == b->profile && a->fe_block == b->fe_block &&
           a->sample_rate == b->sample_rate &&
           a->block_len == b->block_len && a->capture_db == b->capture_db &&
           a->carrier_cancel == b->carrier_cancel && a->eq_ff == b->eq_ff &&
           a->eq_fb == b->eq_fb && a->flags == b->flags &&
           a->spectrum_ms == b->spectrum_ms && a->det == b->det &&
           a->demap == b->demap;
}

static int split_set_fe(fart_radio_t *r, const struct fart_fe_settings *set)
{
    struct radio_split *s = to_split(r);
    /* a new rate or block length is a reopen: the station clock starts
     * again, which only fart_radio_reopen() may do */
    if ((set->sample_rate && set->sample_rate != s->info.sample_rate) ||
        (set->block_len && set->block_len != s->info.block_len)) {
        errno = EINVAL;
        return -1;
    }
    struct fart_fe_settings n = *set;

    n.sample_rate = s->info.sample_rate;
    n.block_len = s->info.block_len;
    if (settings_equal(&n, &s->set))
        return 0;
    return settings_send(s, &n, false, 0);
}

static int split_fe_source(fart_radio_t *r, uint32_t burst, uint16_t src)
{
    struct fart_fe_rec rec;

    memset(&rec, 0, sizeof(rec));
    rec.type = FART_FE_REC_SOURCE;
    rec.u.source.burst = burst;
    rec.u.source.src = src;
    return put_rec(to_split(r), &rec, NULL);
}

static int split_reopen(fart_radio_t **rp, const struct fart_radio_stream *st,
                        fart_radio_reopen_hook hook, void *user)
{
    struct radio_split *s = to_split(*rp);
    struct fart_fe_settings n = s->set;

    (void)hook; /* the process owns the stream of its medium */
    (void)user;
    n.sample_rate = st->sample_rate;
    n.block_len = st->block_len ? st->block_len :
        (uint32_t)((uint64_t)s->info.block_len * st->sample_rate /
                   s->info.sample_rate);
    /* The station reopens with no burst on air, so the last TICK is an
     * idle one, and the process takes the settings of a new rate in its
     * place: it ends that block idle and starts the new stream. */
    if (s->tick_pending && (s->tick.u.tick.flags & FART_FE_TICK_TX)) {
        if (tick_flush(s) != 0)
            return -1;
    }
    tick_drop(s);
    if (settings_send(s, &n, true, 10000) != 0) {
        int e = errno;

        fart_radio_close(*rp);
        *rp = NULL;
        errno = e;
        return -1;
    }
    return 0;
}

static void split_close(fart_radio_t *r)
{
    struct radio_split *s = to_split(r);
    int status;

    if (s->fd >= 0) {
        /* end of input: the process leaves its medium and exits */
        shutdown(s->fd, SHUT_WR);
        for (int i = 0; i < 200; i++) {
            if (waitpid(s->pid, &status, WNOHANG) != 0)
                goto out;
            usleep(10000);
        }
        kill(s->pid, SIGTERM);
        waitpid(s->pid, &status, 0);
out:
        close(s->fd);
    }
    if (s->ep_fd >= 0)
        close(s->ep_fd);
    if (s->ev_fd >= 0)
        close(s->ev_fd);
    free(s->data);
    free(s->raw);
    free(s->iq);
    free(s);
}

static const struct fart_radio_ops split_ops = {
    .get_info = split_get_info,
    .fd = split_fd,
    .recv = split_recv,
    .send = split_send,
    .send_burst = split_send_burst,
    .close = split_close,
    .reopen = split_reopen,
    .set_fe = split_set_fe,
    .fe_source = split_fe_source,
};

fart_radio_t *fart_radio_split_open(const struct fart_radio_split_config *cfg)
{
    struct radio_split *s;
    int sv[2], err;

    if (!cfg || !cfg->command || !*cfg->command || !cfg->sink.event ||
        !cfg->settings || !cfg->settings->sample_rate) {
        errno = EINVAL;
        return NULL;
    }
    s = calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    s->base.ops = &split_ops;
    s->fd = -1;
    s->ep_fd = -1;
    s->ev_fd = -1;
    s->sink = cfg->sink;
    s->data = malloc(SPLIT_DATA_MAX);
    s->raw = malloc(SPLIT_DATA_MAX);
    if (!s->data || !s->raw) {
        free(s->data);
        free(s->raw);
        free(s);
        errno = ENOMEM;
        return NULL;
    }
    fart_fe_proto_reader_init(&s->rd, s->data, SPLIT_DATA_MAX);
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
        err = errno;
        goto fail;
    }
    s->pid = fork();
    if (s->pid < 0) {
        err = errno;
        close(sv[0]);
        close(sv[1]);
        goto fail;
    }
    if (s->pid == 0) {
        /* the socket is stdin and stdout, stderr stays */
        dup2(sv[1], STDIN_FILENO);
        dup2(sv[1], STDOUT_FILENO);
        execl("/bin/sh", "sh", "-c", cfg->command, (char *)NULL);
        _exit(127);
    }
    close(sv[1]);
    s->fd = sv[0];
    s->ev_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    s->ep_fd = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event ev = { .events = EPOLLIN };
    if (s->ev_fd < 0 || s->ep_fd < 0 ||
        (ev.data.fd = s->fd, epoll_ctl(s->ep_fd, EPOLL_CTL_ADD, s->fd, &ev)) != 0 ||
        (ev.data.fd = s->ev_fd, epoll_ctl(s->ep_fd, EPOLL_CTL_ADD, s->ev_fd, &ev)) != 0) {
        err = errno;
        goto fail;
    }
    if (settings_send(s, cfg->settings, true,
                      cfg->open_timeout_ms ? (int)cfg->open_timeout_ms
                                           : 10000) != 0) {
        err = errno;
        goto fail;
    }
    return &s->base;
fail:
    split_close(&s->base);
    errno = err;
    return NULL;
}

int fart_radio_split_get_stats(fart_radio_t *r,
                               struct fart_radio_split_stats *st)
{
    if (!r || r->ops != &split_ops || !st) {
        errno = EINVAL;
        return -1;
    }
    *st = to_split(r)->st;
    return 0;
}
