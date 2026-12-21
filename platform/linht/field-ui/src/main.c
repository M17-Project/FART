/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fart-field-ui: keypad UI for FART on the LinHT 160x128 display.
 *
 * One process, one poll() loop. It sleeps on the keypad, the ping pipe
 * and a timer, polls fartd over the control socket once per second,
 * reads the field logger status file every 2 s, and redraws only
 * when the frame differs from the one on the screen (ui.c). It never
 * touches the radio hardware.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <getopt.h>
#include <math.h>
#include <poll.h>
#include <raylib.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/timex.h>
#include <sys/wait.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "app.h"
#include "backlight.h"
#include "ctlc.h"
#include "fieldlog.h"
#include "input.h"
#include "led.h"
#include "json.h"
#include "model.h"
#include "pinger.h"
#include "sysbus.h"
#include "radio.h"
#include "tone.h"
#include "ui.h"

#define REPLY_MAX 65536
/* linux/input.h codes of the side button and the PTT (raylib has its
 * own KEY_ names). */
#define KEY_O_CODE 24
#define KEY_P_CODE 25

struct opts {
    const char *socket;
    const char *status;
    const char *session;
    const char *fallback;
    const char *input;
    const char *iface;
    const char *ping_cmd;
    const char *keys;          /* scripted keys, comma separated */
    const char *screenshot;    /* save after the scripted keys, then exit */
    const char *shot_dir;      /* SIGUSR1 saves a screenshot here */
    const char *pa_start;      /* PA test: start command, %s = dry|real */
    const char *pa_stop;       /* PA test: stop command */
    const char *pa_dir;        /* PA test: status.json, confirm, stop */
    const char *ft_start;      /* field test: start command, %s = quick|full */
    const char *ft_stop;       /* field test: stop command */
    const char *ft_dir;        /* field test: status.json, results.txt,
                                * antenna, stop */
    const char *ft_conf;       /* field test configuration (pa_allow) */
    const char *radio_ini;     /* settings of the SET screen (fartd.ini
                                * includes it) */
    const char *fartd_ini;     /* fartd.ini: the radio keys of its rate */
    const char *ui_conf;       /* volume, tone, search offsets, peer */
    const char *link_conf;     /* link mode configuration (fart-link) */
    const char *link_on_cmd;   /* start the link mode */
    const char *link_off_cmd;  /* stop it */
    const char *charger_cmd;   /* apply the Charger key to a running
                                  link mode (fart-link charger) */
    const char *link_status;   /* its status file */
    const char *link_state;    /* the link of this UI is on (runtime) */
    const char *restart_cmd;   /* restart fartd (new profile) */
    const char *role_ini;      /* the role of SET (fartd.ini includes it) */
    const char *m33_shm;       /* the shared region of linht-m33 */
    const char *m33_fw;        /* the firmware of linht-m33 */
    const char *role_cmd;      /* apply a new role.ini: the USB network
                                * of the role, then the restart of fartd */
    const char *keygen_cmd;    /* fart-keygen (SET, Station key) */
    const char *exit_cmd;      /* ESC on a tab runs it and ends the UI */
    const char *fartd_err_cmd; /* last error of fartd (one line) */
    const char *cpu_temp;      /* thermal zone of the CPU (millidegrees) */
    const char *proc_stat;     /* CPU load per core */
    const char *net_dir;       /* /sys/class/net: bytes of the radio */
    double restart_s;          /* fartd must be back within this time */
    bool no_led;
    const char *backlight;     /* PWM class directory, "auto", "" */
    const char *rtc_mark;      /* rtc1-hctosys set the clock at boot */
    const char *uptime;        /* /proc/uptime, "" = none */
    const char *loadavg;       /* /proc/loadavg, "" = none */
    const char *version_file;  /* VERSION of the installation */
    const char *player;        /* tone player, %s = ALSA device */
    double band_lo, band_hi;   /* transmit band, Hz */
    double guard_ms;           /* keys ignored this long after a burst */
    bool no_tone;
    double key_delay;
    int side_ping_count;
    bool desktop;
};

struct ctx {
    struct opts o;
    struct fu_ctl ctl;
    struct fu_app app;
    struct fu_station st;
    struct fu_field field;
    struct fu_cpu cpu;
    struct fu_pinger pinger;
    struct fu_side side;
    struct fu_side ptt;
    struct fu_backlight bl;
    bool fartd_ok;
    unsigned long set_pid;     /* status.pid of the fartd that got the
                                * transmitter, HELLO and level of the UI */
    bool leaving;              /* FA_EXIT: the next pass ends the UI */
    int hello_set;             /* HELLO interval set in fartd: 0 default,
                                * -1 unknown */
    bool aim_tx;               /* TX switched on for aiming (link off) */
    int tx_refused;            /* enforce: refused tx commands in a row */
    double tx_retry_at;        /* enforce: no command before this time */
    bool led_on;               /* green LED now */
    double quiet_next;         /* renew or retry the charger lease */
    bool enter_down;           /* ENTER held (the PA unlock) */
    double enter_t;
    /* probe ping of the link: the peer answers us */
    struct fu_pinger probe;
    struct fu_ping probe_ping;
    /* guarded restart of fartd after a settings change */
    struct {
        int phase;             /* 0 none, 1 new settings, 2 restored */
        double t0;
        unsigned want;         /* profile that fartd must report */
        unsigned long old_pid; /* status.pid before the restart command:
                                * the old fartd answers for a while */
        bool had_old;          /* the file existed before */
        char path[200];        /* the file that the change wrote */
        char old[16384];       /* its text before */
        char want_call[20];    /* callsign that fartd must report, "" */
        char want_auth[20];    /* auth.mode that fartd must report, "" */
        char want_role[8];     /* status.role that fartd must report, "" */
        char want_backend[16]; /* status.backend that fartd must report, "" */
        const char *cmd;       /* the restart command (o.restart_cmd, or
                                * o.role_cmd for role.ini) */
        char old_fp[24];       /* a new key: fartd must report another
                                * fingerprint than this one, "" */
        char key_path[200];    /* a new key: the failure puts KEY.old
                                * back, "" = no key change */
        char what[24];
        char err[48];
    } rg;
    bool tx_now;
    unsigned long long last_bursts;
    double next_poll, next_status, next_perf_log, next_pa, next_ft;
    char busy_last[12];        /* busy state of the last channel_busy */
    /* the link waits for the first verdict of the busy detector after a
     * wake of the receiver (link_on_ask()): until listen_until, 0 = no */
    double listen_t0, listen_until, next_listen;
    bool pa_stop_sent;         /* the hold stop was sent for this test */
    bool ft_stop_sent;
    /* SET screen, aiming */
    double next_fast;          /* faster polls while aiming or searching */
    int pa_level;              /* PA level chosen in this session, -1 */
    struct fu_tone_cfg tone;
    char tone_state[300];
    const char *log_where;
    char version[40];          /* version= of VERSION, "" = unknown */
    char reply[REPLY_MAX];
};

static volatile sig_atomic_t running = 1;
static volatile sig_atomic_t shot_request;

static void on_signal(int s)
{
    if (s == SIGUSR1)
        shot_request = 1;
    else
        running = 0;
}

static double mono(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + 1e-9 * (double)t.tv_nsec;
}

/* ------------------------------------------------------------ events */

static void ev_begin_src(struct fu_event *e, const char *src,
                         const char *type)
{
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    fu_event_begin(e, src, type, t.tv_sec, t.tv_nsec / 1000000);
}

static void ev_begin(struct fu_event *e, const char *type)
{
    ev_begin_src(e, "ui", type);
}

static void ev_target(struct fu_event *e, const struct fu_neighbour *n)
{
    char a[8];
    snprintf(a, sizeof(a), "0x%04x", n->addr);
    fu_event_str(e, "target", n->callsign);
    fu_event_str(e, "target_addr", a);
    if (n->ipv4[0])
        fu_event_str(e, "target_ipv4", n->ipv4);
}

static void ev_send(struct ctx *c, struct fu_event *e)
{
    fu_event_end(e);
    if (fu_event_write(e, c->o.session, c->o.fallback, &c->log_where) < 0)
        fprintf(stderr, "fart-field-ui: cannot write event: %s", e->buf);
}

/* ------------------------------------------------------------- fartd */

static bool fartd_cmd(struct ctx *c, const char *cmd)
{
    int n = fu_ctl_cmd(&c->ctl, cmd, c->reply, sizeof(c->reply), 500);
    return n > 0 && !strncmp(c->reply, "ok\n", 3);
}

static void poll_fartd(struct ctx *c, double now)
{
    if (fu_ctl_cmd(&c->ctl, "all", c->reply, sizeof(c->reply), 500) > 0 &&
        fu_model_parse(&c->st, c->reply) == 0) {
        c->tx_now = c->fartd_ok && c->st.phy.bursts_tx != c->last_bursts;
        c->last_bursts = c->st.phy.bursts_tx;
        c->fartd_ok = true;
        c->st.valid = true;
        fu_app_addr_watch(&c->app, &c->st, now);
        /* signed links: the known keys and the strangers (a station that
         * the policy refused is only there) */
        if (!c->st.auth_mode[0] ||
            fu_ctl_cmd(&c->ctl, "keys", c->reply, sizeof(c->reply), 500) <= 0 ||
            fu_model_parse_keys(&c->st, c->reply) != 0) {
            c->st.n_sx = 0;
            c->st.n_keys = 0;
            c->st.keys_valid = false;
        }
    } else {
        c->fartd_ok = false;
        c->st.valid = false;
        c->tx_now = false;
    }
}

/* ----------------------------------------------------- SET, link mode */

static size_t read_small(const char *path, char *buf, size_t len);
static void ft_read(struct ctx *c);
static int spawn(const char *cmd);
static bool set_power(struct ctx *c, int idx, bool overlay, double now);
static void ping_start(struct ctx *c, const struct fu_neighbour *n, int count,
                       bool side, double now);

