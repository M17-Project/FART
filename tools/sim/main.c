/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fart-macsim: frame-level simulation of N FART MAC stations on one
 * half-duplex channel, with an analytic estimate for comparison.
 *
 * Without -n it runs the standard suite: 2, 3, 4 and 8 saturated
 * stations with and without RTS/CTS, and a hidden terminal case.
 */
#include <getopt.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fart/monitor.h"
#include "fart/phy.h"
#include "macsim.h"

static void usage(void)
{
    puts(
"usage: fart-macsim [options]\n"
"  -n N              one scenario with N stations (default: standard suite)\n"
"  --seed S          random seed (default 1)\n"
"  --duration SEC    simulated time (default 1800)\n"
"  --warmup SEC      not measured (default 10)\n"
"  --msdu BYTES      MSDU length (default 1500)\n"
"  --load PPS        Poisson load per source, 0 = saturated (default 0)\n"
"  --traffic T       ring | sink | bcast (default ring)\n"
"  --rts BYTES       RTS/CTS threshold, 0 = off (default 0)\n"
"  --frag BYTES      fragmentation threshold, 0 = PHY limit (default 0)\n"
"  --agg N           aggregation: up to N MPDUs per channel access, with\n"
"                    one BLOCK_ACK (default 1 = off, at most 64)\n"
"  --agg-airtime MS  aggregate airtime limit (default 250 ms, capped by\n"
"                    the burst limit)\n"
"  --max-burst MS    longest time a station holds the channel\n"
"                    (default 1000)\n"
"  --cwmin N --cwmax N --retry N\n"
"  --hidden          station 2 and the last station do not hear each\n"
"                    other. With -n 3 --traffic sink both send to\n"
"                    station 1, which makes a hidden terminal\n"
"  --loss P          frame loss probability (default 0)\n"
"  --no-eifs         do not report bad frames to the MAC\n"
"  --hello           HELLO frames on (default off)\n"
"  --callsign        callsign field (11 bytes) in every frame\n"
"  --hotspot         station 1 runs the closed hotspot SIM-NET and the\n"
"                    others join it as clients. All stations sign their\n"
"                    control frames (Ed25519, fixed test keys). The\n"
"                    clients send to the hotspot whatever --traffic says\n"
"  --hotspot-outsider  with --hotspot: the hotspot does not know the key\n"
"                    of the last station and rejects it\n"
"  --rate HZ         sample rate (default 250000)\n"
"  --block N         samples per block (default 500)\n"
"  --phy N           exact airtime of PHY profile N. It sets --rate,\n"
"                    a block of 2 ms and the largest MPDU (see\n"
"                    'fart-phytest profiles'). 0 = the default profile\n"
"                    (1, gmsk-25k-r34).\n"
"                    Give --block and --rx-latency after --phy\n"
"  --phy-of I:N      station I (1..n) runs PHY profile N, of the group\n"
"                    of --phy (same framing and sample rate)\n"
"  --resp-profile    responses (ACK, BLOCK_ACK, CTS) on the profile of\n"
"                    the frame they answer (ack_on_data_profile), for\n"
"                    use with --phy-of\n"
"  --old I           station I without --resp-profile (older firmware)\n"
"  --sps N           samples per symbol (default 4)\n"
"  --overhead N      PHY overhead in symbols (default 250)\n"
"  --turnaround US   radio turnaround time (default 0)\n"
"  --rx-latency N    blocks between burst end and MAC (default 0)\n"
"  --csv FILE        also write the table as CSV\n"
"  --stations        print a line per station\n"
"  --payload P       test | icmp | udp: MSDU content (default test). icmp\n"
"                    and udp send IPv4 datagrams 10.73.0.N -> 10.73.0.M\n"
"                    that Wireshark decodes (needs --msdu 40 or more)\n"
"  --udp HOST:PORT   send a monitor record of each MPDU to this UDP port\n"
"                    for Wireshark (default port 17017, needs -n)\n"
"  --udp-station N   frames as station N sees them: its TX and its RX,\n"
"                    also bad frames (default 0: TX of all stations)\n"
"  --udp-realtime    run the simulation at wall-clock speed (live view)\n"
"Flows replace --traffic, --load and --msdu, and need -n:\n"
"  --flow SPEC       NAME:SRC>DST:KIND:LEN:RATE[:CLASS[:ACKCLASS]], up to 16.\n"
"                    Stations count from 1.\n"
"                    KIND      cbr | poisson | sat | ping | tcp\n"
"                    LEN       IP packet bytes (32 or more)\n"
"                    RATE      packets/s (tcp: largest window in segments)\n"
"                    CLASS     c | i | e | b (control, interactive, best\n"
"                              effort, bulk), default e\n"
"                    ACKCLASS  class of the echo reply or the TCP ACK\n"
"  --flow-start NAME=SEC  start a flow later (default 0)\n"
"  --hostq N         packets in the queue of the interface (default as\n"
"                    fartd: 1.5 s of full frames, 4 to 100)\n"
"  --backlog N       MSDUs that the MAC holds (default as fartd:\n"
"                    max(2, --agg))\n"
"  --qos             traffic classes in the MAC (FART_MAC_F_QOS)\n"
"  --qos-cap MS      aggregate airtime limit while interactive MSDUs\n"
"                    are queued\n"
"  --qos-hold MS     keep that limit for this long after an interactive\n"
"                    MSDU (default 250)\n"
"  --qos-target MS --qos-interval MS   CoDel (default: derived)\n"
"  --rdg             reverse direction grant (FART_MAC_F_RDG)\n"
"  --rdg-chain MS    grant back while the exchange is shorter than this\n"
"                    (default 500, 1 = one grant per exchange)\n"
"  --tx-delay US     a burst is on air this long after the tick that\n"
"                    starts it (give it after --phy; default 0)\n"
"  --phase           each station has its own block phase\n"
"  --cca N           the carrier sense reports a burst N blocks later,\n"
"                    and the MAC knows it (give it after --block)\n"
"  --cca-unknown     apply the --cca delay without telling the MAC\n"
"                    (after --cca)\n"
"  --cca-mac N       set the CCA delay that the MAC assumes to N blocks\n"
"                    (after --cca)\n"
"  --cca-tail US     the carrier sense still reports a burst this long\n"
"                    after its end (give it after --phy; default 0)\n"
"  --tx-late P       this share of the bursts is on air one block later\n"
"  --rx-delay N      blocks between burst end and MAC as the receiver\n"
"                    really takes them, when the MAC is set for more with\n"
"                    --rx-latency (give it after --rx-latency)\n"
"  --access A        order | random: channel access (default order)\n"
"  --active MS       a station counts for the access order this long\n"
"  --open N          the open slot is first after every N-th exchange\n"
"                    (1 = always, 255 = never, default 2)\n"
"  --flow-csv FILE   one CSV row per flow\n"
"  --label TEXT      first column of the flow CSV\n");
}

