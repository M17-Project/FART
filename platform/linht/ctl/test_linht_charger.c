/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Tests of the quiet lease client of fart-linht-ctl (linht_charger.c).
 *
 * The policy part always runs. With libsystemd the client also runs
 * against a fake linht-chargerd on a private dbus-daemon (the test sets
 * DBUS_SYSTEM_BUS_ADDRESS, which sd_bus_open_system() honours). Without
 * dbus-daemon that part is skipped. The clock of the client is the test's
 * own, so the 15 s and 60 s timers take no real time.
 */
#define _GNU_SOURCE
#include "linht_charger.h"

#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;

#define CHECK(c)                                                          \
    do {                                                                  \
        if (!(c)) {                                                       \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__,        \
                    __LINE__, #c);                                        \
            fails++;                                                      \
        }                                                                 \
    } while (0)

static void test_policy(void)
{
    struct lc_policy p;
    enum lc_mode m;

    CHECK(lc_mode_parse("auto", &m) == 0 && m == LC_AUTO);
    CHECK(lc_mode_parse("on", &m) == 0 && m == LC_ON);
    CHECK(lc_mode_parse("off", &m) == 0 && m == LC_OFF);
    CHECK(lc_mode_parse("yes", &m) != 0);

    /* Idle radio: no lease at any state of charge. */
    lc_policy_init(&p, LC_AUTO, 50, 70);
    CHECK(!p.active);
    CHECK(!lc_policy_update(&p, 90));
    CHECK(!lc_policy_update(&p, 100));
    /* Active: lease. Idle again: release. */
    CHECK(lc_policy_set_active(&p, true));
    CHECK(lc_policy_update(&p, 90));
    CHECK(!lc_policy_set_active(&p, false));
    CHECK(!lc_policy_update(&p, 90));
    CHECK(lc_policy_set_active(&p, true));

    /* NaN SoC at the start: no lease, also when active. */
    lc_policy_init(&p, LC_AUTO, 50, 70);
    CHECK(!lc_policy_set_active(&p, true));
    CHECK(!lc_policy_update(&p, NAN));
    CHECK(lc_policy_update(&p, 50));         /* at the limit: lease */
    CHECK(lc_policy_update(&p, NAN));        /* unknown later: keep */
    CHECK(lc_policy_update(&p, 80));
    CHECK(!lc_policy_update(&p, 49.9));      /* below: release */
    CHECK(!lc_policy_update(&p, 60));        /* not yet again */
    CHECK(!lc_policy_update(&p, NAN));       /* unknown: still low */
    CHECK(!lc_policy_update(&p, 69.9));
    CHECK(lc_policy_update(&p, 70));         /* resume */
    CHECK(lc_policy_update(&p, 55));

    /* Active and low SoC: no lease. Tonight's case, 31 %. */
    lc_policy_init(&p, LC_AUTO, 50, 70);
    lc_policy_set_active(&p, true);
    CHECK(!lc_policy_update(&p, 31));
    CHECK(!lc_policy_update(&p, 45));        /* low at start: wait for 70 */
    CHECK(!lc_policy_update(&p, 60));
    CHECK(lc_policy_update(&p, 71));

    /* The low latch follows the battery while idle. */
    lc_policy_init(&p, LC_AUTO, 50, 70);
    CHECK(!lc_policy_update(&p, 80));
    CHECK(!lc_policy_update(&p, 40));        /* idle, low */
    CHECK(!lc_policy_update(&p, 60));
    CHECK(!lc_policy_set_active(&p, true));  /* active, still low */
    CHECK(!lc_policy_set_active(&p, false));
    CHECK(!lc_policy_update(&p, 75));        /* idle, resumed */
    CHECK(lc_policy_set_active(&p, true));   /* active: lease at once */

    lc_policy_init(&p, LC_AUTO, 60, 30);     /* resume below take: = take */
    CHECK(p.resume_soc == 60);

    /* on: the state of charge does not count, the use of the radio does */
    lc_policy_init(&p, LC_ON, 50, 70);
    CHECK(!lc_policy_update(&p, 5));
    CHECK(lc_policy_set_active(&p, true));
    CHECK(lc_policy_update(&p, 5));
    CHECK(lc_policy_update(&p, NAN));
    CHECK(!lc_policy_set_active(&p, false));
    /* Charger: charge of the link: no lease while active, back when the
     * choice ends (as for a test session) */
    lc_policy_init(&p, LC_AUTO, 50, 70);
    lc_policy_update(&p, 90);
    CHECK(lc_policy_set_active(&p, true));
    CHECK(!lc_policy_set_charge(&p, true));
    CHECK(!lc_policy_update(&p, 90));
    CHECK(lc_policy_set_charge(&p, false));
    lc_policy_init(&p, LC_ON, 50, 70);
    lc_policy_set_charge(&p, true);
    CHECK(!lc_policy_set_active(&p, true));

    CHECK(!lc_link_conf_charge(NULL));
    CHECK(!lc_link_conf_charge(""));
    CHECK(!lc_link_conf_charge("charge = no\n"));
    CHECK(lc_link_conf_charge("charge = yes\n"));
    CHECK(lc_link_conf_charge("ui_link = no\n  charge=yes   # SET\n"));
    CHECK(lc_link_conf_charge("charge = On"));
    CHECK(!lc_link_conf_charge("# charge = yes\ncharge = no\n"));
    CHECK(!lc_link_conf_charge("charger = yes\n"));
    CHECK(!lc_link_conf_charge("charge = yes\ncharge = no\n"));

    lc_policy_init(&p, LC_OFF, 50, 70);
    CHECK(!lc_policy_set_active(&p, true));
    CHECK(!lc_policy_update(&p, 90));
    CHECK(lc_open(&p, 0) == NULL);
}

