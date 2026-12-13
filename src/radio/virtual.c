/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Virtual radio backend: a station of the virtual RF medium fart-channeld.
 * Protocol: fart/chan_proto.h. One RX_BLOCK in, one TX_BLOCK out.
 *
 * The medium has one sample rate. A station whose PHY profile runs at a
 * lower rate (the medium rate divided by D = 2, 4 or 8) decimates the RX
 * blocks and interpolates the TX blocks with FIR filters, as a hardware
 * backend does with the stream of its transceiver. Its block is then
 * the medium block divided by D. fart_radio_reopen() changes D in place:
 * the station stays on the medium and the lockstep goes on, so a change
 * of the station rate at run time can be tested.
 *
 * RX sleep (fart_radio_sleep()): the station leaves the medium with BYE,
 * so the lockstep does not wait for it, and joins it again with the same
 * name when it wakes. The sample index then starts at 0 again.
 */
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "fart/chan_proto.h"
#include "fart/dsp.h"
#include "radio_internal.h"

#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "the channel protocol code assumes a little-endian host"
#endif

/* Time to wait for WELCOME after HELLO. */
#define VIRT_WELCOME_TIMEOUT_MS 10000
/* A wake right after the sleep: the medium may see the HELLO of the new
 * connection before the BYE of the old one and refuse the name. */
#define VIRT_REJOIN_TRIES 20
#define VIRT_REJOIN_GAP_MS 50
/* Resampling filters for D > 1: delay in samples at the station rate,
 * stop band (the same as the alsa backend). */
#define VIRT_FIR_M  10u
#define VIRT_FIR_AS 70.0f

struct radio_virtual {
    struct fart_radio base;
    int fd;
    struct fart_radio_info info;
    uint32_t mrate, mlen;    /* rate and block of the medium          */
    unsigned D;              /* mrate / info.sample_rate              */
    uint64_t next_index;     /* medium index of the next RX block     */
    uint64_t pending_index;  /* medium index of the block to answer   */
    bool tx_pending;         /* RX received, TX not sent yet          */
    bool closed;
    bool asleep;             /* left the medium for an RX sleep       */
    char path[108];          /* the medium and the name, for the join */
    char name[32];
    uint8_t *rxbuf;          /* header + mlen samples                 */
    size_t rxbuf_len;
    fart_cf32_t *iq;         /* block_len samples for the caller      */
    fart_cf32_t *mbuf;       /* mlen samples at the medium rate       */
    fart_fir_decim_t *decim; /* D > 1                                 */
    fart_fir_interp_t *interp;
    bool tx_was_active;      /* the last TX block was active          */
    /* Front end model (fart_radio_virtual_set_gain), off by default. */
    bool fe;
    float fe_tx_amp, fe_rx_amp;
    uint32_t fe_rng;         /* phase of the overloaded samples        */
    fart_cf32_t *txbuf;
};

static void hdr_init(struct fart_chan_hdr *h, uint16_t type, uint32_t flags,
                     uint32_t count, uint64_t index)
{
    h->magic = FART_CHAN_MAGIC;
    h->version = FART_CHAN_VERSION;
    h->type = type;
    h->flags = flags;
    h->count = count;
    h->sample_index = index;
}

static int send_simple(int fd, uint16_t type, uint32_t flags, const void *pl,
                       size_t pl_len, uint64_t index)
{
    struct fart_chan_hdr h;
    struct iovec iov[2];
    struct msghdr msg;

    hdr_init(&h, type, flags, 0, index);
    iov[0].iov_base = &h;
    iov[0].iov_len = sizeof(h);
    iov[1].iov_base = (void *)pl;
    iov[1].iov_len = pl_len;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = iov;
    msg.msg_iovlen = pl_len ? 2 : 1;
    if (sendmsg(fd, &msg, MSG_NOSIGNAL) < 0)
        return -1;
    return 0;
}

static int virt_get_info(fart_radio_t *r, struct fart_radio_info *info)
{
    struct radio_virtual *v = (struct radio_virtual *)r;

    *info = v->info;
    return 0;
}

static int virt_fd(fart_radio_t *r)
{
    struct radio_virtual *v = (struct radio_virtual *)r;

    return v->asleep ? -1 : v->fd;
}

/* Scale both filters to a pass band gain of exactly 1 (as the alsa
 * backend). */
