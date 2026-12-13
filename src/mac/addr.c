/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Node address helpers without state: the first choice of an automatic
 * address from the callsign, and the rule that decides which of two
 * stations keeps a contested address. The state machine is in mac.c
 * ("node address" section).
 */
#include <stddef.h>

#include "fart/mac.h"

fart_addr_t fart_mac_addr_from_callsign(const char *callsign)
{
    uint32_t h = 2166136261u; /* FNV-1a, 32 bits */

    if (callsign == NULL || callsign[0] == '\0')
        return FART_ADDR_NONE;
    for (size_t i = 0; callsign[i]; i++) {
        uint8_t c = (uint8_t)callsign[i];

        if (c >= 'a' && c <= 'z')
            c = (uint8_t)(c - 'a' + 'A');
        h = (h ^ c) * 16777619u;
    }
    /* The low bits of FNV-1a of similar callsigns are not independent:
     * mix all bits (the 32-bit finalizer of MurmurHash3). */
    h ^= h >> 16;
    h *= 0x85EBCA6Bu;
    h ^= h >> 13;
    h *= 0xC2B2AE35u;
    h ^= h >> 16;
    /* 1 .. 0xFFFE: never the reserved address, never broadcast */
    return (fart_addr_t)(1u + h % 0xFFFEu);
}

int fart_mac_addr_claim_cmp(uint8_t flags_a, uint32_t uid_a,
                            uint8_t flags_b, uint32_t uid_b)
{
    int fa = (flags_a & FART_ADDR_F_FIXED) != 0;
    int fb = (flags_b & FART_ADDR_F_FIXED) != 0;
    /* a fixed address is never tentative */
    int ea = fa || !(flags_a & FART_ADDR_F_TENTATIVE);
    int eb = fb || !(flags_b & FART_ADDR_F_TENTATIVE);

    if (fa != fb)
        return fa - fb;
    if (ea != eb)
        return ea - eb;
    return uid_a > uid_b ? 1 : uid_a < uid_b ? -1 : 0;
}
