/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Traffic class of the flows of IP datagrams (src/net/qos.c). */
#include <stdio.h>
#include <string.h>

#include "fart/mac.h"
#include "fart/qos.h"
#include "../mac/test_util.h"
#include "pkt_util.h"

#define INT  FART_MAC_CLASS_INTERACTIVE
#define BE   FART_MAC_CLASS_BEST_EFFORT

static uint8_t buf[2000];
static struct fart_qos_flows tab;
static uint64_t now_ms = 1000;

/* What the MAC reports: interactive traffic above its share while
 * other traffic waits, and the same share with nothing else on the
 * channel. */
static const struct fart_mac_qos_info busy = {
    .inter_share = 0.8, .tx_share = 0.9, .share_max = 0.5, .contended = true,
};
static const struct fart_mac_qos_info alone = {
    .inter_share = 0.8, .tx_share = 0.8, .share_max = 0.5,
};

/* The class of `p` in the table `tab`. */
static unsigned flow_cls(const struct pk *p,
                         const struct fart_mac_qos_info *mac)
{
    size_t n = pk_build(p, buf);
    return fart_qos_flows_class(&tab, buf, n, now_ms, mac);
}

/* The class of `p` as the first datagram of its flow. */
static unsigned cls_of(const struct pk *p)
{
    fart_qos_flows_init(&tab);
    return flow_cls(p, NULL);
}

static unsigned raw_cls(const uint8_t *b, size_t n)
{
    fart_qos_flows_init(&tab);
    return fart_qos_flows_class(&tab, b, n, now_ms, NULL);
}

static struct pk base(int v6, uint8_t proto, uint16_t sport, uint16_t dport,
                      size_t data)
{
    struct pk p;

    memset(&p, 0, sizeof(p));
    pk_ip(&p, v6 ? "fd00:73::1" : "10.73.0.1", v6 ? "fd00:73::2" : "10.73.0.2");
    p.proto = proto;
    p.ttl = 64;
    p.sport = sport;
    p.dport = dport;
    p.data = data;
    p.tcp_ts = proto == 6;
    return p;
}

static void test_dscp(void)
{
    static const struct { uint8_t dscp; unsigned cls; } t[] = {
        { 46, INT },                    { 34, INT },
        { 48, FART_MAC_CLASS_CONTROL }, { 56, FART_MAC_CLASS_CONTROL },
        { 8, FART_MAC_CLASS_BULK },     { 1, FART_MAC_CLASS_BULK },
        { 10, BE },
    };
    for (int v6 = 0; v6 < 2; v6++)
        for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
            /* a large TCP segment: without the DSCP it is best effort */
            struct pk p = base(v6, 6, 40000, 80, 1200);
            p.tos = (uint8_t)(t[i].dscp << 2 | 1); /* ECN bits ignored */
            CHECK_EQ(cls_of(&p), t[i].cls);
        }
}

static void test_ports_and_size(void)
{
    struct pk p;

    p = base(0, 17, 40000, 27960, 40);     /* game */
    CHECK_EQ(cls_of(&p), INT);
    p = base(1, 17, 40000, 5004, 160);     /* RTP voice */
    CHECK_EQ(cls_of(&p), INT);
    p = base(0, 17, 40000, 9, 1400);       /* large UDP */
    CHECK_EQ(cls_of(&p), BE);
    p = base(0, 17, 40000, 53, 600);       /* DNS, large answer */
    CHECK_EQ(cls_of(&p), INT);
    p = base(0, 17, 68, 67, 300);          /* DHCP */
    CHECK_EQ(cls_of(&p), FART_MAC_CLASS_CONTROL);
    p = base(1, 17, 6696, 6696, 100);      /* Babel */
    CHECK_EQ(cls_of(&p), FART_MAC_CLASS_CONTROL);
    p = base(0, 17, 4556, 4556, 100);      /* DTN UDPCL, small */
    CHECK_EQ(cls_of(&p), FART_MAC_CLASS_BULK);
    p = base(1, 6, 40000, 4556, 1000);     /* DTN TCPCL */
    CHECK_EQ(cls_of(&p), FART_MAC_CLASS_BULK);
    p = base(0, 1, 0, 0, 56);              /* ping */
    CHECK_EQ(cls_of(&p), INT);
    p = base(1, 58, 0, 0, 56);             /* ping6 */
    CHECK_EQ(cls_of(&p), INT);
    p = base(0, 6, 40000, 22, 48);         /* ssh */
    CHECK_EQ(cls_of(&p), INT);
    p = base(0, 6, 40000, 80, 0);          /* pure ACK */
    CHECK_EQ(cls_of(&p), BE);
    p = base(0, 6, 40000, 80, 0);          /* SYN */
    size_t n = pk_build(&p, buf);
    buf[20 + 13] = 0x02;
    CHECK_EQ(raw_cls(buf, n), INT);
}