static void fir_unity(struct radio_virtual *v)
{
    unsigned n = 4 * VIRT_FIR_M + 4;
    fart_cf32_t x[8], y[8], last = 0;

    for (unsigned i = 0; i < v->D; i++)
        x[i] = 1.0f;
    for (unsigned i = 0; i < n; i++)
        fart_fir_decim_execute(v->decim, x, &last);
    fart_fir_decim_set_scale(v->decim, 1.0f / crealf(last));
    fart_fir_decim_reset(v->decim);
    for (unsigned i = 0; i < n; i++)
        fart_fir_interp_execute(v->interp, 1.0f, y);
    fart_fir_interp_set_scale(v->interp, 1.0f / crealf(y[0]));
    fart_fir_interp_reset(v->interp);
}

/* The station rate `rate` (0 = the medium rate): D, the block length,
 * the buffers and the filters. Returns 0, or -1 (errno EINVAL for a rate
 * that does not divide the medium rate by 1, 2, 4 or 8 or a block that
 * does not divide by D, ENOMEM). On error nothing changes. */
static int virt_set_rate(struct radio_virtual *v, uint32_t rate)
{
    unsigned D;
    fart_cf32_t *iq, *mbuf;
    fart_fir_decim_t *dec = NULL;
    fart_fir_interp_t *itp = NULL;

    if (rate == 0)
        rate = v->mrate;
    if (v->mrate % rate != 0) {
        errno = EINVAL;
        return -1;
    }
    D = v->mrate / rate;
    if ((D != 1 && D != 2 && D != 4 && D != 8) || v->mlen % D != 0) {
        errno = EINVAL;
        return -1;
    }
    iq = calloc(v->mlen / D, sizeof(fart_cf32_t));
    mbuf = calloc(v->mlen, sizeof(fart_cf32_t));
    if (D > 1) {
        dec = fart_fir_decim_create(D, VIRT_FIR_M, VIRT_FIR_AS);
        itp = fart_fir_interp_create(D, VIRT_FIR_M, VIRT_FIR_AS);
    }
    if (!iq || !mbuf || (D > 1 && (!dec || !itp))) {
        free(iq);
        free(mbuf);
        if (dec)
            fart_fir_decim_destroy(dec);
        if (itp)
            fart_fir_interp_destroy(itp);
        errno = ENOMEM;
        return -1;
    }
    free(v->iq);
    free(v->mbuf);
    if (v->decim)
        fart_fir_decim_destroy(v->decim);
    if (v->interp)
        fart_fir_interp_destroy(v->interp);
    v->iq = iq;
    v->mbuf = mbuf;
    v->decim = dec;
    v->interp = itp;
    v->D = D;
    if (D > 1)
        fir_unity(v);
    v->tx_was_active = false;
    v->info.sample_rate = rate;
    v->info.block_len = v->mlen / D;
    v->info.radio_rate = v->mrate;
    /* Local sample 0 is the next RX block; start_index at the station
     * rate (the medium index divided by D). */
    v->info.start_index = v->next_index / D;
    return 0;
}

