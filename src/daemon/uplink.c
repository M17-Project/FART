/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Forwarding between the radio link and another network:
 *   - a hotspot forwards the IP datagrams of its clients to its uplink
 *     ([uplink] interface): the radio is inside, the uplink outside;
 *   - a client with [lan] ipv4 = nat forwards the IPv4 datagrams of the
 *     hosts of its wired network to the radio link, behind the address
 *     that its hotspot gave it: the wired network is inside, the radio
 *     outside.
 *
 * fartd forwards and translates addresses, it never filters. The NAT is
 * set by the program of [net] netfilter_cmd (tools/uplink/fart-uplink),
 * which fartd runs with "start" or "stop" and the settings in its
 * environment. The forwarding goes on only after "start" ended with 0,
 * and at the end the forwarding goes off before "stop", so the station
 * never forwards without its NAT. A hotspot sets the flag UPLINK of its
 * BEACON while it forwards (fart_mac_set_uplink()). Routed IPv4 and IPv6 need no program.
 *
 * The program runs as a child process that the station loop never waits
 * for: fd_uplink_step() collects its exit status, and a program that
 * runs longer than FD_UPLINK_CMD_MS is killed and counts as failed. A
 * failed start is tried again after FD_UPLINK_RETRY_MS.
 *
 * States: off (not configured), waiting (an interface is missing or
 * down, or the client has no IPv4 address), starting (the program runs),
 * up, failed (until the next try).
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <net/route.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "log.h"
#include "station.h"

extern char **environ;

#define POLL_MS  200.0
#define AUTO_MS 5000.0       /* [uplink] interface = auto: route check */

static const char *const state_names[] = {
    [FD_UPLINK_OFF] = "off",         [FD_UPLINK_WAITING] = "waiting",
    [FD_UPLINK_STARTING] = "starting", [FD_UPLINK_UP] = "up",
    [FD_UPLINK_FAILED] = "failed",
};

const char *fd_uplink_state_name(unsigned state)
{
    return state < sizeof(state_names) / sizeof(state_names[0])
               ? state_names[state] : "?";
}

const char *fd_fwd_mode_name(unsigned mode)
{
    return mode == FD_FWD_NAT ? "nat" : mode == FD_FWD_ROUTED ? "routed"
                                                              : "off";
}

static void set_state(struct fd_uplink *u, unsigned state)
{
    if (u->state == state)
        return;
    u->state = (uint8_t)state;
    u->state_ms = fd_mono_ms();
}

/* The interface exists and is up. */
static bool if_up(const char *name)
{
    struct ifreq ifr;
    int s, rc;

    if (!name[0])
        return false;
    s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0)
        return false;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, IFNAMSIZ, "%s", name);
    rc = ioctl(s, SIOCGIFFLAGS, &ifr);
    close(s);
    return rc == 0 && (ifr.ifr_flags & IFF_UP);
}

/* The interface of the IPv4 default route with the lowest metric, other
 * than the radio link. "" when there is none. */
static void default_route_if(const char *skip, char *out, size_t len)
{
    FILE *f = fopen("/proc/net/route", "r");
    char line[256], ifn[32];
    unsigned long dst, gw, flags, mask, metric, best = ~0ul;
    int refcnt, use;

    out[0] = 0;
    if (!f)
        return;
    if (!fgets(line, sizeof(line), f)) {   /* the head line */
        fclose(f);
        return;
    }
    while (fgets(line, sizeof(line), f))
        if (sscanf(line, "%31s %lx %lx %lx %d %d %lu %lx", ifn, &dst, &gw,
                   &flags, &refcnt, &use, &metric, &mask) == 8 &&
            dst == 0 && mask == 0 && (flags & RTF_UP) &&
            strcmp(ifn, skip) && metric < best && strlen(ifn) < len) {
            best = metric;
            snprintf(out, len, "%s", ifn);
        }
    fclose(f);
}

/* The program of [net] netfilter_cmd with the word and the settings in
 * the environment. 0, or -1 when it could not be started. */
