/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fartd: one FART station. Radio backend + PHY + MAC + TUN interface in
 * one process. See station.c for the loop and config_keys.def for the
 * configuration keys (fartd --help-config prints them).
 */
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "doc_text.h"
#include "log.h"
#include "station.h"

/* The options: fartd_opts.def, with their documentation. */
static const struct cli_opt {
    const char *sh, *lg, *arg, *key, *doc;
} cli_opts[] = {
#define OPT(sh, lg, arg, key, doc) { #sh, lg, arg, key, doc },
#include "fartd_opts.def"
#undef OPT
};
#define NOPTS (sizeof(cli_opts) / sizeof(cli_opts[0]))

#ifdef FART_HAVE_ALSA
#define STR_(x) #x
#define STR(x)  STR_(x)
#define ALSA_BUILD_TEXT "alsa backend: period " STR(FART_ALSA_PERIOD_US) \
    " us, capture buffer " STR(FART_ALSA_RX_BUFFER_US) " us\n"
#endif

static void usage(FILE *f)
{
    fprintf(f,
"usage: fartd [options]\n"
"\n"
"Run one FART station on the virtual RF medium (fart-channeld) or on a\n"
"transceiver. For a transceiver, set [radio] backend to alsa in the\n"
"configuration. The supported boards are described in\n"
"the platform documentation of the source tree.\n"
"\n"
"options (override the configuration file):\n");
    for (size_t i = 0; i < NOPTS; i++)
        doc_option(f, cli_opts[i].sh, cli_opts[i].lg, cli_opts[i].arg,
                   cli_opts[i].doc);
    fprintf(f,
"\n"
"On SIGINT or SIGTERM fartd sends its LEAVE frames and stops, and on\n"
"SIGUSR1 it logs the counters. 'fartctl' reads the state over the\n"
"control socket.\n");
}

static void on_stop(int sig)
{
    (void)sig;
    fd_stop = 1;
}

static volatile sig_atomic_t want_stats;

static void on_usr1(int sig)
{
    (void)sig;
    want_stats = 1;
}

struct cli_item {
    const char *key, *val;
};

int main(int argc, char **argv)
{
    static struct option opts[NOPTS + 1];
    static char optstring[2 * NOPTS + 1];
    static struct cli_item item[128];
    static char setbuf[128][256];
    struct fd_config cfg;
    struct fd_station *st;
    const char *config_path = NULL;
    struct sigaction sa;
    char err[256];
    unsigned n = 0;
    int c, verbose = 0, rc;
    bool check_only = false;

    for (size_t i = 0; i < NOPTS; i++) {
        const struct cli_opt *o = &cli_opts[i];

        opts[i].name = o->lg;
        opts[i].has_arg = o->arg[0] ? required_argument : no_argument;
        opts[i].val = o->sh[0] != '0' ? o->sh[0] : 1000 + (int)i;
        if (o->sh[0] != '0')
            snprintf(optstring + strlen(optstring), 3, "%s%s", o->sh,
                     o->arg[0] ? ":" : "");
    }
    while ((c = getopt_long(argc, argv, optstring, opts, NULL)) != -1) {
        const struct cli_opt *o = NULL;

        for (size_t i = 0; i < NOPTS; i++)
            if (opts[i].val == c)
                o = &cli_opts[i];
        if (!o) {
            usage(stderr);
            return 2;
        }
        if (o->key[0]) {
            /* an option that sets one key; without an argument: "no" */
            if (n >= 128) {
                fprintf(stderr, "fartd: too many options\n");
                return 2;
            }
            item[n].key = o->key;
            item[n++].val = o->arg[0] ? optarg : "no";
            continue;
        }
        if (!strcmp(o->lg, "config")) {
            config_path = optarg;
        } else if (!strcmp(o->lg, "verbose")) {
            verbose++;
        } else if (!strcmp(o->lg, "quiet")) {
            verbose = -1;
        } else if (!strcmp(o->lg, "set")) {
            char *eq;

            if (n >= 128 || strlen(optarg) >= sizeof(setbuf[0]) ||
                !(eq = strchr(optarg, '='))) {
                fprintf(stderr, "fartd: -o expects [SECTION.]KEY=VALUE\n");
                return 2;
            }
            strcpy(setbuf[n], optarg);
            eq = strchr(setbuf[n], '=');
            *eq = '\0';
            item[n].key = setbuf[n];
            item[n++].val = eq + 1;
        } else if (!strcmp(o->lg, "version")) {
            printf("fartd %s\n", FART_VERSION);
#ifdef FART_HAVE_ALSA
            /* the build values of the alsa backend, as literal text in the
             * program, so that a test of a package can find them */
            fputs(ALSA_BUILD_TEXT, stdout);
#endif
            return 0;
        } else if (!strcmp(o->lg, "check-config")) {
            check_only = true;
        } else if (!strcmp(o->lg, "help-config")) {
            fd_config_help(stdout);
            return 0;
        } else {
            usage(stdout);
            return 0;
        }
    }
    if (optind < argc) {
        usage(stderr);
        return 2;
    }

    fd_config_defaults(&cfg);
    if (config_path && fd_config_load(&cfg, config_path, err, sizeof(err)) < 0) {
        fprintf(stderr, "fartd: %s\n", err);
        return 2;
    }
    for (unsigned i = 0; i < n; i++)
        if (fd_config_set(&cfg, NULL, item[i].key, item[i].val, err,
                          sizeof(err)) < 0) {
            fprintf(stderr, "fartd: %s\n", err);
            return 2;
        }
    if (fd_config_finish(&cfg, err, sizeof(err)) < 0) {
        fprintf(stderr, "fartd: %s\n", err);
        return 2;
    }
    if (check_only)
        return 0;
    if (verbose < 0)
        cfg.log_level = FD_LOG_WARN;
    else if (cfg.log_level + verbose <= FD_LOG_TRACE)
        cfg.log_level += verbose;
    else
        cfg.log_level = FD_LOG_TRACE;
    fd_log_level = cfg.log_level;
    fd_log_set_name(cfg.name);

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_stop;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sa.sa_handler = on_usr1;
    sa.sa_flags = SA_RESTART;
    sigaction(SIGUSR1, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    fd_version = FART_VERSION;
    st = fd_station_open(&cfg);
    if (!st)
        return 1;
    st->want_stats = &want_stats;
    rc = fd_station_run(st);
    fd_station_close(st);
    return rc;
}
