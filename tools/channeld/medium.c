/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fart-channeld engine. One thread, one event loop. Per block k:
 *
 *   1. send RX_BLOCK(k) to every station that has joined,
 *   2. wait for TX_BLOCK(k) from each of them (serve joins, leaves and
 *      control commands while waiting),
 *   3. mix all TX_BLOCK(k) through the link model into RX_BLOCK(k+1),
 *   4. real-time mode: sleep to the absolute deadline of block k+1.
 *
 * Random processes (noise, fading) use one generator per receiver and per
 * directed link, seeded from the medium seed and the station names. So in
 * free-run mode the output depends only on the seed, the configuration,
 * the block at which each station joined, and what the stations sent.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "chan.h"
#include "fart/chan_proto.h"
#include "medium.h"

#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "the channel protocol code assumes a little-endian host"
#endif

#define MAX_PENDING      16
#define MAX_CTL_CLIENTS  8
#define HELLO_TIMEOUT_MS 5000
#define CTL_BUF          16384
#define WAIT_TICK_MS     50

/* ---- logging ---------------------------------------------------------- */

int ch_log_verbosity = CH_LOG_INFO;
static struct timespec log_t0;

static double ts_sec(const struct timespec *t)
{
    return (double)t->tv_sec + (double)t->tv_nsec * 1e-9;
}

static int64_t ts_ns(const struct timespec *t)
{
    return (int64_t)t->tv_sec * 1000000000ll + t->tv_nsec;
}

static struct timespec ns_ts(int64_t ns)
{
    struct timespec t = { .tv_sec = ns / 1000000000ll,
                          .tv_nsec = ns % 1000000000ll };
    return t;
}

static int64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return ts_ns(&t);
}

void ch_log(int level, const char *fmt, ...)
{
    static const char *tag[] = { "error", "warn", "info", "debug" };
    struct timespec t;
    va_list ap;

    if (level > ch_log_verbosity)
        return;
    clock_gettime(CLOCK_MONOTONIC, &t);
    if (log_t0.tv_sec == 0 && log_t0.tv_nsec == 0)
        log_t0 = t;
    fprintf(stderr, "[%10.3f] channeld %s: ", ts_sec(&t) - ts_sec(&log_t0),
            tag[level < 0 ? 0 : level > 3 ? 3 : level]);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

/* ---- state ------------------------------------------------------------ */

struct station {
    bool used;
    int fd;
    char name[CH_NAME_MAX];
    uint64_t joined_block;   /* first RX block it gets              */
    bool rx_outstanding;     /* RX sent, TX not yet received        */
    bool tx_active;          /* TX of the current block is on       */
    fart_cf32_t *tx;         /* L samples from the station          */
    fart_cf32_t *rx;         /* next RX block                       */
    bool rx_blanked;         /* next RX block is blanked            */
    /* TX history after CFO, for delays and FIR taps:
     * hist[0 .. hist_d) = past samples, hist[hist_d .. hist_d + L) = now */
    fart_cf32_t *hist;
    uint32_t hist_d;
    bool ever_tx;
    uint64_t last_tx_end;    /* medium index after the last TX sample */
    struct ch_station_state ch; /* parameters, oscillator, noise    */
    /* statistics */
    uint64_t rx_blocks, tx_blocks, blanked_blocks, slow_events;
    int64_t rx_sent_ns;
    double wait_sum_us, wait_max_us;
    uint64_t wait_n;
    bool warned_slow;
};


struct pending {
    int fd;
    int64_t since_ns;
};

struct medium {
    struct ch_config *cfg;
    ch_reload_fn reload;
    void *reload_user;
    uint32_t L;
    int listen_fd, ctl_fd;
    struct pending pend[MAX_PENDING];
    unsigned npend;
    int ctl[MAX_CTL_CLIENTS];
    unsigned nctl;
    struct station st[CH_MAX_STATIONS];
    unsigned nst;            /* used slots */
    struct ch_link_state *lk;   /* [CH_MAX_STATIONS * CH_MAX_STATIONS] */
    uint64_t block;          /* current block k */
    bool started, stop;
    int exit_code;
    uint8_t *iobuf;
    size_t iobuf_len;
    fart_cf32_t *sum;        /* sum of TX for the tap */
    FILE *tap;
    /* timing */
    int64_t t0_ns;           /* real-time: deadline of block 0 */
    int64_t block_ns;
    int64_t stats_next_ns;
    int64_t start_ns;
    uint64_t stats_last_block;
    int64_t stats_last_ns;
    /* statistics */
    uint64_t overlap_blocks, busy_blocks, max_tx;
    uint64_t overlaps;          /* times two or more stations started to send at once */
    unsigned prev_ntx;          /* stations that sent in the block before   */
    uint64_t late_blocks, resyncs;
    double lag_last_ms, lag_max_ms, lag_sum_ms;
};

static volatile sig_atomic_t sig_stop, sig_hup, sig_usr1;

static void on_signal(int sig)
{
    if (sig == SIGHUP)
        sig_hup = 1;
    else if (sig == SIGUSR1)
        sig_usr1 = 1;
    else
        sig_stop = 1;
}

/*
 * The handled signals are blocked outside ppoll(). When ppoll() returns
 * ready descriptors, Linux restores that mask without delivering a signal
 * that became pending meanwhile, and a medium that always has a ready
 * descriptor (free run) would never see it. Take such signals here, without
 * waiting, so that a signal is served before the descriptors of the same
 * round, as with an interrupted ppoll().
 */
static void take_pending_signals(void)
{
    static const int sigs[] = { SIGHUP, SIGUSR1, SIGINT, SIGTERM };
    const struct timespec zero = { 0, 0 };
    sigset_t pend, one;

    if (sigpending(&pend) < 0)
        return;
    for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
        if (sigismember(&pend, sigs[i]) != 1)
            continue;
        sigemptyset(&one);
        sigaddset(&one, sigs[i]);
        if (sigtimedwait(&one, NULL, &zero) == sigs[i])
            on_signal(sigs[i]);
    }
}

#define LK(m, i, j) ((m)->lk[(size_t)(i) * CH_MAX_STATIONS + (j)])

/* ---- messages ----------------------------------------------------------- */

