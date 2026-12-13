/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The block of memory of the front end of each profile
 * (fart_fe_mem_size()) for pieces of 256 and of 4096 samples, and of its
 * modulator (fart_fe_mod_mem_size(), for the longest burst). Built for
 * the host by scripts/fe-m33/build.sh: the pointers of the host are 8
 * bytes and those of the M33 4, so the M33 needs up to about 1 KiB less.
 */
#include <stdio.h>

#include "fart/fe.h"
#include "fart/phy.h"

int main(void)
{
    printf("profile,block_256,block_4096,mod\n");
    for (unsigned id = 1; id <= fart_phy_profile_count(); id++) {
        struct fart_fe_rx_config a = { .profile = id, .block = 256 };
        struct fart_fe_rx_config b = { .profile = id, .block = 4096 };
        struct fart_fe_mod_config m = { .profile = id };
        printf("%u,%zu,%zu,%zu\n", id, fart_fe_mem_size(&a),
               fart_fe_mem_size(&b), fart_fe_mod_mem_size(&m));
    }
    return 0;
}