static int virt_recv(fart_radio_t *r, struct fart_radio_block *blk)
{
    struct radio_virtual *v = (struct radio_virtual *)r;
    const struct fart_chan_hdr *h = (const void *)v->rxbuf;
    uint32_t L = v->info.block_len, M = v->mlen;
    ssize_t n;

    if (v->asleep) {
        errno = EAGAIN;
        return -1;
    }
    if (v->closed) {
        errno = EPIPE;
        return -1;
    }
    if (v->tx_pending) {
        /* The caller must answer the last block first. */
        errno = EINPROGRESS;
        return -1;
    }
    do {
        n = recv(v->fd, v->rxbuf, v->rxbuf_len, MSG_TRUNC);
    } while (n < 0 && errno == EINTR);
    if (n < 0)
        return -1;
    if (n == 0) {
        v->closed = true;
        errno = EPIPE;
        return -1;
    }
    if ((size_t)n > v->rxbuf_len || (size_t)n < sizeof(*h) ||
        h->magic != FART_CHAN_MAGIC || h->version != FART_CHAN_VERSION) {
        errno = EPROTO;
        return -1;
    }
    if (h->type == FART_CHAN_BYE) {
        v->closed = true;
        errno = EPIPE;
        return -1;
    }
    if (h->type != FART_CHAN_RX_BLOCK || h->sample_index != v->next_index) {
        errno = EPROTO;
        return -1;
    }
    if (h->count == 0) {
        memset(v->mbuf, 0, M * sizeof(fart_cf32_t));
    } else if (h->count == M &&
               (size_t)n == sizeof(*h) + (size_t)M * sizeof(fart_cf32_t)) {
        memcpy(v->mbuf, v->rxbuf + sizeof(*h), M * sizeof(fart_cf32_t));
    } else {
        errno = EPROTO;
        return -1;
    }

    if (v->fe) {
        /* RX gain, then the converter: a sample above full scale on I or
         * Q is overload. The overloaded receiver gives no usable signal,
         * only energy at full scale (a random phase), like the LinHT
         * receiver that detects nothing when it is driven far above full
         * scale. */
        for (uint32_t i = 0; i < M; i++) {
            fart_cf32_t x = v->mbuf[i] * v->fe_rx_amp;

            if (fabsf(crealf(x)) > 1.0f || fabsf(cimagf(x)) > 1.0f) {
                float ph;

                v->fe_rng = v->fe_rng * 1664525u + 1013904223u;
                ph = (float)(v->fe_rng >> 8) * (6.2831853f / 16777216.0f);
                x = cosf(ph) + sinf(ph) * I;
            }
            v->mbuf[i] = x;
        }
    }
    if (v->D > 1)
        fart_fir_decim_execute_block(v->decim, v->mbuf, L, v->iq);
    else
        memcpy(v->iq, v->mbuf, L * sizeof(fart_cf32_t));
    blk->sample_index = h->sample_index / v->D - v->info.start_index;
    blk->blanked = (h->flags & FART_CHAN_F_RX_BLANKED) != 0;
    blk->iq = v->iq;
    v->pending_index = h->sample_index;
    v->next_index = h->sample_index + M;
    v->tx_pending = true;
    return 0;
}

static int virt_send(fart_radio_t *r, bool tx_active, const fart_cf32_t *iq)
{
    struct radio_virtual *v = (struct radio_virtual *)r;
    struct fart_chan_hdr h;
    struct iovec iov[2];
    struct msghdr msg;
    uint32_t L = v->info.block_len, M = v->mlen;
    const fart_cf32_t *out = iq;

    if (v->asleep) {
        errno = EAGAIN;
        return -1;
    }
    if (v->closed) {
        errno = EPIPE;
        return -1;
    }
    if (!v->tx_pending) {
        /* One TX block per RX block, never ahead of the medium. */
        errno = EALREADY;
        return -1;
    }
    if (tx_active && v->D > 1) {
        if (!v->tx_was_active)
            fart_fir_interp_reset(v->interp);
        fart_fir_interp_execute_block(v->interp, iq, L, v->txbuf);
        out = v->txbuf;
    }
    v->tx_was_active = tx_active;
    hdr_init(&h, FART_CHAN_TX_BLOCK, tx_active ? FART_CHAN_F_TX_ACTIVE : 0,
             tx_active ? M : 0, v->pending_index);
    iov[0].iov_base = &h;
    iov[0].iov_len = sizeof(h);
    iov[1].iov_base = (void *)out;
    if (tx_active && v->fe) {
        for (uint32_t i = 0; i < M; i++)
            v->txbuf[i] = out[i] * v->fe_tx_amp;
        iov[1].iov_base = v->txbuf;
    }
    iov[1].iov_len = (size_t)M * sizeof(fart_cf32_t);
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = iov;
    msg.msg_iovlen = tx_active ? 2 : 1;
    for (;;) {
        if (sendmsg(v->fd, &msg, MSG_NOSIGNAL) >= 0)
            break;
        if (errno != EINTR) {
            v->closed = true;
            return -1;
        }
    }
    v->tx_pending = false;
    return 0;
}

/* A new station rate in place: the station stays on the medium. Called
 * between the TX block of the last RX block and the next recv. The hook
 * has nothing to change here (the medium has no transceiver), but it is
 * called as by a hardware backend, so the daemon code is the same. */
