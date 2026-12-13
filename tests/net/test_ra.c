/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The router advertisement of the wired side of a station (fart/net.h). */
#undef NDEBUG
#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "fart/net.h"

static const uint8_t *a6(const char *s)
{
    static uint8_t buf[8][16];
    static unsigned k;
    uint8_t *p = buf[k++ % 8];

    assert(inet_pton(AF_INET6, s, p) == 1);
    return p;
}

int main(void)
{
    uint8_t msg[FART_RA_MAX_LEN];
    struct fart_ra ra, back;
    size_t n;

    /* not a default router, two prefixes (one
     * deprecated), the route to all unique local addresses */
    memset(&ra, 0, sizeof(ra));
    ra.hop_limit = 64;
    ra.has_lladdr = true;
    memcpy(ra.lladdr, "\x02\x11\x22\x33\x44\x55", 6);
    ra.mtu = 1500;
    ra.nprefix = 2;
    memcpy(ra.prefix[0].prefix, a6("fdb4:f125:bd57:1::ffff"), 16); /* host bits */
    ra.prefix[0].len = 64;
    ra.prefix[0].valid_s = 3600;
    ra.prefix[0].preferred_s = 1800;
    memcpy(ra.prefix[1].prefix, a6("2001:db8:0:5::"), 16);
    ra.prefix[1].len = 64;
    ra.prefix[1].valid_s = 600;
    ra.prefix[1].preferred_s = 0;
    ra.nroute = 2;
    memcpy(ra.route[0].prefix, a6("fc00::"), 16);
    ra.route[0].len = 7;
    ra.route[0].lifetime_s = 1800;
    memcpy(ra.route[1].prefix, a6("2001:db8::"), 16);
    ra.route[1].len = 48;
    ra.route[1].lifetime_s = 0;
    n = fart_ra_build(&ra, msg, sizeof(msg));
    assert(n == 16 + 8 + 8 + 2 * 32 + 2 * 16);
    assert(msg[0] == 134 && msg[1] == 0 && msg[2] == 0 && msg[3] == 0);
    assert(msg[4] == 64 && msg[5] == 0 && msg[6] == 0 && msg[7] == 0);
    assert(msg[16] == 1 && msg[17] == 1 && msg[18] == 0x02);
    assert(msg[24] == 5 && msg[25] == 1 && msg[30] == 0x05 && msg[31] == 0xdc);
    assert(msg[32] == 3 && msg[33] == 4 && msg[34] == 64 && msg[35] == 0xC0);
    assert(msg[32 + 31] == 0);          /* the host bits are cleared */
    assert(msg[96] == 24 && msg[97] == 2 && msg[98] == 7 && msg[104] == 0xfc);
    assert(fart_ra_parse(msg, n, &back) == 0);
    assert(back.hop_limit == 64 && back.router_lifetime_s == 0);
    assert(back.has_lladdr && !memcmp(back.lladdr, ra.lladdr, 6));
    assert(back.mtu == 1500 && back.nprefix == 2 && back.nroute == 2);
    assert(!memcmp(back.prefix[0].prefix, a6("fdb4:f125:bd57:1::"), 16));
    assert(back.prefix[0].valid_s == 3600 && back.prefix[0].preferred_s == 1800);
    assert(back.prefix[1].preferred_s == 0 && back.prefix[1].valid_s == 600);
    assert(back.route[0].len == 7 && back.route[0].lifetime_s == 1800);
    assert(back.route[1].len == 48 && back.route[1].lifetime_s == 0);
    assert(!memcmp(back.route[1].prefix, a6("2001:db8::"), 16));

    /* a default router of low preference, the default route as an option */
    ra.router_lifetime_s = 90;
    ra.low_preference = true;
    ra.nroute = 1;
    memset(&ra.route[0], 0, sizeof(ra.route[0]));
    ra.route[0].lifetime_s = 90;
    ra.route[0].low_preference = true;
    n = fart_ra_build(&ra, msg, sizeof(msg));
    assert(n == 16 + 8 + 8 + 2 * 32 + 8);
    assert(msg[5] == 0x18 && msg[6] == 0 && msg[7] == 90);
    assert(msg[96] == 24 && msg[97] == 1 && msg[98] == 0 && msg[99] == 0x18);
    assert(fart_ra_parse(msg, n, &back) == 0 && back.low_preference &&
           back.router_lifetime_s == 90 && back.route[0].low_preference);

    /* limits and malformed input */
    ra.nprefix = FART_RA_PREFIX_MAX + 1;
    assert(fart_ra_build(&ra, msg, sizeof(msg)) == 0);
    ra.nprefix = 1;
    assert(fart_ra_build(&ra, msg, FART_RA_MAX_LEN - 1) == 0);
    n = fart_ra_build(&ra, msg, sizeof(msg));
    assert(fart_ra_parse(msg, n - 1, &back) == -1);
    msg[17] = 0; /* option of length 0 */
    assert(fart_ra_parse(msg, n, &back) == -1);
    msg[0] = 133;
    assert(fart_ra_parse(msg, n, &back) == -1);
    assert(fart_icmp6_is_rs(msg, 8) && !fart_icmp6_is_rs(msg, 7));
    msg[0] = 134;
    assert(!fart_icmp6_is_rs(msg, 16));

    printf("ok\n");
    return 0;
}