static int send_msg(int fd, uint16_t type, uint32_t flags, uint32_t count,
                    uint64_t index, const void *pl, size_t pl_len)
{
    struct fart_chan_hdr h = {
        .magic = FART_CHAN_MAGIC, .version = FART_CHAN_VERSION,
        .type = type, .flags = flags, .count = count, .sample_index = index,
    };
    struct iovec iov[2] = {
        { .iov_base = &h, .iov_len = sizeof(h) },
        { .iov_base = (void *)pl, .iov_len = pl_len },
    };
    struct msghdr msg = { .msg_iov = iov, .msg_iovlen = pl_len ? 2 : 1 };
    ssize_t n;

    do {
        n = sendmsg(fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
    } while (n < 0 && errno == EINTR);
    return n < 0 ? -1 : 0;
}

/* ---- link model --------------------------------------------------------- */

static void link_seed(struct medium *m, unsigned i, unsigned j)
{
    ch_link_seed(&LK(m, i, j), m->cfg->seed, m->st[i].name, m->st[j].name);
}

/* Recompute the effective parameters of all links and stations. */
static void recompute(struct medium *m)
{
    for (unsigned i = 0; i < CH_MAX_STATIONS; i++) {
        struct station *s = &m->st[i];
        struct ch_station_params sp;
        uint32_t need = 0;

        if (!s->used)
            continue;

        ch_config_station(m->cfg, s->name, &sp);
        ch_station_configure(&s->ch, &sp, m->cfg->sample_rate, m->cfg->seed,
                             s->name);
        for (unsigned j = 0; j < CH_MAX_STATIONS; j++) {
            struct ch_link_params lp;
            uint32_t hist;

            if (j == i || !m->st[j].used)
                continue;
            ch_config_link(m->cfg, s->name, m->st[j].name, &lp);
            ch_link_configure(&LK(m, i, j), &lp);
            hist = ch_link_history(&LK(m, i, j));
            if (hist > need)
                need = hist;
        }
        if (need != s->hist_d) {
            fart_cf32_t *h = calloc((size_t)need + m->L, sizeof(*h));
            if (!h) {
                ch_log(CH_LOG_ERR, "out of memory for TX history of %s",
                       s->name);
                continue;
            }
            /* Keep the newest samples so a change does not cut a burst. */
            {
                uint32_t keep = need < s->hist_d ? need : s->hist_d;
                memcpy(h + need - keep, s->hist + s->hist_d - keep,
                       ((size_t)keep + m->L) * sizeof(*h));
            }
            free(s->hist);
            s->hist = h;
            s->hist_d = need;
        }
    }
}

/* ---- stations ------------------------------------------------------------ */

static void station_free(struct station *s)
{
    free(s->tx);
    free(s->rx);
    free(s->hist);
    memset(s, 0, sizeof(*s));
    s->fd = -1;
}

static void station_remove(struct medium *m, unsigned i, uint32_t reason,
                           const char *why)
{
    struct station *s = &m->st[i];
    uint64_t blocks = m->block >= s->joined_block ?
                      m->block - s->joined_block : 0;

    if (!s->used)
        return;
    if (reason != FART_CHAN_BYE_NORMAL)
        send_msg(s->fd, FART_CHAN_BYE, reason, 0, m->block * m->L, NULL, 0);
    close(s->fd);
    ch_log(CH_LOG_INFO,
           "station %s (id %u) left at block %llu: %s; tx %llu of %llu "
           "blocks", s->name, i, (unsigned long long)m->block, why,
           (unsigned long long)s->tx_blocks, (unsigned long long)blocks);
    station_free(s);
    m->nst--;
    recompute(m);
}

static void handle_hello(struct medium *m, unsigned pi)
{
    int fd = m->pend[pi].fd;
    uint8_t buf[sizeof(struct fart_chan_hdr) + sizeof(struct fart_chan_hello) + 8];
    const struct fart_chan_hdr *h = (const void *)buf;
    struct fart_chan_hello hello;
    struct fart_chan_welcome w;
    struct station *s;
    char name[CH_NAME_MAX];
    unsigned slot;
    ssize_t n;

    /* Take it off the pending list first. */
    m->pend[pi] = m->pend[--m->npend];

    n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT | MSG_TRUNC);
    if (n <= 0) {
        close(fd);
        return;
    }
    if ((size_t)n != sizeof(*h) + sizeof(hello) || h->magic != FART_CHAN_MAGIC ||
        h->version != FART_CHAN_VERSION || h->type != FART_CHAN_HELLO) {
        ch_log(CH_LOG_WARN, "bad HELLO (%zd bytes), connection closed", n);
        send_msg(fd, FART_CHAN_BYE, FART_CHAN_BYE_PROTOCOL, 0, 0, NULL, 0);
        close(fd);
        return;
    }
    memcpy(&hello, buf + sizeof(*h), sizeof(hello));
    memcpy(name, hello.name, sizeof(name));
    name[sizeof(name) - 1] = '\0';
    {
        bool ok = name[0] != '\0';
        for (const char *p = name; *p; p++)
            if (*p <= ' ' || *p > '~' || *p == '*' || *p == '=' ||
                *p == '<' || *p == '>')
                ok = false;
        for (unsigned i = 0; ok && i < CH_MAX_STATIONS; i++)
            if (m->st[i].used && !strcmp(m->st[i].name, name))
                ok = false;
        if (!ok) {
            ch_log(CH_LOG_WARN, "HELLO refused: station name '%s' invalid "
                   "or in use", name);
            send_msg(fd, FART_CHAN_BYE, FART_CHAN_BYE_NAME, 0, 0, NULL, 0);
            close(fd);
            return;
        }
    }
    if (m->nst >= m->cfg->max_stations) {
        ch_log(CH_LOG_WARN, "HELLO from %s refused: medium full (%u)", name,
               m->cfg->max_stations);
        send_msg(fd, FART_CHAN_BYE, FART_CHAN_BYE_FULL, 0, 0, NULL, 0);
        close(fd);
        return;
    }
    for (slot = 0; slot < CH_MAX_STATIONS && m->st[slot].used; slot++)
        ;
    s = &m->st[slot];
    memset(s, 0, sizeof(*s));
    s->tx = calloc(m->L, sizeof(fart_cf32_t));
    s->rx = calloc(m->L, sizeof(fart_cf32_t));
    s->hist = calloc(m->L, sizeof(fart_cf32_t));
    if (!s->tx || !s->rx || !s->hist) {
        station_free(s);
        close(fd);
        return;
    }
    s->used = true;
    s->fd = fd;
    snprintf(s->name, sizeof(s->name), "%s", name);
    /* RX(block) may be sent already, RX(block + 1) is not mixed yet. */
    s->joined_block = m->block + 1;
    ch_station_seed(&s->ch, m->cfg->seed, name);
    for (unsigned j = 0; j < CH_MAX_STATIONS; j++) {
        if (j == slot || !m->st[j].used)
            continue;
        link_seed(m, slot, j);
        link_seed(m, j, slot);
    }
    m->nst++;
    recompute(m);

    memset(&w, 0, sizeof(w));
    w.station_id = slot;
    w.sample_rate = m->cfg->sample_rate;
    w.block_len = m->L;
    w.start_index = s->joined_block * m->L;
    if (send_msg(fd, FART_CHAN_WELCOME, 0, 0, 0, &w, sizeof(w)) < 0) {
        station_remove(m, slot, FART_CHAN_BYE_NORMAL, "WELCOME failed");
        return;
    }
    ch_log(CH_LOG_INFO, "station %s joined as id %u, first block %llu "
           "(%u stations)", name, slot, (unsigned long long)s->joined_block,
           m->nst);
}