/* A SYN without payload is interactive in a best effort flow, the rest
 * of the connection is not. */
static void test_syn(void)
{
    struct pk p = base(0, 6, 40000, 80, 0);
    size_t n = pk_build(&p, buf);

    fart_qos_flows_init(&tab);
    buf[20 + 13] = 0x02;
    CHECK_EQ(fart_qos_flows_class(&tab, buf, n, now_ms, NULL), INT);
    p.data = 1200;
    CHECK_EQ(flow_cls(&p, NULL), BE);
    CHECK_EQ(tab.created, 1);
}

static void test_icmpv6_nd(void)
{
    struct pk p = base(1, 58, 0, 0, 24);
    size_t n = pk_build(&p, buf);

    buf[40] = 135; /* neighbour solicitation */
    CHECK_EQ(raw_cls(buf, n), FART_MAC_CLASS_CONTROL);
    buf[40] = 134; /* router advertisement */
    CHECK_EQ(raw_cls(buf, n), FART_MAC_CLASS_CONTROL);
}

/* The Quake III case: one UDP flow with datagrams from 40 to 1320
 * bytes. All of them get the class of the first one, so the MAC keeps
 * them in order. */
static void test_flow_mixed_sizes(void)
{
    static const size_t sz[] = { 40, 1320, 40, 1320, 307, 60, 1200, 40 };

    for (int v6 = 0; v6 < 2; v6++) {
        fart_qos_flows_init(&tab);
        for (size_t i = 0; i < sizeof(sz) / sizeof(sz[0]); i++) {
            struct pk p = base(v6, 17, 27960, 40000, sz[i]);
            CHECK_EQ(flow_cls(&p, NULL), INT);
            now_ms += 25;
        }
        /* the other direction is another flow; it starts large */
        for (size_t i = 0; i < sizeof(sz) / sizeof(sz[0]); i++) {
            struct pk p = base(v6, 17, 40000, 27960, sz[(i + 1) % 8]);
            pk_ip(&p, v6 ? "fd00:73::2" : "10.73.0.2",
                  v6 ? "fd00:73::1" : "10.73.0.1");
            CHECK_EQ(flow_cls(&p, NULL), BE);
            now_ms += 25;
        }
        CHECK_EQ(tab.created, 2);
        CHECK_EQ(fart_qos_flows_active(&tab, now_ms), 2);
    }
}

/* IPv6 with a flow label: the label and the addresses name the flow. */
static void test_flow_label(void)
{
    struct pk p = base(1, 17, 40000, 27960, 40);

    fart_qos_flows_init(&tab);
    p.flow = 0x12345;
    CHECK_EQ(flow_cls(&p, NULL), INT);
    p.data = 1300;
    p.dport = 9;
    CHECK_EQ(flow_cls(&p, NULL), INT);
    p.flow = 0x54321;                      /* another flow */
    CHECK_EQ(flow_cls(&p, NULL), BE);
    CHECK_EQ(tab.created, 2);
}

