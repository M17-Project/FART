/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "app.h"
#include "json.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TOAST_S 3.0

void fu_app_init(struct fu_app *a)
{
    memset(a, 0, sizeof(*a));
    a->screen = FS_STATUS;
    a->tab = FS_STATUS;
    a->ping_count = 5;
    a->side_ping_count = 3;
    a->perf_minutes = 1;
    a->ft_pa_conf = -1;
    a->pa_pending = -1;
    a->fartd_pa = -1;
    a->band_lo_hz = 430e6;
    a->band_hi_hz = 440e6;
    a->edit_step = 1;
    fu_uiconf_init(&a->uc);
    fu_linkconf_init(&a->lc);
    fu_link_init(&a->link);
    fu_lq_init(&a->lq);
    fu_cfo_reset(&a->cfo, 0);
    fu_wfa_init(&a->wf, NULL);
    a->choose_back = FS_SET;
    fu_roleconf_init(&a->rc);
    a->rc_want = a->rc;
}

double fu_app_bw(const struct fu_app *a, unsigned profile)
{
    return fu_profile_bw(a->prof, a->nprof, profile);
}

bool fu_app_profile_runs(const struct fu_app *a, const struct fu_station *st,
                         unsigned profile)
{
    return !st->radio_rate_fixed ||
           fmod(st->radio_rate_fixed,
                fu_profile_rate(a->prof, a->nprof, profile)) == 0.0;
}

const char *const fu_backend_name[FU_BACKEND_N] = { "linht-hwd", "linht-m33" };

int fu_backend_index(const char *name)
{
    for (int i = 0; i < FU_BACKEND_N; i++)
        if (!strcmp(name, fu_backend_name[i]))
            return i;
    return -1;
}

const char *fu_backend_short(const char *name)
{
    int i = fu_backend_index(name);

    return i == FU_BACKEND_HWD ? "hwd" : i == FU_BACKEND_M33 ? "m33" : "";
}

static bool backend_runs(const struct fu_app *a, enum fu_backend b, unsigned profile)
{
    return b != FU_BACKEND_M33 ||
           fmod(FU_M33_RATE, fu_profile_rate(a->prof, a->nprof, profile)) == 0.0;
}

unsigned fu_backend_profile(const struct fu_app *a, const struct fu_station *st,
                            enum fu_backend b)
{
    unsigned last = a->nprof ? a->prof[a->nprof - 1].id : 13;

    if (st->profile && backend_runs(a, b, st->profile))
        return st->profile;
    for (unsigned p = last; p >= 1; p--)
        if (backend_runs(a, b, p) &&
            fu_band_ok(st->rf_center_hz + st->freq_corr_hz, fu_app_bw(a, p),
                       a->band_lo_hz, a->band_hi_hz))
            return p;
    return 0;
}

enum fu_screen fu_screen_tab(const struct fu_app *a, enum fu_screen s)
{
    switch (s) {
    case FS_STATUS: case FS_HEAR: case FS_SET: case FS_TEST:
        return s;
    case FS_PEER:
        return FS_HEAR;
    case FS_CHOOSE:
        /* the busy question belongs to the screen it came from */
        return a->choose_back == FS_SET ? FS_SET
                                        : fu_screen_tab(a, a->choose_back);
    case FS_PA_HOLD: case FS_TEXT: case FS_KEY:
        return FS_SET;
    case FS_RUN:
        return a->run_back == FS_PEER ? FS_HEAR : FS_TEST;
    case FS_EDIT: case FS_CONFIRM:
        return a->tab;
    default:
        return FS_TEST;
    }
}

/* fartd restarts or a setting is applied: the SET screen waits. */
static bool busy_now(const struct fu_app *a, double now)
{
    return a->busy[0] && now < a->busy_until;
}

void fu_app_toast(struct fu_app *a, const char *msg, double now)
{
    snprintf(a->toast, sizeof(a->toast), "%s", msg);
    a->toast_until = now + TOAST_S;
}

void fu_app_overlay(struct fu_app *a, const char *title, const char *text,
                    const char *sub, bool bad, double now)
{
    snprintf(a->overlay_title, sizeof(a->overlay_title), "%s", title);
    snprintf(a->overlay, sizeof(a->overlay), "%s", text);
    snprintf(a->overlay_sub, sizeof(a->overlay_sub), "%s", sub);
    a->overlay_bad = bad;
    a->overlay_until = now + 2.0;
}

/* ------------------------------------------------------------ buttons */

void fu_btn_init(struct fu_side *s, double long_s)
{
    memset(s, 0, sizeof(*s));
    s->long_s = long_s;
}

enum fu_side_ev fu_side_input(struct fu_side *s, int value, double now)
{
    if (value == 1) {                  /* pressed */
        if (!s->down) {
            s->down = true;
            s->long_done = false;
            s->t_down = now;
        }
        return FU_SIDE_NONE;
    }
    if (value != 0 || !s->down)        /* repeat, or release without press */
        return FU_SIDE_NONE;
    s->down = false;
    if (s->long_done)
        return FU_SIDE_UP;
    if (now - s->t_down >= s->long_s) {
        s->long_done = true;           /* the timer did not run: late long */
        return FU_SIDE_LONG;
    }
    return FU_SIDE_NONE;
}

enum fu_side_ev fu_side_tick(struct fu_side *s, double now)
{
    if (s->down && !s->long_done && now - s->t_down >= s->long_s) {
        s->long_done = true;
        return FU_SIDE_LONG;
    }
    return FU_SIDE_NONE;
}

double fu_side_wait(const struct fu_side *s, double now)
{
    if (!s->down || s->long_done)
        return -1;
    double w = s->t_down + s->long_s - now;
    return w < 0 ? 0 : w;
}

/* --------------------------------------------------------------- link */

const char *fu_link_name(enum fu_link_state s)
{
    switch (s) {
    case FL_SEARCH: return "SEARCHING";
    case FL_FOUND: return "CONNECTING";
    case FL_LINK: return "ACTIVE";
    case FL_BUSY: return "BUSY";
    case FL_READY: return "READY";
    default: return "OFF";
    }
}

double fu_link_snr_min(unsigned profile)
{
    /* field-test.py PROFILES: the "low SNR" limit of each profile */
    static const double t[14] = { 7, 7, 8, 11, 15, 21, 27, 6, 8, 11,
                                  15, 21, 22, 27 };

    return profile < 14 ? t[profile] : 27;
}

void fu_link_init(struct fu_link *l)
{
    memset(l, 0, sizeof(*l));
    l->t_rev = -1e9;
    l->t_probe = -1e9;
    l->t_frame = -1e9;
    l->frames = -1;
}

static void link_state(struct fu_link *l, enum fu_link_state s, double now)
{
    if (l->state != s) {
        l->state = s;
        l->t_state = now;
    }
}

void fu_link_set(struct fu_link *l, bool on, double now)
{
    long long frames = l->frames;

    fu_link_init(l);
    l->frames = frames;
    l->on = on;
    l->state = on ? FL_SEARCH : FL_OFF;
    l->t_state = now;
}

bool fu_link_update(struct fu_link *l, const struct fu_neighbour *p,
                    unsigned profile, double now)
{
    enum fu_link_state old = l->state;
    bool good;

    if (p && p->rx_frames >= 0) {
        if (l->frames >= 0 && p->rx_frames > l->frames)
            l->t_frame = now;
        l->frames = p->rx_frames;
    } else if (!p) {
        l->frames = -1;
    }
    if (!l->on) {
        link_state(l, FL_OFF, now);
        return l->state != old;
    }
    if (!p || p->last_heard_s > FU_LINK_LOST_S) {
        link_state(l, FL_SEARCH, now);
        return l->state != old;
    }
    good = p->last_heard_s <= FU_LINK_HEARD_S &&
           p->snr_db >= fu_link_snr_min(profile) -
                        (fu_link_up(old) ? FU_LINK_SNR_HYST : 0);
    /* BUSY: the probes come late because of the load, not the radio */
    link_state(l, !good ? FL_FOUND : l->busy ? FL_BUSY :
               now - l->t_rev <= FU_LINK_REV_S && l->probe_fail < 2
               ? FL_LINK : FL_FOUND, now);
    return l->state != old;
}

bool fu_link_update_role(struct fu_link *l, enum fu_role role,
                         const struct fu_station *st,
                         const struct fu_neighbour *p, double now)
{
    enum fu_link_state old = l->state, s;
    const char *as = st->assoc.state;

    if (role == FU_ROLE_PEER)
        return fu_link_update(l, p, st->profile, now);
    /* the frames of the link peer, for the flash of the LED */
    if (p && p->rx_frames >= 0) {
        if (l->frames >= 0 && p->rx_frames > l->frames)
            l->t_frame = now;
        l->frames = p->rx_frames;
    } else if (!p) {
        l->frames = -1;
    }
    if (!l->on) {
        s = FL_OFF;
    } else if (role == FU_ROLE_HOTSPOT) {
        s = st->wake_clients_present <= 0 ? FL_READY :
            l->busy ? FL_BUSY : FL_LINK;
    } else if (!strcmp(as, "associated")) {
        /* the hotspot answered the probe ping (or a ping) */
        bool answered = now - l->t_rev <= FU_LINK_REV_S && l->probe_fail < 2;

        s = !answered ? FL_FOUND : l->busy ? FL_BUSY : FL_LINK;
    } else {
        s = !strcmp(as, "joining") ? FL_FOUND : FL_SEARCH;
    }
    link_state(l, s, now);
    return l->state != old;
}

bool fu_app_link_quality(struct fu_app *a, const struct fu_station *st,
                         bool fartd_ok, double now)
{
    bool changed = false;

    if (!a->link.on || !fartd_ok) {
        changed = a->lq.shown != FU_LQ_NONE;
        if (changed || a->lq.n)
            fu_lq_init(&a->lq);
    } else {
        changed = fu_lq_update(&a->lq, st, a->peer_seen ? &a->peer : NULL,
                               fu_link_snr_min(st->profile), now);
    }
    fu_link_busy(&a->link, a->lq.shown == FU_LQ_BUSY);
    return changed;
}

bool fu_link_up(enum fu_link_state s)
{
    return s == FL_LINK || s == FL_BUSY;
}

void fu_link_busy(struct fu_link *l, bool busy)
{
    l->busy = busy;
}

void fu_link_answer(struct fu_link *l, bool ok, double now)
{
    if (ok) {
        l->t_rev = now;
        l->probe_fail = 0;
    } else {
        l->probe_fail++;
    }
}

bool fu_link_probe_due(const struct fu_link *l, double now)
{
    if (l->state == FL_FOUND)
        return now - l->t_probe >= FU_LINK_PROBE_FOUND_S;
    if (fu_link_up(l->state))
        return now - l->t_probe >= FU_LINK_PROBE_LINK_S;
    return false;
}

bool fu_led_green(const struct fu_link *l, double now)
{
    switch (l->state) {
    case FL_SEARCH:
        return fmod(now - l->t_state, 2 * FU_LED_FAST_S) < FU_LED_FAST_S;
    case FL_FOUND:
        return now >= l->t_frame && now - l->t_frame < FU_LED_FLASH_S;
    case FL_LINK:
    case FL_BUSY:
        return fmod(now - l->t_state, FU_LED_ALIVE_S) >= FU_LED_BLINK_S;
    case FL_READY:
        return fmod(now - l->t_state, 2 * FU_LED_READY_S) < FU_LED_READY_S;
    default:
        return false;
    }
}

double fu_led_next(const struct fu_link *l, double now)
{
    double t, w;

    switch (l->state) {
    case FL_SEARCH:
        t = fmod(now - l->t_state, FU_LED_FAST_S);
        return FU_LED_FAST_S - t;
    case FL_FOUND:
        w = l->t_frame + FU_LED_FLASH_S - now;
        return w > 0 ? w : -1;
    case FL_LINK:
    case FL_BUSY:
        t = fmod(now - l->t_state, FU_LED_ALIVE_S);
        return t < FU_LED_BLINK_S ? FU_LED_BLINK_S - t : FU_LED_ALIVE_S - t;
    case FL_READY:
        t = fmod(now - l->t_state, FU_LED_READY_S);
        return FU_LED_READY_S - t;
    default:
        return -1;
    }
}

/* ------------------------------------------------------- table follow */

static const struct fu_neighbour *find_nb(const struct fu_station *st,
                                          unsigned addr)
{
    for (size_t i = 0; addr && i < st->n_nb; i++)
        if (st->nb[i].addr == addr)
            return &st->nb[i];
    return NULL;
}

/* A stranger that the policy keeps out: not in the neighbour table. */
static bool refused_only(const struct fu_station *st, const struct fu_neighbour *x)
{
    return x->refused && !find_nb(st, x->addr);
}

static int add_item(struct fu_hear_item *it, int n, int max,
                    enum fu_hear_kind k, int i, int section)
{
    if (n < max) {
        it[n].kind = k;
        it[n].i = i;
        it[n].section = section;
        it[n].lines = k == HI_STATION || k == HI_REFUSED || k == HI_PEER ? 2 : 1;
    }
    return n + 1;
}

int fu_hear_items(const struct fu_app *a, const struct fu_station *st,
                  struct fu_hear_item *it, int max)
{
    int n = 0;

    switch (a->role) {
    case FU_ROLE_CLIENT:
        for (size_t i = 0; i < st->n_net; i++)
            n = add_item(it, n, max, HI_NET, (int)i, 0);
        /* the clients of its network: the partners other than the
         * hotspot (it is a network above) */
        for (size_t i = 0; i < st->n_nb; i++)
            if (st->nb[i].partner && fu_nb_role(&st->nb[i]) != FU_ROLE_HOTSPOT)
                n = add_item(it, n, max, HI_MEMBER, (int)i, 1);
        for (size_t i = 0; i < st->n_sx; i++)
            if (refused_only(st, &st->sx[i]))
                n = add_item(it, n, max, HI_REFUSED, (int)i, 2);
        for (size_t i = 0; i < st->n_nb; i++)
            if (!st->nb[i].partner && (fu_nb_role(&st->nb[i]) != FU_ROLE_HOTSPOT ||
                                       !st->n_net))
                n = add_item(it, n, max, HI_OTHER, (int)i, 3);
        break;
    case FU_ROLE_HOTSPOT:
        for (size_t i = 0; i < st->n_cl; i++)
            if (st->cl[i].active)
                n = add_item(it, n, max, HI_CLIENT, (int)i, 0);
        for (size_t i = 0; i < st->n_sx; i++)
            if (refused_only(st, &st->sx[i]) && st->sx[i].joined)
                n = add_item(it, n, max, HI_JOIN, (int)i, 1);
        for (size_t i = 0; i < st->n_nb; i++)
            if (!fu_client_find(st, st->nb[i].addr) ||
                !fu_client_find(st, st->nb[i].addr)->active)
                n = add_item(it, n, max, HI_OTHER, (int)i, 2);
        /* the refused stations among the others, one line each */
        for (size_t i = 0; i < st->n_sx; i++)
            if (refused_only(st, &st->sx[i]) && !st->sx[i].joined &&
                (n = add_item(it, n, max, HI_REFUSED, (int)i, 2)) <= max)
                it[n - 1].lines = 1;
        break;
    default:
        for (size_t i = 0; i < st->n_nb; i++)
            if (st->nb[i].partner)
                n = add_item(it, n, max, HI_STATION, (int)i, 0);
        for (size_t i = 0; i < st->n_sx; i++)
            if (refused_only(st, &st->sx[i]))
                n = add_item(it, n, max, HI_REFUSED, (int)i, 1);
        for (size_t i = 0; i < st->n_nb; i++)
            if (!st->nb[i].partner)
                n = add_item(it, n, max, HI_OTHER, (int)i, 2);
        if (a->uc.peer && !find_nb(st, a->uc.peer))
            n = add_item(it, n, max, HI_PEER, -1, 3);
        break;
    }
    return n < max ? n : max;
}

