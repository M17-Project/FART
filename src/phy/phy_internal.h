/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Internal interface between the PHY implementations (cgmsk.c, lphy.c). */
#ifndef FART_PHY_INTERNAL_H
#define FART_PHY_INTERNAL_H

#include "fart/fe.h"
#include "fart/phy.h"

/* The counters of a front end that runs elsewhere, from its events
 * (fart_phy_rx_event()): every decoded header is a HEADER event or a
 * DROP for the header or the length, as fart_fe_get_stats() counts them
 * in the front end itself. The gaps are not counted, because a gap with
 * no burst open has no event. */
static inline void fart_phy_fe_count(struct fart_fe_stats *s, const struct fart_fe_event *ev)
{
    if (ev->type == FART_FE_EV_HEADER) {
        s->detected++;
    } else if (ev->type == FART_FE_EV_DROP) {
        switch (ev->u.drop.reason) {
        case FART_FE_DROP_HEADER:
            s->detected++;
            s->header_errors++;
            break;
        case FART_FE_DROP_LENGTH:
            s->detected++;
            s->too_long++;
            break;
        case FART_FE_DROP_CAPTURE:
            s->captured++;
            break;
        default:
            break;
        }
    }
}

/* FART burst PHY (profiles with framing FART_PHY_FRAMING_GMSK). */
fart_phy_t *fart_phy_cgmsk_create(const struct fart_phy_config *cfg,
                                  const struct fart_phy_profile *pr);
bool fart_phy_is_cgmsk(const fart_phy_t *p);
/* fart_phy_rx_event() */
void fart_phy_cgmsk_event(fart_phy_t *p, const struct fart_fe_event *ev,
                          const void *data, size_t len);
void fart_phy_cgmsk_get_stats(fart_phy_t *p, struct fart_phy_stats *st);
void fart_phy_cgmsk_set_carrier_cancel(fart_phy_t *p, bool on);
void fart_phy_cgmsk_set_event_tap(fart_phy_t *p, fart_phy_event_fn fn, void *user);
/* fart_phy_set_capture() */
int fart_phy_cgmsk_set_capture(fart_phy_t *p, float margin_db);

/* Linear burst PHY (profiles with framing FART_PHY_FRAMING_LINEAR). */
fart_phy_t *fart_phy_lphy_create(const struct fart_phy_config *cfg,
                                 const struct fart_phy_profile *pr);
bool fart_phy_is_lphy(const fart_phy_t *p);
void fart_phy_lphy_event(fart_phy_t *p, const struct fart_fe_event *ev,
                         const void *data, size_t len);
void fart_phy_lphy_get_stats(fart_phy_t *p, struct fart_phy_stats *st);
void fart_phy_lphy_set_carrier_cancel(fart_phy_t *p, bool on);
void fart_phy_lphy_set_event_tap(fart_phy_t *p, fart_phy_event_fn fn, void *user);
int fart_phy_lphy_set_capture(fart_phy_t *p, float margin_db);

#endif
