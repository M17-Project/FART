/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Traffic flows of fart-macsim. See flows.h. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "flows.h"
#include "macsim.h"

#define N_MAX MACSIM_MAX_STATIONS
#define DELACK_MS 40.0
#define SAT_WINDOW 16u

struct pkt {
    struct pkt *next;
    fart_addr_t dst;
    unsigned cls;
    int flow;
    size_t len;
    uint8_t data[];
};

struct hostq {
    struct pkt *head, *tail;
    size_t n;
};

struct lat {
    double *v;
    size_t n, cap;
    double sum;
};

struct fstate {
    struct macsim_flow f;
    double next;                /* next packet, samples               */
    uint32_t seq;               /* last sequence number sent          */
    uint64_t sent, delivered, lost_host;
    uint32_t rx_high;           /* receiver: highest seq              */
    uint32_t sat_high;          /* SAT: rx_high at the last progress  */
    unsigned in_hostq;          /* packets of this flow in the queue  */
    bool demoted[2];            /* to best effort, from the source and
                                   from the destination (as fartd)    */
    struct lat lat;
    /* TCP sender */
    double cwnd, ssthresh, srtt, rttvar, cwnd_sum;
    uint64_t cwnd_n;
    bool have_rtt;
    uint32_t acked;             /* highest seq known to be received   */
    uint32_t lev_seen;
    fart_sample_t progress, recover_until;
    double rto_backoff;
    uint64_t rto;
    /* TCP receiver */
    uint32_t loss_events;
    unsigned unacked;
    bool delack_armed;
    fart_sample_t delack_at;
    uint64_t last_gen;
};

struct flowsim {
    const struct macsim_config *c;
    fart_mac_t *const *macs;
    int n, nf;
    struct fstate fs[MACSIM_MAX_FLOWS];
    struct hostq hq[N_MAX];
    size_t hq_cap, backlog;
    fart_sample_t now, warm;
    uint64_t rng;
    uint64_t host_drops;
};

static uint64_t splitmix64(uint64_t x)
{
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

static double rnd(struct flowsim *f)
{
    f->rng = splitmix64(f->rng);
    return (double)(f->rng >> 11) * (1.0 / 9007199254740992.0);
}

static void put32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

static void put64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static uint64_t get64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}

int macsim_flow_parse(const char *s, struct macsim_flow *f)
{
    char name[24], kind[16], cls[8] = "e", acls[8] = "";
    int src, dst, n;
    unsigned long len;
    double rate;

    memset(f, 0, sizeof(*f));
    n = sscanf(s, "%23[^:]:%d>%d:%15[^:]:%lu:%lf:%7[^:]:%7s", name, &src, &dst,
               kind, &len, &rate, cls, acls);
    if (n < 6 || src < 1 || dst < 1 || src == dst || src > N_MAX ||
        dst > N_MAX || len < MACSIM_FLOW_HDR || len > FART_MAC_MSDU_MAX ||
        rate < 0)
        return -1;
    snprintf(f->name, sizeof(f->name), "%s", name);
    f->src = src - 1;
    f->dst = dst - 1;
    f->len = len;
    f->rate = rate;
    f->ack_len = 52;
    if (!strcmp(kind, "cbr"))
        f->kind = MACSIM_FLOW_CBR;
    else if (!strcmp(kind, "poisson"))
        f->kind = MACSIM_FLOW_POISSON;
    else if (!strcmp(kind, "sat"))
        f->kind = MACSIM_FLOW_SAT;
    else if (!strcmp(kind, "ping"))
        f->kind = MACSIM_FLOW_PING;
    else if (!strcmp(kind, "tcp"))
        f->kind = MACSIM_FLOW_TCP;
    else
        return -1;
    if ((f->kind == MACSIM_FLOW_CBR || f->kind == MACSIM_FLOW_POISSON ||
         f->kind == MACSIM_FLOW_PING || f->kind == MACSIM_FLOW_TCP) &&
        rate <= 0)
        return -1;
    const char *cl = "ciebx";
    const char *p = strchr(cl, cls[0]);
    if (!p || p - cl > 3 || cls[1])
        return -1;
    f->cls = (unsigned)(p - cl);
    if (acls[0]) {
        p = strchr(cl, acls[0]);
        if (!p || p - cl > 3 || acls[1])
            return -1;
        f->ack_cls = (unsigned)(p - cl);
    } else {
        f->ack_cls = f->cls;
    }
    return 0;
}