/* A message from an active station. */
static void handle_station(struct medium *m, unsigned i)
{
    struct station *s = &m->st[i];
    const struct fart_chan_hdr *h = (const void *)m->iobuf;
    ssize_t n;

    n = recv(s->fd, m->iobuf, m->iobuf_len, MSG_DONTWAIT | MSG_TRUNC);
    if (n < 0 && (errno == EAGAIN || errno == EINTR))
        return;
    if (n <= 0) {
        station_remove(m, i, FART_CHAN_BYE_NORMAL,
                       n == 0 ? "disconnected" : strerror(errno));
        return;
    }
    if ((size_t)n < sizeof(*h) || (size_t)n > m->iobuf_len ||
        h->magic != FART_CHAN_MAGIC || h->version != FART_CHAN_VERSION) {
        station_remove(m, i, FART_CHAN_BYE_PROTOCOL, "bad message");
        return;
    }
    if (h->type == FART_CHAN_BYE) {
        station_remove(m, i, FART_CHAN_BYE_NORMAL, "BYE");
        return;
    }
    if (h->type != FART_CHAN_TX_BLOCK || !s->rx_outstanding ||
        h->sample_index != m->block * m->L) {
        ch_log(CH_LOG_WARN, "station %s: unexpected message type %u index "
               "%llu (block %llu)", s->name, h->type,
               (unsigned long long)h->sample_index,
               (unsigned long long)m->block);
        station_remove(m, i, FART_CHAN_BYE_PROTOCOL, "protocol error");
        return;
    }
    if (h->flags & FART_CHAN_F_TX_ACTIVE) {
        if (h->count != m->L ||
            (size_t)n != sizeof(*h) + (size_t)m->L * sizeof(fart_cf32_t)) {
            station_remove(m, i, FART_CHAN_BYE_PROTOCOL, "bad TX size");
            return;
        }
        memcpy(s->tx, m->iobuf + sizeof(*h), m->L * sizeof(fart_cf32_t));
        s->tx_active = true;
    } else {
        if (h->count != 0) {
            station_remove(m, i, FART_CHAN_BYE_PROTOCOL, "bad TX size");
            return;
        }
        s->tx_active = false;
    }
    s->rx_outstanding = false;
    {
        double us = (double)(now_ns() - s->rx_sent_ns) * 1e-3;
        s->wait_sum_us += us;
        s->wait_n++;
        if (us > s->wait_max_us)
            s->wait_max_us = us;
        if (s->warned_slow)
            ch_log(CH_LOG_INFO, "station %s answered block %llu after "
                   "%.1f ms", s->name, (unsigned long long)m->block,
                   us * 1e-3);
        s->warned_slow = false;
    }
}

/* ---- statistics ------------------------------------------------------- */

static size_t format_stats(struct medium *m, char *buf, size_t len)
{
    size_t o = 0;
    double fs = m->cfg->sample_rate;
    double t_med = (double)m->block * m->L / fs;
    double t_wall = (double)(now_ns() - m->start_ns) * 1e-9;

#define OUT(...) do { if (o < len) o += (size_t)snprintf(buf + o, len - o, __VA_ARGS__); } while (0)
    OUT("block %llu, medium time %.3f s, wall %.3f s, mode %s, %u stations\n",
        (unsigned long long)m->block, t_med, t_wall,
        m->cfg->mode == CH_MODE_REALTIME ? "realtime" : "freerun", m->nst);
    OUT("busy blocks %llu, overlap blocks (>1 TX) %llu, overlaps %llu, max TX at once %llu\n",
        (unsigned long long)m->busy_blocks,
        (unsigned long long)m->overlap_blocks, (unsigned long long)m->overlaps,
        (unsigned long long)m->max_tx);
    if (m->cfg->mode == CH_MODE_REALTIME)
        OUT("lag last %.3f ms, max %.3f ms, late blocks %llu, resyncs %llu\n",
            m->lag_last_ms, m->lag_max_ms, (unsigned long long)m->late_blocks,
            (unsigned long long)m->resyncs);
    OUT("%-3s %-16s %10s %10s %8s %9s %9s %10s %5s\n", "id", "name", "joined",
        "tx_blocks", "airtime", "blanked", "wait_avg", "wait_max", "slow");
    for (unsigned i = 0; i < CH_MAX_STATIONS; i++) {
        struct station *s = &m->st[i];
        uint64_t nb;
        if (!s->used)
            continue;
        nb = m->block >= s->joined_block ? m->block - s->joined_block : 0;
        OUT("%-3u %-16s %10llu %10llu %7.2f%% %9llu %7.1fus %8.1fus %5llu\n",
            i, s->name, (unsigned long long)s->joined_block,
            (unsigned long long)s->tx_blocks,
            nb ? 100.0 * (double)s->tx_blocks / (double)nb : 0.0,
            (unsigned long long)s->blanked_blocks,
            s->wait_n ? s->wait_sum_us / (double)s->wait_n : 0.0,
            s->wait_max_us, (unsigned long long)s->slow_events);
    }
#undef OUT
    return o < len ? o : len - 1;
}

static void print_stats(struct medium *m)
{
    char buf[CTL_BUF];
    int64_t now = now_ns();
    double dt = (double)(now - m->stats_last_ns) * 1e-9;

    format_stats(m, buf, sizeof(buf));
    if (dt > 0)
        ch_log(CH_LOG_INFO, "stats (%.0f blocks/s since last report):\n%s",
               (double)(m->block - m->stats_last_block) / dt, buf);
    else
        ch_log(CH_LOG_INFO, "stats:\n%s", buf);
    m->stats_last_block = m->block;
    m->stats_last_ns = now;
}

/* ---- control commands --------------------------------------------------- */

static int do_reload(struct medium *m, char *err, size_t errlen)
{
    struct ch_config n;

    if (!m->reload) {
        snprintf(err, errlen, "no configuration to reload");
        return -1;
    }
    if (m->reload(m->reload_user, &n, err, errlen) < 0)
        return -1;
    ch_config_free(m->cfg);
    m->cfg->links = n.links;
    m->cfg->nlinks = n.nlinks;
    m->cfg->links_cap = n.links_cap;
    m->cfg->stations = n.stations;
    m->cfg->nstations = n.nstations;
    m->cfg->stations_cap = n.stations_cap;
    m->cfg->noise_dbfs = n.noise_dbfs;
    m->cfg->stats_interval_s = n.stats_interval_s;
    m->cfg->slow_warn_ms = n.slow_warn_ms;
    m->cfg->station_timeout_ms = n.station_timeout_ms;
    m->cfg->resync_ms = n.resync_ms;
    recompute(m);
    ch_log(CH_LOG_INFO, "configuration reloaded (%zu link rules, %zu station "
           "rules)", m->cfg->nlinks, m->cfg->nstations);
    return 0;
}

