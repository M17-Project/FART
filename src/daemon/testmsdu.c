/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Test MSDUs of the traffic generator, see testmsdu.h. */
#include "testmsdu.h"

#include <string.h>

#include "fart/mac.h"

/* DATA frame of the MAC (src/mac/mac_frame.h): common header of 10
 * bytes (ver_type, flags, network_id, dst, src, duration), seqctl,
 * payload_type, payload. With the CALLSIGN flag the last 11 bytes are
 * the callsign of the sender. */
#define DATA_HDR_LEN   13u
#define FT_DATA        0u
#define FF_RETRY       0x01u
#define FF_MORE_FRAG   0x02u
#define FF_CALLSIGN    0x10u
#define CALLSIGN_LEN   11u

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | p[1] << 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static uint64_t splitmix64(uint64_t *x)
{
    uint64_t z = (*x += 0x9e3779b97f4a7c15ull);

    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

void fd_test_payload(uint8_t *p, size_t n, uint64_t seed)
{
    uint64_t x = seed, v = 0;

    for (size_t i = 0; i < n; i++) {
        if (i % 8 == 0)
            v = splitmix64(&x);
        p[i] = (uint8_t)(v >> (8 * (i % 8)));
    }
}

bool fd_test_payload_ok(const uint8_t *p, size_t n, uint64_t seed)
{
    uint64_t x = seed, v = 0;

    for (size_t i = 0; i < n; i++) {
        if (i % 8 == 0)
            v = splitmix64(&x);
        if (p[i] != (uint8_t)(v >> (8 * (i % 8))))
            return false;
    }
    return true;
}

void fd_test_msdu(uint8_t *msdu, size_t len, uint32_t magic, uint16_t src,
                  uint32_t seq, uint64_t time_us)
{
    if (len < FD_TEST_HDR_LEN)
        return;
    put32(msdu, magic);
    put32(msdu + 4, seq);
    put32(msdu + 8, (uint32_t)time_us);
    put32(msdu + 12, (uint32_t)(time_us >> 32));
    fd_test_payload(msdu + FD_TEST_HDR_LEN, len - FD_TEST_HDR_LEN,
                    fd_test_seed(src, seq));
}

void fd_test_parse_mpdu(const uint8_t *mpdu, size_t len,
                        struct fd_test_info *ti)
{
    const uint8_t *msdu;
    size_t n;
    uint8_t flags;
    uint16_t seed_src;

    memset(ti, 0, sizeof(*ti));
    if (len < DATA_HDR_LEN || (mpdu[0] & 0x1f) != FT_DATA ||
        mpdu[12] != FART_PT_TEST)
        return;
    flags = mpdu[1];
    ti->dst = le16(mpdu + 4);
    ti->src = le16(mpdu + 6);
    ti->mac_seq = le16(mpdu + 10) >> 4;
    ti->retry = flags & FF_RETRY;
    if ((le16(mpdu + 10) & 0xf) != 0)
        return; /* a later fragment: no test header in it */
    n = len - DATA_HDR_LEN;
    if (flags & FF_CALLSIGN)
        n = n >= CALLSIGN_LEN ? n - CALLSIGN_LEN : 0;
    if (n < FD_TEST_HDR_LEN)
        return;
    msdu = mpdu + DATA_HDR_LEN;
    ti->magic = le32(msdu);
    if (ti->magic != FD_TEST_MAGIC && ti->magic != FD_TEST_MAGIC_REQ &&
        ti->magic != FD_TEST_MAGIC_REP)
        return;
    ti->found = true;
    ti->seq = le32(msdu + 4);
    ti->len = n;
    /* an answer carries the payload of the request of its receiver */
    seed_src = ti->magic == FD_TEST_MAGIC_REP ? ti->dst : ti->src;
    ti->payload_ok = !(flags & FF_MORE_FRAG) &&
        fd_test_payload_ok(msdu + FD_TEST_HDR_LEN, n - FD_TEST_HDR_LEN,
                           fd_test_seed(seed_src, ti->seq));
}
