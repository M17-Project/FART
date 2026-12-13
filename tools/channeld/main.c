/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fart-channeld: virtual RF medium for FART stations.
 *
 *   fart-channeld [options]                 run the medium
 *   fart-channeld ctl CONTROL_SOCKET CMD... send one control command
 */
#include <errno.h>
#include <getopt.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "config.h"
#include "medium.h"

enum cli_kind { CLI_MEDIUM, CLI_LINK, CLI_STATION };

struct cli_item {
    enum cli_kind kind;
    char key[32];
    const char *text;
};

struct cli {
    const char *config_path;
    struct cli_item item[256];
    unsigned n;
};

static void usage(FILE *f)
{
    fprintf(f,
"usage: fart-channeld [options]\n"
"       fart-channeld ctl CONTROL_SOCKET COMMAND...\n"
"\n"
"Virtual RF medium: mixes the I/Q samples of the connected stations\n"
"one block at a time, so that all stations advance together.\n"
"\n"
"options (override the configuration file):\n"
"  -c, --config FILE         INI configuration\n"
"  -s, --socket PATH         station socket (default fart-channel.sock)\n"
"  -C, --control PATH        control socket (default SOCKET.ctl, 'none')\n"
"  -r, --rate HZ             sample rate (default 250000)\n"
"  -b, --block-len N         samples per block (default: 2 ms)\n"
"  -m, --mode MODE           realtime or freerun (default realtime)\n"
"  -S, --seed N              seed of noise and fading (default 1)\n"
"  -n, --noise DBFS          noise floor in dBFS or 'none' (default -60)\n"
"  -w, --wait-stations N     wait for N stations before starting\n"
"  -t, --tap FILE            write raw cf32 I/Q of the tap point\n"
"  -T, --tap-station NAME    tap point: station name or 'sum' (default)\n"
"  -i, --stats-interval S    statistics period in s, 0 = off (default 10)\n"
"  -x, --stop-after N        stop after N blocks\n"
"  -o, --set KEY=VALUE       any [medium] key\n"
"  -L, --link 'A -> B K=V..' link rule (also 'A <-> B', '*' = any)\n"
"  -P, --station 'A K=V..'   station rule (cfo_hz, noise_dbfs,\n"
"                            impulse_rate_hz, ...: see 'ctl help')\n"
"  -v, --verbose             more log output\n"
"  -q, --quiet               errors and warnings only\n"
"  -h, --help                this text\n"
"\n"
"signals: SIGHUP reloads the file, SIGUSR1 prints statistics.\n"
"Send 'help' with 'ctl' for the list of control commands.\n");
}

/* Apply "k=v k=v" words to a rule. */
static int apply_words(const char *text, struct ch_link_rule *a,
                       struct ch_link_rule *b, struct ch_station_rule *st,
                       char *err, size_t errlen)
{
    char buf[1024], *save = NULL;

    snprintf(buf, sizeof(buf), "%s", text);
    for (char *w = strtok_r(buf, " \t", &save); w;
         w = strtok_r(NULL, " \t", &save)) {
        char *eq = strchr(w, '=');
        if (!eq) {
            snprintf(err, errlen, "expected key=value, got '%s'", w);
            return -1;
        }
        *eq = '\0';
        if (a && ch_link_rule_set(a, w, eq + 1, err, errlen) < 0)
            return -1;
        if (b && ch_link_rule_set(b, w, eq + 1, err, errlen) < 0)
            return -1;
        if (st && ch_station_rule_set(st, w, eq + 1, err, errlen) < 0)
            return -1;
    }
    return 0;
}

static int apply_cli_item(struct ch_config *c, const struct cli_item *it,
                          char *err, size_t errlen)
{
    if (it->kind == CLI_MEDIUM) {
        const char *v = it->text;
        char key[64];
        if (!it->key[0]) {
            const char *eq = strchr(it->text, '=');
            if (!eq || eq == it->text || (size_t)(eq - it->text) >= sizeof(key)) {
                snprintf(err, errlen, "-o expects KEY=VALUE");
                return -1;
            }
            memcpy(key, it->text, (size_t)(eq - it->text));
            key[eq - it->text] = '\0';
            v = eq + 1;
        } else {
            snprintf(key, sizeof(key), "%s", it->key);
        }
        return ch_config_set_medium(c, key, v, err, errlen);
    }
    if (it->kind == CLI_LINK) {
        char src[CH_NAME_MAX], dst[CH_NAME_MAX];
        bool both;
        int n = ch_parse_link_spec(it->text, src, dst, &both);
        struct ch_link_rule *a, *b = NULL;
        size_t ia;
        if (n < 0) {
            snprintf(err, errlen, "bad link spec '%s'", it->text);
            return -1;
        }
        a = ch_config_add_link(c, src, dst, false);
        if (!a)
            return -1;
        ia = c->nlinks - 1;
        if (both) {
            b = ch_config_add_link(c, dst, src, false);
            if (!b)
                return -1;
            a = &c->links[ia];
        }
        return apply_words(it->text + n, a, b, NULL, err, errlen);
    }
    {
        char name[CH_NAME_MAX];
        const char *p = it->text;
        size_t l = strcspn(p, " \t");
        struct ch_station_rule *r;
        if (l == 0 || l >= sizeof(name)) {
            snprintf(err, errlen, "bad station spec '%s'", it->text);
            return -1;
        }
        memcpy(name, p, l);
        name[l] = '\0';
        r = ch_config_add_station(c, name, false);
        if (!r)
            return -1;
        return apply_words(p + l, NULL, NULL, r, err, errlen);
    }
}