static FILE *csv, *flow_csv;
static const char *label = "";
static unsigned phy_id;

/* ---------------------------------------------------- frame monitor */

static struct {
    fart_monitor_t *mon;
    int station;            /* 1..n, 0 = TX of all stations */
    bool realtime;
    uint32_t rate;
    struct timespec t0;
} mon;

static void sleep_ns(uint64_t ns)
{
    struct timespec ts = { (time_t)(ns / 1000000000ull),
                           (long)(ns % 1000000000ull) };
    while (nanosleep(&ts, &ts) != 0)
        ;
}

static void mon_frame(void *user, const struct macsim_frame *f)
{
    if (mon.station ? f->station != mon.station - 1 : !f->tx)
        return;
    uint64_t sim_ns = (uint64_t)((double)f->now * 1e9 / mon.rate);
    if (mon.realtime) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        uint64_t el = (uint64_t)(now.tv_sec - mon.t0.tv_sec) * 1000000000ull +
                      (uint64_t)(now.tv_nsec - mon.t0.tv_nsec);
        if (sim_ns > el)
            sleep_ns(sim_ns - el);
    } else {
        /* A short gap, so that a capture on lo does not drop bursts. */
        sleep_ns(50000);
    }
    /* The simulator has frames, not samples: no measurement, so the
     * record carries NaN and the SIM flag, never invented values. */
    struct fart_monitor_meta m = {
        .flags = FART_MON_F_SIM | (f->crc_ok ? FART_MON_F_CRC_OK : 0),
        .station = (uint16_t)(f->station + 1),
        .phy_id = (uint8_t)phy_id,
        .sample_rate = mon.rate,
        .start = f->t0,
        .end = f->t1,
        .time_ns = sim_ns ? sim_ns : 1,
        .rssi_db = NAN, .snr_db = NAN, .evm_db = NAN, .cfo_hz = NAN,
    };
    fart_monitor_frame(mon.mon, f->tx ? FART_MON_TX : FART_MON_RX, &m,
                       f->mpdu, f->len);
}
static const char *phy_name = "";

static size_t phy_airtime(void *user, size_t len)
{
    fart_phy_t *p = user;
    return p->ops->airtime(p, len);
}

/* --phy-of: a PHY for each profile of the group of --phy. */
static fart_phy_t *prof_phy[256];

static size_t prof_airtime(void *user, uint8_t id, size_t len)
{
    const struct fart_phy_profile *base, *pr;

    (void)user;
    if (!prof_phy[id]) {
        struct fart_phy_config pc = { .profile = id };

        base = fart_phy_profile_get(phy_id);
        pr = fart_phy_profile_get(id);
        if (!base || !pr || pr->framing != base->framing ||
            pr->sample_rate != base->sample_rate)
            return 0;
        prof_phy[id] = fart_phy_create(&pc);
        if (!prof_phy[id])
            return 0;
    }
    return prof_phy[id]->ops->airtime(prof_phy[id], len);
}

