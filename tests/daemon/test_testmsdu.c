/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Test MSDUs (testmsdu.h): the payload against the known first output of
 * splitmix64, the check of a payload, and the parser of an MPDU with and
 * without the callsign, with a bit error, an answer and a fragment.
 */
#include <stdio.h>
#include <string.h>

#include "fart/mac.h"
#include "testmsdu.h"

static int failures;
#define CHECK(c, ...)                                                       \
    do {                                                                    \
        if (!(c)) {                                                         \
            failures++;                                                     \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);            \
            fprintf(stderr, __VA_ARGS__);                                   \
            fprintf(stderr, "\n");                                          \
        }                                                                   \
    } while (0)

/* A DATA frame src -> dst with the MSDU, as the MAC builds it. */
static size_t data_frame(uint8_t *f, uint16_t src, uint16_t dst, uint8_t flags,
                         uint16_t seqctl, const uint8_t *msdu, size_t n)
{
    memset(f, 0, 13);
    f[0] = 0;                   /* version 0, DATA */
    f[1] = flags;
    f[4] = (uint8_t)dst;
    f[5] = (uint8_t)(dst >> 8);
    f[6] = (uint8_t)src;
    f[7] = (uint8_t)(src >> 8);
    f[10] = (uint8_t)seqctl;
    f[11] = (uint8_t)(seqctl >> 8);
    f[12] = FART_PT_TEST;
    memcpy(f + 13, msdu, n);
    if (flags & 0x10) {         /* callsign at the end */
        memset(f + 13 + n, 0x55, 11);
        n += 11;
    }
    return 13 + n;
}

int main(void)
{
    /* splitmix64 from 0: the first output is 0xe220a8397b1dcdaf */
    static const uint8_t first[8] = { 0xaf, 0xcd, 0x1d, 0x7b,
                                      0x39, 0xa8, 0x20, 0xe2 };
    uint8_t p[64], msdu[200], f[300];
    struct fd_test_info ti;
    size_t n;

    fd_test_payload(p, sizeof(p), 0);
    CHECK(memcmp(p, first, 8) == 0, "payload of seed 0");
    CHECK(fd_test_payload_ok(p, sizeof(p), 0), "check of seed 0");
    CHECK(!fd_test_payload_ok(p, sizeof(p), 1), "seed 1 is another payload");
    p[40] ^= 0x04;
    CHECK(!fd_test_payload_ok(p, sizeof(p), 0), "one bit error found");
    CHECK(fd_test_seed(0x1234, 7) == 0x0000123400000007ull, "seed");

    fd_test_msdu(msdu, sizeof(msdu), FD_TEST_MAGIC, 0x0102, 99, 123456789);
    n = data_frame(f, 0x0102, 0xffff, 0, 5 << 4, msdu, sizeof(msdu));
    fd_test_parse_mpdu(f, n, &ti);
    CHECK(ti.found && ti.seq == 99 && ti.src == 0x0102 && ti.dst == 0xffff &&
          ti.mac_seq == 5 && !ti.retry && ti.len == sizeof(msdu) &&
          ti.payload_ok, "broadcast test MSDU");

    n = data_frame(f, 0x0102, 0x0003, 0x10 | 0x01, 6 << 4, msdu, sizeof(msdu));
    fd_test_parse_mpdu(f, n, &ti);
    CHECK(ti.found && ti.retry && ti.len == sizeof(msdu) && ti.payload_ok,
          "with callsign and retry");

    f[13 + 100] ^= 0x80;
    fd_test_parse_mpdu(f, n, &ti);
    CHECK(ti.found && ti.seq == 99 && !ti.payload_ok, "bit error in payload");

    /* the answer of 0x0003 carries the payload of the request of 0x0102 */
    fd_test_msdu(msdu, sizeof(msdu), FD_TEST_MAGIC_REP, 0x0102, 4, 0);
    n = data_frame(f, 0x0003, 0x0102, 0, 0, msdu, sizeof(msdu));
    fd_test_parse_mpdu(f, n, &ti);
    CHECK(ti.found && ti.magic == FD_TEST_MAGIC_REP && ti.payload_ok,
          "echo answer");

    n = data_frame(f, 0x0102, 0x0003, 0, (7 << 4) | 1, msdu, sizeof(msdu));
    fd_test_parse_mpdu(f, n, &ti);
    CHECK(!ti.found && ti.mac_seq == 7, "second fragment");

    f[12] = 0x01;
    fd_test_parse_mpdu(f, n, &ti);
    CHECK(!ti.found, "other payload type");

    if (failures)
        return 1;
    printf("testmsdu: all checks passed\n");
    return 0;
}