/* Defaults, then the file, then the command line. */
static int build_config(void *user, struct ch_config *c, char *err,
                        size_t errlen)
{
    const struct cli *cli = user;

    ch_config_defaults(c);
    if (cli->config_path && ch_config_load(c, cli->config_path, err, errlen) < 0)
        goto fail;
    for (unsigned i = 0; i < cli->n; i++)
        if (apply_cli_item(c, &cli->item[i], err, errlen) < 0)
            goto fail;
    if (ch_config_finish(c, err, errlen) < 0)
        goto fail;
    return 0;
fail:
    ch_config_free(c);
    return -1;
}

static int ctl_main(int argc, char **argv)
{
    struct sockaddr_un sa;
    char cmd[1024] = "", reply[16384];
    struct pollfd pfd;
    ssize_t n;
    int fd;

    if (argc < 3) {
        fprintf(stderr, "usage: fart-channeld ctl CONTROL_SOCKET COMMAND...\n");
        return 2;
    }
    for (int i = 2; i < argc; i++) {
        if (strlen(cmd) + strlen(argv[i]) + 2 > sizeof(cmd)) {
            fprintf(stderr, "command too long\n");
            return 2;
        }
        if (i > 2)
            strcat(cmd, " ");
        strcat(cmd, argv[i]);
    }
    if (strlen(argv[1]) >= sizeof(sa.sun_path)) {
        fprintf(stderr, "socket path too long\n");
        return 2;
    }
    fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    memcpy(sa.sun_path, argv[1], strlen(argv[1]));
    if (fd < 0 || connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        fprintf(stderr, "%s: %s\n", argv[1], strerror(errno));
        return 1;
    }
    if (send(fd, cmd, strlen(cmd), MSG_NOSIGNAL) < 0) {
        fprintf(stderr, "send: %s\n", strerror(errno));
        return 1;
    }
    pfd.fd = fd;
    pfd.events = POLLIN;
    if (poll(&pfd, 1, 5000) <= 0) {
        fprintf(stderr, "fart-channeld: no reply on the control socket\n");
        return 1;
    }
    n = recv(fd, reply, sizeof(reply) - 1, 0);
    close(fd);
    if (n <= 0) {
        fprintf(stderr, "fart-channeld: no reply on the control socket\n");
        return 1;
    }
    reply[n] = '\0';
    fputs(reply, stdout);
    return strncmp(reply, "ok", 2) ? 1 : 0;
}

int main(int argc, char **argv)
{
    static const struct option opts[] = {
        { "config", required_argument, NULL, 'c' },
        { "socket", required_argument, NULL, 's' },
        { "control", required_argument, NULL, 'C' },
        { "rate", required_argument, NULL, 'r' },
        { "block-len", required_argument, NULL, 'b' },
        { "mode", required_argument, NULL, 'm' },
        { "seed", required_argument, NULL, 'S' },
        { "noise", required_argument, NULL, 'n' },
        { "wait-stations", required_argument, NULL, 'w' },
        { "tap", required_argument, NULL, 't' },
        { "tap-station", required_argument, NULL, 'T' },
        { "stats-interval", required_argument, NULL, 'i' },
        { "stop-after", required_argument, NULL, 'x' },
        { "set", required_argument, NULL, 'o' },
        { "link", required_argument, NULL, 'L' },
        { "station", required_argument, NULL, 'P' },
        { "verbose", no_argument, NULL, 'v' },
        { "quiet", no_argument, NULL, 'q' },
        { "help", no_argument, NULL, 'h' },
        { NULL, 0, NULL, 0 },
    };
    static struct cli cli;
    struct ch_config cfg;
    char err[512];
    int c, rc;

    if (argc >= 2 && !strcmp(argv[1], "ctl"))
        return ctl_main(argc - 1, argv + 1);

    while ((c = getopt_long(argc, argv, "c:s:C:r:b:m:S:n:w:t:T:i:x:o:L:P:vqh",
                            opts, NULL)) != -1) {
        const char *key = NULL;
        enum cli_kind kind = CLI_MEDIUM;

        switch (c) {
        case 'c': cli.config_path = optarg; continue;
        case 's': key = "socket"; break;
        case 'C': key = "control"; break;
        case 'r': key = "sample_rate"; break;
        case 'b': key = "block_len"; break;
        case 'm': key = "mode"; break;
        case 'S': key = "seed"; break;
        case 'n': key = "noise_dbfs"; break;
        case 'w': key = "wait_stations"; break;
        case 't': key = "tap_file"; break;
        case 'T': key = "tap_station"; break;
        case 'i': key = "stats_interval_s"; break;
        case 'x': key = "stop_after_blocks"; break;
        case 'o': key = ""; break;
        case 'L': kind = CLI_LINK; break;
        case 'P': kind = CLI_STATION; break;
        case 'v': ch_log_verbosity++; continue;
        case 'q': ch_log_verbosity = CH_LOG_WARN; continue;
        case 'h': usage(stdout); return 0;
        default: usage(stderr); return 2;
        }
        if (cli.n >= sizeof(cli.item) / sizeof(cli.item[0])) {
            fprintf(stderr, "too many options\n");
            return 2;
        }
        cli.item[cli.n].kind = kind;
        snprintf(cli.item[cli.n].key, sizeof(cli.item[cli.n].key), "%s",
                 key ? key : "");
        cli.item[cli.n].text = optarg;
        cli.n++;
    }
    if (optind < argc) {
        usage(stderr);
        return 2;
    }
    if (build_config(&cli, &cfg, err, sizeof(err)) < 0) {
        fprintf(stderr, "fart-channeld: %s\n", err);
        return 2;
    }
    rc = ch_medium_run(&cfg, build_config, &cli);
    ch_config_free(&cfg);
    return rc;
}
