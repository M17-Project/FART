/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The constructor of the PHY and the functions that go to the PHY of the
 * framing: a profile of the FART burst framing goes to cgmsk.c, a linear
 * profile to lphy.c. The profile table is in the front end library
 * (fe/profiles.c).
 */
#include "fart/fe.h"
#include "fart/frontend.h"
#include "fart/phy.h"
#include "phy_internal.h"
#include "fe/gburst.h"
#include "fe/lburst.h"

int fart_phy_set_carrier_cancel(fart_phy_t *p, bool on)
{
    if (fart_phy_is_cgmsk(p)) {
        fart_phy_cgmsk_set_carrier_cancel(p, on);
        return 0;
    }
    if (fart_phy_is_lphy(p)) {
        fart_phy_lphy_set_carrier_cancel(p, on);
        return 0;
    }
    return -1;
}

int fart_phy_set_capture(fart_phy_t *p, float margin_db)
{
    if (fart_phy_is_cgmsk(p))
        return fart_phy_cgmsk_set_capture(p, margin_db);
    if (fart_phy_is_lphy(p))
        return fart_phy_lphy_set_capture(p, margin_db);
    return -1;
}

void fart_phy_get_stats(fart_phy_t *p, struct fart_phy_stats *st)
{
    if (fart_phy_is_cgmsk(p))
        fart_phy_cgmsk_get_stats(p, st);
    else if (fart_phy_is_lphy(p))
        fart_phy_lphy_get_stats(p, st);
    else
        *st = (struct fart_phy_stats){ 0 };
}

fart_phy_t *fart_phy_create(const struct fart_phy_config *cfg)
{
    const struct fart_phy_profile *pr =
        fart_phy_profile_get(cfg->profile);
    if (!pr)
        return NULL;
    if (cfg->sample_rate != 0 && cfg->sample_rate != pr->sample_rate)
        return NULL;
    if (pr->framing == FART_PHY_FRAMING_GMSK)
        return fart_phy_cgmsk_create(cfg, pr);
    if (pr->framing == FART_PHY_FRAMING_LINEAR)
        return fart_phy_lphy_create(cfg, pr);
    return NULL;
}

int fart_phy_set_event_tap(fart_phy_t *p, fart_phy_event_fn fn, void *user)
{
    p = fart_phy_frontend_inner(p);
    if (fart_phy_is_cgmsk(p)) {
        fart_phy_cgmsk_set_event_tap(p, fn, user);
        return 0;
    }
    if (fart_phy_is_lphy(p)) {
        fart_phy_lphy_set_event_tap(p, fn, user);
        return 0;
    }
    return -1;
}

int fart_phy_tx_header(fart_phy_t *p, size_t len, uint8_t hdr[4])
{
    struct fart_phy_info info;
    const struct fart_phy_profile *pr;

    if (!p || p->ops->get_info(p, &info) != 0)
        return -1;
    pr = fart_phy_profile_get(info.phy_id);
    if (!pr || len == 0 || len > pr->max_frame_len)
        return -1;
    if (pr->framing == FART_PHY_FRAMING_LINEAR)
        lp_make_header(pr, len, fart_phy_get_code(p), fart_phy_get_tx_rv(p), hdr);
    else if (pr->framing == FART_PHY_FRAMING_GMSK)
        cg_make_header(pr, len, fart_phy_get_code(p), fart_phy_get_tx_rv(p), hdr);
    else
        return -1;
    return 0;
}

int fart_phy_rx_event(fart_phy_t *p, const struct fart_fe_event *ev,
                      const void *data, size_t len)
{
    if (fart_phy_is_cgmsk(p) && ev->framing == FART_PHY_FRAMING_GMSK) {
        fart_phy_cgmsk_event(p, ev, data, len);
        return 0;
    }
    if (fart_phy_is_lphy(p) && ev->framing == FART_PHY_FRAMING_LINEAR) {
        fart_phy_lphy_event(p, ev, data, len);
        return 0;
    }
    return -1;
}