/* Fragments after the first go with the flow of their first fragment. */
static void test_fragments(void)
{
    struct pk p = base(0, 17, 40000, 27960, 40);

    p.frag = 0x0010;  /* offset 128 bytes, no flow known: best effort */
    CHECK_EQ(cls_of(&p), BE);
    p.frag = 0x2000;  /* MF, offset 0: the first one has the ports */
    CHECK_EQ(cls_of(&p), INT);

    /* a small datagram, then a datagram in two fragments */
    fart_qos_flows_init(&tab);
    p = base(0, 17, 40000, 27960, 40);
    CHECK_EQ(flow_cls(&p, NULL), INT);
    p.data = 1400;
    p.frag = 0x2000;
    p.id = 7;
    CHECK_EQ(flow_cls(&p, NULL), INT);
    p.frag = 0x00AF;
    p.data = 600;
    CHECK_EQ(flow_cls(&p, NULL), INT);
    p.id = 8;         /* no first fragment with this identification */
    CHECK_EQ(flow_cls(&p, NULL), BE);

    /* IPv6: a fragment header in front of UDP, first and later one */
    struct pk q = base(1, 17, 40000, 27960, 40);
    size_t n = pk_build(&q, buf);
    fart_qos_flows_init(&tab);
    CHECK_EQ(fart_qos_flows_class(&tab, buf, n, now_ms, NULL), INT);
    memmove(buf + 48, buf + 40, n - 40);
    buf[6] = 44;      /* fragment */
    memset(buf + 40, 0, 8);
    buf[40] = 17;
    buf[43] = 1;      /* offset 0, M */
    buf[47] = 9;      /* identification 9 */
    CHECK_EQ(fart_qos_flows_class(&tab, buf, n + 8, now_ms, NULL), INT);
    buf[42] = 0x01;   /* offset 32 bytes: no ports */
    buf[43] = 0x00;
    CHECK_EQ(fart_qos_flows_class(&tab, buf, n + 8, now_ms, NULL), INT);
    buf[47] = 10;
    CHECK_EQ(fart_qos_flows_class(&tab, buf, n + 8, now_ms, NULL), BE);
    CHECK_EQ(tab.created, 1);

    /* IPv6 with a hop-by-hop header in front of UDP */
    n = pk_build(&q, buf);
    memmove(buf + 48, buf + 40, n - 40);
    buf[6] = 0;       /* hop-by-hop */
    buf[40] = 17;     /* next header */
    buf[41] = 0;      /* 8 bytes */
    memset(buf + 42, 0, 6);
    buf[42] = 1;      /* PadN */
    buf[43] = 4;
    CHECK_EQ(raw_cls(buf, n + 8), INT);
    /* truncated extension header */
    CHECK_EQ(raw_cls(buf, 44), BE);
}

/* A newer plain TCP acknowledgement makes a waiting one useless, anything
 * that says more than that does not. */
