/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Test MSDUs of the traffic generator (payload type FART_PT_TEST).
 *
 * Layout, little-endian:
 *
 *   off len field
 *    0   4  magic   "FTST" one way, "FREQ" please send it back, "FREP"
 *                   the answer
 *    4   4  seq     sequence number of the sender, from 0 at its start
 *    8   8  time    medium time of the sender at the send, microseconds
 *   16   n  payload pseudo-random bytes from the seed (src << 32) | seq,
 *                   src = node address of the sender
 *
 * The payload is the output of splitmix64 started from the seed, eight
 * bytes per step, each step little-endian:
 *
 *   x += 0x9e3779b97f4a7c15
 *   z = x; z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9
 *   z = (z ^ (z >> 27)) * 0x94d049bb133111eb; out = z ^ (z >> 31)
 *
 * So a receiver, and a script after a measurement, can make the bytes
 * that were sent from the address and the sequence number alone, also
 * for a frame that did not decode. An echo answer keeps the payload of
 * the request, with the address of the requester in the seed.
 *
 * No station code here, so that the tests and the burst log can use it.
 */
#ifndef FARTD_TESTMSDU_H
#define FARTD_TESTMSDU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FD_TEST_MAGIC      0x54535446u /* "FTST": one-way test MSDU   */
#define FD_TEST_MAGIC_REQ  0x51455246u /* "FREQ": please send it back */
#define FD_TEST_MAGIC_REP  0x50455246u /* "FREP": the answer          */
#define FD_TEST_HDR_LEN    16u

/* The seed of the payload of MSDU seq of the station with address src. */
static inline uint64_t fd_test_seed(uint16_t src, uint32_t seq)
{
    return (uint64_t)src << 32 | seq;
}

/* Write n payload bytes of the seed to p. */
void fd_test_payload(uint8_t *p, size_t n, uint64_t seed);

/* Whether the n payload bytes at p are those of the seed. */
bool fd_test_payload_ok(const uint8_t *p, size_t n, uint64_t seed);

/* A whole test MSDU of len bytes (len >= FD_TEST_HDR_LEN). */
void fd_test_msdu(uint8_t *msdu, size_t len, uint32_t magic, uint16_t src,
                  uint32_t seq, uint64_t time_us);

/* What an MPDU holds of a test MSDU. */
struct fd_test_info {
    bool     found;     /* a DATA frame with a test MSDU (fragment 0)  */
    uint32_t magic;
    uint32_t seq;
    uint16_t src;       /* sender in the MAC header                     */
    uint16_t dst;
    uint16_t mac_seq;   /* sequence number of the MAC (12 bits)         */
    bool     retry;     /* FART_FF_RETRY                                */
    size_t   len;       /* MSDU bytes in this MPDU                      */
    bool     payload_ok;/* the payload is that of the seed of src, seq  */
};

/* Look for a test MSDU in an MPDU (DATA frame, payload type
 * FART_PT_TEST, first fragment). The MPDU may have bit errors: the
 * fields are what the bytes say. */
void fd_test_parse_mpdu(const uint8_t *mpdu, size_t len,
                        struct fd_test_info *ti);

#endif /* FARTD_TESTMSDU_H */
