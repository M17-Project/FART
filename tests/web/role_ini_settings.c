/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Helper of test_role_ini.py, which compares the role.ini of the web UI
 * with the one of the field UI through the configuration parser of fartd.
 *
 *   role_ini_settings load FILE...
 *       loads the files in this order as fartd does and prints the
 *       settings of the role and of the forwarding, one per line
 *   role_ini_settings field DIR ROLE UPLINK
 *       prints the role.ini of the field UI (SET, Role) for the role
 *       peer, client or hotspot and the uplink 0 (off), 1 (USB routed)
 *       or 2 (USB NAT); exit code 77 in a build without the field UI
 */
#include "config.h"
#ifdef FU_CORE
#include "role.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int load(int n, char **file)
{
    struct fd_config c;
    char err[512] = "";

    fd_config_defaults(&c);
    for (int i = 0; i < n; i++) {
        if (fd_config_load(&c, file[i], err, sizeof(err)) != 0) {
            fprintf(stderr, "%s: %s\n", file[i], err);
            return 1;
        }
    }
    if (fd_config_finish(&c, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    printf("role=%d\n", c.role);
    printf("net_name=%s\n", c.net_name);
    printf("net_want=%s\n", c.net_want);
    printf("hotspot_open=%d\n", c.hotspot_open);
    printf("beacon_mode=%d\n", c.beacon_mode);
    printf("lan_if=%s\n", c.lan_if);
    printf("lan_ipv4=%s\n", c.lan_ipv4 == FD_FWD_NAT ? "nat" : "off");
    printf("uplink_if=%s\n", c.uplink_if);
    printf("uplink_auto=%d\n", c.uplink_auto);
    printf("uplink_ipv4=%s\n", c.uplink_ipv4 == FD_FWD_NAT ? "nat" :
           c.uplink_ipv4 == FD_FWD_ROUTED ? "routed" : "off");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 3 && !strcmp(argv[1], "load"))
        return load(argc - 2, argv + 2);
    if (argc == 5 && !strcmp(argv[1], "field")) {
#ifdef FU_CORE
        struct fu_roleconf rc;
        char text[1024];
        int role = fu_role_index(argv[3]);
        int up = atoi(argv[4]);

        if (role < 0 || up < 0 || up >= FU_UPLINK_N)
            return 2;
        fu_roleconf_init(&rc);
        rc.role = (enum fu_role)role;
        rc.uplink = (enum fu_uplink)up;
        if (fu_roleconf_text(&rc, argv[2], "N0CALL", text, sizeof(text)) != 0)
            return 1;
        fputs(text, stdout);
        return 0;
#else
        return 77;
#endif
    }
    fprintf(stderr, "usage: role_ini_settings load FILE... | "
                    "field DIR ROLE UPLINK\n");
    return 2;
}
