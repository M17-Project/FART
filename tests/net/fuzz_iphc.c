/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Fuzz test of the FART-HC decompressor (fart/iphc.h), which parses data
 * from the air.
 *
 * Without FART_LIBFUZZER this is a plain program for ctest: a seeded
 * random generator feeds random inputs and mutated valid compressed
 * datagrams for a fixed number of rounds. With -DFART_FUZZ=ON and clang
 * the same body is the libFuzzer target fuzz_iphc_lf.
 *
 * Checks on each input:
 *   - the decompressor stays inside its input and its output (the output
 *     buffer is allocated with the exact size, so that AddressSanitizer
 *     sees one byte too far);
 *   - a rebuilt datagram compresses again, and that decompresses to the
 *     same datagram (the IPv4 identification aside).
 */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fart/iphc.h"
#include "pkt_util.h"

static int same(const uint8_t *a, const uint8_t *b, size_t len, int v4)
{
    if (!v4)
        return memcmp(a, b, len) == 0;
    return memcmp(a, b, 4) == 0 && memcmp(a + 6, b + 6, 4) == 0 &&
           memcmp(a + 12, b + 12, len - 12) == 0;
}

/* fdb4:f125:bd57::/48 and fdb3:ed0e:ca40::/48, the prefixes of the
 * callsigns N0CALL-1 (node 1) and N1CALL-1 (node 2) */
static const uint8_t ula_a[6] = { 0xfd, 0xb4, 0xf1, 0x25, 0xbd, 0x57 };
static const uint8_t ula_b[6] = { 0xfd, 0xb3, 0xed, 0x0e, 0xca, 0x40 };

/* data[0]: payload type and context, the rest: the MSDU. */
static int fuzz_one(const uint8_t *data, size_t size)
{
    static const uint8_t pfx[8] = { 0xfd, 0x00, 0x00, 0x73, 0, 0, 0, 0 };
    struct fart_hc_ctx c = { 0 };
    uint8_t pt, *out, *again, *back, pt2;
    size_t cap, n2;
    uint16_t id = 0;
    long n, n3;

    if (size < 1)
        return 0;
    pt = (data[0] & 1) ? FART_PT_IPV6_HC : FART_PT_IPV4_HC;
    c.node = 0x0002;
    if (data[0] & 2) {
        c.ipv4 = 0x0a490002u;
        c.ipv4_prefix = 24;
        c.ipv4_elide = true;
    }
    if (data[0] & 4) {
        c.has_prefix6 = true;
        memcpy(c.prefix6, pfx, 8);
    }
    if (data[0] & 32) { /* the prefixes of the two callsigns */
        c.has_ula = c.has_peer_ula = true;
        memcpy(c.ula, ula_b, 6);
        memcpy(c.peer_ula, ula_a, 6);
    }
    data++;
    size--;
    /* exact output size: the largest datagram this input can give, or
     * less (data[0] bit 3) to test FART_HC_E_SPACE */
    cap = size + FART_HC_MAX_GROWTH;
    if (cap > 8 && (data[-1] & 8))
        cap -= 8;
    out = malloc(cap ? cap : 1);
    assert(out);
    n = fart_hc_decompress(&c, pt, 0x0001, (data[-1] & 16) ? 0x0a490001u : 0,
                           &id, data, size, out, cap);
    assert(n >= FART_HC_E_SPACE && n <= (long)cap);
    if (n > 0) {
        /* compress what came out, as the receiver would send it back on
         * the same link */
        struct fart_hc_ctx s = c;

        s.node = 0x0001;
        s.ipv4 = (data[-1] & 16) ? 0x0a490001u : 0;
        memcpy(s.ula, ula_a, 6);
        memcpy(s.peer_ula, ula_b, 6);
        again = malloc((size_t)n);
        back = malloc((size_t)n);
        assert(again && back);
        n2 = fart_hc_compress(&s, 0x0002, c.ipv4, out, (size_t)n, again,
                              (size_t)n, &pt2);
        if (n2) {
            assert(n2 <= (size_t)n); /* never longer, equal in the worst case */
            n3 = fart_hc_decompress(&c, pt2, 0x0001, s.ipv4, &id, again, n2,
                                    back, (size_t)n);
            assert(n3 == n);
            assert(same(out, back, (size_t)n, pt2 == FART_PT_IPV4_HC));
        }
        free(again);
        free(back);
    }
    free(out);
    return 0;
}

#ifdef FART_LIBFUZZER
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    return fuzz_one(data, size);
}
#else
static uint64_t rng = 0x9e3779b97f4a7c15ull;

static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t)(rng >> 16);
}