static int run_cmd(struct fd_station *st, const char *word)
{
    struct fd_uplink *u = &st->uplink;
    const struct fd_config *cfg = &st->cfg;
    char vars[7][160];
    char *argv[3], **envp;
    size_t n = 0, k = 0;
    posix_spawn_file_actions_t fa;
    pid_t pid;
    int rc;

    snprintf(vars[0], sizeof(vars[0]), "FART_NAME=%s", cfg->name);
    snprintf(vars[1], sizeof(vars[1]), "FART_ROLE=%s",
             cfg->role == FART_MAC_ROLE_CLIENT ? "client" : "hotspot");
    snprintf(vars[2], sizeof(vars[2]), "FART_IN_IF=%s", u->in_if);
    snprintf(vars[3], sizeof(vars[3]), "FART_OUT_IF=%s", u->out_if);
    snprintf(vars[4], sizeof(vars[4]), "FART_IPV4=%s",
             fd_fwd_mode_name(u->ipv4));
    snprintf(vars[5], sizeof(vars[5]), "FART_IPV6=%s",
             fd_fwd_mode_name(u->ipv6));
    vars[6][0] = 0;
    if (cfg->role == FART_MAC_ROLE_HOTSPOT && cfg->ipv4_prefix) {
        uint32_t ip = (uint32_t)cfg->ipv4[0] << 24 | cfg->ipv4[1] << 16 |
                      cfg->ipv4[2] << 8 | cfg->ipv4[3];
        uint32_t mask = ~0u << (32 - cfg->ipv4_prefix);

        ip &= mask;
        snprintf(vars[6], sizeof(vars[6]), "FART_NET4=%u.%u.%u.%u/%u",
                 ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255,
                 cfg->ipv4_prefix);
    } else {
        snprintf(vars[6], sizeof(vars[6]), "FART_NET4=");
    }
    while (environ && environ[n])
        n++;
    envp = calloc(n + 8, sizeof(*envp));
    if (!envp)
        return -1;
    for (size_t i = 0; i < n; i++)
        if (strncmp(environ[i], "FART_", 5))
            envp[k++] = environ[i];
    for (size_t i = 0; i < 7; i++)
        envp[k++] = vars[i];
    argv[0] = (char *)cfg->netfilter_cmd;
    argv[1] = (char *)word;
    argv[2] = NULL;
    /* the output of the program goes to the log of fartd */
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, STDERR_FILENO, STDOUT_FILENO);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null",
                                     O_RDONLY, 0);
    rc = posix_spawnp(&pid, cfg->netfilter_cmd, &fa, NULL, argv, envp);
    posix_spawn_file_actions_destroy(&fa);
    free(envp);
    u->cmd_runs++;
    if (rc != 0) {
        fd_log(FD_LOG_ERROR, "uplink: cannot run %s: %s", cfg->netfilter_cmd,
               strerror(rc));
        u->cmd_fails++;
        u->cmd_status = 127;
        return -1;
    }
    fd_log(FD_LOG_INFO, "uplink: %s %s (%s -> %s)", cfg->netfilter_cmd, word,
           u->in_if, u->out_if);
    u->pid = pid;
    u->pid_stop = !strcmp(word, "stop");
    u->pid_deadline_ms = fd_mono_ms() + u->cmd_ms;
    return 0;
}

/* The exit status of the program, or -1 while it runs. wait: until it
 * has ended (with the time limit). */