/* The IPv4 address without the prefix length into out ("" = none). */
static void addr_only(char *out, size_t len, const char *v)
{
    snprintf(out, len, "%.*s", (int)strcspn(v, "/"), v);
}

void fu_hear_target(const struct fu_app *a, const struct fu_station *st,
                    const struct fu_hear_item *it, struct fu_neighbour *n)
{
    const struct fu_neighbour *row = NULL;

    memset(n, 0, sizeof(*n));
    n->rx_frames = n->tx_retry = -1;
    n->asked_key_age_s = -1;
    switch (it->kind) {
    case HI_PEER:
        *n = a->peer;
        n->addr = a->uc.peer;
        return;
    case HI_REFUSED:
    case HI_JOIN:
        *n = st->sx[it->i];
        return;
    case HI_NET: {
        const struct fu_network *w = &st->net[it->i];

        if ((row = find_nb(st, w->addr))) {
            *n = *row;
        } else {
            n->addr = w->addr;
            snprintf(n->callsign, sizeof(n->callsign), "%s",
                     w->callsign[0] ? w->callsign : "-");
            n->rssi_db = w->rssi_db;
            n->snr_db = w->snr_db;
            n->last_heard_s = w->age_s;
            snprintf(n->auth, sizeof(n->auth), "%s", w->auth);
            snprintf(n->key_state, sizeof(n->key_state), "%s", w->key_state);
            snprintf(n->fp, sizeof(n->fp), "%s", w->fp);
        }
        snprintf(n->role, sizeof(n->role), "hotspot");
        return;
    }
    case HI_CLIENT: {
        const struct fu_client *c = &st->cl[it->i];

        if ((row = find_nb(st, c->addr))) {
            *n = *row;
        } else {
            n->addr = c->addr;
            snprintf(n->callsign, sizeof(n->callsign), "%s",
                     c->callsign[0] ? c->callsign : "-");
            snprintf(n->auth, sizeof(n->auth), "%s", c->auth);
            snprintf(n->key_id, sizeof(n->key_id), "%s", c->key);
            n->last_heard_s = -1;
        }
        addr_only(n->ipv4, sizeof(n->ipv4), c->ipv4);
        snprintf(n->role, sizeof(n->role), "client");
        n->partner = true;
        return;
    }
    default:
        *n = st->nb[it->i];
        return;
    }
}

int fu_hear_count(const struct fu_app *a, const struct fu_station *st)
{
    struct fu_hear_item it[FU_HEAR_MAX];

    return fu_hear_items(a, st, it, FU_HEAR_MAX);
}

bool fu_hear_peer_row(const struct fu_app *a, const struct fu_station *st,
                      int i)
{
    struct fu_hear_item it[FU_HEAR_MAX];
    int n = fu_hear_items(a, st, it, FU_HEAR_MAX);

    return i >= 0 && i < n && it[i].kind == HI_PEER;
}

static void peer_none(struct fu_app *a)
{
    memset(&a->peer, 0, sizeof(a->peer));
    a->peer.rx_frames = -1;
}

/* The link peer of a client: always its hotspot, IPv4 the gateway, else
 * the address of the hotspot itself. uc.peer is not used. */
static void refresh_peer_client(struct fu_app *a, const struct fu_station *st)
{
    const struct fu_assoc *as = &st->assoc;
    const struct fu_neighbour *n = find_nb(st, as->hotspot);

    if (!as->hotspot) {
        peer_none(a);
        return;
    }
    if (n) {
        a->peer = *n;
        a->peer_seen = true;
    } else {
        peer_none(a);
        a->peer.addr = as->hotspot;
        snprintf(a->peer.callsign, sizeof(a->peer.callsign), "%s",
                 as->hotspot_callsign[0] ? as->hotspot_callsign : "-");
    }
    if (as->gateway[0])
        snprintf(a->peer.ipv4, sizeof(a->peer.ipv4), "%s", as->gateway);
}

/* The link peer of a hotspot: the client chosen in HEAR (uc.peer), else
 * the present client with the highest SNR; its IPv4 from the lease. */
static void refresh_peer_hotspot(struct fu_app *a, const struct fu_station *st)
{
    const struct fu_client *c = fu_client_find(st, a->uc.peer), *best = NULL;
    const struct fu_neighbour *n, *bn = NULL;

    a->peer_auto = !(c && c->active);
    if (a->peer_auto)
        for (size_t i = 0; i < st->n_cl; i++) {
            if (!st->cl[i].active || !st->cl[i].present)
                continue;
            n = find_nb(st, st->cl[i].addr);
            if (!best || (n && (!bn || n->snr_db > bn->snr_db))) {
                best = &st->cl[i];
                bn = n;
            }
        }
    else
        best = c;
    if (!best) {
        peer_none(a);
        a->peer_auto = false;
        return;
    }
    if ((n = find_nb(st, best->addr))) {
        a->peer = *n;
        a->peer_seen = true;
    } else {
        peer_none(a);
        a->peer.addr = best->addr;
        snprintf(a->peer.callsign, sizeof(a->peer.callsign), "%s",
                 best->callsign);
    }
    addr_only(a->peer.ipv4, sizeof(a->peer.ipv4), best->ipv4);
}

void fu_app_refresh(struct fu_app *a, const struct fu_station *st)
{
    const struct fu_neighbour *n;

    a->role = fu_station_role(st, &a->rc);
    a->peer_seen = false;
    a->peer_auto = false;
    if (a->role == FU_ROLE_CLIENT) {
        refresh_peer_client(a, st);
    } else if (a->role == FU_ROLE_HOTSPOT) {
        refresh_peer_hotspot(a, st);
    } else if (a->uc.peer && (n = find_nb(st, a->uc.peer))) {
        a->peer = *n;
        a->peer_seen = true;
    } else if (a->uc.peer) {
        if (a->peer.addr != a->uc.peer) {
            peer_none(a);
            a->peer.addr = a->uc.peer;
        }
    } else {
        /* none chosen: the strongest partner heard */
        n = NULL;
        for (size_t i = 0; i < st->n_nb; i++)
            if (st->nb[i].partner && (!n || st->nb[i].rssi_db > n->rssi_db))
                n = &st->nb[i];
        if (n) {
            a->peer = *n;
            a->peer_seen = true;
            a->peer_auto = true;
        } else {
            peer_none(a);
        }
    }
    a->target_seen = false;
    if (a->target_kind == HI_NET) {
        /* a network: its BEACON, or the neighbour row of its hotspot */
        for (size_t i = 0; i < st->n_net; i++)
            if (st->net[i].addr == a->target.addr) {
                struct fu_hear_item it = { HI_NET, (int)i, 0, 1 };

                fu_hear_target(a, st, &it, &a->target);
                a->target_seen = true;
            }
    } else if (a->target_kind == HI_CLIENT && fu_client_find(st, a->target.addr)) {
        struct fu_hear_item it = {
            HI_CLIENT, (int)(fu_client_find(st, a->target.addr) - st->cl), 0, 1 };

        fu_hear_target(a, st, &it, &a->target);
        a->target_seen = find_nb(st, a->target.addr) != NULL;
    } else if ((n = fu_station_find(st, a->target.addr))) {
        a->target = *n;
        a->target_seen = true;
    }
    if (a->target_seen) {
        if (a->cfo.addr != a->target.addr)
            fu_cfo_reset(&a->cfo, a->target.addr);
        if (a->target.has_cfo)
            fu_cfo_add(&a->cfo, a->target.rx_frames, a->target.cfo_hz);
    }
    a->focus_seen = false;
    if ((n = find_nb(st, a->focus.addr))) {
        a->focus = *n;
        a->focus_seen = true;
    }
    if (a->sel >= fu_hear_count(a, st))
        a->sel = fu_hear_count(a, st) ? fu_hear_count(a, st) - 1 : 0;
    if (!fu_set_row_shown(a, a->set_sel))
        a->set_sel = SR_ROLE;
}

/* ---------------------------------------------------------- side, PTT */

bool fu_app_side_ping(struct fu_app *a, const struct fu_station *st,
                      double now, struct fu_action *act)
{
    const struct fu_neighbour *n = NULL;

    act->type = FA_NONE;
    if (a->test.state == TS_RUNNING) {
        fu_app_toast(a, "test in progress", now);
        return false;
    }
    if (a->peer.addr)
        n = find_nb(st, a->peer.addr);
    if (!n && a->screen == FS_PEER)
        n = find_nb(st, a->target.addr);
    if (!n) {
        fu_app_toast(a, a->peer.addr ? "link peer not heard" : "no stations heard",
                     now);
        return false;
    }
    act->target = *n;
    /* the link peer with the IPv4 of its role (the gateway of a client's
     * hotspot, the lease of a hotspot's client) */
    if (n->addr == a->peer.addr)
        act->target = a->peer;
    if (!act->target.ipv4[0]) {
        fu_app_toast(a, "no IPv4 for ping", now);
        return false;
    }
    act->type = FA_PING;
    act->value = a->side_ping_count;
    act->side = true;
    return true;
}

bool fu_app_link_locked(const struct fu_app *a)
{
    return fu_ft_running(a) || (a->pa_active && !fu_patest_final(&a->pa));
}

enum fu_net_cmd fu_net_step(struct fu_app *a, double now)
{
    /* a client or a hotspot: fartd itself sets up the laptop network of
     * its role */
    bool want = a->link.on && a->lc.ui_link && a->role == FU_ROLE_PEER;

    if (want && !a->net_on) {
        a->net_on = true;
        a->net_t0 = a->net_t = now;
        return FU_NET_START;
    }
    if (!want && a->net_on) {
        a->net_on = false;
        return FU_NET_STOP;
    }
    if (want && !a->link_line[0] && now - a->net_t >= FU_NET_RETRY_S) {
        a->net_t = now;
        return FU_NET_START;
    }
    return FU_NET_KEEP;
}

int fu_net_text(const struct fu_app *a, double now, char *buf, size_t len)
{
    const char *l = a->link_line;

    buf[0] = '\0';
    if (a->role != FU_ROLE_PEER && !a->net_on)
        return 0;
    if (l[0]) {
        /* "LINK 1>2 PC" of fart-link: without the LINK */
        if (!strncmp(l, "LINK ", 5))
            l += 5;
        snprintf(buf, len, "up %s", l);
        return 1;
    }
    if (a->net_on) {
        bool early = now - a->net_t0 < FU_NET_RETRY_S;

        snprintf(buf, len, "%s", early ? "starting" : "down");
        return early ? 2 : 3;
    }
    if (a->link.on) {
        snprintf(buf, len, "off");
        return 4;
    }
    return 0;
}

bool fu_app_ptt(struct fu_app *a, double now, struct fu_action *act)
{
    /* without a chosen peer the link takes the strongest one heard */
    act->type = FA_NONE;
    if (a->screen == FS_WATERFALL && fu_wfa_tuned(&a->wf)) {
        /* the receiver looks at another frequency */
        fu_app_toast(a, "leave the waterfall first", now);
        return false;
    }
    act->type = FA_LINK;
    act->value = !a->link.on;
    return true;
}

/* ------------------------------------------------------------ PA lock */

enum fu_pa_lock fu_pa_lock_state(const struct fu_app *a)
{
    return a->ft_pa_conf == 1 && a->fartd_pa == 1 ? FU_PA_OPEN
                                                  : FU_PA_LOCKED;
}

const char *fu_pa_lock_name(enum fu_pa_lock l)
{
    return l == FU_PA_OPEN ? "open" : "locked";
}

bool fu_app_enter_held(struct fu_app *a, double now)
{
    if (a->screen != FS_PA_HOLD)
        return false;
    a->screen = FS_SET;
    a->confirm_for = CF_PA_UNLOCK;
    a->confirm_back = FS_SET;
    a->screen = FS_CONFIRM;
    (void)now;
    return true;
}

/* -------------------------------------------------------------- texts */

