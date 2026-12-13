/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Airtime of the signed control frames. Runs one association (hotspot
 * N0CALL-1, network name "FART-NET", client N0CALL; the client asks for
 * an IPv4 address and a DTN node number), takes the frames as the MAC
 * built them and asks the PHY for their airtime on two profiles:
 * the 25 kHz default (1) and the 110 kHz QPSK profile (8), or the two given
 * on the command line. The airtime table of the control frames comes
 * from here. A second table gives the same frames on all PHY profiles,
 * with two more variants of the signed HELLO: with a KEY_REQUEST for one
 * key id and with our PUBKEY.
 *
 *   hotspot_airtime [PROFILE PROFILE]
 *   hotspot_airtime --csv      the second table as CSV: frame, variant,
 *                              bytes, profile, profile_name, airtime_ms
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fart/phy.h"
#include "hotspot_rig.h"

static void no_rx(void *user, const uint8_t *frame, size_t len,
                  const struct fart_phy_rx_meta *meta)
{
    (void)user; (void)frame; (void)len; (void)meta;
}

int main(int argc, char **argv)
{
    static const char *const cs[] = { "N0CALL-1", "N0CALL" };
    static const uint8_t ip[4] = { 10, 73, 0, 1 }, first[4] = { 10, 73, 0, 10 };
    unsigned profiles[] = { FART_PHY_DEFAULT_PROFILE, 8 };
    bool csv = argc == 2 && !strcmp(argv[1], "--csv");

    if (argc == 3) {
        profiles[0] = (unsigned)atoi(argv[1]);
        profiles[1] = (unsigned)atoi(argv[2]);
    } else if (argc != 1 && !csv) {
        fprintf(stderr, "usage: hotspot_airtime [PROFILE PROFILE | --csv]\n");
        return 2;
    }
    for (int p = 0; p < 2; p++)
        if (!fart_phy_profile_get(profiles[p])) {
            fprintf(stderr, "no PHY profile %u\n", profiles[p]);
            return 2;
        }
    (void)sta_stats;
    struct fart_mac_config hc, ac, xc;
    struct fart_keydb db;
    struct net n;
    struct frame {
        const char *name;
        size_t len;
        bool signed_;
    } f[10];
    struct variant {
        const char *frame, *variant;
        size_t len;
    } v[12];
    int nv = 0;
    int nf = 0;

    hc = rig_cfg(FART_MAC_ROLE_HOTSPOT, 1, cs[0], FART_MAC_AUTH_REQUIRE, true);
    hc.net_name = "FART-NET";
    hc.hello_interval_ms = 10000;
    memcpy(hc.ipv4, ip, 4);
    hc.ipv4_prefix = 24;
    memcpy(hc.pool.ipv4_first, first, 4);
    hc.pool.ipv4_count = 50;
    hc.pool.ipv4_prefix = 24;
    memcpy(hc.pool.gateway, ip, 4);
    hc.pool.ipn_first = 7300;
    hc.pool.ipn_count = 50;
    ac = rig_cfg(FART_MAC_ROLE_CLIENT, 2, cs[1], FART_MAC_AUTH_REQUIRE, true);
    ac.join_request = FART_REQ_IPV4 | FART_REQ_DTN_IPN;
    /* a third station that the hotspot does not know: it gets a REJECT */
    xc = rig_cfg(FART_MAC_ROLE_CLIENT, 3, "N0CALL-9", FART_MAC_AUTH_OFF, true);

    memset(&n, 0, sizeof(n));
    rig_db(&db, cs, 2);
    struct sta *h = net_add(&n, &hc, &db);
    struct sta *a = net_add(&n, &ac, &db);
    struct sta *x = net_add(&n, &xc, NULL);
    if (!net_until_state(&n, a, FART_ASSOC_ASSOCIATED, 20000) ||
        !net_until_state(&n, x, FART_ASSOC_REJECTED, 20000)) {
        fprintf(stderr, "the association did not complete\n");
        return 1;
    }
    net_run(&n, 15000); /* a HELLO of the client with its new address */

#define ADD(nm, st, type) do { \
        f[nf++] = (struct frame){ nm, (st)->last_len[type], true }; \
        f[nf++] = (struct frame){ nm, (st)->last_len[type] - \
                                      FART_AUTH_TLV_LEN, false }; \
    } while (0)
    ADD("HELLO", a, FART_FT_HELLO);
    ADD("BEACON", h, FART_FT_BEACON);
    ADD("JOIN", a, FART_FT_JOIN);
    ADD("ACCEPT", h, FART_FT_ACCEPT);
    ADD("REJECT", h, FART_FT_REJECT);
