/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Quiet lease of the LinHT charger daemon (linht-chargerd, LinHT-utils
 * branch linht-chargerd) for fart-linht-ctl.
 *
 * The daemon owns the BQ25792 charger. A quiet lease puts the charger in
 * HIZ: the unit runs from its battery and the charger adds no noise to
 * the receiver. The lease follows the use of the radio: fartd says with
 * the request "active 1" when the radio is in use (the transmitter is
 * on, or a test session runs) and with "active 0" when it is idle again.
 * An idle radio has no lease, the charger charges. While the radio is
 * active the helper holds one lease for the whole active time, never
 * per burst: leaving HIZ restarts the converter, and its transient would
 * land at the start of a receive.
 *
 * Modes (--charger-quiet):
 *   off    no lease, no D-Bus
 *   on     lease while the radio is active (the daemon still ends it on
 *          a low battery, its own limits stay the floor)
 *   auto   lease while the radio is active and the state of charge is at
 *          least TAKE % (default 50). Below TAKE the lease ends, and it
 *          is taken again at RESUME % (default TAKE + 20), so that a node
 *          on USB power does not cycle its battery around one value.
 *          Before the first reading of the state of charge there is no
 *          lease.
 *
 * The operator choice "Charger: charge" of the link mode (link.conf
 * charge = yes, SET of the field UI) wins over the lease: with it the
 * helper takes no lease while the radio is in use for the transmitter
 * switch (the link, aiming, the search). A test session (fartd
 * [radio] active = always: field test, PA test) stays quiet. The helper
 * reads link.conf (--link-conf) at each "active" request and at each SoC
 * check, so a change in SET counts within 15 s.
 *
 * Nothing here blocks: every D-Bus call is asynchronous and the replies
 * are handled when the main loop has time (not in transmit state). When
 * the daemon is absent the helper logs it once and runs on, the radio
 * never waits for the charger.
 */
#ifndef FART_LINHT_CHARGER_H
#define FART_LINHT_CHARGER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum lc_mode { LC_OFF, LC_ON, LC_AUTO };

/* Pure part: decides whether a lease is wanted. No I/O, unit tested. */
struct lc_policy {
    enum lc_mode mode;
    double take_soc;     /* auto: lease while SoC >= take_soc         */
    double resume_soc;   /* auto: after a low end, again at resume_soc */
    bool soc_known;      /* auto: a state of charge was read          */
    bool low;            /* auto: SoC fell below take_soc              */
    bool active;         /* the radio is in use ("active 1")          */
    bool charge;         /* the operator chose charging for this use  */
    bool want;           /* last decision                             */
};

/* Parse "off", "on" or "auto". 0, or -1. */
int lc_mode_parse(const char *s, enum lc_mode *mode);
const char *lc_mode_name(enum lc_mode mode);
/* Idle radio, no SoC known yet: no lease. */
void lc_policy_init(struct lc_policy *p, enum lc_mode mode, double take_soc,
                    double resume_soc);
/* New SoC reading (NaN when unknown: the battery state stays). Returns
 * whether a lease is wanted now. */
bool lc_policy_update(struct lc_policy *p, double soc);
/* The radio is in use or idle. Returns whether a lease is wanted now. */
bool lc_policy_set_active(struct lc_policy *p, bool active);
/* The operator chose charging for the present use (no lease even when
 * active). Returns whether a lease is wanted now. */
bool lc_policy_set_charge(struct lc_policy *p, bool charge);
/* The text of link.conf: true when it has charge = yes (also on, true,
 * 1). Comments after '#'. No key, or NULL: false (the default no). */
bool lc_link_conf_charge(const char *text);

/* Client with sd-bus. Only when built with libsystemd
 * (FART_LINHT_CHARGER_DBUS); without it lc_open() says so once and the
 * other calls do nothing. */
struct lc_client;

/* NULL in mode off. Messages go to standard error, each one once. */
struct lc_client *lc_open(const struct lc_policy *policy, int64_t now_ms);
/* For poll(): fd < 0 when there is nothing to wait for. timeout_ms is the
 * time to the next own action (-1: none). */
void lc_poll_fds(struct lc_client *c, int64_t now_ms, int *fd, short *events,
                 int *timeout_ms);
/* Handle replies and run the timers. Call it after poll(), not in
 * transmit state. */
void lc_process(struct lc_client *c, int64_t now_ms);
/* The radio is in use (true) or idle. Only the state changes here; the
 * lease is taken or released by the next lc_process(). NULL is fine. */
void lc_set_active(struct lc_client *c, bool active, int64_t now_ms);
/* The use of the radio: session = a test session (fartd
 * [radio] active = always), which ignores link.conf. Default false. */
void lc_set_session(struct lc_client *c, bool session);
/* link.conf of the link mode (charge = yes: no lease outside a test
 * session). NULL or "": none. The path is kept, not copied. */
void lc_set_link_conf(struct lc_client *c, const char *path);
/* "charger=quiet soc=73.2 mode=auto active=1 charge=0" and similar, for the
 * "charger" and "active" requests. charger is quiet (lease held), noisy
 * (no lease), none (no daemon) or off (mode off). */
void lc_describe(const struct lc_client *c, char *buf, size_t cap);
/* Release the lease and close the bus. NULL is fine. */
void lc_close(struct lc_client *c);

/* Timing, ms. */
#define LC_CHECK_MS   15000   /* SoC check, retry after a refusal  */
#define LC_RENEW_MS   60000   /* lease renewal                     */
#define LC_LEASE_S    120     /* requested lease length            */

#endif