/* Take sample rate, symbol rate, MPDU limit and airtime from the PHY. */
static int use_phy(struct macsim_config *c, unsigned id)
{
    const struct fart_phy_profile *pr = fart_phy_profile_get(id);
    struct fart_phy_config pc = { .profile = id };
    fart_phy_t *p = pr ? fart_phy_create(&pc) : NULL;

    if (!p) {
        fprintf(stderr, "fart-macsim: unknown PHY profile %u\n", id);
        return -1;
    }
    c->sample_rate = pr->sample_rate;
    c->block = pr->sample_rate / 500u; /* 2 ms */
    c->sps = pr->k;
    c->max_mpdu = pr->max_frame_len;
    c->airtime_fn = phy_airtime;
    c->airtime_user = p;
    phy_name = pr->name;
    return 0;
}
static bool per_station;

static void header(void)
{
    printf("%-10s %2s %4s %8s %8s %6s %6s %6s %8s %8s %8s %6s | %8s %6s\n",
           "scenario", "n", "rts", "goodput", "norm", "jain", "p_col",
           "air", "lat_avg", "lat_p95", "lat_max", "drops", "model", "p_mod");
    printf("%-10s %2s %4s %8s %8s %6s %6s %6s %8s %8s %8s %6s | %8s %6s\n",
           "", "", "", "kbit/s", "", "", "", "", "ms", "ms", "ms", "",
           "kbit/s", "");
    if (csv)
        fprintf(csv, "scenario,n,rts,seed,goodput_bps,norm,jain,p_col,"
                     "airtime_frac,lat_mean_ms,lat_p95_ms,lat_max_ms,"
                     "msdu_delivered,msdu_dropped,attempts,collisions,"
                     "model_bps,model_p,model_tau,agg,agg_mean,"
                     "ba_timeouts,model_agg\n");
}

