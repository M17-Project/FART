/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The uplink of a hotspot and the NAT of a client (uplink.c) against a
 * fake netfilter program and a fake /proc/sys in a temporary directory:
 * the program runs before the forwarding goes on, a failed, hanging or
 * missing program keeps the forwarding off, only the settings that fartd
 * changed are put back, and the program gets its environment. The
 * interfaces are "lo", which every host has and which is up.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "config.h"
#include "station.h"

static int failures;

#define CHECK(cond) do { \
        if (!(cond)) { \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            failures++; \
        } \
    } while (0)

static char dir[64], log_path[96];

static void put(const char *rel, const char *val)
{
    char p[400];
    FILE *f;

    snprintf(p, sizeof(p), "%s/%s", dir, rel);
    f = fopen(p, "w");
    if (f) {
        fputs(val, f);
        fclose(f);
    }
}

static char get(const char *rel)
{
    char p[400];
    FILE *f;
    int c;

    snprintf(p, sizeof(p), "%s/%s", dir, rel);
    f = fopen(p, "r");
    if (!f)
        return '?';
    c = fgetc(f);
    fclose(f);
    return (char)c;
}

static bool in_log(const char *text)
{
    char line[512];
    bool found = false;
    FILE *f = fopen(log_path, "r");

    if (!f)
        return false;
    while (!found && fgets(line, sizeof(line), f))
        found = strstr(line, text) != NULL;
    fclose(f);
    return found;
}

static void mode(const char *m)        /* the next runs of the program */
{
    put("mode", m);
}

static void sysctls(char fwd4, char fwd6, char ra)
{
    char v[3] = { 0, '\n', 0 };

    v[0] = fwd4;
    put("sys/net/ipv4/conf/lo/forwarding", v);
    v[0] = fwd6;
    put("sys/net/ipv6/conf/all/forwarding", v);
    v[0] = ra;
    put("sys/net/ipv6/conf/lo/accept_ra", v);
}

/* Step until the state is reached, at most ms. */
static bool step_until(struct fd_station *st, unsigned state, double ms)
{
    for (double t = 0; t < ms; t += 10) {
        fd_uplink_step(st);
        if (st->uplink.state == state)
            return true;
        usleep(10000);
    }
    return st->uplink.state == state;
}

static void station(struct fd_station *st, enum fart_mac_role role,
                    uint8_t ipv4)
{
    memset(st, 0, sizeof(*st));
    fd_config_defaults(&st->cfg);
    snprintf(st->cfg.name, sizeof(st->cfg.name), "ap");
    snprintf(st->cfg.tun_name, sizeof(st->cfg.tun_name), "lo");
    snprintf(st->cfg.netfilter_cmd, sizeof(st->cfg.netfilter_cmd),
             "%s/nat.sh", dir);
    st->cfg.role = role;
    st->tun_fd = 0;
    if (role == FART_MAC_ROLE_HOTSPOT) {
        snprintf(st->cfg.uplink_if, sizeof(st->cfg.uplink_if), "lo");
        st->cfg.uplink_ipv4 = ipv4;
        memcpy(st->cfg.ipv4, (uint8_t[]){ 10, 73, 0, 1 }, 4);
        st->cfg.ipv4_prefix = 24;
    } else {
        snprintf(st->cfg.lan_if, sizeof(st->cfg.lan_if), "lo");
        st->cfg.lan_ipv4 = FD_FWD_NAT;
    }
    unlink(log_path);
    fd_uplink_open(st);
    st->uplink.cmd_ms = 500;
    st->uplink.retry_ms = 300;
}