#ifdef FART_LINHT_CHARGER_DBUS
#include <systemd/sd-bus.h>

#define BUS_NAME "org.m17project.linht.Charger1"
#define BUS_PATH "/org/m17project/linht/Charger1"

static double soc = 60;
static unsigned quiet_calls, release_calls, refused;
static sd_bus *srv;

static int m_quiet(sd_bus_message *m, void *ud, sd_bus_error *e)
{
    uint32_t s = 0;

    (void)ud;
    sd_bus_message_read(m, "u", &s);
    if (soc < 25) {
        refused++;
        return sd_bus_error_set(e, BUS_NAME ".Error.LowBattery",
                                "battery low");
    }
    quiet_calls++;
    return sd_bus_reply_method_return(m, "u", s > 300 ? 300 : s);
}

static int m_release(sd_bus_message *m, void *ud, sd_bus_error *e)
{
    (void)ud;
    (void)e;
    release_calls++;
    return sd_bus_reply_method_return(m, "");
}

static int p_soc(sd_bus *b, const char *path, const char *iface,
                 const char *prop, sd_bus_message *reply, void *ud,
                 sd_bus_error *e)
{
    (void)b; (void)path; (void)iface; (void)prop; (void)ud; (void)e;
    return sd_bus_message_append(reply, "d", soc);
}

static const sd_bus_vtable vt[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("Quiet", "u", "u", m_quiet, 0),
    SD_BUS_METHOD("Release", "", "", m_release, 0),
    SD_BUS_PROPERTY("StateOfChargePercent", "d", p_soc, 0, 0),
    SD_BUS_VTABLE_END
};

/* Let both ends exchange their messages, the client clock stands. */
static void pump(struct lc_client *c, int64_t now)
{
    for (int i = 0; i < 100; i++) {
        while (sd_bus_process(srv, NULL) > 0)
            ;
        lc_process(c, now);
        usleep(1000);
    }
}