static size_t format_links(struct medium *m, char *buf, size_t len)
{
    size_t o = 0;

#define OUT(...) do { if (o < len) o += (size_t)snprintf(buf + o, len - o, __VA_ARGS__); } while (0)
    for (unsigned i = 0; i < CH_MAX_STATIONS; i++) {
        if (!m->st[i].used)
            continue;
        OUT("station %s: cfo_hz %.3f noise_dbfs %.1f", m->st[i].name,
            m->st[i].ch.sp.cfo_hz,
            isnan(m->st[i].ch.sp.noise_dbfs) ? m->cfg->noise_dbfs :
                                            m->st[i].ch.sp.noise_dbfs);
        if (m->st[i].ch.sp.impulse_rate_hz > 0.0)
            OUT(" impulse_rate_hz %.3f impulse_us %.1f impulse_dbfs %.1f "
                "pulses %llu", m->st[i].ch.sp.impulse_rate_hz,
                m->st[i].ch.sp.impulse_us, m->st[i].ch.sp.impulse_dbfs,
                (unsigned long long)m->st[i].ch.imp_pulses);
        if (isfinite(m->st[i].ch.sp.qrm_dbfs))
            OUT(" qrm_dbfs %.1f qrm_kind %s qrm_offset_hz %.1f qrm_on_ms "
                "%.1f qrm_period_ms %.1f qrm_samples %llu",
                m->st[i].ch.sp.qrm_dbfs,
                m->st[i].ch.sp.qrm_kind == CH_QRM_NOISE ? "noise" :
                m->st[i].ch.sp.qrm_kind == CH_QRM_FM ? "fm" : "carrier",
                m->st[i].ch.sp.qrm_offset_hz, m->st[i].ch.sp.qrm_on_ms,
                m->st[i].ch.sp.qrm_period_ms,
                (unsigned long long)m->st[i].ch.qrm_samples);
        OUT("\n");
    }
    for (unsigned i = 0; i < CH_MAX_STATIONS; i++) {
        for (unsigned j = 0; j < CH_MAX_STATIONS; j++) {
            struct ch_link_state *l;
            if (i == j || !m->st[i].used || !m->st[j].used)
                continue;
            l = &LK(m, i, j);
            OUT("link %s -> %s: gain_db %.2f delay %u taps %u fading %s",
                m->st[i].name, m->st[j].name, l->p.gain_db, l->p.delay,
                l->p.ntaps, l->p.fading == CH_FADE_GE ? "ge" :
                l->p.fading == CH_FADE_RAYLEIGH ? "rayleigh" :
                l->p.fading == CH_FADE_RICE ? "rice" : "none");
            if (l->cplx || l->p.ramp_ms > 0)
                OUT(" now %.2f dB", 20.0 * log10(cabsf(l->gain) + 1e-30));
            if (l->p.fading == CH_FADE_GE)
                OUT(" (%s, bad blocks %llu)", l->bad ? "bad" : "good",
                    (unsigned long long)l->bad_blocks);
            OUT("\n");
        }
    }
#undef OUT
    return o < len ? o : len - 1;
}

/* Split into words; returns count. Modifies s. */
static int split_words(char *s, char **w, int max)
{
    int n = 0;
    char *save = NULL;

    for (char *t = strtok_r(s, " \t\r\n", &save); t && n < max;
         t = strtok_r(NULL, " \t\r\n", &save))
        w[n++] = t;
    return n;
}

/* Apply "key=value" words to rules. Handles "for_ms=N" for links. */
static int apply_kv(struct medium *m, char **w, int nw, struct ch_link_rule *a,
                    struct ch_link_rule *b, struct ch_station_rule *st,
                    char *err, size_t errlen)
{
    for (int i = 0; i < nw; i++) {
        char *eq = strchr(w[i], '=');
        if (!eq) {
            snprintf(err, errlen, "expected key=value, got '%s'", w[i]);
            return -1;
        }
        *eq = '\0';
        if (a && !strcmp(w[i], "for_ms")) {
            char *end;
            double ms = strtod(eq + 1, &end);
            uint64_t nb;
            if (*end || !(ms > 0)) {
                snprintf(err, errlen, "bad for_ms");
                return -1;
            }
            nb = (uint64_t)ceil(ms * 1e-3 * m->cfg->sample_rate / m->L);
            a->expire_block = m->block + nb;
            if (b)
                b->expire_block = a->expire_block;
            continue;
        }
        if (a && ch_link_rule_set(a, w[i], eq + 1, err, errlen) < 0)
            return -1;
        if (b && ch_link_rule_set(b, w[i], eq + 1, err, errlen) < 0)
            return -1;
        if (st && ch_station_rule_set(st, w[i], eq + 1, err, errlen) < 0)
            return -1;
    }
    return 0;
}

static const char ctl_help[] =
    "commands:\n"
    "  stats                         statistics\n"
    "  show                          effective station and link parameters\n"
    "  block                         current block and sample index\n"
    "  link A -> B key=value ...     runtime link rule (also A <-> B, * = any)\n"
    "      keys: gain_db delay fir fading ge_good_ms ge_bad_ms ge_bad_db\n"
    "            doppler_hz rice_k ramp_db ramp_ms ramp_start_ms\n"
    "            for_ms=N (rule ends after N ms of medium time)\n"
    "  link A -> B restore           remove runtime rules of this link\n"
    "  station A key=value ...       runtime station rule (cfo_hz, noise_dbfs,\n"
    "                                front end: lo_leak_i, lo_leak_q,\n"
    "                                tx_iq_gain_db, tx_iq_phase_deg,\n"
    "                                rx_iq_gain_db, rx_iq_phase_deg, rx_dc_i,\n"
    "                                rx_dc_q, phase_noise_dbc,\n"
    "                                impulsive noise: impulse_rate_hz,\n"
    "                                impulse_us, impulse_dbfs;\n"
    "                                a foreign transmitter: qrm_dbfs,\n"
    "                                qrm_kind carrier|fm|noise, qrm_offset_hz,\n"
    "                                qrm_dev_hz, qrm_on_ms, qrm_period_ms)\n"
    "  noise DBFS|none               medium noise floor\n"
    "  restore                       remove all runtime rules\n"
    "  reload                        reload the configuration file\n"
    "  quit                          stop the medium\n";

