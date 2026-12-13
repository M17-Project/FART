/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fart-field-linkq: the link logic of the field UI without the display.
 * It polls fartd like the UI ("all" once per second), runs the probe ping
 * of the link like the UI, and prints one JSON line per poll with the link
 * state, the link quality (GOOD, POOR, BUSY) and the quantities it comes
 * from. For the simulation (tests/linkq_sim.py) and for the units, next
 * to the UI (it only reads fartd and pings, it never sends a command that
 * changes fartd).
 *
 *   fart-field-linkq [-s SOCKET] [--iface IF] [--ping-cmd CMD]
 *                    [--peer ADDR] [--secs S] [--poll S] [--record]
 *
 * --record also prints, for each poll, the fartd keys that the link logic
 * uses as {"t":T,"rec":"key=value\n..."} (tests/test_linkq.c replays them).
 */
#define _GNU_SOURCE
#include <getopt.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "app.h"
#include "ctlc.h"
#include "linkq.h"
#include "model.h"
#include "pinger.h"

static double mono(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void probe_line(const char *line, void *arg)
{
    fu_ping_line(arg, line);
}

/* The keys of the link logic, one JSON string with "\n" between them. */
static void record_reply(double t, const char *reply)
{
    static const char *const keep[] = {
        "status.time_s=", "status.queue_len=",
        "status.phy_profile=", "status.neighbours=", "mac.airtime_tx_s=",
        "mac.tx_data=", "mac.access_n=", "mac.access_wait_s=",
        "mac.rx_agg_mpdu=", "mac.tx_ba=",
        "mac.rx_data=", "mac.tx_retry=", "mac.msdu_delivered=",
        "mac.msdu_delay_s=", "phy.blocks=", "phy.blocks_cca_busy=",
        "timing.access_wait_us=", "timing.sifs_us=",
        "timing.ack_air_us=", "timing.rx_latency_us=",
        "timing.data_air_ping_us=", "neighbour ",
    };
    const char *p = reply;

    printf("{\"t\":%.2f,\"rec\":\"", t);
    while (*p) {
        size_t n = strcspn(p, "\n");

        for (size_t k = 0; k < sizeof(keep) / sizeof(keep[0]); k++)
            if (!strncmp(p, keep[k], strlen(keep[k]))) {
                printf("%.*s\\n", (int)n, p);
                break;
            }
        p += n;
        if (*p)
            p++;
    }
    printf("\"}\n");
}

static void num(const char *k, double v, int prec)
{
    if (isfinite(v))
        printf(",\"%s\":%.*f", k, prec, v);
    else
        printf(",\"%s\":null", k);
}

int main(int argc, char **argv)
{
    static const struct option lo[] = {
        { "socket", required_argument, NULL, 's' },
        { "iface", required_argument, NULL, 'i' },
        { "ping-cmd", required_argument, NULL, 'p' },
        { "peer", required_argument, NULL, 'a' },
        { "secs", required_argument, NULL, 't' },
        { "poll", required_argument, NULL, 'P' },
        { "record", no_argument, NULL, 'r' },
        { NULL, 0, NULL, 0 },
    };
    const char *sock = "/run/fart/fartd.ctl", *iface = "radio0",
               *ping_cmd = "ping";
    double secs = 0, poll_s = 1.0, t0, next;
    bool record = false;
    static char reply[256 * 1024];
    static struct fu_app a;
    struct fu_station st;
    struct fu_ctl ctl;
    struct fu_pinger pr;
    struct fu_ping pp;
    int o;

    fu_app_init(&a);
    while ((o = getopt_long(argc, argv, "s:", lo, NULL)) != -1) {
        switch (o) {
        case 's': sock = optarg; break;
        case 'i': iface = optarg; break;
        case 'p': ping_cmd = optarg; break;
        case 'a': a.uc.peer = (unsigned)strtoul(optarg, NULL, 0); break;
        case 't': secs = strtod(optarg, NULL); break;
        case 'P': poll_s = strtod(optarg, NULL); break;
        case 'r': record = true; break;
        default:
            fprintf(stderr, "usage: %s [-s SOCKET] [--iface IF] [--ping-cmd "
                    "CMD] [--peer ADDR] [--secs S] [--poll S]\n", argv[0]);
            return 2;
        }
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    fu_model_init(&st);
    fu_ctl_init(&ctl, sock);
    fu_pinger_init(&pr);
    t0 = next = mono();
    fu_link_set(&a.link, true, t0);
    for (;;) {
        double now = mono();
        bool ok;

        if (secs > 0 && now - t0 >= secs)
            break;
        if (pr.pid || pr.fd >= 0) {
            if (fu_pinger_read(&pr, probe_line, &pp) == 0) {
                fu_link_answer(&a.link, pp.recv > 0, now);
                fu_lq_probe(&a.lq, pp.recv > 0,
                            pp.recv ? pp.sum_ms / pp.recv : NAN, now);
                printf("{\"t\":%.2f,\"probe\":%s", now - t0,
                       pp.recv ? "true" : "false");
                num("rtt_ms", pp.recv ? pp.sum_ms / pp.recv : NAN, 1);
                printf("}\n");
            }
        }
        if (now < next) {
            struct pollfd pf = { .fd = pr.fd, .events = POLLIN };
            int ms = (int)((next - now) * 1e3) + 1;

            poll(&pf, pr.fd >= 0 ? 1 : 0, ms > 100 ? 100 : ms);
            continue;
        }
        next += poll_s;
        if (next < now)
            next = now + poll_s;
        ok = fu_ctl_cmd(&ctl, "all", reply, sizeof(reply), 1000) > 0 &&
             fu_model_parse(&st, reply) == 0;
        if (ok)
            fu_app_refresh(&a, &st);
        if (ok && record)
            record_reply(now - t0, reply);
        fu_app_link_quality(&a, &st, ok, now);
        fu_link_update(&a.link, ok && a.peer_seen ? &a.peer : NULL,
                       st.profile, now);
        if (fu_link_probe_due(&a.link, now) && pr.pid == 0 &&
            a.peer.ipv4[0] && ok) {
            a.link.t_probe = now;
            memset(&pp, 0, sizeof(pp));
            pp.count = 1;
            if (fu_pinger_start(&pr, ping_cmd, iface, a.peer.ipv4, 1) < 0) {
                fu_link_answer(&a.link, false, now);
                fu_lq_probe(&a.lq, false, NAN, now);
            }
        }
        {
            const struct fu_lq_metrics *m = &a.lq.m;

            printf("{\"t\":%.2f,\"fartd\":%s,\"link\":\"%s\",\"lq\":\"%s\","
                   "\"raw\":\"%s\",\"why\":\"%s\",\"peer\":\"0x%04x\"",
                   now - t0, ok ? "true" : "false",
                   fu_link_name(a.link.state), fu_lq_name(a.lq.shown),
                   fu_lq_name(a.lq.raw), fu_lq_why_name(a.lq.raw_why),
                   a.peer.addr);
            num("snr_db", m->snr_db, 1);
            num("snr_min_db", m->snr_min_db, 1);
            num("own", m->own, 3);
            num("chan", m->chan, 3);
            num("use", m->use, 3);
            num("acc", m->acc, 3);
            num("access_ms", m->access_ms, 1);
            num("backlog", m->backlog, 3);
            num("queue", m->queue, 0);
            num("mac_delay_ms", m->delay_ms, 1);
            num("retry", m->retry, 3);
            num("data", m->data, 0);
            num("rtt_ms", m->rtt_ms, 1);
            printf(",\"probe_lost\":%s", m->probe_lost ? "true" : "false");
            num("rtt_exp_ms", m->rtt_exp_ms, 1);
            num("t_acc_ms", m->t_acc_ms, 2);
            printf(",\"delivered\":%s}\n", m->delivered ? "true" : "false");
        }
    }
    fu_pinger_kill(&pr);
    fu_ctl_close(&ctl);
    return 0;
}
