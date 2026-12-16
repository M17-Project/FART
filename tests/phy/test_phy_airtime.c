/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * airtime(len) must be equal to the sample count of modulate() for every
 * length 1..max_frame_len and every profile. Also checks profile lookup.
 */
#include <string.h>

#include "phy_test_util.h"

int main(void)
{
    uint64_t seed = 1;
    unsigned np = fart_phy_profile_count();
    CHECK(np > 0, "no profiles");
    CHECK(fart_phy_profile_get(0) ==
              fart_phy_profile_get(FART_PHY_DEFAULT_PROFILE),
          "profile 0 is not the default");
    CHECK(fart_phy_profile_get(np + 1) == NULL, "unknown profile");

    /* 15 profiles ordered by bandwidth and bit rate: 1 to 6 in the class
     * 25 kHz, 7 to 13 in 110 kHz, 14 and 15 in 350 kHz; id 0 is the default in a
     * configuration, not a profile on air */
    CHECK(np == 15, "%u profiles", np);
    CHECK(FART_PHY_DEFAULT_PROFILE == 1, "default profile");
    struct fart_phy_config bad = { .sample_rate = 12345, .profile = 1 };
    CHECK(fart_phy_create(&bad) == NULL, "rate mismatch accepted");

    for (unsigned id = 1; id <= np; id++) {
        const struct fart_phy_profile *pr = fart_phy_profile_get(id);
        CHECK(pr && pr->id == id, "profile %u lookup", id);
        struct fart_phy_config cfg = { .sample_rate = pr->sample_rate,
                                       .profile = id };
        fart_phy_t *p = fart_phy_create(&cfg);
        CHECK(p != NULL, "create profile %u", id);
        if (!p)
            continue;
        struct fart_phy_info info;
        p->ops->get_info(p, &info);
        CHECK(info.phy_id == id, "info id");
        size_t max = info.max_frame_len;
        size_t cap = p->ops->airtime(p, max) + 16;
        fart_cf32_t *buf = malloc(cap * sizeof(*buf));
        uint8_t *fr = malloc(max);
        rng_bytes(&seed, fr, max);
        size_t prev = 0;
        int bad_len = 0;
        for (size_t len = 1; len <= max; len++) {
            size_t a = p->ops->airtime(p, len);
            /* guard: a sentinel just after the burst stays untouched */
            buf[a] = 12345.0f;
            long n = p->ops->modulate(p, fr, len, buf, a);
            if (n < 0 || (size_t)n != a || buf[a] != 12345.0f) {
                if (bad_len++ < 5)
                    CHECK(0, "profile %u len %zu airtime %zu modulate %ld",
                          id, len, a, n);
            }
            if (a < prev)
                CHECK(0, "airtime not monotonic at %zu", len);
            prev = a;
        }
        CHECK(p->ops->modulate(p, fr, max + 1, buf, cap) < 0, "too long");
        CHECK(p->ops->modulate(p, fr, 0, buf, cap) < 0, "zero length");
        CHECK(p->ops->modulate(p, fr, 10, buf, p->ops->airtime(p, 10) - 1) < 0,
              "small buffer");
        /* burst ends with zeros (flush) and starts ramped */
        size_t a = p->ops->airtime(p, 10);
        p->ops->modulate(p, fr, 10, buf, a);
        CHECK(cabsf(buf[a - 1]) == 0.0f, "last sample not zero");
        CHECK(cabsf(buf[0]) < 0.2f, "first sample not ramped");
        printf("profile %u %-14s airtime(1)=%zu airtime(%zu)=%zu samples\n",
               id, pr->name, p->ops->airtime(p, 1), max, p->ops->airtime(p, max));
        free(buf);
        free(fr);
        p->ops->destroy(p);
    }
    if (test_failures)
        fprintf(stderr, "%d failures\n", test_failures);
    return test_failures ? 1 : 0;
}