void fu_set_row_text(const struct fu_app *a, const struct fu_station *st,
                     int row, char *label, size_t llen, char *val,
                     size_t vlen)
{
    static const char *const lab[SR_N] = {
        "Callsign", "Address", "Role", "Net name", "Network", "Beacon",
        "Uplink", "Network", "Freq", "Corr Hz", "Profile", "Backend", "TX power",
        "PA lock",
        "Link", "Tone vol",
        "Tone by", "Aim HELLO", "Backlight off", "Laptop net", "Charger",
        "Search offs",
        "Signed links", "Station key",
    };

    snprintf(label, llen, "%s", row >= 0 && row < SR_N ? lab[row] : "?");
    switch ((enum fu_set_row)row) {
    case SR_CALLSIGN:
        snprintf(val, vlen, "%.12s", st->valid && st->callsign[0] ?
                 st->callsign : "-");
        break;
    case SR_ADDR:
        /* "16FD auto", "0042 fix", and the conflict in place of the kind */
        if (!st->valid)
            snprintf(val, vlen, "-");
        else if (fu_addr_conflict(st))
            snprintf(val, vlen, "%04X CONFLICT", st->addr);
        else
            snprintf(val, vlen, "%04X %s", st->addr,
                     !strcmp(st->addr_mode, "fixed") ? "fix" :
                     !strcmp(st->addr_mode, "auto") ? "auto" : "");
        break;
    case SR_ROLE:
        snprintf(val, vlen, "%s", fu_role_text[a->role]);
        break;
    case SR_NETNAME:
        snprintf(val, vlen, "%.12s", fu_roleconf_net_name(&a->rc,
                 st->valid && st->callsign[0] ? st->callsign : "-"));
        break;
    case SR_NETOPEN:
        snprintf(val, vlen, "%s", a->rc.open ? "open" : "closed");
        break;
    case SR_BEACON:
        snprintf(val, vlen, "%s", fu_beacon_name[a->rc.beacon]);
        break;
    case SR_UPLINK:
        snprintf(val, vlen, "%s", fu_uplink_text[a->rc.uplink]);
        break;
    case SR_CLNET:
        /* what fartd joins now ("fartctl network" changes it at run
         * time), else role.ini */
        snprintf(val, vlen, "%.12s", st->valid && st->assoc.network_want[0] ?
                 st->assoc.network_want : a->rc.network);
        break;
    case SR_FREQ:
        if (st->valid && st->rf_center_hz > 0)
            snprintf(val, vlen, "%.3f", st->rf_center_hz / 1e6);
        else
            snprintf(val, vlen, "-");
        break;
    case SR_CORR:
        snprintf(val, vlen, st->valid ? "%+.0f" : "-", st->freq_corr_hz);
        break;
    case SR_PROFILE:
        if (st->valid && fu_rate_auto(st))
            snprintf(val, vlen, "%u auto %u-%u", st->profile, st->rate_lo,
                     st->rate_hi);
        else
            snprintf(val, vlen, st->valid ? "%u %.8s" : "-", st->profile,
                     st->phy_name);
        break;
    case SR_BACKEND:
        snprintf(val, vlen, "%.12s", st->valid && st->backend[0] ? st->backend : "-");
        break;
    case SR_POWER:
        snprintf(val, vlen, "%.9s%s", st->valid && st->txpower[0] ?
                 st->txpower : "-", st->txpower_pa == 1 ? " PA" : "");
        break;
    case SR_PA:
        snprintf(val, vlen, "%s", fu_pa_lock_name(fu_pa_lock_state(a)));
        break;
    case SR_LINK:
        snprintf(val, vlen, "%s", a->link.on ? "on" : "off");
        break;
    case SR_VOLUME:
        snprintf(val, vlen, "%d %%", a->uc.volume);
        break;
    case SR_TONE:
        snprintf(val, vlen, "%s", a->uc.tone_snr ? "SNR" : "RSSI");
        break;
    case SR_AIM_MS:
        snprintf(val, vlen, "%d ms", a->uc.aim_hello_ms);
        break;
    case SR_BACKLIGHT:
        if (a->uc.backlight_min > 0)
            snprintf(val, vlen, "%d min", a->uc.backlight_min);
        else
            snprintf(val, vlen, "never");
        break;
    case SR_LINKNET:
        snprintf(val, vlen, "%s", fu_set_row_dim(a, row) ? "by role" :
                 a->lc.ui_link ? "on" : "off");
        break;
    case SR_CHARGE:
        snprintf(val, vlen, "%s", a->lc.charge ? "charge" : "quiet");
        break;
    case SR_SEARCH:
        /* the value has 14 columns next to its label */
        fu_search_text(a->uc.offsets, val, vlen < 15 ? vlen : 15);
        break;
    case SR_AUTH: {
        int m = fu_auth_mode_index(st->auth_mode);

        if (fu_set_row_dim(a, row))
            snprintf(val, vlen, "closed net");
        else
            snprintf(val, vlen, "%s", st->valid && m >= 0 ?
                     fu_auth_mode_text[m] : "-");
        break;
    }
    case SR_KEY:
        /* the first two groups of the fingerprint, the whole one behind
         * ENTER */
        if (!st->valid || !st->auth_mode[0])
            snprintf(val, vlen, "-");
        else if (!st->auth_fp[0] || !strcmp(st->auth_fp, "-"))
            snprintf(val, vlen, "none");
        else
            snprintf(val, vlen, "%.9s..", st->auth_fp);
        break;
    default:
        val[0] = '\0';
    }
}

const char *fu_choose_title(const struct fu_app *a)
{
    switch (a->choose_for) {
    case CH_POWER: return "TX POWER";
    case CH_TONE: return "TONE BY";
    case CH_LINKNET: return "LAPTOP NET WITH LINK";
    case CH_BACKLIGHT: return "BACKLIGHT OFF AFTER";
    case CH_CHARGE: return "CHARGER DURING LINK";
    case CH_LINK: return a->link_want ? "LINK ON?" : "LINK OFF?";
    case CH_ADDR: return "STATION ADDRESS";
    case CH_AUTH: return "SIGNED LINKS";
    case CH_ROLE: return "ROLE";
    case CH_ROLE_ASK: {
        static char t[24];

        snprintf(t, sizeof(t), "ROLE %s?", fu_role_text[a->role_pick]);
        return t;
    }
    case CH_NETOPEN: return "NETWORK";
    case CH_OPEN_ASK: return "OPEN NETWORK?";
    case CH_BEACON: return "BEACON";
    case CH_UPLINK: return "UPLINK";
    case CH_CLNET: return "JOIN NETWORK";
    case CH_BACKEND: return "RADIO BACKEND";
    case CH_BUSY: {
        static char t[32];

        snprintf(t, sizeof(t), "CHANNEL BUSY %.4f P%u",
                 a->busyq_hz / 1e6, a->busyq_profile);
        return t;
    }
    }
    return "";
}

void fu_choose_item(const struct fu_app *a, int i, char *buf, size_t len)
{
    buf[0] = '\0';
    switch (a->choose_for) {
    case CH_POWER:
        /* name and power: "100mW  20dBm" */
        if (i < a->levels.n) {
            const struct fu_level *v = &a->levels.lv[i];

            /* the name has the dBm already for the estimates
             * ("-54dBm*") */
            if (isnan(v->dbm) || strstr(v->name, "dBm"))
                snprintf(buf, len, "%.8s", v->name);
            else
                snprintf(buf, len, "%-8.8s%4.0fdBm", v->name, v->dbm);
        }
        break;
    case CH_TONE:
        snprintf(buf, len, "%s", i ? "SNR" : "RSSI");
        break;
    case CH_LINKNET:
        snprintf(buf, len, "%s", i ? "on: fart-link" : "off");
        break;
    case CH_BACKLIGHT:
        if (i > 0 && i < FU_BL_CHOICES)
            snprintf(buf, len, "%d min without a key", fu_bl_minutes[i]);
        else if (i == 0)
            snprintf(buf, len, "never");
        break;
    case CH_CHARGE:
        snprintf(buf, len, "%s", i ? "charge" : "quiet (HIZ)");
        break;
    case CH_LINK:
        snprintf(buf, len, "%s", i ? (a->link_want ? "yes, link on" :
                                     "yes, link off") : "no");
        break;
    case CH_ADDR:
        snprintf(buf, len, "%s", i == AI_KEEP ? "keep it" :
                 i == AI_AUTO ? "auto: of the callsign" :
                 i == AI_NEW ? "new random" : "by hand (number)");
        break;
    case CH_AUTH:
        snprintf(buf, len, "%s", i == 0 ? "off: check nobody" :
                 i == 1 ? "open: mark known keys" :
                 "known only: refuse rest");
        break;
    case CH_BUSY:
        snprintf(buf, len, "%s", i == BQ_CANCEL ? "cancel" :
                 i == BQ_WATERFALL ? "waterfall" : "link on anyway");
        break;
    case CH_ROLE:
        snprintf(buf, len, "%s", i == FU_ROLE_PEER ? "PEER: stations" :
                 i == FU_ROLE_CLIENT ? "CLIENT: joins a net" :
                 "HOTSPOT: runs a net");
        break;
    case CH_ROLE_ASK:
        snprintf(buf, len, i ? "yes, role %s" : "no",
                 fu_role_text[a->role_pick]);
        break;
    case CH_NETOPEN:
        snprintf(buf, len, "%s", i ? "open: any callsign" :
                 "closed: known keys");
        break;
    case CH_OPEN_ASK:
        snprintf(buf, len, "%s", i ? "yes, open it" : "no");
        break;
    case CH_BEACON:
        if (i < FU_BEACON_N)
            snprintf(buf, len, "%s", fu_beacon_name[i]);
        break;
    case CH_UPLINK:
        if (i < FU_UPLINK_N)
            snprintf(buf, len, "%s", fu_uplink_text[i]);
        break;
    case CH_BACKEND:
        if (i == FU_BACKEND_HWD)
            snprintf(buf, len, "linht-hwd: A55, P1-13");
        else if (i == FU_BACKEND_M33)
            snprintf(buf, len, "linht-m33: %s", a->m33_why[0] ? "n/a" : "M33, P1-6");
        break;
    case CH_CLNET:
        if (i == 0)
            snprintf(buf, len, "any: the best");
        else if (i <= FU_MAX_NET)
            snprintf(buf, len, "%.24s", a->clnet[i - 1][0] ? a->clnet[i - 1]
                                                            : "-");
        break;
    }
}

void fu_app_addr_watch(struct fu_app *a, const struct fu_station *st,
                       double now)
{
    char sub[24];

    if (!st->valid)
        return;
    if (fu_addr_conflict(st)) {
        if (!a->addr_conf || now >= a->addr_conf_t + FU_ADDR_REMIND_S) {
            snprintf(sub, sizeof(sub), "%.10s SET:Address",
                     st->addr_with[0] && strcmp(st->addr_with, "-") ?
                     st->addr_with : "");
            fu_app_overlay(a, "ADDRESS", "CONFLICT", sub, true, now);
            a->addr_conf_t = now;
        }
        a->addr_conf = true;
    } else {
        a->addr_conf = false;
    }
    /* fartd lost a conflict and took another address: tell the operator
     * (not after a change from the SET row, and not at the first poll or
     * after a restart of fartd, where the counter starts again) */
    if (a->addr_seen && st->addr != a->addr_last &&
        st->addr_moved > a->addr_moved_last && !a->addr_by_ui) {
        snprintf(sub, sizeof(sub), "was 0x%04X", a->addr_last);
        snprintf(a->addr_text, sizeof(a->addr_text), "0x%04X", st->addr);
        fu_app_overlay(a, "NEW ADDRESS", a->addr_text, sub, false, now);
    }
    a->addr_by_ui = false;
    a->addr_seen = true;
    a->addr_last = st->addr;
    a->addr_moved_last = st->addr_moved;
}

bool fu_addr_conflict(const struct fu_station *st)
{
    return st->valid && !strcmp(st->addr_state, "conflict");
}

void fu_peer_act_text(const struct fu_app *a, int i, char *buf, size_t len)
{
    const struct fu_test *t = &a->test;
    bool mine = t->kind != FT_NONE && t->target.addr == a->target.addr;

    switch ((enum fu_peer_act)i) {
    case PX_AIM:
        snprintf(buf, len, "Aim (tone)  %s", a->aim &&
                 a->focus.addr == a->target.addr ? "ON" : "off");
        break;
    case PX_TUNE:
        snprintf(buf, len, "Tune to it");
        break;
    case PX_SEARCH:
        if (a->search.on && a->focus.addr == a->target.addr)
            snprintf(buf, len, "Search %+.0f %d/%d", a->search.off[a->search.i],
                     a->search.i + 1, a->search.n);
        else
            snprintf(buf, len, "Search offsets");
        break;
    case PX_PING:
        if (mine && t->kind == FT_PING && t->ping.recv)
            snprintf(buf, len, "Ping %d/%d %.0fms", t->ping.recv,
                     t->ping.sent, t->ping.sum_ms / t->ping.recv);
        else if (mine && t->kind == FT_PING)
            snprintf(buf, len, "Ping %d/%d%s", t->ping.recv, t->ping.sent,
                     t->state == TS_RUNNING ? " ..." : " lost");
        else
            snprintf(buf, len, "Ping");
        break;
    case PX_PERF:
        if (mine && t->kind == FT_PERF)
            snprintf(buf, len, "Perf %.1fk%s", t->perf.avg_bps / 1e3,
                     t->state == TS_RUNNING ? " ..." : "");
        else
            snprintf(buf, len, "Perf test");
        break;
    case PX_SETPEER:
        snprintf(buf, len, "%s", a->uc.peer == a->target.addr ?
                 "Link peer: clear" : "Link with this station");
        break;
    case PX_KEY_TRUST:
        snprintf(buf, len, "Confirm key");
        break;
    case PX_KEY_REPLACE:
        snprintf(buf, len, "Replace key");
        break;
    case PX_KEY_DENY:
        snprintf(buf, len, "Deny key");
        break;
    case PX_KEY_FORGET:
        snprintf(buf, len, "Forget key");
        break;
    case PX_JOIN:
        snprintf(buf, len, "Join this network");
        break;
    case PX_JOIN_ANY:
        snprintf(buf, len, "Join any");
        break;
    default:
        buf[0] = '\0';
    }
}

/* ------------------------------------------------------- signed links */

const char *const fu_auth_mode[FU_AUTH_MODES] = {
    "off", "verify-if-known", "require",
};
const char *const fu_auth_mode_text[FU_AUTH_MODES] = {
    "off", "open", "known only",
};

int fu_auth_mode_index(const char *name)
{
    for (int i = 0; i < FU_AUTH_MODES; i++)
        if (!strcmp(name, fu_auth_mode[i]))
            return i;
    return -1;
}

bool fu_set_row_fartd(int row)
{
    return row <= SR_PA || row == SR_AUTH || row == SR_KEY;
}

bool fu_set_row_shown(const struct fu_app *a, int row)
{
    switch (row) {
    case SR_NETNAME: case SR_NETOPEN: case SR_BEACON: case SR_UPLINK:
        return a->role == FU_ROLE_HOTSPOT;
    case SR_CLNET:
        return a->role == FU_ROLE_CLIENT;
    default:
        return row >= 0 && row < SR_N;
    }
}

bool fu_set_row_dim(const struct fu_app *a, int row)
{
    if (row == SR_AUTH)
        return a->role == FU_ROLE_HOTSPOT && !a->rc.open;
    if (row == SR_LINKNET)
        return a->role != FU_ROLE_PEER;
    return false;
}

int fu_set_rows(const struct fu_app *a, int *rows)
{
    int n = 0;

    for (int i = 0; i < SR_N; i++)
        if (fu_set_row_shown(a, i))
            rows[n++] = i;
    return n;
}

enum fu_keyst fu_key_state(const struct fu_neighbour *n)
{
    if (!n->auth[0] && !n->why[0])
        return FU_KS_NONE;
    /* a denied key first: fartd replaces no key by a denied one */
    if (!strcmp(n->key_state, "denied") || !strcmp(n->why, "denied"))
        return FU_KS_DENIED;
    if (n->key_changed)
        return FU_KS_CHANGED;
    if (!strcmp(n->why, "bad-signature") || !strcmp(n->why, "clock") ||
        !strcmp(n->why, "not-hotspot"))
        return FU_KS_BAD;
    if (!strcmp(n->auth, "verified") || !strcmp(n->key_state, "verified"))
        return FU_KS_VERIFIED;
    if (!strcmp(n->auth, "unsigned") || !strcmp(n->why, "unsigned"))
        return FU_KS_UNSIGNED;
    return FU_KS_HEARD;
}

char fu_key_mark(enum fu_keyst k)
{
    switch (k) {
    case FU_KS_VERIFIED: return '+';
    case FU_KS_HEARD: return '?';
    case FU_KS_DENIED: return 'X';
    case FU_KS_CHANGED: case FU_KS_BAD: return '!';
    case FU_KS_UNSIGNED: return '-';
    default: return ' ';
    }
}

