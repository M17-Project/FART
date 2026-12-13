/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * What the MAC gives to the Chase combining of the PHY (fart_phy_set_harq):
 * the bits of an MPDU that the sender changes when it sends the MPDU
 * again. All other bits of a retransmission are the bits of the first
 * transmission.
 *
 *   flags     RETRY: set from the second transmission on.
 *             BA_REQ: set if the MPDU is the last one of its aggregate,
 *             and the aggregate of the retransmission is another one.
 *   duration  the time after the frame: the rest of the aggregate and
 *             the BLOCK_ACK; another value in another aggregate.
 */
#include <string.h>

#include "fart/mac.h"
#include "mac_frame.h"
#include "mac_harq.h"

size_t fart_mac_harq_mask(uint8_t *mask, size_t cap)
{
    if (cap < FART_HDR_LEN)
        return 0;
    memset(mask, 0, FART_HDR_LEN);
    mask[1] = FART_FF_RETRY | FART_FF_BA_REQ;
    mask[8] = 0xFF;
    mask[9] = 0xFF;
    return FART_HDR_LEN;
}

/* ------------------------------------------------- sender policy */

unsigned fart_mac_harq_next_rv(struct fart_mac_harq_tx *s, bool peer_ir,
                               fart_sample_t now, uint64_t keep)
{
    if (s->any && now > s->last && now - s->last > keep)
        s->n = 0;          /* the receiver has forgotten: restart */
    unsigned rv = peer_ir ? s->n % 4u : 0u;
    if (s->n < 255u)
        s->n++;
    s->any = true;
    s->last = now;
    return rv;
}
