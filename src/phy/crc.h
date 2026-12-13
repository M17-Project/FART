/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * CRC-32 of the payload of a burst: the IEEE 802.3 polynomial
 * 0x04C11DB7, reflected, initial value and final XOR 0xFFFFFFFF (the
 * common "CRC-32" of zlib and Ethernet). The burst carries it after the
 * frame, most significant byte first.
 */
#ifndef FART_PHY_CRC_H
#define FART_PHY_CRC_H

#include <stddef.h>
#include <stdint.h>

uint32_t fart_crc32(const uint8_t *d, size_t n);

#endif