void fu_key_text(const struct fu_neighbour *n, char *buf, size_t len)
{
    const char *t;

    switch (fu_key_state(n)) {
    case FU_KS_VERIFIED: t = "key verified"; break;
    case FU_KS_HEARD:
        t = n->refused ? "unknown key" : n->fp[0] ? "key heard, not verified"
                                                  : "unknown key";
        break;
    case FU_KS_DENIED: t = "key denied"; break;
    case FU_KS_CHANGED: t = "KEY CHANGED"; break;
    case FU_KS_BAD:
        t = !strcmp(n->why, "clock") ? "clock differs" :
            !strcmp(n->why, "not-hotspot") ? "not a hotspot key" :
            "bad signature";
        break;
    case FU_KS_UNSIGNED: t = "not signed"; break;
    default: t = ""; break;
    }
    snprintf(buf, len, "%s%s", n->refused && t[0] ? "refused: " : "", t);
}

bool fu_key_asked(const struct fu_neighbour *n)
{
    return n->asked_key_age_s >= 0 && n->asked_key_age_s <= FU_ASKED_KEY_S;
}

int fu_peer_acts(const struct fu_app *a, int *acts)
{
    const struct fu_neighbour *n = &a->target;
    enum fu_keyst k = fu_key_state(n);
    bool fp = n->fp[0] != '\0';
    /* a network of a client: ping and perf only of its own hotspot */
    bool mine = a->peer.addr && a->peer.addr == n->addr;
    int c = 0;

    switch (a->target_kind) {
    case HI_STATION: case HI_PEER:
        if (!n->refused)
            for (int i = PX_AIM; i <= PX_SETPEER; i++)
                acts[c++] = i;
        break;
    case HI_NET:
        acts[c++] = PX_JOIN;
        acts[c++] = PX_JOIN_ANY;
        acts[c++] = PX_AIM;
        acts[c++] = PX_TUNE;
        acts[c++] = PX_SEARCH;
        if (mine) {
            acts[c++] = PX_PING;
            acts[c++] = PX_PERF;
        }
        break;
    case HI_MEMBER:
        acts[c++] = PX_PING;
        acts[c++] = PX_PERF;
        break;
    case HI_CLIENT:
        acts[c++] = PX_SETPEER;
        acts[c++] = PX_AIM;
        acts[c++] = PX_PING;
        acts[c++] = PX_PERF;
        break;
    default:                   /* refused, wants to join, not a partner */
        break;
    }
    if (fp && (k == FU_KS_HEARD || k == FU_KS_DENIED ||
               (k == FU_KS_BAD && !strcmp(n->why, "not-hotspot"))))
        acts[c++] = PX_KEY_TRUST;
    /* The callsign has another verified key: fartd refuses a second
     * one, so the action denies the old key and confirms this one. The
     * command names the callsign that the screen shows. */
    if (fp && k == FU_KS_CHANGED && n->callsign[0])
        acts[c++] = PX_KEY_REPLACE;
    if (fp && k != FU_KS_DENIED && k != FU_KS_NONE && k != FU_KS_UNSIGNED)
        acts[c++] = PX_KEY_DENY;
    /* forgetting takes the trust away: only for a verified key (a
     * denied key comes back with Confirm key, which asks) */
    if (k == FU_KS_VERIFIED)
        acts[c++] = PX_KEY_FORGET;
    return c;
}

void fu_key_cmd(enum fu_key_act k, const struct fu_neighbour *n, char *buf,
                size_t len)
{
    /* the fingerprint names the key; without it the key id */
    const char *who = n->fp[0] ? n->fp : n->key_id[0] ? n->key_id
                                                      : n->callsign;

    switch (k) {
    case KA_TRUST:
        snprintf(buf, len, "trust %s%s", who,
                 fu_nb_role(n) == FU_ROLE_HOTSPOT ? " hotspot" : "");
        break;
    case KA_REPLACE:
        /* with the callsign of the question: fartd refuses a key that
         * it heard for another callsign, and the new key takes the
         * hotspot mark of the old one */
        snprintf(buf, len, "replace %s %s", n->callsign, who);
        break;
    case KA_DENY:
        snprintf(buf, len, "deny %s", who);
        break;
    case KA_FORGET:
        snprintf(buf, len, "forget %s", who);
        break;
    }
}

void fu_fp_group(const char *fp, int g, char *buf, size_t len)
{
    const char *p = fp;

    for (int i = 0; i < g && p; i++)
        p = strchr(p, '-') ? strchr(p, '-') + 1 : NULL;
    if (!p || !*p)
        snprintf(buf, len, "--");
    else
        snprintf(buf, len, "%.*s", (int)strcspn(p, "-"), p);
}

/* --------------------------------------------------------- text entry */

static int digit(enum fu_key k);

static const char *const tap_chars[10] = {
    "0", "1-", "ABC2", "DEF3", "GHI4", "JKL5", "MNO6", "PQRS7", "TUV8",
    "WXYZ9",
};

void fu_text_tap(struct fu_app *a, int d, double now)
{
    size_t n = strlen(a->text);
    const char *set = tap_chars[d];

    if (d == a->text_key && now - a->text_t < FU_TEXT_TAP_S && n > 0) {
        a->text_tap = (a->text_tap + 1) % (int)strlen(set);
        a->text[n - 1] = set[a->text_tap];
    } else if (n < (a->text_net ? FU_NAME_LEN - 1 : FU_TEXT_MAX)) {
        a->text_tap = 0;
        a->text[n] = set[0];
        a->text[n + 1] = '\0';
    }
    a->text_key = d;
    a->text_t = now;
}

