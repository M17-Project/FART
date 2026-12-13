/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Lengths of the payload codes: see geom.h. */
#include <string.h>

#include "conv.h"
#include "geom.h"

#define CORE_ROWS 4u /* rows of base graph 2 with the core parity */

/* Set of the lifting size z (TS 38.212 Table 5.3.2-1): z = a 2^j with
 * a = 2, 3, 5, 7, 9, 11, 13 or 15. Returns 8 if z is not a lifting size. */
static unsigned lift_set(unsigned z)
{
    static const unsigned odd[8] = { 1, 3, 5, 7, 9, 11, 13, 15 };
    static const unsigned max[8] = { 256, 384, 320, 224, 288, 352, 208, 240 };
    unsigned b = z;
    if (z < 2)
        return 8;
    while (b % 2 == 0)
        b /= 2;
    for (unsigned i = 0; i < 8; i++)
        if (odd[i] == b)
            return z <= max[i] ? i : 8;
    return 8;
}

static bool is_lift_size(unsigned z)
{
    return lift_set(z) < 8;
}

int fart_ldpc_plan(size_t info_bits, int rate, struct fart_ldpc_plan *pl)
{
    unsigned num, den;
    switch (rate) {
    case FART_LDPC_R12: num = 1; den = 2; break;
    case FART_LDPC_R34: num = 3; den = 4; break;
    case FART_LDPC_R56: num = 5; den = 6; break;
    default: return -1;
    }
    if (info_bits == 0)
        return -1;
    memset(pl, 0, sizeof(*pl));
    pl->info_bits = info_bits;
    pl->ncw = (unsigned)((info_bits + FART_LDPC_K_MAX - 1) / FART_LDPC_K_MAX);
    unsigned k = (unsigned)((info_bits + pl->ncw - 1) / pl->ncw);
    if (k < 40)
        k = 40;     /* shortest block of base graph 2 */
    pl->k = k;
    pl->kb = k > 640 ? 10 : k > 560 ? 9 : k > 192 ? 8 : 6;
    unsigned z = (k + pl->kb - 1) / pl->kb;
    if (z < 2)
        z = 2;
    while (!is_lift_size(z))
        z++;
    pl->z = z;
    pl->set = lift_set(z);
    pl->e = (k * den + num - 1) / num;
    /* parity bits on air, and the rows that make them */
    unsigned par = pl->e - (k - 2 * z);
    pl->rows = (par + z - 1) / z;
    if (pl->rows < CORE_ROWS)
        pl->rows = CORE_ROWS;
    if (pl->rows > FART_LDPC_ROWS)
        return -1;
    pl->tx_bits = (size_t)pl->ncw * pl->e;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Convolutional code (payload.h)                                      */

static int is_conv(int fec)
{
    return fec == FART_PHY_FEC_CONV_R12 || fec == FART_PHY_FEC_CONV_R34;
}

size_t fart_payload_bytes(int fec, size_t len)
{
    size_t k = len + FART_PAYLOAD_CRC_LEN;
    return is_conv(fec) ? fart_conv_enc_bytes(fec, k) : 0;
}

/* ------------------------------------------------------------------ */
/* Codes of a profile (pfec.h)                                         */

int fart_pfec_ldpc_rate(const struct fart_phy_profile *pr)
{
    switch (pr->fec) {
    case FART_PHY_FEC_CONV_R12: return FART_LDPC_R12;
    case FART_PHY_FEC_CONV_R34: return FART_LDPC_R34;
    case FART_PHY_FEC_LDPC_R56: return FART_LDPC_R56;
    default:                    return FART_LDPC_NONE;
    }
}

size_t fart_pfec_ldpc_bits(const struct fart_phy_profile *pr, size_t len)
{
    struct fart_ldpc_plan pl;
    if (fart_ldpc_plan(8u * (len + FART_PAYLOAD_CRC_LEN),
                       fart_pfec_ldpc_rate(pr), &pl) != 0)
        return 0;
    return (pl.tx_bits + 7u) & ~(size_t)7u;
}

size_t fart_coded_bits(int code, const struct fart_phy_profile *pr,
                       size_t len)
{
    if (fart_pfec_is_ldpc(code, pr))
        return fart_pfec_ldpc_bits(pr, len);
    return 8u * fart_payload_bytes(pr->fec, len);
}

uint8_t fart_hdr_crc8(const uint8_t *d, size_t n, uint8_t crc)
{
    for (size_t i = 0; i < n; i++) {
        crc ^= d[i];
        for (int b = 0; b < 8; b++)
            crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x07) : (uint8_t)(crc << 1);
    }
    return crc;
}
