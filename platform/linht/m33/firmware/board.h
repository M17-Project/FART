/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The two RPMsg links of the i.MX 93: the vrings that the reserved memory
 * of the LinHT device tree gives (vdev0vring0 at 0xa4000000, vdev1vring0
 * at 0xa4010000). The firmware uses the second, the user link.
 */
#ifndef FART_M33_BOARD_H
#define FART_M33_BOARD_H
#define VDEV0_VRING_BASE 0xa4000000u
#define VDEV1_VRING_BASE 0xa4010000u
#endif
