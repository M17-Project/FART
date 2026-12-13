/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Traffic classes of the MAC queues: class parameters, CoDel and the
 * airtime share. See mac_qos.h, and the comment "Traffic classes" in
 * mac.c for how the MAC uses them.
 */
#include <math.h>

#include "mac_qos.h"

/*
 * CoDel runs on all classes but control. An interactive flow that the
 * link cannot carry (a game at 20 packets/s on profile 1) then loses
 * packets instead of waiting for seconds; a game packet that is late
 * by a second is of no use.
 *
 * Backoff per class. The window of the station (cw_min to cw_max, it
 * doubles after a failure) stays the one of the profile. A control or
 * interactive job draws from at most 4 or 8 slots, so that it wins the
 * medium against a best effort or bulk job of another station in most
 * accesses. A bulk job waits two slots more. On a link of two stations
 * this costs few collisions: the short window is used only by the few
 * frames of these classes.
 */
static const struct mac_qos_class classes[FART_MAC_CLASSES] = {
    [FART_MAC_CLASS_CONTROL]     = { .cw_cap = 3,      .aifs = 0, .aqm = false },
    [FART_MAC_CLASS_INTERACTIVE] = { .cw_cap = 7,      .aifs = 0, .aqm = true },
    [FART_MAC_CLASS_BEST_EFFORT] = { .cw_cap = 0xFFFF, .aifs = 0, .aqm = true },
    [FART_MAC_CLASS_BULK]        = { .cw_cap = 0xFFFF, .aifs = 2, .aqm = true },
};

unsigned mac_qos_clamp(unsigned cls)
{
    return cls < FART_MAC_CLASSES ? cls : FART_MAC_CLASS_BEST_EFFORT;
}

const struct mac_qos_class *mac_qos_class(unsigned cls)
{
    return &classes[mac_qos_clamp(cls)];
}

static uint64_t control_law(uint64_t t, uint64_t interval, uint32_t count)
{
    return t + (uint64_t)((double)interval / sqrt((double)count));
}

/* RFC 8289, section 5: dodequeue() and the state change of dequeue(). */
bool mac_qos_codel(struct mac_qos_codel *c, uint64_t now, uint64_t sojourn,
                   bool more, uint64_t target, uint64_t interval)
{
    bool ok_to_drop = false;

    if (sojourn < target || !more) {
        c->first_above = 0;
    } else if (c->first_above == 0) {
        c->first_above = now + interval;
    } else if (now >= c->first_above) {
        ok_to_drop = true;
    }

    if (c->dropping) {
        if (!ok_to_drop) {
            c->dropping = false;
            return false;
        }
        if (now >= c->drop_next) {
            c->count++;
            c->drop_next = control_law(c->drop_next, interval, c->count);
            return true;
        }
        return false;
    }
    if (!ok_to_drop)
        return false;
    /* Enter the dropping state. If it ended a short time ago, start near
     * the drop rate of that time. */
    c->dropping = true;
    uint32_t delta = c->count - c->lastcount;
    if (delta > 1 && now - c->drop_next < 16u * interval)
        c->count = delta;
    else
        c->count = 1;
    c->lastcount = c->count;
    c->drop_next = control_law(now, interval, c->count);
    return true;
}

void mac_qos_share_add(struct mac_qos_share *s, uint64_t now, double air,
                       double tau)
{
    if (now > s->t) {
        s->air *= exp(-(double)(now - s->t) / tau);
        s->t = now;
    }
    s->air += air;
}

double mac_qos_share_get(const struct mac_qos_share *s, uint64_t now,
                         double tau)
{
    double a = s->air;

    if (now > s->t)
        a *= exp(-(double)(now - s->t) / tau);
    return a / tau;
}