int main(void)
{
    static struct fd_station st;
    char script[400];
    FILE *f;

    /* in the working directory (the build directory under ctest), short
     * enough for the paths of the settings */
    snprintf(dir, sizeof(dir), "./uplink-test-%d", (int)getpid());
    snprintf(log_path, sizeof(log_path), "%s/log", dir);
    mkdir(dir, 0700);
    {
        static const char *const dirs[] = {
            "sys", "sys/net", "sys/net/ipv4", "sys/net/ipv4/conf",
            "sys/net/ipv4/conf/lo", "sys/net/ipv6", "sys/net/ipv6/conf",
            "sys/net/ipv6/conf/all", "sys/net/ipv6/conf/lo",
        };
        char p[400];

        for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
            snprintf(p, sizeof(p), "%s/%s", dir, dirs[i]);
            mkdir(p, 0700);
        }
    }
    snprintf(script, sizeof(script), "%s/sys", dir);
    fd_sysctl_root = strdup(script);
    /* The fake program: logs its word, its environment and the IPv4
     * forwarding at its start, then does what the file mode says. */
    snprintf(script, sizeof(script), "%s/nat.sh", dir);
    f = fopen(script, "w");
    if (!f)
        return 1;
    fprintf(f, "#!/bin/sh\n"
               "D=%s\n"
               "echo \"run $1 fwd=$(cat $D/sys/net/ipv4/conf/lo/forwarding)"
               " name=$FART_NAME role=$FART_ROLE in=$FART_IN_IF"
               " out=$FART_OUT_IF ipv4=$FART_IPV4 ipv6=$FART_IPV6"
               " net4=$FART_NET4.\" >>$D/log\n"
               "[ \"$1\" = stop ] && exit 0\n"
               "case $(cat $D/mode) in\n"
               "ok) exit 0;; fail) exit 1;; missing) exit 3;;\n"
               "hang) exec sleep 30;; esac\n", dir);
    fclose(f);
    chmod(script, 0755);
    setenv("FART_JUNK", "1", 1);    /* fartd does not pass its own */

    /* hotspot with NAT: the program first, then the forwarding */
    sysctls('0', '0', '1');
    mode("ok");
    station(&st, FART_MAC_ROLE_HOTSPOT, FD_FWD_NAT);
    CHECK(st.uplink.on && st.uplink.state == FD_UPLINK_WAITING);
    CHECK(step_until(&st, FD_UPLINK_UP, 3000));
    CHECK(in_log("run start fwd=0 name=ap role=hotspot in=lo out=lo "
                 "ipv4=nat ipv6=routed net4=10.73.0.0/24."));
    CHECK(!in_log("FART_JUNK"));
    CHECK(get("sys/net/ipv4/conf/lo/forwarding") == '1');
    CHECK(get("sys/net/ipv6/conf/all/forwarding") == '1');
    CHECK(get("sys/net/ipv6/conf/lo/accept_ra") == '2');
    CHECK(st.uplink.cmd_runs == 1 && st.uplink.cmd_status == 0);
    fd_uplink_close(&st);
    CHECK(in_log("run stop fwd=0"));      /* forwarding off before stop */
    CHECK(get("sys/net/ipv4/conf/lo/forwarding") == '0');
    CHECK(get("sys/net/ipv6/conf/all/forwarding") == '0');
    CHECK(get("sys/net/ipv6/conf/lo/accept_ra") == '1');
    CHECK(st.uplink.state == FD_UPLINK_OFF);

    /* settings that the system made stay as they are */
    sysctls('1', '1', '0');
    station(&st, FART_MAC_ROLE_HOTSPOT, FD_FWD_NAT);
    CHECK(step_until(&st, FD_UPLINK_UP, 3000));
    CHECK(get("sys/net/ipv6/conf/lo/accept_ra") == '0');
    fd_uplink_close(&st);
    CHECK(get("sys/net/ipv4/conf/lo/forwarding") == '1');
    CHECK(get("sys/net/ipv6/conf/all/forwarding") == '1');

    /* a failed start: no forwarding, a new try later */
    sysctls('0', '0', '1');
    mode("fail");
    station(&st, FART_MAC_ROLE_HOTSPOT, FD_FWD_NAT);
    CHECK(step_until(&st, FD_UPLINK_FAILED, 3000));
    CHECK(get("sys/net/ipv4/conf/lo/forwarding") == '0');
    CHECK(st.uplink.cmd_fails == 1 && st.uplink.cmd_status == 1);
    mode("ok");
    CHECK(step_until(&st, FD_UPLINK_UP, 3000));
    CHECK(get("sys/net/ipv4/conf/lo/forwarding") == '1');
    fd_uplink_close(&st);

    /* a program that hangs is killed */
    mode("hang");
    station(&st, FART_MAC_ROLE_HOTSPOT, FD_FWD_NAT);
    CHECK(step_until(&st, FD_UPLINK_STARTING, 1000));
    CHECK(step_until(&st, FD_UPLINK_FAILED, 3000));
    CHECK(st.uplink.cmd_status == 128 && st.uplink.pid == 0);
    CHECK(get("sys/net/ipv4/conf/lo/forwarding") == '0');
    fd_uplink_close(&st);

    /* no nft: a configuration error, logged once */
    mode("missing");
    station(&st, FART_MAC_ROLE_HOTSPOT, FD_FWD_NAT);
    CHECK(step_until(&st, FD_UPLINK_FAILED, 3000));
    CHECK(st.uplink.cmd_missing && st.uplink.cmd_status == 3);
    fd_uplink_close(&st);

    /* a program that is not there */
    station(&st, FART_MAC_ROLE_HOTSPOT, FD_FWD_NAT);
    snprintf(st.cfg.netfilter_cmd, sizeof(st.cfg.netfilter_cmd),
             "%s/none.sh", dir);
    CHECK(step_until(&st, FD_UPLINK_FAILED, 3000));
    CHECK(st.uplink.cmd_status == 127);
    fd_uplink_close(&st);

    /* routed: no program */
    mode("ok");
    station(&st, FART_MAC_ROLE_HOTSPOT, FD_FWD_ROUTED);
    CHECK(step_until(&st, FD_UPLINK_UP, 3000));
    CHECK(st.uplink.cmd_runs == 0 && !in_log("run"));
    CHECK(get("sys/net/ipv4/conf/lo/forwarding") == '1');
    fd_uplink_close(&st);
    CHECK(get("sys/net/ipv4/conf/lo/forwarding") == '0' && !in_log("run"));

    /* an uplink that is not there */
    station(&st, FART_MAC_ROLE_HOTSPOT, FD_FWD_NAT);
    snprintf(st.cfg.uplink_if, sizeof(st.cfg.uplink_if), "nosuch0");
    CHECK(!step_until(&st, FD_UPLINK_UP, 500));
    CHECK(st.uplink.state == FD_UPLINK_WAITING && st.uplink.cmd_runs == 0);
    fd_uplink_close(&st);

    /* a client: NAT only while it has an address of its hotspot */
    station(&st, FART_MAC_ROLE_CLIENT, FD_FWD_NAT);
    CHECK(st.uplink.on && st.uplink.ipv6 == FD_FWD_OFF);
    CHECK(!step_until(&st, FD_UPLINK_UP, 500));
    st.own_ip = 0x0A49000Cu;
    CHECK(step_until(&st, FD_UPLINK_UP, 3000));
    CHECK(in_log("run start fwd=0 name=ap role=client in=lo out=lo "
                 "ipv4=nat ipv6=off net4=."));
    CHECK(get("sys/net/ipv6/conf/all/forwarding") == '0');
    st.own_ip = 0;
    CHECK(step_until(&st, FD_UPLINK_WAITING, 3000));
    CHECK(get("sys/net/ipv4/conf/lo/forwarding") == '0');
    fd_uplink_close(&st);
    CHECK(in_log("run stop"));

    /* nothing configured */
    memset(&st, 0, sizeof(st));
    fd_config_defaults(&st.cfg);
    fd_uplink_open(&st);
    CHECK(!st.uplink.on && st.uplink.state == FD_UPLINK_OFF);

    if (!failures) {
        char cmd[400];

        snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
        if (system(cmd) != 0)
            fprintf(stderr, "cannot remove %s\n", dir);
    }
    printf("%s\n", failures ? "FAIL" : "ok");
    return failures ? 1 : 0;
}