/* A valid datagram with random fields. */
static size_t random_pkt(uint8_t *out)
{
    static const char *const v4[] = { "10.73.0.1", "10.73.0.2", "10.73.0.77",
                                      "44.1.2.3", "255.255.255.255" };
    static const char *const v6[] = { "fe80::ff:fe00:1", "fe80::ff:fe00:2",
                                      "fd00:73::ff:fe00:1", "fd00:73::1:2",
                                      "2001:db8::1", "ff02::1", "ff05::1:3",
                                      "::", "fe80::1234:5678" };
    /* addresses in the prefixes of the two callsigns */
    static const char *const ula[] = { "fdb4:f125:bd57::1",
                                       "fdb4:f125:bd57:1::aa:bb",
                                       "fdb3:ed0e:ca40::1",
                                       "fdb3:ed0e:ca40:1:1:2:3:4",
                                       "fdb4:f125:bd57:2::1" };
    static const uint8_t protos[] = { 1, 6, 17, 47, 58 };
    struct pk p;

    memset(&p, 0, sizeof(p));
    if (rnd() & 1)
        pk_ip(&p, v4[rnd() % 4], v4[rnd() % 5]);
    else if (rnd() & 1)
        pk_ip(&p, v6[rnd() % 9], v6[rnd() % 7]);
    else
        pk_ip(&p, (rnd() & 1) ? ula[rnd() % 5] : v6[rnd() % 9],
              (rnd() & 1) ? ula[rnd() % 5] : v6[rnd() % 7]);
    p.proto = protos[rnd() % 5];
    p.ttl = (uint8_t)((rnd() & 1) ? 64 : rnd());
    p.tos = (uint8_t)((rnd() & 1) ? 0 : rnd());
    p.flow = (rnd() & 1) ? 0 : rnd() & 0xfffff;
    p.df = (int)(rnd() & 1);
    p.id = (uint16_t)rnd();
    p.sport = (uint16_t)((rnd() & 1) ? 0xf0b0 | (rnd() & 0x1f) : rnd());
    p.dport = (uint16_t)((rnd() & 1) ? 0xf0b0 | (rnd() & 0x1f) : rnd());
    p.data = rnd() % 200;
    p.tcp_ts = (int)(rnd() & 1);
    return pk_build(&p, out);
}

int main(int argc, char **argv)
{
    unsigned rounds = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 0) : 200000u;
    uint8_t buf[2048], pkt[2048], hc[2048];
    unsigned valid = 0, ok = 0;

    for (unsigned i = 0; i < rounds; i++) {
        size_t n;

        buf[0] = (uint8_t)rnd();
        if (i % 4 == 0) {
            /* random bytes behind a random dispatch byte */
            n = rnd() % 120;
            for (size_t k = 0; k < n; k++)
                buf[1 + k] = (uint8_t)rnd();
            if (n && (rnd() & 1))
                buf[1] = (uint8_t)(0x60 | (buf[1] & 0x1f));
        } else {
            /* a valid compressed datagram, then a few changes */
            struct fart_hc_ctx s = { 0 };
            static const uint8_t pfx[8] = { 0xfd, 0, 0, 0x73, 0, 0, 0, 0 };
            size_t len = random_pkt(pkt);
            uint8_t pt;

            s.node = 0x0001;
            s.ipv4 = 0x0a490001u;
            s.ipv4_prefix = 24;
            s.ipv4_elide = true;
            s.has_prefix6 = true;
            memcpy(s.prefix6, pfx, 8);
            s.has_ula = s.has_peer_ula = true;
            memcpy(s.ula, ula_a, 6);
            memcpy(s.peer_ula, ula_b, 6);
            n = fart_hc_compress(&s, (rnd() & 1) ? 0x0002 : 0xffff,
                                 0x0a490002u, pkt, len, hc, sizeof(hc), &pt);
            if (!n)
                continue;
            valid++;
            buf[0] = (uint8_t)((pt == FART_PT_IPV6_HC) | 2 | 4 | 16 | 32);
            memcpy(buf + 1, hc, n);
            if (i % 4 == 1) {
                ok++; /* unchanged: must decode */
            } else {
                unsigned flips = 1 + rnd() % 4;
                for (unsigned f = 0; f < flips; f++)
                    buf[1 + rnd() % n] ^= (uint8_t)(1u << (rnd() % 8));
                if (rnd() & 1)
                    n = rnd() % (n + 1);
            }
        }
        fuzz_one(buf, n + 1);
    }
    printf("fuzz_iphc: %u rounds, %u from valid datagrams, %u unchanged\n",
           rounds, valid, ok);
    return 0;
}
#endif