static void ctl_exec(struct medium *m, char *cmd, char *out, size_t outlen)
{
    char *w[64];
    char err[256] = "";
    char copy[1024];
    int nw;

    snprintf(copy, sizeof(copy), "%s", cmd);
    nw = split_words(cmd, w, 64);
    if (nw == 0 || !strcmp(w[0], "help")) {
        snprintf(out, outlen, "ok\n%s", ctl_help);
        return;
    }
    if (!strcmp(w[0], "stats")) {
        size_t o = (size_t)snprintf(out, outlen, "ok\n");
        format_stats(m, out + o, outlen - o);
        return;
    }
    if (!strcmp(w[0], "show")) {
        size_t o = (size_t)snprintf(out, outlen, "ok\n");
        format_links(m, out + o, outlen - o);
        return;
    }
    if (!strcmp(w[0], "block")) {
        snprintf(out, outlen, "ok %llu %llu\n", (unsigned long long)m->block,
                 (unsigned long long)(m->block * m->L));
        return;
    }
    if (!strcmp(w[0], "quit") || !strcmp(w[0], "stop")) {
        m->stop = true;
        snprintf(out, outlen, "ok\n");
        return;
    }
    if (!strcmp(w[0], "reload")) {
        if (do_reload(m, err, sizeof(err)) < 0)
            snprintf(out, outlen, "error: %s\n", err);
        else
            snprintf(out, outlen, "ok\n");
        return;
    }
    if (!strcmp(w[0], "restore")) {
        ch_config_drop_runtime(m->cfg, NULL, NULL);
        recompute(m);
        ch_log(CH_LOG_INFO, "control: all runtime rules removed");
        snprintf(out, outlen, "ok\n");
        return;
    }
    if (!strcmp(w[0], "noise") && nw == 2) {
        double db;
        if (ch_parse_db(w[1], &db) < 0) {
            snprintf(out, outlen, "error: bad noise value\n");
            return;
        }
        m->cfg->noise_dbfs = db;
        ch_log(CH_LOG_INFO, "control: noise floor %.1f dBFS", db);
        snprintf(out, outlen, "ok\n");
        return;
    }
    if (!strcmp(w[0], "station") && nw >= 3) {
        struct ch_station_rule *r = ch_config_add_station(m->cfg, w[1], true);
        if (!r || apply_kv(m, w + 2, nw - 2, NULL, NULL, r, err,
                           sizeof(err)) < 0) {
            if (r)
                m->cfg->nstations--;
            snprintf(out, outlen, "error: %s\n", err[0] ? err : "no memory");
            return;
        }
        recompute(m);
        ch_log(CH_LOG_INFO, "control: %s", copy);
        snprintf(out, outlen, "ok\n");
        return;
    }
    if (!strcmp(w[0], "link")) {
        /* Rebuild the spec from the words after "link". */
        char spec[256] = "", src[CH_NAME_MAX], dst[CH_NAME_MAX];
        bool both;
        int k = 1, used;
        struct ch_link_rule *a, *b = NULL;

        /* Words until the one after the arrow. */
        for (; k < nw; k++) {
            strncat(spec, w[k], sizeof(spec) - strlen(spec) - 2);
            strcat(spec, " ");
            if (ch_parse_link_spec(spec, src, dst, &both) > 0) {
                k++;
                break;
            }
        }
        used = ch_parse_link_spec(spec, src, dst, &both);
        if (used <= 0) {
            snprintf(out, outlen, "error: bad link spec, use A -> B or "
                     "A <-> B\n");
            return;
        }
        if (k < nw && !strcmp(w[k], "restore")) {
            ch_config_drop_runtime(m->cfg, src, dst);
            if (both)
                ch_config_drop_runtime(m->cfg, dst, src);
            recompute(m);
            ch_log(CH_LOG_INFO, "control: %s", copy);
            snprintf(out, outlen, "ok\n");
            return;
        }
        if (k >= nw) {
            snprintf(out, outlen, "error: no key=value given\n");
            return;
        }
        a = ch_config_add_link(m->cfg, src, dst, true);
        if (a && both) {
            size_t ia = (size_t)(a - m->cfg->links);
            b = ch_config_add_link(m->cfg, dst, src, true);
            a = &m->cfg->links[ia]; /* realloc may move it */
        }
        if (!a || (both && !b)) {
            snprintf(out, outlen, "error: no memory\n");
            return;
        }
        if (apply_kv(m, w + k, nw - k, a, b, NULL, err, sizeof(err)) < 0) {
            m->cfg->nlinks -= both ? 2 : 1;
            snprintf(out, outlen, "error: %s\n", err);
            return;
        }
        recompute(m);
        ch_log(CH_LOG_INFO, "control: %s", copy);
        snprintf(out, outlen, "ok\n");
        return;
    }
    snprintf(out, outlen, "error: unknown command '%s' (try help)\n", w[0]);
}

static void handle_ctl_client(struct medium *m, unsigned ci)
{
    char cmd[1024], *out;
    int fd = m->ctl[ci];
    ssize_t n = recv(fd, cmd, sizeof(cmd) - 1, MSG_DONTWAIT);

    if (n < 0 && (errno == EAGAIN || errno == EINTR))
        return;
    if (n <= 0) {
        close(fd);
        m->ctl[ci] = m->ctl[--m->nctl];
        return;
    }
    cmd[n] = '\0';
    out = malloc(CTL_BUF);
    if (!out)
        return;
    ctl_exec(m, cmd, out, CTL_BUF);
    send(fd, out, strlen(out), MSG_NOSIGNAL | MSG_DONTWAIT);
    free(out);
}

/* Drop runtime link rules whose time has come. */
static void expire_rules(struct medium *m)
{
    bool changed = false;
    size_t o = 0;

    for (size_t i = 0; i < m->cfg->nlinks; i++) {
        struct ch_link_rule *r = &m->cfg->links[i];
        if (r->runtime && r->expire_block && r->expire_block <= m->block) {
            ch_log(CH_LOG_INFO, "control: timed rule %s -> %s ended",
                   r->src, r->dst);
            changed = true;
            continue;
        }
        m->cfg->links[o++] = *r;
    }
    m->cfg->nlinks = o;
    if (changed)
        recompute(m);
}

/* ---- event loop --------------------------------------------------------- */

static void service_signals(struct medium *m)
{
    if (sig_stop) {
        m->stop = true;
        sig_stop = 0;
    }
    if (sig_hup) {
        char err[256];
        sig_hup = 0;
        if (do_reload(m, err, sizeof(err)) < 0)
            ch_log(CH_LOG_ERR, "reload failed: %s", err);
    }
    if (sig_usr1) {
        sig_usr1 = 0;
        print_stats(m);
    }
}

/*
 * Wait for events up to `timeout_ns` (< 0: forever) and serve them.
 * Returns after one round of events or the timeout.
 */
