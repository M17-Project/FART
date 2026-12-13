/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The node address of the station: where it comes from at the start,
 * what follows it when it changes, and "fartctl address".
 *
 *   [station] address = N      fixed
 *   [station] address = auto   the address stored in address_file (an
 *                              automatic address that moved after a
 *                              conflict, or "fartctl address new"; not
 *                              for a hotspot), else the hash of the
 *                              callsign
 *                              (fart_mac_addr_from_callsign()), else a
 *                              random address.
 *   [net] ipv4 = auto          10.73.H.L/16, H and L the high and the
 *                              low byte of the node address.
 *
 * The rules of a conflict are in the MAC (src/mac/mac.c, "node address").
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "log.h"
#include "station.h"

uint32_t fd_addr_ipv4(fart_addr_t node)
{
    return FD_IPV4_AUTO_NET | node;
}

/* The state file: "address=0xNNNN" and "callsign=CALL", one per line. */
int fd_addr_file_read(const char *path, const char *callsign,
                      fart_addr_t *addr)
{
    char line[128], cs[128] = "";
    unsigned long a = 0;
    FILE *f;

    if (!path || !path[0] || (f = fopen(path, "r")) == NULL)
        return -1;
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (!strncmp(line, "address=", 8))
            a = strtoul(line + 8, NULL, 0);
        else if (!strncmp(line, "callsign=", 9))
            snprintf(cs, sizeof(cs), "%s", line + 9);
    }
    fclose(f);
    /* the address of another callsign is not ours */
    if (a == 0 || a >= 0xFFFFu || strcasecmp(cs, callsign ? callsign : ""))
        return -1;
    *addr = (fart_addr_t)a;
    return 0;
}

/* Write the file (through a temporary file and rename), or remove it
 * with addr FART_ADDR_NONE. */