static int run(const char *name, const struct macsim_config *c, bool model)
{
    struct macsim_result r;
    struct macsim_model m = { 0 };
    double bitrate = (double)c->sample_rate / c->sps;

    if (macsim_run(c, &r) != 0) {
        fprintf(stderr, "%s: bad configuration\n", name);
        return -1;
    }
    if (model)
        macsim_model(c, &m);
    else
        m.goodput_bps = NAN, m.p = NAN, m.tau = NAN;
    printf("%-10s %2d %4s %8.2f %8.3f %6.3f %6.3f %6.3f %8.1f %8.1f %8.1f %6llu | ",
           name, c->n, c->mac.rts_threshold ? "on" : "off",
           r.goodput_bps / 1e3, r.goodput_bps / bitrate, r.jain,
           r.collision_prob, r.airtime_frac, r.latency_mean_ms,
           r.latency_p95_ms, r.latency_max_ms,
           (unsigned long long)r.msdu_dropped);
    if (isnan(m.goodput_bps))
        printf("%8s %6s\n", "-", "-");
    else
        printf("%8.2f %6.3f\n", m.goodput_bps / 1e3, m.p);
    if (csv)
        fprintf(csv, "%s,%d,%d,%llu,%.1f,%.4f,%.4f,%.4f,%.4f,%.2f,%.2f,%.2f,"
                     "%llu,%llu,%llu,%llu,%.1f,%.4f,%.5f,%u,%.2f,%llu,%u\n",
                name, c->n, c->mac.rts_threshold ? 1 : 0,
                (unsigned long long)c->seed, r.goodput_bps,
                r.goodput_bps / bitrate, r.jain, r.collision_prob,
                r.airtime_frac, r.latency_mean_ms, r.latency_p95_ms,
                r.latency_max_ms, (unsigned long long)r.msdu_delivered,
                (unsigned long long)r.msdu_dropped,
                (unsigned long long)r.attempts,
                (unsigned long long)r.collisions, m.goodput_bps, m.p, m.tau,
                c->mac.agg_max_frames > 1 ? c->mac.agg_max_frames : 1u,
                r.agg_mean, (unsigned long long)r.ba_timeouts,
                macsim_agg_frames(c));
    if (c->mac.agg_max_frames > 1)
        printf("    aggregates %llu, %.2f MPDUs each, BLOCK_ACK timeouts "
               "%llu\n", (unsigned long long)r.aggregates, r.agg_mean,
               (unsigned long long)r.ba_timeouts);
    if (c->nflows > 0) {
        printf("    host queue drops %llu, reverse grants %llu, CoDel drops "
               "%llu, push-outs %llu\n", (unsigned long long)r.host_drops,
               (unsigned long long)r.rdg_tx, (unsigned long long)r.aqm_drop,
               (unsigned long long)r.pushout);
        printf("    %-12s %8s %8s %9s %8s %8s %8s %8s %8s %6s\n", "flow",
               "sent", "deliv", "kbit/s", "lat_avg", "p50", "p95", "p99",
               "max", "cwnd");
    }
    for (int i = 0; i < c->nflows; i++) {
        const struct macsim_flow_result *fr = &r.flow[i];
        printf("    %-12s %8llu %8llu %9.2f %8.1f %8.1f %8.1f %8.1f %8.1f "
               "%6.1f\n", c->flow[i].name, (unsigned long long)fr->sent,
               (unsigned long long)fr->delivered, fr->goodput_bps / 1e3,
               fr->lat_mean_ms, fr->lat_p50_ms, fr->lat_p95_ms,
               fr->lat_p99_ms, fr->lat_max_ms, fr->cwnd_mean);
        if (flow_csv)
            fprintf(flow_csv, "%s,%llu,%s,%llu,%llu,%llu,%.1f,%.2f,%.2f,"
                    "%.2f,%.2f,%.2f,%.2f,%llu,%llu,%.3f,%llu,%llu,%llu,"
                    "%llu,%.2f,%llu,%llu,%llu,%.2f,%llu,%llu,%llu,%.4f\n",
                    label,
                    (unsigned long long)c->seed, c->flow[i].name,
                    (unsigned long long)fr->sent,
                    (unsigned long long)fr->delivered,
                    (unsigned long long)fr->lost_host, fr->goodput_bps,
                    fr->lat_mean_ms, fr->lat_p50_ms, fr->lat_p95_ms,
                    fr->lat_p99_ms, fr->lat_max_ms, fr->cwnd_mean,
                    (unsigned long long)fr->rto,
                    (unsigned long long)fr->loss_events, r.airtime_frac,
                    (unsigned long long)r.rdg_tx,
                    (unsigned long long)r.aqm_drop,
                    (unsigned long long)r.pushout,
                    (unsigned long long)r.host_drops, r.agg_mean,
                    (unsigned long long)r.ba_timeouts,
                    (unsigned long long)r.attempts,
                    (unsigned long long)r.collisions,
                    r.access_n ? 1e3 * r.access_wait_s / (double)r.access_n
                               : 0.0,
                    (unsigned long long)r.access_n,
                    (unsigned long long)r.access_turn,
                    (unsigned long long)r.tx_retry, r.jain);
    }
    if (per_station)
        for (int i = 0; i < c->n; i++)
            printf("    station %2d: %8.2f kbit/s  %6llu MSDUs  lat %8.1f ms"
                   "  retries %llu  fail %llu  ack_to %llu  cts_to %llu"
                   "  resp_prof %llu  access %llu  xifs %llu"
                   "  first_lost %llu\n",
                   i + 1, r.st[i].goodput_bps / 1e3,
                   (unsigned long long)r.st[i].msdu_delivered,
                   r.st[i].latency_mean_ms,
                   (unsigned long long)r.st[i].mac.tx_retry,
                   (unsigned long long)r.st[i].mac.tx_fail,
                   (unsigned long long)r.st[i].mac.ack_timeout,
                   (unsigned long long)r.st[i].mac.cts_timeout,
                   (unsigned long long)r.st[i].mac.tx_resp_profile,
                   (unsigned long long)r.st[i].mac.access_n,
                   (unsigned long long)r.st[i].mac.access_xifs,
                   (unsigned long long)r.st[i].mac.agg_pos_lost[0]);
    return 0;
}

static void print_timing(const struct macsim_config *c)
{
    struct fart_mac_config mc = c->mac;
    struct fart_mac_timing t;
    double k = 1e3 / c->sample_rate;

    size_t id = macsim_id_len(c);

    mc.sample_rate = c->sample_rate;
    fart_mac_derive_timing(&mc, c->block, macsim_airtime(c, 13 + id),
                           macsim_airtime(c, 11 + id), &t);
    if (c->airtime_fn)
        printf("# PHY: GMSK profile %s, %u S/s, %u samples/symbol "
               "(%.1f kbit/s), exact airtime\n", phy_name, c->sample_rate,
               c->sps, (double)c->sample_rate / c->sps / 1e3);
    else
        printf("# PHY model: %u S/s, %u samples/symbol (%.1f kbit/s), "
               "overhead %u symbols\n", c->sample_rate, c->sps,
               (double)c->sample_rate / c->sps / 1e3, c->overhead_syms);
    printf("# block %.3f ms, slot %.3f ms, SIFS %.3f ms, G %.3f ms, "
           "DIFS %.3f ms, EIFS %.3f ms, XIFS %.3f ms\n", t.block * k,
           t.slot * k, t.sifs * k, t.resp_gap * k, t.difs * k, t.eifs * k,
           t.xifs * k);
    printf("# airtime: DATA(%zu B MSDU) %.2f ms, ACK %.2f ms, RTS %.2f ms, "
           "CTS %.2f ms; ACK timeout %.3f ms\n", c->msdu_len,
           macsim_airtime(c, c->msdu_len + 13 + id) * k, t.ack_air * k,
           macsim_airtime(c, 10 + id) * k, t.cts_air * k, t.ack_timeout * k);
    printf("# a = slot / DATA airtime = %.4f\n",
           (double)t.slot / (double)macsim_airtime(c, c->msdu_len + 13 >
                                                   c->max_mpdu ? c->max_mpdu
                                                   : c->msdu_len + 13));
    struct macsim_burst_estimate e;
    macsim_burst_estimate(c, &e);
    if (e.fragments > 1)
        printf("# %u fragments per MSDU: burst %.1f ms with an ACK per "
               "fragment; estimate with one block ACK %.1f ms (-%.1f %%)\n",
               e.fragments, e.ack_each_s * 1e3, e.block_ack_s * 1e3,
               100.0 * (1.0 - e.block_ack_s / e.ack_each_s));
    if (c->mac.agg_max_frames > 1) {
        struct macsim_model m;

        fart_mac_timing_block_ack(&t, macsim_airtime(c, 22 + id));
        macsim_model(c, &m);
        printf("# aggregation: up to %u MPDUs, %u of %zu B MSDUs fit the "
               "airtime limit (%.1f ms on air); BLOCK_ACK %.2f ms, "
               "BLOCK_ACK timeout %.3f ms\n", c->mac.agg_max_frames,
               macsim_agg_frames(c), c->msdu_len, m.train_s * 1e3,
               t.ba_air * k, t.ba_timeout * k);
    }
    printf("# seed %llu, %.0f s simulated, %.0f s warm-up, MSDU %zu bytes, "
           "%s\n", (unsigned long long)c->seed, c->duration_s, c->warmup_s,
           c->msdu_len, c->load_pps > 0 ? "Poisson load" : "saturated");
}

