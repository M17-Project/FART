/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Airtime of the IPv6 configuration traffic on the radio link, for three
 * ways to give a client its addresses:
 *
 *   slaac    the textbook way: router solicitation and advertisement,
 *            MLD reports and duplicate address detection on the radio
 *            link, and a periodic advertisement of the hotspot
 *   dhcp-pd  DHCPv6 prefix delegation over the radio link for the prefix
 *            of the network behind the client (on top of slaac)
 *   fart     what FART does: the prefix is one element of the ACCEPT
 *            frame, the prefix of the callsign needs no frame at all
 *
 * The lengths of the neighbour discovery messages are those of the
 * RFCs for a link without link-layer addresses (the router
 * advertisement comes from fart_ra_build()). The DHCPv6 lengths are
 * estimates, marked so in the output. The ACCEPT frames come from the
 * MAC: one association with and one without the IPv6 request. Every
 * message is one broadcast DATA frame of 13 bytes of MAC header plus the
 * datagram, and the PHY gives its airtime. The channel access (DIFS,
 * backoff) is not in the numbers.
 *
 *   ip6_airtime [--csv] [PROFILE PROFILE]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fart/net.h"
#include "fart/phy.h"
#include "hotspot_rig.h"

#define DATA_HDR 13u
#define IP6_HDR  40u

static void no_rx(void *user, const uint8_t *frame, size_t len,
                  const struct fart_phy_rx_meta *meta)
{
    (void)user; (void)frame; (void)len; (void)meta;
}

/* Length of the ACCEPT of one association. */
static size_t accept_len(uint16_t request)
{
    static const uint8_t ip[4] = { 10, 73, 0, 1 }, first[4] = { 10, 73, 0, 10 };
    static const uint8_t pool[16] = { 0x20, 0x01, 0x0d, 0xb8, 0x00, 0x73 };
    struct fart_mac_config hc, ac;
    struct net n;
    size_t len;

    hc = rig_cfg(FART_MAC_ROLE_HOTSPOT, 1, "N0CALL-1", FART_MAC_AUTH_OFF, false);
    hc.net_name = "FART-NET";
    memcpy(hc.ipv4, ip, 4);
    hc.ipv4_prefix = 24;
    memcpy(hc.pool.ipv4_first, first, 4);
    hc.pool.ipv4_count = 50;
    hc.pool.ipv4_prefix = 24;
    memcpy(hc.pool.gateway, ip, 4);
    memcpy(hc.pool.ipv6_prefix, pool, 16);
    hc.pool.ipv6_prefix_len = 48;
    hc.pool.ipv6_client_len = 64;
    ac = rig_cfg(FART_MAC_ROLE_CLIENT, 2, "N0CALL", FART_MAC_AUTH_OFF, false);
    ac.join_request = request;
    memset(&n, 0, sizeof(n));
    struct sta *h = net_add(&n, &hc, NULL);
    struct sta *a = net_add(&n, &ac, NULL);
    if (!net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 20000)) {
        fprintf(stderr, "the association did not complete\n");
        exit(1);
    }
    len = h->last_len[FART_FT_ACCEPT];
    net_free(&n);
    return len;
}