static int virt_reopen(fart_radio_t **rp, const struct fart_radio_stream *s,
                       fart_radio_reopen_hook hook, void *user)
{
    struct radio_virtual *v = (struct radio_virtual *)*rp;
    uint32_t old = v->info.sample_rate;

    if (v->closed) {
        errno = EPIPE;
        return -1;
    }
    if (v->tx_pending || v->asleep) {
        errno = EINPROGRESS;
        return -1;
    }
    if (hook && hook(user, v->mrate) != 0)
        return -1;
    if (virt_set_rate(v, s->sample_rate) != 0) {
        int err = errno;

        virt_set_rate(v, old);
        errno = err;
        return -1;
    }
    return 0;
}

static int wait_welcome(int fd, struct fart_radio_info *info);
static int join(const char *socket_path, const char *station_name);

static int virt_sleep(fart_radio_t *r, bool sleep)
{
    struct radio_virtual *v = (struct radio_virtual *)r;
    struct fart_radio_info in;
    int fd = -1, err = 0;

    if (sleep == v->asleep)
        return 0;
    if (v->closed) {
        errno = EPIPE;
        return -1;
    }
    if (sleep) {
        if (v->tx_pending) {
            errno = EINPROGRESS;
            return -1;
        }
        send_simple(v->fd, FART_CHAN_BYE, FART_CHAN_BYE_NORMAL, NULL, 0,
                    v->next_index);
        close(v->fd);
        v->fd = -1;
        v->asleep = true;
        return 0;
    }
    for (int k = 0; k < VIRT_REJOIN_TRIES; k++) {
        struct timespec gap = { 0, VIRT_REJOIN_GAP_MS * 1000000L };

        fd = join(v->path, v->name);
        if (fd >= 0 && wait_welcome(fd, &in) == 0)
            break;
        err = errno;
        if (fd >= 0)
            close(fd);
        fd = -1;
        if (err != EADDRINUSE)
            break;
        nanosleep(&gap, NULL);
    }
    if (fd < 0) {
        v->closed = true;
        errno = err;
        return -1;
    }
    if (in.sample_rate != v->mrate || in.block_len != v->mlen) {
        close(fd);
        v->closed = true;
        errno = EPROTO;
        return -1;
    }
    v->fd = fd;
    v->asleep = false;
    v->info.station_id = in.station_id;
    v->next_index = in.start_index;
    v->info.start_index = v->next_index / v->D;
    v->tx_was_active = false;
    if (v->decim)
        fart_fir_decim_reset(v->decim);
    if (v->interp)
        fart_fir_interp_reset(v->interp);
    return 0;
}

static void virt_close(fart_radio_t *r)
{
    struct radio_virtual *v = (struct radio_virtual *)r;

    if (v->fd >= 0) {
        if (!v->closed)
            send_simple(v->fd, FART_CHAN_BYE, FART_CHAN_BYE_NORMAL, NULL, 0,
                        v->next_index);
        close(v->fd);
    }
    if (v->decim)
        fart_fir_decim_destroy(v->decim);
    if (v->interp)
        fart_fir_interp_destroy(v->interp);
    free(v->rxbuf);
    free(v->iq);
    free(v->mbuf);
    free(v->txbuf);
    free(v);
}

static const struct fart_radio_ops virt_ops = {
    .get_info = virt_get_info,
    .fd = virt_fd,
    .recv = virt_recv,
    .send = virt_send,
    .close = virt_close,
    .reopen = virt_reopen,
    .sleep = virt_sleep,
};

static int wait_welcome(int fd, struct fart_radio_info *info)
{
    uint8_t buf[sizeof(struct fart_chan_hdr) + sizeof(struct fart_chan_welcome)];
    const struct fart_chan_hdr *h = (const void *)buf;
    struct fart_chan_welcome w;
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    ssize_t n;
    int rc;

    do {
        rc = poll(&pfd, 1, VIRT_WELCOME_TIMEOUT_MS);
    } while (rc < 0 && errno == EINTR);
    if (rc < 0)
        return -1;
    if (rc == 0) {
        errno = ETIMEDOUT;
        return -1;
    }
    n = recv(fd, buf, sizeof(buf), MSG_TRUNC);
    if (n < 0)
        return -1;
    if (n == 0) {
        errno = ECONNRESET;
        return -1;
    }
    if ((size_t)n < sizeof(*h) || h->magic != FART_CHAN_MAGIC ||
        h->version != FART_CHAN_VERSION) {
        errno = EPROTO;
        return -1;
    }
    if (h->type == FART_CHAN_BYE) {
        switch (h->flags) {
        case FART_CHAN_BYE_FULL: errno = EUSERS; break;
        case FART_CHAN_BYE_NAME: errno = EADDRINUSE; break;
        default:                 errno = ECONNREFUSED; break;
        }
        return -1;
    }
    if (h->type != FART_CHAN_WELCOME || (size_t)n != sizeof(buf)) {
        errno = EPROTO;
        return -1;
    }
    memcpy(&w, buf + sizeof(*h), sizeof(w));
    if (w.block_len == 0 || w.block_len > FART_CHAN_MAX_BLOCK_LEN ||
        w.sample_rate == 0 || w.start_index % w.block_len != 0) {
        errno = EPROTO;
        return -1;
    }
    info->sample_rate = w.sample_rate;
    info->block_len = w.block_len;
    info->station_id = w.station_id;
    info->start_index = w.start_index;
    return 0;
}

