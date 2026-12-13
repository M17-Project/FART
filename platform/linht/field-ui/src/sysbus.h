/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The system services of the LinHT on the system D-Bus: the battery of
 * linht-chargerd (org.m17project.linht.Charger1) and the GNSS of
 * linht-gnssd (org.m17project.linht.Gnss1). GetAll of their properties
 * into struct fu_prop (fieldlog.h parses them). Without libsystemd (a
 * PC) every call says "no service".
 */
#ifndef FU_SYSBUS_H
#define FU_SYSBUS_H

#include "fieldlog.h"

enum fu_service { FU_SVC_CHARGER, FU_SVC_GNSS };

/* Connect to the system bus and watch PropertiesChanged of Gnss1.
 * Returns 0 or -1 (then the getters return -1). */
int fu_bus_open(void);
void fu_bus_close(void);
/* fd to poll (POLLIN), or -1. */
int fu_bus_fd(void);
/* Handle what came on the bus. Returns true when a watched property
 * changed (the caller reads the properties again). */
bool fu_bus_process(void);
/* GetAll of one service: the count, or -1 when the service is not on the
 * bus (or no bus). */
int fu_bus_props(enum fu_service s, struct fu_prop *p, int max);

/*
 * Quiet lease of linht-chargerd (Charger1.Quiet): the charger in HIZ for
 * seconds (1 .. 300), renewed by calling again; 0 releases. The lease
 * belongs to this bus connection, so it ends when the UI ends. Returns
 * the granted seconds, or -1 with the short error name in err
 * ("LowBattery", "Fault", "Chip", "no daemon").
 */
int fu_bus_quiet(unsigned seconds, char *err, size_t len);

#endif
