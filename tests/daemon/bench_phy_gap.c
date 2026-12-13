/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Cost of the PHY calls that fartd makes for a blanked block. fartd gives
 * the PHY silence in place of rx_gap(), because rx_gap() of the GMSK PHY
 * builds a new synchronizer. This program prints both costs per profile.
 * It fails only if the PHY does not work.
 */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "fart/phy.h"

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec * 1e-6;
}

int main(void)
{
    printf("%-3s %-14s %10s %12s %14s\n", "id", "profile", "block ms",
           "rx_gap ms", "silence ms");
    for (unsigned id = 1; id <= fart_phy_profile_count(); id++) {
        struct fart_phy_config c = { .profile = id };
        fart_phy_t *p = fart_phy_create(&c);
        const struct fart_phy_profile *pr = fart_phy_profile_get(id);
        size_t L;
        fart_cf32_t *z;
        double t, gap, sil;
        const int n = 10, nb = 200;

        if (!p || !pr) {
            fprintf(stderr, "profile %u: cannot create the PHY\n", id);
            return 1;
        }
        L = pr->sample_rate / 500u; /* 2 ms */
        z = calloc(L, sizeof(*z));
        if (!z)
            return 1;
        t = now_ms();
        for (int i = 0; i < n; i++)
            p->ops->rx_gap(p);
        gap = (now_ms() - t) / n;
        t = now_ms();
        for (int i = 0; i < nb; i++)
            p->ops->receive(p, z, L, (fart_sample_t)i * L);
        sil = (now_ms() - t) / nb;
        printf("%-3u %-14s %10.1f %12.2f %14.3f\n", id, pr->name, 2.0, gap, sil);
        free(z);
        p->ops->destroy(p);
    }
    return 0;
}
