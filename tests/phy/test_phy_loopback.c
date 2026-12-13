/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Clean-channel loopback: 1000 frames of random length must all decode,
 * also back to back, and for any receive() block size.
 */
#include "phy_test_util.h"

static void expect_all(const char *what, const struct stream_cfg *sc)
{
    struct stream_result r = run_stream(sc);
    printf("%-34s sent %4u ok %4u crc_fail %u false %u dup %u "
           "start_err %ld end_err %ld cfo_err %.1f Hz\n",
           what, r.sent, r.ok, r.crc_fail, r.false_ok, r.dup,
           r.start_err_max, r.end_err_max, r.cfo_err_max);
    CHECK(r.sent == sc->frames, "%s: setup", what);
    CHECK(r.ok == r.sent, "%s: lost %u frames", what, r.sent - r.ok);
    CHECK(r.crc_fail == 0, "%s: crc failures", what);
    CHECK(r.false_ok == 0 && r.dup == 0, "%s: false or duplicate", what);
    CHECK(r.start_err_max <= 1, "%s: burst start error %ld samples", what, r.start_err_max);
    CHECK(r.end_err_max == 0, "%s: end != start + airtime", what);
    CHECK(r.cfo_err_max < 5.0, "%s: CFO estimate error %.1f Hz", what, r.cfo_err_max);
}

/* Without an argument: the default profile, and a run over every
 * profile. With a profile id: only the tests of that profile. */
int main(int argc, char **argv)
{
    const unsigned def = argc > 1 ? (unsigned)atoi(argv[1])
                                  : FART_PHY_DEFAULT_PROFILE;
    const struct fart_phy_profile *pd = fart_phy_profile_get(def);
    struct stream_cfg sc = { .profile = def, .frames = 1000, .len_min = 1,
                             .len_max = 256, .gap_min = 50, .gap_max = 2000,
                             .chunk = 4096, .seed = 11 };
    if (!pd) {
        fprintf(stderr, "unknown profile %u\n", def);
        return 2;
    }
    expect_all("default, 1000 x 1..256 B", &sc);

    /* full length range: fewer frames on the slow 25 kHz profile */
    sc.frames = 40;
    sc.len_max = pd->max_frame_len;
    sc.seed = 12;
    expect_all("default, 40 x 1..max B", &sc);

    /* every profile, 1000 frames, 1..max on the 110 kHz ones */
    unsigned np = argc > 1 ? 0 : fart_phy_profile_count();
    for (unsigned id = 1; id <= np; id++) {
        const struct fart_phy_profile *pr = fart_phy_profile_get(id);
        char name[64];
        struct stream_cfg s2 = sc;
        s2.profile = id;
        s2.seed = 100 + id;
        if (pr->sample_rate / pr->k >= 100000) {
            s2.frames = 1000;
            s2.len_max = pr->max_frame_len;
        } else {
            s2.frames = 200;
            s2.len_max = 300;
        }
        snprintf(name, sizeof(name), "profile %u %s", id, pr->name);
        expect_all(name, &s2);
    }

    /* back to back: gap 0..2 symbols */
    sc = (struct stream_cfg){ .profile = def, .frames = 300, .len_min = 1,
                              .len_max = 128, .gap_min = 0,
                              .gap_max = 2 * pd->k, .chunk = 4096,
                              .seed = 21 };
    expect_all("back to back, gap 0..2 sym", &sc);

    /* chunking */
    static const size_t chunks[] = { 1, 7, 128, 4096 };
    for (unsigned i = 0; i < 4; i++) {
        char name[64];
        snprintf(name, sizeof(name), "chunk %zu", chunks[i]);
        sc = (struct stream_cfg){ .profile = def, .frames = 100, .len_min = 1,
                                  .len_max = 200, .gap_min = 0,
                                  .gap_max = 500, .chunk = chunks[i],
                                  .seed = 31 + i };
        expect_all(name, &sc);
    }

    if (test_failures)
        fprintf(stderr, "%d failures\n", test_failures);
    return test_failures ? 1 : 0;
}
