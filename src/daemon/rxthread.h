/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Receive worker of the linear profiles (fart/phy.h) as a thread. */
#ifndef FARTD_RXTHREAD_H
#define FARTD_RXTHREAD_H

#include "fart/phy.h"

/* Start a thread that decodes the bursts of phy (a linear PHY). It ends
 * with the PHY. Returns 0, or -1. */
int fd_rxthread_start(fart_phy_t *phy);

#endif