void fu_text_step(struct fu_app *a, int dir)
{
    static const char all[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-";
    size_t n = strlen(a->text), m = sizeof(all) - 1;
    const char *p;
    size_t i;

    if (!n) {
        a->text[0] = 'A';
        a->text[1] = '\0';
        return;
    }
    p = strchr(all, a->text[n - 1]);
    i = p ? (size_t)(p - all) : 0;
    a->text[n - 1] = all[(i + (dir > 0 ? 1 : m - 1)) % m];
    a->text_key = -1;
}

static bool text_key(struct fu_app *a, enum fu_key k, double now,
                     struct fu_action *act)
{
    int d = digit(k);
    size_t n = strlen(a->text);

    if (k == FK_ESC) {
        a->screen = FS_SET;
        return true;
    }
    if (d >= 0) {
        fu_text_tap(a, d, now);
        return true;
    }
    if (k == FK_UP || k == FK_DOWN) {
        fu_text_step(a, k == FK_UP ? 1 : -1);
        return true;
    }
    if (k == FK_LEFT) {
        if (n)
            a->text[n - 1] = '\0';
        a->text_key = -1;
        return true;
    }
    if (k == FK_RIGHT) {
        a->text_key = -1;             /* the next tap is a new character */
        return true;
    }
    if (k != FK_ENTER)
        return false;
    if (a->text_net) {
        if (!fu_net_name_ok(a->text)) {
            fu_app_toast(a, "no name", now);
            return true;
        }
        a->screen = FS_SET;
        a->rc_want = a->rc;
        snprintf(a->rc_want.net_name, sizeof(a->rc_want.net_name), "%s",
                 a->text);
        act->type = FA_ROLECONF;
        return true;
    }
    if (!fu_callsign_ok(a->text)) {
        fu_app_toast(a, "not a callsign", now);
        return true;
    }
    act->type = FA_CALLSIGN;
    a->screen = FS_SET;
    return true;
}

/* --------------------------------------------------------------- keys */

static int digit(enum fu_key k)
{
    return k >= FK_0 && k <= FK_9 ? (int)(k - FK_0) : -1;
}

static void edit_open(struct fu_app *a, enum fu_edit_for f, int value,
                      int min, int max, enum fu_screen back)
{
    a->edit_for = f;
    a->edit_value = value;
    a->edit_min = min;
    a->edit_max = max;
    a->edit_fresh = true;
    a->edit_back = back;
    a->edit_step = 1;
    a->edit_signed = false;
    a->screen = FS_EDIT;
}

static void confirm_open(struct fu_app *a, enum fu_confirm_for f)
{
    a->confirm_for = f;
    a->confirm_back = a->screen;
    a->screen = FS_CONFIRM;
}

static bool test_running(const struct fu_app *a)
{
    return a->test.state == TS_RUNNING;
}

static void go_tab(struct fu_app *a, enum fu_screen t)
{
    a->tab = t;
    a->screen = t == FS_HEAR && a->hear_peer ? FS_PEER : t;
    /* a running ping or perf test: TEST shows it */
    if (t == FS_TEST && test_running(a)) {
        a->run_back = FS_TEST;
        a->screen = FS_RUN;
    }
}

static void run_open(struct fu_app *a, enum fu_screen back)
{
    a->run_back = back;
    a->screen = FS_RUN;
}

/* Keys that work on every main screen. */
/*
 * The only keys that work on every main screen: P1 and P2 (KEY_LEFT,
 * KEY_RIGHT) step through the tabs, and ESC on a tab ends the UI after a
 * question when there is a program to go back to (--exit-cmd). No hidden
 * shortcuts on the digits,
 * "*", "#" or "0" (UX.md): every action has its place in a menu, and the
 * transmitter follows the PTT only.
 */
static bool global_key(struct fu_app *a, const struct fu_station *st,
                       enum fu_key k, double now, struct fu_action *act)
{
    enum fu_screen t = fu_screen_tab(a, a->screen);

    (void)st; (void)act;
    switch (k) {
    case FK_ESC:
        if (!a->can_exit || a->screen >= FS_NTABS)
            return false;
        if (test_running(a) || a->ft_active || a->pa_active)
            fu_app_toast(a, "stop the test first", now);
        else
            confirm_open(a, CF_EXIT);
        return true;
    case FK_LEFT:
        go_tab(a, (enum fu_screen)((t + FS_NTABS - 1) % FS_NTABS));
        return true;
    case FK_RIGHT:
        go_tab(a, (enum fu_screen)((t + 1) % FS_NTABS));
        return true;
    default:
        return false;
    }
}

static bool peer_key(struct fu_app *a, const struct fu_station *st,
                     enum fu_key k, double now, struct fu_action *act)
{
    int acts[PX_N], n = fu_peer_acts(a, acts);

    a->tab = FS_HEAR;
    if (a->peer_sel >= n)
        a->peer_sel = 0;
    switch (k) {
    case FK_ESC:
        a->hear_peer = false;
        a->screen = FS_HEAR;
        return true;
    case FK_UP:
        if (n)
            a->peer_sel = (a->peer_sel + n - 1) % n;
        return true;
    case FK_DOWN:
        if (n)
            a->peer_sel = (a->peer_sel + 1) % n;
        return true;
    case FK_ENTER:
        break;
    case FK_LEFT: case FK_RIGHT:
        return global_key(a, st, k, now, act);
    default:
        return false;
    }
    if (!n)
        return true;
    act->target = a->target;
    switch ((enum fu_peer_act)acts[a->peer_sel]) {
    case PX_AIM:
        act->type = FA_AIM;
        act->value = !(a->aim && a->focus.addr == a->target.addr);
        break;
    case PX_TUNE:
        if (!a->target_seen || isnan(fu_cfo_mean(&a->cfo)))
            fu_app_toast(a, "no CFO of it", now);
        else
            confirm_open(a, CF_TUNE);
        break;
    case PX_SEARCH:
        act->type = FA_SEARCH;
        act->value = !(a->search.on && a->focus.addr == a->target.addr);
        break;
    case PX_PING:
        /* the link peer with the IPv4 of its role */
        if (a->target.addr == a->peer.addr && a->peer.ipv4[0])
            snprintf(act->target.ipv4, sizeof(act->target.ipv4), "%s",
                     a->peer.ipv4);
        if (test_running(a))
            fu_app_toast(a, "test in progress", now);
        else if (!act->target.ipv4[0])
            fu_app_toast(a, "no IPv4 for ping", now);
        else {
            act->type = FA_PING;
            act->value = a->ping_count;
        }
        break;
    case PX_PERF:
        if (test_running(a)) {
            fu_app_toast(a, "test in progress", now);
        } else {
            a->test_target = a->target;
            edit_open(a, ED_PERF_MINUTES, a->perf_minutes, 1, 60, FS_PEER);
        }
        break;
    case PX_SETPEER:
        act->type = FA_SET_PEER;
        if (a->uc.peer == a->target.addr)
            memset(&act->target, 0, sizeof(act->target));
        break;
    case PX_KEY_TRUST:
        /* the fingerprint large, compared over another channel, then ENTER */
        confirm_open(a, CF_KEY_TRUST);
        break;
    case PX_KEY_REPLACE:
        /* the same question, and what happens to the old key */
        confirm_open(a, CF_KEY_REPLACE);
        break;
    case PX_KEY_DENY:
        act->type = FA_KEY;
        act->value = KA_DENY;
        break;
    case PX_KEY_FORGET:
        act->type = FA_KEY;
        act->value = KA_FORGET;
        break;
    case PX_JOIN:
        if (!a->target_net[0]) {
            fu_app_toast(a, "network has no name", now);
            break;
        }
        snprintf(a->net_pick, sizeof(a->net_pick), "%s", a->target_net);
        act->type = FA_NETWORK;
        break;
    case PX_JOIN_ANY:
        snprintf(a->net_pick, sizeof(a->net_pick), "any");
        act->type = FA_NETWORK;
        break;
    default:
        break;
    }
    return true;
}

static void choose_open(struct fu_app *a, const struct fu_station *st,
                        enum fu_choose_for f, int n, int sel)
{
    a->choose_for = f;
    a->choose_n = n;
    a->choose_sel = sel >= 0 && sel < n ? sel : 0;
    a->choose_back = FS_SET;
    a->screen = FS_CHOOSE;
    (void)st;
}

static bool set_key(struct fu_app *a, const struct fu_station *st,
                    enum fu_key k, double now, struct fu_action *act)
{
    a->tab = FS_SET;
    if (k == FK_UP || k == FK_DOWN) {
        /* the rows of another role are skipped */
        do
            a->set_sel = (a->set_sel + (k == FK_DOWN ? 1 : SR_N - 1)) % SR_N;
        while (!fu_set_row_shown(a, a->set_sel));
        return true;
    }
    if (k != FK_ENTER)
        return global_key(a, st, k, now, act);
    if (fu_set_row_fartd(a->set_sel) && !st->valid) {
        fu_app_toast(a, "no fartd", now);
        return true;
    }
    if (fu_set_row_fartd(a->set_sel) && busy_now(a, now)) {
        fu_app_toast(a, a->busy, now);
        return true;
    }
    if (fu_set_row_fartd(a->set_sel) && (a->ft_active || a->pa_active)) {
        fu_app_toast(a, "test in progress", now);
        return true;
    }
    switch ((enum fu_set_row)a->set_sel) {
    case SR_CALLSIGN:
        snprintf(a->text, sizeof(a->text), "%.10s", st->callsign);
        a->text_net = false;
        a->text_key = -1;
        a->screen = FS_TEXT;
        break;
    case SR_ADDR:
        /* "keep it" first: a stray ENTER changes nothing. In a conflict
         * the way out first. */
        choose_open(a, st, CH_ADDR, AI_N,
                    fu_addr_conflict(st) ? AI_NEW : AI_KEEP);
        break;
    case SR_ROLE:
        /* a new role restarts fartd and drops the link */
        if (a->link.on)
            fu_app_toast(a, "link off first", now);
        else
            choose_open(a, st, CH_ROLE, FU_ROLE_N, a->role);
        break;
    case SR_NETNAME:
        snprintf(a->text, sizeof(a->text), "%s",
                 fu_roleconf_net_name(&a->rc, st->callsign));
        a->text_net = true;
        a->text_key = -1;
        a->screen = FS_TEXT;
        break;
    case SR_NETOPEN:
        choose_open(a, st, CH_NETOPEN, 2, a->rc.open);
        break;
    case SR_BEACON:
        choose_open(a, st, CH_BEACON, FU_BEACON_N, a->rc.beacon);
        break;
    case SR_UPLINK:
        choose_open(a, st, CH_UPLINK, FU_UPLINK_N, a->rc.uplink);
        break;
    case SR_CLNET: {
        /* any, then the networks heard now (their names are kept, the
         * table changes while the choice is open) */
        int sel = 0;

        memset(a->clnet, 0, sizeof(a->clnet));
        for (size_t i = 0; i < st->n_net && i < FU_MAX_NET; i++) {
            snprintf(a->clnet[i], sizeof(a->clnet[i]), "%s", st->net[i].name);
            if (st->net[i].name[0] &&
                !strcmp(st->net[i].name, st->assoc.network_want))
                sel = (int)i + 1;
        }
        choose_open(a, st, CH_CLNET, 1 + (int)(st->n_net < FU_MAX_NET ?
                                                st->n_net : FU_MAX_NET), sel);
        break;
    }
    case SR_FREQ:
        edit_open(a, ED_FREQ_KHZ, (int)lround(st->rf_center_hz / 1e3),
                  (int)(a->band_lo_hz / 1e3), (int)(a->band_hi_hz / 1e3),
                  FS_SET);
        break;
    case SR_CORR:
        edit_open(a, ED_CORR_HZ, (int)lround(st->freq_corr_hz), -50000,
                  50000, FS_SET);
        a->edit_step = 50;
        a->edit_signed = true;
        break;
    case SR_PROFILE:
        edit_open(a, ED_PROFILE, (int)st->profile, 1,
                  a->nprof ? (int)a->prof[a->nprof - 1].id : 13, FS_SET);
        break;
    case SR_BACKEND:
        /* the two backends of the LinHT; another one (virtual, alsa) is
         * a choice of fartd.ini */
        if (fu_backend_index(st->backend) < 0)
            fu_app_toast(a, "set in fartd.ini", now);
        else
            choose_open(a, st, CH_BACKEND, FU_BACKEND_N, fu_backend_index(st->backend));
        break;
    case SR_POWER:
        act->type = FA_POWER_LIST;      /* main.c fills a->levels */
        choose_open(a, st, CH_POWER, FU_LEVELS_MAX, st->txpower_index);
        break;
    case SR_PA:
        if (fu_pa_lock_state(a) == FU_PA_LOCKED) {
            /* unlocking is deliberate: ENTER held, then the antenna */
            a->screen = FS_PA_HOLD;
        } else {
            /* locking is always safe: at once */
            act->type = FA_PA_LOCK;
            act->value = 0;
        }
        break;
    case SR_LINK:
        /* the same as the PTT held, with a question against a stray
         * ENTER; "no" first */
        if (fu_app_link_locked(a)) {
            fu_app_toast(a, "test in progress", now);
            break;
        }
        a->link_want = !a->link.on;
        choose_open(a, st, CH_LINK, 2, 0);
        break;
    case SR_VOLUME:
        edit_open(a, ED_VOLUME, a->uc.volume, 0, 100, FS_SET);
        a->edit_step = 10;
        break;
    case SR_TONE:
        choose_open(a, st, CH_TONE, 2, a->uc.tone_snr);
        break;
    case SR_AIM_MS:
        edit_open(a, ED_AIM_MS, a->uc.aim_hello_ms, 200, 5000, FS_SET);
        a->edit_step = 100;
        break;
    case SR_BACKLIGHT: {
        int cur = 0;

        for (int i = 0; i < FU_BL_CHOICES; i++)
            if (fu_bl_minutes[i] == a->uc.backlight_min)
                cur = i;
        choose_open(a, st, CH_BACKLIGHT, FU_BL_CHOICES, cur);
        break;
    }
    case SR_LINKNET:
        if (fu_set_row_dim(a, SR_LINKNET))
            fu_app_toast(a, "set by the role", now);
        else
            choose_open(a, st, CH_LINKNET, 2, a->lc.ui_link);
        break;
    case SR_CHARGE:
        choose_open(a, st, CH_CHARGE, 2, a->lc.charge);
        break;
    case SR_SEARCH:
        /* shown only: search_offsets_hz of ui.conf */
        fu_app_toast(a, "change in ui.conf (Hz)", now);
        break;
    case SR_AUTH:
        if (fu_set_row_dim(a, SR_AUTH))
            fu_app_toast(a, "closed net: known only", now);
        else if (!st->auth_mode[0])
            fu_app_toast(a, "fartd without keys", now);
        else
            choose_open(a, st, CH_AUTH, FU_AUTH_MODES,
                        fu_auth_mode_index(st->auth_mode));
        break;
    case SR_KEY:
        if (!st->auth_mode[0])
            fu_app_toast(a, "fartd without keys", now);
        else
            a->screen = FS_KEY;
        break;
    default:
        break;
    }
    return true;
}

static bool wf_enter(struct fu_app *a, const struct fu_station *st,
                     double now);

/* The question that does not belong to SET: the channel busy question at
 * link on. */
static bool choose_key_other(struct fu_app *a, const struct fu_station *st,
                             enum fu_key k, double now, struct fu_action *act)
{
    if (k == FK_UP || k == FK_DOWN) {
        a->choose_sel = (a->choose_sel + (k == FK_DOWN ? 1 : a->choose_n - 1)) %
                        a->choose_n;
        return true;
    }
    /* CH_BUSY */
    if (k == FK_ESC || (k == FK_ENTER && a->choose_sel == BQ_CANCEL)) {
        a->screen = a->choose_back;
        fu_app_toast(a, "link stays off", now);
        return true;
    }
    if (k != FK_ENTER)
        return false;
    a->screen = a->choose_back;
    if (a->choose_sel == BQ_WATERFALL) {
        wf_enter(a, st, now);
    } else if (fu_app_link_locked(a)) {
        fu_app_toast(a, "test in progress", now);
    } else {
        act->type = FA_LINK;
        act->value = FU_LINK_ANYWAY;
    }
    return true;
}

static bool choose_key(struct fu_app *a, const struct fu_station *st,
                       enum fu_key k, double now, struct fu_action *act)
{
    int n = a->choose_for == CH_POWER ? a->levels.n : a->choose_n;
    const char *why;

    if (a->choose_for == CH_BUSY)
        return choose_key_other(a, st, k, now, act);
    if (k == FK_ESC) {
        a->screen = FS_SET;
        return true;
    }
    if (k == FK_UP || k == FK_DOWN) {
        if (n > 0)
            a->choose_sel = (a->choose_sel + (k == FK_DOWN ? 1 : n - 1)) % n;
        return true;
    }
    if (k != FK_ENTER)
        return false;
    if (a->choose_sel >= n) {
        fu_app_toast(a, "nothing to choose", now);
        return true;
    }
    a->screen = FS_SET;
    switch (a->choose_for) {
    case CH_POWER: {
        const struct fu_levels *l = &a->levels;

        if (!l->valid) {
            fu_app_toast(a, "no level list", now);
            break;
        }
        if ((why = fu_level_refusal(l, a->choose_sel))) {
            fu_app_toast(a, why, now);
            a->screen = FS_CHOOSE;
            break;
        }
        if (l->lv[a->choose_sel].pa && !a->pa_confirmed) {
            /* part of the PA interlock: once per UI session */
            a->pa_pending = l->lv[a->choose_sel].index;
            confirm_open(a, CF_PA_LEVEL);
            a->confirm_back = FS_SET;
            break;
        }
        act->type = FA_SET_POWER;
        act->value = l->lv[a->choose_sel].index;
        break;
    }
    case CH_TONE:
        a->uc.tone_snr = a->choose_sel == 1;
        act->type = FA_UICONF;
        break;
    case CH_BACKLIGHT:
        a->uc.backlight_min = fu_bl_minutes[a->choose_sel];
        act->type = FA_UICONF;
        break;
    case CH_LINKNET:
        a->lc.ui_link = a->choose_sel == 1;
        act->type = FA_LINKCONF;
        break;
    case CH_CHARGE:
        a->lc.charge = a->choose_sel == 1;
        act->type = FA_LINKCONF;
        break;
    case CH_LINK:
        if (a->choose_sel != 1)
            break;
        if (fu_app_link_locked(a)) {
            fu_app_toast(a, "test in progress", now);
            break;
        }
        /* what the question said, also if the PTT switched meanwhile */
        act->type = FA_LINK;
        act->value = a->link_want;
        break;
    case CH_ADDR:
        if (a->choose_sel == AI_AUTO || a->choose_sel == AI_NEW) {
            act->type = FA_SET_ADDR;
            act->value = a->choose_sel == AI_AUTO ? FU_ADDR_AUTO
                                                  : FU_ADDR_NEW;
        } else if (a->choose_sel == AI_MANUAL) {
            edit_open(a, ED_ADDR, (int)st->addr, 1, 65534, FS_SET);
        }
        break;
    case CH_AUTH:
        /* the same mode: no restart */
        if (a->choose_sel != fu_auth_mode_index(st->auth_mode)) {
            act->type = FA_SET_AUTH;
            act->value = a->choose_sel;
        }
        break;
    case CH_ROLE:
        /* the question, "no" first; the same role changes nothing */
        if (a->choose_sel != (int)a->role) {
            a->role_pick = a->choose_sel;
            choose_open(a, st, CH_ROLE_ASK, 2, 0);
        }
        break;
    case CH_ROLE_ASK:
        if (a->choose_sel != 1)
            break;
        if (a->link.on) {
            fu_app_toast(a, "link off first", now);
            break;
        }
        act->type = FA_SET_ROLE;
        act->value = a->role_pick;
        break;
    case CH_NETOPEN:
        if (a->choose_sel == (int)a->rc.open)
            break;
        if (a->choose_sel == 1) {
            /* opening asks, closing is safe */
            choose_open(a, st, CH_OPEN_ASK, 2, 0);
            break;
        }
        a->rc_want = a->rc;
        a->rc_want.open = false;
        act->type = FA_ROLECONF;
        break;
    case CH_OPEN_ASK:
        if (a->choose_sel != 1)
            break;
        a->rc_want = a->rc;
        a->rc_want.open = true;
        act->type = FA_ROLECONF;
        break;
    case CH_BEACON:
        if (a->choose_sel == (int)a->rc.beacon)
            break;
        a->rc_want = a->rc;
        a->rc_want.beacon = (enum fu_beacon)a->choose_sel;
        act->type = FA_ROLECONF;
        break;
    case CH_UPLINK:
        if (a->choose_sel == (int)a->rc.uplink)
            break;
        a->rc_want = a->rc;
        a->rc_want.uplink = (enum fu_uplink)a->choose_sel;
        act->type = FA_ROLECONF;
        break;
    case CH_CLNET:
        if (a->choose_sel > 0 && !a->clnet[a->choose_sel - 1][0]) {
            fu_app_toast(a, "network has no name", now);
            a->screen = FS_CHOOSE;
            break;
        }
        snprintf(a->net_pick, sizeof(a->net_pick), "%s",
                 a->choose_sel ? a->clnet[a->choose_sel - 1] : "any");
        act->type = FA_NETWORK;
        break;
    case CH_BACKEND:
        if (a->choose_sel == fu_backend_index(st->backend))
            break;
        if (a->choose_sel == FU_BACKEND_M33 && a->m33_why[0]) {
            fu_app_toast(a, a->m33_why, now);
            a->screen = FS_CHOOSE;
            break;
        }
        if (!fu_backend_profile(a, st, (enum fu_backend)a->choose_sel)) {
            fu_app_toast(a, "no profile fits", now);
            break;
        }
        act->type = FA_SET_BACKEND;
        act->value = a->choose_sel;
        break;
    case CH_BUSY:
        break;             /* choose_key_other() */
    }
    (void)st;
    return true;
}

static bool edit_key(struct fu_app *a, const struct fu_station *st,
                     enum fu_key k, double now, struct fu_action *act)
{
    int d = digit(k);

    if (k == FK_ESC) {
        a->screen = a->edit_back;
        return true;
    }
    if (k == FK_HASH && a->edit_signed) {
        a->edit_value = -a->edit_value;
        a->edit_fresh = false;
        return true;
    }
    if (d >= 0) {
        bool neg = a->edit_value < 0 && !a->edit_fresh;
        long v = a->edit_fresh ? d : labs((long)a->edit_value) * 10 + d;
        if (v > 99999999)
            v = 99999999;
        a->edit_fresh = false;
        a->edit_value = (int)(neg ? -v : v);
        if (a->edit_value > a->edit_max)
            a->edit_value = a->edit_max;
        if (a->edit_value < -a->edit_max && a->edit_signed)
            a->edit_value = -a->edit_max;
        return true;
    }
    if (k == FK_UP || k == FK_DOWN) {
        a->edit_value += k == FK_UP ? a->edit_step : -a->edit_step;
        if (a->edit_value < a->edit_min)
            a->edit_value = a->edit_min;
        if (a->edit_value > a->edit_max)
            a->edit_value = a->edit_max;
        a->edit_fresh = false;
        return true;
    }
    if (k == FK_LEFT) {
        a->edit_value /= 10;
        a->edit_fresh = false;
        return true;
    }
    if (k != FK_ENTER)
        return false;
    if (a->edit_value < a->edit_min) {
        fu_app_toast(a, "value too small", now);
        return true;
    }
    if (a->edit_value > a->edit_max) {
        fu_app_toast(a, "value too large", now);
        return true;
    }
    switch (a->edit_for) {
    case ED_FREQ_KHZ:
        if (!fu_band_ok(1e3 * a->edit_value, fu_app_bw(a, st->profile),
                        a->band_lo_hz, a->band_hi_hz)) {
            fu_app_toast(a, "signal outside band", now);
            return true;
        }
        act->type = FA_SET_FREQ;
        act->value = a->edit_value;
        break;
    case ED_CORR_HZ:
        act->type = FA_SET_CORR;
        act->value = a->edit_value;
        break;
    case ED_PROFILE:
        if (!fu_app_profile_runs(a, st, (unsigned)a->edit_value)) {
            fu_app_toast(a, "not on this backend", now);
            return true;
        }
        if (!fu_band_ok(st->rf_center_hz + st->freq_corr_hz,
                        fu_app_bw(a, (unsigned)a->edit_value),
                        a->band_lo_hz, a->band_hi_hz)) {
            fu_app_toast(a, "too wide here", now);
            return true;
        }
        if ((unsigned)a->edit_value == st->profile) {
            a->screen = a->edit_back;
            return true;
        }
        act->type = FA_SET_PROFILE;
        act->value = a->edit_value;
        break;
    case ED_VOLUME:
        a->uc.volume = a->edit_value;
        act->type = FA_UICONF;
        break;
    case ED_ADDR:
        for (size_t i = 0; i < st->n_nb; i++)
            if (st->nb[i].addr == (unsigned)a->edit_value) {
                fu_app_toast(a, "a station has it", now);
                return true;
            }
        act->type = FA_SET_ADDR;
        act->value = a->edit_value;
        break;
    case ED_AIM_MS:
        a->uc.aim_hello_ms = a->edit_value;
        act->type = FA_UICONF;
        break;
    case ED_PERF_MINUTES:
        a->perf_minutes = a->edit_value;
        a->screen = a->edit_back;
        confirm_open(a, CF_PERF_START);
        a->confirm_back = a->edit_back;
        return true;
    case ED_MARK:
        a->mark_no = a->edit_value;
        act->type = FA_MARK;
        act->value = a->edit_value;
        break;
    }
    a->screen = a->edit_back;
    return true;
}

/* ---------------------------------------------------------- backlight */

bool fu_bl_press(struct fu_app *a, double now)
{
    bool wake = a->bl_off;

    a->bl_off = false;
    a->bl_t = now;
    return wake;
}

double fu_bl_wait(const struct fu_app *a, double now)
{
    double w;

    if (a->bl_off || a->uc.backlight_min <= 0)
        return -1;
    w = a->bl_t + 60.0 * a->uc.backlight_min - now;
    return w < 0 ? 0 : w;
}

bool fu_bl_tick(struct fu_app *a, double now)
{
    if (fu_bl_wait(a, now) != 0)
        return false;
    a->bl_off = true;
    return true;
}

/* ---------------------------------------------------------- side menu */

/* The layout of the side menu: the action of the keys 1 to 9. */
const enum fu_hot fu_hot_keys[FU_HOT_KEYS] = {
    HK_LOCK, HK_PROFILE, HK_TXPOWER,
    HK_RXATT, HK_PING, HK_PERF,
    HK_LINK, HK_MARK, HK_VOLUME,
};
/* In the waterfall: the recording in the middle, the cells that keep
 * their place (lock, profile, RX att, mark, volume), the rest empty
 * (nothing transmits from the waterfall). */
const enum fu_hot fu_hot_keys_wf[FU_HOT_KEYS] = {
    HK_LOCK, HK_PROFILE, HK_N,
    HK_RXATT, HK_REC, HK_N,
    HK_N, HK_MARK, HK_VOLUME,
};

/* Label of the cell (at most 6 characters, the digit is drawn before it)
 * and the name in the log. */
static const struct {
    const char *label, *name;
} hot_info[HK_N] = {
    [HK_LOCK] = { "lock", "keylock" },
    [HK_PROFILE] = { "prof", "profile" },
    [HK_TXPOWER] = { "TX", "txpower" },
    [HK_RXATT] = { "RX att", "rx_att" },
    [HK_PING] = { "ping", "ping" },
    [HK_PERF] = { "perf", "perf" },
    [HK_LINK] = { "link", "link" },
    [HK_MARK] = { "mark", "mark" },
    [HK_VOLUME] = { "vol", "volume" },
    [HK_REC] = { "rec", "rec" },
};

const double fu_rxatt_db[FU_RXATT_N] = { 0, 10, 20, 30, 40 };

const char *fu_hot_name(enum fu_hot h)
{
    return h < HK_N ? hot_info[h].name : "";
}

double fu_rxatt_next(double r)
{
    if (isnan(r))
        r = 0;
    for (int i = 0; i < FU_RXATT_N; i++)
        if (fu_rxatt_db[i] > r + 0.25)
            return fu_rxatt_db[i];
    return fu_rxatt_db[0];
}

bool fu_side_menu_here(const struct fu_app *a)
{
    /* TEST and the field test have none: the side button held stops a
     * test there */
    return a->screen == FS_WATERFALL ||
           fu_screen_tab(a, a->screen) != FS_TEST;
}

void fu_app_side(struct fu_app *a, bool down)
{
    a->menu = down && !fu_app_link_locked(a) && fu_side_menu_here(a);
}

const int fu_volume_steps[FU_VOLUME_STEPS] = { 10, 25, 50, 100 };

int fu_volume_next(int v)
{
    for (int i = 0; i < FU_VOLUME_STEPS; i++)
        if (fu_volume_steps[i] > v)
            return fu_volume_steps[i];
    return 0;
}

enum fu_hot fu_hot_at(const struct fu_app *a, int d)
{
    if (d < 1 || d > FU_HOT_KEYS)
        return HK_N;
    return a->screen == FS_WATERFALL ? fu_hot_keys_wf[d - 1]
                                     : fu_hot_keys[d - 1];
}

bool fu_hot_enabled(const struct fu_app *a, int d)
{
    enum fu_hot h = fu_hot_at(a, d);

    return h != HK_N && (!a->keylock || h == HK_LOCK);
}

unsigned fu_profile_next(const struct fu_app *a, const struct fu_station *st)
{
    unsigned last = a->nprof ? a->prof[a->nprof - 1].id : 13;
    unsigned p = st->profile;

    for (unsigned k = 0; k < last; k++) {
        p = p % last + 1;
        if (fu_band_ok(st->rf_center_hz + st->freq_corr_hz, fu_app_bw(a, p),
                       a->band_lo_hz, a->band_hi_hz) &&
            fu_app_profile_runs(a, st, p))
            return p;
    }
    return st->profile;
}

void fu_hot_text(const struct fu_app *a, const struct fu_station *st, int d,
                 char *label, size_t llen, char *val, size_t vlen)
{
    enum fu_hot h = fu_hot_at(a, d);
    double r;

    label[0] = val[0] = '\0';
    if (h == HK_N)
        return;
    snprintf(label, llen, "%s", hot_info[h].label);
    switch (h) {
    case HK_LOCK:
        snprintf(val, vlen, "%s", a->keylock ? "locked" : "off");
        break;
    case HK_PROFILE:
        snprintf(val, vlen, st->valid ? "P%u" : "--", st->profile);
        break;
    case HK_TXPOWER:
        snprintf(val, vlen, "%.8s", st->valid && st->txpower[0] ?
                 st->txpower : "--");
        break;
    case HK_RXATT:
        r = st->att1_db + st->att2_db;
        if (!st->valid || isnan(r))
            snprintf(val, vlen, "--");
        else
            snprintf(val, vlen, "%.0fdB", r);
        break;
    case HK_PING:
    case HK_PERF:
        if (!a->peer.addr)
            snprintf(val, vlen, "--");
        else if (a->peer.callsign[0] && strcmp(a->peer.callsign, "-"))
            snprintf(val, vlen, "%.8s", a->peer.callsign);
        else
            snprintf(val, vlen, "%04x", a->peer.addr);
        break;
    case HK_LINK:
        snprintf(val, vlen, "%s", a->link.on ? "on" : "off");
        break;
    case HK_MARK:
        snprintf(val, vlen, "next %d", a->mark_no + 1);
        break;
    case HK_VOLUME:
        if (a->uc.volume > 0)
            snprintf(val, vlen, "%d%%", a->uc.volume);
        else
            snprintf(val, vlen, "MUTE");
        break;
    case HK_REC:
        fu_wfa_rec_cell(&a->wf, val, vlen);
        break;
    default:
        break;
    }
}

/* The radio is busy or owned by a test: a toast, and true. */
static bool hot_radio_busy(struct fu_app *a, const struct fu_station *st,
                           double now)
{
    if (!st->valid)
        fu_app_toast(a, "no fartd", now);
    else if (busy_now(a, now))
        fu_app_toast(a, a->busy, now);
    else if (a->ft_active || a->pa_active)
        fu_app_toast(a, "test in progress", now);
    else
        return false;
    return true;
}

bool fu_app_hot(struct fu_app *a, const struct fu_station *st, int d,
                double now, struct fu_action *act)
{
    enum fu_hot h = fu_hot_at(a, d);
    const struct fu_neighbour *p;

    act->type = FA_NONE;
    act->side = true;
    if (h == HK_N)
        return false;
    if (!fu_hot_enabled(a, d)) {
        fu_app_toast(a, "keys locked", now);
        return true;
    }
    switch (h) {
    case HK_LOCK:
        a->keylock = !a->keylock;
        act->type = FA_KEYLOCK;
        act->value = a->keylock;
        fu_app_toast(a, a->keylock ? "keys locked" : "keys unlocked", now);
        break;
    case HK_PROFILE:
        if (hot_radio_busy(a, st, now))
            break;
        act->type = FA_SET_PROFILE;
        act->value = (int)fu_profile_next(a, st);
        if ((unsigned)act->value == st->profile) {
            act->type = FA_NONE;
            fu_app_toast(a, "no other profile", now);
        }
        break;
    case HK_TXPOWER:
        if (!hot_radio_busy(a, st, now))
            act->type = FA_TXPOWER_NEXT;
        break;
    case HK_RXATT:
        if (hot_radio_busy(a, st, now))
            break;
        act->type = FA_RX_ATT;
        act->value = (int)fu_rxatt_next(st->att1_db + st->att2_db);
        break;
    case HK_PING:
        if (!st->valid)
            fu_app_toast(a, "no fartd", now);
        else
            fu_app_side_ping(a, st, now, act);
        act->side = true;
        break;
    case HK_PERF:
        p = a->peer.addr ? find_nb(st, a->peer.addr) : NULL;
        if (test_running(a) || a->ft_active || a->pa_active)
            fu_app_toast(a, "test in progress", now);
        else if (!a->peer.addr)
            fu_app_toast(a, "no stations heard", now);
        else if (!p)
            fu_app_toast(a, "link peer not heard", now);
        else if (!st->tx_enable)
            fu_app_toast(a, "TX is inhibited", now);
        else {
            /* the question of every perf test: it keeps the channel busy.
             * An open editor or question is left for it, and the run
             * screen goes back to the tab. */
            if (a->screen == FS_EDIT || a->screen == FS_CHOOSE ||
                a->screen == FS_CONFIRM || a->screen == FS_TEXT ||
                a->screen == FS_PA_HOLD)
                a->screen = a->tab;
            a->test_target = *p;
            confirm_open(a, CF_PERF_START);
        }
        break;
    case HK_LINK:
        if (fu_app_link_locked(a))
            fu_app_toast(a, "test in progress", now);
        else
            fu_app_ptt(a, now, act);
        act->side = true;
        break;
    case HK_MARK:
        a->mark_no++;
        act->type = FA_MARK;
        act->value = a->mark_no;
        break;
    case HK_REC:
        fu_wfa_rec_press(&a->wf, st->valid);
        break;
    case HK_VOLUME: {
        /* MUTE, 10, 25, 50, 100 %, MUTE: the same value as Tone vol of
         * SET, stored in ui.conf as SET stores it */
        char t[24];

        a->uc.volume = fu_volume_next(a->uc.volume);
        if (a->uc.volume > 0)
            snprintf(t, sizeof(t), "volume %d %%", a->uc.volume);
        else
            snprintf(t, sizeof(t), "volume MUTE");
        fu_app_toast(a, t, now);
        act->type = FA_UICONF;
        break;
    }
    default:
        break;
    }
    return true;
}

/* ------------------------------------------------------------ waterfall */

/* ENTER on the row of TEST, or "waterfall" of the busy question: the
 * module opens when nothing else owns the radio. */
static bool wf_enter(struct fu_app *a, const struct fu_station *st,
                     double now)
{
    if (!st->valid) {
        fu_app_toast(a, "no fartd", now);
        return false;
    }
    if (busy_now(a, now)) {
        fu_app_toast(a, a->busy, now);
        return false;
    }
    if (test_running(a) || a->ft_active || a->pa_active) {
        fu_app_toast(a, "stop the test first", now);
        return false;
    }
    fu_wfa_open(&a->wf, st->rf_center_hz, a->link.on, now);
    a->tab = FS_TEST;
    a->screen = FS_WATERFALL;
    return true;
}

/* ------------------------------------------------------ busy channel */

void fu_busy_text(const char *cause, double share_pct, double window_s,
                  double carrier_db, char *buf, size_t len)
{
    if (strstr(cause, "share") || !strstr(cause, "carrier")) {
        if (window_s > 0)
            snprintf(buf, len, "busy %.0f %% of %.0f s",
                     isnan(share_pct) ? 0.0 : share_pct, window_s);
        else
            snprintf(buf, len, "busy %.0f %%",
                     isnan(share_pct) ? 0.0 : share_pct);
    } else {
        snprintf(buf, len, "carrier %+.0f dB",
                 isnan(carrier_db) ? 0.0 : carrier_db);
    }
}

void fu_app_busy_question(struct fu_app *a, const struct fu_station *st,
                          const struct fu_busy *b)
{
    enum fu_screen back = a->screen == FS_CHOOSE ? a->choose_back : a->screen;

    a->busyq = *b;
    a->busyq_hz = st->rf_center_hz;
    a->busyq_profile = st->profile;
    a->choose_for = CH_BUSY;
    a->choose_n = BQ_N;
    a->choose_sel = BQ_CANCEL;
    a->choose_back = back == FS_CHOOSE ? FS_SET : back;
    a->menu = false;
    a->screen = FS_CHOOSE;
}

bool fu_app_qrm_update(struct fu_app *a, const struct fu_station *st)
{
    bool old = a->qrm;

    if (!a->link.on)
        a->qrm = false;
    else if (st->valid && !strcmp(st->busy_state, "busy"))
        a->qrm = true;
    return a->qrm != old;
}

bool fu_app_key(struct fu_app *a, const struct fu_station *st,
                enum fu_key k, double now, struct fu_action *act)
{
    act->type = FA_NONE;
    act->side = false;
    if (k == FK_NONE)
        return false;
    if (a->toast[0] && now >= a->toast_until)
        a->toast[0] = '\0';
    /* the side menu takes the digits while the side button is held */
    if (a->menu)
        return digit(k) >= 1 ? fu_app_hot(a, st, digit(k), now, act) : false;
    if (a->keylock) {
        fu_app_toast(a, "keys locked", now);
        return true;
    }
    switch (a->screen) {
    case FS_STATUS:
        a->tab = FS_STATUS;
        if (k == FK_DOWN && a->sta_page + 1 < SP_N) {
            /* the network page: a client and a hotspot only */
            a->sta_page++;
            if (a->sta_page == SP_NET && a->role == FU_ROLE_PEER)
                a->sta_page++;
            return true;
        }
        if (k == FK_UP && a->sta_page > 0) {
            a->sta_page--;
            if (a->sta_page == SP_NET && a->role == FU_ROLE_PEER)
                a->sta_page--;
            return true;
        }
        /* ENTER does nothing here: the link and the transmitter
         * follow the PTT only */
        return global_key(a, st, k, now, act);

    case FS_HEAR:
        a->tab = FS_HEAR;
        if (k == FK_UP) {
            if (a->sel > 0)
                a->sel--;
            return true;
        }
        if (k == FK_DOWN) {
            if (a->sel + 1 < fu_hear_count(a, st))
                a->sel++;
            return true;
        }
        if (k == FK_ENTER) {
            struct fu_hear_item it[FU_HEAR_MAX];
            int n = fu_hear_items(a, st, it, FU_HEAR_MAX);

            if (a->sel >= n) {
                fu_app_toast(a, "no stations heard", now);
                return true;
            }
            /* the link peer not heard yet: aim at it anyway */
            fu_hear_target(a, st, &it[a->sel], &a->target);
            a->target_kind = it[a->sel].kind;
            a->target_net[0] = '\0';
            if (a->target_kind == HI_NET)
                snprintf(a->target_net, sizeof(a->target_net), "%s",
                         st->net[it[a->sel].i].name);
            a->target_seen = a->target_kind != HI_PEER &&
                             (a->target_kind != HI_CLIENT ||
                              find_nb(st, a->target.addr));
            fu_cfo_reset(&a->cfo, a->target.addr);
            if (a->target.has_cfo)
                fu_cfo_add(&a->cfo, a->target.rx_frames, a->target.cfo_hz);
            a->peer_sel = 0;
            a->hear_peer = true;
            a->screen = FS_PEER;
            return true;
        }
        return global_key(a, st, k, now, act);

    case FS_PEER:
        return peer_key(a, st, k, now, act);

    case FS_SET:
        return set_key(a, st, k, now, act);

    case FS_CHOOSE:
        return choose_key(a, st, k, now, act);

    case FS_TEXT:
        return text_key(a, k, now, act);

    case FS_EDIT:
        return edit_key(a, st, k, now, act);

    case FS_RUN:
        if (k == FK_ESC) {
            a->screen = a->run_back;
            return true;
        }
        if (k == FK_ENTER && test_running(a)) {
            confirm_open(a, CF_TEST_STOP);
            return true;
        }
        return global_key(a, st, k, now, act);

    case FS_TEST:
        a->tab = FS_TEST;
        if (k == FK_UP || k == FK_DOWN) {
            a->test_sel = (a->test_sel + (k == FK_DOWN ? 1 : TI_N - 1)) % TI_N;
            return true;
        }
        if (k == FK_ENTER) {
            switch ((enum fu_test_item)a->test_sel) {
            case TI_FIELD:
                if (test_running(a) || a->pa_active)
                    fu_app_toast(a, "stop the test first", now);
                else
                    a->screen = a->ft_active ? FS_FT_RUN : FS_FT_MENU;
                return true;
            case TI_PATEST:
                if (test_running(a) || a->ft_active) {
                    fu_app_toast(a, "stop the test first", now);
                } else if (a->pa_active) {
                    a->screen = FS_PA_RUN;
                } else {
                    a->pa_mode = 0;
                    a->screen = FS_PA_MENU;
                }
                return true;
            case TI_WATERFALL:
                wf_enter(a, st, now);
                return true;
            case TI_MARK:
                edit_open(a, ED_MARK, a->mark_no + 1, 1, 9999, FS_TEST);
                return true;
            case TI_LAST:
                if (a->test.kind == FT_NONE)
                    fu_app_toast(a, "no test yet", now);
                else
                    run_open(a, FS_TEST);
                return true;
            default:
                return true;
            }
        }
        return global_key(a, st, k, now, act);

    case FS_WATERFALL:
        a->tab = FS_TEST;
        if (fu_wfa_key(&a->wf, k, !a->link.on, now) == FU_WF_LEFT)
            a->screen = FS_TEST;
        return true;

    case FS_KEY:
        a->tab = FS_SET;
        if (k == FK_ESC) {
            a->screen = FS_SET;
            return true;
        }
        if (k != FK_ENTER)
            return global_key(a, st, k, now, act);
        if (!st->valid)
            fu_app_toast(a, "no fartd", now);
        else if (busy_now(a, now))
            fu_app_toast(a, a->busy, now);
        else if (a->ft_active || a->pa_active)
            fu_app_toast(a, "test in progress", now);
        else
            confirm_open(a, CF_NEW_KEY);
        return true;

    case FS_PA_HOLD:
        /* ENTER held: main.c calls fu_app_enter_held(); a press alone
         * does nothing */
        if (k == FK_ESC) {
            a->screen = FS_SET;
            fu_app_toast(a, "PA stays locked", now);
            return true;
        }
        return false;

    case FS_PA_MENU:
        if (k == FK_ESC) {
            a->screen = FS_TEST;
            return true;
        }
        if (k == FK_UP || k == FK_DOWN) {
            a->pa_mode ^= 1;
            return true;
        }
        if (k == FK_ENTER) {
            a->pa_ask = 0;
            a->screen = FS_PA_ASK;
            return true;
        }
        return false;

    case FS_PA_ASK: {
        const char *const *q;
        int n = fu_patest_questions(a->pa_mode, &q);

        if (k == FK_ESC) {
            a->screen = FS_TEST;
            fu_app_toast(a, "PA test not started", now);
            return true;
        }
        if (k != FK_ENTER)
            return false;
        if (++a->pa_ask < n)
            return true;
        act->type = FA_PA_START;
        act->value = a->pa_mode;
        a->pa_active = true;
        memset(&a->pa, 0, sizeof(a->pa));
        a->tab = FS_TEST;
        a->screen = FS_PA_RUN;
        return true;
    }

    case FS_PA_RUN:
        /* While it runs every key stops it, at once and without a
         * question (a stop by mistake costs nothing). After the end
         * ENTER or ESC go back. */
        if (a->pa_active && !fu_patest_final(&a->pa)) {
            if (fu_pa_real_running(a)) {
                /* real mode: keys never stop the test, they are logged */
                act->type = FA_PA_KEY;
                act->value = (int)k;
                fu_app_toast(a, "HOLD SIDE 1.5s=STOP", now);
                return true;
            }
            act->type = FA_PA_STOP;
            return true;
        }
        if (k == FK_ENTER || k == FK_ESC) {
            a->pa_active = false;
            a->screen = FS_TEST;
            return true;
        }
        return false;

    case FS_FT_MENU:
        if (k == FK_ESC) {
            a->screen = FS_TEST;
            return true;
        }
        if (k == FK_UP || k == FK_DOWN) {
            a->ft_sched = (a->ft_sched + (k == FK_DOWN ? 1 : FU_FT_SCHEDS - 1)) %
                          FU_FT_SCHEDS;
            return true;
        }
        if (k == FK_ENTER) {
            a->ft_role_sel = a->ft_listener ? 0 : 1;
            a->screen = FS_FT_ROLE;
            return true;
        }
        return false;

    case FS_FT_ROLE:
        if (k == FK_ESC) {
            a->screen = FS_FT_MENU;
            return true;
        }
        if (k == FK_UP || k == FK_DOWN) {
            a->ft_role_sel ^= 1;
            return true;
        }
        if (k == FK_ENTER) {
            a->ft_listener = a->ft_role_sel == 0;
            a->ft_ask_sel = 0;
            a->screen = FS_FT_ASK;
            return true;
        }
        return false;

    case FS_FT_ASK:
        if (k == FK_ESC) {
            a->screen = FS_TEST;
            fu_app_toast(a, "field test not started", now);
            return true;
        }
        /* the antenna question as a choice: attached (PA steps may run),
         * or not (the test runs without the PA steps) */
        if (k == FK_UP || k == FK_DOWN) {
            a->ft_ask_sel ^= 1;
            return true;
        }
        if (k != FK_ENTER)
            return false;
        act->type = FA_FT_START;
        act->value = a->ft_sched + (a->ft_ask_sel == 0 ? FU_FT_ANTENNA : 0) +
                     (a->ft_listener ? FU_FT_LISTENER : 0);
        a->ft_active = true;
        a->ft_scroll = 0;
        memset(&a->ft, 0, sizeof(a->ft));
        a->ft_nres = 0;
        a->tab = FS_TEST;
        a->screen = FS_FT_RUN;
        return true;

    case FS_FT_RUN:
        if (k == FK_UP || k == FK_DOWN) {
            /* Scrolling only shows: harmless also as a ghost key press. */
            int max = a->ft_nres > 3 ? a->ft_nres - 3 : 0;

            a->ft_scroll += k == FK_DOWN ? 1 : -1;
            if (a->ft_scroll < 0)
                a->ft_scroll = 0;
            if (a->ft_scroll > max)
                a->ft_scroll = max;
            return true;
        }
        if (fu_ft_running(a)) {
            /* Keys never stop the field test (RF can make ghost key
             * presses); they are logged. */
            act->type = FA_FT_KEY;
            act->value = (int)k;
            fu_app_toast(a, "HOLD SIDE 1.5s=STOP", now);
            return true;
        }
        if (k == FK_ENTER || k == FK_ESC) {
            a->ft_active = false;
            a->screen = FS_TEST;
            return true;
        }
        return false;

    case FS_CONFIRM:
        if (k == FK_ESC) {
            a->screen = a->confirm_back;
            if (a->confirm_for == CF_PA_LEVEL)
                fu_app_toast(a, "PA level not set", now);
            if (a->confirm_for == CF_PA_UNLOCK)
                fu_app_toast(a, "PA stays locked", now);
            if (a->confirm_for == CF_KEY_TRUST)
                fu_app_toast(a, "key not confirmed", now);
            if (a->confirm_for == CF_KEY_REPLACE)
                fu_app_toast(a, "old key kept", now);
            if (a->confirm_for == CF_NEW_KEY)
                fu_app_toast(a, "key kept", now);
            return true;
        }
        if (k != FK_ENTER)
            return false;
        a->screen = a->confirm_back;
        switch (a->confirm_for) {
        case CF_PERF_START:
            act->type = FA_PERF;
            act->value = a->perf_minutes;
            act->target = a->test_target;
            /* the live graph until the end, then the result */
            run_open(a, a->confirm_back);
            break;
        case CF_TEST_STOP:
            act->type = FA_STOP;
            break;
        case CF_PA_LEVEL:
            /* the antenna is on the connector: the PA may go on */
            a->pa_confirmed = true;
            act->type = FA_SET_POWER;
            act->value = a->pa_pending;
            break;
        case CF_TUNE:
            act->type = FA_TUNE;
            act->target = a->target;
            break;
        case CF_PA_UNLOCK:
            /* the antenna is on the connector: also the answer of the
             * PA level question of this session */
            a->pa_confirmed = true;
            act->type = FA_PA_LOCK;
            act->value = 1;
            break;
        case CF_KEY_TRUST:
            act->type = FA_KEY;
            act->value = KA_TRUST;
            act->target = a->target;
            break;
        case CF_KEY_REPLACE:
            act->type = FA_KEY;
            act->value = KA_REPLACE;
            act->target = a->target;
            break;
        case CF_NEW_KEY:
            act->type = FA_NEW_KEY;
            break;
        case CF_EXIT:
            act->type = FA_EXIT;
            break;
        }
        return true;
    }
    return false;
}

/* ------------------------------------------------------------- ping */

void fu_ping_begin(struct fu_test *t, const struct fu_neighbour *nb,
                   int count, double now)
{
    memset(t, 0, sizeof(*t));
    t->kind = FT_PING;
    t->state = TS_RUNNING;
    t->target = *nb;
    t->t_start = now;
    t->ping.count = count;
}


bool fu_ping_line(struct fu_ping *p, const char *line)
{
    const char *s;

    /* "64 bytes from 44.0.0.2: icmp_seq=3 ttl=64 time=91.2 ms" */
    if ((s = strstr(line, "icmp_seq=")) && strstr(line, " time=")) {
        int seq = atoi(s + 9);
        double ms = strtod(strstr(line, " time=") + 6, NULL);
        if (strstr(line, "DUP!"))
            return false;
        if (seq > p->sent)
            p->sent = seq;
        if (p->recv == 0 || ms < p->min_ms)
            p->min_ms = ms;
        if (ms > p->max_ms)
            p->max_ms = ms;
        p->sum_ms += ms;
        p->last_ms = ms;
        p->recv++;
        return true;
    }
    /* "no answer yet for icmp_seq=4" (ping -O) */
    if ((s = strstr(line, "no answer yet for icmp_seq="))) {
        int seq = atoi(s + 27);
        if (seq > p->sent) {
            p->sent = seq;
            return true;
        }
        return false;
    }
    /* "10 packets transmitted, 9 received, 10% packet loss, time 9012ms" */
    if (strstr(line, "packets transmitted")) {
        int tx = 0, rx = 0;
        if (sscanf(line, "%d packets transmitted, %d", &tx, &rx) == 2) {
            p->sent = tx;
            if (rx < p->recv) /* never trust our count over ping's */
                p->recv = rx;
            return true;
        }
    }
    return false;
}

double fu_ping_loss_pct(const struct fu_ping *p)
{
    if (p->sent <= 0)
        return 0.0;
    int lost = p->sent - p->recv;
    return lost <= 0 ? 0.0 : 100.0 * lost / p->sent;
}

void fu_ping_end(struct fu_test *t, bool ok, const char *note)
{
    t->state = ok ? TS_DONE : TS_FAILED;
    snprintf(t->note, sizeof(t->note), "%s", note ? note : "");
}

/* ------------------------------------------------------------- perf */

unsigned long long fu_perf_cap(int minutes, double raw_bit_rate,
                               unsigned size)
{
    if (raw_bit_rate <= 0 || size == 0)
        raw_bit_rate = 1e6; /* unknown PHY: still a finite cap */
    return (unsigned long long)(minutes * 60.0 * raw_bit_rate /
                                (8.0 * size)) + 1;
}

void fu_perf_snap(struct fu_perf_snap *s, const struct fu_station *st,
                  double now)
{
    s->t = now;
    s->bytes_dlv = st->mac.msdu_bytes_delivered;
    s->msdu_dlv = st->mac.msdu_delivered;
    s->test_tx = st->test.tx;
    s->test_refused = st->test.tx_refused;
    s->retry = st->mac.tx_retry;
    s->fail = st->mac.tx_fail;
    s->dropped = st->mac.msdu_dropped;
    s->bursts = st->phy.bursts_tx;
    s->airtime_s = st->mac.airtime_tx_s;
}

void fu_perf_begin(struct fu_test *t, const struct fu_neighbour *nb,
                   int minutes, unsigned size, unsigned long long cap,
                   const struct fu_station *st, double now)
{
    memset(t, 0, sizeof(*t));
    t->kind = FT_PERF;
    t->state = TS_RUNNING;
    t->target = *nb;
    t->t_start = now;
    t->perf.minutes = minutes;
    t->perf.size = size;
    t->perf.cap = cap;
    t->perf.t_end = now + 60.0 * minutes;
    fu_perf_snap(&t->perf.base, st, now);
    t->perf.last = t->perf.base;
}

bool fu_perf_sample(struct fu_test *t, const struct fu_station *st,
                    double now)
{
    struct fu_perf *p = &t->perf;
    struct fu_perf_snap s;
    double dt;

    if (t->kind != FT_PERF || t->state != TS_RUNNING)
        return false;
    fu_perf_snap(&s, st, now);
    dt = s.t - p->last.t;
    if (dt > 0.05 && s.bytes_dlv >= p->last.bytes_dlv) {
        p->rate_bps = 8.0 * (double)(s.bytes_dlv - p->last.bytes_dlv) / dt;
        if (p->rate_bps > p->peak_bps)
            p->peak_bps = p->rate_bps;
        if (p->nhist == FU_PERF_HIST) {
            memmove(p->hist, p->hist + 1, sizeof(p->hist) - sizeof(p->hist[0]));
            p->nhist--;
        }
        p->hist[p->nhist++] = p->rate_bps;
    }
    if (s.t > p->base.t && s.bytes_dlv >= p->base.bytes_dlv)
        p->avg_bps = 8.0 * (double)(s.bytes_dlv - p->base.bytes_dlv) /
                     (s.t - p->base.t);
    p->last = s;
    return now >= p->t_end;
}

void fu_perf_end(struct fu_test *t, bool ok, const char *note)
{
    t->state = ok ? TS_DONE : TS_FAILED;
    snprintf(t->note, sizeof(t->note), "%s", note ? note : "");
}

/* ------------------------------------------------------------ PA test */

int fu_patest_parse(struct fu_patest *t, const char *json)
{
    double v;
    bool b;

    memset(t, 0, sizeof(*t));
    t->pa_line = -1;
    if (!fu_json_string(json, "state", t->state, sizeof(t->state)) ||
        !fu_json_string(json, "phase", t->phase, sizeof(t->phase)))
        return -1;
    fu_json_string(json, "mode", t->mode, sizeof(t->mode));
    fu_json_string(json, "reason", t->reason, sizeof(t->reason));
    if (fu_json_number(json, "step", &v))
        t->step = (int)v;
    if (fu_json_number(json, "steps", &v))
        t->steps = (int)v;
    if (fu_json_bool(json, "pa", &b))
        t->pa = b;
    if (fu_json_number(json, "pa_line", &v))
        t->pa_line = (int)v;
    fu_json_number(json, "elapsed_s", &t->elapsed_s);
    fu_json_number(json, "total_s", &t->total_s);
    fu_json_number(json, "vbat", &t->vbat);
    fu_json_number(json, "ibat", &t->ibat);
    fu_json_number(json, "tdie", &t->tdie);
    fu_json_number(json, "cpu", &t->cpu);
    t->has_drive = fu_json_number(json, "drive_db", &t->drive_db) == 1;
    if (!fu_json_number(json, "est_out_dbm", &t->est_dbm))
        t->est_dbm = NAN;
    t->valid = true;
    return 0;
}

static void jstr(const char *json, const char *path, char *out, size_t len)
{
    if (!fu_json_string(json, path, out, len))
        out[0] = '\0';
}

static double jnum(const char *json, const char *path)
{
    double v;

    return fu_json_number(json, path, &v) ? v : NAN;
}

static int jint(const char *json, const char *path)
{
    double v = jnum(json, path);

    return isnan(v) || v < 0 ? 0 : (int)v;
}

int fu_ftest_parse(struct fu_ftest *t, const char *json)
{
    bool b;

    memset(t, 0, sizeof(*t));
    if (!fu_json_string(json, "state", t->state, sizeof(t->state)) ||
        !fu_json_string(json, "sched", t->sched, sizeof(t->sched)))
        return -1;
    jstr(json, "role", t->role, sizeof(t->role));
    jstr(json, "run", t->run, sizeof(t->run));
    jstr(json, "peer", t->peer, sizeof(t->peer));
    jstr(json, "step_name", t->step_name, sizeof(t->step_name));
    jstr(json, "test", t->test, sizeof(t->test));
    jstr(json, "link", t->link, sizeof(t->link));
    jstr(json, "reason", t->reason, sizeof(t->reason));
    jstr(json, "warn", t->warn, sizeof(t->warn));
    jstr(json, "pa_why", t->pa_why, sizeof(t->pa_why));
    jstr(json, "last_outcome", t->last_outcome, sizeof(t->last_outcome));
    jstr(json, "ft_role", t->ft_role, sizeof(t->ft_role));
    jstr(json, "last_run", t->last_run, sizeof(t->last_run));
    t->run_no = jint(json, "run_no");
    t->runs_ok = jint(json, "runs_ok");
    t->runs_failed = jint(json, "runs_failed");
    jstr(json, "plan", t->plan, sizeof(t->plan));
    jstr(json, "txl", t->txl, sizeof(t->txl));
    t->step = jint(json, "step");
    t->steps = jint(json, "steps");
    t->n_ok = jint(json, "n_ok");
    t->n_fail = jint(json, "n_fail");
    t->n_skip = jint(json, "n_skip");
    t->pa_both = fu_json_bool(json, "pa_both", &b) && b;
    t->pa_local = fu_json_bool(json, "pa_local", &b) && b;
    t->pa_conf = fu_json_bool(json, "pa_conf", &b) && b;
    t->scan = fu_json_bool(json, "scan", &b) && b;
    t->rx = jnum(json, "rx");
    t->elapsed_s = jnum(json, "elapsed_s");
    t->wait_s = jnum(json, "wait_s");
    t->vbat = jnum(json, "vbat");
    t->pbat = jnum(json, "pbat");
    t->soc = jnum(json, "soc");
    t->snr = jnum(json, "snr");
    t->rssi = jnum(json, "rssi");
    t->heard_n = jint(json, "heard_n");
    jstr(json, "heard_call", t->heard_call, sizeof(t->heard_call));
    t->heard_snr = jnum(json, "heard_snr");
    t->call_s = jnum(json, "call_s");
    jstr(json, "call_lv", t->call_lv, sizeof(t->call_lv));
    t->call_heard = fu_json_bool(json, "call_heard", &b) && b;
    jstr(json, "busy", t->busy, sizeof(t->busy));
    t->busy_pct = jnum(json, "busy_pct");
    t->valid = true;
    return 0;
}

int fu_ftest_results(struct fu_ftres *r, int max, const char *text)
{
    int n = 0;

    while (*text && n < max) {
        const char *e = strchr(text, '\n');
        size_t len = e ? (size_t)(e - text) : strlen(text);
        char line[160], *f[4] = { line, NULL, NULL, NULL }, *t;

        if (len >= sizeof(line))
            len = sizeof(line) - 1;
        memcpy(line, text, len);
        line[len] = '\0';
        text += e ? len + 1 : len;
        if ((t = strchr(line, '\t'))) {
            *t = '\0';
            f[1] = t + 1;
            if ((t = strchr(f[1], '\t'))) {
                *t = '\0';
                f[2] = t + 1;
                if ((t = strchr(f[2], '\t'))) {
                    *t = '\0';
                    f[3] = t + 1;
                }
            }
        }
        if (!f[1])
            continue;
        snprintf(r[n].v, sizeof(r[n].v), "%.5s", f[0]);
        snprintf(r[n].name, sizeof(r[n].name), "%.11s", f[1]);
        snprintf(r[n].why, sizeof(r[n].why), "%.39s", f[2] ? f[2] : "");
        snprintf(r[n].rx, sizeof(r[n].rx), "%.7s", f[3] ? f[3] : "");
        n++;
    }
    return n;
}

void fu_ftres_text(const struct fu_ftres *r, char *out, size_t len)
{
    int w = FU_FT_LINE_W - 9;

    if (r->rx[0])
        snprintf(out, len, "%.*s %.*s", w, r->rx, (int)(w - 1 - strlen(r->rx)) > 0 ?
                 (int)(w - 1 - strlen(r->rx)) : 0, r->why);
    else
        snprintf(out, len, "%.*s", w, r->why);
}

static void kb_text(char *out, size_t len, double kb)
{
    snprintf(out, len, kb < 10 ? "%.1f" : "%.0f", kb);
}

/* "SNR 30 141.0 kb/s PER 2%" -> "30dB 141k 2%"; with the goodput with
 * aggregation too, "SNR 30 118/163k PER 2%" -> "30dB 118/163k 2%". A
 * text longer than the line drops the "k" of a pair, then the "dB". */
static void ok_text(const char *why, char *out, size_t len)
{
    const char *p;
    double snr = NAN, kb = NAN, kba = NAN, per = NAN;
    char a[8] = "", b[32] = "", c[8] = "", x[12], y[12];
    const int w = FU_FT_LINE_W - 9;

    if ((p = strstr(why, "SNR ")))
        snr = atof(p + 4);
    if ((p = strstr(why, " kb/s"))) {
        while (p > why && (isdigit((unsigned char)p[-1]) || p[-1] == '.'))
            p--;
        kb = atof(p);
    } else {
        /* the pair "118/163k" */
        for (p = why; (p = strchr(p, '/')); p++) {
            const char *q = p, *e = p + 1;

            while (q > why && (isdigit((unsigned char)q[-1]) || q[-1] == '.'))
                q--;
            while (isdigit((unsigned char)*e) || *e == '.')
                e++;
            if (q < p && e > p + 1 && *e == 'k' && (e[1] == ' ' || !e[1])) {
                kb = atof(q);
                kba = atof(p + 1);
                break;
            }
        }
    }
    if ((p = strstr(why, "PER ")))
        per = atof(p + 4);
    if (!isnan(per) && per >= 1)
        snprintf(c, sizeof(c), " %.0f%%", per);
    for (int v = 0; v < 3; v++) {
        a[0] = b[0] = '\0';
        if (!isnan(snr))
            snprintf(a, sizeof(a), v < 2 ? "%.0fdB" : "%.0f", snr);
        if (!isnan(kb)) {
            kb_text(x, sizeof(x), kb);
            if (!isnan(kba)) {
                kb_text(y, sizeof(y), kba);
                snprintf(b, sizeof(b), " %s/%s%s", x, y, v ? "" : "k");
            } else {
                snprintf(b, sizeof(b), " %sk", x);
            }
        }
        snprintf(out, len, "%s%s%s", a, b, c);
        if ((int)strlen(out) <= w)
            break;
    }
    if (!out[0])
        snprintf(out, len, "%s", why);
}

static const char *skip_kind(const char *why)
{
    static const struct { const char *prefix, *text; } k[] = {
        { "too weak", "too weak" }, { "too strong", "too strong" },
        { "not in the time budget", "no time" }, { "PA not allowed", "no PA" },
        { "after no link", "after no link" },
        { "battery", "battery" },
    };

    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++)
        if (!strncmp(why, k[i].prefix, strlen(k[i].prefix)))
            return k[i].text;
    return "other";
}

