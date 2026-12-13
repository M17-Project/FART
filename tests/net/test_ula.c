/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The unique local prefix of a callsign (fart/net.h). The reference
 * values come from Python:
 *   hashlib.sha256(b"FART-ULA-1:N0CALL-1").digest()[:5] */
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

static void hex(const uint8_t *b, size_t n, char *out)
{
    for (size_t i = 0; i < n; i++)
        sprintf(out + 2 * i, "%02x", b[i]);
}

int main(void)
{
    uint8_t md[32], p[16], q[16], long_msg[119];
    char h[65];

    /* SHA-256: one block, and a padding that needs a second block */
    fart_sha256((const uint8_t *)"abc", 3, md);
    hex(md, 32, h);
    assert(!strcmp(h, "ba7816bf8f01cfea414140de5dae2223"
                      "b00361a396177a9cb410ff61f20015ad"));
    memset(long_msg, 'a', sizeof(long_msg));
    fart_sha256(long_msg, sizeof(long_msg), md);
    hex(md, 32, h);
    assert(!strcmp(h, "31eba51c313a5c08226adf18d4a359cf"
                      "dfd8d2e816b13f4af952f7ea6584dcfb"));

    /* the prefix of a callsign */
    assert(fart_ula_from_callsign("N0CALL", p) == 0);
    assert(!memcmp(p, a6("fd9d:c1ff:8f86::"), 16));
    assert(fart_ula_from_callsign("N0CALL-1", p) == 0);
    assert(!memcmp(p, a6("fdb4:f125:bd57::"), 16));
    assert(fart_ula_from_callsign("N1CALL", p) == 0);
    assert(!memcmp(p, a6("fda5:64a4:bc2f::"), 16));
    assert(fart_ula_from_callsign("N2CALL", p) == 0);
    assert(!memcmp(p, a6("fda7:141a:7e38::"), 16));
    /* the case does not matter, the SSID does. A blank or another
     * character outside the callsign alphabet is refused: a callsign
     * has one spelling and one prefix */
    assert(fart_ula_from_callsign("N0CALL ", q) == -1);
    assert(fart_ula_from_callsign("N0 CALL", q) == -1);
    assert(fart_ula_from_callsign("N0CALL\t", q) == -1);
    assert(fart_ula_from_callsign("N0CALL_1", q) == -1);
    assert(fart_ula_from_callsign("n0call-1", q) == 0);
    assert(!memcmp(q, a6("fdb4:f125:bd57::"), 16));
    assert(fart_ula_from_callsign("n0call-2", q) == 0);
    assert(memcmp(q, a6("fdb4:f125:bd57::"), 16) != 0);
    assert(fart_ula_from_callsign("", q) == -1);
    assert(fart_ula_from_callsign(NULL, q) == -1);
    assert(fart_ula_from_callsign("ABCDEFGHIJKLMNOPQ", q) == -1); /* 17 */
    assert(fart_ula_from_callsign("ABCDEFGHIJKLMNOP", q) == 0);   /* 16 */
    assert(fart_ip6_is_ula(q) && fart_ip6_is_ula(a6("fc00::1")));
    assert(!fart_ip6_is_ula(a6("fe80::1")) && !fart_ip6_is_ula(a6("2001:db8::")));

    /* the plan inside the /48 */
    fart_ula_from_callsign("N0CALL-1", p);
    fart_ula_subnet(p, FART_ULA_SUBNET_SELF, 1, q);
    assert(!memcmp(q, a6("fdb4:f125:bd57::1"), 16));
    fart_ula_subnet(p, FART_ULA_SUBNET_LAN, 0, q);
    assert(!memcmp(q, a6("fdb4:f125:bd57:1::"), 16));
    fart_ula_subnet(p, 0x1234, 0x0102030405060708ull, q);
    assert(!memcmp(q, a6("fdb4:f125:bd57:1234:102:304:506:708"), 16));

    printf("ok\n");
    return 0;
}