int fd_addr_file_write(const char *path, const char *callsign,
                       fart_addr_t addr)
{
    char tmp[FD_FILE_MAX + 8];
    FILE *f;

    if (!path || !path[0])
        return 0;
    if (addr == FART_ADDR_NONE)
        return unlink(path) == 0 || errno == ENOENT ? 0 : -1;
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if ((f = fopen(tmp, "w")) == NULL)
        return -1;
    fprintf(f, "# node address of fartd, see [station] address_file\n"
               "address=0x%04x\ncallsign=%s\n", addr, callsign ? callsign : "");
    if (fclose(f) != 0 || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* A random address from the seed of the station. */
static fart_addr_t addr_random(uint64_t seed)
{
    uint64_t x = seed + 0x9E3779B97F4A7C15ull;

    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    x ^= x >> 31;
    return (fart_addr_t)(1u + x % 0xFFFEu);
}

void fd_addr_start(const struct fd_config *cfg, fart_addr_t *addr,
                   bool *automatic, const char **source)
{
    /* A hotspot never moves: its clients know it by its address. */
    *automatic = cfg->role != FART_MAC_ROLE_HOTSPOT;
    if (cfg->address != FART_ADDR_NONE) {
        *addr = cfg->address;
        *automatic = false;
        *source = "config";
    } else if (cfg->role != FART_MAC_ROLE_HOTSPOT &&
               fd_addr_file_read(cfg->address_file, cfg->callsign,
                                 addr) == 0) {
        /* A hotspot does not take it: an address that moved while the
         * unit was a peer is not the one its clients know. The file
         * stays for the return to the role peer. */
        *source = "stored";
    } else if (cfg->callsign[0]) {
        *addr = fart_mac_addr_from_callsign(cfg->callsign);
        *source = "callsign";
    } else {
        *addr = addr_random(cfg->seed);
        *source = "random";
    }
}

/* This station's node address changed (MAC event, or fd_addr_cmd()): store it and
 * move what is built from it. The IPv6 addresses follow in ip6_apply(). */
void fd_addr_apply(struct fd_station *st)
{
    const struct fd_config *c = &st->cfg;
    struct fart_mac_addr_info ai;

    st->addr_dirty = false;
    fart_mac_get_addr_info(st->mac, &ai);
    fd_log(FD_LOG_INFO, "own address is now 0x%04x (%s, %s)", ai.addr,
           ai.automatic ? "automatic" : "fixed", st->addr_source);
    if (ai.automatic && c->address == FART_ADDR_NONE) {
        /* the hash of the callsign needs no file */
        bool def = c->callsign[0] &&
                   ai.addr == fart_mac_addr_from_callsign(c->callsign);

        if (fd_addr_file_write(c->address_file, c->callsign,
                               def ? FART_ADDR_NONE : ai.addr) != 0)
            fd_log(FD_LOG_WARN, "address_file %s: %s", c->address_file,
                   strerror(errno));
    }
    if (c->ipv4_auto)
        fd_station_set_ipv4(st, fd_addr_ipv4(ai.addr), FD_IPV4_AUTO_PREFIX);
}

/* The MAC reported a conflict: tell the operator, not for every frame. */
void fd_addr_conflict_log(struct fd_station *st)
{
    struct fart_mac_addr_info ai;
    char who[40] = "another station";

    st->addr_conf_dirty = false;
    fart_mac_get_addr_info(st->mac, &ai);
    if (ai.conflict_callsign[0])
        snprintf(who, sizeof(who), "%s", ai.conflict_callsign);
    else if (ai.conflict_uid)
        snprintf(who, sizeof(who), "the station with UID %08x",
                 ai.conflict_uid);
    if (ai.conflict) {
        /* the warning, and again every minute while the conflict lasts */
        if (!st->addr_conf_shown ||
            st->now - st->addr_conf_shown_t >= 60u * (uint64_t)st->clk_rate) {
            fd_log(FD_LOG_WARN, "ADDRESS CONFLICT: %s uses our node address "
                   "0x%04x and this station can not move. Set another "
                   "address (fartctl address new, or [station] address)",
                   who, ai.addr);
            st->addr_conf_shown = true;
            st->addr_conf_shown_t = st->now;
        }
        return;
    }
    st->addr_conf_shown = false;
    if (!st->addr_conf_logged ||
        st->now - st->addr_conf_log_t >= 10u * (uint64_t)st->clk_rate) {
        /* every frame of the other station reports it: one line in 10 s */
        fd_log(FD_LOG_INFO, "address conflict on 0x%04x with %s", ai.addr,
               who);
        st->addr_conf_logged = true;
        st->addr_conf_log_t = st->now;
    }
}

int fd_addr_cmd(struct fd_station *st, const char *arg, char *err,
                size_t errlen)
{
    const struct fd_config *c = &st->cfg;
    bool hotspot = c->role == FART_MAC_ROLE_HOTSPOT;
    struct fart_mac_neighbour nb[64];
    fart_addr_t addr = FART_ADDR_NONE;
    bool automatic = !hotspot;
    const char *source;
    size_t n;

    if (!strcmp(arg, "new")) {
        if (hotspot) {
            snprintf(err, errlen, "a hotspot has a fixed address: give the "
                     "number");
            return -1;
        }
        source = "random";
    } else if (!strcmp(arg, "auto")) {
        if (!c->callsign[0]) {
            snprintf(err, errlen, "no callsign: use 'new' or a number");
            return -1;
        }
        addr = fart_mac_addr_from_callsign(c->callsign);
        source = "callsign";
    } else if (fd_parse_addr(arg, &addr) == 0 && addr != FART_ADDR_NONE &&
               addr != FART_ADDR_BROADCAST) {
        automatic = false;
        source = "ctl";
    } else {
        snprintf(err, errlen, "expected auto, new or an address 1..0xFFFE");
        return -1;
    }
    n = fart_mac_get_neighbours(st->mac, nb, 64);
    for (size_t i = 0; i < n && i < 64; i++)
        if (nb[i].addr == addr) {
            snprintf(err, errlen, "0x%04x is the address of %s", addr,
                     nb[i].callsign[0] ? nb[i].callsign : "a neighbour");
            return -1;
        }
    if (fart_mac_set_addr(st->mac, addr, automatic) != 0) {
        snprintf(err, errlen, "the MAC refused the address");
        return -1;
    }
    st->addr_source = source;
    st->addr_dirty = true; /* also when only the kind of address changed */
    return 0;
}