static void wait_events(struct medium *m, int64_t timeout_ns)
{
    struct pollfd pfd[2 + MAX_PENDING + MAX_CTL_CLIENTS + CH_MAX_STATIONS];
    int kind[sizeof(pfd) / sizeof(pfd[0])], idx[sizeof(pfd) / sizeof(pfd[0])];
    unsigned n = 0;
    struct timespec ts, *tsp = NULL;
    sigset_t mask;
    int rc;

    if (m->listen_fd >= 0) {
        pfd[n] = (struct pollfd){ .fd = m->listen_fd, .events = POLLIN };
        kind[n] = 0, idx[n++] = 0;
    }
    if (m->ctl_fd >= 0) {
        pfd[n] = (struct pollfd){ .fd = m->ctl_fd, .events = POLLIN };
        kind[n] = 1, idx[n++] = 0;
    }
    for (unsigned i = 0; i < m->npend; i++) {
        pfd[n] = (struct pollfd){ .fd = m->pend[i].fd, .events = POLLIN };
        kind[n] = 2, idx[n++] = (int)i;
    }
    for (unsigned i = 0; i < m->nctl; i++) {
        pfd[n] = (struct pollfd){ .fd = m->ctl[i], .events = POLLIN };
        kind[n] = 3, idx[n++] = (int)i;
    }
    for (unsigned i = 0; i < CH_MAX_STATIONS; i++) {
        if (!m->st[i].used)
            continue;
        pfd[n] = (struct pollfd){ .fd = m->st[i].fd, .events = POLLIN };
        kind[n] = 4, idx[n++] = (int)i;
    }
    if (timeout_ns >= 0) {
        ts = ns_ts(timeout_ns);
        tsp = &ts;
    }
    sigemptyset(&mask);
    rc = ppoll(pfd, n, tsp, &mask);
    if (rc < 0) {
        if (errno != EINTR)
            ch_log(CH_LOG_ERR, "ppoll: %s", strerror(errno));
        service_signals(m);
        return;
    }
    take_pending_signals();
    service_signals(m);
    if (rc == 0 || m->stop)
        return;

    /* Serve in reverse order of list removal safety: stations first (by
     * slot, stable), then control clients and pending, both of which can
     * swap-remove, so walk them from the end. */
    for (unsigned k = 0; k < n; k++) {
        if (kind[k] == 4 && (pfd[k].revents & (POLLIN | POLLHUP | POLLERR)))
            if (m->st[idx[k]].used && m->st[idx[k]].fd == pfd[k].fd)
                handle_station(m, (unsigned)idx[k]);
    }
    for (unsigned k = n; k-- > 0;) {
        if (kind[k] == 3 && (pfd[k].revents & (POLLIN | POLLHUP | POLLERR)))
            handle_ctl_client(m, (unsigned)idx[k]);
    }
    for (unsigned k = n; k-- > 0;) {
        if (kind[k] == 2 && (pfd[k].revents & (POLLIN | POLLHUP | POLLERR)))
            handle_hello(m, (unsigned)idx[k]);
    }
    for (unsigned k = 0; k < n; k++) {
        if (kind[k] == 0 && (pfd[k].revents & POLLIN)) {
            int fd = accept4(m->listen_fd, NULL, NULL, SOCK_CLOEXEC);
            if (fd < 0)
                continue;
            if (m->npend >= MAX_PENDING) {
                close(fd);
                continue;
            }
            m->pend[m->npend++] = (struct pending){ fd, now_ns() };
        }
        if (kind[k] == 1 && (pfd[k].revents & POLLIN)) {
            int fd = accept4(m->ctl_fd, NULL, NULL, SOCK_CLOEXEC);
            if (fd < 0)
                continue;
            if (m->nctl >= MAX_CTL_CLIENTS) {
                close(fd);
                continue;
            }
            m->ctl[m->nctl++] = fd;
        }
    }
    /* Drop connections that never said HELLO. */
    for (unsigned i = m->npend; i-- > 0;) {
        if (now_ns() - m->pend[i].since_ns > HELLO_TIMEOUT_MS * 1000000ll) {
            close(m->pend[i].fd);
            m->pend[i] = m->pend[--m->npend];
        }
    }
}

static void maybe_stats(struct medium *m)
{
    int64_t now;

    if (m->cfg->stats_interval_s <= 0)
        return;
    now = now_ns();
    if (now >= m->stats_next_ns) {
        print_stats(m);
        m->stats_next_ns = now + (int64_t)(m->cfg->stats_interval_s * 1e9);
    }
}

/* Phase 1: send RX(k) to every joined station. */
static void send_rx(struct medium *m)
{
    for (unsigned i = 0; i < CH_MAX_STATIONS; i++) {
        struct station *s = &m->st[i];
        int rc;

        if (!s->used || s->joined_block > m->block)
            continue;
        if (s->rx_blanked)
            rc = send_msg(s->fd, FART_CHAN_RX_BLOCK, FART_CHAN_F_RX_BLANKED,
                          0, m->block * m->L, NULL, 0);
        else
            rc = send_msg(s->fd, FART_CHAN_RX_BLOCK, 0, m->L,
                          m->block * m->L, s->rx,
                          (size_t)m->L * sizeof(fart_cf32_t));
        if (rc < 0) {
            station_remove(m, i, FART_CHAN_BYE_NORMAL,
                           errno == EAGAIN ? "socket full" : strerror(errno));
            continue;
        }
        s->rx_blocks++;
        s->rx_outstanding = true;
        s->tx_active = false;
        s->rx_sent_ns = now_ns();
        s->warned_slow = false;
    }
}

static bool all_answered(struct medium *m)
{
    for (unsigned i = 0; i < CH_MAX_STATIONS; i++)
        if (m->st[i].used && m->st[i].rx_outstanding)
            return false;
    return true;
}

/* Phase 2: wait for TX(k) from every joined station. */
static void wait_tx(struct medium *m)
{
    while (!m->stop && !all_answered(m)) {
        int64_t now;

        wait_events(m, (int64_t)WAIT_TICK_MS * 1000000ll);
        service_signals(m);
        maybe_stats(m);
        now = now_ns();
        for (unsigned i = 0; i < CH_MAX_STATIONS; i++) {
            struct station *s = &m->st[i];
            int64_t waited_ms;
            if (!s->used || !s->rx_outstanding)
                continue;
            waited_ms = (now - s->rx_sent_ns) / 1000000ll;
            if (m->cfg->station_timeout_ms &&
                waited_ms >= m->cfg->station_timeout_ms) {
                station_remove(m, i, FART_CHAN_BYE_TIMEOUT, "timeout");
                continue;
            }
            if (m->cfg->slow_warn_ms && !s->warned_slow &&
                waited_ms >= m->cfg->slow_warn_ms) {
                s->warned_slow = true;
                s->slow_events++;
                ch_log(CH_LOG_WARN, "station %s slow: no TX for block %llu "
                       "after %lld ms, medium waits", s->name,
                       (unsigned long long)m->block, (long long)waited_ms);
            }
        }
    }
}

