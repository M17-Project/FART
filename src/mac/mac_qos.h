/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Traffic classes of the MAC queues: the parts that need no internals of
 * mac.c (class parameters, CoDel, the airtime share estimate). mac.c
 * calls them from its section "Traffic classes".
 *
 * Times are sample indices, as everywhere in the MAC.
 */
#ifndef FART_MAC_QOS_H
#define FART_MAC_QOS_H

#include <stdbool.h>
#include <stdint.h>

#include "fart/mac.h"

/* Medium access of a class, an EDCA-like rule in contention window
 * terms: the backoff of a job of this class is at most cw_cap slots
 * (when the window of the station is larger), plus aifs slots. */
struct mac_qos_class {
    uint16_t cw_cap;
    uint8_t  aifs;
    bool     aqm;      /* CoDel on this class                         */
};
const struct mac_qos_class *mac_qos_class(unsigned cls);

/* The class to use for `cls` (an out of range value is best effort). */
unsigned mac_qos_clamp(unsigned cls);

/*
 * CoDel (RFC 8289), state of one queue. mac_qos_codel() is called for
 * the MSDU at the head of the queue when it leaves the queue, with its
 * sojourn time. `more`: another MSDU of the class waits behind it (CoDel
 * does not drop the last packet of a queue). Returns true if the MSDU
 * is to be dropped; the caller then calls again for the next one.
 */
struct mac_qos_codel {
    uint64_t first_above;  /* 0 = sojourn below the target             */
    uint64_t drop_next;
    uint32_t count, lastcount;
    bool     dropping;
};
bool mac_qos_codel(struct mac_qos_codel *c, uint64_t now, uint64_t sojourn,
                   bool more, uint64_t target, uint64_t interval);

/*
 * Share of the airtime that a class used, an exponential average with
 * the time constant `tau` (samples): air / time.
 */
struct mac_qos_share {
    double   air;          /* decayed airtime, samples                  */
    uint64_t t;            /* time of the last update                   */
};
void   mac_qos_share_add(struct mac_qos_share *s, uint64_t now, double air,
                         double tau);
double mac_qos_share_get(const struct mac_qos_share *s, uint64_t now,
                         double tau);

#endif /* FART_MAC_QOS_H */