int fu_ftres_view(const struct fu_ftres *in, int n, struct fu_ftres *out, int max,
                  int *first_pending)
{
    static const char *const order[] = { "ok", "fail", ".." };
    const char *kinds[16];
    int counts[16], nk = 0, m = 0;

    for (int o = 0; o < 3; o++) {
        if (o == 2 && first_pending)
            *first_pending = m;
        for (int i = 0; i < n && m < max; i++) {
            const char *v = in[i].v;

            if (strcmp(v, order[o]) &&
                !(o == 2 && strcmp(v, "ok") && strcmp(v, "fail") && strcmp(v, "skip")))
                continue;
            out[m] = in[i];
            if (o == 0) {
                ok_text(in[i].why, out[m].why, sizeof(out[m].why));
                out[m].rx[0] = '\0';
            } else if (o == 1) {
                out[m].rx[0] = '\0';
            }
            m++;
        }
    }
    for (int i = 0; i < n; i++) {
        const char *s;
        int j;

        if (strcmp(in[i].v, "skip"))
            continue;
        s = skip_kind(in[i].why);
        for (j = 0; j < nk && strcmp(kinds[j], s); j++)
            ;
        if (j == nk && nk < 16) {
            kinds[nk] = s;
            counts[nk++] = 0;
        }
        if (j < 16)
            counts[j]++;
    }
    for (int j = 0; j < nk && m < max; j++, m++) {
        memset(&out[m], 0, sizeof(out[m]));
        snprintf(out[m].v, sizeof(out[m].v), "skip");
        snprintf(out[m].name, sizeof(out[m].name), "%d skip", counts[j]);
        snprintf(out[m].why, sizeof(out[m].why), "%s", kinds[j]);
    }
    return m;
}