static int reap(struct fd_station *st, bool wait)
{
    struct fd_uplink *u = &st->uplink;
    int status, code;
    pid_t r;

    for (;;) {
        r = waitpid(u->pid, &status, WNOHANG);
        if (r == u->pid)
            break;
        if (r < 0 && errno != EINTR) {
            status = -1;
            break;
        }
        if (fd_mono_ms() >= u->pid_deadline_ms) {
            fd_log(FD_LOG_ERROR, "uplink: %s %s runs longer than %.1f s, "
                   "killed", st->cfg.netfilter_cmd,
                   u->pid_stop ? "stop" : "start", u->cmd_ms / 1000.0);
            kill(u->pid, SIGKILL);
            waitpid(u->pid, &status, 0);
            status = -1;
            break;
        }
        if (!wait)
            return -1;
        usleep(10000);
    }
    u->pid = 0;
    code = status >= 0 && WIFEXITED(status) ? WEXITSTATUS(status) : 128;
    u->cmd_status = code;
    if (code != 0) {
        u->cmd_fails++;
        if (code == 3) {
            if (!u->cmd_missing)
                fd_log(FD_LOG_ERROR, "uplink: %s %s: no nft or no "
                       "nf_tables in the kernel, so no NAT (configuration)",
                       st->cfg.netfilter_cmd, u->pid_stop ? "stop" : "start");
            u->cmd_missing = true;
        } else {
            fd_log(FD_LOG_ERROR, "uplink: %s %s failed (status %d)",
                   st->cfg.netfilter_cmd, u->pid_stop ? "stop" : "start",
                   code);
        }
    }
    return code;
}

/* The forwarding of the kernel on, after the NAT is in place. */
static void forward_on(struct fd_station *st)
{
    struct fd_uplink *u = &st->uplink;

    if (st->cfg.uplink_forward || st->cfg.role == FART_MAC_ROLE_CLIENT) {
        if (u->ipv4 != FD_FWD_OFF) {
            fd_ip4fwd_set(&u->fwd_in, u->in_if);
            fd_ip4fwd_set(&u->fwd_out, u->out_if);
        }
        if (u->ipv6 != FD_FWD_OFF && fd_ip6fwd_get() == 0) {
            char key[80];

            u->ip6_held = true;
            /* With forwarding on, the kernel ignores router advertisements
             * on an interface with accept_ra 1, and the uplink would lose
             * its address and default route from SLAAC: 2 keeps them. */
            snprintf(key, sizeof(key), "net/ipv6/conf/%s/accept_ra",
                     u->out_if);
            if (fd_sysctl_get(key) == '1')
                fd_sysctl_set(&u->accept_ra, key, '2');
        }
    }
    set_state(u, FD_UPLINK_UP);
    if (st->mac && st->cfg.role == FART_MAC_ROLE_HOTSPOT)
        fart_mac_set_uplink(st->mac, true);     /* UPLINK in the BEACON */
    fd_log(FD_LOG_INFO, "uplink: up, %s -> %s, IPv4 %s, IPv6 %s", u->in_if,
           u->out_if, fd_fwd_mode_name(u->ipv4), fd_fwd_mode_name(u->ipv6));
}

/* The forwarding off and back to what it was, then the NAT off. wait:
 * the station ends, so wait for the program. */
static void stop(struct fd_station *st, bool wait)
{
    struct fd_uplink *u = &st->uplink;

    if (u->pid && !u->pid_stop) {   /* a start that runs: it is over */
        kill(u->pid, SIGKILL);
        u->pid_deadline_ms = fd_mono_ms();
    }
    if (u->pid)
        reap(st, true);
    if (u->state == FD_UPLINK_UP) {
        if (st->mac && st->cfg.role == FART_MAC_ROLE_HOTSPOT)
            fart_mac_set_uplink(st->mac, false);
        fd_log(FD_LOG_INFO, "uplink: down (%s -> %s)", u->in_if, u->out_if);
    }
    fd_sysctl_restore(&u->accept_ra);
    fd_sysctl_restore(&u->fwd_in);
    fd_sysctl_restore(&u->fwd_out);
    if (u->ip6_held)
        fd_ip6fwd_put();
    u->ip6_held = false;
    if (u->nat_set && run_cmd(st, "stop") == 0 && wait)
        reap(st, true);
    u->nat_set = false;
}