static void test_ack_replaces(void)
{
    enum { NEW, OLD };
    static const struct {
        const char *name;
        uint32_t ack[2];
        uint8_t flags[2];
        size_t data[2];
        int sack;              /* 1 + NEW or 1 + OLD */
        uint8_t tos[2];
        bool want;
    } t[] = {
        { "newer", { 2000, 1000 }, { 16, 16 }, { 0, 0 }, 0, { 0, 0 }, true },
        { "wrap", { 100, 0xfffffff0u }, { 16, 16 }, { 0, 0 }, 0, { 0, 0 }, true },
        { "PSH", { 2000, 1000 }, { 24, 16 }, { 0, 0 }, 0, { 0, 0 }, true },
        { "repeated", { 1000, 1000 }, { 16, 16 }, { 0, 0 }, 0, { 0, 0 }, false },
        { "older", { 1000, 2000 }, { 16, 16 }, { 0, 0 }, 0, { 0, 0 }, false },
        { "new SACK", { 2000, 1000 }, { 16, 16 }, { 0, 0 }, 1 + NEW, { 0, 0 }, false },
        { "old SACK", { 2000, 1000 }, { 16, 16 }, { 0, 0 }, 1 + OLD, { 0, 0 }, false },
        { "new data", { 2000, 1000 }, { 16, 16 }, { 10, 0 }, 0, { 0, 0 }, false },
        { "old data", { 2000, 1000 }, { 16, 16 }, { 0, 10 }, 0, { 0, 0 }, false },
        { "FIN", { 2000, 1000 }, { 17, 16 }, { 0, 0 }, 0, { 0, 0 }, false },
        { "SYN", { 2000, 1000 }, { 16, 18 }, { 0, 0 }, 0, { 0, 0 }, false },
        { "ECE", { 2000, 1000 }, { 16, 80 }, { 0, 0 }, 0, { 0, 0 }, false },
        { "ECN", { 2000, 1000 }, { 16, 16 }, { 0, 0 }, 0, { 0, 3 }, false },
    };
    uint8_t b[2][200];
    size_t n[2];
    bool flow;

    for (int v6 = 0; v6 < 2; v6++) {
        size_t ih = v6 ? 40 : 20;
        for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
            for (int k = 0; k < 2; k++) {
                struct pk p = base(v6, 6, 40000, 80, t[i].data[k]);
                p.tos = t[i].tos[k];
                n[k] = pk_build(&p, b[k]);
                uint8_t *l4 = b[k] + ih;
                for (int j = 0; j < 4; j++)
                    l4[8 + j] = (uint8_t)(t[i].ack[k] >> (24 - 8 * j));
                l4[13] = t[i].flags[k];
                if (t[i].sack == 1 + k) {  /* in place of the timestamps */
                    l4[22] = 5;
                    l4[23] = 10;
                }
            }
            bool r = fart_qos_ack_replaces(b[NEW], n[NEW], b[OLD], n[OLD],
                                           &flow);
            if (r != t[i].want || !flow)
                printf("case %s, IPv%d\n", t[i].name, v6 ? 6 : 4);
            CHECK_EQ(r, t[i].want);
            CHECK(flow);
        }
        /* another connection */
        struct pk p = base(v6, 6, 40000, 80, 0);
        n[OLD] = pk_build(&p, b[OLD]);
        p.sport++;
        n[NEW] = pk_build(&p, b[NEW]);
        b[NEW][ih + 8]++;
        CHECK(!fart_qos_ack_replaces(b[NEW], n[NEW], b[OLD], n[OLD], &flow));
        CHECK(!flow);
        /* cut off: the new one, the old one or both */
        p.sport--;
        n[NEW] = pk_build(&p, b[NEW]);
        b[NEW][ih + 8]++;
        CHECK(fart_qos_ack_replaces(b[NEW], n[NEW], b[OLD], n[OLD], &flow));
        for (size_t l = 0; l < n[OLD]; l++) {
            CHECK(!fart_qos_ack_replaces(b[NEW], l, b[OLD], n[OLD], &flow));
            CHECK(!fart_qos_ack_replaces(b[NEW], n[NEW], b[OLD], l, &flow));
            CHECK(!fart_qos_ack_replaces(b[NEW], l, b[OLD], l, &flow));
        }
    }
    /* UDP */
    struct pk p = base(0, 17, 40000, 80, 32);
    n[OLD] = pk_build(&p, b[OLD]);
    CHECK(!fart_qos_ack_replaces(b[OLD], n[OLD], b[OLD], n[OLD], &flow));
    CHECK(!flow);
}

static void test_junk(void)
{
    uint8_t junk[3] = { 0x45, 0, 0 };
    uint8_t other[40] = { 0x7E };

    CHECK_EQ(raw_cls(junk, sizeof(junk)), BE);
    CHECK_EQ(raw_cls(NULL, 0), BE);
    CHECK_EQ(raw_cls(other, sizeof(other)), BE);
    CHECK_EQ(tab.created, 0);
    CHECK(!strcmp(fart_qos_class_name(FART_MAC_CLASS_BULK), "bulk"));
}

/* Above the airtime share, while other traffic waits, the heaviest
 * interactive flow moves to best effort as a whole and stays there; one
 * flow per hold time. */