static int has_q(struct lc_client *c, const char *s)
{
    char d[96];

    lc_describe(c, d, sizeof(d));
    return strstr(d, s) != NULL;
}

static int has(struct lc_client *c, const char *s)
{
    char d[96];

    if (has_q(c, s))
        return 1;
    lc_describe(c, d, sizeof(d));
    fprintf(stderr, "describe: \"%s\", expected \"%s\"\n", d, s);
    return 0;
}

/* pump(), then go on until the state that the next checks expect is
 * there, for at most 5 s. A method call goes through dbus-daemon, a
 * process of its own, so on a busy host its answer can take longer than
 * the 100 ms of pump(). Checks that nothing happens use pump() alone. */
#define PUMP_UNTIL(c, now, cond) do { \
        pump(c, now); \
        for (int i_ = 0; i_ < 5000 && !(cond); i_++) { \
            while (sd_bus_process(srv, NULL) > 0) \
                ; \
            lc_process(c, now); \
            usleep(1000); \
        } \
    } while (0)

static pid_t start_bus(char *addr, size_t cap)
{
    int fd[2];
    pid_t pid;
    ssize_t n;

    if (access("/usr/bin/dbus-daemon", X_OK) != 0 &&
        access("/bin/dbus-daemon", X_OK) != 0)
        return -1;
    if (pipe(fd) != 0)
        return -1;
    pid = fork();
    if (pid == 0) {
        char a[32];

        close(fd[0]);
        snprintf(a, sizeof(a), "--print-address=%d", fd[1]);
        execlp("dbus-daemon", "dbus-daemon", "--session", "--nofork",
               "--nosyslog", a, (char *)NULL);
        _exit(127);
    }
    close(fd[1]);
    n = read(fd[0], addr, cap - 1);
    close(fd[0]);
    if (n <= 0) {
        kill(pid, SIGTERM);
        waitpid(pid, NULL, 0);
        return -1;
    }
    addr[n] = '\0';
    addr[strcspn(addr, "\n")] = '\0';
    return pid;
}