void fd_uplink_open(struct fd_station *st)
{
    struct fd_uplink *u = &st->uplink;
    const struct fd_config *cfg = &st->cfg;

    memset(u, 0, sizeof(*u));
    u->cmd_status = -1;
    u->cmd_ms = FD_UPLINK_CMD_MS;
    u->retry_ms = FD_UPLINK_RETRY_MS;
    if (cfg->role == FART_MAC_ROLE_HOTSPOT &&
        (cfg->uplink_if[0] || cfg->uplink_auto)) {
        u->ipv4 = cfg->uplink_ipv4;
        u->ipv6 = cfg->ipv6_mode == FD_IPV6_OFF ? FD_FWD_OFF : cfg->uplink_ipv6;
    } else if (cfg->role == FART_MAC_ROLE_CLIENT &&
               cfg->lan_ipv4 == FD_FWD_NAT) {
        u->ipv4 = FD_FWD_NAT;
        u->ipv6 = FD_FWD_OFF;
    } else {
        return;
    }
    u->on = true;
    set_state(u, FD_UPLINK_WAITING);
}

void fd_uplink_step(struct fd_station *st)
{
    struct fd_uplink *u = &st->uplink;
    const struct fd_config *cfg = &st->cfg;
    char in[16], out[16];
    double now;
    bool ready;

    if (!u->on)
        return;
    now = fd_mono_ms();
    if (u->pid) {
        bool was_stop = u->pid_stop;
        int code = reap(st, false);

        if (code < 0)
            return;
        if (!was_stop && u->state == FD_UPLINK_STARTING) {
            if (code == 0) {
                forward_on(st);
            } else {
                set_state(u, FD_UPLINK_FAILED);
                u->next_ms = now + u->retry_ms;
            }
        }
    }
    if (now < u->poll_ms)
        return;
    u->poll_ms = now + POLL_MS;

    /* the interfaces that the station should forward between now */
    if (cfg->role == FART_MAC_ROLE_CLIENT) {
        snprintf(in, sizeof(in), "%s", cfg->lan_if);
        snprintf(out, sizeof(out), "%s", cfg->tun_name);
    } else {
        snprintf(in, sizeof(in), "%s", cfg->tun_name);
        if (cfg->uplink_auto) {
            if (now >= u->auto_ms) {
                default_route_if(cfg->tun_name, u->auto_if,
                                 sizeof(u->auto_if));
                u->auto_ms = now + AUTO_MS;
            }
            snprintf(out, sizeof(out), "%s", u->auto_if);
        } else {
            snprintf(out, sizeof(out), "%s", cfg->uplink_if);
        }
    }
    ready = st->tun_fd >= 0 && if_up(in) && if_up(out) &&
            (cfg->role != FART_MAC_ROLE_CLIENT || st->own_ip);

    switch (u->state) {
    case FD_UPLINK_UP:
        if (ready && !strcmp(in, u->in_if) && !strcmp(out, u->out_if))
            break;
        stop(st, false);
        set_state(u, FD_UPLINK_WAITING);
        break;
    case FD_UPLINK_STARTING:
        break;
    case FD_UPLINK_FAILED:
        if (now < u->next_ms)
            break;
        set_state(u, FD_UPLINK_WAITING);
        /* fall through */
    default:
        if (!ready || u->pid)     /* the stop of the last run first */
            break;
        snprintf(u->in_if, sizeof(u->in_if), "%s", in);
        snprintf(u->out_if, sizeof(u->out_if), "%s", out);
        if (u->ipv4 != FD_FWD_NAT) {
            forward_on(st);
        } else if (run_cmd(st, "start") == 0) {
            u->nat_set = true;       /* stop removes what it left */
            set_state(u, FD_UPLINK_STARTING);
        } else {
            set_state(u, FD_UPLINK_FAILED);
            u->next_ms = now + u->retry_ms;
        }
        break;
    }
}

void fd_uplink_close(struct fd_station *st)
{
    struct fd_uplink *u = &st->uplink;

    if (!u->on)
        return;
    stop(st, true);
    set_state(u, FD_UPLINK_OFF);
    u->on = false;
}