static void test_demotion(void)
{
    struct pk heavy = base(0, 17, 27960, 40000, 250);
    struct pk light = base(0, 17, 5004, 5004, 60);
    struct pk ping = base(0, 1, 0, 0, 56);

    fart_qos_flows_init(&tab);
    for (int i = 0; i < 40; i++) {
        CHECK_EQ(flow_cls(&heavy, NULL), INT);
        if (i % 4 == 0)
            CHECK_EQ(flow_cls(&light, NULL), INT);
        now_ms += 20;
    }
    CHECK_EQ(flow_cls(&ping, NULL), INT);
    /* the light flow sends when the MAC is over: the heavy one goes */
    CHECK_EQ(flow_cls(&light, &busy), INT);
    CHECK_EQ(tab.demoted, 1);
    heavy.data = 40;
    CHECK_EQ(flow_cls(&heavy, NULL), BE);
    /* still over, within the hold time: nothing more */
    now_ms += FART_QOS_DEMOTE_HOLD_MS / 2;
    CHECK_EQ(flow_cls(&light, &busy), INT);
    CHECK_EQ(tab.demoted, 1);
    /* after it the next heaviest */
    now_ms += FART_QOS_DEMOTE_HOLD_MS;
    CHECK_EQ(flow_cls(&light, &busy), BE);
    CHECK_EQ(tab.demoted, 2);
    CHECK_EQ(flow_cls(&ping, NULL), INT);
    /* a demoted flow does not come back while it takes a large share */
    for (int i = 0; i < 100; i++) {
        CHECK_EQ(flow_cls(&heavy, &alone), BE);
        now_ms += 100;
    }
    CHECK_EQ(tab.promoted, 0);
    /* after the idle time it is a new flow */
    now_ms += FART_QOS_FLOW_IDLE_MS;
    CHECK_EQ(flow_cls(&heavy, NULL), INT);
    CHECK_EQ(fart_qos_flows_active(&tab, now_ms), 1);
}

/* A flow above the share that has the channel to itself is never moved:
 * the cap is there for other traffic. A voice stream or a game alone on
 * a slow profile keeps its class. */
static void test_no_contention(void)
{
    struct pk heavy = base(0, 17, 27960, 40000, 250);

    fart_qos_flows_init(&tab);
    for (int i = 0; i < 3000; i++) {
        CHECK_EQ(flow_cls(&heavy, &alone), INT);
        now_ms += 10;
    }
    CHECK_EQ(tab.demoted, 0);
    /* other traffic starts to wait: now it moves */
    CHECK_EQ(flow_cls(&heavy, &busy), BE);
    CHECK_EQ(tab.demoted, 1);
}

/* The MAC of the promotion tests: every datagram becomes the MSDU with
 * the number mq.next, and the MAC holds no lower MSDU unless `lag`. */
static struct fart_mac_qos_info mq;

static unsigned mac_cls(const struct pk *p, bool lag)
{
    unsigned c;

    if (!lag)
        mq.lower_first = mq.next;
    c = flow_cls(p, &mq);
    mq.next++;
    return c;
}

/* A demoted flow that becomes sparse moves back after the hold time,
 * also next to a transfer that fills the channel, but only when none
 * of its best effort datagrams is left in the MAC. */
static void test_promotion(void)
{
    struct pk game = base(0, 17, 27960, 40000, 60);
    struct pk bulk = base(0, 6, 40000, 80, 1400);
    uint64_t t0;

    fart_qos_flows_init(&tab);
    memset(&mq, 0, sizeof(mq));
    mq.share_max = 0.5;
    mq.contended = true;
    /* a slow profile: the game takes most of the airtime */
    mq.inter_share = mq.tx_share = 0.8;
    for (int i = 0; i < 100; i++) {
        mac_cls(&game, false);
        now_ms += 10;
    }
    CHECK_EQ(tab.demoted, 1);
    CHECK_EQ(mac_cls(&game, false), BE);

    /* a fast profile: the game alone takes 10 %, other traffic still
     * waits */
    mq.inter_share = 0.0;
    mq.tx_share = 0.1;
    t0 = now_ms;
    while (mac_cls(&game, false) == BE) {
        now_ms += 10;
        CHECK(now_ms - t0 < 2 * FART_QOS_PROMOTE_HOLD_MS);
    }
    CHECK(now_ms - t0 >= FART_QOS_PROMOTE_HOLD_MS);
    CHECK(now_ms - t0 <= FART_QOS_PROMOTE_HOLD_MS + 20);
    CHECK_EQ(tab.promoted, 1);
    CHECK_EQ(tab.demoted, 1);

    /* demoted again next to a download that fills the channel: the game
     * has a small part of the bytes and comes back */
    mq.inter_share = mq.tx_share = 0.8;
    now_ms += FART_QOS_DEMOTE_HOLD_MS;
    CHECK_EQ(mac_cls(&game, false), BE);
    CHECK_EQ(tab.demoted, 2);
    mq.inter_share = 0.0;
    mq.tx_share = 0.95;
    for (int i = 0; i < 700; i++) {
        mac_cls(&bulk, false);
        mac_cls(&bulk, false);
        if (i % 4 == 0)
            mac_cls(&game, false);
        now_ms += 10;
    }
    CHECK_EQ(tab.promoted, 2);
    CHECK_EQ(mac_cls(&game, false), INT);
    CHECK_EQ(mac_cls(&bulk, false), BE);

    /* while a best effort MSDU older than the last datagram of the flow
     * waits in the MAC, the flow does not move back */
    mq.inter_share = mq.tx_share = 0.8;
    now_ms += FART_QOS_DEMOTE_HOLD_MS;
    CHECK_EQ(mac_cls(&game, false), BE);
    CHECK_EQ(tab.demoted, 3);
    mq.inter_share = 0.0;
    mq.tx_share = 0.1;
    for (int i = 0; i < 1000; i++) {
        CHECK_EQ(mac_cls(&game, true), BE);
        now_ms += 10;
    }
    /* the MAC is empty: the next datagram is interactive again */
    CHECK_EQ(mac_cls(&game, false), INT);
    CHECK_EQ(tab.promoted, 3);
}