struct flowsim *flowsim_create(const struct macsim_config *c,
                               fart_mac_t *const *macs)
{
    struct flowsim *f = calloc(1, sizeof(*f));

    if (!f)
        return NULL;
    f->c = c;
    f->macs = macs;
    f->n = c->n;
    f->nf = c->nflows;
    f->rng = splitmix64(c->seed * 0x51F15EEDull + 17u);
    f->warm = (fart_sample_t)(c->warmup_s * c->sample_rate);
    f->hq_cap = c->host_queue;
    if (!f->hq_cap) {
        /* fartd: txqueuelen = 1.5 s of frames of the MTU, 4 to 100 */
        double fr = (double)macsim_airtime(c, 1500 + 13) / c->sample_rate;
        f->hq_cap = (size_t)ceil(1.5 / fr);
        if (f->hq_cap < 4)
            f->hq_cap = 4;
        if (f->hq_cap > 100)
            f->hq_cap = 100;
    }
    f->backlog = c->mac_backlog;
    if (!f->backlog)
        f->backlog = c->mac.agg_max_frames > 2 ? c->mac.agg_max_frames : 2u;
    for (int i = 0; i < f->nf; i++) {
        struct fstate *s = &f->fs[i];
        s->f = c->flow[i];
        /* a random phase, so that periodic flows do not start together */
        double start = s->f.start_s * c->sample_rate;
        double per = s->f.rate > 0 && s->f.kind != MACSIM_FLOW_TCP
                         ? c->sample_rate / s->f.rate : 0.0;
        s->next = start + rnd(f) * per;
        s->cwnd = 10.0;
        s->ssthresh = s->f.rate > 0 ? s->f.rate : 64.0;
        s->rto_backoff = 1.0;
    }
    return f;
}

void flowsim_destroy(struct flowsim *f)
{
    if (!f)
        return;
    for (int i = 0; i < N_MAX; i++)
        while (f->hq[i].head) {
            struct pkt *p = f->hq[i].head;
            f->hq[i].head = p->next;
            free(p);
        }
    for (int i = 0; i < f->nf; i++)
        free(f->fs[i].lat.v);
    free(f);
}

uint64_t flowsim_host_drops(const struct flowsim *f)
{
    return f->host_drops;
}

/* Into the queue of the interface of station `st`. */
static bool host_send(struct flowsim *f, int st, int fi, int dst,
                      unsigned cls, const uint8_t *buf, size_t len)
{
    struct hostq *q = &f->hq[st];

    if (q->n >= f->hq_cap) {
        f->host_drops++;
        return false;
    }
    struct pkt *p = malloc(sizeof(*p) + len);
    if (!p)
        return false;
    p->next = NULL;
    p->dst = (fart_addr_t)(dst + 1);
    p->cls = cls;
    p->flow = fi;
    p->len = len;
    memcpy(p->data, buf, len);
    if (q->tail)
        q->tail->next = p;
    else
        q->head = p;
    q->tail = p;
    q->n++;
    f->fs[fi].in_hostq++;
    return true;
}

static void fill(uint8_t *buf, size_t len, uint64_t gen, uint32_t seq,
                 int fi, uint8_t kind)
{
    memset(buf, 0xA5, len);
    memset(buf, 0, MACSIM_FLOW_HDR);
    put64(buf, gen);
    put32(buf + 8, seq);
    buf[12] = (uint8_t)fi;
    buf[13] = kind;
}

static void send_data(struct flowsim *f, int fi)
{
    struct fstate *s = &f->fs[fi];
    uint8_t buf[FART_MAC_MSDU_MAX];

    fill(buf, s->f.len, f->now, ++s->seq, fi, 0);
    if (f->now >= f->warm)
        s->sent++;
    if (!host_send(f, s->f.src, fi, s->f.dst, s->f.cls, buf, s->f.len) &&
        f->now >= f->warm)
        s->lost_host++;
}

static void send_tcp_ack(struct flowsim *f, int fi)
{
    struct fstate *s = &f->fs[fi];
    uint8_t buf[64];
    size_t len = s->f.ack_len < MACSIM_FLOW_HDR ? MACSIM_FLOW_HDR : s->f.ack_len;

    fill(buf, len, f->now, s->rx_high, fi, 1);
    put32(buf + 16, s->rx_high);
    put32(buf + 20, s->loss_events);
    put64(buf + 24, s->last_gen);
    host_send(f, s->f.dst, fi, s->f.src, s->f.ack_cls, buf, len);
    s->unacked = 0;
    s->delack_armed = false;
}

static double rto_s(const struct fstate *s)
{
    double r = s->have_rtt ? s->srtt + 4.0 * s->rttvar : 1.0;
    if (r < 1.0)
        r = 1.0;
    r *= s->rto_backoff;
    return r > 60.0 ? 60.0 : r;
}