const char *const fu_ft_sched_name[FU_FT_SCHEDS] = { "quick", "full", "all" };

void fu_test_item_text(const struct fu_app *a, int i, char *buf, size_t len)
{
    static const char *const t[TI_N] = {
        "Field test", "PA test", "Waterfall", "Mark in the log",
        "Last result",
    };

    snprintf(buf, len, "%s", i >= 0 && i < TI_N ? t[i] : "");
    (void)a;
}

bool fu_ftest_final(const struct fu_ftest *t)
{
    return t->valid && (!strcmp(t->state, "done") ||
                        !strcmp(t->state, "stopped") ||
                        !strcmp(t->state, "failed"));
}

bool fu_ft_running(const struct fu_app *a)
{
    return a->ft_active && !fu_ftest_final(&a->ft);
}

bool fu_test_owns_radio(const struct fu_app *a)
{
    return (a->pa_active && !fu_patest_final(&a->pa)) || fu_ft_running(a);
}

bool fu_pa_hold(const struct fu_side *s, double now)
{
    return s->down && now - s->t_down >= FU_PA_HOLD_S;
}

bool fu_pa_real_running(const struct fu_app *a)
{
    return a->pa_active && a->pa_mode == 1 && !fu_patest_final(&a->pa);
}

bool fu_patest_final(const struct fu_patest *t)
{
    return t->valid && (!strcmp(t->state, "done") ||
                        !strcmp(t->state, "stopped") ||
                        !strcmp(t->state, "failed"));
}

int fu_patest_questions(int mode, const char *const **lines)
{
    /* Each question fits three lines of 22 characters. */
    static const char *const dry[] = {
        "DRY RUN, PA OFF.\nCable + attenuator\nto the other unit?",
        "Receiver (Rev B)\nready and told?\nENTER starts.",
    };
    static const char *const real[] = {
        "PA ON, ABOUT 3 W.\nAntenna on the\nconnector, no cable?",
        "USB cable removed?\n(runs on battery)",
        "Other unit 5 m away,\nreceiver ready?\nNobody near antenna?",
        "Licence: callsign\nin every frame,\n438.100 MHz.",
        "STOP: hold the SIDE\nbutton 1.5 s. Keys\ndo not stop. Start?",
    };

    *lines = mode ? real : dry;
    return mode ? (int)(sizeof(real) / sizeof(real[0]))
                : (int)(sizeof(dry) / sizeof(dry[0]));
}