/* Write a whole file: a temporary file next to it, then rename. */
static int write_file_atomic(const char *path, const char *text)
{
    char tmp[320];
    FILE *f;
    int ok;

    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    f = fopen(tmp, "w");
    if (!f)
        return -1;
    ok = fputs(text, f) >= 0;
    ok = (fflush(f) == 0) && ok;
    ok = (fsync(fileno(f)) == 0) && ok;
    ok = (fclose(f) == 0) && ok;
    if (!ok || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static void uiconf_save(struct ctx *c)
{
    char b[512];

    fu_uiconf_text(&c->app.uc, b, sizeof(b));
    if (write_file_atomic(c->o.ui_conf, b) != 0)
        fprintf(stderr, "fart-field-ui: cannot write %s\n", c->o.ui_conf);
}

/* The keys of the link mode that SET changes (ui_link, charge). */
static void linkconf_save(struct ctx *c, double now)
{
    static char in[8192], t1[8400], t2[8400];
    struct fu_event e;
    int rc = -1;

    read_small(c->o.link_conf, in, sizeof(in));
    if (fu_conf_set(in, "ui_link", c->app.lc.ui_link ? "yes" : "no", t1,
                    sizeof(t1)) == 0 &&
        fu_conf_set(t1, "charge", c->app.lc.charge ? "yes" : "no", t2,
                    sizeof(t2)) == 0)
        rc = write_file_atomic(c->o.link_conf, t2);
    ev_begin(&e, "linkconf_save");
    fu_event_bool(&e, "ui_link", c->app.lc.ui_link);
    fu_event_bool(&e, "charge", c->app.lc.charge);
    fu_event_bool(&e, "ok", rc == 0);
    ev_send(c, &e);
    if (rc != 0)
        fu_app_toast(&c->app, "cannot write link.conf", now);
}

/*
 * The laptop network (fart-link.target) follows the link AND Laptop net,
 * in any order (fu_net_step). Returns the command run.
 */
static enum fu_net_cmd net_apply(struct ctx *c, double now)
{
    enum fu_net_cmd cmd = fu_net_step(&c->app, now);
    struct fu_event e;

    if (cmd == FU_NET_KEEP)
        return cmd;
    spawn(cmd == FU_NET_START ? c->o.link_on_cmd : c->o.link_off_cmd);
    ev_begin(&e, cmd == FU_NET_START ? "net_on" : "net_off");
    fu_event_bool(&e, "link", c->app.link.on);
    fu_event_bool(&e, "ui_link", c->app.lc.ui_link);
    fu_event_bool(&e, "up", c->app.link_line[0] != '\0');
    ev_send(c, &e);
    return cmd;
}

/*
 * Store the radio settings of fartd now, with the changes of the caller,
 * in the file that fartd.ini includes. The TX level is not in it: fartd
 * keeps the level chosen last itself ([txpower] index = last,
 * level_file), within what its configuration allows at the start. For a
 * profile of another sample rate than fartd.ini the file also gets the
 * radio keys of that rate (fu_radio_rate_keys()).
 */
static int radio_save_all(struct ctx *c, double center, double corr,
                          unsigned profile, int pa_allow, const char *backend)
{
    static char ini[16384];
    struct fu_radio r;
    char b[2048];
    struct fu_event e;
    int rc;

    fu_radio_init(&r);
    if (read_small(c->o.radio_ini, b, sizeof(b)))
        fu_radio_ini_parse(&r, b);
    r.center_hz = center;
    r.corr_hz = corr;
    if (profile)
        r.profile = profile;
    if (pa_allow >= 0)
        r.pa_allow = pa_allow;
    if (backend)
        snprintf(r.backend, sizeof(r.backend), "%s", backend);
    read_small(c->o.fartd_ini, ini, sizeof(ini));
    if (r.profile &&
        fu_radio_rate_keys(&r, fu_profile_rate(c->app.prof, c->app.nprof,
                                               r.profile), ini) != 0) {
        fu_app_toast(&c->app, "ctl_cmd has no --rate", mono());
        return -1;
    }
    fu_radio_ini_text(&r, b, sizeof(b));
    rc = write_file_atomic(c->o.radio_ini, b);
    ev_begin(&e, "radio_save");
    fu_event_num(&e, "center_hz", r.center_hz, 0);
    fu_event_num(&e, "freq_corr_hz", r.corr_hz, 0);
    fu_event_int(&e, "profile", r.profile);
    if (r.pa_allow >= 0)
        fu_event_bool(&e, "pa_allow", r.pa_allow);
    if (r.backend[0])
        fu_event_str(&e, "backend", r.backend);
    if (r.rate_set)
        fu_event_int(&e, "radio_rate", r.radio_rate);
    fu_event_bool(&e, "ok", rc == 0);
    ev_send(c, &e);
    if (rc != 0)
        fu_app_toast(&c->app, "cannot save settings", mono());
    return rc;
}

static int radio_save_pa(struct ctx *c, double center, double corr,
                         unsigned profile, int pa_allow)
{
    return radio_save_all(c, center, corr, profile, pa_allow, NULL);
}

static int radio_save(struct ctx *c, double center, double corr,
                      unsigned profile)
{
    return radio_save_all(c, center, corr, profile, -1, NULL);
}

/* pa_allow of fartd now ("txpower"), into app.fartd_pa. */
static void fartd_pa_read(struct ctx *c)
{
    struct fu_levels l;

    if (fu_ctl_cmd(&c->ctl, "txpower", c->reply, sizeof(c->reply), 500) > 0 &&
        fu_levels_parse(&l, c->reply) == 0)
        c->app.fartd_pa = l.pa_allow;
}

static void load_profiles(struct ctx *c)
{
    if (fu_ctl_cmd(&c->ctl, "profiles", c->reply, sizeof(c->reply), 500) > 0)
        c->app.nprof = fu_profiles_parse(c->app.prof, FU_PROFILES_MAX,
                                         c->reply);
}

static void busy(struct ctx *c, const char *what, double now, double s)
{
    snprintf(c->app.busy, sizeof(c->app.busy), "%s", what);
    c->app.busy_until = now + s;
}

static void ev_radio_how(struct ctx *c, const char *what, double value,
                         bool ok, const char *err, const char *how)
{
    struct fu_event e;

    ev_begin(&e, "radio_set");
    fu_event_str(&e, "what", what);
    fu_event_num(&e, "value", value, 0);
    fu_event_bool(&e, "ok", ok);
    if (how)
        fu_event_str(&e, "how", how);
    if (err && err[0])
        fu_event_str(&e, "error", err);
    ev_send(c, &e);
}

static void ev_radio(struct ctx *c, const char *what, double value,
                     bool ok, const char *err)
{
    ev_radio_how(c, what, value, ok, err, NULL);
}

/* The text of an "error: ..." reply, at most n characters. */
static const char *reply_err(const char *reply, char *buf, size_t n)
{
    const char *p = strncmp(reply, "error: ", 7) ? reply : reply + 7;

    snprintf(buf, n, "%.*s", (int)strcspn(p, "\n"), p);
    return buf;
}

static void fartd_restart_cmd(struct ctx *c, unsigned profile, const char *why)
{
    struct fu_event e;

    c->rg.old_pid = c->st.pid;
    ev_begin(&e, "fartd_restart");
    fu_event_str(&e, "cmd", c->rg.cmd);
    fu_event_int(&e, "profile", profile);
    fu_event_str(&e, "why", why);
    fu_event_int(&e, "pid", (long long)c->rg.old_pid);
    ev_send(c, &e);
    if (system(c->rg.cmd) != 0)
        fu_app_toast(&c->app, "restart failed", mono());
}

/*
 * fartd restarts with the new radio.ini, which the caller wrote; old is
 * the text before (had_old false: there was no file). fartd is back when
 * another fartd than the one before the restart command answers
 * (status.pid), with the profile. When it is not back within o.restart_s,
 * restart_service() puts the old file back, restarts fartd again and
 * shows the error. cmd restarts fartd, both times.
 */
static void restart_guarded_by(struct ctx *c, const char *cmd,
                               const char *path, const char *old,
                               bool had_old, unsigned profile,
                               const char *what, double now)
{
    snprintf(c->rg.path, sizeof(c->rg.path), "%s", path);
    c->rg.cmd = cmd;
    c->rg.want_call[0] = '\0';
    c->rg.want_auth[0] = '\0';
    c->rg.want_role[0] = '\0';
    c->rg.want_backend[0] = '\0';
    c->rg.old_fp[0] = '\0';
    c->rg.key_path[0] = '\0';
    c->rg.phase = 1;
    c->rg.t0 = now;
    c->rg.want = profile;
    c->rg.had_old = had_old;
    snprintf(c->rg.old, sizeof(c->rg.old), "%s", old);
    snprintf(c->rg.what, sizeof(c->rg.what), "%s", what);
    c->rg.err[0] = '\0';
    busy(c, "fartd restarts", now, c->o.restart_s + 30);
    fartd_restart_cmd(c, profile, what);
}

static void restart_guarded(struct ctx *c, const char *path, const char *old,
                            bool had_old, unsigned profile, const char *what,
                            double now)
{
    restart_guarded_by(c, c->o.restart_cmd, path, old, had_old, profile, what,
                       now);
}

/* One line of the journal of fartd: why it did not start. */
static void fartd_error(struct ctx *c, char *out, size_t len)
{
    FILE *p = popen(c->o.fartd_err_cmd, "r");
    char line[256] = "";

    snprintf(out, len, "no answer");
    if (!p)
        return;
    while (fgets(line, sizeof(line), p))
        if (line[0] && line[0] != '\n')
            snprintf(out, len, "%.*s", (int)strcspn(line, "\n"), line);
    pclose(p);
}

static void key_restore(const char *path);
static void role_load(struct ctx *c);

static void restart_service(struct ctx *c, double now)
{
    struct fu_event e;

    if (!c->rg.phase)
        return;
    /* The old fartd goes on answering after the restart command while it
     * exits (about 3 s on a LinHT), with the old settings, and
     * the poll may never see the socket closed: only another fartd is
     * back. The transmitter, HELLO and level of the new one are set by
     * fartd_new(). */
    if (c->fartd_ok && c->st.pid != c->rg.old_pid &&
        (c->rg.phase == 2 ||
         (c->st.profile == c->rg.want &&
          (!c->rg.want_call[0] || !strcmp(c->st.callsign, c->rg.want_call)) &&
          (!c->rg.want_auth[0] || !strcmp(c->st.auth_mode, c->rg.want_auth)) &&
          (!c->rg.want_role[0] || !strcmp(c->st.role, c->rg.want_role)) &&
          (!c->rg.want_backend[0] || !strcmp(c->st.backend, c->rg.want_backend)) &&
          (!c->rg.old_fp[0] || strcmp(c->st.auth_fp, c->rg.old_fp))))) {
        bool restored = c->rg.phase == 2;

        c->rg.phase = 0;
        c->app.busy[0] = '\0';
        ev_begin(&e, restored ? "settings_restored" : "fartd_back");
        fu_event_str(&e, "what", c->rg.what);
        fu_event_int(&e, "profile", c->st.profile);
        if (restored)
            fu_event_str(&e, "error", c->rg.err);
        ev_send(c, &e);
        if (restored) {
            char t[24];

            snprintf(t, sizeof(t), "%.8s FAILED", c->rg.what);
            fu_app_overlay(&c->app, t, "RESTORED", c->rg.err, true, now);
            c->app.overlay_until = now + 6.0;
        } else
            fu_app_toast(&c->app, TextFormat("fartd is back, P%u",
                                             c->st.profile), now);
        return;
    }
    if (now - c->rg.t0 < c->o.restart_s)
        return;
    if (c->rg.phase == 1) {
        /* fartd did not come up with the new settings: the old ones */
        fartd_error(c, c->rg.err, sizeof(c->rg.err));
        if (c->rg.had_old)
            write_file_atomic(c->rg.path, c->rg.old);
        else
            unlink(c->rg.path);
        if (c->rg.key_path[0])
            key_restore(c->rg.key_path);
        if (!strcmp(c->rg.path, c->o.role_ini))
            role_load(c);
        ev_begin(&e, "settings_failed");
        fu_event_str(&e, "what", c->rg.what);
        fu_event_int(&e, "profile", c->rg.want);
        fu_event_str(&e, "error", c->rg.err);
        ev_send(c, &e);
        {
            char t[24];

            snprintf(t, sizeof(t), "%.8s FAILED", c->rg.what);
            fu_app_overlay(&c->app, t, "RESTORING", c->rg.err, true, now);
            c->app.overlay_until = now + 6.0;
        }
        c->rg.phase = 2;
        c->rg.t0 = now;
        busy(c, "fartd restores", now, c->o.restart_s + 30);
        fartd_restart_cmd(c, 0, "restore");
        return;
    }
    /* the old settings do not start either */
    c->rg.phase = 0;
    c->app.busy[0] = '\0';
    fartd_error(c, c->rg.err, sizeof(c->rg.err));
    ev_begin(&e, "fartd_down");
    fu_event_str(&e, "error", c->rg.err);
    ev_send(c, &e);
    fu_app_overlay(&c->app, "FARTD", "DOWN", c->rg.err, true, now);
    c->app.overlay_until = now + 10.0;
}

/* Change of the radio.ini that needs a new fartd (profile, or a fartd
 * without "freq"): the old file for the guard, the new one, the restart. */
static void radio_change_restart(struct ctx *c, double center, double corr,
                                 unsigned profile, const char *what,
                                 double now)
{
    static char old[4096];
    bool had = read_small(c->o.radio_ini, old, sizeof(old)) > 0 ||
               access(c->o.radio_ini, F_OK) == 0;

    if (radio_save(c, center, corr, profile) == 0)
        restart_guarded(c, c->o.radio_ini, old, had, profile, what, now);
}

/*
 * A new profile. A fartd that changes the profile at run time ("profile
 * N") does it at once, and radio.ini keeps it for the next start; an
 * older fartd restarts with it (guarded).
 */
static void set_profile(struct ctx *c, unsigned profile, double now)
{
    char cmd[32], err[48];
    int n;

    snprintf(cmd, sizeof(cmd), "profile %u", profile);
    n = fu_ctl_cmd(&c->ctl, cmd, c->reply, sizeof(c->reply), 3000);
    if (n > 0 && !strncmp(c->reply, "ok\n", 3)) {
        ev_radio_how(c, "profile", profile, true, NULL, "live");
        radio_save(c, c->st.rf_center_hz, c->st.freq_corr_hz, profile);
        /* the waterfall stays where it looks */
        fu_wfa_profile_changed(&c->app.wf);
        load_profiles(c);
        /* at once: the next key of the side menu goes on from here */
        poll_fartd(c, now);
        fu_app_toast(&c->app, TextFormat("profile %u", profile), now);
        return;
    }
    if (n > 0 && !strstr(c->reply, "unknown command")) {
        reply_err(c->reply, err, sizeof(err));
        ev_radio(c, "profile", profile, false, err);
        fu_app_toast(&c->app, err, now);
        return;
    }
    ev_radio_how(c, "profile", profile, true, NULL, "restart");
    radio_change_restart(c, c->st.rf_center_hz, c->st.freq_corr_hz, profile,
                         "profile", now);
}

/*
 * Another radio backend (SET, Backend): [radio] backend in radio.ini, then
 * the guarded restart, in which fart-mode radio-owner gives SAI1 to the
 * new backend. A profile that the backend cannot run (linht-m33 runs the
 * profiles 1 to 6) becomes the highest one it runs, and an overlay says
 * so, because fartd on linht-m33 would not start with a 110 kHz profile.
 */
static void set_backend(struct ctx *c, enum fu_backend b, double now)
{
    static char old[4096];
    unsigned p = fu_backend_profile(&c->app, &c->st, b);
    bool had = read_small(c->o.radio_ini, old, sizeof(old)) > 0 ||
               access(c->o.radio_ini, F_OK) == 0;
    struct fu_event e;

    ev_begin(&e, "backend_set");
    fu_event_str(&e, "backend", fu_backend_name[b]);
    fu_event_str(&e, "old", c->st.backend);
    fu_event_int(&e, "profile", p);
    fu_event_int(&e, "old_profile", c->st.profile);
    ev_send(c, &e);
    if (!p)
        return;
    if (radio_save_all(c, c->st.rf_center_hz, c->st.freq_corr_hz, p, -1,
                       fu_backend_name[b]) != 0)
        return;
    restart_guarded(c, c->o.radio_ini, old, had, p, "backend", now);
    snprintf(c->rg.want_backend, sizeof(c->rg.want_backend), "%s",
             fu_backend_name[b]);
    if (p != c->st.profile) {
        char sub[32];

        snprintf(sub, sizeof(sub), "P%u not on %s: P%u", c->st.profile,
                 fu_backend_short(fu_backend_name[b]), p);
        fu_app_overlay(&c->app, "BACKEND", fu_backend_short(fu_backend_name[b]),
                       sub, false, now);
        c->app.overlay_until = now + 6.0;
    }
}

/* Carrier and correction now (fartd "freq"), stored on success. An old
 * fartd without the command restarts with the stored values. */
static bool set_freq(struct ctx *c, double center, double corr, double now)
{
    char cmd[64], err[40];
    int n;

    snprintf(cmd, sizeof(cmd), "freq %.0f %.0f", center, corr);
    n = fu_ctl_cmd(&c->ctl, cmd, c->reply, sizeof(c->reply), 1500);
    if (n > 0 && !strncmp(c->reply, "ok\n", 3)) {
        c->st.rf_center_hz = center;
        c->st.freq_corr_hz = corr;
        radio_save(c, center, corr, c->st.profile);
        return true;
    }
    if (n > 0 && strstr(c->reply, "unknown command")) {
        radio_change_restart(c, center, corr, c->st.profile, "freq", now);
        return true;
    }
    reply_err(n > 0 ? c->reply : "no answer", err, sizeof(err));
    ev_radio(c, "freq", center, false, err);
    ev_radio(c, "freq_corr", corr, false, err);
    fu_app_toast(&c->app, err, now);
    return false;
}

static bool set_power(struct ctx *c, int idx, bool overlay, double now)
{
    struct fu_txpower t;
    char cmd[32];
    int n;

    snprintf(cmd, sizeof(cmd), "txpower %d", idx);
    n = fu_ctl_cmd(&c->ctl, cmd, c->reply, sizeof(c->reply), 3000);
    fu_txpower_parse(&t, n > 0 ? c->reply : "error: no answer from fartd\n");
    ev_radio(c, "txpower", idx, t.ok, t.error);
    if (!t.ok) {
        fu_app_overlay(&c->app, "TX POWER", "REFUSED", t.error, true, now);
        return false;
    }
    /* fartd stores the level for its next start (index = last) */
    c->pa_level = t.pa == 1 ? idx : -1;
    if (overlay)
        fu_app_overlay(&c->app, "TX POWER", t.name,
                       t.pa == 1 ? "PA on" : "PA off", false, now);
    return true;
}

/* ----------------------------------------------------------- callsign */

/*
 * The callsign of the station: [station] callsign of fartd.ini, the file
 * that fartd, the field test and the logger read (not radio.ini: the
 * field test does not follow its include). Only that line changes. fartd
 * takes it at its start: a guarded restart, which puts the old fartd.ini
 * back when fartd does not come up with the new callsign.
 */
static void set_callsign(struct ctx *c, const char *call, double now)
{
    static char old[16384], text[16600];
    struct fu_event e;
    int rc = -1;

    if (read_small(c->o.fartd_ini, old, sizeof(old)) &&
        fu_ini_set(old, "station", "callsign", call, text, sizeof(text)) == 0)
        rc = write_file_atomic(c->o.fartd_ini, text);
    ev_begin(&e, "callsign_set");
    fu_event_str(&e, "old", c->st.callsign);
    fu_event_str(&e, "new", call);
    fu_event_bool(&e, "ok", rc == 0);
    ev_send(c, &e);
    if (rc != 0) {
        fu_app_toast(&c->app, "cannot write fartd.ini", now);
        return;
    }
    restart_guarded(c, c->o.fartd_ini, old, true, c->st.profile, "callsign",
                    now);
    snprintf(c->rg.want_call, sizeof(c->rg.want_call), "%.19s", call);
}

/* ------------------------------------------------------- signed links */

/*
 * Signed links of SET: [auth] mode of fartd.ini (the installer puts the
 * key there, the template has it). fartd takes it at its start: a guarded
 * restart, which puts the old fartd.ini back when fartd does not come up
 * with the new mode.
 */
static void set_auth(struct ctx *c, int mode, double now)
{
    static char old[16384], text[16600];
    struct fu_event e;
    int rc = -1;

    if (mode < 0 || mode >= FU_AUTH_MODES)
        return;
    if (read_small(c->o.fartd_ini, old, sizeof(old)) &&
        fu_ini_set(old, "auth", "mode", fu_auth_mode[mode], text,
                   sizeof(text)) == 0)
        rc = write_file_atomic(c->o.fartd_ini, text);
    ev_begin(&e, "auth_mode_set");
    fu_event_str(&e, "old", c->st.auth_mode);
    fu_event_str(&e, "new", fu_auth_mode[mode]);
    fu_event_bool(&e, "ok", rc == 0);
    ev_send(c, &e);
    if (rc != 0) {
        fu_app_toast(&c->app, "no [auth] mode in fartd.ini", now);
        return;
    }
    restart_guarded(c, c->o.fartd_ini, old, true, c->st.profile, "signing",
                    now);
    snprintf(c->rg.want_auth, sizeof(c->rg.want_auth), "%s",
             fu_auth_mode[mode]);
}

/* ---------------------------------------------------------------- role */

/* The directory of role.ini: the includes of the installer are there. */
static void role_dir(const struct ctx *c, char *dir, size_t len)
{
    snprintf(dir, len, "%s", c->o.role_ini);
    if (strrchr(dir, '/'))
        *strrchr(dir, '/') = '\0';
    else
        snprintf(dir, len, ".");
}

/*
 * role.ini into app.rc (no file: a peer), and the pool of a hotspot from
 * the include of the installer ([hotspot] ipv4_pool of role-hotspot.ini,
 * for STA).
 */
static void role_load(struct ctx *c)
{
    static char b[8192];
    char dir[200], path[240];

    fu_roleconf_init(&c->app.rc);
    if (read_small(c->o.role_ini, b, sizeof(b)))
        fu_roleconf_parse(&c->app.rc, b);
    c->app.pool[0] = '\0';
    role_dir(c, dir, sizeof(dir));
    snprintf(path, sizeof(path), "%s/role-hotspot.ini", dir);
    if (read_small(path, b, sizeof(b)))
        fu_ini_get(b, "hotspot", "ipv4_pool", c->app.pool, sizeof(c->app.pool));
}

/* role.ini of rc. Returns 0, or -1 with a toast. */
static int role_write(struct ctx *c, const struct fu_roleconf *rc, double now)
{
    char dir[200], text[1024];
    int rc_w = -1;

    role_dir(c, dir, sizeof(dir));
    if (fu_roleconf_text(rc, dir, c->st.callsign[0] ? c->st.callsign : "FART",
                         text, sizeof(text)) == 0)
        rc_w = write_file_atomic(c->o.role_ini, text);
    if (rc_w != 0)
        fu_app_toast(&c->app, "cannot write role.ini", now);
    return rc_w;
}

/*
 * A new role or a setting of the role (SET): role.ini, then the role
 * command (fart-mode role-apply) sets up the USB network of the role and
 * restarts fartd, guarded: when fartd does not come back with the role
 * within o.restart_s, the old role.ini comes back and the command runs
 * again.
 */
static void role_apply(struct ctx *c, const struct fu_roleconf *rc,
                       const char *what, double now)
{
    static char old[8192];
    bool had = read_small(c->o.role_ini, old, sizeof(old)) > 0 ||
               access(c->o.role_ini, F_OK) == 0;
    struct fu_event e;
    int rc_w = role_write(c, rc, now);

    ev_begin(&e, "role_set");
    fu_event_str(&e, "what", what);
    fu_event_str(&e, "old", fu_role_name[c->app.rc.role]);
    fu_event_str(&e, "new", fu_role_name[rc->role]);
    fu_event_bool(&e, "open", rc->open);
    fu_event_str(&e, "beacon", fu_beacon_name[rc->beacon]);
    fu_event_str(&e, "uplink", fu_uplink_text[rc->uplink]);
    fu_event_bool(&e, "ok", rc_w == 0);
    ev_send(c, &e);
    if (rc_w != 0)
        return;
    c->app.rc = *rc;
    restart_guarded_by(c, c->o.role_cmd, c->o.role_ini, old, had,
                       c->st.profile, what, now);
    snprintf(c->rg.want_role, sizeof(c->rg.want_role), "%s",
             fu_role_name[rc->role]);
}

/*
 * The network of a client (SET, Network; PEER view, Join): fartd takes it
 * at once ("network NAME"), and role.ini keeps it for the next start.
 */
static void network_set(struct ctx *c, const char *name, double now)
{
    struct fu_roleconf rc = c->app.rc;
    char cmd[64], err[40] = "";
    struct fu_event e;
    int n;

    snprintf(rc.network, sizeof(rc.network), "%s", name);
    snprintf(cmd, sizeof(cmd), "network %s", name);
    n = fu_ctl_cmd(&c->ctl, cmd, c->reply, sizeof(c->reply), 1000);
    if (n <= 0)
        snprintf(err, sizeof(err), "no answer of fartd");
    else if (strncmp(c->reply, "ok\n", 3))
        reply_err(c->reply, err, sizeof(err));
    else
        fu_model_parse(&c->st, c->reply);
    if (!err[0] && role_write(c, &rc, now) == 0)
        c->app.rc = rc;
    ev_begin(&e, "network_set");
    fu_event_str(&e, "network", name);
    fu_event_bool(&e, "ok", !err[0]);
    if (err[0])
        fu_event_str(&e, "error", err);
    ev_send(c, &e);
    fu_app_toast(&c->app, err[0] ? err : TextFormat("network %.18s", name), now);
}

/* KEY.old (and KEY.old.pub) back to KEY: the new key did not start. */
static void key_restore(const char *path)
{
    char old[220], pub[220], oldpub[230];

    snprintf(old, sizeof(old), "%s.old", path);
    snprintf(pub, sizeof(pub), "%s.pub", path);
    snprintf(oldpub, sizeof(oldpub), "%s.old.pub", path);
    if (access(old, F_OK) != 0)
        return;
    rename(old, path);
    rename(oldpub, pub);
}

/*
 * A new key pair of this station (SET, Station key, New key): the secret
 * key of [auth] key moves to KEY.old (its public line to KEY.old.pub),
 * fart-keygen makes the new pair with the callsign, fartd restarts with it.
 * The secret key never leaves the unit. When fart-keygen fails or fartd
 * does not come up with a new fingerprint, the old key comes back.
 */
static void new_key(struct ctx *c, double now)
{
    static char ini[16384];
    char path[200], old[220], pub[220], oldpub[230], cmd[600];
    struct fu_event e;
    bool had;
    int rc;

    if (!read_small(c->o.fartd_ini, ini, sizeof(ini)) ||
        !fu_ini_get(ini, "auth", "key", path, sizeof(path)) || !path[0]) {
        fu_app_toast(&c->app, "no [auth] key in fartd.ini", now);
        return;
    }
    if (!fu_callsign_ok(c->st.callsign)) {
        fu_app_toast(&c->app, "set a callsign first", now);
        return;
    }
    snprintf(old, sizeof(old), "%s.old", path);
    snprintf(pub, sizeof(pub), "%s.pub", path);
    snprintf(oldpub, sizeof(oldpub), "%s.old.pub", path);
    had = access(path, F_OK) == 0;
    if (had && (rename(path, old) != 0 ||
                (access(pub, F_OK) == 0 && rename(pub, oldpub) != 0))) {
        key_restore(path);
        fu_app_toast(&c->app, "cannot keep the old key", now);
        return;
    }
    snprintf(cmd, sizeof(cmd), "%s -c '%s' -o '%s' >/dev/null 2>&1",
             c->o.keygen_cmd, c->st.callsign, path);
    rc = system(cmd);
    ev_begin(&e, "key_new");
    fu_event_str(&e, "old_fp", c->st.auth_fp);
    fu_event_bool(&e, "old_kept", had);
    fu_event_bool(&e, "ok", rc == 0);
    ev_send(c, &e);
    if (rc != 0) {
        unlink(path);
        unlink(pub);
        key_restore(path);
        fu_app_toast(&c->app, "fart-keygen failed", now);
        return;
    }
    restart_guarded(c, c->o.fartd_ini, ini, true, c->st.profile, "new key",
                    now);
    snprintf(c->rg.old_fp, sizeof(c->rg.old_fp), "%s",
             c->st.auth_fp[0] ? c->st.auth_fp : "-");
    if (had)
        snprintf(c->rg.key_path, sizeof(c->rg.key_path), "%s", path);
}

/*
 * Confirm, deny, forget or replace the key of a station (PEER view):
 * "trust", "deny", "forget", "replace" of the control socket. fartd edits
 * its known-keys file and takes it at once. Its reply is the "keys" table.
 */
static void key_action(struct ctx *c, const struct fu_action *a, double now)
{
    static const char *const ev_name[] = { "key_trust", "key_deny",
                                           "key_forget", "key_replace" };
    static const char *const done[] = { "key confirmed", "key denied",
                                        "key forgotten", "key replaced" };
    char cmd[96], err[32] = "";
    struct fu_event e;
    int n;

    if (a->value < KA_TRUST || a->value > KA_REPLACE)
        return;
    fu_key_cmd((enum fu_key_act)a->value, &a->target, cmd, sizeof(cmd));
    n = fu_ctl_cmd(&c->ctl, cmd, c->reply, sizeof(c->reply), 1000);
    if (n <= 0)
        snprintf(err, sizeof(err), "no answer of fartd");
    else if (fu_model_parse_keys(&c->st, c->reply) != 0)
        reply_err(c->reply, err, sizeof(err));
    ev_begin(&e, ev_name[a->value]);
    ev_target(&e, &a->target);
    fu_event_str(&e, "fp", a->target.fp);
    fu_event_str(&e, "role", a->target.role);
    fu_event_bool(&e, "ok", !err[0]);
    if (err[0])
        fu_event_str(&e, "error", err);
    ev_send(c, &e);
    poll_fartd(c, now);
    fu_app_refresh(&c->app, &c->st);
    fu_app_toast(&c->app, err[0] ? err : done[a->value], now);
}

/* ------------------------------------------------------- node address */

/*
 * The node address of the station (SET, Address). fartd takes it at
 * once ("address auto | new | N" of the control socket: no restart, the
 * link stays up), and [station] address of fartd.ini gets "auto" or the
 * number for the next start. A new random address stays automatic:
 * fartd keeps it in its address_file.
 */
static void set_addr(struct ctx *c, int value, double now)
{
    static char old[16384], text[16600];
    char cmd[32], ini[16], sub[24];
    struct fu_event e;
    unsigned was = c->st.addr;
    const char *err = NULL;
    int n;

    if (value == FU_ADDR_AUTO) {
        snprintf(cmd, sizeof(cmd), "address auto");
        snprintf(ini, sizeof(ini), "auto");
    } else if (value == FU_ADDR_NEW) {
        snprintf(cmd, sizeof(cmd), "address new");
        snprintf(ini, sizeof(ini), "auto");
    } else {
        snprintf(cmd, sizeof(cmd), "address 0x%04x", (unsigned)value);
        snprintf(ini, sizeof(ini), "0x%04x", (unsigned)value);
    }
    n = fu_ctl_cmd(&c->ctl, cmd, c->reply, sizeof(c->reply), 500);
    if (n <= 0)
        err = "no answer of fartd";
    else if (!strncmp(c->reply, "error", 5))
        /* "0x.... is the address of CALL": a station has it */
        err = strstr(c->reply, "is the address of") ? "a station has it"
                                                    : "fartd refused it";
    if (!err && read_small(c->o.fartd_ini, old, sizeof(old)) &&
        fu_ini_set(old, "station", "address", ini, text, sizeof(text)) == 0 &&
        write_file_atomic(c->o.fartd_ini, text) != 0)
        fu_app_toast(&c->app, "cannot write fartd.ini", now);
    c->app.addr_by_ui = true;
    poll_fartd(c, now);
    ev_begin(&e, "address_set");
    fu_event_str(&e, "request", ini);
    fu_event_int(&e, "old", (int)was);
    fu_event_int(&e, "new", (int)c->st.addr);
    fu_event_bool(&e, "ok", !err);
    ev_send(c, &e);
    if (err) {
        fu_app_overlay(&c->app, "ADDRESS", "REFUSED", err, true, now);
        return;
    }
    snprintf(c->app.addr_text, sizeof(c->app.addr_text), "0x%04X", c->st.addr);
    snprintf(sub, sizeof(sub), "= %u %s", c->st.addr,
             !strcmp(c->st.addr_mode, "fixed") ? "fixed" : "auto");
    fu_app_overlay(&c->app, "ADDRESS", c->app.addr_text, sub, false, now);
}

/* ------------------------------------------------------------ PA lock */

static int ft_conf_pa(const char *path);

/*
 * The PA lock of SET: pa_allow of the field test (field-test.conf) and of
 * fartd (radio.ini, [txpower] pa_allow). fartd takes pa_allow only at its
 * start (it passes --pa-allow to the helper), so it restarts when its
 * value must change. Unlocking does not make a PA level usable by
 * itself: fartd still needs CAL = yes of the level and the drive limit,
 * and SET asks for the antenna (answered here already).
 */
static void pa_lock_set(struct ctx *c, bool unlock, double now)
{
    static char in[8192], out[8400], old[4096];
    struct fu_event e;
    bool had, ok_ft = false;
    int rc;

    if (read_small(c->o.ft_conf, in, sizeof(in)) &&
        fu_conf_set(in, "pa_allow", unlock ? "yes" : "no", out,
                    sizeof(out)) == 0)
        ok_ft = write_file_atomic(c->o.ft_conf, out) == 0;
    c->app.ft_pa_conf = ft_conf_pa(c->o.ft_conf);
    had = read_small(c->o.radio_ini, old, sizeof(old)) > 0 ||
          access(c->o.radio_ini, F_OK) == 0;
    rc = radio_save_pa(c, c->st.rf_center_hz, c->st.freq_corr_hz,
                       c->st.profile, unlock);
    if (!unlock) {
        c->app.pa_confirmed = false;
        c->pa_level = -1;
    }
    ev_begin(&e, unlock ? "pa_unlock" : "pa_lock");
    fu_event_bool(&e, "field_test_conf", ok_ft);
    fu_event_bool(&e, "radio_ini", rc == 0);
    fu_event_int(&e, "fartd_pa_before", c->app.fartd_pa);
    if (unlock)
        fu_event_str(&e, "antenna", "yes");
    ev_send(c, &e);
    if (!ok_ft || rc != 0)
        fu_app_toast(&c->app, "cannot write PA lock", now);
    if (rc == 0 && c->fartd_ok && c->app.fartd_pa != (int)unlock) {
        /* fartd takes it at its start */
        restart_guarded(c, c->o.radio_ini, old, had, c->st.profile,
                        unlock ? "PA unlock" : "PA lock", now);
    } else {
        fu_app_overlay(&c->app, "PA", unlock ? "UNLOCKED" : "LOCKED",
                       unlock ? "antenna confirmed" : "no PA levels",
                       unlock, now);
    }
}

/* ------------------------------------------------- charger quiet lease */

/*
 * While the link is on with Charger = quiet (link.conf charge = no) the
 * UI holds a quiet lease of linht-chargerd itself: the charger in HIZ,
 * no charger noise in the receiver. Independent of the laptop network
 * (fart-link-quiet.service holds one only with the link mode). The lease
 * is 120 s, renewed every 60 s, released at link off; it ends at once
 * when the UI ends (it belongs to the bus connection). A refusal shows
 * the reason of the daemon (QuietBlockedReason) and is retried every
 * 30 s. With Charger = charge no program holds a lease during the link:
 * not the UI, not fart-link-quiet (stopped by "fart-link charger"), not
 * the RF path helper (it reads link.conf); a test session stays quiet.
 */
static void quiet_service(struct ctx *c, double now)
{
    static struct fu_prop p[FU_PROPS_MAX];
    struct fu_app *a = &c->app;
    bool want = a->link.on && !a->lc.charge;
    char err[32] = "";
    struct fu_event e;
    int g, n;

    if (!want) {
        /* Also after a refusal: linht-chargerd refuses a renewal without
         * ending the lease it granted before, Release ends that one. */
        if (a->quiet != 0)
            fu_bus_quiet(0, err, sizeof(err));
        if (a->quiet == 1) {
            ev_begin(&e, "quiet_off");
            ev_send(c, &e);
        }
        a->quiet = 0;
        c->quiet_next = 0;
        return;
    }
    if (now < c->quiet_next)
        return;
    g = fu_bus_quiet(120, err, sizeof(err));
    if (g > 0) {
        if (a->quiet != 1) {
            ev_begin(&e, "quiet_on");
            fu_event_int(&e, "granted_s", g);
            ev_send(c, &e);
        }
        a->quiet = 1;
        a->quiet_why[0] = '\0';
        c->quiet_next = now + 60;
        return;
    }
    /* refused: the reason of the daemon, else the error of the call */
    n = fu_bus_props(FU_SVC_CHARGER, p, FU_PROPS_MAX);
    for (int i = 0; i < n; i++)
        if (!strcmp(p[i].name, "QuietBlockedReason") && p[i].s[0])
            snprintf(err, sizeof(err), "%s", p[i].s);
    if (a->quiet != -1 || strcmp(a->quiet_why, err)) {
        ev_begin(&e, "quiet_refused");
        fu_event_str(&e, "why", err);
        ev_send(c, &e);
        fu_app_toast(a, TextFormat("charger quiet: %.16s", err), now);
    }
    a->quiet = -1;
    snprintf(a->quiet_why, sizeof(a->quiet_why), "%.15s", err);
    c->quiet_next = now + 30;
}

/* ------------------------------------------------------ sounds, link */

/*
 * The sounds (UX.md). The link: three notes, rising for on, falling for
 * off. A ping of the side button: two short notes, rising when the peer
 * answered, falling when it did not. The same falling two-tone comes with
 * the channel busy question at link on.
 */
enum beep { BEEP_LINK_ON, BEEP_LINK_OFF, BEEP_PING_OK, BEEP_PING_LOST,
            BEEP_BUSY };

static void beep(struct ctx *c, enum beep b)
{
    static const double hz[5][3] = { { 660, 880, 1320 }, { 1320, 880, 660 },
                                     { 1320, 1760, 0 }, { 880, 440, 0 },
                                     { 880, 440, 0 } };
    static const int ms[5][3] = { { 110, 110, 180 }, { 110, 110, 180 },
                                  { 90, 120, 0 }, { 90, 150, 0 },
                                  { 90, 150, 0 } };
    int n = hz[b][2] > 0 ? 3 : 2;

    /* volume 0: silence, the player is not even started */
    if (c->o.no_tone || c->app.uc.volume <= 0)
        return;
    if (!fu_tone_running()) {
        fu_tone_set(0, c->app.uc.volume);
        if (fu_tone_start(&c->tone) != 0)
            return;
    }
    fu_tone_beep(hz[b], ms[b], n, c->app.uc.volume);
}

/* The HELLO interval that fartd should have now: fast while aiming, a
 * little faster while the link searches, else the one of fartd.ini. */
static void hello_apply(struct ctx *c)
{
    const struct fu_app *a = &c->app;
    /* a client probes and a hotspot waits for its clients: the HELLO of
     * fartd.ini */
    int want = a->aim ? a->uc.aim_hello_ms :
               a->link.on && a->role == FU_ROLE_PEER &&
               !fu_link_up(a->link.state) ? a->uc.link_hello_ms : 0;
    char cmd[32];

    if (!c->fartd_ok || want == c->hello_set)
        return;
    if (want)
        snprintf(cmd, sizeof(cmd), "hello %d", want);
    else
        snprintf(cmd, sizeof(cmd), "hello default");
    if (fartd_cmd(c, cmd))
        c->hello_set = want;
}

/* A field or PA test owns the radio (its own fartd). The result screen of
 * a test that has ended does not: fartd.service is back then, and its
 * transmitter must follow the link again (else fartd comes back after a
 * field test with TX on and the link off, and the unit does not charge). */
static bool testing(struct ctx *c)
{
    if (c->app.pa_active || c->app.ft_active)
        return fu_test_owns_radio(&c->app);
    ft_read(c);
    return c->app.ft.valid && !fu_ftest_final(&c->app.ft);
}

/* The transmitter follows the link (and aiming): on while the link is on
 * or the operator aims, off otherwise. */
static void link_tx_apply(struct ctx *c, double now)
{
    bool want = c->app.link.on || c->aim_tx;
    struct fu_event e;
    bool ok;

    if (!c->fartd_ok || testing(c))
        return;
    if (want == c->st.tx_enable && (want || !strcmp(c->st.inhibit_reason,
                                                    "operator")))
        return;
    if (!want && !c->st.tx_enable)
        return;
    ok = fartd_cmd(c, want ? "tx on" : "tx off");
    ev_begin(&e, want ? "tx_on" : "tx_off");
    fu_event_str(&e, "by", "link");
    fu_event_bool(&e, "ok", ok);
    ev_send(c, &e);
    poll_fartd(c, now);
}

/*
 * At every poll outside a test: the transmitter of fartd follows the link,
 * also when something else switched it ("fartctl tx on" with the link
 * off, a fartd the UI has not seen start). At most one command per poll.
 * When fartd refuses (the state does not change), the next try waits 2,
 * 4, 8 up to 30 s, and every try is in the event log and on the screen.
 * An inhibit of fartd (idle, temperature) is not the operator switch: the
 * UI leaves it alone.
 */
static void link_tx_enforce(struct ctx *c, double now)
{
    bool want = c->app.link.on || c->aim_tx;
    struct fu_event e;
    bool ok;

    if (!c->fartd_ok || testing(c))
        return;
    if (want ? c->st.tx_enable || strcmp(c->st.inhibit_reason, "operator") :
               !c->st.tx_enable) {
        c->tx_refused = 0;
        c->tx_retry_at = 0;
        return;
    }
    if (now < c->tx_retry_at)
        return;
    ok = fartd_cmd(c, want ? "tx on" : "tx off");
    poll_fartd(c, now);
    ok = ok && c->fartd_ok && c->st.tx_enable == want;
    ev_begin(&e, want ? "tx_on" : "tx_off");
    fu_event_str(&e, "by", "link");
    fu_event_str(&e, "why", "enforce");
    fu_event_bool(&e, "ok", ok);
    fu_event_int(&e, "refused", c->tx_refused);
    ev_send(c, &e);
    if (ok) {
        c->tx_refused = 0;
        c->tx_retry_at = 0;
        fu_app_toast(&c->app, want ? "TX on: link on" : "TX off: link off", now);
        return;
    }
    c->tx_refused++;
    c->tx_retry_at = now + (c->tx_refused >= 4 ? 30.0 :
                            (double)(2 << (c->tx_refused - 1)));
    fu_app_toast(&c->app, want ? "fartd refuses tx on" : "fartd refuses tx off",
                 now);
}

static void link_state_save(struct ctx *c)
{
    char b[32];

    if (c->app.link.on) {
        snprintf(b, sizeof(b), "peer = 0x%04x\n", c->app.uc.peer);
        write_file_atomic(c->o.link_state, b);
    } else {
        unlink(c->o.link_state);
    }
}

static void aim_set(struct ctx *c, bool on, double now);
static void search_set(struct ctx *c, bool on, double now);

/* The busy channel question, with the falling two-tone. */
static void link_busy_question(struct ctx *c, const struct fu_busy *b);

/*
 * Every way to switch the link on reads the busy channel detector first.
 * On a busy channel the question comes (with the falling two-tone), and
 * the link stays off until the operator answers. No answer of fartd, an
 * older fartd without "busy", and a clear or unknown channel let the link
 * go on at once. Returns true when the question is shown.
 */
static bool link_busy_ask(struct ctx *c, double now)
{
    struct fu_busy b;

    (void)now;
    if (!c->fartd_ok ||
        fu_ctl_cmd(&c->ctl, "busy", c->reply, sizeof(c->reply), 500) <= 0 ||
        fu_busy_parse(&b, c->reply) != 0 || strcmp(b.state, "busy"))
        return false;
    link_busy_question(c, &b);
    return true;
}

static void listen_overlay(struct ctx *c, double now)
{
    char sub[24];
    double left = FU_LISTEN_VERDICT_S - (now - c->listen_t0);

    snprintf(sub, sizeof(sub), "busy check %.0f s", left > 1 ? left : 1.0);
    fu_app_overlay(&c->app, "LINK", "LISTENING", sub, false, now);
}

/*
 * The receiver of fartd sleeps while the link is off ([radio] rx_sleep),
 * and after a wake its busy detector has no verdict for about 3 s. Every
 * way to switch the link on then first wakes it ("rx listen") and waits
 * for that verdict with LISTENING on the screen (listen_service()), at
 * most FU_LISTEN_MAX_S; then comes the question of link_busy_ask(). The
 * same wait when fartd is awake but has no verdict yet (just started or
 * retuned). An older fartd without "rx" goes on at once. Returns true
 * when the link waits (listening or the question).
 */
static bool link_on_ask(struct ctx *c, double now)
{
    struct fu_event e;
    char cmd[32];

    if (c->listen_until > 0)
        return true;
    if (c->fartd_ok && c->st.rx_state[0] &&
        (!strcmp(c->st.rx_state, "asleep") ||
         !strcmp(c->st.busy_state, "unknown"))) {
        snprintf(cmd, sizeof(cmd), "rx listen %d",
                 (int)FU_LISTEN_MAX_S + 2);
        if (fartd_cmd(c, cmd)) {
            ev_begin(&e, "link_listen");
            fu_event_str(&e, "rx", c->st.rx_state);
            fu_event_str(&e, "busy", c->st.busy_state);
            ev_send(c, &e);
            c->listen_t0 = now;
            c->listen_until = now + FU_LISTEN_MAX_S;
            c->next_listen = now + FU_LISTEN_POLL_S;
            listen_overlay(c, now);
            return true;
        }
    }
    return link_busy_ask(c, now);
}

static void link_set(struct ctx *c, bool on, double now);

/* While the link waits for the first verdict: "busy" every
 * FU_LISTEN_POLL_S; a verdict (or the time limit) ends the wait with the
 * question or the link. Returns true when the screen changed. */
static bool listen_service(struct ctx *c, double now)
{
    struct fu_busy b;
    struct fu_event e;
    bool got;

    if (c->listen_until <= 0 || now < c->next_listen)
        return false;
    c->next_listen = now + FU_LISTEN_POLL_S;
    if (testing(c)) {
        c->listen_until = 0;
        return true;
    }
    got = c->fartd_ok &&
          fu_ctl_cmd(&c->ctl, "busy", c->reply, sizeof(c->reply), 500) > 0 &&
          fu_busy_parse(&b, c->reply) == 0;
    if (got && !strcmp(b.state, "unknown") && now < c->listen_until) {
        listen_overlay(c, now);
        return true;
    }
    c->listen_until = 0;
    ev_begin(&e, "link_listen_end");
    fu_event_str(&e, "busy", got ? b.state : "no answer");
    fu_event_num(&e, "waited_s", now - c->listen_t0, 1);
    ev_send(c, &e);
    c->app.overlay[0] = '\0';
    if (got && !strcmp(b.state, "busy"))
        link_busy_question(c, &b);
    else
        link_set(c, true, now);
    return true;
}

static void link_busy_question(struct ctx *c, const struct fu_busy *bq)
{
    struct fu_busy b = *bq;
    struct fu_event e;

    fu_app_busy_question(&c->app, &c->st, &b);
    beep(c, BEEP_BUSY);
    ev_begin(&e, "link_busy_question");
    fu_event_str(&e, "cause", b.cause);
    fu_event_num(&e, "share_pct", b.share_pct, 0);
    fu_event_num(&e, "carrier_db", b.carrier_db, 1);
    fu_event_num(&e, "peak_dbfs", b.peak_dbfs, 1);
    fu_event_num(&e, "floor_dbfs", b.floor_dbfs, 1);
    ev_send(c, &e);
}

static void link_set(struct ctx *c, bool on, double now)
{
    struct fu_app *a = &c->app;
    struct fu_event e;

    if (on == a->link.on)
        return;
    if (!on) {
        if (a->search.on)
            search_set(c, false, now);
        if (a->aim)
            aim_set(c, false, now);
    }
    fu_link_set(&a->link, on, now);
    fu_link_update_role(&a->link, a->role, &c->st,
                        a->peer_seen ? &a->peer : NULL, now);
    link_state_save(c);
    link_tx_apply(c, now);
    hello_apply(c);
    ev_begin(&e, on ? "link_on" : "link_off");
    fu_event_int(&e, "peer", a->peer.addr);
    fu_event_bool(&e, "peer_auto", a->peer_auto);
    fu_event_bool(&e, "laptop_net", on ? a->lc.ui_link : a->net_on);
    ev_send(c, &e);
    net_apply(c, now);
    beep(c, on ? BEEP_LINK_ON : BEEP_LINK_OFF);
    fu_app_overlay(a, "LINK", on ? "ON" : "OFF",
                   !on ? "TX off" : a->role == FU_ROLE_CLIENT ? "searching a network" :
                   a->role == FU_ROLE_HOTSPOT ? "waiting for clients" :
                   "searching the peer", false, now);
}

static void probe_line(const char *line, void *arg)
{
    struct ctx *c = arg;
    fu_ping_line(&c->probe_ping, line);
}

/*
 * Link quality of the link peer (linkq.h) after a poll, while the link is
 * on: GOOD, POOR or BUSY. A change goes to the log with the quantities it
 * was made from. It runs before the link state, which takes BUSY from it.
 */
static void lq_service(struct ctx *c, double now)
{
    struct fu_app *a = &c->app;
    const struct fu_lq_metrics *m = &a->lq.m;
    enum fu_lq_class old = a->lq.shown;
    struct fu_event e;

    if (fu_app_link_quality(a, &c->st, c->fartd_ok, now) &&
        a->lq.shown != FU_LQ_NONE) {
        ev_begin(&e, "link_quality");
        fu_event_str(&e, "from", fu_lq_name(old));
        fu_event_str(&e, "to", fu_lq_name(a->lq.shown));
        fu_event_str(&e, "why", fu_lq_why_name(a->lq.why));
        fu_event_num(&e, "snr_db", m->snr_db, 1);
        fu_event_num(&e, "snr_min_db", m->snr_min_db, 1);
        fu_event_num(&e, "own", m->own, 3);
        fu_event_num(&e, "chan", m->chan, 3);
        fu_event_num(&e, "use", m->use, 3);
        fu_event_num(&e, "acc", m->acc, 3);
        fu_event_num(&e, "access_ms", m->access_ms, 1);
        fu_event_num(&e, "backlog", m->backlog, 3);
        fu_event_num(&e, "queue", m->queue, 0);
        fu_event_num(&e, "mac_delay_ms", m->delay_ms, 0);
        fu_event_num(&e, "retry", m->retry, 3);
        fu_event_num(&e, "rtt_ms", m->rtt_ms, 0);
        fu_event_bool(&e, "probe_lost", m->probe_lost);
        fu_event_num(&e, "rtt_exp_ms", m->rtt_exp_ms, 0);
        fu_event_bool(&e, "delivered", m->delivered);
        ev_send(c, &e);
    }
}

/* A probe or a ping of the operator to the link peer ended. */
static void lq_answer(struct ctx *c, const struct fu_ping *p, double now)
{
    fu_lq_probe(&c->app.lq, p->recv > 0, p->recv ? p->sum_ms / p->recv : NAN,
                now);
}

/* After a poll: the link state, the probe ping and the HELLO interval. */
static void link_service(struct ctx *c, double now)
{
    struct fu_app *a = &c->app;
    enum fu_link_state old;
    struct fu_event e;

    lq_service(c, now);
    old = a->link.state;

    /* without fartd nothing is heard (the table is the old one) */
    if (fu_link_update_role(&a->link, a->role, &c->st,
                            c->fartd_ok && a->peer_seen ? &a->peer : NULL,
                            now)) {
        ev_begin(&e, "link_state");
        fu_event_str(&e, "from", fu_link_name(old));
        fu_event_str(&e, "to", fu_link_name(a->link.state));
        if (a->peer_seen) {
            fu_event_num(&e, "rssi_dbfs", a->peer.rssi_db, 1);
            fu_event_num(&e, "snr_db", a->peer.snr_db, 1);
        }
        ev_send(c, &e);
        hello_apply(c);
    }
    if (fu_link_probe_due(&a->link, now) && c->probe.pid == 0 &&
        a->peer.ipv4[0] && c->fartd_ok && c->st.tx_enable) {
        a->link.t_probe = now;
        memset(&c->probe_ping, 0, sizeof(c->probe_ping));
        c->probe_ping.count = 1;
        if (fu_pinger_start(&c->probe, c->o.ping_cmd, c->o.iface,
                            a->peer.ipv4, 1) < 0)
            fu_link_answer(&a->link, false, now);
    }
}

static void probe_service(struct ctx *c, double now)
{
    if (c->probe.pid == 0 && c->probe.fd < 0)
        return;
    if (fu_pinger_read(&c->probe, probe_line, c) == 0) {
        fu_link_answer(&c->app.link, c->probe_ping.recv > 0, now);
        lq_answer(c, &c->probe_ping, now);
    }
}

/*
 * Status of the station. The battery comes from linht-chargerd and the
 * GNSS from linht-gnssd, both over the system D-Bus, never from the field
 * logger; a service that is not there shows "--". The logger file gives
 * only the session; the CPU temperature comes from the thermal zone.
 */
static void field_read(struct ctx *c)
{
    static struct fu_prop p[FU_PROPS_MAX];
    struct fu_field *f = &c->field;
    char b[32];

    fu_field_read(f, c->o.status);
    f->has_vbat = f->has_ibat = f->has_soc = false;
    f->charging[0] = '\0';
    f->has_gnss_fix = f->has_sats = false;
    fu_field_charger_props(f, p, fu_bus_props(FU_SVC_CHARGER, p,
                                              FU_PROPS_MAX));
    fu_field_gnss_props(f, p, fu_bus_props(FU_SVC_GNSS, p, FU_PROPS_MAX));
    /* the clock: NTP as timedatectl tests it (adjtimex, no blocking
     * call), and the mark of rtc1-hctosys.service of this boot
     * (FART_FIELD_UI_FAKE_NTP=0|1 stands in for adjtimex on a PC) */
    {
        struct timex tx;
        struct stat sb;
        const char *fake = getenv("FART_FIELD_UI_FAKE_NTP");
        int r;

        memset(&tx, 0, sizeof(tx));
        if (fake) {
            f->ntp_synced = atoi(fake) != 0;
        } else {
            r = adjtimex(&tx);
            f->ntp_synced = r >= 0 && r != TIME_ERROR &&
                            !(tx.status & STA_UNSYNC) &&
                            tx.maxerror < 16000000;
        }
        f->rtc_set = c->o.rtc_mark[0] && stat(c->o.rtc_mark, &sb) == 0 ?
                     (long long)sb.st_mtime : 0;
    }
    /* the info page of STA: uptime and load averages */
    f->uptime_s = c->o.uptime[0] && read_small(c->o.uptime, b, sizeof(b)) ?
                  fu_uptime_parse(b) : -1;
    f->load[0] = f->load[1] = f->load[2] = -1;
    if (c->o.loadavg[0] && read_small(c->o.loadavg, b, sizeof(b)))
        fu_loadavg_parse(b, f->load);
    {
        static char ps[4096];

        if (c->o.proc_stat[0] && read_small(c->o.proc_stat, ps, sizeof(ps)))
            fu_cpu_update(&c->cpu, ps);
    }
    /* the RX path of fartd: attenuators and gains (STA, R) */
    if (c->fartd_ok &&
        fu_ctl_cmd(&c->ctl, "radio", c->reply, sizeof(c->reply), 500) > 0)
        fu_model_parse(&c->st, c->reply);
    /* the PA permission of fartd (the PA lock of STA) */
    if (c->fartd_ok &&
        fu_ctl_cmd(&c->ctl, "txpower", c->reply, sizeof(c->reply), 500) > 0) {
        struct fu_levels l;

        if (fu_levels_parse(&l, c->reply) == 0)
            c->app.fartd_pa = l.pa_allow;
    }
    /* bytes through radio0 (made by fartd: since its start) */
    {
        char path[128];

        f->net_rx = f->net_tx = -1;
        snprintf(path, sizeof(path), "%s/%s/statistics/rx_bytes",
                 c->o.net_dir, c->o.iface);
        if (read_small(path, b, sizeof(b)))
            f->net_rx = atof(b);
        snprintf(path, sizeof(path), "%s/%s/statistics/tx_bytes",
                 c->o.net_dir, c->o.iface);
        if (read_small(path, b, sizeof(b)))
            f->net_tx = atof(b);
    }
    if (c->o.cpu_temp[0] && read_small(c->o.cpu_temp, b, sizeof(b))) {
        double t = atof(b) / 1000.0;

        if (t > -40 && t < 150) {
            f->has_cpu_temp = true;
            f->cpu_temp_c = t;
            f->valid = true;
        }
    }
}

/* fart-link status file: its line on STA while it is fresh and up. */
static void link_status_read(struct ctx *c)
{
    char b[2048], st[16] = "", line[32] = "";
    struct stat sb;

    c->app.link_line[0] = '\0';
    if (stat(c->o.link_status, &sb) != 0 || time(NULL) - sb.st_mtime > 10 ||
        !read_small(c->o.link_status, b, sizeof(b)))
        return;
    if (fu_json_string(b, "state", st, sizeof(st)) && !strcmp(st, "up") &&
        fu_json_string(b, "line", line, sizeof(line)))
        snprintf(c->app.link_line, sizeof(c->app.link_line), "%s", line);
}

static void tone_follow(struct ctx *c);

static void aim_set(struct ctx *c, bool on, double now)
{
    struct fu_event e;

    c->app.aim = on;
    /* Aiming sends HELLOs: the transmitter must be on, also before the
     * link is on. It goes off again with the aiming. */
    c->aim_tx = on && !c->app.link.on;
    link_tx_apply(c, now);
    hello_apply(c);
    tone_follow(c);
    ev_begin(&e, on ? "aim_on" : "aim_off");
    ev_target(&e, &c->app.focus);
    fu_event_bool(&e, "hello_ok", c->hello_set == (on ? c->app.uc.aim_hello_ms
                                                      : c->hello_set));
    fu_event_int(&e, "hello_ms", on ? c->app.uc.aim_hello_ms : 0);
    ev_send(c, &e);
    if (on && c->hello_set != c->app.uc.aim_hello_ms)
        fu_app_toast(&c->app, "no fast HELLO", now);
}

/* The tone follows the last frame of the station of focus; silence when
 * it was not heard for three HELLO intervals (at least 3 s). */
static void tone_update(struct ctx *c)
{
    const struct fu_app *a = &c->app;
    double hz = 0, stale = 3.0;

    if (!a->aim || !fu_tone_running())
        return;
    if (a->uc.aim_hello_ms * 3e-3 > stale)
        stale = a->uc.aim_hello_ms * 3e-3;
    if (a->focus_seen && a->focus.last_heard_s <= stale)
        hz = fu_tone_pitch(a->uc.tone_snr ? a->focus.snr_db : a->focus.rssi_db,
                           a->uc.tone_snr);
    fu_tone_set(hz, a->uc.volume);
}

/* The player of the tone runs while aiming at a volume above 0 (and for
 * a beep, beep()). Volume 0 stops it, so that nothing reaches the
 * speaker, and a higher volume starts it again. */
static void tone_follow(struct ctx *c)
{
    bool want = c->app.aim && c->app.uc.volume > 0 && !c->o.no_tone;

    if (want && !fu_tone_running())
        fu_tone_start(&c->tone);
    tone_update(c);
    if (!want && fu_tone_running() && !fu_tone_beep_busy())
        fu_tone_stop();
}

static void search_set(struct ctx *c, bool on, double now)
{
    struct fu_app *a = &c->app;
    struct fu_event e;
    double off[FU_SEARCH_MAX];
    int n = fu_search_offsets(off, FU_SEARCH_MAX, a->uc.offsets);

    if (on) {
        if (n <= 0) {
            fu_app_toast(a, "bad search offsets", now);
            return;
        }
        fu_search_start(&a->search, off, n, c->st.freq_corr_hz,
                        a->uc.dwell_s, now,
                        a->focus_seen ? a->focus.rx_frames : -1);
        if (!a->aim)
            aim_set(c, true, now);        /* the peer must hear us too */
        set_freq(c, c->st.rf_center_hz, fu_search_corr(&a->search), now);
    } else if (a->search.on) {
        a->search.on = false;
        /* back to the correction before the search */
        set_freq(c, c->st.rf_center_hz, a->search.base_corr, now);
    }
    ev_begin(&e, on ? "search_start" : "search_stop");
    fu_event_str(&e, "offsets_hz", a->uc.offsets);
    fu_event_num(&e, "dwell_s", a->uc.dwell_s, 1);
    fu_event_num(&e, "base_corr_hz", a->search.base_corr, 0);
    ev_send(c, &e);
}

static void search_service(struct ctx *c, double now)
{
    struct fu_app *a = &c->app;
    double corr;

    if (!a->search.on || !c->fartd_ok)
        return;
    if (fu_search_tick(&a->search, now, a->focus_seen ? a->focus.rx_frames : -1,
                       &corr)) {
        set_freq(c, c->st.rf_center_hz, corr, now);
    } else if (a->search.found) {
        struct fu_event e;

        ev_begin(&e, "search_found");
        fu_event_num(&e, "freq_corr_hz", c->st.freq_corr_hz, 0);
        fu_event_num(&e, "offset_hz", a->search.off[a->search.i], 0);
        ev_send(c, &e);
        fu_app_toast(a, TextFormat("found %+.0f Hz", a->search.off[a->search.i]),
                     now);
    }
}

/*
 * A fartd that the UI has not set up yet (another status.pid): a restart
 * by the UI or by systemd, by hand, the fartd of a test that has ended or
 * fartd.service after it. It starts with the transmitter of fartd.ini,
 * its own HELLO interval and the level of its level file, so the UI sets
 * the transmitter and the HELLO interval of the link and the PA level of
 * this session again. A test owns the radio while it runs: its fartd is
 * set up when the test has ended. The poll may never see fartd down in
 * between (the old fartd answers after "systemctl restart" and the new
 * one comes with TX on and the link off, so HELLOs with the PA would go
 * out), so a change of fartd_ok cannot tell it.
 */
static void fartd_new(struct ctx *c, double now)
{
    struct fu_event e;

    c->set_pid = c->st.pid;
    ev_begin(&e, "fartd_new");
    fu_event_int(&e, "pid", (long long)c->st.pid);
    fu_event_int(&e, "profile", c->st.profile);
    fu_event_bool(&e, "tx_enable", c->st.tx_enable);
    ev_send(c, &e);
    load_profiles(c);
    fartd_pa_read(c);
    if (c->pa_level >= 0 && c->app.pa_confirmed)
        set_power(c, c->pa_level, false, now);
    c->hello_set = -1;
    hello_apply(c);
    link_tx_apply(c, now);
}

/* Key guard: query fartd for the transmitter timing at each press. Only
 * while a level with the PA is selected (the RF of the PA bursts makes
 * ghost key presses on Rev C). */
static bool on_guard(double t, int code, int value, void *arg);

/* -------------------------------------------------------------- ping */

static void ping_line(const char *line, void *arg)
{
    struct ctx *c = arg;
    fu_ping_line(&c->app.test.ping, line);
    if (strstr(line, "exec ") == line || strstr(line, "ping: "))
        snprintf(c->app.test.note, sizeof(c->app.test.note), "%.31s", line);
}

static void ping_result(struct ctx *c)
{
    const struct fu_ping *p = &c->app.test.ping;
    struct fu_event e;

    ev_begin_src(&e, c->app.test.side ? "side" : "ui", "ping_result");
    ev_target(&e, &c->app.test.target);
    fu_event_str(&e, "status", c->app.test.state == TS_DONE ? "done" :
                                                              "failed");
    if (c->app.test.note[0])
        fu_event_str(&e, "note", c->app.test.note);
    fu_event_int(&e, "count", p->count);
    fu_event_int(&e, "sent", p->sent);
    fu_event_int(&e, "received", p->recv);
    fu_event_num(&e, "loss_pct", fu_ping_loss_pct(p), 1);
    if (p->recv) {
        fu_event_num(&e, "rtt_min_ms", p->min_ms, 1);
        fu_event_num(&e, "rtt_avg_ms", p->sum_ms / p->recv, 1);
        fu_event_num(&e, "rtt_max_ms", p->max_ms, 1);
    }
    ev_send(c, &e);
}

static void ping_start(struct ctx *c, const struct fu_neighbour *n, int count,
                       bool side, double now)
{
    struct fu_event e;

    fu_ping_begin(&c->app.test, n, count, now);
    c->app.test.side = side;
    ev_begin_src(&e, side ? "side" : "ui", "ping_start");
    ev_target(&e, n);
    fu_event_int(&e, "count", count);
    fu_event_str(&e, "iface", c->o.iface);
    ev_send(c, &e);
    if (side) {
        char sub[32];

        snprintf(sub, sizeof(sub), "%.12s x%d", n->callsign, count);
        fu_app_overlay(&c->app, "PING", "...", sub, false, now);
        c->app.overlay_until = now + 1.0 + 1.0 * count;
    }
    if (fu_pinger_start(&c->pinger, c->o.ping_cmd, c->o.iface, n->ipv4,
                        count) < 0) {
        fu_ping_end(&c->app.test, false, "cannot start ping");
        ping_result(c);
    }
}

static void ping_service(struct ctx *c, double now)
{
    const struct fu_test *t = &c->app.test;

    if (t->kind != FT_PING || t->state != TS_RUNNING)
        return;
    if (fu_pinger_read(&c->pinger, ping_line, c) == 0) {
        bool ok = c->app.test.ping.sent > 0;
        const struct fu_ping *p = &t->ping;

        fu_ping_end(&c->app.test, ok, ok ? c->app.test.note :
                    (c->app.test.note[0] ? c->app.test.note : "ping failed"));
        ping_result(c);
        /* an echo of the peer: the link works both ways */
        if (t->target.addr == c->app.peer.addr && p->sent > 0) {
            fu_link_answer(&c->app.link, p->recv > 0, now);
            lq_answer(c, p, now);
        }
        if (t->side) {
            char sub[32];

            if (p->recv)
                snprintf(sub, sizeof(sub), "%d/%d  %.0f ms", p->recv, p->sent,
                         p->sum_ms / p->recv);
            else
                snprintf(sub, sizeof(sub), "0/%d", p->sent);
            fu_app_overlay(&c->app, "PING", p->recv ? "OK" : "LOST", sub,
                           !p->recv, now);
            c->app.overlay_until = now + 3.0;
            beep(c, p->recv ? BEEP_PING_OK : BEEP_PING_LOST);
        }
    }
}

/* -------------------------------------------------------------- perf */

static void perf_result(struct ctx *c)
{
    const struct fu_perf *p = &c->app.test.perf;
    struct fu_event e;

    ev_begin(&e, "perf_result");
    ev_target(&e, &c->app.test.target);
    fu_event_str(&e, "status", c->app.test.state == TS_DONE ? "done" :
                                                              "failed");
    if (c->app.test.note[0])
        fu_event_str(&e, "note", c->app.test.note);
    fu_event_int(&e, "minutes", p->minutes);
    fu_event_num(&e, "duration_s", p->last.t - p->base.t, 1);
    fu_event_int(&e, "msdu_size", p->size);
    fu_event_int(&e, "bytes_delivered",
                 (long long)(p->last.bytes_dlv - p->base.bytes_dlv));
    fu_event_num(&e, "goodput_avg_bps", p->avg_bps, 0);
    fu_event_num(&e, "goodput_peak_bps", p->peak_bps, 0);
    fu_event_int(&e, "msdu_submitted",
                 (long long)(p->last.test_tx - p->base.test_tx));
    fu_event_int(&e, "msdu_refused",
                 (long long)(p->last.test_refused - p->base.test_refused));
    fu_event_int(&e, "msdu_delivered",
                 (long long)(p->last.msdu_dlv - p->base.msdu_dlv));
    fu_event_int(&e, "msdu_dropped",
                 (long long)(p->last.dropped - p->base.dropped));
    fu_event_int(&e, "tx_retry", (long long)(p->last.retry - p->base.retry));
    fu_event_int(&e, "tx_fail", (long long)(p->last.fail - p->base.fail));
    fu_event_num(&e, "airtime_tx_s", p->last.airtime_s - p->base.airtime_s,
                 2);
    ev_send(c, &e);
}

static void perf_start(struct ctx *c, const struct fu_neighbour *n,
                       int minutes, double now)
{
    unsigned size = c->st.max_msdu;
    unsigned long long cap;
    char cmd[96];
    struct fu_event e;

    if (size < 64 || size > 1500)
        size = size < 64 ? 256 : 1500;
    cap = fu_perf_cap(minutes, c->st.phy.raw_bit_rate, size);
    snprintf(cmd, sizeof(cmd), "traffic 0x%04x,0,%u,%llu", n->addr, size,
             cap);
    fu_perf_begin(&c->app.test, n, minutes, size, cap, &c->st, now);
    ev_begin(&e, "perf_start");
    ev_target(&e, n);
    fu_event_int(&e, "minutes", minutes);
    fu_event_int(&e, "msdu_size", size);
    fu_event_str(&e, "fartd_cmd", cmd);
    ev_send(c, &e);
    if (!fartd_cmd(c, cmd)) {
        fu_perf_end(&c->app.test, false, "fartd refused");
        perf_result(c);
    }
    c->next_perf_log = now + 10;
}

static void perf_stop(struct ctx *c, bool ok, const char *note, double now)
{
    fartd_cmd(c, "traffic off");
    poll_fartd(c, now);
    if (c->fartd_ok)
        fu_perf_sample(&c->app.test, &c->st, now);
    fu_perf_end(&c->app.test, ok, note);
    perf_result(c);
}

static void perf_service(struct ctx *c, double now)
{
    struct fu_test *t = &c->app.test;

    if (t->kind != FT_PERF || t->state != TS_RUNNING)
        return;
    if (!c->fartd_ok) {
        fu_perf_end(t, false, "fartd lost");
        perf_result(c);
        return;
    }
    if (fu_perf_sample(t, &c->st, now)) {
        perf_stop(c, true, "", now);
        return;
    }
    if (now >= c->next_perf_log) {
        struct fu_event e;
        ev_begin(&e, "perf_sample");
        ev_target(&e, &t->target);
        fu_event_num(&e, "elapsed_s", now - t->t_start, 1);
        fu_event_num(&e, "goodput_bps", t->perf.rate_bps, 0);
        fu_event_num(&e, "goodput_avg_bps", t->perf.avg_bps, 0);
        ev_send(c, &e);
        c->next_perf_log = now + 10;
    }
}

/* ----------------------------------------------------------- PA test */

/* Run a shell command without waiting for it (double fork, no zombie). */
static int spawn(const char *cmd)
{
    pid_t pid = fork();
    int st;

    if (pid < 0)
        return -1;
    if (pid == 0) {
        if (fork() == 0) {
            execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
            _exit(127);
        }
        _exit(0);
    }
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
        ;
    return 0;
}

static void pa_read(struct ctx *c)
{
    char path[300], buf[2048];
    FILE *f;
    size_t n;

    snprintf(path, sizeof(path), "%s/status.json", c->o.pa_dir);
    f = fopen(path, "r");
    if (!f)
        return;
    n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    {
        struct fu_patest t;
        bool was_final = fu_patest_final(&c->app.pa);

        if (fu_patest_parse(&t, buf) == 0) {
            c->app.pa = t;
            if (!was_final && fu_patest_final(&t)) {
                struct fu_event e;

                ev_begin(&e, "patest_result");
                fu_event_str(&e, "state", t.state);
                fu_event_str(&e, "reason", t.reason);
                fu_event_int(&e, "steps_done", t.step);
                ev_send(c, &e);
            }
        }
    }
}

/* Common keys of the PA test events: what the test did at that moment
 * (from the last status file, read every 0.5 s). */
static void ev_pa_state(struct fu_event *e, const struct ctx *c)
{
    const struct fu_patest *t = &c->app.pa;

    fu_event_str(e, "mode", c->app.pa_mode ? "real" : "dry");
    if (t->valid) {
        fu_event_str(e, "phase", t->phase);
        fu_event_int(e, "step", t->step);
        fu_event_bool(e, "pa_selected", t->pa);
        fu_event_num(e, "test_elapsed_s", t->elapsed_s, 1);
    }
}

static void pa_start(struct ctx *c, int real, double now)
{
    char path[300], cmd[400], t[64];
    struct fu_event e;
    FILE *f;

    mkdir(c->o.pa_dir, 0755);
    snprintf(path, sizeof(path), "%s/status.json", c->o.pa_dir);
    unlink(path);                     /* no stale result on the screen */
    snprintf(path, sizeof(path), "%s/stop", c->o.pa_dir);
    unlink(path);
    if (real) {
        snprintf(path, sizeof(path), "%s/confirm", c->o.pa_dir);
        f = fopen(path, "w");
        snprintf(t, sizeof(t), "%ld", (long)time(NULL));
        if (f) {
            fprintf(f, "antenna=yes usb=no rx=ready time=%s\n", t);
            fclose(f);
        }
    }
    snprintf(cmd, sizeof(cmd), c->o.pa_start, real ? "real" : "dry");
    ev_begin(&e, "patest_start");
    fu_event_str(&e, "mode", real ? "real" : "dry");
    fu_event_str(&e, "cmd", cmd);
    ev_send(c, &e);
    if (spawn(cmd) != 0)
        fu_app_toast(&c->app, "cannot start", now);
    c->next_pa = now + 0.5;
    c->pa_stop_sent = false;
}

static void pa_stop(struct ctx *c, double now, const char *how)
{
    char path[300];
    struct fu_event e;
    FILE *f;

    c->pa_stop_sent = true;
    /* The file is seen by the test within 50 ms; systemctl stop is the
     * second way. */
    snprintf(path, sizeof(path), "%s/stop", c->o.pa_dir);
    f = fopen(path, "w");
    if (f)
        fclose(f);
    spawn(c->o.pa_stop);
    ev_begin(&e, "patest_stop");
    fu_event_str(&e, "how", how);
    ev_pa_state(&e, c);
    ev_send(c, &e);
    fu_app_toast(&c->app, "PA TEST STOPPING", now);
}

/* -------------------------------------------------------- field test */

static size_t read_small(const char *path, char *buf, size_t len)
{
    FILE *f = fopen(path, "r");
    size_t n;

    buf[0] = '\0';
    if (!f)
        return 0;
    n = fread(buf, 1, len - 1, f);
    fclose(f);
    buf[n] = '\0';
    return n;
}

/* pa_allow of the field test configuration: 1, 0, or -1 (no file). */
static int ft_conf_pa(const char *path)
{
    char buf[4096], *line, *save = NULL;
    int v = -1;

    if (!read_small(path, buf, sizeof(buf)))
        return -1;
    v = 0;
    for (line = strtok_r(buf, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        char key[32], val[16];

        if (sscanf(line, " %31[a-z_] = %15[a-z]", key, val) == 2 &&
            !strcmp(key, "pa_allow"))
            v = !strcmp(val, "yes");
    }
    return v;
}

/* "key = value" of a small config file (no section). */
static bool conf_value(const char *path, const char *key, char *out,
                       size_t len)
{
    char buf[8192], *line, *save = NULL;
    bool found = false;

    if (!read_small(path, buf, sizeof(buf)))
        return false;
    for (line = strtok_r(buf, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        char k[40], v[64];

        line[strcspn(line, "#")] = '\0';
        if (sscanf(line, " %39[a-z_] = %63s", k, v) == 2 && !strcmp(k, key)) {
            snprintf(out, len, "%.*s", (int)(len - 1), v);
            found = true;
        }
    }
    return found;
}

static void ft_read(struct ctx *c)
{
    char path[300], buf[4096];
    static char res[FU_FT_RES_MAX * 80];
    static struct fu_ftres raw[FU_FT_RES_MAX];
    struct fu_ftest t;
    int first_pending = 0, nraw;

    snprintf(path, sizeof(path), "%s/status.json", c->o.ft_dir);
    if (!read_small(path, buf, sizeof(buf)) || fu_ftest_parse(&t, buf) != 0)
        return;
    if (!fu_ftest_final(&c->app.ft) && c->app.ft.valid && fu_ftest_final(&t)) {
        struct fu_event e;

        c->app.ft_scroll = 0;      /* the summary from the top */
        ev_begin(&e, "ftest_result");
        fu_event_str(&e, "state", t.state);
        fu_event_str(&e, "reason", t.reason);
        fu_event_str(&e, "run", t.run);
        fu_event_int(&e, "ok", t.n_ok);
        fu_event_int(&e, "fail", t.n_fail);
        fu_event_int(&e, "skip", t.n_skip);
        ev_send(c, &e);
    }
    c->app.ft = t;
    snprintf(path, sizeof(path), "%s/results.txt", c->o.ft_dir);
    read_small(path, res, sizeof(res));
    nraw = fu_ftest_results(raw, FU_FT_RES_MAX, res);
    c->app.ft_nres = fu_ftres_view(raw, nraw, c->app.ftres, FU_FT_RES_MAX, &first_pending);
    /* Follow the running step in the list: the last results and the
     * next step. */
    if (fu_ft_running(&c->app) && t.step > 0 && c->app.ft_nres > 3) {
        int want = first_pending - 2;
        if (want < 0)
            want = 0;
        if (want > c->app.ft_nres - 3)
            want = c->app.ft_nres - 3;
        c->app.ft_scroll = want;
    }
}

static void ev_ft_state(struct fu_event *e, const struct ctx *c)
{
    const struct fu_ftest *t = &c->app.ft;

    if (t->valid) {
        fu_event_str(e, "state", t->state);
        fu_event_str(e, "run", t->run);
        fu_event_int(e, "step", t->step);
        fu_event_str(e, "test", t->test);
        fu_event_num(e, "test_elapsed_s", t->elapsed_s, 1);
    }
}

static void ft_start(struct ctx *c, int value, double now)
{
    char path[300], cmd[400];
    const char *sched = fu_ft_sched_name[(value % FU_FT_ANTENNA) % FU_FT_SCHEDS];
    bool antenna = (value & FU_FT_ANTENNA) != 0;
    const char *role = value & FU_FT_LISTENER ? "listener" : "caller";
    struct fu_event e;
    FILE *f;

    mkdir(c->o.ft_dir, 0755);
    snprintf(path, sizeof(path), "%s/status.json", c->o.ft_dir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/results.txt", c->o.ft_dir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/stop", c->o.ft_dir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/antenna", c->o.ft_dir);
    unlink(path);
    if (antenna) {
        /* Part of the PA interlock: read once by the runner at its start,
         * accepted only when at most 120 s old. */
        f = fopen(path, "w");
        if (f) {
            fprintf(f, "antenna=yes time=%ld\n", (long)time(NULL));
            fclose(f);
        }
    }
    /* The role chosen by the operator, read by the runner at its start. */
    snprintf(path, sizeof(path), "%s/role", c->o.ft_dir);
    unlink(path);
    f = fopen(path, "w");
    if (f) {
        fprintf(f, "role=%s time=%ld\n", role, (long)time(NULL));
        fclose(f);
    }
    snprintf(cmd, sizeof(cmd), c->o.ft_start, sched);
    ev_begin(&e, "ftest_start");
    fu_event_str(&e, "schedule", sched);
    fu_event_bool(&e, "antenna", antenna);
    fu_event_str(&e, "role", role);
    fu_event_int(&e, "pa_conf", c->app.ft_pa_conf);
    fu_event_str(&e, "cmd", cmd);
    ev_send(c, &e);
    if (spawn(cmd) != 0)
        fu_app_toast(&c->app, "cannot start", now);
    c->next_ft = now + 0.5;
    c->ft_stop_sent = false;
}

static void ft_stop(struct ctx *c, double now, const char *how)
{
    char path[300];
    struct fu_event e;
    FILE *f;

    c->ft_stop_sent = true;
    snprintf(path, sizeof(path), "%s/stop", c->o.ft_dir);
    f = fopen(path, "w");
    if (f)
        fclose(f);
    spawn(c->o.ft_stop);
    ev_begin(&e, "ftest_stop");
    fu_event_str(&e, "how", how);
    ev_ft_state(&e, c);
    ev_send(c, &e);
    fu_app_toast(&c->app, "FIELD TEST STOPPING", now);
}

/* ----------------------------------------------------------- actions */

/* ------------------------------------------------------------ waterfall */

/* The host of the waterfall module (wfall_app.h): the control socket, the
 * toasts, the event log, the band check and the Freq row of SET. */
static bool wf_cmd(void *user, const char *cmd, char *reply, size_t len)
{
    struct ctx *c = user;
    int n = fu_ctl_cmd(&c->ctl, cmd, reply, len, 500);

    if (n <= 0) {
        reply[0] = '\0';
        return false;
    }
    return !strncmp(reply, "ok\n", 3);
}

static void wf_toast(void *user, const char *text)
{
    struct ctx *c = user;

    fu_app_toast(&c->app, text, mono());
}

static void wf_event(void *user, const char *type, double freq_hz,
                     double home_hz, bool ok, const char *text)
{
    struct ctx *c = user;
    struct fu_event e;
    bool rec = !strncmp(type, "rec_", 4);

    if (rec)
        ev_begin_src(&e, "side", type);
    else
        ev_begin(&e, type);
    fu_event_num(&e, "freq_hz", freq_hz, 0);
    fu_event_num(&e, "home_hz", home_hz, 0);
    fu_event_bool(&e, "ok", ok);
    if (!strcmp(type, "waterfall_open"))
        fu_event_bool(&e, "link", c->app.link.on);
    if (text[0])
        fu_event_str(&e, ok ? (rec ? "path" : "note") : "error", text);
    ev_send(c, &e);
    if (!strcmp(type, "waterfall_close"))
        poll_fartd(c, mono());
}

static bool wf_band_ok(void *user, double hz)
{
    struct ctx *c = user;

    return fu_band_ok(hz, fu_app_bw(&c->app, c->st.profile),
                      c->app.band_lo_hz, c->app.band_hi_hz);
}

static void wf_use_freq(void *user, double hz)
{
    struct ctx *c = user;
    double now = mono();

    if (set_freq(c, hz, c->st.freq_corr_hz, now)) {
        ev_radio_how(c, "freq", hz, true, NULL, "waterfall");
        fu_app_toast(&c->app, TextFormat("%.4f MHz set", hz / 1e6), now);
    }
    poll_fartd(c, now);
}

static const struct fu_wf_host wf_host_ops = {
    .cmd = wf_cmd, .toast = wf_toast, .event = wf_event,
    .band_ok = wf_band_ok, .use_freq = wf_use_freq,
};
static struct fu_wf_host wf_host;

/* After each poll: a change of the busy channel state goes to the log,
 * and the QRM mark of the link follows it. */
static void busy_service(struct ctx *c)
{
    struct fu_event e;

    fu_app_qrm_update(&c->app, &c->st);
    if (!c->fartd_ok || !c->st.busy_state[0] ||
        !strcmp(c->st.busy_state, c->busy_last))
        return;
    snprintf(c->busy_last, sizeof(c->busy_last), "%s", c->st.busy_state);
    ev_begin(&e, "channel_busy");
    fu_event_str(&e, "state", c->st.busy_state);
    fu_event_str(&e, "cause", c->st.busy_cause);
    fu_event_num(&e, "share_pct", c->st.busy_share_pct, 0);
    fu_event_num(&e, "carrier_db", c->st.busy_carrier_db, 1);
    fu_event_bool(&e, "link", c->app.link.on);
    ev_send(c, &e);
}

static void do_action(struct ctx *c, const struct fu_action *a, double now)
{
    struct fu_event e;

    switch (a->type) {
    case FA_NONE:
        break;
    case FA_PING:
        ping_start(c, &a->target, a->value, a->side, now);
        break;
    case FA_PERF:
        if (!c->fartd_ok || !c->st.tx_enable) {
            fu_app_toast(&c->app, c->fartd_ok ? "TX is inhibited" :
                                                "no fartd", now);
            if (c->app.screen == FS_RUN)
                c->app.screen = c->app.run_back;
            break;
        }
        perf_start(c, &a->target, a->value, now);
        break;
    case FA_STOP:
        ev_begin(&e, "test_stop");
        fu_event_str(&e, "test", c->app.test.kind == FT_PING ? "ping"
                                                              : "perf");
        ev_send(c, &e);
        if (c->app.test.kind == FT_PING) {
            snprintf(c->app.test.note, sizeof(c->app.test.note),
                     "stopped by operator");
            fu_pinger_stop(&c->pinger);
        } else if (c->app.test.kind == FT_PERF) {
            perf_stop(c, true, "stopped by operator", now);
        }
        break;
    case FA_TXPOWER_NEXT: {
        /* The side menu: the next level that fartd allows. A level with
         * the PA only with the PA lock open and the antenna answered in
         * this UI session (SET asks it), else the PA levels are skipped. */
        struct fu_levels *l = &c->app.levels;
        bool pa_ok = c->app.pa_confirmed &&
                     fu_pa_lock_state(&c->app) == FU_PA_OPEN;
        int i = -1;
        bool ok = false;

        if (fu_ctl_cmd(&c->ctl, "txpower", c->reply, sizeof(c->reply), 500) <= 0 ||
            fu_levels_parse(l, c->reply) != 0 || l->n == 0)
            fu_app_toast(&c->app, "no level list", now);
        else if ((i = fu_level_next(l, pa_ok)) < 0)
            fu_app_toast(&c->app, "no other level", now);
        else if ((ok = set_power(c, l->lv[i].index, false, now)))
            fu_app_toast(&c->app, TextFormat("TX %.10s%s", l->lv[i].name,
                                             l->lv[i].pa ? " PA" : ""), now);
        ev_begin_src(&e, "side", "txpower_change");
        fu_event_bool(&e, "ok", ok);
        if (i >= 0) {
            fu_event_str(&e, "name", l->lv[i].name);
            fu_event_int(&e, "index", l->lv[i].index);
            fu_event_bool(&e, "pa", l->lv[i].pa);
        }
        fu_event_bool(&e, "pa_ok", pa_ok);
        ev_send(c, &e);
        poll_fartd(c, now);
        break;
    }
    case FA_RX_ATT: {
        /* the gain reduction by the two attenuators, split as the field
         * test does (0.5 dB steps, the first one takes the odd step) */
        int n = 2 * a->value;
        double a1 = ((n + 1) / 2) / 2.0, a2 = (n / 2) / 2.0;
        char cmd[48], err[40] = "";
        bool ok;

        snprintf(cmd, sizeof(cmd), "atten %.1f %.1f", a1, a2);
        ok = fartd_cmd(c, cmd);
        if (!ok)
            reply_err(c->reply, err, sizeof(err));
        ev_radio_how(c, "rx_att", a->value, ok, err, "side");
        fu_app_toast(&c->app, ok ? TextFormat("RX att %d dB", a->value) : err,
                     now);
        if (fu_ctl_cmd(&c->ctl, "radio", c->reply, sizeof(c->reply), 500) > 0)
            fu_model_parse(&c->st, c->reply);
        break;
    }
    case FA_KEYLOCK:
        ev_begin_src(&e, "side", a->value ? "keys_locked" : "keys_unlocked");
        ev_send(c, &e);
        break;
    case FA_PA_START:
        pa_start(c, a->value, now);
        break;
    case FA_PA_STOP:
        pa_stop(c, now, "key (dry run)");
        break;
    case FA_PA_KEY:
        ev_begin(&e, "patest_key");
        fu_event_int(&e, "key", a->value);
        fu_event_str(&e, "result", "ignored: real test stops only on the "
                     "side button held");
        ev_pa_state(&e, c);
        ev_send(c, &e);
        break;
    case FA_FT_START:
        ft_start(c, a->value, now);
        break;
    case FA_FT_STOP:
        ft_stop(c, now, "ui");
        break;
    case FA_FT_KEY:
        ev_begin(&e, "ftest_key");
        fu_event_int(&e, "key", a->value);
        fu_event_str(&e, "result", "ignored: the field test stops only on "
                     "the side button held");
        ev_ft_state(&e, c);
        ev_send(c, &e);
        break;
    case FA_SET_FREQ:
        set_freq(c, 1e3 * a->value, c->st.freq_corr_hz, now);
        break;
    case FA_SET_CORR:
        set_freq(c, c->st.rf_center_hz, a->value, now);
        break;
    case FA_SET_PROFILE:
        set_profile(c, (unsigned)a->value, now);
        break;
    case FA_SET_BACKEND:
        set_backend(c, (enum fu_backend)a->value, now);
        break;
    case FA_POWER_LIST: {
        int n = fu_ctl_cmd(&c->ctl, "txpower", c->reply, sizeof(c->reply), 500);

        if (n <= 0 || fu_levels_parse(&c->app.levels, c->reply) != 0)
            fu_app_toast(&c->app, "no level list", now);
        else if (c->app.levels.cur >= 0)
            c->app.choose_sel = c->app.levels.cur;
        break;
    }
    case FA_SET_POWER:
        if (a->value >= 0)
            set_power(c, a->value, true, now);
        poll_fartd(c, now);
        break;
    case FA_UICONF:
        uiconf_save(c);
        tone_follow(c);
        if (c->app.aim)
            hello_apply(c);
        break;
    case FA_LINKCONF: {
        bool was = c->app.net_on;

        linkconf_save(c, now);
        switch (net_apply(c, now)) {
        case FU_NET_START:
            fu_app_toast(&c->app, "laptop net starts", now);
            break;
        case FU_NET_STOP:
            fu_app_toast(&c->app, "laptop net stops", now);
            break;
        default:
            /* the charger key: fart-link-quiet follows it now; the RF
             * path helper reads link.conf itself within 15 s */
            if (was) {
                spawn(c->o.charger_cmd);
                fu_app_toast(&c->app, c->app.lc.charge ? "charger: charge"
                             : "charger: quiet", now);
            }
            break;
        }
        break;
    }
    case FA_AIM:
        if (a->value) {
            if (c->app.search.on && c->app.focus.addr != a->target.addr)
                search_set(c, false, now);
            c->app.focus = a->target;
            fu_app_refresh(&c->app, &c->st);
        }
        aim_set(c, a->value != 0, now);
        break;
    case FA_SEARCH:
        if (a->value) {
            c->app.focus = a->target;
            fu_app_refresh(&c->app, &c->st);
        }
        search_set(c, a->value != 0, now);
        break;
    case FA_TUNE: {
        double cfo = fu_cfo_mean(&c->app.cfo);
        double corr = fu_tune_corr(c->st.freq_corr_hz, cfo);
        double old = c->st.freq_corr_hz;

        ev_begin(&e, "tune");
        ev_target(&e, &c->app.target);
        fu_event_num(&e, "cfo_hz", cfo, 0);
        fu_event_int(&e, "frames", c->app.cfo.n);
        fu_event_num(&e, "old_corr_hz", old, 0);
        fu_event_num(&e, "new_corr_hz", corr, 0);
        fu_event_bool(&e, "this_unit_tunes",
                      fu_tune_here(c->st.addr, c->app.target.addr));
        ev_send(c, &e);
        if (set_freq(c, c->st.rf_center_hz, corr, now)) {
            fu_cfo_reset(&c->app.cfo, c->app.target.addr);
            fu_app_toast(&c->app, TextFormat("corr %+.0f Hz", corr), now);
        }
        break;
    }
    case FA_SET_PEER:
        if (a->target.addr == c->app.uc.peer)
            break;
        c->app.uc.peer = a->target.addr;
        uiconf_save(c);
        if (a->target.addr)
            c->app.peer = a->target;
        fu_app_refresh(&c->app, &c->st);
        ev_begin(&e, "peer_set");
        ev_target(&e, &a->target);
        ev_send(c, &e);
        if (c->app.link.on) {
            if (!a->target.addr) {
                link_set(c, false, now);
            } else {
                /* the link starts again with the new peer */
                fu_link_set(&c->app.link, true, now);
                link_state_save(c);
                hello_apply(c);
            }
        }
        fu_app_toast(&c->app, a->target.addr ? "link peer set" :
                                               "no link peer", now);
        break;
    case FA_LINK:
        if (a->value == FU_LINK_ANYWAY) {
            ev_begin(&e, "link_on_busy");
            fu_event_str(&e, "cause", c->app.busyq.cause);
            fu_event_num(&e, "share_pct", c->app.busyq.share_pct, 0);
            fu_event_num(&e, "carrier_db", c->app.busyq.carrier_db, 1);
            ev_send(c, &e);
        } else if (c->listen_until > 0) {
            /* the PTT again while listening: no link */
            c->listen_until = 0;
            c->app.overlay[0] = '\0';
            ev_begin(&e, "link_listen_cancel");
            ev_send(c, &e);
            break;
        } else if (a->value && !c->app.link.on && link_on_ask(c, now)) {
            break;
        }
        link_set(c, a->value != 0, now);
        break;
    case FA_PA_LOCK:
        pa_lock_set(c, a->value != 0, now);
        break;
    case FA_CALLSIGN:
        set_callsign(c, c->app.text, now);
        break;
    case FA_SET_ADDR:
        set_addr(c, a->value, now);
        break;
    case FA_KEY:
        key_action(c, a, now);
        break;
    case FA_SET_AUTH:
        set_auth(c, a->value, now);
        break;
    case FA_NEW_KEY:
        new_key(c, now);
        break;
    case FA_EXIT:
        /* the main loop draws the toast, then ends */
        link_set(c, false, now);
        c->app.overlay[0] = '\0';
        fu_app_toast(&c->app, "stopping FART...", now);
        c->leaving = true;
        break;
    case FA_SET_ROLE: {
        struct fu_roleconf rc = c->app.rc;

        if (a->value < 0 || a->value >= FU_ROLE_N)
            break;
        rc.role = (enum fu_role)a->value;
        role_apply(c, &rc, "role", now);
        break;
    }
    case FA_ROLECONF:
        role_apply(c, &c->app.rc_want, "role setting", now);
        break;
    case FA_NETWORK:
        network_set(c, c->app.net_pick, now);
        break;
    case FA_MARK:
        ev_begin_src(&e, a->side ? "side" : "ui", "mark");
        fu_event_int(&e, "number", a->value);
        if (c->fartd_ok)
            fu_event_int(&e, "neighbours", (long long)c->st.n_nb);
        ev_send(c, &e);
        fu_app_toast(&c->app, TextFormat("MARK %d saved", a->value), now);
        break;
    }
}

struct keyctx {
    struct ctx *c;
    double now;
    bool redraw;
};

/* The backlight on or off (only a change is written). Returns false
 * when it could not be set. */
static bool bl_apply(struct ctx *c, bool on)
{
    struct fu_event e;
    int rc;

    if (c->bl.state == (int)on)
        return true;
    rc = fu_backlight_set(&c->bl, on);
    ev_begin(&e, "backlight");
    fu_event_bool(&e, "on", on);
    fu_event_bool(&e, "ok", rc == 0);
    ev_send(c, &e);
    return rc == 0;
}

/* A press: with the backlight off it only turns the backlight on, and
 * the caller drops it. */
static bool bl_wake(struct keyctx *kc)
{
    if (!fu_bl_press(&kc->c->app, kc->now))
        return false;
    bl_apply(kc->c, true);
    kc->redraw = true;
    return true;
}

/* The side button, 1 = pressed, 0 = released: the side menu while it is
 * held. During a field or PA test it only stops the test (held
 * FU_PA_HOLD_S, main loop; the dry run of the PA test at once). */
static void on_side_event(struct keyctx *kc, int value)
{
    struct ctx *c = kc->c;

    fu_side_input(&c->side, value, kc->now);
    if (value != 0 && value != 1)
        return;
    kc->redraw = true;
    if (c->app.pa_active && !fu_patest_final(&c->app.pa) && value == 1 &&
        !fu_pa_real_running(&c->app) && !c->pa_stop_sent)
        pa_stop(c, kc->now, "side button (dry run)");
    fu_app_side(&c->app, value == 1);
}

/* Every input event during the PA test goes to the log: to find false
 * events made by the RF of the bursts. */
static void on_raw(int type, int code, int value, void *arg)
{
    struct keyctx *kc = arg;
    struct ctx *c = kc->c;
    struct fu_event e;

    if (type == 1 && code == 28 && value != 2) {   /* EV_KEY, KEY_ENTER */
        /* a press that only turns the backlight on is not ENTER held */
        if (value && !c->enter_down && !c->app.bl_off)
            c->enter_t = kc->now;
        c->enter_down = value != 0;
    }

    if (fu_ft_running(&c->app)) {
        ev_begin(&e, "ftest_input");
        fu_event_str(&e, "device", "matrix-keypad");
        fu_event_int(&e, "ev_type", type);
        fu_event_int(&e, "ev_code", code);
        fu_event_int(&e, "ev_value", value);
        ev_ft_state(&e, c);
        ev_send(c, &e);
        return;
    }
    if (!c->app.pa_active || fu_patest_final(&c->app.pa))
        return;
    ev_begin(&e, "patest_input");
    fu_event_str(&e, "device", "matrix-keypad");
    fu_event_int(&e, "ev_type", type);
    fu_event_int(&e, "ev_code", code);
    fu_event_int(&e, "ev_value", value);
    ev_pa_state(&e, c);
    ev_send(c, &e);
}

static bool on_guard(double t, int code, int value, void *arg)
{
    struct keyctx *kc = arg;
    struct ctx *c = kc->c;
    double active = 0, start = -1, end = -1, q;
    struct fu_event e;
    bool drop;

    if (!c->fartd_ok || c->st.txpower_pa != 1)
        return false;
    if (fu_ctl_cmd(&c->ctl, "tx", c->reply, sizeof(c->reply), 200) <= 0 ||
        strncmp(c->reply, "ok\n", 3))
        return false;
    q = mono();
    for (char *p = c->reply; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1
                                                          : NULL) {
        if (!strncmp(p, "tx.active=", 10))
            active = atof(p + 10);
        else if (!strncmp(p, "tx.since_start_ms=", 18))
            start = atof(p + 18);
        else if (!strncmp(p, "tx.since_end_ms=", 16))
            end = atof(p + 16);
    }
    drop = fu_guard_drop(t, q, active != 0, start, end, c->o.guard_ms);
    if (drop) {
        ev_begin(&e, "key_guard");
        fu_event_int(&e, "ev_code", code);
        fu_event_int(&e, "ev_value", value);
        fu_event_bool(&e, "tx_active", active != 0);
        fu_event_num(&e, "ms_after_end", end >= 0 ? end - 1e3 * (q - t) : -1, 1);
        ev_send(c, &e);
    }
    return drop;
}

/* PTT held: link on or off. Nothing during the field or PA test. */
static void on_ptt_event(struct keyctx *kc, enum fu_side_ev ev)
{
    struct ctx *c = kc->c;
    struct fu_action a = { .type = FA_NONE };
    struct fu_event e;

    if (ev != FU_SIDE_LONG)
        return;
    kc->redraw = true;
    if (fu_app_link_locked(&c->app))
        return;
    if (c->app.keylock) {
        fu_app_toast(&c->app, "keys locked", kc->now);
        return;
    }
    ev_begin(&e, "ptt_hold");
    fu_event_bool(&e, "link_was_on", c->app.link.on);
    ev_send(c, &e);
    if (fu_app_ptt(&c->app, kc->now, &a))
        do_action(c, &a, kc->now);
}

/* KEY_O (side) or KEY_P (PTT): 1 = pressed, 0 = released (the input
 * layer turns the old inverted driver around). */
static void on_btn(int code, int value, void *arg)
{
    struct keyctx *kc = arg;

    /* the press that turns the backlight on is dropped; its release
     * then comes without a press and does nothing */
    if (value == 1 && bl_wake(kc))
        return;

    if (code == KEY_P_CODE)
        on_ptt_event(kc, fu_side_input(&kc->c->ptt, value, kc->now));
    else
        on_side_event(kc, value);
}

static void on_side(int value, void *arg)
{
    on_btn(KEY_O_CODE, value, arg);
}

static void on_ptt(int value, void *arg)
{
    on_btn(KEY_P_CODE, value, arg);
}

static void on_key(enum fu_key k, void *arg)
{
    struct keyctx *kc = arg;
    struct fu_action a;

    if (k != FK_NONE && bl_wake(kc))
        return;
    if (kc->c->app.menu && k >= FK_1 && k <= FK_9) {
        struct fu_event e;

        ev_begin_src(&e, "side", "side_menu");
        fu_event_int(&e, "key", k - FK_0);
        fu_event_str(&e, "action", fu_hot_name(fu_hot_keys[k - FK_1]));
        fu_event_bool(&e, "keylock", kc->c->app.keylock);
        ev_send(kc->c, &e);
    }
    if (fu_app_key(&kc->c->app, &kc->c->st, k, kc->now, &a))
        kc->redraw = true;
    if (a.type != FA_NONE) {
        do_action(kc->c, &a, kc->now);
        kc->redraw = true;
    }
}

/* ------------------------------------------------------------- desktop */

static enum fu_key desktop_key(int k)
{
    if (k >= KEY_ZERO && k <= KEY_NINE)
        return (enum fu_key)(FK_0 + (k - KEY_ZERO));
    if (k >= KEY_KP_0 && k <= KEY_KP_9)
        return (enum fu_key)(FK_0 + (k - KEY_KP_0));
    switch (k) {
    case KEY_ENTER: case KEY_KP_ENTER: return FK_ENTER;
    case KEY_ESCAPE: case KEY_BACKSPACE: return FK_ESC;
    case KEY_UP: return FK_UP;
    case KEY_DOWN: return FK_DOWN;
    case KEY_LEFT: return FK_LEFT;
    case KEY_RIGHT: return FK_RIGHT;
    default: return FK_NONE;
    }
}

/* ---------------------------------------------------------------- main */

static void usage(FILE *f)
{
    fprintf(f,
"usage: fart-field-ui [options]\n"
"  -s, --socket PATH     fartd control socket (/run/fart/fartd.ctl)\n"
"      --status PATH     logger status file, for the session only\n"
"                        (/run/fart-field/status.json); battery and GNSS\n"
"                        come from linht-chargerd and linht-gnssd (D-Bus)\n"
"      --session PATH    logger session link (/var/lib/fart-field/current)\n"
"      --fallback PATH   event file if no session\n"
"                        (/var/lib/fart-field/ui-events.jsonl)\n"
"      --input DEV       keypad evdev device (default: by name\n"
"                        \"matrix-keypad\")\n"
"      --iface NAME      radio interface for ping (radio0)\n"
"      --ping-cmd CMD    ping program (ping)\n"
"      --desktop         window and PC keyboard instead of evdev\n"
"      --keys LIST       scripted keys: enter,esc,up,down,left,right,\n"
"                        star,hash,0..9, sleep:SECONDS\n"
"      --key-delay S     seconds between scripted keys (0.3)\n"
"      --screenshot PNG  after the scripted keys save the screen, exit\n"
"      --shot-dir DIR    SIGUSR1 saves DIR/fart-field-ui-N.png (/tmp)\n"
"      --side-ping-count N  echoes of the ping of the side menu (3)\n"
"      --pa-start CMD    start the PA test, %%s = dry|real\n"
"                        (systemctl start --no-block fart-pa-test@%%s.service)\n"
"      --pa-stop CMD     stop it (systemctl stop --no-block\n"
"                        fart-pa-test@dry.service fart-pa-test@real.service)\n"
"      --pa-dir DIR      its status, confirm and stop files\n"
"                        (/run/fart-patest)\n"
"      --ft-start CMD    start the field test, %%s = quick|full\n"
"                        (systemctl start --no-block\n"
"                        fart-field-test@%%s.service)\n"
"      --ft-stop CMD     stop it\n"
"      --ft-dir DIR      its status, results, antenna and stop files\n"
"                        (/run/fart-ftest)\n"
"      --ft-conf FILE    its configuration (/etc/fart/field-test.conf;\n"
"                        also its sound card for the tones)\n"
"      --radio-ini FILE  settings of the SET screen, included by\n"
"                        fartd.ini (/etc/fart/radio.ini)\n"
"      --m33-shm PATH, --m33-fw PATH  SET, Backend offers linht-m33 when\n"
"                        both exist (/proc/device-tree/reserved-memory/\n"
"                        m33-shm@a4220000, /lib/firmware/fart-m33.elf)\n"
"      --fartd-ini FILE  fartd.ini: radio keys of its sample rate\n"
"                        (/etc/fart/fartd.ini)\n"
"      --ui-conf FILE    volume, tone, search offsets, link peer\n"
"                        (/var/lib/fart-field/ui.conf)\n"
"      --link-conf FILE  link mode configuration (/etc/fart/link.conf)\n"
"      --link-on-cmd CMD, --link-off-cmd CMD  start and stop the link\n"
"                        mode (/opt/fart/bin/fart-link on|off)\n"
"      --charger-cmd CMD apply the Charger key of SET to a running link\n"
"                        mode (/opt/fart/bin/fart-link charger)\n"
"      --link-status FILE  its status (/run/fart-link/status.json)\n"
"      --link-state FILE the link of the UI is on (runtime file,\n"
"                        /run/fart-field-ui/link)\n"
"      --restart-cmd CMD restart fartd (systemctl reset-failed and\n"
"                        restart --no-block fartd.service)\n"
"      --role-ini FILE   the role of SET, included by fartd.ini\n"
"                        (/etc/fart/role.ini)\n"
"      --role-cmd CMD    apply a new role.ini: the USB network of the role\n"
"                        and the restart of fartd\n"
"                        (/opt/fart/bin/fart-mode role-apply)\n"
"      --keygen-cmd CMD  fart-keygen, for a new key of the station\n"
"                        (/opt/fart/bin/fart-keygen)\n"
"      --exit-cmd CMD    ESC on a tab asks, runs CMD (it stops fartd) and\n"
"                        ends the UI, for a menu that started it\n"
"                        (default: none, ESC does nothing there)\n"
"      --restart-s S     fartd must be back within S seconds, else the\n"
"                        old settings come back (30)\n"
"      --fartd-err-cmd CMD  last error line of fartd (journalctl)\n"
"      --no-led          do not drive the green LED\n"
"      --uptime FILE, --loadavg FILE  the info page of STA (/proc/uptime,\n"
"                        /proc/loadavg; \"\" = none)\n"
"      --version-file FILE  version of FART (/opt/fart/VERSION)\n"
"      --rtc-mark FILE   made by rtc1-hctosys.service when it set the clock\n"
"                        at boot (/run/rtc1-hctosys; \"\" = none)\n"
"      --backlight DIR   PWM class directory with the chips of the display\n"
"                        and keypad backlight, TPM3 424e0000.pwm and TPM4\n"
"                        424f0000.pwm (\"auto\": /sys/class/pwm; \"\" = none)\n"
"      --cpu-temp FILE   CPU temperature, millidegrees (\"\" = none;\n"
"                        /sys/class/thermal/thermal_zone0/temp)\n"
"      --proc-stat FILE  CPU load per core (/proc/stat; \"\" = none)\n"
"      --net-dir DIR     bytes of the radio interface\n"
"                        (DIR/IFACE/statistics, /sys/class/net)\n"
"      --band HZ:HZ      transmit band (430000000:440000000)\n"
"      --player CMD      tone player, %%s = ALSA device (aplay -q -t raw\n"
"                        -f S16_LE -r 16000 -c 1 -D %%s -)\n"
"      --no-tone         no aiming tone\n"
"      --guard-ms MS     keys ignored after a burst with the PA (50)\n"
"\n"
"Scripted keys also take sidedown, sideup (the side button), pttdown\n"
"and pttup (the PTT), enterdown and enterup (ENTER held).\n");
}

int main(int argc, char **argv)
{
    static struct ctx c;
    static const struct option lo[] = {
        { "socket", 1, 0, 's' }, { "status", 1, 0, 1 },
        { "session", 1, 0, 2 }, { "fallback", 1, 0, 3 },
        { "font", 1, 0, 4 }, { "input", 1, 0, 5 }, { "iface", 1, 0, 6 },
        { "ping-cmd", 1, 0, 7 }, { "desktop", 0, 0, 8 },
        { "keys", 1, 0, 9 }, { "screenshot", 1, 0, 10 },
        { "shot-dir", 1, 0, 11 }, { "key-delay", 1, 0, 12 },
        { "side-ping-count", 1, 0, 13 }, { "pa-start", 1, 0, 14 },
        { "pa-stop", 1, 0, 15 }, { "pa-dir", 1, 0, 16 },
        { "ft-start", 1, 0, 17 }, { "ft-stop", 1, 0, 18 },
        { "ft-dir", 1, 0, 19 }, { "ft-conf", 1, 0, 20 },
        { "radio-ini", 1, 0, 21 }, { "ui-conf", 1, 0, 22 },
        { "restart-cmd", 1, 0, 23 }, { "band", 1, 0, 24 },
        { "player", 1, 0, 25 }, { "no-tone", 0, 0, 26 },
        { "guard-ms", 1, 0, 27 }, { "fartd-ini", 1, 0, 28 },
        { "link-conf", 1, 0, 29 }, { "link-on-cmd", 1, 0, 30 },
        { "link-off-cmd", 1, 0, 31 }, { "link-status", 1, 0, 32 },
        { "link-state", 1, 0, 33 }, { "restart-s", 1, 0, 34 },
        { "fartd-err-cmd", 1, 0, 35 }, { "no-led", 0, 0, 36 },
        { "cpu-temp", 1, 0, 38 }, { "proc-stat", 1, 0, 39 },
        { "net-dir", 1, 0, 40 }, { "charger-cmd", 1, 0, 41 },
        { "keygen-cmd", 1, 0, 42 }, { "backlight", 1, 0, 43 },
        { "rtc-mark", 1, 0, 44 }, { "uptime", 1, 0, 45 },
        { "loadavg", 1, 0, 46 }, { "version-file", 1, 0, 47 },
        { "role-ini", 1, 0, 48 }, { "role-cmd", 1, 0, 49 },
        { "m33-shm", 1, 0, 50 }, { "m33-fw", 1, 0, 51 },
        { "exit-cmd", 1, 0, 52 },
        { "help", 0, 0, 'h' }, { 0, 0, 0, 0 },
    };
    struct opts *o = &c.o;
    char keys[512] = "", *kp = NULL;
    int kfd = -1, opt, shot_no = 0;
    bool lit = false;
    double next_key = 0;

    o->socket = getenv("FART_FIELD_UI_SOCKET") ? getenv("FART_FIELD_UI_SOCKET")
                                               : "/run/fart/fartd.ctl";
    o->status = "/run/fart-field/status.json";
    o->session = "/var/lib/fart-field/current";
    o->fallback = "/var/lib/fart-field/ui-events.jsonl";
    o->iface = "radio0";
    o->ping_cmd = "ping";
    o->shot_dir = "/tmp";
    o->key_delay = 0.3;
    o->side_ping_count = 3;
    o->pa_start = "systemctl start --no-block fart-pa-test@%s.service";
    o->pa_stop = "systemctl stop --no-block fart-pa-test@dry.service "
                 "fart-pa-test@real.service";
    o->pa_dir = "/run/fart-patest";
    o->ft_start = "systemctl start --no-block fart-field-test@%s.service";
    o->ft_stop = "systemctl stop --no-block fart-field-test@quick.service "
                 "fart-field-test@full.service";
    o->ft_dir = "/run/fart-ftest";
    o->ft_conf = "/etc/fart/field-test.conf";
    o->radio_ini = "/etc/fart/radio.ini";
    o->ui_conf = "/var/lib/fart-field/ui.conf";
    o->fartd_ini = "/etc/fart/fartd.ini";
    o->link_conf = "/etc/fart/link.conf";
    o->link_on_cmd = "/opt/fart/bin/fart-link on";
    o->link_off_cmd = "/opt/fart/bin/fart-link off";
    o->charger_cmd = "/opt/fart/bin/fart-link charger";
    o->link_status = "/run/fart-link/status.json";
    o->link_state = "/run/fart-field-ui/link";
    o->restart_cmd = "systemctl reset-failed fartd.service 2>/dev/null; "
                     "systemctl restart --no-block fartd.service";
    o->keygen_cmd = "/opt/fart/bin/fart-keygen";
    o->role_ini = "/etc/fart/role.ini";
    o->role_cmd = "/opt/fart/bin/fart-mode role-apply";
    /* what fart-mode radio-owner needs for linht-m33 (m33_take) */
    o->m33_shm = "/proc/device-tree/reserved-memory/m33-shm@a4220000";
    o->m33_fw = "/lib/firmware/fart-m33.elf";
    o->restart_s = 30;
    o->cpu_temp = "/sys/class/thermal/thermal_zone0/temp";
    o->proc_stat = "/proc/stat";
    o->net_dir = "/sys/class/net";
    /* the last error of fartd itself ("... fartd[NAME] error: TEXT"),
     * without quoted commands; else the last line of systemd */
    o->fartd_err_cmd = "journalctl -u fartd.service -n 40 -o cat "
                       "--no-pager 2>/dev/null | "
                       "awk '/\\] error: /{e=$0} /Failed/{f=$0} "
                       "END{print (e != \"\" ? e : f)}' | "
                       "sed -E 's/.*\\] error: //; s/\"[^\"]*\" ?//g'";
    o->player = "exec aplay -q -t raw -f S16_LE -r 16000 -c 1 -D %s - "
                "2>/dev/null";
    o->band_lo = 430e6;
    o->band_hi = 440e6;
    o->guard_ms = 50;
    o->backlight = "auto";
    o->rtc_mark = "/run/rtc1-hctosys";
    o->uptime = "/proc/uptime";
    o->loadavg = "/proc/loadavg";
    o->version_file = "/opt/fart/VERSION";
#ifdef FU_DESKTOP
    o->desktop = true;
#endif
    while ((opt = getopt_long(argc, argv, "s:h", lo, NULL)) != -1) {
        switch (opt) {
        case 's': o->socket = optarg; break;
        case 1: o->status = optarg; break;
        case 2: o->session = optarg; break;
        case 3: o->fallback = optarg; break;
        case 4: break;             /* --font: old option, the font is built in */
        case 5: o->input = optarg; break;
        case 6: o->iface = optarg; break;
        case 7: o->ping_cmd = optarg; break;
        case 8: o->desktop = true; break;
        case 9: o->keys = optarg; break;
        case 10: o->screenshot = optarg; break;
        case 11: o->shot_dir = optarg; break;
        case 12: o->key_delay = atof(optarg); break;
        case 13: o->side_ping_count = atoi(optarg); break;
        case 14: o->pa_start = optarg; break;
        case 15: o->pa_stop = optarg; break;
        case 16: o->pa_dir = optarg; break;
        case 17: o->ft_start = optarg; break;
        case 18: o->ft_stop = optarg; break;
        case 19: o->ft_dir = optarg; break;
        case 20: o->ft_conf = optarg; break;
        case 21: o->radio_ini = optarg; break;
        case 22: o->ui_conf = optarg; break;
        case 23: o->restart_cmd = optarg; break;
        case 24:
            if (sscanf(optarg, "%lf:%lf", &o->band_lo, &o->band_hi) != 2 ||
                o->band_hi <= o->band_lo) {
                usage(stderr);
                return 2;
            }
            break;
        case 25: o->player = optarg; break;
        case 26: o->no_tone = true; break;
        case 27: o->guard_ms = atof(optarg); break;
        case 28: o->fartd_ini = optarg; break;
        case 29: o->link_conf = optarg; break;
        case 30: o->link_on_cmd = optarg; break;
        case 31: o->link_off_cmd = optarg; break;
        case 32: o->link_status = optarg; break;
        case 33: o->link_state = optarg; break;
        case 34: o->restart_s = atof(optarg); break;
        case 35: o->fartd_err_cmd = optarg; break;
        case 36: o->no_led = true; break;
        case 38: o->cpu_temp = optarg; break;
        case 39: o->proc_stat = optarg; break;
        case 40: o->net_dir = optarg; break;
        case 41: o->charger_cmd = optarg; break;
        case 42: o->keygen_cmd = optarg; break;
        case 43: o->backlight = optarg; break;
        case 44: o->rtc_mark = optarg; break;
        case 45: o->uptime = optarg; break;
        case 46: o->loadavg = optarg; break;
        case 47: o->version_file = optarg; break;
        case 48: o->role_ini = optarg; break;
        case 49: o->role_cmd = optarg; break;
        case 50: o->m33_shm = optarg; break;
        case 51: o->m33_fw = optarg; break;
        case 52: o->exit_cmd = optarg; break;
        case 'h': usage(stdout); return 0;
        default: usage(stderr); return 2;
        }
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGUSR1, on_signal);
    signal(SIGPIPE, SIG_IGN);

    if (!o->desktop) {
        kfd = fu_input_open(o->input, "matrix-keypad");
        if (kfd < 0) {
            fprintf(stderr, "fart-field-ui: no keypad device\n");
            return 1;
        }
    }
    if (o->keys) {
        snprintf(keys, sizeof(keys), "%s", o->keys);
        kp = keys;
    }

    fu_input_set_raw(on_raw);
    fu_input_set_guard(on_guard);
    fu_ctl_init(&c.ctl, o->socket);
    fu_app_init(&c.app);
    c.app.can_exit = o->exit_cmd && o->exit_cmd[0];
    wf_host = wf_host_ops;
    wf_host.user = &c;
    fu_wfa_init(&c.app.wf, &wf_host);
    fu_model_init(&c.st);
    if (o->side_ping_count >= 1 && o->side_ping_count <= 100)
        c.app.side_ping_count = o->side_ping_count;
    fu_pinger_init(&c.pinger);
    fu_pinger_init(&c.probe);
    fu_btn_init(&c.ptt, FU_PTT_LONG_S);
    fu_btn_init(&c.side, FU_PA_HOLD_S);
    /* found now, written only when the backlight goes off the first time:
     * with "never" the UI leaves it as the image set it */
    fu_backlight_open(&c.bl, o->backlight);
    fu_bl_press(&c.app, mono());   /* the start counts as a press */
    if (!o->desktop || getenv("FART_FIELD_UI_BUS"))
        fu_bus_open();
    c.hello_set = -1;
    c.log_where = "";
    c.pa_level = -1;
    c.app.band_lo_hz = o->band_lo;
    c.app.band_hi_hz = o->band_hi;
    /* SET, Backend offers linht-m33 only when the unit can run it */
    if (access(o->m33_shm, F_OK) != 0)
        snprintf(c.app.m33_why, sizeof(c.app.m33_why), "no m33-shm region");
    else if (access(o->m33_fw, F_OK) != 0)
        snprintf(c.app.m33_why, sizeof(c.app.m33_why), "no fart-m33.elf");
    {
        /* link.conf is about 3 kB with its comments: ui_link and charge
         * are near the end */
        static char b[8192];

        if (read_small(o->ui_conf, b, sizeof(b)))
            fu_uiconf_parse(&c.app.uc, b);
        if (read_small(o->link_conf, b, sizeof(b)))
            fu_linkconf_parse(&c.app.lc, b);
        role_load(&c);
        c.app.peer.addr = c.app.uc.peer;
        c.app.peer.rx_frames = -1;
        /* The link of a UI that ended while it was on (a restart of the
         * UI): on again. After a boot the file is gone: link off. */
        if (access(o->link_state, F_OK) == 0)
            fu_link_set(&c.app.link, true, mono());
    }
    /* The tone uses the sound card of the field test. */
    {
        static char card[8] = "0", dev[64] = "plughw:0,0";
        char v[64];

        if (conf_value(o->ft_conf, "sound_card", v, sizeof(v)))
            snprintf(card, sizeof(card), "%.7s", v);
        if (conf_value(o->ft_conf, "sound_device", v, sizeof(v)))
            snprintf(dev, sizeof(dev), "%s", v);
        snprintf(c.tone_state, sizeof(c.tone_state),
                 "/tmp/fart-field-ui-mixer-%s.state", card);
        c.tone.card = card;
        c.tone.device = dev;
        c.tone.state_file = c.tone_state;
        c.tone.player = o->player;
        c.tone.mixer = !o->desktop;
    }

    SetTraceLogLevel(LOG_WARNING);
    InitWindow(FU_W, FU_H, "FART field UI");
    fu_ui_init();

    {
        double now = mono();
        struct fu_event e;
        poll_fartd(&c, now);
        /* the CPU load needs two samples: the first one now */
        {
            static char ps[4096];

            if (o->proc_stat[0] && read_small(o->proc_stat, ps, sizeof(ps))) {
                fu_cpu_update(&c.cpu, ps);
                usleep(200000);
            }
        }
        field_read(&c);
        load_profiles(&c);
        {
            char b[512];

            if (read_small(o->version_file, b, sizeof(b)))
                fu_kv_value(b, "version", c.version, sizeof(c.version));
        }
        {
            char d[128];
            snprintf(d, sizeof(d), "%s", o->link_state);
            if (strrchr(d, '/')) {
                *strrchr(d, '/') = '\0';
                mkdir(d, 0755);
            }
        }
        ev_begin(&e, "ui_start");
        if (c.fartd_ok)
            fu_event_str(&e, "callsign", c.st.callsign);
        fu_event_str(&e, "role", fu_role_name[c.app.rc.role]);
        fu_event_bool(&e, "fartd", c.fartd_ok);
        ev_send(&c, &e);
        c.next_poll = now + 1;
        c.next_status = now + 2;
        /* A field test that runs (the UI restarted, or the unit was left
         * alone): show it at once. */
        ft_read(&c);
        if (c.app.ft.valid && !fu_ftest_final(&c.app.ft)) {
            c.app.ft_active = true;
            c.app.tab = FS_TEST;
            c.app.screen = FS_FT_RUN;
        }
        c.app.ft_pa_conf = ft_conf_pa(o->ft_conf);
        fartd_pa_read(&c);
        next_key = now + o->key_delay;
        /* The transmitter and the HELLO interval follow the link (off
         * after a boot), the fast HELLOs of an earlier UI end. */
        fu_app_refresh(&c.app, &c.st);
        link_service(&c, now);
        if (c.fartd_ok && !testing(&c))
            fartd_new(&c, now);
        link_status_read(&c);
        /* a restart of the UI while the link is on: the laptop network
         * again (a no-op when it runs) */
        net_apply(&c, now);
    }

    while (running) {
        double now = mono();
        struct keyctx kc = { &c, now, false };
        struct pollfd pf[4];
        int npf = 0, timeout;
        double wake = c.next_poll < c.next_status ? c.next_poll
                                                  : c.next_status;
        const char *shot = NULL;
        char shot_path[256];

        if (c.app.toast[0] && c.app.toast_until > now &&
            c.app.toast_until < wake)
            wake = c.app.toast_until;
        if ((c.app.aim || c.app.search.on) && c.next_fast < wake)
            wake = c.next_fast > now ? c.next_fast : now;
        if (kp && next_key < wake)
            wake = next_key;
        if (fu_bl_wait(&c.app, now) >= 0 && now + fu_bl_wait(&c.app, now) < wake)
            wake = now + fu_bl_wait(&c.app, now);
        if (fu_side_wait(&c.ptt, now) >= 0 &&
            now + fu_side_wait(&c.ptt, now) < wake)
            wake = now + fu_side_wait(&c.ptt, now);
        if (!o->no_led && fu_led_next(&c.app.link, now) >= 0 &&
            now + fu_led_next(&c.app.link, now) < wake)
            wake = now + fu_led_next(&c.app.link, now) + 0.002;
        if (c.enter_down && c.app.screen == FS_PA_HOLD &&
            c.enter_t + FU_PA_UNLOCK_S < wake)
            wake = c.enter_t + FU_PA_UNLOCK_S > now ?
                   c.enter_t + FU_PA_UNLOCK_S : now;
        /* a change that came due while the last pass was drawing */
        if (!o->no_led && c.led_on != fu_led_green(&c.app.link, now))
            wake = now;
        if (fu_tone_running() && !c.app.aim && now + 0.2 < wake)
            wake = now + 0.2;          /* the end of a beep */
        if (c.app.overlay[0] && c.app.overlay_until > now &&
            c.app.overlay_until < wake)
            wake = c.app.overlay_until;
        if (c.listen_until > 0 && c.next_listen < wake)
            wake = c.next_listen > now ? c.next_listen : now;
        if (fu_wfa_next(&c.app.wf) < wake)
            wake = fu_wfa_next(&c.app.wf) > now ? fu_wfa_next(&c.app.wf)
                                                : now;
        if (c.app.pa_active && c.next_pa < wake)
            wake = c.next_pa > now ? c.next_pa : now;
        if ((c.app.ft_active || c.app.screen == FS_FT_RUN) && c.next_ft < wake)
            wake = c.next_ft > now ? c.next_ft : now;
        if ((c.app.pa_active || c.app.ft_active) && c.side.down &&
            c.side.t_down + FU_PA_HOLD_S < wake)
            wake = c.side.t_down + FU_PA_HOLD_S > now ?
                   c.side.t_down + FU_PA_HOLD_S : now;
        timeout = wake > now ? (int)((wake - now) * 1000) + 1 : 0;
        if (o->desktop && timeout > 33)
            timeout = 33;
        if (kfd >= 0) {
            pf[npf].fd = kfd;
            pf[npf++].events = POLLIN;
        }
        if (c.pinger.fd >= 0) {
            pf[npf].fd = c.pinger.fd;
            pf[npf++].events = POLLIN;
        }
        if (c.probe.fd >= 0) {
            pf[npf].fd = c.probe.fd;
            pf[npf++].events = POLLIN;
        }
        if (fu_bus_fd() >= 0) {
            pf[npf].fd = fu_bus_fd();
            pf[npf++].events = POLLIN;
        }
        if (poll(pf, (nfds_t)npf, timeout) < 0 && errno != EINTR)
            break;
        now = mono();
        kc.now = now;

        if (kfd >= 0 && fu_input_read(kfd, on_key, on_btn, &kc) < 0) {
            fprintf(stderr, "fart-field-ui: keypad read error\n");
            break;
        }
        if (o->desktop) {
            int k;
            PollInputEvents();
            if (WindowShouldClose())
                break;
            while ((k = GetKeyPressed()) != 0)
                on_key(desktop_key(k), &kc);
            /* S on the PC keyboard = side button. */
            if (IsKeyPressed(KEY_S))
                on_side(1, &kc);
            if (IsKeyReleased(KEY_S))
                on_side(0, &kc);
            /* ENTER held: the PA unlock */
            if (IsKeyPressed(KEY_ENTER)) {
                c.enter_down = true;
                c.enter_t = now;
            }
            if (IsKeyReleased(KEY_ENTER))
                c.enter_down = false;
            /* P = PTT */
            if (IsKeyPressed(KEY_P))
                on_ptt(1, &kc);
            if (IsKeyReleased(KEY_P))
                on_ptt(0, &kc);
        }
        if (kp && now >= next_key) {
            char *tok = strsep(&kp, ",");
            next_key = now + o->key_delay;
            if (tok && !strncmp(tok, "sleep:", 6))
                next_key = now + atof(tok + 6);
            else if (tok && !strcmp(tok, "sidedown"))
                on_side(1, &kc);
            else if (tok && !strcmp(tok, "sideup"))
                on_side(0, &kc);
            else if (tok && !strcmp(tok, "enterdown")) {
                c.enter_down = true;
                c.enter_t = now;
                on_key(FK_ENTER, &kc);
            } else if (tok && !strcmp(tok, "enterup"))
                c.enter_down = false;
            else if (tok && !strcmp(tok, "pttdown"))
                on_ptt(1, &kc);
            else if (tok && !strcmp(tok, "pttup"))
                on_ptt(0, &kc);
            else if (tok)
                on_key(fu_key_from_name(tok), &kc);
            if (!kp && !(tok && !strncmp(tok, "sleep:", 6)))
                next_key = now + 1.2; /* let one poll land, then shoot */
        }
        on_ptt_event(&kc, fu_side_tick(&c.ptt, now));
        /* a backlight that cannot be switched stays on, and no press is
         * dropped for it; the next try comes after the same time */
        if (fu_bl_tick(&c.app, now) && !bl_apply(&c, false))
            fu_bl_press(&c.app, now);
        if (c.enter_down && !c.app.keylock &&
            now - c.enter_t >= FU_PA_UNLOCK_S &&
            fu_app_enter_held(&c.app, now))
            kc.redraw = true;
        if (fu_pa_real_running(&c.app) && !c.pa_stop_sent &&
            fu_pa_hold(&c.side, now)) {
            pa_stop(&c, now, "side button held");
            kc.redraw = true;
        }
        if (fu_ft_running(&c.app) && !c.ft_stop_sent &&
            fu_pa_hold(&c.side, now)) {
            ft_stop(&c, now, "side button held");
            kc.redraw = true;
        }
        if (listen_service(&c, now))
            kc.redraw = true;
        ping_service(&c, now);
        probe_service(&c, now);
        quiet_service(&c, now);
        if (fu_bus_process())          /* the fix of the GNSS changed */
            c.next_status = now;

        if (now >= c.next_poll ||
            ((c.app.aim || c.app.search.on) && now >= c.next_fast)) {
            /* 0.3 s while aiming or searching: the tone follows quickly */
            poll_fartd(&c, now);
            if (c.fartd_ok && c.st.pid != c.set_pid && !testing(&c))
                fartd_new(&c, now);
            else
                link_tx_enforce(&c, now);
            if (!c.fartd_ok)
                c.hello_set = -1;
            fu_app_refresh(&c.app, &c.st);
            link_service(&c, now);
            busy_service(&c);
            perf_service(&c, now);
            restart_service(&c, now);
            search_service(&c, now);
            tone_update(&c);
            c.next_poll = now + 1.0;
            c.next_fast = now + 0.3;
        }
        if (c.app.busy[0] && now >= c.app.busy_until)
            c.app.busy[0] = '\0';
        /* the waterfall collects its rows also while the backlight is
         * off, and keeps the watchdog of fartd fed */
        if (fu_wfa_tick(&c.app.wf, now))
            kc.redraw = true;
        if ((c.app.pa_active || c.app.screen == FS_PA_RUN) &&
            now >= c.next_pa) {
            pa_read(&c);
            c.next_pa = now + 0.5;
        }
        if ((c.app.ft_active || c.app.screen == FS_FT_RUN) &&
            now >= c.next_ft) {
            ft_read(&c);
            c.next_ft = now + 0.5;
        }
        if (c.app.screen == FS_FT_MENU || c.app.screen == FS_FT_ROLE ||
            c.app.screen == FS_FT_ASK)
            c.app.ft_pa_conf = ft_conf_pa(o->ft_conf);
        if (now >= c.next_status) {
            field_read(&c);
            link_status_read(&c);
            net_apply(&c, now);
            c.next_status = now + 2.0;
        }
        if (c.app.toast[0] && now >= c.app.toast_until)
            c.app.toast[0] = '\0';
        if (c.app.overlay[0] && now >= c.app.overlay_until)
            c.app.overlay[0] = '\0';

        if (!o->no_led) {
            c.led_on = fu_led_green(&c.app.link, now);
            fu_led_set(c.led_on);
        }
        if (fu_tone_running() && !c.app.aim && !fu_tone_beep_busy())
            fu_tone_stop();

        if (shot_request) {
            shot_request = 0;
            snprintf(shot_path, sizeof(shot_path), "%s/fart-field-ui-%d.png",
                     o->shot_dir, shot_no++);
            shot = shot_path;
        }
        if (o->screenshot && !kp && now >= next_key)
            shot = o->screenshot;

        {
            struct fu_view v = {
                .app = &c.app, .st = &c.st, .field = &c.field,
                .fartd_ok = c.fartd_ok, .tx_now = c.tx_now, .now = now,
                .log_where = c.log_where, .cpu = &c.cpu,
                .version = c.version,
            };

            /* With the backlight off nobody sees a frame: none is drawn
             * until it is on again, and then one only if the screen
             * changed in the meantime (fu_ui_draw() compares with the
             * frame on the display). */
            if ((!c.app.bl_off || shot) && fu_ui_draw(&v, shot) && shot)
                fprintf(stderr, "fart-field-ui: screenshot %s\n", shot);
        }
        /* The menu before this UI can leave the display dark, so that the
         * change does not flash: lit with the first frame on it. */
        if (!lit) {
            lit = true;
            if (fu_backlight_dark(&c.bl))
                bl_apply(&c, true);
        }
        if (c.leaving) {
            struct fu_event e;
            int rc = system(o->exit_cmd);

            ev_begin(&e, "ui_exit");
            fu_event_bool(&e, "ok", rc == 0);
            ev_send(&c, &e);
            break;
        }
        if (o->screenshot && shot == o->screenshot)
            break;
    }

    if (c.app.test.state == TS_RUNNING && c.app.test.kind == FT_PERF)
        perf_stop(&c, false, "ui stopped", mono());
    if (c.app.search.on)
        search_set(&c, false, mono());
    if (c.app.aim)
        aim_set(&c, false, mono());
    fu_tone_stop();
    if (c.app.can_exit)
        bl_apply(&c, false);   /* the menu lights it with its first frame */
    else if (c.bl.state == 0)
        bl_apply(&c, true);    /* else it stays dark for the next program */
    if (!o->no_led)
        fu_led_close();
    fu_pinger_kill(&c.pinger);
    fu_pinger_kill(&c.probe);
    fu_bus_close();
    if (c.app.test.state == TS_RUNNING && c.app.test.kind == FT_PING) {
        fu_ping_end(&c.app.test, false, "ui stopped");
        ping_result(&c);
    }
    fu_ui_close();
    CloseWindow();
    fu_ctl_close(&c.ctl);
    if (kfd >= 0)
        close(kfd);
    return 0;
}