static void tcp_step(struct flowsim *f, int fi)
{
    struct fstate *s = &f->fs[fi];
    double rate = f->c->sample_rate;
    uint32_t inflight = s->seq - s->acked;

    if (s->delack_armed && f->now >= s->delack_at && s->unacked)
        send_tcp_ack(f, fi);
    if (inflight && (double)(f->now - s->progress) > rto_s(s) * rate) {
        /* retransmission timeout: everything in flight counts as lost */
        s->rto++;
        s->ssthresh = s->cwnd / 2.0 > 2.0 ? s->cwnd / 2.0 : 2.0;
        s->cwnd = 1.0;
        s->acked = s->seq;
        s->progress = f->now;
        s->rto_backoff *= 2.0;
        inflight = 0;
    }
    if (f->now >= f->warm) {
        s->cwnd_sum += s->cwnd;
        s->cwnd_n++;
    }
    while (inflight < (uint32_t)s->cwnd) {
        if (!inflight)
            s->progress = f->now;
        send_data(f, fi);
        inflight++;
    }
}

static void tcp_ack_rx(struct flowsim *f, int fi, const uint8_t *m)
{
    struct fstate *s = &f->fs[fi];
    uint32_t high = get32(m + 16), lev = get32(m + 20);
    double rate = f->c->sample_rate;

    if (lev > s->lev_seen) {
        s->lev_seen = lev;
        if (f->now >= s->recover_until) {
            s->ssthresh = s->cwnd / 2.0 > 2.0 ? s->cwnd / 2.0 : 2.0;
            s->cwnd = s->ssthresh;
            s->recover_until = f->now +
                (fart_sample_t)((s->have_rtt ? s->srtt : 1.0) * rate);
        }
    }
    if ((int32_t)(high - s->acked) <= 0)
        return;
    uint32_t newly = high - s->acked;
    s->acked = high;
    s->progress = f->now;
    s->rto_backoff = 1.0;
    double r = (double)(f->now - get64(m + 24)) / rate;
    if (!s->have_rtt) {
        s->srtt = r;
        s->rttvar = r / 2.0;
        s->have_rtt = true;
    } else {
        s->rttvar = 0.75 * s->rttvar + 0.25 * fabs(s->srtt - r);
        s->srtt = 0.875 * s->srtt + 0.125 * r;
    }
    if (s->cwnd < s->ssthresh)
        s->cwnd += newly;
    else
        s->cwnd += (double)newly / s->cwnd;
    if (s->f.rate > 0 && s->cwnd > s->f.rate)
        s->cwnd = s->f.rate;
}

static void lat_add(struct lat *l, double v)
{
    if (l->n == l->cap) {
        l->cap = l->cap ? 2 * l->cap : 1024;
        l->v = realloc(l->v, l->cap * sizeof(*l->v));
    }
    l->v[l->n++] = v;
    l->sum += v;
}

void flowsim_tick(struct flowsim *f, fart_sample_t now)
{
    double rate = f->c->sample_rate;

    f->now = now;
    for (int i = 0; i < f->nf; i++) {
        struct fstate *s = &f->fs[i];
        double per = s->f.rate > 0 ? rate / s->f.rate : 0.0;
        if ((double)now < s->f.start_s * rate ||
            (s->f.stop_s > 0 && (double)now >= s->f.stop_s * rate))
            continue;
        switch (s->f.kind) {
        case MACSIM_FLOW_CBR:
        case MACSIM_FLOW_PING:
            while (s->next <= (double)now) {
                send_data(f, i);
                s->next += per * (0.95 + 0.1 * rnd(f));
            }
            break;
        case MACSIM_FLOW_POISSON:
            while (s->next <= (double)now) {
                send_data(f, i);
                s->next += -log(1.0 - rnd(f)) * per;
            }
            break;
        case MACSIM_FLOW_SAT:
            /* elastic: at most SAT_WINDOW MSDUs on the way; after 5 s
             * without progress the ones on the way count as lost */
            if (s->rx_high != s->sat_high) {
                s->sat_high = s->rx_high;
                s->progress = now;
            } else if ((double)(now - s->progress) > 5.0 * rate) {
                s->sat_high = s->rx_high = s->seq;
                s->progress = now;
            }
            while (s->seq - s->rx_high < SAT_WINDOW)
                send_data(f, i);
            break;
        case MACSIM_FLOW_TCP:
            tcp_step(f, i);
            break;
        }
    }
    /* the interfaces: fartd reads while the MAC holds less than backlog */
    for (int st = 0; st < f->n; st++) {
        struct hostq *q = &f->hq[st];
        fart_mac_t *m = f->macs[st];

        while (q->head && fart_mac_queue_len(m) < f->backlog) {
            struct pkt *p = q->head;
            q->head = p->next;
            if (!q->head)
                q->tail = NULL;
            q->n--;
            struct fstate *s = &f->fs[p->flow];
            bool *dem = &s->demoted[st != s->f.src];
            unsigned cls = p->cls;
            s->in_hostq--;
            if (cls == FART_MAC_CLASS_INTERACTIVE) {
                struct fart_mac_qos_info qi;

                /* the whole flow, as fart_qos_flows_class(), but
                 * without its hold time and without the move back */
                fart_mac_qos_get(m, &qi);
                *dem = *dem ||
                       (qi.inter_share > qi.share_max && qi.contended);
                if (*dem)
                    cls = FART_MAC_CLASS_BEST_EFFORT;
            }
            fart_mac_send_class(m, p->dst, FART_PT_TEST, p->data, p->len,
                                cls);
            free(p);
        }
    }
}

