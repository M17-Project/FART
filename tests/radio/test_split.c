/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The split backend against a front end process that this program plays
 * itself (argument "fe"): it answers the first SETTINGS with INFO, then
 * for each block sends a BLOCK record and reads the records of fartd up to
 * the TICK of that block, and it writes into a file which profile its
 * receiver had for each block.
 *
 * Checked: the profile that the station sets between two blocks (as a
 * profile change does, after the send of one block) is the profile of the
 * next block in the front end, not of the block after it; the fd of the
 * radio is readable while the TICK of the last block waits, so a station
 * that polls before each recv does not stop.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "fart/fe_proto.h"
#include "fart/radio.h"

#define L 64u

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: ", \
    __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* ------------------------------------------------------------ front end */

static uint32_t seq;

static void put(const struct fart_fe_rec *r)
{
    uint8_t rec[FART_FE_PROTO_RECORD];
    fart_fe_proto_put(r, seq++, rec);
    if (write(STDOUT_FILENO, rec, sizeof(rec)) != (ssize_t)sizeof(rec))
        exit(2);
}

/* the next record of fartd (none of them has data here); 0 at the end */
static int get(struct fart_fe_rec *r)
{
    uint8_t rec[FART_FE_PROTO_RECORD];
    size_t got = 0;
    while (got < sizeof(rec)) {
        ssize_t n = read(STDIN_FILENO, rec + got, sizeof(rec) - got);
        if (n <= 0)
            return 0;
        got += (size_t)n;
    }
    if (fart_fe_proto_get(rec, r) != 0 || r->len)
        exit(3);
    return 1;
}

static int front_end(const char *path)
{
    FILE *log = fopen(path, "w");
    struct fart_fe_rec r;
    uint32_t profile;

    if (!log || !get(&r) || r.type != FART_FE_REC_SETTINGS)
        return 4;
    profile = r.u.settings.profile;
    memset(&r, 0, sizeof(r));
    r.type = FART_FE_REC_INFO;
    r.u.info.sample_rate = 62500;
    r.u.info.block_len = L;
    r.u.info.radio_rate = 62500;
    put(&r);
    for (uint64_t k = 0;; k++) {
        /* the block with the receiver of this profile */
        fprintf(log, "%llu %u\n", (unsigned long long)k, profile);
        fflush(log);
        memset(&r, 0, sizeof(r));
        r.type = FART_FE_REC_BLOCK;
        r.u.block.index = k * L;
        r.u.block.n = L;
        r.u.block.power_db = -100.0f;
        put(&r);
        for (;;) {
            if (!get(&r))
                return 0;
            if (r.type == FART_FE_REC_SETTINGS)
                profile = r.u.settings.profile;
            else if (r.type == FART_FE_REC_TICK && r.u.tick.index == k * L)
                break;
            else
                return 5;
        }
    }
}

/* ------------------------------------------------------------ station */

static void sink(void *user, const struct fart_fe_event *ev, const void *data, size_t len)
{
    (void)user;
    (void)ev;
    (void)data;
    (void)len;
}

int main(int argc, char **argv)
{
    char cmd[512], path[] = "/tmp/fart-test-split.XXXXXX";
    struct fart_fe_settings set;
    struct fart_radio_split_config c;
    struct fart_radio_block b;

    if (argc == 3 && !strcmp(argv[1], "fe"))
        return front_end(argv[2]);
    int fd = mkstemp(path);
    if (fd < 0)
        return 1;
    close(fd);
    snprintf(cmd, sizeof(cmd), "exec '%s' fe '%s'", argv[0], path);
    memset(&set, 0, sizeof(set));
    set.profile = 1;
    set.sample_rate = 62500;
    set.block_len = L;
    memset(&c, 0, sizeof(c));
    c.command = cmd;
    c.sink.event = sink;
    c.settings = &set;
    fart_radio_t *r = fart_radio_split_open(&c);
    CHECK(r, "open: %s", strerror(errno));
    if (!r)
        return 1;

    /* blocks 0 to 3 with profile 1; after the send of block 3 profile 3 */
    int bad = 0;
    for (unsigned k = 0; k < 8; k++) {
        struct pollfd pfd = { .fd = fart_radio_fd(r), .events = POLLIN };
        if (poll(&pfd, 1, 5000) != 1 || fart_radio_recv(r, &b) != 0 ||
            b.sample_index != k * L || fart_radio_send(r, false, NULL) != 0) {
            bad++;
            break;
        }
        if (k == 3) {
            set.profile = 3;
            CHECK(fart_radio_set_fe(r, &set) == 0, "set_fe: %s", strerror(errno));
        }
    }
    CHECK(!bad, "8 blocks, each after poll() said so");
    fart_radio_close(r);

    FILE *log = fopen(path, "r");
    unsigned long long k;
    unsigned p, n = 0;
    while (log && fscanf(log, "%llu %u", &k, &p) == 2) {
        CHECK(p == (k <= 3 ? 1u : 3u), "block %llu with profile %u", k, p);
        n++;
    }
    CHECK(n >= 8, "the front end made %u blocks", n);
    if (log)
        fclose(log);
    unlink(path);
    if (failures)
        fprintf(stderr, "%d failures\n", failures);
    else
        printf("radio_split: ok, profile 3 from block 4 on\n");
    return failures ? 1 : 0;
}
