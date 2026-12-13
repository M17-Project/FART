/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * HARQ sender policy of the MAC (src/mac/harq.c): the redundancy version
 * of each transmission of an MPDU.
 *
 * The receiver of a station with FART_CAP_HARQ_IR keeps the soft values
 * of a failed burst (fart_phy_set_harq(), ir) and combines it with any
 * later burst of the same frame, with any RV and any profile of its
 * family. Every RV decodes alone within 0.5 dB of RV 0 (src/phy/ldpc.h),
 * so the sender needs no knowledge of what the receiver kept. Rules:
 *
 *   1. the first transmission of an MPDU has RV 0;
 *   2. a peer without FART_CAP_HARQ_IR, a broadcast and every control
 *      frame get RV 0 (a chase receiver combines only equal bursts, an
 *      old receiver drops a burst with RV 1 to 3);
 *   3. retransmission k (k = 1, 2, ...) since the last restart has
 *      RV k mod 4: new parity bits each time, after RV 3 the cycle
 *      starts again (Chase combining of the repeated parts);
 *   4. a retransmission more than FART_MAC_HARQ_KEEP_MS after the last
 *      transmission restarts at RV 0: the receiver has dropped its soft
 *      values (its timeout is 3 s);
 *   5. a new fragment, an MSDU that goes back to the queue or a new
 *      window is a new MPDU (the state starts at zero).
 * The profile of a retransmission is free: rate selection may step
 * down, the receiver still combines.
 */
#ifndef FART_MAC_HARQ_H
#define FART_MAC_HARQ_H

#include <stdbool.h>
#include <stdint.h>

#include "fart/iq.h"

#define FART_MAC_HARQ_KEEP_MS 2000u

struct fart_mac_harq_tx {
    uint8_t n;             /* transmissions since the last restart */
    bool    any;           /* `last` is valid                      */
    fart_sample_t last;    /* start of the last transmission       */
};

/* RV of the next transmission of the MPDU with the state s at the time
 * now; updates s. peer_ir: the destination announced FART_CAP_HARQ_IR
 * and this station sends RVs (FART_MAC_F_HARQ_IR). keep: the time of
 * rule 4 in samples. */
unsigned fart_mac_harq_next_rv(struct fart_mac_harq_tx *s, bool peer_ir,
                               fart_sample_t now, uint64_t keep);

#endif
