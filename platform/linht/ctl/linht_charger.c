/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Quiet lease of the LinHT charger daemon, see linht_charger.h. */
#include "linht_charger.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int lc_mode_parse(const char *s, enum lc_mode *mode)
{
    if (!strcmp(s, "off"))
        *mode = LC_OFF;
    else if (!strcmp(s, "on"))
        *mode = LC_ON;
    else if (!strcmp(s, "auto"))
        *mode = LC_AUTO;
    else
        return -1;
    return 0;
}

const char *lc_mode_name(enum lc_mode mode)
{
    switch (mode) {
    case LC_OFF: return "off";
    case LC_ON: return "on";
    default: return "auto";
    }
}

void lc_policy_init(struct lc_policy *p, enum lc_mode mode, double take_soc,
                    double resume_soc)
{
    memset(p, 0, sizeof(*p));
    p->mode = mode;
    p->take_soc = take_soc;
    p->resume_soc = resume_soc < take_soc ? take_soc : resume_soc;
}

/* A lease only while the radio is in use; in auto also only with a known
 * state of charge above the low-battery latch. */
static bool decide(struct lc_policy *p)
{
    switch (p->mode) {
    case LC_ON:
        p->want = p->active && !p->charge;
        break;
    case LC_AUTO:
        p->want = p->active && !p->charge && p->soc_known && !p->low;
        break;
    default:
        p->want = false;
        break;
    }
    return p->want;
}

bool lc_policy_update(struct lc_policy *p, double soc)
{
    /* The low-battery latch follows the readings also while the radio
     * is idle, so that the next active time starts with the right one. */
    if (p->mode == LC_AUTO && !isnan(soc)) {
        if (!p->soc_known)
            p->low = soc < p->take_soc;   /* low at start: wait for resume */
        else if (p->low && soc >= p->resume_soc)
            p->low = false;
        else if (!p->low && soc < p->take_soc)
            p->low = true;
        p->soc_known = true;
    }
    return decide(p);
}

bool lc_policy_set_active(struct lc_policy *p, bool active)
{
    p->active = active;
    return decide(p);
}

bool lc_policy_set_charge(struct lc_policy *p, bool charge)
{
    p->charge = charge;
    return decide(p);
}

bool lc_link_conf_charge(const char *text)
{
    bool charge = false;
    const char *l = text;

    while (l && *l) {
        const char *e = strchr(l, '\n'), *k = l;
        char val[16];
        size_t n = 0;

        while (*k == ' ' || *k == '\t')
            k++;
        if (!strncmp(k, "charge", 6)) {
            k += 6;
            while (*k == ' ' || *k == '\t')
                k++;
            if (*k == '=') {
                k++;
                while (*k == ' ' || *k == '\t')
                    k++;
                while (k[n] && k[n] != '\n' && k[n] != '#' &&
                       !isspace((unsigned char)k[n]) && n < sizeof(val) - 1) {
                    val[n] = (char)tolower((unsigned char)k[n]);
                    n++;
                }
                val[n] = '\0';
                /* the last line wins, as in fart-link */
                charge = !strcmp(val, "yes") || !strcmp(val, "on") ||
                         !strcmp(val, "true") || !strcmp(val, "1");
            }
        }
        l = e ? e + 1 : NULL;
    }
    return charge;
}

/* charge = yes of link.conf, for the client. Unreadable: false. */
static bool read_link_conf(const char *path)
{
    char buf[8192];
    size_t n;
    FILE *f;

    if (!path || !*path || !(f = fopen(path, "r")))
        return false;
    n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    return lc_link_conf_charge(buf);
}

#ifdef FART_LINHT_CHARGER_DBUS

#include <stdarg.h>
#include <systemd/sd-bus.h>

#define BUS_NAME "org.m17project.linht.Charger1"
#define BUS_PATH "/org/m17project/linht/Charger1"
#define BUS_IFACE "org.m17project.linht.Charger1"

struct lc_client {
    struct lc_policy pol;
    sd_bus *bus;
    sd_bus_slot *get_slot;     /* pending Get of the SoC   */
    sd_bus_slot *quiet_slot;   /* pending Quiet or Release */
    bool daemon;               /* the daemon answered the last Get */
    bool held;                 /* the daemon granted our lease     */
    bool stale;                /* a renewal was refused: the daemon
                                  may keep the old lease until it
                                  runs out, Release ends it         */
    bool told_absent, told_bus;
    bool session;              /* a test session: link.conf ignored */
    const char *link_conf;     /* link.conf, NULL = none           */
    double soc;
    int64_t now, next_check, last_renew, next_try;
    char last_err[96];
};

