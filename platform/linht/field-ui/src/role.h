/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The role of the station (SET, Role): peer, client or hotspot, and the
 * settings of the role that SET changes. The UI keeps them in role.ini
 * (/etc/fart/role.ini), which fartd.ini includes after radio.ini and which
 * belongs to the UI as a whole. role.ini of a client or a hotspot includes
 * role-client.ini or role-hotspot.ini of the installer from the same
 * directory, with the addresses, pools and the wired network, and the keys
 * of the UI come after that line, so they win. No I/O here.
 */
#ifndef FU_ROLE_H
#define FU_ROLE_H

#include <stdbool.h>
#include <stddef.h>

#include "model.h"

enum fu_role { FU_ROLE_PEER, FU_ROLE_CLIENT, FU_ROLE_HOTSPOT, FU_ROLE_N };
/* The uplink of a hotspot: none, or the USB network of a laptop with the
 * addresses of the pool (routed) or behind the address of the unit
 * (NAT). */
enum fu_uplink { FU_UPLINK_OFF, FU_UPLINK_ROUTED, FU_UPLINK_NAT, FU_UPLINK_N };
enum fu_beacon { FU_BEACON_SILENT, FU_BEACON_SILENT_ID, FU_BEACON_PERIODIC,
                 FU_BEACON_N };

/* The interface of the uplink on USB. */
#define FU_UPLINK_IF "usb0"

/* fartd names: "peer", "client", "hotspot"; "silent", "silent-id",
 * "periodic". The screen: "PEER", "CLIENT", "HOTSPOT"; "off",
 * "USB routed", "USB NAT". */
extern const char *const fu_role_name[FU_ROLE_N];
extern const char *const fu_role_text[FU_ROLE_N];
extern const char *const fu_beacon_name[FU_BEACON_N];
extern const char *const fu_uplink_text[FU_UPLINK_N];
/* The index of a fartd name, -1 when it is not one. */
int fu_role_index(const char *name);

struct fu_roleconf {
    enum fu_role role;
    char net_name[FU_NAME_LEN];   /* hotspot: "" = the callsign */
    bool open;                 /* hotspot: [hotspot] open (closed is the
                                * default) */
    enum fu_beacon beacon;
    enum fu_uplink uplink;
    char network[FU_NAME_LEN]; /* client: [client] network, "any" */
};

/* Peer; for the other roles their defaults: a closed hotspot, silent,
 * the uplink USB routed, the network named after the callsign; a client
 * that joins any network. */
void fu_roleconf_init(struct fu_roleconf *c);
/* Read role.ini (keys that are not there keep their value). */
void fu_roleconf_parse(struct fu_roleconf *c, const char *text);
/*
 * The text of role.ini. dir is the directory of role.ini (the include of
 * the installer is DIR/role-client.ini or DIR/role-hotspot.ini), callsign
 * the name of a hotspot network without its own. Returns 0, or -1 when buf
 * is too small.
 */
int fu_roleconf_text(const struct fu_roleconf *c, const char *dir,
                     const char *callsign, char *buf, size_t len);
/* The network name of a hotspot: its own, else the callsign. */
const char *fu_roleconf_net_name(const struct fu_roleconf *c,
                                 const char *callsign);
/* A network name: 1 to 32 printable ASCII characters. */
bool fu_net_name_ok(const char *s);

/*
 * The role of the station now: status.role of fartd when it reports one,
 * else the role of role.ini.
 */
enum fu_role fu_station_role(const struct fu_station *st,
                             const struct fu_roleconf *c);
/* The role a neighbour announced (neighbour.role). */
enum fu_role fu_nb_role(const struct fu_neighbour *n);

#endif