/* Connect to the medium and send HELLO: the socket, or -1 (errno). */
static int join(const char *socket_path, const char *station_name)
{
    struct sockaddr_un sa;
    struct fart_chan_hello hello;
    int fd, err;

    fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    memcpy(sa.sun_path, socket_path, strlen(socket_path));
    memset(&hello, 0, sizeof(hello));
    memcpy(hello.name, station_name, strlen(station_name));
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 ||
        send_simple(fd, FART_CHAN_HELLO, 0, &hello, sizeof(hello), 0) < 0) {
        err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    return fd;
}

fart_radio_t *fart_radio_virtual_open(const char *socket_path,
                                      const char *station_name)
{
    return fart_radio_virtual_open_rate(socket_path, station_name, 0);
}

fart_radio_t *fart_radio_virtual_open_rate(const char *socket_path,
                                           const char *station_name,
                                           uint32_t sample_rate)
{
    struct sockaddr_un sa;
    struct fart_chan_hello hello;
    struct radio_virtual *v;
    size_t name_len;
    int fd, err;

    if (!socket_path || !station_name) {
        errno = EINVAL;
        return NULL;
    }
    name_len = strlen(station_name);
    if (name_len == 0 || name_len >= sizeof(hello.name) ||
        strlen(socket_path) >= sizeof(sa.sun_path)) {
        errno = EINVAL;
        return NULL;
    }

    fd = join(socket_path, station_name);
    if (fd < 0)
        return NULL;
    v = calloc(1, sizeof(*v));
    if (!v)
        goto fail;
    v->base.ops = &virt_ops;
    v->fd = fd;
    snprintf(v->path, sizeof(v->path), "%s", socket_path);
    snprintf(v->name, sizeof(v->name), "%s", station_name);
    if (wait_welcome(fd, &v->info) < 0) {
        err = errno;
        free(v);
        close(fd);
        errno = err;
        return NULL;
    }
    v->mrate = v->info.sample_rate;
    v->mlen = v->info.block_len;
    v->next_index = v->info.start_index;
    v->rxbuf_len = sizeof(struct fart_chan_hdr) +
                   (size_t)v->mlen * sizeof(fart_cf32_t);
    v->rxbuf = malloc(v->rxbuf_len);
    v->txbuf = calloc(v->mlen, sizeof(fart_cf32_t));
    if (!v->rxbuf || !v->txbuf || virt_set_rate(v, sample_rate) != 0) {
        err = v->rxbuf && v->txbuf ? errno : ENOMEM;
        /* the medium sees the socket close: the station leaves */
        virt_close(&v->base);
        errno = err;
        return NULL;
    }
    return &v->base;

fail:
    err = errno;
    close(fd);
    errno = err;
    return NULL;
}

int fart_radio_virtual_set_gain(fart_radio_t *r, double tx_db, double rx_db,
                                uint32_t seed)
{
    struct radio_virtual *v = (struct radio_virtual *)r;

    if (!r || r->ops != &virt_ops || !isfinite(tx_db) || !isfinite(rx_db)) {
        errno = EINVAL;
        return -1;
    }
    if (!v->fe)
        v->fe_rng = seed;
    v->fe = true;
    v->fe_tx_amp = (float)pow(10.0, tx_db / 20.0);
    v->fe_rx_amp = (float)pow(10.0, rx_db / 20.0);
    return 0;
}