#undef ADD

    /* The variants of the second table. The rig sends no KEY_REQUEST and
     * no PUBKEY (that needs a stranger), so these two HELLO frames are the
     * signed HELLO plus the TLV: type and length (2 bytes) and one key id
     * (8) or the public key (32). The airtime comes from the same PHY
     * function as for the frames that the MAC built. */
    for (int i = 0; i < nf; i++) {
        v[nv++] = (struct variant){ f[i].name,
                                    f[i].signed_ ? "signed" : "unsigned",
                                    f[i].len };
        if (!strcmp(f[i].name, "HELLO") && f[i].signed_) {
            v[nv++] = (struct variant){ "HELLO", "signed+key_request",
                                        f[i].len + 2 + FART_AUTH_KEYID_LEN };
            v[nv++] = (struct variant){ "HELLO", "signed+pubkey",
                                        f[i].len + 2 + FART_AUTH_PUBKEY_LEN };
        }
    }
    if (csv) {
        printf("frame,variant,bytes,profile,profile_name,airtime_ms\n");
        for (unsigned id = 1; id <= 9; id++) {
            const struct fart_phy_profile *pr = fart_phy_profile_get(id);
            struct fart_phy_config pc = { .sample_rate = pr->sample_rate,
                .profile = id, .rx_cb = no_rx };
            fart_phy_t *ph = fart_phy_create(&pc);

            if (!ph) {
                fprintf(stderr, "no PHY profile %u\n", id);
                return 1;
            }
            for (int i = 0; i < nv; i++)
                printf("%s,%s,%zu,%u,%s,%.2f\n", v[i].frame, v[i].variant,
                       v[i].len, id, pr->name,
                       1e3 * (double)ph->ops->airtime(ph, v[i].len) /
                       pr->sample_rate);
            ph->ops->destroy(ph);
        }
        net_free(&n);
        fart_keydb_free(&db);
        return 0;
    }

    printf("%-7s %-8s %5s", "frame", "", "bytes");
    fart_phy_t *phy[2];
    for (int p = 0; p < 2; p++) {
        const struct fart_phy_profile *pr =
            fart_phy_profile_get(profiles[p]);
        struct fart_phy_config pc = { .sample_rate = pr->sample_rate,
            .profile = profiles[p], .rx_cb = no_rx };
        phy[p] = fart_phy_create(&pc);
        if (!phy[p]) {
            fprintf(stderr, "no PHY profile %u\n", profiles[p]);
            return 1;
        }
        printf("  %u %-12s", profiles[p], pr->name);
    }
    printf("\n");
    for (int i = 0; i < nf; i++) {
        printf("%-7s %-8s %5zu", f[i].name,
               f[i].signed_ ? "signed" : "unsigned", f[i].len);
        for (int p = 0; p < 2; p++) {
            const struct fart_phy_profile *pr =
                fart_phy_profile_get(profiles[p]);
            double ms = 1e3 * (double)phy[p]->ops->airtime(phy[p], f[i].len) /
                        pr->sample_rate;
            printf("  %11.2f ms", ms);
        }
        printf("\n");
    }
    for (int p = 0; p < 2; p++)
        phy[p]->ops->destroy(phy[p]);

    /* the second table: airtime in ms on all profiles */
    fart_phy_t *all[9];
    printf("\n%-7s %-18s %5s", "frame", "variant", "bytes");
    for (unsigned id = 1; id <= 9; id++) {
        const struct fart_phy_profile *pr = fart_phy_profile_get(id);
        struct fart_phy_config pc = { .sample_rate = pr->sample_rate,
            .profile = id, .rx_cb = no_rx };

        all[id - 1] = fart_phy_create(&pc);
        if (!all[id - 1]) {
            fprintf(stderr, "no PHY profile %u\n", id);
            return 1;
        }
        printf("  %5s%u", "p", id);
    }
    printf("   (ms)\n");
    for (int i = 0; i < nv; i++) {
        printf("%-7s %-18s %5zu", v[i].frame, v[i].variant, v[i].len);
        for (unsigned id = 1; id <= 9; id++)
            printf("  %6.1f", 1e3 * (double)all[id - 1]->ops->airtime(all[id - 1],
                                                                       v[i].len) /
                   fart_phy_profile_get(id)->sample_rate);
        printf("\n");
    }
    for (unsigned id = 0; id < 9; id++)
        all[id]->ops->destroy(all[id]);
    net_free(&n);
    fart_keydb_free(&db);
    return 0;
}