/* A flow near either threshold does not move to and fro. The MAC sees
 * the share s of the flow, in the interactive class while the flow is
 * there, with a noise of +-0.04 on each datagram. */
static void test_no_flapping(void)
{
    static const struct { double s; int secs; } seg[] = {
        { 0.50, 30 },   /* at the cap: moved down once              */
        { 0.25, 30 },   /* at the promotion share: stays down       */
        { 0.15, 10 },   /* clearly sparse: moves back once          */
        { 0.40, 30 },   /* between the thresholds: stays up         */
    };
    struct pk game = base(1, 17, 27960, 40000, 60);
    uint32_t rng = 12345;

    fart_qos_flows_init(&tab);
    memset(&mq, 0, sizeof(mq));
    mq.share_max = 0.5;
    mq.contended = true;
    for (size_t k = 0; k < sizeof(seg) / sizeof(seg[0]); k++) {
        unsigned cls = INT;

        for (int i = 0; i < seg[k].secs * 100; i++) {
            rng = rng * 1103515245u + 12345u;
            double s = seg[k].s + 0.08 * ((rng >> 8) / 16777216.0 - 0.5);
            mq.tx_share = s;
            mq.inter_share = cls == INT ? s : 0.0;
            cls = mac_cls(&game, false);
            now_ms += 10;
        }
        CHECK_EQ(cls, k == 0 || k == 1 ? BE : INT);
    }
    CHECK_EQ(tab.demoted, 1);
    CHECK_EQ(tab.promoted, 1);
}

/* The table is bounded: more flows than entries push out the oldest. */
static void test_table_full(void)
{
    fart_qos_flows_init(&tab);
    for (unsigned i = 0; i < 4 * FART_QOS_FLOWS; i++) {
        struct pk p = base(i & 1, 17, (uint16_t)(20000 + i), 27960, 40);
        CHECK_EQ(flow_cls(&p, NULL), INT);
        now_ms++;
    }
    CHECK_EQ(tab.created, 4 * FART_QOS_FLOWS);
    CHECK(tab.evicted >= 3 * FART_QOS_FLOWS);
    CHECK(fart_qos_flows_active(&tab, now_ms) <= FART_QOS_FLOWS);
    CHECK(fart_qos_flows_active(&tab, now_ms) > FART_QOS_FLOWS / 2);
    now_ms += FART_QOS_FLOW_IDLE_MS;
    CHECK_EQ(fart_qos_flows_active(&tab, now_ms), 0);
}

int main(void)
{
    RUN(test_dscp);
    RUN(test_ports_and_size);
    RUN(test_syn);
    RUN(test_icmpv6_nd);
    RUN(test_flow_mixed_sizes);
    RUN(test_flow_label);
    RUN(test_fragments);
    RUN(test_ack_replaces);
    RUN(test_junk);
    RUN(test_demotion);
    RUN(test_no_contention);
    RUN(test_promotion);
    RUN(test_no_flapping);
    RUN(test_table_full);
    TEST_END();
}