enum {
    O_SEED = 256, O_DUR, O_WARM, O_MSDU, O_LOAD, O_TRAFFIC, O_RTS, O_FRAG,
    O_CWMIN, O_CWMAX, O_RETRY, O_HIDDEN, O_LOSS, O_NOEIFS, O_HELLO, O_RATE,
    O_BLOCK, O_SPS, O_OVH, O_PHY, O_TA, O_RXLAT, O_CSV, O_STATIONS, O_HELP, O_CALLSIGN,
    O_PAYLOAD, O_UDP, O_UDP_STATION, O_UDP_RT, O_HOTSPOT, O_OUTSIDER,
    O_AGG, O_AGG_AIR, O_MAX_BURST,
    O_FLOW, O_FLOW_START, O_HOSTQ, O_BACKLOG, O_QOS, O_QOS_CAP, O_QOS_TARGET,
    O_QOS_INTERVAL, O_RDG, O_TX_DELAY, O_PHASE, O_RX_DELAY, O_CCA, O_CCA_UNKNOWN, O_CCA_MAC, O_CCA_TAIL, O_TX_LATE, O_ACCESS,
    O_ACTIVE, O_OPEN, O_RDG_CHAIN, O_FLOW_CSV, O_LABEL, O_QOS_HOLD,
    O_PHY_OF, O_RESP, O_OLD,
};