static void tap_write(struct medium *m, const fart_cf32_t *x)
{
    if (!m->tap)
        return;
    if (fwrite(x, sizeof(fart_cf32_t), m->L, m->tap) != m->L) {
        ch_log(CH_LOG_ERR, "tap write failed, tap closed");
        fclose(m->tap);
        m->tap = NULL;
    }
}

/* Phase 3: mix TX(k) into RX(k+1). */
static void mix(struct medium *m)
{
    const uint32_t L = m->L;
    const uint64_t base = m->block * L;
    unsigned ntx = 0;
    bool tap_sum = m->tap && !strcmp(m->cfg->tap_station, "sum");
    bool tapped = false;

    /* Transmitters: CFO and history. */
    if (tap_sum)
        memset(m->sum, 0, L * sizeof(fart_cf32_t));
    for (unsigned i = 0; i < CH_MAX_STATIONS; i++) {
        struct station *s = &m->st[i];
        fart_cf32_t *x;
        bool active;

        if (!s->used)
            continue;
        if (s->hist_d)
            memmove(s->hist, s->hist + L, s->hist_d * sizeof(fart_cf32_t));
        x = s->hist + s->hist_d;
        active = s->joined_block <= m->block && s->tx_active;
        if (active) {
            memcpy(x, s->tx, L * sizeof(fart_cf32_t));
            ch_station_tx(&s->ch, x, L, m->cfg->sample_rate);
            if (tap_sum)
                for (uint32_t n = 0; n < L; n++)
                    m->sum[n] += x[n];
            s->ever_tx = true;
            s->last_tx_end = base + L;
            s->tx_blocks++;
            ntx++;
        } else {
            memset(x, 0, L * sizeof(fart_cf32_t));
        }
        /* The oscillator runs also when the station does not transmit. */
        ch_station_tick(&s->ch, L, m->cfg->sample_rate);
    }
    if (ntx > 0)
        m->busy_blocks++;
    if (ntx > 1)
        m->overlap_blocks++;
    if (ntx > 1 && m->prev_ntx <= 1)
        m->overlaps++;
    m->prev_ntx = ntx;
    if (ntx > m->max_tx)
        m->max_tx = ntx;
    if (tap_sum) {
        tap_write(m, m->sum);
        tapped = true;
    }

    /* Fading processes advance once per block for every link. */
    for (unsigned i = 0; i < CH_MAX_STATIONS; i++)
        for (unsigned j = 0; j < CH_MAX_STATIONS; j++)
            if (i != j && m->st[i].used && m->st[j].used)
                ch_link_step(&LK(m, i, j), m->block, L,
                             m->cfg->sample_rate);

    /* Receivers. */
    for (unsigned j = 0; j < CH_MAX_STATIONS; j++) {
        struct station *r = &m->st[j];
        fart_cf32_t *y = r->rx;
        double nf;

        if (!r->used)
            continue;
        r->rx_blanked = r->joined_block <= m->block && r->tx_active;
        if (r->rx_blanked) {
            r->blanked_blocks++;
            if (m->tap && !tapped && !strcmp(m->cfg->tap_station, r->name)) {
                memset(m->sum, 0, L * sizeof(fart_cf32_t));
                tap_write(m, m->sum);
                tapped = true;
            }
            continue;
        }
        memset(y, 0, L * sizeof(fart_cf32_t));
        for (unsigned i = 0; i < CH_MAX_STATIONS; i++) {
            struct station *s = &m->st[i];
            struct ch_link_state *l;
            fart_cf32_t a;
            uint32_t nt, d;

            if (i == j || !s->used || !s->ever_tx)
                continue;
            l = &LK(m, i, j);
            a = ch_link_block_gain(l);
            if (a == 0.0f)
                continue;
            nt = l->p.ntaps ? l->p.ntaps : 1;
            d = l->p.delay;
            /* Oldest sample used: base - d - (nt - 1). Skip a quiet TX. */
            if ((int64_t)base - (int64_t)d - (int64_t)(nt - 1) >=
                (int64_t)s->last_tx_end)
                continue;
            ch_link_add(l, a, s->hist + s->hist_d, y, L);
        }
        nf = isnan(r->ch.sp.noise_dbfs) ? m->cfg->noise_dbfs
                                        : r->ch.sp.noise_dbfs;
        ch_station_rx(&r->ch, y, L, m->cfg->sample_rate, base + L, nf);
        if (m->tap && !tapped && !strcmp(m->cfg->tap_station, r->name)) {
            tap_write(m, y);
            tapped = true;
        }
    }
    if (m->tap && !tapped) {
        /* Tapped station not connected: keep the time axis with zeros. */
        memset(m->sum, 0, L * sizeof(fart_cf32_t));
        tap_write(m, m->sum);
    }
}

/* Phase 4 (real-time): sleep to the deadline of the current block. */
static void pace(struct medium *m)
{
    int64_t deadline = m->t0_ns + (int64_t)m->block * m->block_ns;
    int64_t now = now_ns();

    if (now > deadline) {
        double lag = (double)(now - deadline) * 1e-6;
        m->lag_last_ms = lag;
        m->lag_sum_ms += lag;
        if (lag > m->lag_max_ms)
            m->lag_max_ms = lag;
        m->late_blocks++;
        if (m->cfg->resync_ms && lag > m->cfg->resync_ms) {
            ch_log(CH_LOG_WARN, "real-time lag %.1f ms > %u ms at block "
                   "%llu: clock resync", lag, m->cfg->resync_ms,
                   (unsigned long long)m->block);
            m->t0_ns += now - deadline;
            m->resyncs++;
        }
        return;
    }
    m->lag_last_ms = 0.0;
    /* Serve events while the deadline is far, then sleep exactly. */
    while (!m->stop && deadline - now > 300000) {
        wait_events(m, deadline - now - 200000);
        service_signals(m);
        now = now_ns();
    }
    if (!m->stop) {
        struct timespec ts = ns_ts(deadline);
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) ==
               EINTR)
            ;
    }
}

/* ---- sockets ------------------------------------------------------------ */

/*
 * The socket is bound under a temporary name and gets its own name only
 * when it listens. A station that connects as soon as the file is there
 * (the test scripts wait for it) would otherwise meet a socket between
 * bind() and listen() and get "Connection refused".
 */
