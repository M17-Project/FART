/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "role.h"
#include "radio.h"

#include <stdio.h>
#include <string.h>

const char *const fu_role_name[FU_ROLE_N] = { "peer", "client", "hotspot" };
const char *const fu_role_text[FU_ROLE_N] = { "PEER", "CLIENT", "HOTSPOT" };
const char *const fu_beacon_name[FU_BEACON_N] = { "silent", "silent-id",
                                                  "periodic" };
const char *const fu_uplink_text[FU_UPLINK_N] = { "off", "USB routed",
                                                  "USB NAT" };

int fu_role_index(const char *name)
{
    for (int i = 0; i < FU_ROLE_N; i++)
        if (!strcmp(name, fu_role_name[i]))
            return i;
    return -1;
}

void fu_roleconf_init(struct fu_roleconf *c)
{
    memset(c, 0, sizeof(*c));
    c->role = FU_ROLE_PEER;
    c->beacon = FU_BEACON_SILENT;
    c->uplink = FU_UPLINK_ROUTED;
    snprintf(c->network, sizeof(c->network), "any");
}

void fu_roleconf_parse(struct fu_roleconf *c, const char *text)
{
    char v[64];
    int i;

    if (fu_ini_get(text, "station", "role", v, sizeof(v)) &&
        (i = fu_role_index(v)) >= 0)
        c->role = (enum fu_role)i;
    if (fu_ini_get(text, "hotspot", "network_name", v, sizeof(v)))
        snprintf(c->net_name, sizeof(c->net_name), "%.32s", v);
    if (fu_ini_get(text, "hotspot", "open", v, sizeof(v)))
        c->open = !strcmp(v, "yes");
    if (fu_ini_get(text, "hotspot", "beacon_mode", v, sizeof(v)))
        for (i = 0; i < FU_BEACON_N; i++)
            if (!strcmp(v, fu_beacon_name[i]))
                c->beacon = (enum fu_beacon)i;
    if (fu_ini_get(text, "uplink", "interface", v, sizeof(v))) {
        if (!strcmp(v, "none")) {
            c->uplink = FU_UPLINK_OFF;
        } else {
            c->uplink = FU_UPLINK_ROUTED;
            if (fu_ini_get(text, "uplink", "ipv4", v, sizeof(v)) &&
                !strcmp(v, "nat"))
                c->uplink = FU_UPLINK_NAT;
        }
    }
    if (fu_ini_get(text, "client", "network", v, sizeof(v)) && v[0])
        snprintf(c->network, sizeof(c->network), "%.32s", v);
}

const char *fu_roleconf_net_name(const struct fu_roleconf *c,
                                 const char *callsign)
{
    return c->net_name[0] ? c->net_name : callsign;
}

int fu_roleconf_text(const struct fu_roleconf *c, const char *dir,
                     const char *callsign, char *buf, size_t len)
{
    int n = snprintf(buf, len,
                     "# Written by fart-field-ui (SET, Role). The UI replaces "
                     "this file.\n[station]\nrole = %s\n",
                     fu_role_name[c->role]);

    if (n < 0 || (size_t)n >= len)
        return -1;
    if (c->role == FU_ROLE_HOTSPOT) {
        n += snprintf(buf + n, len - (size_t)n,
                      "include = %s/role-hotspot.ini\n[hotspot]\n"
                      "network_name = %s\nopen = %s\nbeacon_mode = %s\n"
                      "[uplink]\n",
                      dir, fu_roleconf_net_name(c, callsign),
                      c->open ? "yes" : "no", fu_beacon_name[c->beacon]);
        if (n >= 0 && (size_t)n < len && c->uplink == FU_UPLINK_OFF)
            n += snprintf(buf + n, len - (size_t)n, "interface = none\n");
        else if (n >= 0 && (size_t)n < len)
            n += snprintf(buf + n, len - (size_t)n,
                          "interface = " FU_UPLINK_IF "\nipv4 = %s\n",
                          c->uplink == FU_UPLINK_NAT ? "nat" : "routed");
    } else if (c->role == FU_ROLE_CLIENT) {
        n += snprintf(buf + n, len - (size_t)n,
                      "include = %s/role-client.ini\n[client]\nnetwork = %s\n",
                      dir, c->network);
    }
    return n >= 0 && (size_t)n < len ? 0 : -1;
}

bool fu_net_name_ok(const char *s)
{
    size_t n = strlen(s);

    if (n < 1 || n >= FU_NAME_LEN)
        return false;
    for (; *s; s++)
        if (*s < ' ' || *s > '~')
            return false;
    return true;
}

enum fu_role fu_station_role(const struct fu_station *st,
                             const struct fu_roleconf *c)
{
    int i = st->valid ? fu_role_index(st->role) : -1;

    return i >= 0 ? (enum fu_role)i : c->role;
}

enum fu_role fu_nb_role(const struct fu_neighbour *n)
{
    int i = fu_role_index(n->role);

    return i >= 0 ? (enum fu_role)i : FU_ROLE_PEER;
}
