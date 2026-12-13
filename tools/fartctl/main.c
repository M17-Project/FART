/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fartctl: talk to a running fartd over its control socket.
 *
 * fartd answers with "section.key=value" lines and table rows
 * ("neighbour key=value key=value"). fartctl prints them as text for
 * people (default), unchanged (--raw) or as one JSON object (--json).
 *
 * The commands and the fields of their answers are documented in
 * src/daemon/ctl_cmds.def and ctl_fields.def. fartctl compiles the same
 * tables as fartd and answers "help" from them, without a daemon.
 */
#include <errno.h>
#include <getopt.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "doc_text.h"

#define FARTCTL_RUN_DIR       "/run/fart"
#define FARTCTL_SYSTEM_SOCKET FARTCTL_RUN_DIR "/fartd.ctl"
#define REPLY_MAX 65536
#define MAX_LINES 2048
#define MAX_COLS  64

static const struct cli_opt {
    const char *sh, *lg, *arg, *doc;
} cli_opts[] = {
#define OPT(sh, lg, arg, key, doc) { #sh, lg, arg, doc },
#include "fartctl_opts.def"
#undef OPT
};
#define NOPTS (sizeof(cli_opts) / sizeof(cli_opts[0]))

static const struct cmd {
    const char *word, *args, *output, *summary, *doc;
} cmds[] = {
#define CTL_CMD(word, args, output, summary, doc) \
    { #word, args, output, summary, doc },
#include "ctl_cmds.def"
#undef CTL_CMD
};
#define NCMDS (sizeof(cmds) / sizeof(cmds[0]))

/* Sections ('S') and tables ('T') with their fields ('f', 'c'), in the
 * order of ctl_fields.def. */
static const struct field {
    char kind;
    const char *group, *key, *unit, *doc;
} fields[] = {
#define CTL_SECTION(sec, doc) { 'S', #sec, "", "", doc },
#define CTL_TABLE(tab, doc) { 'T', #tab, "", "", doc },
#define CTL_F(sec, key, unit, doc) { 'f', #sec, #key, unit, doc },
#define CTL_C(tab, col, unit, doc) { 'c', #tab, #col, unit, doc },
#include "ctl_fields.def"
#undef CTL_SECTION
#undef CTL_TABLE
#undef CTL_F
#undef CTL_C
};
#define NFIELDS (sizeof(fields) / sizeof(fields[0]))

static void print_form(FILE *f, const struct cmd *c)
{
    char form[96];

    snprintf(form, sizeof(form), "%s%s%s", c->word, c->args[0] ? " " : "",
             c->args);
    if (strlen(form) > 21)
        fprintf(f, "  %s\n  %-21s %s\n", form, "", c->summary);
    else
        fprintf(f, "  %-21s %s\n", form, c->summary);
}

static void usage(FILE *f)
{
    fprintf(f, "usage: fartctl [OPTION...] COMMAND [ARG...]\n\n");
    for (size_t i = 0; i < NOPTS; i++)
        doc_option(f, cli_opts[i].sh, cli_opts[i].lg, cli_opts[i].arg,
                   cli_opts[i].doc);
    fprintf(f, "\ncommands:\n");
    for (size_t i = 0; i < NCMDS; i++)
        print_form(f, &cmds[i]);
    fprintf(f,
"\n"
"'fartctl help COMMAND' shows the syntax of a command and the fields\n"
"of its output.\n"
"\n"
"exit status: 0 = ok, 1 = no answer or error from fartd, 2 = invalid command line\n");
}

/* One section or table of an answer, with its fields. */
static void help_group(const char *name)
{
    bool table = name[0] == '+';

    if (table)
        name++;
    for (size_t i = 0; i < NFIELDS; i++) {
        const struct field *g = &fields[i];

        if (g->kind != (table ? 'T' : 'S') || strcmp(g->group, name))
            continue;
        printf("\n%s %s\n", table ? "table" : "section", name);
        doc_wrap(stdout, g->doc, 2, 78, 1);
        for (size_t k = i + 1; k < NFIELDS && fields[k].kind ==
             (table ? 'c' : 'f'); k++) {
            const struct field *x = &fields[k];

            if (x->unit[0])
                printf("\n  %s  (%s)\n", x->key, x->unit);
            else
                printf("\n  %s\n", x->key);
            doc_wrap(stdout, x->doc, 6, 78, 1);
        }
    }
}

/* "help WORD": the forms of the command, what it does, and its answer. */
static int help_command(const char *word)
{
    char seen[512] = " ";
    bool any = false;

    for (size_t i = 0; i < NCMDS; i++)
        if (!strcmp(cmds[i].word, word)) {
            print_form(stdout, &cmds[i]);
            any = true;
        }
    if (!any) {
        fprintf(stderr, "fartctl: unknown command '%s', try fartctl help\n",
                word);
        return 2;
    }
    for (size_t i = 0; i < NCMDS; i++)
        if (!strcmp(cmds[i].word, word)) {
            putchar('\n');
            doc_wrap(stdout, cmds[i].doc, 0, 78, 1);
        }
    for (size_t i = 0; i < NCMDS; i++) {
        char out[512], *save = NULL;

        if (strcmp(cmds[i].word, word))
            continue;
        snprintf(out, sizeof(out), "%s", cmds[i].output);
        for (char *o = strtok_r(out, " ", &save); o;
             o = strtok_r(NULL, " ", &save)) {
            char tag[64];

            snprintf(tag, sizeof(tag), " %s ", o);
            if (strstr(seen, tag) ||
                strlen(seen) + strlen(tag) >= sizeof(seen))
                continue;
            strcat(seen, tag + 1);
            help_group(o);
        }
    }
    return 0;
}

static bool is_number(const char *s)
{
    char *end;

    if (!*s || (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')))
        return false;
    if (!strcmp(s, "nan") || !strcmp(s, "-nan") || !strcmp(s, "inf") ||
        !strcmp(s, "-inf"))
        return false;
    strtod(s, &end);
    return *end == '\0';
}

static void json_value(const char *v)
{
    if (is_number(v)) {
        fputs(v, stdout);
        return;
    }
    if (!strcmp(v, "nan") || !strcmp(v, "-nan")) {
        fputs("null", stdout);
        return;
    }
    putchar('"');
    for (; *v; v++) {
        if (*v == '"' || *v == '\\')
            putchar('\\');
        if ((unsigned char)*v >= 0x20)
            putchar(*v);
    }
    putchar('"');
}

/* A data line: "sec.key=value" (row = false) or "name k=v k=v" (row). */
struct line {
    bool row;
    char *name;            /* section or row name */
    char *key, *val;       /* value line */
    int ncol;              /* row */
    char *ck[MAX_COLS], *cv[MAX_COLS];
};

static struct line lines[MAX_LINES];
static int nlines;

static void parse(char *text)
{
    char *save = NULL;

    for (char *l = strtok_r(text, "\n", &save); l && nlines < MAX_LINES;
         l = strtok_r(NULL, "\n", &save)) {
        struct line *ln = &lines[nlines];
        char *sp = strchr(l, ' '), *eq = strchr(l, '='), *dot;

        memset(ln, 0, sizeof(*ln));
        if (sp && (!eq || sp < eq)) {
            char *s2 = NULL;
            ln->row = true;
            *sp = '\0';
            ln->name = l;
            for (char *w = strtok_r(sp + 1, " ", &s2); w && ln->ncol < MAX_COLS;
                 w = strtok_r(NULL, " ", &s2)) {
                char *e = strchr(w, '=');
                if (!e)
                    continue;
                *e = '\0';
                ln->ck[ln->ncol] = w;
                ln->cv[ln->ncol++] = e + 1;
            }
            nlines++;
            continue;
        }
        dot = strchr(l, '.');
        if (!eq || !dot || dot > eq)
            continue;
        *dot = '\0';
        *eq = '\0';
        ln->name = l;
        ln->key = dot + 1;
        ln->val = eq + 1;
        nlines++;
    }
}

static void print_human(void)
{
    const char *sec = "";

    for (int i = 0; i < nlines; i++) {
        struct line *ln = &lines[i];
        if (ln->row)
            continue;
        if (strcmp(sec, ln->name)) {
            sec = ln->name;
            printf("%s[%s]\n", i ? "\n" : "", sec);
        }
        printf("  %-22s %s\n", ln->key, ln->val);
    }
    /* Tables: rows with the same name, columns sized to the content. */
    for (int i = 0; i < nlines; i++) {
        struct line *h = &lines[i];
        size_t w[MAX_COLS];
        bool first = true;

        if (!h->row)
            continue;
        for (int k = 0; k < i; k++)
            if (lines[k].row && !strcmp(lines[k].name, h->name))
                first = false;
        if (!first)
            continue;
        for (int c = 0; c < h->ncol; c++)
            w[c] = strlen(h->ck[c]);
        for (int k = i; k < nlines; k++)
            if (lines[k].row && !strcmp(lines[k].name, h->name))
                for (int c = 0; c < lines[k].ncol && c < h->ncol; c++)
                    if (strlen(lines[k].cv[c]) > w[c])
                        w[c] = strlen(lines[k].cv[c]);
        printf("\n[%s]\n ", h->name);
        for (int c = 0; c < h->ncol; c++)
            printf(" %-*s", (int)w[c], h->ck[c]);
        putchar('\n');
        for (int k = i; k < nlines; k++) {
            if (!lines[k].row || strcmp(lines[k].name, h->name))
                continue;
            putchar(' ');
            for (int c = 0; c < lines[k].ncol && c < h->ncol; c++)
                printf(" %-*s", (int)w[c], lines[k].cv[c]);
            putchar('\n');
        }
    }
}

static void print_json(void)
{
    const char *sec = "";
    bool any = false;

    putchar('{');
    for (int i = 0; i < nlines; i++) {
        struct line *ln = &lines[i];
        if (ln->row)
            continue;
        if (strcmp(sec, ln->name)) {
            if (*sec)
                putchar('}');
            sec = ln->name;
            printf("%s\"%s\":{", any ? "," : "", sec);
            any = true;
        } else {
            putchar(',');
        }
        printf("\"%s\":", ln->key);
        json_value(ln->val);
    }
    if (*sec)
        putchar('}');
    for (int i = 0; i < nlines; i++) {
        struct line *h = &lines[i];
        bool first = true, firstrow = true;

        if (!h->row)
            continue;
        for (int k = 0; k < i; k++)
            if (lines[k].row && !strcmp(lines[k].name, h->name))
                first = false;
        if (!first)
            continue;
        printf("%s\"%ss\":[", any ? "," : "", h->name);
        any = true;
        for (int k = i; k < nlines; k++) {
            if (!lines[k].row || strcmp(lines[k].name, h->name))
                continue;
            printf("%s{", firstrow ? "" : ",");
            firstrow = false;
            for (int c = 0; c < lines[k].ncol; c++) {
                printf("%s\"%s\":", c ? "," : "", lines[k].ck[c]);
                json_value(lines[k].cv[c]);
            }
            putchar('}');
        }
        putchar(']');
    }
    puts("}");
}

int main(int argc, char **argv)
{
    static struct option opts[NOPTS + 1];
    /* "+": the options end at the command, whose words may start with "-" */
    static char optstring[2 * NOPTS + 2] = "+";
    static char reply[REPLY_MAX];
    char path[108] = "", cmd[512] = "";
    const char *env = getenv("FARTCTL_SOCKET");
    struct sockaddr_un sa;
    struct pollfd pfd;
    bool raw = false, json = false;
    char *body;
    ssize_t n;
    int c, fd;

    /* Default: $FARTCTL_SOCKET, the socket of the system service if it
     * is there, else fartd-fart0.ctl in this directory. */
    snprintf(path, sizeof(path), "%s", env && *env ? env :
             access(FARTCTL_SYSTEM_SOCKET, F_OK) == 0 ? FARTCTL_SYSTEM_SOCKET :
             "fartd-fart0.ctl");
    for (size_t i = 0; i < NOPTS; i++) {
        opts[i].name = cli_opts[i].lg;
        opts[i].has_arg = cli_opts[i].arg[0] ? required_argument
                                             : no_argument;
        opts[i].val = cli_opts[i].sh[0];
        snprintf(optstring + strlen(optstring), 3, "%s%s", cli_opts[i].sh,
                 cli_opts[i].arg[0] ? ":" : "");
    }
    while ((c = getopt_long(argc, argv, optstring, opts, NULL)) != -1) {
        switch (c) {
        case 's':
            if (strlen(optarg) >= sizeof(path)) {
                fprintf(stderr, "fartctl: socket path too long\n");
                return 2;
            }
            strcpy(path, optarg);
            break;
        case 'n':
            /* a system service first (fartd@NAME.service), then the
             * working directory */
            if (snprintf(path, sizeof(path), FARTCTL_RUN_DIR "/fartd-%s.ctl",
                         optarg) >= (int)sizeof(path)) {
                fprintf(stderr, "fartctl: name too long\n");
                return 2;
            }
            if (access(path, F_OK) != 0)
                snprintf(path, sizeof(path), "fartd-%s.ctl", optarg);
            break;
        case 'r': raw = true; break;
        case 'j': json = true; break;
        case 'h': usage(stdout); return 0;
        default: usage(stderr); return 2;
        }
    }
    if (optind >= argc) {
        usage(stderr);
        return 2;
    }
    if (!strcmp(argv[optind], "help")) {
        if (optind + 1 < argc)
            return help_command(argv[optind + 1]);
        usage(stdout);
        return 0;
    }
    for (int i = optind; i < argc; i++) {
        if (strlen(cmd) + strlen(argv[i]) + 2 > sizeof(cmd)) {
            fprintf(stderr, "fartctl: command too long\n");
            return 2;
        }
        if (i > optind)
            strcat(cmd, " ");
        strcat(cmd, argv[i]);
    }

    fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strcpy(sa.sun_path, path);
    if (fd < 0 || connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        fprintf(stderr, "fartctl: %s: %s\n", path, strerror(errno));
        return 1;
    }
    if (send(fd, cmd, strlen(cmd), MSG_NOSIGNAL) < 0) {
        fprintf(stderr, "fartctl: send: %s\n", strerror(errno));
        return 1;
    }
    pfd.fd = fd;
    pfd.events = POLLIN;
    if (poll(&pfd, 1, 5000) <= 0 ||
        (n = recv(fd, reply, sizeof(reply) - 1, 0)) <= 0) {
        fprintf(stderr, "fartctl: no answer from fartd\n");
        return 1;
    }
    close(fd);
    reply[n] = '\0';
    if (strncmp(reply, "ok", 2)) {
        fprintf(stderr, "fartctl: %s", reply);
        return 1;
    }
    body = strchr(reply, '\n');
    body = body ? body + 1 : reply + strlen(reply);
    if (raw) {
        fputs(body, stdout);
        return 0;
    }
    parse(body);
    if (json)
        print_json();
    else
        print_human();
    return 0;
}