void flowsim_deliver(struct flowsim *f, int rx, fart_addr_t src, uint8_t pt,
                     const uint8_t *m, size_t len, fart_sample_t now)
{
    (void)src;
    if (pt != FART_PT_TEST || len < MACSIM_FLOW_HDR)
        return;
    int fi = m[12];
    if (fi >= f->nf)
        return;
    struct fstate *s = &f->fs[fi];
    uint64_t gen = get64(m);
    uint32_t seq = get32(m + 8);
    bool reply = m[13] == 1;
    double rate = f->c->sample_rate;

    f->now = now;
    switch (s->f.kind) {
    case MACSIM_FLOW_PING:
        if (!reply) {
            if (rx != s->f.dst)
                return;
            /* the destination answers through its own interface */
            uint8_t buf[FART_MAC_MSDU_MAX];
            memcpy(buf, m, len);
            buf[13] = 1;
            host_send(f, rx, fi, s->f.src, s->f.ack_cls, buf, len);
            return;
        }
        if (rx != s->f.src || seq <= s->rx_high)
            return;
        s->rx_high = seq;
        break;
    case MACSIM_FLOW_TCP:
        if (reply) {
            if (rx == s->f.src)
                tcp_ack_rx(f, fi, m);
            return;
        }
        if (rx != s->f.dst || seq <= s->rx_high)
            return;
        bool gap = seq > s->rx_high + 1u;
        if (gap)
            s->loss_events++;
        s->rx_high = seq;
        s->last_gen = gen;
        s->unacked++;
        if (s->unacked >= 2 || gap) {
            send_tcp_ack(f, fi);
        } else if (!s->delack_armed) {
            s->delack_armed = true;
            s->delack_at = now + (fart_sample_t)(DELACK_MS * 1e-3 * rate);
        }
        break;
    default:
        if (rx != s->f.dst || seq <= s->rx_high)
            return;
        s->rx_high = seq;
        break;
    }
    if (gen < f->warm)
        return;
    s->delivered++;
    lat_add(&s->lat, 1e3 * (double)(now - gen) / rate);
}

static int cmp_d(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static double pct(const struct lat *l, double p)
{
    if (!l->n)
        return NAN;
    return l->v[(size_t)(p * (double)(l->n - 1) + 0.5)];
}

void flowsim_results(const struct flowsim *f, double time_s,
                     struct macsim_flow_result *out)
{
    for (int i = 0; i < f->nf; i++) {
        const struct fstate *s = &f->fs[i];
        struct macsim_flow_result *r = &out[i];
        struct lat l = s->lat;

        memset(r, 0, sizeof(*r));
        r->sent = s->sent;
        r->delivered = s->delivered;
        r->lost_host = s->lost_host;
        r->goodput_bps = 8.0 * (double)s->delivered * (double)s->f.len /
                         time_s;
        if (l.n) {
            qsort(l.v, l.n, sizeof(*l.v), cmp_d);
            r->lat_mean_ms = l.sum / (double)l.n;
            r->lat_p50_ms = pct(&l, 0.50);
            r->lat_p95_ms = pct(&l, 0.95);
            r->lat_p99_ms = pct(&l, 0.99);
            r->lat_max_ms = l.v[l.n - 1];
        } else {
            r->lat_mean_ms = r->lat_p50_ms = r->lat_p95_ms = NAN;
            r->lat_p99_ms = r->lat_max_ms = NAN;
        }
        r->cwnd_mean = s->cwnd_n ? s->cwnd_sum / (double)s->cwnd_n : 0.0;
        r->rto = s->rto;
        r->loss_events = s->loss_events;
    }
}