static int test_client(void)
{
    char addr[512];
    struct lc_policy p;
    struct lc_client *c;
    sd_bus_slot *slot = NULL;
    pid_t bus = start_bus(addr, sizeof(addr));
    int64_t t = 1000000;

    if (bus < 0) {
        fprintf(stderr, "no dbus-daemon: client test skipped\n");
        return 0;
    }
    setenv("DBUS_SYSTEM_BUS_ADDRESS", addr, 1);

    /* No daemon on the bus yet: none, and nothing breaks. */
    lc_policy_init(&p, LC_AUTO, 50, 70);
    c = lc_open(&p, t);
    CHECK(c != NULL);
    for (int i = 0; i < 100; i++) {
        lc_process(c, t);
        usleep(1000);
    }
    CHECK(has(c, "charger=none"));

    CHECK(sd_bus_open_system(&srv) >= 0);
    CHECK(sd_bus_add_object_vtable(srv, &slot, BUS_PATH, BUS_NAME, vt,
                                   NULL) >= 0);
    CHECK(sd_bus_request_name(srv, BUS_NAME, 0) >= 0);

    t += LC_CHECK_MS;                         /* the daemon is found */
    PUMP_UNTIL(c, t, (quiet_calls == 0) && (has_q(c, "charger=noisy soc=60.0 mode=auto active=0")));
    CHECK(quiet_calls == 0);                  /* idle: no lease */
    CHECK(has(c, "charger=noisy soc=60.0 mode=auto active=0"));
    t += LC_CHECK_MS;
    pump(c, t);
    CHECK(quiet_calls == 0);

    lc_set_active(c, true, t);                /* the radio in use */
    PUMP_UNTIL(c, t, (quiet_calls == 1) && (has_q(c, "charger=quiet soc=60.0 mode=auto active=1")));
    CHECK(quiet_calls == 1);
    CHECK(has(c, "charger=quiet soc=60.0 mode=auto active=1"));

    lc_set_active(c, false, t);               /* idle: release at once */
    PUMP_UNTIL(c, t, (release_calls == 1) && (has_q(c, "charger=noisy soc=60.0 mode=auto active=0")));
    CHECK(release_calls == 1);
    CHECK(has(c, "charger=noisy soc=60.0 mode=auto active=0"));
    t += LC_RENEW_MS;                         /* no renewal when idle */
    PUMP_UNTIL(c, t, (quiet_calls == 1) && (release_calls == 1));
    CHECK(quiet_calls == 1);
    CHECK(release_calls == 1);

    lc_set_active(c, true, t);
    PUMP_UNTIL(c, t, (quiet_calls == 2) && (has_q(c, "charger=quiet")));
    CHECK(quiet_calls == 2);
    CHECK(has(c, "charger=quiet"));
    quiet_calls = 1;
    release_calls = 0;

    t += LC_CHECK_MS;                         /* no renewal yet */
    PUMP_UNTIL(c, t, (quiet_calls == 1));
    CHECK(quiet_calls == 1);
    t += LC_RENEW_MS;                         /* renewal */
    PUMP_UNTIL(c, t, (quiet_calls == 2));
    CHECK(quiet_calls == 2);

    soc = 45;                                 /* below 50: release */
    t += LC_CHECK_MS;
    PUMP_UNTIL(c, t, (release_calls == 1) && (has_q(c, "charger=noisy soc=45.0")));
    CHECK(release_calls == 1);
    CHECK(has(c, "charger=noisy soc=45.0"));

    soc = 60;                                 /* 60 is not enough */
    t += LC_CHECK_MS;
    PUMP_UNTIL(c, t, (quiet_calls == 2) && (has_q(c, "charger=noisy")));
    CHECK(quiet_calls == 2);
    CHECK(has(c, "charger=noisy"));

    soc = 70;                                 /* again at 70 */
    t += LC_CHECK_MS;
    PUMP_UNTIL(c, t, (quiet_calls == 3) && (has_q(c, "charger=quiet")));
    CHECK(quiet_calls == 3);
    CHECK(has(c, "charger=quiet"));

    /* The daemon goes away: none, no error, lease counted as lost. */
    CHECK(sd_bus_release_name(srv, BUS_NAME) >= 0);
    t += LC_CHECK_MS;
    PUMP_UNTIL(c, t, (has_q(c, "charger=none")));
    CHECK(has(c, "charger=none"));
    /* and comes back: the lease is taken again at once. */
    CHECK(sd_bus_request_name(srv, BUS_NAME, 0) >= 0);
    t += LC_CHECK_MS;
    PUMP_UNTIL(c, t, (quiet_calls == 4) && (has_q(c, "charger=quiet")));
    CHECK(quiet_calls == 4);
    CHECK(has(c, "charger=quiet"));
    /* lc_close() sends Release with a 250 ms wait. The server of this
     * test runs in the same thread and cannot answer, so the call times
     * out here. The real daemon also ends the lease when the bus name of
     * the helper goes (LinHT-utils chargerd test T5). */
    lc_close(c);

    /* Charger: charge in link.conf: no lease for the link, a lease for a
     * test session; a change of the file counts at the next check. */
    {
        char path[] = "/tmp/fart-test-link-XXXXXX";
        int fd = mkstemp(path);
        FILE *f = fdopen(fd, "w");
        unsigned q0;

        fputs("charge = yes\n", f);
        fclose(f);
        soc = 80;
        lc_policy_init(&p, LC_AUTO, 50, 70);
        c = lc_open(&p, t);
        lc_set_link_conf(c, path);
        pump(c, t);                           /* SoC known */
        q0 = quiet_calls;
        lc_set_active(c, true, t);            /* the link */
        PUMP_UNTIL(c, t, (quiet_calls == q0) && (has_q(c, "charger=noisy soc=80.0 mode=auto active=1 charge=1")));
        CHECK(quiet_calls == q0);
        CHECK(has(c, "charger=noisy soc=80.0 mode=auto active=1 charge=1"));
        lc_set_session(c, true);              /* a test session */
        lc_set_active(c, true, t);
        PUMP_UNTIL(c, t, (quiet_calls == q0 + 1) && (has_q(c, "charger=quiet soc=80.0 mode=auto active=1 charge=0")));
        CHECK(quiet_calls == q0 + 1);
        CHECK(has(c, "charger=quiet soc=80.0 mode=auto active=1 charge=0"));
        lc_set_session(c, false);             /* the link again */
        release_calls = 0;
        PUMP_UNTIL(c, t, (release_calls == 1));
        CHECK(release_calls == 1);
        f = fopen(path, "w");                 /* SET: Charger quiet */
        fputs("charge = no\n", f);
        fclose(f);
        t += LC_CHECK_MS;
        PUMP_UNTIL(c, t, (quiet_calls == q0 + 2) && (has_q(c, "charger=quiet soc=80.0 mode=auto active=1 charge=0")));
        CHECK(quiet_calls == q0 + 2);
        CHECK(has(c, "charger=quiet soc=80.0 mode=auto active=1 charge=0"));
        f = fopen(path, "w");                 /* SET: Charger charge */
        fputs("charge = yes\n", f);
        fclose(f);
        t += LC_CHECK_MS;
        PUMP_UNTIL(c, t, (release_calls == 2) && (has_q(c, "charger=noisy")));
        CHECK(release_calls == 2);
        CHECK(has(c, "charger=noisy"));
        lc_close(c);
        unlink(path);
    }

    /* Mode on with a low battery: the daemon refuses, the client runs on
     * and asks again at the next check. */
    soc = 10;
    lc_policy_init(&p, LC_ON, 50, 70);
    c = lc_open(&p, t);
    lc_set_active(c, true, t);
    PUMP_UNTIL(c, t, (refused == 1) && (has_q(c, "charger=noisy soc=10.0 mode=on active=1")));
    CHECK(refused == 1);
    CHECK(has(c, "charger=noisy soc=10.0 mode=on active=1"));
    pump(c, t);                               /* no retry at once */
    CHECK(refused == 1);
    t += LC_CHECK_MS;
    PUMP_UNTIL(c, t, (refused == 2));
    CHECK(refused == 2);
    soc = 30;
    t += LC_CHECK_MS;
    PUMP_UNTIL(c, t, (has_q(c, "charger=quiet")));
    CHECK(has(c, "charger=quiet"));

    /* A renewal refused (the daemon keeps the old lease until it runs
     * out): idle then sends Release all the same. */
    release_calls = 0;
    soc = 10;
    t += LC_RENEW_MS;
    PUMP_UNTIL(c, t, (refused == 3) && (has_q(c, "charger=noisy")));
    CHECK(refused == 3);
    CHECK(has(c, "charger=noisy"));
    lc_set_active(c, false, t);
    PUMP_UNTIL(c, t, (release_calls == 1));
    CHECK(release_calls == 1);
    t += LC_RENEW_MS;
    pump(c, t);
    CHECK(release_calls == 1);                /* once */
    CHECK(refused == 3);                      /* idle: no new try */
    lc_close(c);

    sd_bus_slot_unref(slot);
    sd_bus_flush_close_unref(srv);
    kill(bus, SIGTERM);
    waitpid(bus, NULL, 0);
    return 0;
}
#endif

int main(void)
{
    test_policy();
#ifdef FART_LINHT_CHARGER_DBUS
    test_client();
#endif
    if (fails)
        fprintf(stderr, "%d checks failed\n", fails);
    else
        printf("linht_charger: all checks passed\n");
    return fails ? 1 : 0;
}