int main(int argc, char **argv)
{
    unsigned profiles[] = { FART_PHY_DEFAULT_PROFILE, 11 };
    bool csv = argc > 1 && !strcmp(argv[1], "--csv");
    int arg = csv ? 2 : 1;
    uint8_t buf[FART_RA_MAX_LEN];
    struct fart_ra ra;
    struct msg {
        const char *scheme, *name, *when;
        size_t mpdu;      /* bytes on air, 0 = the difference below */
        size_t base;      /* fart: the frame without the element    */
        unsigned count;   /* per event                               */
        bool estimate;
    } m[16];
    int nm = 0;

    (void)sta_stats;
    (void)rig_db;
    (void)net_run;
    if (argc == arg + 2) {
        profiles[0] = (unsigned)atoi(argv[arg]);
        profiles[1] = (unsigned)atoi(argv[arg + 1]);
    } else if (argc != arg) {
        fprintf(stderr, "usage: ip6_airtime [--csv] [PROFILE PROFILE]\n");
        return 2;
    }

    /* the advertisement of a router on a link without link-layer
     * addresses: one prefix and the MTU */
    memset(&ra, 0, sizeof(ra));
    ra.hop_limit = 64;
    ra.router_lifetime_s = 1800;
    ra.mtu = 1500;
    ra.nprefix = 1;
    ra.prefix[0].len = 64;
    size_t ra_len = fart_ra_build(&ra, buf, sizeof(buf));
    size_t acc6 = accept_len(FART_REQ_IPV4 | FART_REQ_IPV6);
    size_t acc4 = accept_len(FART_REQ_IPV4);

#define M(s, n, w, len, c, e) \
    m[nm++] = (struct msg){ s, n, w, DATA_HDR + IP6_HDR + (len), 0, c, e }
    /* RFC 4861: RS 8 bytes. RFC 3810: MLDv2 report with one record, 8 +
     * 20, behind a hop-by-hop header of 8 bytes; sent twice per group,
     * one group (solicited-node) for the two addresses of a station.
     * RFC 4862 and 7527: DAD solicitation 24 bytes + nonce option 8, one
     * per address (link-local and global). */
    M("slaac", "router solicitation", "join", 8, 1, false);
    M("slaac", "router advertisement", "join", ra_len, 1, false);
    M("slaac", "MLDv2 report", "join", 8 + 28, 2, false);
    M("slaac", "DAD neighbour solicitation", "join", 32, 2, false);
    M("slaac", "router advertisement (periodic)", "every 600 s", ra_len, 1,
      false);
    /* DHCPv6-PD (RFC 8415), UDP 8 + header 4 + client id 14 + IA_PD 16
     * (+ IA prefix 29) + elapsed time 6 (+ server id 14): estimates */
    M("dhcp-pd", "Solicit", "join", 8 + 4 + 14 + 16 + 6, 1, true);
    M("dhcp-pd", "Advertise", "join", 8 + 4 + 14 + 14 + 16 + 29, 1, true);
    M("dhcp-pd", "Request", "join", 8 + 4 + 14 + 14 + 16 + 29 + 6, 1, true);
    M("dhcp-pd", "Reply", "join", 8 + 4 + 14 + 14 + 16 + 29, 1, true);
    M("dhcp-pd", "Renew and Reply", "every T1", 8 + 4 + 14 + 14 + 16 + 29, 2,
      true);
#undef M
    m[nm++] = (struct msg){ "fart", "IPV6 element of the ACCEPT", "join",
                            acc6, acc4, 1, false };
    m[nm++] = (struct msg){ "fart", "IPV6 element of the ACCEPT",
                            "every lease renewal", acc6, acc4, 1, false };
    m[nm++] = (struct msg){ "fart", "prefix of the callsign", "never",
                            0, 0, 0, false };

    if (csv)
        printf("scheme,message,when,count,bytes_on_air,estimate,profile,"
               "name,airtime_ms\n");
    for (int p = 0; p < 2; p++) {
        const struct fart_phy_profile *pr =
            fart_phy_profile_get(profiles[p]);
        struct fart_phy_config pc = { .profile = profiles[p], .rx_cb = no_rx };
        double join[3] = { 0, 0, 0 };
        fart_phy_t *phy;

        if (!pr) {
            fprintf(stderr, "no PHY profile %u\n", profiles[p]);
            return 2;
        }
        pc.sample_rate = pr->sample_rate;
        phy = fart_phy_create(&pc);
        if (!phy)
            return 1;
        if (!csv)
            printf("profile %u %s\n%-8s %-32s %-20s %5s %6s %10s\n",
                   profiles[p], pr->name, "scheme", "message", "when", "count",
                   "bytes", "airtime");
        for (int i = 0; i < nm; i++) {
            double ms = 0;
            size_t bytes = m[i].mpdu;

            if (m[i].base) { /* what the element adds to the frame */
                ms = 1e3 * (double)(phy->ops->airtime(phy, m[i].mpdu) -
                                    phy->ops->airtime(phy, m[i].base)) /
                     pr->sample_rate;
                bytes = m[i].mpdu - m[i].base;
            } else if (m[i].mpdu) {
                ms = 1e3 * m[i].count *
                     (double)phy->ops->airtime(phy, m[i].mpdu) /
                     pr->sample_rate;
            }
            if (!strcmp(m[i].when, "join"))
                join[!strcmp(m[i].scheme, "slaac") ? 0 :
                     !strcmp(m[i].scheme, "dhcp-pd") ? 1 : 2] += ms;
            if (csv)
                printf("%s,%s,%s,%u,%zu,%d,%u,%s,%.2f\n", m[i].scheme,
                       m[i].name, m[i].when, m[i].count, bytes,
                       m[i].estimate, profiles[p], pr->name, ms);
            else
                printf("%-8s %-32s %-20s %5u %6zu %7.2f ms%s\n", m[i].scheme,
                       m[i].name, m[i].when, m[i].count, bytes, ms,
                       m[i].estimate ? " (estimate)" : "");
        }
        if (csv) {
            printf("slaac,TOTAL per join,join,0,0,0,%u,%s,%.2f\n",
                   profiles[p], pr->name, join[0]);
            printf("slaac+dhcp-pd,TOTAL per join,join,0,0,1,%u,%s,%.2f\n",
                   profiles[p], pr->name, join[0] + join[1]);
            printf("fart,TOTAL per join,join,0,0,0,%u,%s,%.2f\n",
                   profiles[p], pr->name, join[2]);
        } else {
            printf("per join: slaac %.1f ms, slaac + dhcp-pd %.1f ms, fart "
                   "%.1f ms\n\n", join[0], join[0] + join[1], join[2]);
        }
        /* the FART exchange needs some airtime, and at most a tenth of
         * the airtime of plain SLAAC */
        if (join[2] <= 0 || join[2] * 10 > join[0]) {
            fprintf(stderr, "unexpected airtime: fart %.2f ms, slaac %.2f "
                    "ms\n", join[2], join[0]);
            return 1;
        }
        phy->ops->destroy(phy);
    }
    return 0;
}