int main(int argc, char **argv)
{
    static const struct option opts[] = {
        { "seed", 1, 0, O_SEED }, { "duration", 1, 0, O_DUR },
        { "warmup", 1, 0, O_WARM }, { "msdu", 1, 0, O_MSDU },
        { "load", 1, 0, O_LOAD }, { "traffic", 1, 0, O_TRAFFIC },
        { "rts", 1, 0, O_RTS }, { "frag", 1, 0, O_FRAG },
        { "cwmin", 1, 0, O_CWMIN }, { "cwmax", 1, 0, O_CWMAX },
        { "retry", 1, 0, O_RETRY }, { "hidden", 0, 0, O_HIDDEN },
        { "loss", 1, 0, O_LOSS }, { "no-eifs", 0, 0, O_NOEIFS },
        { "hello", 0, 0, O_HELLO }, { "rate", 1, 0, O_RATE },
        { "block", 1, 0, O_BLOCK }, { "sps", 1, 0, O_SPS }, { "phy", 1, 0, O_PHY },
        { "overhead", 1, 0, O_OVH }, { "turnaround", 1, 0, O_TA },
        { "rx-latency", 1, 0, O_RXLAT }, { "csv", 1, 0, O_CSV },
        { "stations", 0, 0, O_STATIONS }, { "callsign", 0, 0, O_CALLSIGN }, { "help", 0, 0, O_HELP },
        { "payload", 1, 0, O_PAYLOAD }, { "udp", 1, 0, O_UDP },
        { "udp-station", 1, 0, O_UDP_STATION },
        { "udp-realtime", 0, 0, O_UDP_RT },
        { "hotspot", 0, 0, O_HOTSPOT },
        { "hotspot-outsider", 0, 0, O_OUTSIDER },
        { "agg", 1, 0, O_AGG }, { "agg-airtime", 1, 0, O_AGG_AIR },
        { "max-burst", 1, 0, O_MAX_BURST },
        { "flow", 1, 0, O_FLOW }, { "flow-start", 1, 0, O_FLOW_START },
        { "hostq", 1, 0, O_HOSTQ }, { "backlog", 1, 0, O_BACKLOG },
        { "qos", 0, 0, O_QOS }, { "qos-cap", 1, 0, O_QOS_CAP },
        { "qos-target", 1, 0, O_QOS_TARGET },
        { "qos-interval", 1, 0, O_QOS_INTERVAL }, { "rdg", 0, 0, O_RDG },
        { "tx-delay", 1, 0, O_TX_DELAY }, { "phase", 0, 0, O_PHASE },
        { "rx-delay", 1, 0, O_RX_DELAY }, { "cca", 1, 0, O_CCA },
        { "cca-unknown", 0, 0, O_CCA_UNKNOWN }, { "cca-mac", 1, 0, O_CCA_MAC },
        { "tx-late", 1, 0, O_TX_LATE }, { "cca-tail", 1, 0, O_CCA_TAIL },
        { "access", 1, 0, O_ACCESS }, { "active", 1, 0, O_ACTIVE },
        { "open", 1, 0, O_OPEN }, { "rdg-chain", 1, 0, O_RDG_CHAIN },
        { "qos-hold", 1, 0, O_QOS_HOLD },
        { "flow-csv", 1, 0, O_FLOW_CSV }, { "label", 1, 0, O_LABEL },
        { "phy-of", 1, 0, O_PHY_OF }, { "resp-profile", 0, 0, O_RESP },
        { "old", 1, 0, O_OLD },
        { 0, 0, 0, 0 },
    };
    struct macsim_config c;
    int n = 0, o;
    bool hidden = false;
    const char *csv_path = NULL, *udp = NULL, *flow_csv_path = NULL;

    macsim_config_default(&c, 2);
    while ((o = getopt_long(argc, argv, "n:h", opts, NULL)) != -1) {
        switch (o) {
        case 'n': n = atoi(optarg); break;
        case O_SEED: c.seed = strtoull(optarg, NULL, 0); break;
        case O_DUR: c.duration_s = atof(optarg); break;
        case O_WARM: c.warmup_s = atof(optarg); break;
        case O_MSDU: c.msdu_len = (size_t)atoi(optarg); break;
        case O_LOAD: c.load_pps = atof(optarg); break;
        case O_TRAFFIC:
            if (!strcmp(optarg, "ring"))
                c.traffic = MACSIM_TRAFFIC_RING;
            else if (!strcmp(optarg, "sink"))
                c.traffic = MACSIM_TRAFFIC_SINK;
            else if (!strcmp(optarg, "bcast"))
                c.traffic = MACSIM_TRAFFIC_BCAST;
            else {
                usage();
                return 2;
            }
            break;
        case O_RTS: c.mac.rts_threshold = (size_t)atoi(optarg); break;
        case O_FRAG: c.mac.frag_threshold = (size_t)atoi(optarg); break;
        case O_CWMIN: c.mac.cw_min = (uint16_t)atoi(optarg); break;
        case O_CWMAX: c.mac.cw_max = (uint16_t)atoi(optarg); break;
        case O_RETRY: c.mac.retry_limit = (uint8_t)atoi(optarg); break;
        case O_AGG: {
            int v = atoi(optarg);
            c.mac.agg_max_frames = (uint8_t)(v < 1 ? 1 : v > 64 ? 64 : v);
            break;
        }
        case O_AGG_AIR:
            c.mac.agg_max_airtime_us = (uint32_t)(atof(optarg) * 1e3);
            break;
        case O_MAX_BURST:
            c.mac.max_burst_us = (uint32_t)(atof(optarg) * 1e3);
            break;
        case O_HIDDEN: hidden = true; break;
        case O_LOSS: c.loss = atof(optarg); break;
        case O_NOEIFS: c.no_rx_bad = true; break;
        case O_CALLSIGN: c.mac.flags |= FART_MAC_F_CALLSIGN_ALL; break;
        case O_HELLO: c.mac.flags &= ~FART_MAC_F_NO_HELLO; break;
        case O_RATE: c.sample_rate = (uint32_t)atoi(optarg); break;
        case O_BLOCK: c.block = (uint32_t)atoi(optarg); break;
        case O_SPS: c.sps = (uint32_t)atoi(optarg); break;
        case O_PHY:
            if (use_phy(&c, (unsigned)atoi(optarg)) != 0)
                return 2;
            phy_id = fart_phy_profile_get((unsigned)atoi(optarg))->id;
            break;
        case O_OVH: c.overhead_syms = (uint32_t)atoi(optarg); break;
        case O_TA: c.mac.turnaround_us = (uint32_t)atoi(optarg); break;
        case O_RXLAT: c.rx_latency_blocks = (uint32_t)atoi(optarg);
            c.mac.phy_rx_latency_us = (uint32_t)(1e6 * c.rx_latency_blocks *
                                                 c.block / c.sample_rate);
            break;
        case O_CSV: csv_path = optarg; break;
        case O_STATIONS: per_station = true; break;
        case O_PAYLOAD:
            if (!strcmp(optarg, "test"))
                c.payload = MACSIM_PAYLOAD_TEST;
            else if (!strcmp(optarg, "icmp"))
                c.payload = MACSIM_PAYLOAD_ICMP;
            else if (!strcmp(optarg, "udp"))
                c.payload = MACSIM_PAYLOAD_UDP;
            else {
                usage();
                return 2;
            }
            break;
        case O_UDP: udp = optarg; break;
        case O_UDP_STATION: mon.station = atoi(optarg); break;
        case O_UDP_RT: mon.realtime = true; break;
        case O_FLOW:
            if (c.nflows >= MACSIM_MAX_FLOWS ||
                macsim_flow_parse(optarg, &c.flow[c.nflows]) != 0) {
                fprintf(stderr, "fart-macsim: bad flow %s\n", optarg);
                return 2;
            }
            c.nflows++;
            break;
        case O_FLOW_START: {
            const char *eq = strchr(optarg, '=');
            int k = 0;
            for (; eq && k < c.nflows; k++)
                if (strlen(c.flow[k].name) == (size_t)(eq - optarg) &&
                    !strncmp(c.flow[k].name, optarg, (size_t)(eq - optarg)))
                    break;
            if (!eq || k == c.nflows) {
                fprintf(stderr, "fart-macsim: give --flow NAME:... before "
                                "--flow-start NAME=SEC\n");
                return 2;
            }
            c.flow[k].start_s = atof(eq + 1);
            break;
        }
        case O_HOSTQ: c.host_queue = (size_t)atoi(optarg); break;
        case O_BACKLOG: c.mac_backlog = (size_t)atoi(optarg); break;
        case O_QOS: c.mac.flags |= FART_MAC_F_QOS; break;
        case O_QOS_CAP: c.mac.qos_agg_cap_ms = (uint32_t)atoi(optarg); break;
        case O_QOS_TARGET: c.mac.qos_target_ms = (uint32_t)atoi(optarg); break;
        case O_QOS_INTERVAL:
            c.mac.qos_interval_ms = (uint32_t)atoi(optarg);
            break;
        case O_RDG: c.mac.flags |= FART_MAC_F_RDG; break;
        case O_TX_DELAY:
            c.tx_delay = (uint32_t)(atof(optarg) * 1e-6 * c.sample_rate);
            break;
        case O_PHASE: c.tick_phase = true; break;
        case O_RX_DELAY: c.rx_latency_blocks = (uint32_t)atoi(optarg); break;
        case O_CCA:
            c.cca_blocks = (uint32_t)atoi(optarg);
            c.mac.cca_latency_us = (uint32_t)(1e6 * c.cca_blocks * c.block /
                                              c.sample_rate);
            break;
        case O_CCA_UNKNOWN: c.mac.cca_latency_us = 0; break;
        case O_TX_LATE: c.tx_late = atof(optarg); break;
        case O_CCA_TAIL:
            c.cca_tail = (uint32_t)(atof(optarg) * c.sample_rate / 1e6);
            break;
        case O_CCA_MAC:
            c.mac.cca_latency_us = (uint32_t)(1e6 * atoi(optarg) * c.block /
                                              c.sample_rate);
            break;
        case O_ACCESS:
            if (!strcmp(optarg, "random"))
                c.mac.access = FART_MAC_ACCESS_RANDOM;
            else if (!strcmp(optarg, "order"))
                c.mac.access = FART_MAC_ACCESS_ORDER;
            else {
                usage();
                return 2;
            }
            break;
        case O_OPEN: c.mac.access_open = (uint8_t)atoi(optarg); break;
        case O_RDG_CHAIN: c.mac.rdg_chain_ms = (uint32_t)atoi(optarg); break;
        case O_ACTIVE: c.mac.access_active_ms = (uint32_t)atoi(optarg); break;
        case O_QOS_HOLD: c.mac.qos_agg_hold_ms = (uint32_t)atoi(optarg); break;
        case O_FLOW_CSV: flow_csv_path = optarg; break;
        case O_LABEL: label = optarg; break;
        case O_PHY_OF: {
            int i = 0, p = 0;

            if (sscanf(optarg, "%d:%d", &i, &p) != 2 || i < 1 ||
                i > MACSIM_MAX_STATIONS || p < 1 || p > 255 || !phy_id) {
                fprintf(stderr, "fart-macsim: --phy-of I:N after --phy\n");
                return 2;
            }
            if (prof_airtime(NULL, (uint8_t)p, 13) == 0) {
                fprintf(stderr, "fart-macsim: profile %d is not of the "
                        "group of profile %u\n", p, phy_id);
                return 2;
            }
            c.profile[i - 1] = (uint8_t)p;
            c.base_profile = (uint8_t)phy_id;
            c.airtime_profile_fn = prof_airtime;
            break;
        }
        case O_RESP: c.mac.flags |= FART_MAC_F_RESP_PROFILE; break;
        case O_OLD: {
            int i = atoi(optarg);

            if (i < 1 || i > MACSIM_MAX_STATIONS) {
                usage();
                return 2;
            }
            c.flags_off[i - 1] |= FART_MAC_F_RESP_PROFILE;
            break;
        }
        case O_HOTSPOT: c.hotspot = true; break;
        case O_OUTSIDER: c.hotspot = c.hotspot_outsider = true; break;
        default: usage(); return o == O_HELP || o == 'h' ? 0 : 2;
        }
    }
    if (csv_path) {
        csv = fopen(csv_path, "w");
        if (!csv) {
            perror(csv_path);
            return 1;
        }
    }
    if (flow_csv_path) {
        bool head = false;
        FILE *t = fopen(flow_csv_path, "r");
        if (!t)
            head = true;
        else
            fclose(t);
        flow_csv = fopen(flow_csv_path, "a");
        if (!flow_csv) {
            perror(flow_csv_path);
            return 1;
        }
        if (head)
            fprintf(flow_csv, "label,seed,flow,sent,delivered,lost_host,"
                    "goodput_bps,lat_mean_ms,lat_p50_ms,lat_p95_ms,"
                    "lat_p99_ms,lat_max_ms,cwnd_mean,rto,loss_events,"
                    "airtime_frac,rdg_tx,aqm_drop,pushout,host_drops,"
                    "agg_mean,ba_timeouts,attempts,collisions,"
                    "access_wait_ms,accesses,access_turn,tx_retry,jain\n");
    }
    if (c.nflows > 0 && n <= 0) {
        fprintf(stderr, "fart-macsim: --flow needs -n N\n");
        return 2;
    }
    if (udp) {
        char host[256];
        uint16_t port;
        if (n <= 0 || mon.station < 0 || mon.station > n) {
            fprintf(stderr, "fart-macsim: --udp needs -n N and "
                            "--udp-station 0..N\n");
            return 2;
        }
        if (fart_monitor_parse_addr(udp, host, sizeof(host), &port) != 0 ||
            !(mon.mon = fart_monitor_open_udp(host, port))) {
            fprintf(stderr, "fart-macsim: bad monitor address %s\n", udp);
            return 2;
        }
        mon.rate = c.sample_rate;
        clock_gettime(CLOCK_MONOTONIC, &mon.t0);
        c.frame_fn = mon_frame;
    }
    if (c.hotspot && n <= 0) {
        fprintf(stderr, "fart-macsim: --hotspot needs -n N\n");
        return 2;
    }
    print_timing(&c);
    header();

    int rc = 0;
    if (n > 0) {
        c.n = n;
        if (hidden)
            macsim_hide(&c, n > 2 ? 1 : 0, n - 1);
        bool model = !hidden && c.loss == 0.0 && c.load_pps == 0.0 && c.nflows == 0 &&
                     c.traffic != MACSIM_TRAFFIC_BCAST && !c.hotspot;
        if (c.hotspot)
            c.traffic = MACSIM_TRAFFIC_SINK; /* for the fairness index */
        rc = run(hidden ? "hidden" : c.hotspot ? "hotspot" : "custom", &c,
                 model);
    } else {
        static const int ns[] = { 2, 3, 4, 8 };
        size_t rts_thr = c.mac.rts_threshold ? c.mac.rts_threshold : 256;
        for (int pass = 0; pass < 2 && rc == 0; pass++) {
            for (size_t i = 0; i < sizeof(ns) / sizeof(ns[0]) && rc == 0; i++) {
                struct macsim_config s = c;
                s.n = ns[i];
                s.mac.rts_threshold = pass ? rts_thr : 0;
                rc = run("saturated", &s, true);
            }
        }
        /* Hidden terminal: 1 and 3 send to 2 and do not hear each other
         * (station numbers 2, 3 -> sink 1 in the simulator indices). */
        for (int pass = 0; pass < 2 && rc == 0; pass++) {
            struct macsim_config s = c;
            s.n = 3;
            s.traffic = MACSIM_TRAFFIC_SINK;
            macsim_hide(&s, 1, 2);
            s.mac.rts_threshold = pass ? rts_thr : 0;
            rc = run("hidden", &s, false);
        }
    }
    if (csv)
        fclose(csv);
    if (flow_csv)
        fclose(flow_csv);
    if (mon.mon) {
        struct fart_monitor_stats ms;
        fart_monitor_get_stats(mon.mon, &ms);
        printf("# monitor: %llu frames sent to %s, %llu dropped\n",
               (unsigned long long)ms.sent, udp,
               (unsigned long long)ms.dropped);
        fart_monitor_close(mon.mon);
    }
    if (c.airtime_user) {
        fart_phy_t *p = c.airtime_user;
        p->ops->destroy(p);
    }
    return rc ? 1 : 0;
}