static int listen_at(const char *path, unsigned mode)
{
    struct sockaddr_un sa, tmp;
    int fd, probe;

    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    tmp = sa;
    if (strlen(path) >= sizeof(sa.sun_path) ||
        (size_t)snprintf(tmp.sun_path, sizeof(tmp.sun_path), "%s.%u.new",
                         path, (unsigned)getpid() % 1000000u) >=
            sizeof(tmp.sun_path)) {
        ch_log(CH_LOG_ERR, "socket path too long: %s", path);
        return -1;
    }
    memcpy(sa.sun_path, path, strlen(path));

    /* A stale socket file is removed; a live one is an error. */
    probe = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (probe >= 0) {
        if (connect(probe, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
            ch_log(CH_LOG_ERR, "%s: another medium runs there", path);
            close(probe);
            return -1;
        }
        close(probe);
        if (errno == ECONNREFUSED)
            unlink(path);
    }
    fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    unlink(tmp.sun_path);
    if (bind(fd, (struct sockaddr *)&tmp, sizeof(tmp)) < 0) {
        ch_log(CH_LOG_ERR, "%s: %s", tmp.sun_path, strerror(errno));
        close(fd);
        return -1;
    }
    if (mode && chmod(tmp.sun_path, mode) < 0)
        ch_log(CH_LOG_WARN, "chmod %s: %s", path, strerror(errno));
    if (listen(fd, 16) < 0 || rename(tmp.sun_path, path) < 0) {
        ch_log(CH_LOG_ERR, "%s: %s", path, strerror(errno));
        unlink(tmp.sun_path);
        close(fd);
        return -1;
    }
    return fd;
}

int ch_medium_run(struct ch_config *cfg, ch_reload_fn reload, void *user)
{
    struct medium *m;
    struct sigaction sa;
    sigset_t block;
    int rc;

    m = calloc(1, sizeof(*m));
    if (!m)
        return 1;
    m->lk = calloc((size_t)CH_MAX_STATIONS * CH_MAX_STATIONS, sizeof(*m->lk));
    m->cfg = cfg;
    m->reload = reload;
    m->reload_user = user;
    m->L = cfg->block_len;
    m->listen_fd = m->ctl_fd = -1;
    for (unsigned i = 0; i < CH_MAX_STATIONS; i++)
        m->st[i].fd = -1;
    m->iobuf_len = sizeof(struct fart_chan_hdr) +
                   (size_t)m->L * sizeof(fart_cf32_t);
    m->iobuf = malloc(m->iobuf_len);
    m->sum = calloc(m->L, sizeof(fart_cf32_t));
    if (!m->lk || !m->iobuf || !m->sum) {
        rc = 1;
        goto out;
    }

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sigaction(SIGUSR1, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    /* Signals arrive only inside ppoll(), so the loop never misses one. */
    sigemptyset(&block);
    sigaddset(&block, SIGINT);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGHUP);
    sigaddset(&block, SIGUSR1);
    sigprocmask(SIG_BLOCK, &block, NULL);

    m->listen_fd = listen_at(cfg->socket_path, cfg->socket_mode);
    if (m->listen_fd < 0) {
        rc = 1;
        goto out;
    }
    if (strcmp(cfg->control_path, "none")) {
        m->ctl_fd = listen_at(cfg->control_path, cfg->socket_mode);
        if (m->ctl_fd < 0) {
            rc = 1;
            goto out;
        }
    }
    if (cfg->tap_path[0]) {
        if (!cfg->tap_station[0])
            snprintf(cfg->tap_station, sizeof(cfg->tap_station), "sum");
        m->tap = fopen(cfg->tap_path, "wb");
        if (!m->tap) {
            ch_log(CH_LOG_ERR, "tap %s: %s", cfg->tap_path, strerror(errno));
            rc = 1;
            goto out;
        }
    }

    m->block_ns = (int64_t)llround(1e9 * m->L / cfg->sample_rate);
    ch_log(CH_LOG_INFO, "medium at %s (control %s): %u S/s, block %u "
           "samples (%.3f ms), mode %s, seed %llu, noise %.1f dBFS",
           cfg->socket_path, cfg->control_path, cfg->sample_rate, m->L,
           1e3 * m->L / cfg->sample_rate,
           cfg->mode == CH_MODE_REALTIME ? "realtime" : "freerun",
           (unsigned long long)cfg->seed, cfg->noise_dbfs);
    if (cfg->sample_rate != 62500 && cfg->sample_rate != 250000)
        ch_log(CH_LOG_WARN, "sample_rate %u is not the rate of a PHY "
               "profile (62500, 250000)", cfg->sample_rate);

    m->start_ns = m->stats_last_ns = now_ns();
    m->stats_next_ns = m->start_ns + (int64_t)(cfg->stats_interval_s * 1e9);
    m->t0_ns = m->start_ns;

    while (!m->stop) {
        service_signals(m);
        maybe_stats(m);
        expire_rules(m);
        if (cfg->mode == CH_MODE_FREERUN) {
            /* Free-run: time stands still without stations. */
            if ((!m->started && (m->nst < cfg->wait_stations || m->nst == 0)) ||
                m->nst == 0) {
                int64_t t = -1; /* forever, unless a report is due */
                if (cfg->stats_interval_s > 0) {
                    t = m->stats_next_ns - now_ns();
                    if (t < 0)
                        t = 0;
                }
                wait_events(m, t);
                continue;
            }
            if (!m->started)
                ch_log(CH_LOG_INFO, "free-run start with %u stations", m->nst);
            m->started = true;
        } else if (!m->started) {
            /* Real time with wait_stations: the clock starts when the
             * stations are there, so that they all get the same first
             * block. Without it real time runs from the start. */
            if (m->nst < cfg->wait_stations) {
                int64_t t = -1;
                if (cfg->stats_interval_s > 0) {
                    t = m->stats_next_ns - now_ns();
                    if (t < 0)
                        t = 0;
                }
                wait_events(m, t);
                continue;
            }
            if (cfg->wait_stations)
                ch_log(CH_LOG_INFO, "real-time start with %u stations", m->nst);
            m->t0_ns = now_ns() - (int64_t)m->block * m->block_ns;
            m->started = true;
        }
        send_rx(m);
        wait_tx(m);
        if (m->stop)
            break;
        mix(m);
        m->block++;
        if (cfg->stop_after_blocks && m->block >= cfg->stop_after_blocks) {
            ch_log(CH_LOG_INFO, "stop after %llu blocks",
                   (unsigned long long)m->block);
            break;
        }
        if (cfg->mode == CH_MODE_REALTIME)
            pace(m);
        else if (m->npend || m->nctl)
            wait_events(m, 0); /* serve joins and commands between blocks */
    }
    rc = m->exit_code;

out:
    if (m->lk)
        print_stats(m);
    for (unsigned i = 0; i < CH_MAX_STATIONS; i++)
        if (m->st[i].used)
            station_remove(m, i, FART_CHAN_BYE_SHUTDOWN, "medium stops");
    for (unsigned i = 0; i < m->npend; i++)
        close(m->pend[i].fd);
    for (unsigned i = 0; i < m->nctl; i++)
        close(m->ctl[i]);
    if (m->listen_fd >= 0) {
        close(m->listen_fd);
        unlink(cfg->socket_path);
    }
    if (m->ctl_fd >= 0) {
        close(m->ctl_fd);
        unlink(cfg->control_path);
    }
    if (m->tap)
        fclose(m->tap);
    free(m->iobuf);
    free(m->sum);
    free(m->lk);
    free(m);
    return rc;
}
