/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fart-pa-test: standalone PA test of the LinHT (see patest.h and
 * the operator's manual, chapter "The LinHT hardware", section "Standalone
 * PA test in detail"). Runs on the transmitting unit, on
 * its battery, without a PC. Starts its own fartd for each run of the
 * schedule (configuration in --run-dir, control socket there too, so the
 * field UI cannot change the level), sends the bursts, reads the battery
 * from linht-chargerd, the CPU temperature and the PA enable line, stops
 * on the rules of patest_abort.c, and always ends with the safe exit.
 *
 *   fart-pa-test --mode dry            whole schedule, PA never enabled
 *   fart-pa-test --mode real ...       PA steps (needs the confirmation)
 *   fart-pa-test --print-schedule [--json]   plan only, no hardware
 *
 * Stop: SIGTERM, SIGINT, SIGHUP (systemctl stop, the field UI), or the
 * file RUN_DIR/stop.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "fart/phy.h"
#include "json.h"
#include "patest.h"

#define MPDU_OVERHEAD 32       /* MAC header, callsign field, CRC (estimate) */

struct cfg {
    const char *base, *fartd, *helper, *pa_safe, *chargerd, *cpu_temp, *run_dir;
    const char *log_root, *confirm;
    bool confirmed, allow_usb, print, json;
};

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

/* ------------------------------------------------------------ helpers */

static double mono(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + 1e-9 * (double)t.tv_nsec;
}

static double airtime_ms(int profile, int size)
{
    const struct fart_phy_profile *pr = fart_phy_profile_get(
        (uint32_t)profile);
    struct fart_phy_config pc;
    fart_phy_t *phy;
    double ms;

    if (!pr)
        return NAN;
    memset(&pc, 0, sizeof(pc));
    pc.profile = (uint32_t)profile;
    phy = fart_phy_create(&pc);
    if (!phy)
        return NAN;
    ms = 1000.0 * (double)phy->ops->airtime(phy, (size_t)size + MPDU_OVERHEAD)
         / pr->sample_rate;
    phy->ops->destroy(phy);
    return ms;
}

/* Whole file; reads until EOF, because debugfs and sysfs report a size
 * of 0 or 4096 that is not the length of the text. */
static char *read_file(const char *path)
{
    FILE *f = fopen(path, "r");
    size_t cap = 4096, n = 0, r;
    char *b;

    if (!f)
        return NULL;
    b = malloc(cap + 1);
    while (b && (r = fread(b + n, 1, cap - n, f)) > 0) {
        n += r;
        if (n == cap) {
            char *nb = cap < (8u << 20) ? realloc(b, 2 * cap + 1) : NULL;

            if (!nb) {
                free(b);
                b = NULL;
                break;
            }
            b = nb;
            cap *= 2;
        }
    }
    if (b)
        b[n] = '\0';
    fclose(f);
    return b;
}

static int write_file(const char *path, const char *text)
{
    char tmp[512];
    FILE *f;

    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    f = fopen(tmp, "w");
    if (!f)
        return -1;
    fputs(text, f);
    if (fclose(f) != 0)
        return -1;
    return rename(tmp, path);
}

static int run_wait(const char *path, char *const argv[])
{
    pid_t pid = fork();
    int st;

    if (pid < 0)
        return -1;
    if (pid == 0) {
        execv(path, argv);
        _exit(127);
    }
    while (waitpid(pid, &st, 0) < 0)
        if (errno != EINTR)
            return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* ------------------------------------------------------------ the unit */

struct real {
    struct cfg c;
    char log_dir[256], ctl_path[300];
    FILE *events, *steps, *tele, *flog;
    pid_t fartd;
    int out_fd;
    char obuf[4096];
    size_t olen;
};

static double r_now(void *u)
{
    (void)u;
    return mono();
}

static bool r_stopreq(void *u)
{
    struct real *r = u;
    char p[320];

    snprintf(p, sizeof(p), "%s/stop", r->c.run_dir);
    return g_stop || access(p, F_OK) == 0;
}

static bool r_sleep(void *u, double t)
{
    for (;;) {
        double now = mono(), d;
        struct timespec ts;

        if (r_stopreq(u))
            return true;
        if (now >= t)
            return false;
        d = t - now > 0.05 ? 0.05 : t - now;
        ts.tv_sec = 0;
        ts.tv_nsec = (long)(d * 1e9);
        nanosleep(&ts, NULL);
    }
}

static int r_start(void *u, int run, const char *ini, char *err, size_t len)
{
    struct real *r = u;
    char path[320], copy[320];
    int pfd[2];

    snprintf(path, sizeof(path), "%s/fartd.ini", r->c.run_dir);
    snprintf(copy, sizeof(copy), "%s/fartd-run%02d.ini", r->log_dir, run);
    if (write_file(path, ini) != 0 || write_file(copy, ini) != 0) {
        snprintf(err, len, "cannot write %s: %s", path, strerror(errno));
        return -1;
    }
    if (pipe2(pfd, O_CLOEXEC) != 0) {
        snprintf(err, len, "pipe: %s", strerror(errno));
        return -1;
    }
    r->fartd = fork();
    if (r->fartd < 0) {
        snprintf(err, len, "fork: %s", strerror(errno));
        return -1;
    }
    if (r->fartd == 0) {
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        execl(r->c.fartd, "fartd", "-c", path, (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    r->out_fd = pfd[0];
    fcntl(r->out_fd, F_SETFL, O_NONBLOCK);
    r->olen = 0;
    return 0;
}

static bool r_alive(void *u)
{
    struct real *r = u;
    int st;

    if (r->fartd <= 0)
        return false;
    if (waitpid(r->fartd, &st, WNOHANG) == r->fartd) {
        r->fartd = 0;
        return false;
    }
    return true;
}

static int r_line(void *u, char *line, size_t len)
{
    struct real *r = u;
    char *nl;

    if (r->out_fd >= 0 && r->olen < sizeof(r->obuf) - 1) {
        ssize_t n = read(r->out_fd, r->obuf + r->olen,
                         sizeof(r->obuf) - 1 - r->olen);
        if (n > 0)
            r->olen += (size_t)n;
    }
    r->obuf[r->olen] = '\0';
    nl = strchr(r->obuf, '\n');
    if (!nl) {
        if (r->olen < sizeof(r->obuf) - 1)
            return 0;
        nl = r->obuf + r->olen - 1;   /* overlong line: cut it */
    }
    *nl = '\0';
    {
        size_t k = strlen(r->obuf);

        if (k >= len)
            k = len - 1;
        memcpy(line, r->obuf, k);
        line[k] = '\0';
    }
    if (r->flog) {
        fprintf(r->flog, "%s\n", r->obuf);
        fflush(r->flog);
    }
    r->olen -= (size_t)(nl + 1 - r->obuf);
    memmove(r->obuf, nl + 1, r->olen);
    return 1;
}

static int r_stop(void *u)
{
    struct real *r = u;
    char line[512];

    if (r->fartd > 0) {
        kill(r->fartd, SIGTERM);
        for (int i = 0; i < 160 && r_alive(r); i++) {
            struct timespec ts = { 0, 50000000 };

            nanosleep(&ts, NULL);
        }
        if (r->fartd > 0) {
            kill(r->fartd, SIGKILL);
            waitpid(r->fartd, NULL, 0);
            r->fartd = 0;
        }
    }
    while (r_line(r, line, sizeof(line)) == 1)
        ;
    if (r->out_fd >= 0)
        close(r->out_fd);
    r->out_fd = -1;
    return 0;
}

static int r_ctl(void *u, const char *cmd, char *rep, size_t len)
{
    struct real *r = u;
    struct sockaddr_un sa;
    struct pollfd p;
    ssize_t n;
    int fd;

    rep[0] = '\0';
    fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(r->ctl_path) >= sizeof(sa.sun_path)) {
        close(fd);
        return -1;
    }
    memcpy(sa.sun_path, r->ctl_path, strlen(r->ctl_path) + 1);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 ||
        send(fd, cmd, strlen(cmd), MSG_NOSIGNAL) < 0) {
        snprintf(rep, len, "error: control socket: %s", strerror(errno));
        close(fd);
        return -1;
    }
    p.fd = fd;
    p.events = POLLIN;
    if (poll(&p, 1, 3000) <= 0) {
        snprintf(rep, len, "error: no answer from fartd");
        close(fd);
        return -1;
    }
    n = recv(fd, rep, len - 1, 0);
    close(fd);
    if (n <= 0) {
        snprintf(rep, len, "error: no answer from fartd");
        return -1;
    }
    rep[n] = '\0';
    return strncmp(rep, "ok", 2) ? -1 : 0;
}

/* PA enable line (gpiochip1 line 25) from debugfs: reading it there does
 * not change the line (a gpioget would make it an input, which reads
 * high; the operator's manual, chapter "The LinHT hardware", section "T/R
 * switch, attenuators and PA"). -1 when not listed. */
static int pa_line_debugfs(void)
{
    char *t = read_file("/sys/kernel/debug/gpio"), *p, key[32];
    int base = -1, v = -1;

    if (!t)
        return -1;
    p = strstr(t, "gpiochip1: GPIOs ");
    if (p)
        base = atoi(p + 17);
    if (base >= 0) {
        snprintf(key, sizeof(key), "gpio-%d ", base + 25);
        p = strstr(t, key);
        if (p) {
            char *e = strchr(p, '\n');

            if (e)
                *e = '\0';
            v = strstr(p, " hi") ? 1 : strstr(p, " lo") ? 0 : -1;
        }
    }
    free(t);
    return v;
}

static int r_tele(void *u, struct pt_tele *t)
{
    struct real *r = u;
    char buf[8192], *f;
    size_t n = 0;
    FILE *pp;
    char *temp;

    if (r->c.chargerd[0] && strcmp(r->c.chargerd, "none") &&
        (pp = popen(r->c.chargerd, "r")) != NULL) {
        n = fread(buf, 1, sizeof(buf) - 1, pp);
        buf[n] = '\0';
        if (pclose(pp) == 0 && n > 2 &&
            fu_json_number(buf, "BatteryVoltage", &t->vbat)) {
            bool usb = false;

            t->chg_ok = true;
            fu_json_number(buf, "BatteryCurrent", &t->ibat);
            fu_json_number(buf, "DieTemperature", &t->tdie);
            fu_json_bool(buf, "UsbPresent", &usb);
            t->usb = usb;
            fu_json_string(buf, "State", t->state, sizeof(t->state));
            f = strstr(buf, "\"Faults\":[");
            if (f && f[10] != ']') {
                char *e = strchr(f + 10, ']');

                snprintf(t->faults, sizeof(t->faults), "%.*s",
                         e ? (int)(e - f - 10) : 40, f + 10);
            }
        }
    }
    temp = NULL;
    if (r->c.cpu_temp[0] && strcmp(r->c.cpu_temp, "none"))
        temp = read_file(r->c.cpu_temp);
    if (temp) {
        t->cpu_c = atof(temp) / 1000.0;
        free(temp);
    }
    t->pa_line = pa_line_debugfs();
    return 0;
}

static int r_safe(void *u)
{
    struct real *r = u;
    char *argv[] = { (char *)"fart-pa-safe", NULL };

    if (access(r->c.pa_safe, X_OK) != 0)
        return -1;
    return run_wait(r->c.pa_safe, argv) == 0 ? 0 : -1;
}

static void utc(char *b, size_t n)
{
    char tmp[64];
    struct timespec ts;
    struct tm tm;

    clock_gettime(CLOCK_REALTIME, &ts);
    gmtime_r(&ts.tv_sec, &tm);
    snprintf(tmp, sizeof(tmp), "%04d-%02d-%02dT%02d:%02d:%02d.%03ldZ",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
             tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000000);
    snprintf(b, n, "%.*s", (int)(n - 1), tmp);
}

static void r_event(void *u, const char *json)
{
    struct real *r = u;
    char t[32];

    utc(t, sizeof(t));
    if (r->events) {
        fprintf(r->events, "{\"utc\":\"%s\",%s\n", t, json + 1);
        fflush(r->events);
    }
    printf("{\"utc\":\"%s\",%s\n", t, json + 1);
    fflush(stdout);
}

static void r_step(void *u, const char *csv)
{
    struct real *r = u;
    char t[32];

    utc(t, sizeof(t));
    if (r->steps) {
        fprintf(r->steps, "%s,%s\n", t, csv);
        fflush(r->steps);
    }
}

static void r_tele_row(void *u, const char *csv)
{
    struct real *r = u;
    char t[32];

    utc(t, sizeof(t));
    if (r->tele) {
        fprintf(r->tele, "%s,%s\n", t, csv);
        fflush(r->tele);
    }
}

static void r_status(void *u, const struct pt_status *s)
{
    struct real *r = u;
    char b[1024], path[320];
    const struct pt_step *c = s->cur;
    char cur[200] = "";

    if (c)
        snprintf(cur, sizeof(cur), ",\"drive_db\":%.1f,\"mix\":%.1f,"
                 "\"dac\":%d,\"tl\":%.2f,"
                 "\"profile\":%d", c->drive_db, c->d.mix, c->d.dac, c->d.tl,
                 c->profile);
    snprintf(b, sizeof(b),
             "{\"state\":\"%s\",\"mode\":\"%s\",\"phase\":\"%s\",\"step\":%d,"
             "\"steps\":%d,\"pa\":%s,\"elapsed_s\":%.1f,\"total_s\":%.0f,"
             "\"vbat\":%.3f,\"ibat\":%.3f,\"tdie\":%.1f,\"cpu\":%.1f,"
             "\"pa_line\":%d,\"reason\":\"%s\",\"log\":\"%s\"%s}\n",
             s->state, r->c.confirmed ? "real" : "dry", s->phase, s->step,
             s->nsteps, s->pa_selected ? "true" : "false", s->elapsed_s,
             s->total_s, isnan(s->tele.vbat) ? 0.0 : s->tele.vbat,
             isnan(s->tele.ibat) ? 0.0 : s->tele.ibat,
             isnan(s->tele.tdie) ? 0.0 : s->tele.tdie,
             isnan(s->tele.cpu_c) ? 0.0 : s->tele.cpu_c, s->tele.pa_line,
             s->reason ? s->reason : "", r->log_dir, cur);
    snprintf(path, sizeof(path), "%s/status.json", r->c.run_dir);
    write_file(path, b);
}

static FILE *open_log(const char *dir, const char *name, const char *hdr)
{
    char pth[400];
    FILE *f;

    snprintf(pth, sizeof(pth), "%s/%s", dir, name);
    f = fopen(pth, "a");
    if (f && hdr)
        fprintf(f, "%s\n", hdr);
    return f;
}

/* ------------------------------------------------------------ options */

/* The GUI writes RUN_DIR/confirm with "antenna=yes usb=no" just before
 * it starts the real test; older than 120 s does not count. */
static bool confirm_file_ok(const char *path)
{
    struct stat sb;
    char *t;
    bool ok;

    if (stat(path, &sb) != 0 || time(NULL) - sb.st_mtime > 120)
        return false;
    t = read_file(path);
    ok = t && strstr(t, "antenna=yes") && strstr(t, "usb=no");
    free(t);
    return ok;
}

static void usage(FILE *f)
{
    fprintf(f,
"usage: fart-pa-test --mode dry|real [options]\n"
"       fart-pa-test --print-schedule [--json] [options]\n"
"  --mode dry           whole schedule with the PA disabled (default)\n"
"  --mode real          PA steps; needs the confirmation of the field UI\n"
"                       (RUN_DIR/confirm) or\n"
"                       --i-have-a-licence-and-an-antenna\n"
"  --callsign CALL      default: [station] callsign of --base\n"
"  --freq HZ            438100000\n"
"  --steps LIST         MIX:DAC[:TL],... rising (default -15.5:-9,...,-9.5:-9)\n"
"  --extra LIST         QAM-only steps, for example -7.5:-6:1 (default none)\n"
"  --top DB             leave out the steps above this drive\n"
"  --no-gmsk, --no-qam\n"
"  --train N --rate R   short bursts per step and per second (6, 4)\n"
"  --gmsk-size B --qam-size B --power-size B --power-bursts N\n"
"  --qam-power-bursts N --qam-power-frames N   16QAM long bursts per step\n"
"                       (2) and frames back to back in one (3)\n"
"  --pause S --sync S --gap S --id N\n"
"  --sync-pa            sync and identification at the lowest PA step\n"
"                       (outdoors, long distance; real mode only)\n"
"  --vbat-min V --vbat-start V --sag-max V --ibat-max A --temp-max C\n"
"  --base FILE          /etc/fart/fartd.ini\n"
"  --fartd PATH         /opt/fart/bin/fartd\n"
"  --helper PATH        /opt/fart/bin/fart-linht-ctl\n"
"  --pa-safe PATH       /opt/fart/bin/fart-pa-safe\n"
"  --chargerd CMD       \"linht-chargerd status --json\" (none: off)\n"
"  --cpu-temp PATH      CPU temperature in millidegrees C\n"
"                       (/sys/class/thermal/thermal_zone0/temp, none: off)\n"
"  --run-dir DIR        /run/fart-patest\n"
"  --log-dir DIR        /var/lib/fart-patest (one directory per test)\n");
}

static int load_config(const char *path, int *argc2, char **argv2, int max)
{
    static char store[64][160];
    FILE *f = fopen(path, "r");
    char line[256];
    int n = 0;

    if (!f)
        return -1;
    while (fgets(line, sizeof(line), f) && *argc2 + 2 < max && n < 62) {
        char k[64], v[128] = "";

        if (line[0] == '#' || sscanf(line, " %63[^= \t] = %127[^\n#]", k, v) < 1)
            continue;
        for (int i = (int)strlen(v) - 1; i >= 0 && (v[i] == ' ' ||
                                                    v[i] == '\t'); i--)
            v[i] = '\0';
        snprintf(store[n], sizeof(store[n]), "--%s", k);
        argv2[(*argc2)++] = store[n++];
        if (v[0]) {
            snprintf(store[n], sizeof(store[n]), "%s", v);
            argv2[(*argc2)++] = store[n++];
        }
    }
    fclose(f);
    return 0;
}

int main(int argc, char **argv)
{
    enum {
        OP_MODE = 256, OP_CALL, OP_FREQ, OP_STEPS, OP_EXTRA, OP_TOP, OP_NOGMSK,
        OP_NOQAM, OP_TRAIN, OP_RATE, OP_GSIZE, OP_QSIZE, OP_PSIZE, OP_PBN,
        OP_PAUSE, OP_SYNC, OP_GAP, OP_ID, OP_VMIN, OP_VSTART, OP_SAG, OP_IMAX,
        OP_TMAX, OP_BASE, OP_FARTD, OP_HELPER, OP_SAFE, OP_CHG, OP_RUN, OP_LOG,
        OP_PRINT, OP_JSON, OP_CONF, OP_LIC, OP_USB, OP_CONFIG, OP_SYNCPA,
        OP_QPB, OP_QPF, OP_CTEMP,
    };
    static const struct option lo[] = {
        { "mode", 1, 0, OP_MODE }, { "callsign", 1, 0, OP_CALL },
        { "freq", 1, 0, OP_FREQ }, { "steps", 1, 0, OP_STEPS },
        { "extra", 1, 0, OP_EXTRA }, { "top", 1, 0, OP_TOP },
        { "no-gmsk", 0, 0, OP_NOGMSK }, { "no-qam", 0, 0, OP_NOQAM },
        { "train", 1, 0, OP_TRAIN },
        { "rate", 1, 0, OP_RATE }, { "gmsk-size", 1, 0, OP_GSIZE },
        { "qam-size", 1, 0, OP_QSIZE }, { "power-size", 1, 0, OP_PSIZE },
        { "power-bursts", 1, 0, OP_PBN }, { "pause", 1, 0, OP_PAUSE },
        { "sync", 1, 0, OP_SYNC }, { "gap", 1, 0, OP_GAP }, { "id", 1, 0, OP_ID },
        { "vbat-min", 1, 0, OP_VMIN }, { "vbat-start", 1, 0, OP_VSTART },
        { "sag-max", 1, 0, OP_SAG }, { "ibat-max", 1, 0, OP_IMAX },
        { "temp-max", 1, 0, OP_TMAX }, { "base", 1, 0, OP_BASE },
        { "fartd", 1, 0, OP_FARTD }, { "helper", 1, 0, OP_HELPER },
        { "pa-safe", 1, 0, OP_SAFE }, { "chargerd", 1, 0, OP_CHG },
        { "cpu-temp", 1, 0, OP_CTEMP },
        { "run-dir", 1, 0, OP_RUN }, { "log-dir", 1, 0, OP_LOG },
        { "print-schedule", 0, 0, OP_PRINT }, { "json", 0, 0, OP_JSON },
        { "confirm-file", 1, 0, OP_CONF },
        { "i-have-a-licence-and-an-antenna", 0, 0, OP_LIC },
        { "allow-usb", 0, 0, OP_USB }, { "config", 1, 0, OP_CONFIG },
        { "sync-pa", 0, 0, OP_SYNCPA },
        { "qam-power-bursts", 1, 0, OP_QPB },
        { "qam-power-frames", 1, 0, OP_QPF },
        { "help", 0, 0, 'h' }, { 0, 0, 0, 0 },
    };
    static struct real R;
    static struct pt_params P;
    static struct pt_schedule S;
    static char json[131072];
    struct pt_result res;
    struct pt_ops ops;
    char err[200], *base = NULL, conf_default[300];
    char *argv2[200];
    int argc2 = 0, opt;
    double top = NAN;
    bool licence = false;

    pt_params_default(&P);
    R.c.base = "/etc/fart/fartd.ini";
    R.c.fartd = "/opt/fart/bin/fartd";
    R.c.helper = "/opt/fart/bin/fart-linht-ctl";
    R.c.pa_safe = "/opt/fart/bin/fart-pa-safe";
    R.c.chargerd = "linht-chargerd status --json";
    R.c.cpu_temp = "/sys/class/thermal/thermal_zone0/temp";
    R.c.run_dir = "/run/fart-patest";
    R.c.log_root = "/var/lib/fart-patest";
    R.out_fd = -1;
    /* --config FILE first: its keys come before the command line */
    argv2[argc2++] = argv[0];
    for (int i = 1; i + 1 < argc; i++)
        if (!strcmp(argv[i], "--config") &&
            load_config(argv[i + 1], &argc2, argv2, 150) != 0)
            fprintf(stderr, "fart-pa-test: no %s, defaults\n", argv[i + 1]);
    for (int i = 1; i < argc && argc2 < 199; i++)
        argv2[argc2++] = argv[i];
    argv2[argc2] = NULL;

    while ((opt = getopt_long(argc2, argv2, "h", lo, NULL)) != -1) {
        switch (opt) {
        case OP_MODE:
            if (!strcmp(optarg, "real"))
                P.mode = PT_REAL;
            else if (!strcmp(optarg, "dry"))
                P.mode = PT_DRY;
            else {
                usage(stderr);
                return 2;
            }
            break;
        case OP_CALL: snprintf(P.callsign, sizeof(P.callsign), "%s", optarg);
            break;
        case OP_FREQ: P.freq_hz = atof(optarg); break;
        case OP_STEPS:
            P.nsteps = pt_parse_steps(optarg, P.steps, PT_MAX_STEPS);
            if (P.nsteps < 1) {
                fprintf(stderr, "fart-pa-test: bad --steps\n");
                return 2;
            }
            break;
        case OP_EXTRA:
            P.nextra = strcmp(optarg, "none") ?
                       pt_parse_steps(optarg, P.extra, 8) : 0;
            if (P.nextra < 0) {
                fprintf(stderr, "fart-pa-test: bad --extra\n");
                return 2;
            }
            break;
        case OP_TOP: top = atof(optarg); break;
        case OP_NOGMSK: P.do_gmsk = false; break;
        case OP_NOQAM: P.do_qam = false; break;
        case OP_TRAIN: P.train_bursts = atoi(optarg); break;
        case OP_RATE: P.train_rate = atof(optarg); break;
        case OP_GSIZE: P.gmsk_size = atoi(optarg); break;
        case OP_QSIZE: P.qam_size = atoi(optarg); break;
        case OP_PSIZE: P.power_size = atoi(optarg); break;
        case OP_PBN: P.power_bursts = atoi(optarg); break;
        case OP_PAUSE: P.pause_s = atof(optarg); break;
        case OP_SYNC: P.sync_s = atof(optarg); break;
        case OP_GAP: P.gap_s = atof(optarg); break;
        case OP_ID: P.id_bursts = atoi(optarg); break;
        case OP_VMIN: P.lim.vbat_min_v = atof(optarg); break;
        case OP_VSTART: P.lim.vbat_start_min_v = atof(optarg); break;
        case OP_SAG: P.lim.sag_max_v = atof(optarg); break;
        case OP_IMAX: P.lim.ibat_max_a = atof(optarg); break;
        case OP_TMAX: P.lim.cpu_max_c = P.lim.tdie_max_c = atof(optarg); break;
        case OP_BASE: R.c.base = optarg; break;
        case OP_FARTD: R.c.fartd = optarg; break;
        case OP_HELPER: R.c.helper = optarg; break;
        case OP_SAFE: R.c.pa_safe = optarg; break;
        case OP_CHG: R.c.chargerd = optarg; break;
        case OP_CTEMP: R.c.cpu_temp = optarg; break;
        case OP_RUN: R.c.run_dir = optarg; break;
        case OP_LOG: R.c.log_root = optarg; break;
        case OP_PRINT: R.c.print = true; break;
        case OP_JSON: R.c.json = true; break;
        case OP_CONF: R.c.confirm = optarg; break;
        case OP_LIC: licence = true; break;
        case OP_USB: R.c.allow_usb = true; break;
        case OP_CONFIG: break;
        case OP_SYNCPA: P.sync_pa = true; break;
        case OP_QPB: P.qam_power_bursts = atoi(optarg); break;
        case OP_QPF: P.qam_power_frames = atoi(optarg); break;
        case 'h': usage(stdout); return 0;
        default: usage(stderr); return 2;
        }
    }
    if (P.mode == PT_REAL && !strcmp(R.c.cpu_temp, "none")) {
        fprintf(stderr, "fart-pa-test: the real mode needs the CPU "
                "temperature, --cpu-temp none is only for dry runs\n");
        return 2;
    }
    if (!isnan(top)) {
        int n = 0;

        for (int i = 0; i < P.nsteps; i++)
            if (pt_drive_db(&P.steps[i]) <= top + 1e-6)
                P.steps[n++] = P.steps[i];
        P.nsteps = n;
        n = 0;
        for (int i = 0; i < P.nextra; i++)
            if (pt_drive_db(&P.extra[i]) <= top + 1e-6)
                P.extra[n++] = P.extra[i];
        P.nextra = n;
    }
    if (!R.c.print || access(R.c.base, R_OK) == 0) {
        base = read_file(R.c.base);
        if (!base && !R.c.print) {
            fprintf(stderr, "fart-pa-test: cannot read %s\n", R.c.base);
            return 2;
        }
    }
    if (!P.callsign[0] && base) {
        char cs[64];

        pt_ini_get(base, "station", "callsign", cs, sizeof(cs));
        snprintf(P.callsign, sizeof(P.callsign), "%.16s", cs);
    }
    P.lim.need_battery = P.mode == PT_REAL && !R.c.allow_usb;
    if (pt_schedule_build(&P, airtime_ms, &S, err, sizeof(err)) != 0) {
        fprintf(stderr, "fart-pa-test: %s\n", err);
        return 2;
    }
    if (R.c.print) {
        if (R.c.json) {
            pt_schedule_json(&P, &S, json, sizeof(json));
            fputs(json, stdout);
            return 0;
        }
        printf("PA test (%s), %s, %.3f MHz: %d runs, %d steps, about %.0f s,"
               " PA airtime %.1f s, PA energy about %.0f J (%.3f Wh), highest"
               " step duty %.1f %%\n", P.mode == PT_REAL ? "real" : "dry",
               P.callsign, P.freq_hz / 1e6, S.nruns, S.nsteps, S.est_total_s,
               S.est_pa_airtime_s, S.est_energy_j, S.est_energy_j / 3600.0,
               100.0 * S.max_step_duty);
        for (int i = 0; i < S.nruns; i++) {
            const struct pt_run *r = &S.runs[i];

            printf("run %2d %-4s profile %d tx_level %.1f levels:", i,
                   r->kind == PT_RUN_SYNC ? "sync" :
                   r->kind == PT_RUN_PA ? "pa" : "id", r->profile,
                   r->tl);
            for (int k = 0; k < r->nlevels; k++)
                printf(" %s%.1f/%d", r->lv[k].pa ? "PA:" : "", r->lv[k].mix,
                       r->lv[k].dac);
            printf("\n");
        }
        for (int i = 0; i < S.nsteps; i++) {
            const struct pt_step *st = &S.steps[i];

            printf("step %2d %-4s drive %6.1f dB  %d x %d B (%.0f ms) + %d "
                   "long (%d x %d B, %.0f ms)%s  battery +%.1f W (run 2)\n",
                   st->id, st->phase == PT_PH_GMSK ? "gmsk" : "qam",
                   st->drive_db, st->bursts, st->size, st->burst_ms,
                   st->power_bursts, st->power_frames, st->power_size,
                   st->power_ms, st->repeat ? " repeat" : "",
                   pt_est_pdc_w(st->drive_db));
        }
        return 0;
    }
    if (P.mode == PT_REAL) {
        snprintf(conf_default, sizeof(conf_default), "%s/confirm",
                 R.c.run_dir);
        R.c.confirmed = licence || confirm_file_ok(R.c.confirm ? R.c.confirm
                                                               : conf_default);
        if (!R.c.confirmed) {
            fprintf(stderr, "fart-pa-test: the real test needs the "
                    "confirmation of the field UI (antenna on, USB off) or "
                    "--i-have-a-licence-and-an-antenna\n");
            return 2;
        }
    }

    /* directories and logs */
    {
        char t[32], sched[400];
        time_t now = time(NULL);
        struct tm tm;

        gmtime_r(&now, &tm);
        strftime(t, sizeof(t), "%Y%m%dT%H%M%SZ", &tm);
        mkdir(R.c.run_dir, 0755);
        mkdir(R.c.log_root, 0755);
        snprintf(R.log_dir, sizeof(R.log_dir), "%s/%s-%s", R.c.log_root, t,
                 P.mode == PT_REAL ? "real" : "dry");
        if (mkdir(R.log_dir, 0755) != 0) {
            fprintf(stderr, "fart-pa-test: %s: %s\n", R.log_dir,
                    strerror(errno));
            return 2;
        }
        snprintf(R.ctl_path, sizeof(R.ctl_path), "%s/fartd.ctl", R.c.run_dir);
        snprintf(sched, sizeof(sched), "%s/stop", R.c.run_dir);
        unlink(sched);
        snprintf(sched, sizeof(sched), "%s/schedule.json", R.log_dir);
        pt_schedule_json(&P, &S, json, sizeof(json));
        write_file(sched, json);
        R.events = open_log(R.log_dir, "events.jsonl", NULL);
        {
            char h[700];

            snprintf(h, sizeof(h), "utc,%s", pt_step_csv_header);
            R.steps = open_log(R.log_dir, "steps.csv", h);
            snprintf(h, sizeof(h), "utc,%s", pt_tele_csv_header);
            R.tele = open_log(R.log_dir, "tele.csv", h);
        }
        R.flog = open_log(R.log_dir, "fartd.log", NULL);
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);
    signal(SIGPIPE, SIG_IGN);
    {
        struct sigaction sa;

        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_signal;       /* no SA_RESTART: sleeps end */
        sigaction(SIGINT, &sa, NULL);
        sigaction(SIGTERM, &sa, NULL);
        sigaction(SIGHUP, &sa, NULL);
    }

    memset(&ops, 0, sizeof(ops));
    ops.u = &R;
    ops.now = r_now;
    ops.sleep_until = r_sleep;
    ops.stop_requested = r_stopreq;
    ops.fartd_start = r_start;
    ops.fartd_alive = r_alive;
    ops.fartd_stop = r_stop;
    ops.ctl = r_ctl;
    ops.fartd_line = r_line;
    ops.telemetry = r_tele;
    ops.pa_safe = r_safe;
    ops.event = r_event;
    ops.step_row = r_step;
    ops.tele_row = r_tele_row;
    ops.status = r_status;
    pt_run(&P, &S, base, R.c.helper, R.ctl_path, &ops, &res);
    fprintf(stderr, "fart-pa-test: %s (%d of %d steps), PA line %s, log %s\n",
            res.reason, res.steps_done, S.nsteps,
            res.pa_line_low_at_end ? "low" : "NOT READ LOW", R.log_dir);
    free(base);
    return res.rc;
}