__attribute__((format(printf, 1, 2)))
static void say(const char *fmt, ...)
{
    va_list ap;

    fprintf(stderr, "fart-linht-ctl: charger: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static void drop_bus(struct lc_client *c)
{
    c->get_slot = sd_bus_slot_unref(c->get_slot);
    c->quiet_slot = sd_bus_slot_unref(c->quiet_slot);
    c->bus = sd_bus_flush_close_unref(c->bus);
    c->held = false;
    c->stale = false;
    c->daemon = false;
}

static int on_quiet(sd_bus_message *m, void *ud, sd_bus_error *ret)
{
    struct lc_client *c = ud;
    const sd_bus_error *e = sd_bus_message_get_error(m);
    uint32_t granted = 0;

    (void)ret;
    c->quiet_slot = sd_bus_slot_unref(c->quiet_slot);
    if (e) {
        if (strcmp(c->last_err, e->name ? e->name : "?") != 0) {
            snprintf(c->last_err, sizeof(c->last_err), "%s",
                     e->name ? e->name : "?");
            say("quiet lease refused (%s), radio operation continues, SoC %.1f %%",
                c->last_err, c->soc);
        }
        /* linht-chargerd refuses a renewal without ending the lease it
         * granted before; that one runs out by itself, or ends with a
         * Release when the radio goes idle first. */
        if (c->held)
            c->stale = true;
        c->held = false;
        c->next_try = c->now + LC_CHECK_MS;
        return 0;
    }
    if (sd_bus_message_read(m, "u", &granted) < 0 || granted == 0) {
        c->next_try = c->now + LC_CHECK_MS;
        return 0;
    }
    c->last_err[0] = '\0';
    if (!c->held)
        say("quiet lease held (%s, radio active), SoC %.1f %%",
            lc_mode_name(c->pol.mode), c->soc);
    c->held = true;
    c->stale = false;
    c->last_renew = c->now;
    return 0;
}

static int on_release(sd_bus_message *m, void *ud, sd_bus_error *ret)
{
    struct lc_client *c = ud;

    (void)m;
    (void)ret;
    c->quiet_slot = sd_bus_slot_unref(c->quiet_slot);
    return 0;
}

/* Take, renew or release the lease, one call at a time. */
static void act(struct lc_client *c)
{
    if (c->quiet_slot || !c->bus)
        return;
    if (c->pol.want && c->daemon &&
        ((!c->held && c->now >= c->next_try) ||
         (c->held && c->now - c->last_renew >= LC_RENEW_MS))) {
        if (sd_bus_call_method_async(c->bus, &c->quiet_slot, BUS_NAME,
                                     BUS_PATH, BUS_IFACE, "Quiet", on_quiet,
                                     c, "u", (uint32_t)LC_LEASE_S) < 0) {
            c->quiet_slot = NULL;
            c->next_try = c->now + LC_CHECK_MS;
        }
    } else if (!c->pol.want && (c->held || c->stale)) {
        if (c->held)
            say("quiet lease released (%s, radio %s), SoC %.1f %%",
                lc_mode_name(c->pol.mode),
                c->pol.active ? "active" : "idle", c->soc);
        c->held = false;
        c->stale = false;
        c->next_try = c->now;
        if (sd_bus_call_method_async(c->bus, &c->quiet_slot, BUS_NAME,
                                     BUS_PATH, BUS_IFACE, "Release",
                                     on_release, c, "") < 0)
            c->quiet_slot = NULL;
    }
}

/* Charger = charge of the link mode: only outside a test session. */
static void update_charge(struct lc_client *c)
{
    bool ch = !c->session && read_link_conf(c->link_conf);

    if (ch != c->pol.charge)
        say("%s", ch ? "link.conf charge = yes: charging allowed, no quiet "
            "lease" : "link.conf charge = no or a test session: high "
            "impedance requested while the radio is in use");
    lc_policy_set_charge(&c->pol, ch);
}

/* Time to the next action of act(), ms; -1: none. */
static int64_t act_due(const struct lc_client *c)
{
    if (c->quiet_slot || !c->bus)
        return -1;
    if (!c->pol.want)
        return c->held || c->stale ? c->now : -1;
    if (!c->daemon)
        return -1;
    return c->held ? c->last_renew + LC_RENEW_MS : c->next_try;
}

static int on_soc(sd_bus_message *m, void *ud, sd_bus_error *ret)
{
    struct lc_client *c = ud;
    const sd_bus_error *e = sd_bus_message_get_error(m);
    double soc = NAN;

    (void)ret;
    c->get_slot = sd_bus_slot_unref(c->get_slot);
    if (e) {
        if (!c->told_absent)
            say("daemon not available (%s), no quiet lease, radio "
                "operation continues", e->name ? e->name : "?");
        c->told_absent = true;
        c->daemon = false;
        c->held = false;     /* a lease does not outlive the daemon */
        c->stale = false;
        return 0;
    }
    if (sd_bus_message_read(m, "v", "d", &soc) < 0)
        soc = NAN;
    if (!c->daemon && c->told_absent) {
        say("daemon %s is back, SoC %.1f %%", BUS_NAME, soc);
        c->next_try = c->now;
    }
    c->told_absent = false;
    c->daemon = true;
    c->soc = soc;
    lc_policy_update(&c->pol, soc);
    act(c);
    return 0;
}

static void try_open(struct lc_client *c)
{
    int r;

    if (c->bus)
        return;
    r = sd_bus_open_system(&c->bus);
    if (r < 0) {
        c->bus = NULL;
        if (!c->told_bus)
            say("no system bus (%s), no quiet lease, radio operation continues",
                strerror(-r));
        c->told_bus = true;
        return;
    }
    c->told_bus = false;
}

struct lc_client *lc_open(const struct lc_policy *policy, int64_t now_ms)
{
    struct lc_client *c;

    if (policy->mode == LC_OFF)
        return NULL;
    c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    c->pol = *policy;
    c->soc = NAN;
    c->now = now_ms;
    c->next_check = now_ms;   /* first check at once */
    try_open(c);
    return c;
}

void lc_poll_fds(struct lc_client *c, int64_t now_ms, int *fd, short *events,
                 int *timeout_ms)
{
    int64_t t;
    uint64_t usec = UINT64_MAX;

    *fd = -1;
    *events = 0;
    *timeout_ms = -1;
    if (!c)
        return;
    t = c->next_check - now_ms;
    {
        int64_t due = act_due(c);

        if (due >= 0 && due - now_ms < t)
            t = due - now_ms;
    }
    if (c->bus) {
        int ev = sd_bus_get_events(c->bus);

        if (ev >= 0) {
            *fd = sd_bus_get_fd(c->bus);
            *events = (short)ev;
        }
        if (sd_bus_get_timeout(c->bus, &usec) >= 0 && usec != UINT64_MAX) {
            /* absolute CLOCK_MONOTONIC in µs, the same clock as now_ms */
            int64_t bt = (int64_t)(usec / 1000) - now_ms;

            if (bt < t)
                t = bt;
        }
    }
    *timeout_ms = t < 0 ? 0 : t > 60000 ? 60000 : (int)t;
}

void lc_process(struct lc_client *c, int64_t now_ms)
{
    int r = 0;

    if (!c)
        return;
    c->now = now_ms;
    if (c->bus) {
        while ((r = sd_bus_process(c->bus, NULL)) > 0)
            ;
        if (r < 0) {
            say("system bus lost (%s)", strerror(-r));
            drop_bus(c);
        }
    }
    act(c);
    if (now_ms < c->next_check)
        return;
    c->next_check = now_ms + LC_CHECK_MS;
    update_charge(c);
    act(c);
    try_open(c);
    if (!c->bus || c->get_slot)
        return;
    if (sd_bus_call_method_async(c->bus, &c->get_slot, BUS_NAME, BUS_PATH,
                                 "org.freedesktop.DBus.Properties", "Get",
                                 on_soc, c, "ss", BUS_IFACE,
                                 "StateOfChargePercent") < 0)
        c->get_slot = NULL;
}

void lc_set_active(struct lc_client *c, bool active, int64_t now_ms)
{
    if (!c)
        return;
    c->now = now_ms;
    if (c->pol.active != active)
        say("radio %s", active ? "active: high impedance requested" :
            "idle: no quiet lease, charging allowed");
    lc_policy_set_active(&c->pol, active);
    update_charge(c);
}

void lc_set_session(struct lc_client *c, bool session)
{
    if (!c)
        return;
    c->session = session;
    update_charge(c);
}

void lc_set_link_conf(struct lc_client *c, const char *path)
{
    if (!c)
        return;
    c->link_conf = path;
    update_charge(c);
}

void lc_describe(const struct lc_client *c, char *buf, size_t cap)
{
    const char *st;

    if (!c) {
        snprintf(buf, cap, "charger=off mode=off");
        return;
    }
    st = !c->daemon ? "none" : c->held ? "quiet" : "noisy";
    if (isnan(c->soc))
        snprintf(buf, cap, "charger=%s soc=nan mode=%s active=%d charge=%d",
                 st, lc_mode_name(c->pol.mode), c->pol.active,
                 c->pol.charge);
    else
        snprintf(buf, cap, "charger=%s soc=%.1f mode=%s active=%d "
                 "charge=%d", st, c->soc, lc_mode_name(c->pol.mode),
                 c->pol.active, c->pol.charge);
}

void lc_close(struct lc_client *c)
{
    if (!c)
        return;
    if (c->bus && (c->held || c->stale)) {
        /* The daemon also ends the lease when the bus name goes, this
         * only makes it explicit. Short wait, the helper is exiting. */
        sd_bus_message *m = NULL;

        if (sd_bus_message_new_method_call(c->bus, &m, BUS_NAME, BUS_PATH,
                                           BUS_IFACE, "Release") >= 0)
            sd_bus_call(c->bus, m, 250000, NULL, NULL);
        sd_bus_message_unref(m);
    }
    drop_bus(c);
    free(c);
}

#else /* no libsystemd */

/* Without libsystemd there is no daemon to ask, so no lease is ever held.
 * The policy (radio active, link.conf charge, test session) is still kept
 * and reported in the same form as with the daemon, so that fart-linht-ctl
 * behaves the same and a later build with libsystemd changes nothing else. */
struct lc_client {
    struct lc_policy pol;
    bool session;
    const char *link_conf;
};

static void say(const char *msg)
{
    fprintf(stderr, "fart-linht-ctl: charger: %s\n", msg);
}

static void update_charge(struct lc_client *c)
{
    bool ch = !c->session && read_link_conf(c->link_conf);

    if (ch != c->pol.charge)
        say(ch ? "link.conf charge = yes: charging allowed, no quiet "
            "lease" : "link.conf charge = no or a test session: high "
            "impedance requested while the radio is in use");
    lc_policy_set_charge(&c->pol, ch);
}

struct lc_client *lc_open(const struct lc_policy *policy, int64_t now_ms)
{
    static struct lc_client none;

    (void)now_ms;
    if (policy->mode == LC_OFF)
        return NULL;
    say("built without libsystemd, no quiet lease");
    memset(&none, 0, sizeof(none));
    none.pol = *policy;
    return &none;
}

void lc_poll_fds(struct lc_client *c, int64_t now_ms, int *fd, short *events,
                 int *timeout_ms)
{
    (void)c;
    (void)now_ms;
    *fd = -1;
    *events = 0;
    *timeout_ms = -1;
}

void lc_process(struct lc_client *c, int64_t now_ms)
{
    (void)c;
    (void)now_ms;
}

void lc_set_active(struct lc_client *c, bool active, int64_t now_ms)
{
    (void)now_ms;
    if (!c)
        return;
    if (c->pol.active != active)
        say(active ? "radio active: high impedance requested" :
            "radio idle: no quiet lease, charging allowed");
    lc_policy_set_active(&c->pol, active);
    update_charge(c);
}

void lc_set_session(struct lc_client *c, bool session)
{
    if (!c)
        return;
    c->session = session;
    update_charge(c);
}

void lc_set_link_conf(struct lc_client *c, const char *path)
{
    if (!c)
        return;
    c->link_conf = path;
    update_charge(c);
}

void lc_describe(const struct lc_client *c, char *buf, size_t cap)
{
    if (!c)
        snprintf(buf, cap, "charger=off mode=off");
    else
        snprintf(buf, cap, "charger=none soc=nan mode=%s active=%d charge=%d",
                 lc_mode_name(c->pol.mode), c->pol.active, c->pol.charge);
}

void lc_close(struct lc_client *c)
{
    (void)c;
}

#endif
