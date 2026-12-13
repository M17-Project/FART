/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Rate selection: the rules of src/mac/rate.c on a table made by hand,
 * and the MAC with a selection: the profile of DATA, management and
 * broadcast frames, PHY_LIST and the capability bit, the reports of ACK
 * and BLOCK_ACK, retries, aggregates, reverse direction grants, RTS,
 * fragments and BLOCK_ACK_REQ.
 *
 * The table: three profiles 7, 8 and 10. Profile k loses every frame
 * below thr - 1 dB and none above thr + 1 dB (thr 4, 8, 16 dB). The SNR
 * report is the link quality less 1, 1 and 3 dB. The log10 of the BER
 * report falls by 0.25 per dB from -1 at thr, down to -6.
 */
#include <math.h>
#include <string.h>

#include "fart/mac.h"
#include "mac_frame.h"
#include "rate.h"
#include "test_util.h"

#define RATE  100000u
#define B     100u
#define NET   0x4D17u
#define ME    1u
#define PEER  2u
#define OWN   8u

static const uint8_t ids[3] = { 7, 8, 10 };
static const float thr[3] = { 4.0f, 8.0f, 16.0f };
static const float soff[3] = { 1.0f, 1.0f, 3.0f };
static struct fart_mac_rate_table tab;

static void make_table(void)
{
    memset(&tab, 0, sizeof(tab));
    tab.q0_db = 0.0f;
    tab.step_db = 1.0f;
    tab.points = 41;
    tab.n = 3;
    for (unsigned k = 0; k < 3; k++) {
        tab.c[k].profile = ids[k];
        for (unsigned i = 0; i < tab.points; i++) {
            float x = (float)i, p = (thr[k] + 1.0f - x) / 2.0f;
            float lb = -1.0f - 0.25f * (x - thr[k]);

            p = p < 0.0f ? 0.0f : p > 1.0f ? 1.0f : p;
            tab.c[k].per[i] = p;
            tab.c[k].snr[i] = p < 1.0f ? x - soff[k] : NAN;
            tab.c[k].lber[i] = lb < -6.0f ? -6.0f : lb;
        }
    }
}

/* ------------------------------------------------------------ rules */

static unsigned kpb(uint8_t p)
{
    return p == 7 ? 20 : p == 8 ? 14 : p == 10 ? 8 : 0;
}

static size_t air_p(uint8_t p, size_t len)
{
    unsigned k = kpb(p);
    return k ? 100u + k * len : 0;
}

static struct fart_rate_cost cost1500(void)
{
    struct fart_rate_cost c;

    memset(&c, 0, sizeof(c));
    for (unsigned k = 0; k < 3; k++) {
        c.keyed[k] = (uint32_t)air_p(ids[k], 1500);
        c.total[k] = c.keyed[k] + 3000u;
    }
    return c;
}

static void rate_new(struct fart_rate *r, int mode,
                     const struct fart_mac_rate_config *over)
{
    struct fart_mac_rate_config c;

    memset(&c, 0, sizeof(c));
    if (over)
        c = *over;
    c.mode = (uint8_t)mode;
    c.table = &tab;
    CHECK_EQ(fart_rate_init(r, &c, RATE), 0);
}

static int8_t snr_for(unsigned k, float x)
{
    return fart_snr_encode(x - soff[k]);
}

static uint64_t ms(uint64_t t)
{
    return t * RATE / 1000u;
}

static void test_modes(void)
{
    CHECK_EQ(fart_mac_rate_mode_parse("fixed"), FART_MAC_RATE_FIXED);
    CHECK_EQ(fart_mac_rate_mode_parse("arf"), FART_MAC_RATE_ARF);
    CHECK_EQ(fart_mac_rate_mode_parse("snr-v"), FART_MAC_RATE_SNR);
    CHECK_EQ(fart_mac_rate_mode_parse("softrate-v"), FART_MAC_RATE_SOFTRATE);
    CHECK_EQ(fart_mac_rate_mode_parse("snr"), -1);
    CHECK(!strcmp(fart_mac_rate_mode_name(FART_MAC_RATE_SNR), "snr-v"));
}

static void test_bad_table(void)
{
    struct fart_rate r;
    struct fart_mac_rate_config c;
    struct fart_mac_rate_table t = tab;

    memset(&c, 0, sizeof(c));
    c.mode = FART_MAC_RATE_SNR;
    CHECK_EQ(fart_rate_init(&r, &c, RATE), -1); /* no table */
    c.table = &t;
    t.n = 0;
    CHECK_EQ(fart_rate_init(&r, &c, RATE), -1);
    t = tab;
    t.step_db = 0.0f;
    CHECK_EQ(fart_rate_init(&r, &c, RATE), -1);
    t = tab;
    t.c[1].profile = 16; /* not a bit of the PHY_LIST mask */
    CHECK_EQ(fart_rate_init(&r, &c, RATE), -1);
    t = tab;
    CHECK_EQ(fart_rate_init(&r, &c, RATE), 0);
    CHECK_EQ(fart_rate_index(&r, 10), 2);
    CHECK_EQ(fart_rate_index(&r, 9), -1);
}

/* Without a report the most robust profile; a report moves the choice. */
static void test_snr_report(void)
{
    struct fart_rate r;
    struct fart_rate_cost c = cost1500();
    struct fart_rate_link *l;

    rate_new(&r, FART_MAC_RATE_SNR, NULL);
    l = fart_rate_link_get(&r, PEER, 0, true);
    CHECK(fart_rate_link_get(&r, 77, 0, false) == NULL);
    CHECK(isnan(fart_rate_estimate(&r, l, 0)));
    CHECK_EQ(fart_rate_select(&r, l, 0, &c, 7), 0);
    CHECK(isnan(l->pred));
    /* a report for a frame on profile 7: the quality is its SNR + 1 */
    fart_rate_report(&r, l, 10, 0, snr_for(0, 20.0f), FART_BER_UNKNOWN);
    CHECK(fabsf(fart_rate_estimate(&r, l, 10) - 20.0f) < 0.3f);
    CHECK_EQ(fart_rate_select(&r, l, 10, &c, 7), 2);
    CHECK(l->pred > 0.0f && l->pred < 0.2f); /* 3 dB of spread assumed */
    /* the same number on profile 10 means 2 dB more */
    fart_rate_report(&r, l, 20, 2, snr_for(0, 20.0f), FART_BER_UNKNOWN);
    CHECK(fabsf(fart_rate_estimate(&r, l, 20) - 22.0f) < 0.3f);
    fart_rate_report(&r, l, 30, 2, snr_for(2, 12.0f), FART_BER_UNKNOWN);
    CHECK_EQ(fart_rate_select(&r, l, 30, &c, 7), 1);
    fart_rate_report(&r, l, 40, 1, snr_for(1, 5.5f), FART_BER_UNKNOWN);
    CHECK_EQ(fart_rate_select(&r, l, 40, &c, 7), 0);
    /* a profile that the receiver does not take is never chosen */
    fart_rate_report(&r, l, 50, 0, snr_for(0, 30.0f), FART_BER_UNKNOWN);
    CHECK_EQ(fart_rate_select(&r, l, 50, &c, 7), 2);
    CHECK_EQ(fart_rate_select(&r, l, 50, &c, 3), 1);
    CHECK_EQ(fart_rate_select(&r, l, 50, &c, 4), 2);
    /* a report without a value changes nothing */
    fart_rate_report(&r, l, 60, 0, FART_SNR_UNKNOWN, FART_BER_UNKNOWN);
    CHECK(fabsf(fart_rate_estimate(&r, l, 60) - 30.0f) < 0.3f);
    /* forgotten: starts again */
    fart_rate_forget(&r, PEER);
    l = fart_rate_link_get(&r, PEER, 70, true);
    CHECK_EQ(fart_rate_select(&r, l, 70, &c, 7), 0);
}

/* The BER byte, its floor, and the SNR byte in its place. */
static void test_softrate_report(void)
{
    struct fart_rate r;
    struct fart_rate_link *l;

    rate_new(&r, FART_MAC_RATE_SOFTRATE, NULL);
    l = fart_rate_link_get(&r, PEER, 0, true);
    /* profile 7: log10 BER = -0.25 x. BER 1e-3 is x = 12 */
    fart_rate_report(&r, l, 0, 0, snr_for(0, 30.0f), fart_ber_encode(1e-3f));
    CHECK(fabsf(fart_rate_estimate(&r, l, 0) - 12.0f) < 0.2f);
    /* at the floor: "at least 24 dB", the start of the flat part, also
     * for a byte below the floor of the curve */
    fart_rate_report(&r, l, 0, 0, FART_SNR_UNKNOWN, fart_ber_encode(1e-6f));
    CHECK(fabsf(fart_rate_estimate(&r, l, 0) - 24.0f) < 0.2f);
    fart_rate_report(&r, l, 0, 0, FART_SNR_UNKNOWN, 254);
    CHECK(fabsf(fart_rate_estimate(&r, l, 0) - 24.0f) < 0.2f);
    /* the same BER on profile 10 is 12 dB more */
    fart_rate_report(&r, l, 0, 2, FART_SNR_UNKNOWN, fart_ber_encode(1e-3f));
    CHECK(fabsf(fart_rate_estimate(&r, l, 0) - 24.0f) < 0.2f);
    /* no BER byte (a short ACK): the SNR byte */
    fart_rate_report(&r, l, 0, 1, snr_for(1, 9.0f), FART_BER_UNKNOWN);
    CHECK(fabsf(fart_rate_estimate(&r, l, 0) - 9.0f) < 0.3f);
    /* the SNR rule does not read the BER byte */
    rate_new(&r, FART_MAC_RATE_SNR, NULL);
    l = fart_rate_link_get(&r, PEER, 0, true);
    fart_rate_report(&r, l, 0, 0, snr_for(0, 30.0f), fart_ber_encode(1e-3f));
    CHECK(fabsf(fart_rate_estimate(&r, l, 0) - 30.0f) < 0.3f);
}

/* A missing response lowers the estimate, the next one restores it. */
static void test_loss(void)
{
    struct fart_rate r;
    struct fart_rate_cost c = cost1500();
    struct fart_rate_link *l;
    struct fart_mac_rate_config o;

    memset(&o, 0, sizeof(o));
    o.no_outer_loop = true;
    rate_new(&r, FART_MAC_RATE_SNR, &o);
    l = fart_rate_link_get(&r, PEER, 0, true);
    for (int i = 0; i < 6; i++) /* a steady link: no spread */
        fart_rate_report(&r, l, 0, 2, snr_for(2, 21.0f), FART_BER_UNKNOWN);
    CHECK_EQ(fart_rate_select(&r, l, 0, &c, 7), 2);
    fart_rate_result(&r, l, 0, 2, 1, 1, false);
    CHECK(fabsf(fart_rate_estimate(&r, l, 0) - 18.0f) < 0.3f);
    CHECK_EQ(fart_rate_select(&r, l, 0, &c, 7), 2); /* one loss: stay */
    fart_rate_result(&r, l, 0, 2, 1, 1, false);
    CHECK_EQ(fart_rate_select(&r, l, 0, &c, 7), 1); /* 15 dB */
    fart_rate_result(&r, l, 0, 1, 1, 1, false);
    fart_rate_result(&r, l, 0, 1, 1, 1, false);
    fart_rate_result(&r, l, 0, 1, 1, 1, false);
    CHECK_EQ(fart_rate_select(&r, l, 0, &c, 7), 0); /* 6 dB */
    /* the response is back: the report counts again, at once */
    fart_rate_result(&r, l, 0, 0, 1, 0, true);
    CHECK_EQ(fart_rate_select(&r, l, 0, &c, 7), 2);
    /* another loss per failure */
    o.loss_ddb = 100;
    rate_new(&r, FART_MAC_RATE_SNR, &o);
    l = fart_rate_link_get(&r, PEER, 0, true);
    fart_rate_report(&r, l, 0, 2, snr_for(2, 30.0f), FART_BER_UNKNOWN);
    fart_rate_result(&r, l, 0, 2, 1, 1, false);
    CHECK(fabsf(fart_rate_estimate(&r, l, 0) - 20.0f) < 0.3f);
}

/* An old report counts less, and after stale_ms not at all. */
static void test_stale(void)
{
    struct fart_rate r;
    struct fart_rate_cost c = cost1500();
    struct fart_rate_link *l;

    rate_new(&r, FART_MAC_RATE_SNR, NULL);
    l = fart_rate_link_get(&r, PEER, 0, true);
    for (int i = 0; i < 6; i++)
        fart_rate_report(&r, l, 1000, 2, snr_for(2, 18.0f), FART_BER_UNKNOWN);
    CHECK(fabsf(fart_rate_estimate(&r, l, 1000 + ms(2000)) - 18.0f) < 0.3f);
    CHECK_EQ(fart_rate_select(&r, l, 1000 + ms(2000), &c, 7), 2);
    /* half way between fresh (2 s) and stale (10 s): 3 of the 6 dB */
    CHECK(fabsf(fart_rate_estimate(&r, l, 1000 + ms(6000)) - 15.0f) < 0.3f);
    CHECK_EQ(fart_rate_select(&r, l, 1000 + ms(6000), &c, 7), 1);
    CHECK(isnan(fart_rate_estimate(&r, l, 1000 + ms(10000))));
    CHECK_EQ(fart_rate_select(&r, l, 1000 + ms(10000), &c, 7), 0);
    CHECK(isnan(l->pred));
    /* a new report is used as it is */
    fart_rate_report(&r, l, 1000 + ms(10000), 0, snr_for(0, 18.0f),
                     FART_BER_UNKNOWN);
    CHECK_EQ(fart_rate_select(&r, l, 1000 + ms(10000), &c, 7), 2);
}

/* The "-v": a link whose reports jump is used below its last report. */
static void test_spread(void)
{
    struct fart_rate r;
    struct fart_rate_cost c = cost1500();
    struct fart_rate_link *l;

    rate_new(&r, FART_MAC_RATE_SNR, NULL);
    l = fart_rate_link_get(&r, PEER, 0, true);
    for (int i = 0; i < 8; i++)
        fart_rate_report(&r, l, 0, 0, snr_for(0, 20.0f), FART_BER_UNKNOWN);
    CHECK_EQ(fart_rate_select(&r, l, 0, &c, 7), 2);
    CHECK(l->pred < 0.01f);
    /* now 12 and 20 dB in turn; the last report is 20 dB again */
    for (int i = 0; i < 16; i++)
        fart_rate_report(&r, l, 0, 0, snr_for(0, i % 2 ? 20.0f : 12.0f),
                         FART_BER_UNKNOWN);
    CHECK(fabsf(fart_rate_estimate(&r, l, 0) - 20.0f) < 0.3f);
    /* profile 10 would lose every second frame: profile 8 */
    CHECK_EQ(fart_rate_select(&r, l, 0, &c, 7), 1);
    CHECK(l->pred < 0.01f);
}

/* Losses that the curve does not explain move the profile down; the
 * correction leaks away and the profile gets its next try. */
static void test_outer_loop(void)
{
    for (int on = 1; on >= 0; on--) {
        struct fart_rate r;
        struct fart_rate_cost c = cost1500();
        struct fart_rate_link *l;
        struct fart_mac_rate_config o;
        fart_sample_t t = 0;
        unsigned k = 2, n = 0;

        memset(&o, 0, sizeof(o));
        o.no_outer_loop = !on;
        o.probe_every = 16;
        rate_new(&r, FART_MAC_RATE_SNR, &o);
        l = fart_rate_link_get(&r, PEER, 0, true);
        /* the reports say 20 dB, but profile 10 loses every frame of each
         * aggregate of 4 (the BLOCK_ACK comes back) */
        for (n = 0; n < 40 && k == 2; n++) {
            t += ms(100);
            fart_rate_report(&r, l, t, k, snr_for(k, 20.0f),
                             FART_BER_UNKNOWN);
            k = fart_rate_select(&r, l, t, &c, 7);
            if (k == 2)
                fart_rate_result(&r, l, t, k, 4, 4, true);
        }
        if (!on) {
            CHECK_EQ(k, 2); /* without the loop it never learns */
            continue;
        }
        CHECK_EQ(k, 1);
        CHECK(n >= 3 && n <= 10);
        CHECK(l->bias[2] > 3.0f);
        CHECK(l->bias[1] == 0.0f);
        /* profile 8 delivers: it stays, profile 10 keeps its correction */
        unsigned probes = 0;
        for (int i = 0; i < 20; i++) {
            t += ms(100);
            fart_rate_report(&r, l, t, 1, snr_for(1, 20.0f),
                             FART_BER_UNKNOWN);
            k = fart_rate_select(&r, l, t, &c, 7);
            if (l->probing) {
                /* a try of profile 10, which still fails */
                CHECK_EQ(k, 2);
                probes++;
                fart_rate_result(&r, l, t, 2, 4, 4, true);
                continue;
            }
            CHECK_EQ(k, 1);
            fart_rate_result(&r, l, t, 1, 4, 0, true);
        }
        CHECK(probes <= 2);
        /* three half-lives later profile 10 gets its next try */
        t += ms(60000);
        fart_rate_report(&r, l, t, 1, snr_for(1, 20.0f), FART_BER_UNKNOWN);
        CHECK_EQ(fart_rate_select(&r, l, t, &c, 7), 2);
        /* expected losses do not move the correction: a spread link with
         * the losses that the rule predicted */
        float b0 = l->bias[2];
        for (int i = 0; i < 100; i++) {
            k = fart_rate_select(&r, l, t, &c, 4);
            fart_rate_result(&r, l, t, k, 100, (unsigned)lroundf(
                                 100.0f * l->pred), true);
        }
        CHECK(fabsf(l->bias[2] - b0) < 0.5f);
    }
}

/* Probing: a profile whose curve is too careful is tried now and then,
 * and taken when it loses less than the curve says. */
static void test_probe(void)
{
    for (int on = 1; on >= 0; on--) {
        struct fart_rate r;
        struct fart_rate_cost c = cost1500();
        struct fart_rate_link *l;
        struct fart_mac_rate_config o;
        fart_sample_t t = 0;
        unsigned k, probes = 0, on8 = 0, first8 = 0;

        memset(&o, 0, sizeof(o));
        o.probe_every = on ? 16 : 0;
        rate_new(&r, FART_MAC_RATE_SNR, &o);
        l = fart_rate_link_get(&r, PEER, 0, true);
        /* 15.5 dB: the curve of profile 10 says 75 % loss, so the rule
         * takes profile 8. The real receiver loses nothing on 10. */
        for (unsigned i = 0; i < 400; i++) {
            t += ms(100);
            fart_rate_report(&r, l, t, i ? l->cur : 0, snr_for(i ? l->cur : 0,
                                                              15.5f),
                             FART_BER_UNKNOWN);
            k = fart_rate_select(&r, l, t, &c, 7);
            if (l->probing) {
                CHECK_EQ(k, 2);
                probes++;
            } else if (k == 2) {
                on8++;
                if (!first8)
                    first8 = i;
            }
            fart_rate_result(&r, l, t, k, 1, 0, true);
        }
        if (!on) {
            CHECK_EQ(probes, 0);
            CHECK_EQ(on8, 0);
            continue;
        }
        /* a probe every 16th exchange, until profile 10 is the choice */
        CHECK(probes >= 1 && probes <= 20);
        CHECK(first8 >= 15 && first8 < 330);
        CHECK(on8 > 20);
        CHECK(l->bias[2] < -0.5f);
        /* no probe after a failure, and none while the next profile is
         * out of reach */
        rate_new(&r, FART_MAC_RATE_SNR, &o);
        l = fart_rate_link_get(&r, PEER, 0, true);
        for (int i = 0; i < 100; i++) {
            fart_rate_report(&r, l, t, 0, snr_for(0, 10.0f),
                             FART_BER_UNKNOWN);
            CHECK_EQ(fart_rate_select(&r, l, t, &c, 7), 1);
            CHECK(!l->probing);
            fart_rate_result(&r, l, t, 1, 1, 0, true);
        }
    }
}

/* Time against energy: the weight of the keyed time. */
static void test_energy(void)
{
    struct fart_rate r;
    struct fart_rate_cost c;
    struct fart_rate_link *l;
    struct fart_mac_rate_config o;

    memset(&c, 0, sizeof(c));
    /* profile 8 is a little faster per MPDU, but keyed much longer */
    c.total[0] = 1000;
    c.keyed[0] = 100;
    c.total[1] = 990;
    c.keyed[1] = 600;
    memset(&o, 0, sizeof(o));
    rate_new(&r, FART_MAC_RATE_SNR, &o);
    l = fart_rate_link_get(&r, PEER, 0, true);
    for (int i = 0; i < 6; i++)
        fart_rate_report(&r, l, 0, 0, snr_for(0, 30.0f), FART_BER_UNKNOWN);
    CHECK_EQ(fart_rate_select(&r, l, 0, &c, 7), 1);
    o.tx_weight_pct = 167;
    rate_new(&r, FART_MAC_RATE_SNR, &o);
    l = fart_rate_link_get(&r, PEER, 0, true);
    for (int i = 0; i < 6; i++)
        fart_rate_report(&r, l, 0, 0, snr_for(0, 30.0f), FART_BER_UNKNOWN);
    CHECK_EQ(fart_rate_select(&r, l, 0, &c, 7), 0);
}

static void test_limits(void)
{
    struct fart_rate r;
    struct fart_rate_cost c = cost1500();
    struct fart_rate_link *l;
    struct fart_mac_rate_config o;

    memset(&o, 0, sizeof(o));
    o.min_profile = 8;
    o.max_profile = 8;
    rate_new(&r, FART_MAC_RATE_SNR, &o);
    l = fart_rate_link_get(&r, PEER, 0, true);
    CHECK_EQ(fart_rate_select(&r, l, 0, &c, 7), 1);
    fart_rate_report(&r, l, 0, 1, snr_for(1, 30.0f), FART_BER_UNKNOWN);
    CHECK_EQ(fart_rate_select(&r, l, 0, &c, 7), 1);
}

static void test_arf(void)
{
    struct fart_rate r;
    struct fart_rate_cost c = cost1500();
    struct fart_rate_link *l;

    rate_new(&r, FART_MAC_RATE_ARF, NULL);
    l = fart_rate_link_get(&r, PEER, 0, true);
    CHECK_EQ(fart_rate_select(&r, l, 0, &c, 7), 0);
    for (int i = 0; i < 9; i++)
        fart_rate_result(&r, l, 0, 0, 1, 0, true);
    CHECK_EQ(fart_rate_select(&r, l, 0, &c, 7), 0);
    fart_rate_result(&r, l, 0, 0, 1, 0, true);
    CHECK_EQ(fart_rate_select(&r, l, 0, &c, 7), 1); /* 10 good: up */
    fart_rate_result(&r, l, 0, 1, 1, 1, false);
    CHECK_EQ(fart_rate_select(&r, l, 0, &c, 7), 0); /* the try failed */
    for (int i = 0; i < 11; i++)
        fart_rate_result(&r, l, 0, fart_rate_select(&r, l, 0, &c, 7), 1, 0,
                         true);
    CHECK_EQ(fart_rate_select(&r, l, 0, &c, 7), 1);
    fart_rate_result(&r, l, 0, 1, 1, 1, false);
    CHECK_EQ(fart_rate_select(&r, l, 0, &c, 7), 1); /* one loss: stay */
    fart_rate_result(&r, l, 0, 1, 1, 1, false);
    CHECK_EQ(fart_rate_select(&r, l, 0, &c, 7), 0); /* two: down */
    /* an aggregate is good if half of it arrived */
    for (int i = 0; i < 10; i++)
        fart_rate_result(&r, l, 0, 0, 8, 4, true);
    CHECK_EQ(fart_rate_select(&r, l, 0, &c, 7), 1);
    fart_rate_result(&r, l, 0, 1, 8, 5, true);
    CHECK_EQ(fart_rate_select(&r, l, 0, &c, 7), 0);
    /* reports are not used */
    fart_rate_report(&r, l, 0, 0, snr_for(0, 30.0f), FART_BER_UNKNOWN);
    CHECK_EQ(fart_rate_select(&r, l, 0, &c, 7), 0);
    CHECK(isnan(fart_rate_estimate(&r, l, 0)));
}

/* -------------------------------------------------------------- MAC */

/* The reverse link: the quality of a link from the SNR of a frame
 * heard on it, and the profiles whose response arrives over it. */
static void test_reverse(void)
{
    struct fart_rate r;

    rate_new(&r, FART_MAC_RATE_SNR, NULL);
    /* the SNR curve read backwards, on the scale of the reports */
    CHECK(fabsf(fart_rate_quality(&r, 0, 9.0f) - 10.0f) < 0.2f);
    CHECK(fabsf(fart_rate_quality(&r, 1, 9.0f) - 10.0f) < 0.2f);
    CHECK(fabsf(fart_rate_quality(&r, 2, 17.0f) - 20.0f) < 0.2f);
    CHECK(isnan(fart_rate_quality(&r, 0, NAN)));
    CHECK(isnan(fart_rate_quality(&r, 3, 9.0f)));
    /* loss of a response: thr[k] is the 50 percent point of profile k */
    CHECK_EQ(fart_rate_resp_mask(&r, 7u, 30.0f), 7u);
    CHECK_EQ(fart_rate_resp_mask(&r, 7u, 16.5f), 7u);
    CHECK_EQ(fart_rate_resp_mask(&r, 7u, 16.0f), 3u);
    CHECK_EQ(fart_rate_resp_mask(&r, 7u, 10.0f), 3u);
    CHECK_EQ(fart_rate_resp_mask(&r, 7u, 8.0f), 1u);
    CHECK_EQ(fart_rate_resp_mask(&r, 5u, 10.0f), 1u);
    /* the most robust profile of the mask always stays */
    CHECK_EQ(fart_rate_resp_mask(&r, 7u, 0.0f), 1u);
    CHECK_EQ(fart_rate_resp_mask(&r, 6u, 0.0f), 2u);
    CHECK_EQ(fart_rate_resp_mask(&r, 4u, 0.0f), 4u);
    /* reverse link not known: no limit */
    CHECK_EQ(fart_rate_resp_mask(&r, 7u, NAN), 7u);
}

struct rig {
    fart_mac_t *m;
    fart_sample_t now;
    bool on_air;
    fart_sample_t t0, t1;
    uint8_t frame[2048];    /* the last frame sent */
    size_t len;
    uint8_t prof;           /* its profile; 0 = transmit() (our own) */
    int ntx;
    unsigned data[16];      /* DATA frames to one station, by profile */
    unsigned grant[16];     /* those of them with FART_FF_RDG         */
    unsigned got;           /* MSDUs delivered                        */
};

static size_t cb_airtime(void *u, size_t len)
{
    (void)u;
    return air_p(OWN, len);
}

static size_t cb_airtime_profile(void *u, uint8_t p, size_t len)
{
    (void)u;
    return air_p(p, len);
}

static int send_burst(struct rig *r, const uint8_t *mpdu, size_t len,
                      uint8_t p)
{
    if (r->on_air)
        return -1;
    r->on_air = true;
    r->t0 = r->now;
    r->t1 = r->now + air_p(p ? p : OWN, len);
    memcpy(r->frame, mpdu, len);
    r->len = len;
    r->prof = p;
    r->ntx++;
    if ((mpdu[0] & 0x1F) == FART_FT_DATA &&
        fart_get16(mpdu + 4) != FART_ADDR_BROADCAST) {
        r->data[p ? p : OWN]++;
        if (mpdu[1] & FART_FF_RDG)
            r->grant[p ? p : OWN]++;
    }
    return 0;
}

static int cb_transmit(void *u, const uint8_t *mpdu, size_t len)
{
    return send_burst(u, mpdu, len, 0);
}

static int cb_transmit_profile(void *u, const uint8_t *mpdu, size_t len,
                               uint8_t p)
{
    return air_p(p, len) ? send_burst(u, mpdu, len, p) : -1;
}

static void cb_deliver(void *u, fart_addr_t src, uint8_t pt,
                       const uint8_t *msdu, size_t len)
{
    struct rig *r = u;

    (void)src;
    (void)pt;
    (void)msdu;
    (void)len;
    r->got++;
}

static const struct fart_mac_ops ops = {
    .airtime = cb_airtime, .transmit = cb_transmit, .deliver = cb_deliver,
    .airtime_profile = cb_airtime_profile,
    .transmit_profile = cb_transmit_profile,
};

static void rig_init_addr(struct rig *r, fart_addr_t addr, int mode,
                          uint32_t flags, unsigned agg, bool hold)
{
    struct fart_mac_config c;

    memset(&c, 0, sizeof(c));
    c.addr = addr;
    c.network_id = NET;
    c.callsign = "TEST1";
    c.sample_rate = RATE;
    c.max_mpdu = 1600;
    c.seed = 7 + addr;
    c.block_samples = B;
    c.flags = FART_MAC_F_RESP_PROFILE | flags;
    c.phy_profile = OWN;
    c.agg_max_frames = (uint8_t)agg;
    memcpy(c.phy_list, ids, 3);
    c.phy_list_n = 3;
    c.rate.mode = (uint8_t)mode;
    c.rate.table = &tab;
    c.rate.hold_retry = hold;
    memset(r, 0, sizeof(*r));
    r->m = fart_mac_create(&c, &ops, r);
    CHECK(r->m != NULL);
}

static void rig_init(struct rig *r, int mode, uint32_t flags, unsigned agg,
                     bool hold)
{
    rig_init_addr(r, ME, mode, flags, agg, hold);
}

static void step(struct rig *r)
{
    r->now += B;
    if (r->on_air && r->t1 <= r->now) {
        r->on_air = false;
        fart_mac_tx_done(r->m, r->now);
    }
    fart_mac_tick(r->m, r->now, false, -100.0f);
}

/* Run until the MAC has sent one more frame and the frame has left. */
static bool run_tx(struct rig *r, int max_steps)
{
    int before = r->ntx;

    for (int i = 0; i < max_steps; i++) {
        step(r);
        if (r->ntx > before && !r->on_air)
            return true;
    }
    return false;
}

/* Link quality at which the rig hears the frames of its neighbours. */
static float rev_q = 40.0f;

static unsigned kof(uint8_t p)
{
    return p == 7 ? 0 : p == 8 ? 1 : 2;
}

static void rx(struct rig *r, const uint8_t *mpdu, size_t len, uint8_t p)
{
    step(r);
    fart_mac_set_rx_profile(r->m, p);
    fart_mac_rx(r->m, mpdu, len, r->now, -20.0f, rev_q - soff[kof(p)]);
}

static void hdr(struct fart_frame_hdr *h, uint8_t type, fart_addr_t src)
{
    memset(h, 0, sizeof(*h));
    h->version = FART_MAC_VERSION;
    h->type = type;
    h->network_id = NET;
    h->dst = ME;
    h->src = src;
}

/* HELLO of `src` on profile p, with the list of n profiles. */
static void rx_hello(struct rig *r, fart_addr_t src, uint32_t caps,
                     const uint8_t *list, size_t n, uint8_t p)
{
    uint8_t buf[96], v[6];
    struct fart_frame_hdr h;
    size_t len;

    hdr(&h, FART_FT_HELLO, src);
    h.dst = FART_ADDR_BROADCAST;
    len = fart_frame_build_hello(buf, sizeof(buf), &h, 0x1000u + src);
    fart_put32(v, caps);
    fart_put16(v + 4, 1600);
    fart_tlv_put(buf, sizeof(buf), &len, FART_TLV_CAPS, v, 6);
    if (n)
        fart_tlv_put(buf, sizeof(buf), &len, FART_TLV_PHY_LIST, list, n);
    rx(r, buf, len, p);
}

/* The ACK of the peer for the DATA frame in r->frame, with the report
 * for the link quality x on the profile of that frame. */
static void rx_ack(struct rig *r, float x)
{
    uint8_t buf[32];
    struct fart_frame_hdr h;
    uint8_t p = r->prof ? r->prof : OWN;
    unsigned k = p == 7 ? 0 : p == 8 ? 1 : 2;

    hdr(&h, FART_FT_ACK, PEER);
    size_t len = fart_frame_build_ack(buf, sizeof(buf), &h,
                                      fart_get16(r->frame + 10),
                                      snr_for(k, x));
    rx(r, buf, len, p);
}

static void rx_ba(struct rig *r, uint16_t ssn, uint64_t map, float x)
{
    uint8_t buf[40];
    struct fart_frame_hdr h;
    uint8_t p = r->prof ? r->prof : OWN;
    unsigned k = p == 7 ? 0 : p == 8 ? 1 : 2;

    hdr(&h, FART_FT_BLOCK_ACK, PEER);
    size_t len = fart_frame_build_ba(buf, sizeof(buf), &h, ssn,
                                     snr_for(k, x), FART_BER_UNKNOWN, map);
    rx(r, buf, len, p);
}

static uint8_t ftype(const struct rig *r)
{
    return r->frame[0] & 0x1F;
}

static uint8_t fprof(const struct rig *r)
{
    return r->prof ? r->prof : OWN;
}

static void send_msdu(struct rig *r, fart_addr_t dst, size_t len)
{
    uint8_t pl[1500];

    memset(pl, 0x5A, sizeof(pl));
    CHECK_EQ(fart_mac_send(r->m, dst, FART_PT_TEST, pl, len), 0);
}

#define CAPS (FART_CAP_FRAG | FART_CAP_RESP_PROFILE | FART_CAP_BLOCK_ACK)

/* The HELLO: the list of profiles, the capability bit, its profile. */
static void test_mac_hello(void)
{
    static const struct {
        int mode;
        bool bit;
        uint8_t prof; /* 0 = our own */
    } v[] = {
        { FART_MAC_RATE_FIXED, false, 0 },
        { FART_MAC_RATE_SNR, true, 7 },
        { FART_MAC_RATE_ARF, true, 7 },
    };
    for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
        struct rig r;
        struct fart_mac_stats s;
        const uint8_t *val;
        size_t vl;

        rig_init(&r, v[i].mode, 0, 1, false);
        CHECK(run_tx(&r, 20000));
        CHECK_EQ(ftype(&r), FART_FT_HELLO);
        CHECK_EQ(r.prof, v[i].prof);
        CHECK_EQ(fart_mac_bcast_profile(r.m), v[i].prof ? v[i].prof : OWN);
        CHECK_EQ(fart_mac_tlv_find(r.frame + FART_HELLO_HDR_LEN,
                                   r.len - FART_HELLO_HDR_LEN,
                                   FART_TLV_PHY_LIST, &val, &vl), 0);
        CHECK_EQ(vl, 3);
        CHECK(vl == 3 && !memcmp(val, ids, 3));
        CHECK_EQ(fart_mac_tlv_find(r.frame + FART_HELLO_HDR_LEN,
                                   r.len - FART_HELLO_HDR_LEN,
                                   FART_TLV_CAPS, &val, &vl), 0);
        CHECK_EQ(!!(fart_get32(val) & FART_CAP_RATE), v[i].bit);
        fart_mac_get_stats(r.m, &s);
        CHECK_EQ(s.tx_bcast_profile, v[i].prof ? 1 : 0);
        fart_mac_destroy(r.m);
    }
}

/* DATA to a neighbour: the profile follows the reports in its ACKs,
 * goes down while the ACKs are missing and comes back with them. */
static void test_mac_data(void)
{
    struct rig r;
    struct fart_mac_stats s;
    struct fart_mac_neighbour nb;

    rig_init(&r, FART_MAC_RATE_SNR, 0, 1, false);
    CHECK(run_tx(&r, 20000)); /* our HELLO */
    rx_hello(&r, PEER, CAPS, ids, 3, 7);
    CHECK_EQ(fart_mac_get_neighbours(r.m, &nb, 1), 1);
    CHECK_EQ(nb.phy_mask, (1u << 7) | (1u << 8) | (1u << 10));
    CHECK_EQ(nb.tx_profile, 0);
    for (int i = 0; i < 12; i++)
        send_msdu(&r, PEER, 300);
    /* no report yet: the most robust profile */
    do
        CHECK(run_tx(&r, 20000));
    while (ftype(&r) != FART_FT_DATA);
    CHECK_EQ(fprof(&r), 7);
    rx_ack(&r, 30.0f);
    /* the report says 30 dB: profile 10 */
    CHECK(run_tx(&r, 2000));
    CHECK_EQ(ftype(&r), FART_FT_DATA);
    CHECK_EQ(fprof(&r), 10);
    CHECK_EQ(fart_mac_get_neighbours(r.m, &nb, 1), 1);
    CHECK_EQ(nb.tx_profile, 10);
    CHECK(nb.has_snr_tx && fabsf(nb.snr_tx - 29.0f) < 0.3f);
    CHECK(fabsf(nb.rate_q_db - 30.0f) < 0.3f);
    /* the ACKs stop: 3 dB down per timeout, the retransmissions move
     * to profile 8 (our own) and then to profile 7 */
    bool saw8 = false, saw7 = false;
    for (int i = 0; i < 7 && !saw7; i++) {
        CHECK(run_tx(&r, 20000));
        if (ftype(&r) != FART_FT_DATA) {
            i--; /* a HELLO between two attempts */
            continue;
        }
        CHECK(r.frame[1] & FART_FF_RETRY);
        if (fprof(&r) == 8) {
            CHECK_EQ(r.prof, 0); /* through transmit(), not _profile() */
            saw8 = true;
        }
        if (fprof(&r) == 7)
            saw7 = true;
        CHECK(!saw8 || fprof(&r) != 10); /* never up without a report */
    }
    CHECK(saw8 && saw7);
    /* the ACK is back with a report of 12 dB: profile 8 */
    rx_ack(&r, 12.0f);
    do
        CHECK(run_tx(&r, 20000));
    while (ftype(&r) != FART_FT_DATA);
    CHECK_EQ(fprof(&r), 8);
    fart_mac_get_stats(r.m, &s);
    CHECK(s.rate_tx[7] >= 2 && s.rate_tx[8] >= 2 && s.rate_tx[10] >= 2);
    CHECK(s.rate_lost[10] >= 2);
    CHECK_EQ(s.rate_report, 2);
    CHECK(s.rate_change >= 3);
    CHECK_EQ(s.rate_stale, 1);
    CHECK_EQ(s.resp_profile_fail, 0);
    CHECK_EQ(s.tx_resp_profile, 0);
    fart_mac_destroy(r.m);
}

/* A neighbour that sent no list, or does not answer on the data
 * profile, gets our own profile. With FART_MAC_F_RATE_ALL every
 * station is taken to receive our whole list. */
static void test_mac_no_list(void)
{
    static const struct {
        uint32_t caps, flags;
        size_t n;
        bool sel;
    } v[] = {
        { CAPS, 0, 0, false },
        { CAPS & ~FART_CAP_RESP_PROFILE, 0, 3, false },
        { CAPS, 0, 3, true },
        { CAPS, FART_MAC_F_RATE_ALL, 0, true },
    };
    for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
        struct rig r;
        struct fart_mac_stats s;

        rig_init(&r, FART_MAC_RATE_SNR, v[i].flags, 1, false);
        CHECK(run_tx(&r, 20000));
        rx_hello(&r, PEER, v[i].caps, ids, v[i].n, 8);
        send_msdu(&r, PEER, 300);
        do
            CHECK(run_tx(&r, 20000));
        while (ftype(&r) != FART_FT_DATA);
        CHECK_EQ(fprof(&r), v[i].sel ? 7 : OWN);
        fart_mac_get_stats(r.m, &s);
        CHECK_EQ(s.rate_select, v[i].sel ? 1 : 0);
        fart_mac_destroy(r.m);
    }
}

/* Management and broadcast frames: the most robust profile that every
 * neighbour receives. */
static void test_mac_bcast(void)
{
    static const uint8_t fast[2] = { 8, 10 };
    struct rig r;

    rig_init(&r, FART_MAC_RATE_SNR, 0, 1, false);
    CHECK(run_tx(&r, 20000));
    CHECK_EQ(fart_mac_bcast_profile(r.m), 7);
    rx_hello(&r, PEER, CAPS, ids, 3, 7);
    CHECK_EQ(fart_mac_bcast_profile(r.m), 7);
    rx_hello(&r, 3, CAPS, fast, 2, 8);
    CHECK_EQ(fart_mac_bcast_profile(r.m), 8);
    send_msdu(&r, FART_ADDR_BROADCAST, 100);
    do
        CHECK(run_tx(&r, 20000));
    while (ftype(&r) != FART_FT_DATA);
    CHECK_EQ(fprof(&r), 8);
    /* an older station without a list, heard on profile 10 */
    rx_hello(&r, 4, CAPS & ~FART_CAP_RESP_PROFILE, NULL, 0, 10);
    CHECK_EQ(fart_mac_bcast_profile(r.m), 10);
    send_msdu(&r, FART_ADDR_BROADCAST, 100);
    do
        CHECK(run_tx(&r, 20000));
    while (ftype(&r) != FART_FT_DATA);
    CHECK_EQ(fprof(&r), 10);
    fart_mac_destroy(r.m);
}

/* An aggregate: one profile for the whole exchange, the report of the
 * BLOCK_ACK for the next one, the airtime limit on the chosen profile. */
static void test_mac_agg(void)
{
    struct rig r;
    struct fart_mac_stats s;
    struct fart_mac_params p;
    uint16_t ssn;

    rig_init(&r, FART_MAC_RATE_SNR, 0, 8, false);
    /* 250 ms of airtime: 1.2 s on profile 7 and 0.5 s on profile 10 for
     * 8 MPDUs of 600 bytes. Limit 0.7 s: 5 fit on profile 7, all on 10 */
    fart_mac_get_params(r.m, &p);
    p.agg_max_airtime_us = 700000;
    CHECK_EQ(fart_mac_set_params(r.m, &p), 0);
    CHECK(run_tx(&r, 20000));
    rx_hello(&r, PEER, CAPS, ids, 3, 7);
    for (int i = 0; i < 16; i++)
        send_msdu(&r, PEER, 600);
    /* the first exchange: one MSDU alone on profile 7, which opens the
     * window; its ACK reports the lowest quality, so profile 7 stays */
    do
        CHECK(run_tx(&r, 20000));
    while (ftype(&r) != FART_FT_DATA);
    CHECK_EQ(r.frame[1] & FART_FF_AGG, 0);
    CHECK_EQ(fprof(&r), 7);
    ssn = (uint16_t)(fart_seqctl_seq(fart_get16(r.frame + 10)) + 1u);
    rx_ack(&r, 0.0f);
    /* the aggregate on profile 7, 5 MPDUs; its bursts follow each other
     * without a gap */
    do
        CHECK(run_tx(&r, 20000));
    while (!(r.frame[1] & FART_FF_BA_REQ));
    CHECK_EQ(ftype(&r), FART_FT_DATA);
    CHECK_EQ(fprof(&r), 7);
    fart_mac_get_stats(r.m, &s);
    CHECK_EQ(s.rate_tx[7], 6);
    CHECK_EQ(s.rate_tx[10], 0);
    rx_ba(&r, ssn, 0x1F, 30.0f);
    /* the next one on profile 10, 8 MPDUs */
    do
        CHECK(run_tx(&r, 20000));
    while (ftype(&r) != FART_FT_DATA);
    CHECK(r.frame[1] & FART_FF_BA_REQ);
    CHECK_EQ(fprof(&r), 10);
    /* half of it is lost: counted on profile 10 */
    rx_ba(&r, (uint16_t)(ssn + 5), 0x0F, 30.0f);
    fart_mac_get_stats(r.m, &s);
    CHECK_EQ(s.rate_tx[7], 6);
    CHECK_EQ(s.rate_tx[10], 8);
    CHECK_EQ(s.rate_lost[10], 4);
    CHECK_EQ(s.rate_lost[7], 0);
    CHECK_EQ(s.rate_report, 3);
    fart_mac_destroy(r.m);
}

/* The last MPDU of an aggregate of the peer on profile p: it asks for
 * the BLOCK_ACK. */
static void rx_agg(struct rig *r, uint16_t seq, uint8_t p)
{
    uint8_t buf[128], pl[40];
    struct fart_frame_hdr h;

    hdr(&h, FART_FT_DATA, PEER);
    h.flags = FART_FF_AGG | FART_FF_BA_REQ;
    memset(pl, 0xA5, sizeof(pl));
    size_t len = fart_frame_build_data(buf, sizeof(buf), &h,
                                       fart_seqctl(seq, 0), FART_PT_TEST, pl,
                                       sizeof(pl));
    rx(r, buf, len, p);
}

/* The CTS of the peer for the RTS in r->frame, with a report. */
static void rx_cts(struct rig *r, float x)
{
    uint8_t buf[32];
    struct fart_frame_hdr h;
    uint8_t p = r->prof ? r->prof : OWN;
    unsigned k = p == 7 ? 0 : p == 8 ? 1 : 2;

    hdr(&h, FART_FT_CTS, PEER);
    size_t len = fart_frame_build_cts(buf, sizeof(buf), &h, snr_for(k, x));
    rx(r, buf, len, p);
}

/* Run until the MAC starts one more frame: true if it does so within
 * max_steps blocks. The frame is on air then. */
static bool run_start(struct rig *r, int max_steps)
{
    int before = r->ntx;

    for (int i = 0; i < max_steps && r->ntx == before; i++)
        step(r);
    return r->ntx > before;
}

/* The frame on air leaves. */
static void run_end(struct rig *r)
{
    for (int i = 0; i < 20000 && r->on_air; i++)
        step(r);
    CHECK(!r->on_air);
}

/* The next DATA frame of the MAC. */
static void next_data(struct rig *r)
{
    do
        CHECK(run_tx(r, 20000));
    while (ftype(r) != FART_FT_DATA);
}

/* The first exchange with the peer: one MSDU alone on profile 7, which
 * opens the window, and its ACK with a report of x dB. Returns the
 * sequence number of the next MSDU. */
static uint16_t open_link(struct rig *r, uint32_t caps, float x)
{
    uint16_t ssn;

    CHECK(run_tx(r, 20000)); /* our HELLO */
    rx_hello(r, PEER, caps, ids, 3, 7);
    send_msdu(r, PEER, 600);
    next_data(r);
    CHECK_EQ(fprof(r), 7);
    ssn = (uint16_t)(fart_seqctl_seq(fart_get16(r->frame + 10)) + 1u);
    rx_ack(r, x);
    return ssn;
}

/* The neighbour table tells the profile of the last DATA frame that the
 * neighbour sent to this station. Its HELLO, its broadcast frames and
 * its responses are on other profiles and do not change it. */
static void test_mac_rx_profile(void)
{
    struct rig r;
    struct fart_mac_neighbour nb;
    struct fart_frame_hdr h;
    uint8_t buf[64], pl[20] = { 0 };
    size_t len;

    rig_init(&r, FART_MAC_RATE_SNR, 0, 8, false);
    open_link(&r, CAPS, 30.0f); /* its HELLO on 7, its ACK on 7 */
    CHECK_EQ(fart_mac_get_neighbours(r.m, &nb, 1), 1);
    CHECK_EQ(nb.rx_profile, 0);
    CHECK_EQ(nb.phy_id, 7);
    rx_agg(&r, 0, 10);
    CHECK_EQ(fart_mac_get_neighbours(r.m, &nb, 1), 1);
    CHECK_EQ(nb.rx_profile, 10);
    CHECK(run_tx(&r, 200)); /* our BLOCK_ACK */
    /* a broadcast DATA frame and a HELLO on the robust profile */
    hdr(&h, FART_FT_DATA, PEER);
    h.dst = FART_ADDR_BROADCAST;
    len = fart_frame_build_data(buf, sizeof(buf), &h, fart_seqctl(7, 0),
                                FART_PT_TEST, pl, sizeof(pl));
    rx(&r, buf, len, 7);
    rx_hello(&r, PEER, CAPS, ids, 3, 7);
    CHECK_EQ(fart_mac_get_neighbours(r.m, &nb, 1), 1);
    CHECK_EQ(nb.phy_id, 7);
    CHECK_EQ(nb.rx_profile, 10);
    /* a DATA frame with its own ACK on another profile */
    hdr(&h, FART_FT_DATA, PEER);
    len = fart_frame_build_data(buf, sizeof(buf), &h, fart_seqctl(9, 0),
                                FART_PT_TEST, pl, sizeof(pl));
    rx(&r, buf, len, 8);
    CHECK_EQ(fart_mac_get_neighbours(r.m, &nb, 1), 1);
    CHECK_EQ(nb.rx_profile, 8);
    fart_mac_destroy(r.m);
}

/* fart_mac_rate_span(): the ends of the ladder, inside the limits of
 * the configuration, and nothing without a selection. */
static void test_mac_span(void)
{
    struct rig r;
    struct fart_mac_rate_config rc;
    uint8_t lo = 99, hi = 99;

    rig_init(&r, FART_MAC_RATE_SNR, 0, 1, false);
    CHECK(fart_mac_rate_span(r.m, &lo, &hi));
    CHECK_EQ(lo, 7);
    CHECK_EQ(hi, 10);
    memset(&rc, 0, sizeof(rc));
    rc.mode = FART_MAC_RATE_SNR;
    rc.table = &tab;
    rc.min_profile = 8;
    CHECK_EQ(fart_mac_set_rate(r.m, &rc, ids, 3), 0);
    CHECK(fart_mac_rate_span(r.m, &lo, &hi));
    CHECK_EQ(lo, 8);
    CHECK_EQ(hi, 10);
    memset(&rc, 0, sizeof(rc));
    CHECK_EQ(fart_mac_set_rate(r.m, &rc, ids, 3), 0);
    CHECK(!fart_mac_rate_span(r.m, &lo, &hi));
    CHECK_EQ(lo, 0);
    CHECK_EQ(hi, 0);
    fart_mac_destroy(r.m);
}

/* An aggregate in a reverse direction grant has no channel access of
 * its own, and its profile is selected like that of any other exchange:
 * the station that only answers sends its data on the fast profile too.
 * The airtime limit counts on that profile, and the BLOCK_ACK is taken
 * on it. Without the grant the same aggregate goes after an access. */
static void test_mac_rdg(void)
{
    for (int rdg = 0; rdg < 2; rdg++) {
        struct rig r;
        struct fart_mac_stats s;
        struct fart_mac_params p;
        fart_sample_t ba_end;
        uint16_t ssn;
        unsigned n = 0;

        rig_init(&r, FART_MAC_RATE_SNR, rdg ? FART_MAC_F_RDG : 0, 8, false);
        /* 8 MPDUs of 600 bytes: 0.40 s on profile 10 and 0.70 s on our
         * own profile 8. Limit 0.5 s: all fit on profile 10 only */
        fart_mac_get_params(r.m, &p);
        p.agg_max_airtime_us = 500000;
        CHECK_EQ(fart_mac_set_params(r.m, &p), 0);
        ssn = open_link(&r, CAPS | FART_CAP_RDG, 30.0f);
        /* the aggregate of the peer comes, and we have MSDUs for it */
        rx_agg(&r, 0, 10);
        for (int i = 0; i < 8; i++)
            send_msdu(&r, PEER, 600);
        CHECK(run_start(&r, 20));
        CHECK_EQ(ftype(&r), FART_FT_BLOCK_ACK);
        CHECK_EQ(fprof(&r), 10); /* on the profile of the frame it answers */
        ba_end = r.t1;
        do {
            CHECK(run_start(&r, 20000));
            if (ftype(&r) != FART_FT_DATA)
                continue; /* a HELLO before the access */
            if (n == 0 && rdg)
                CHECK(r.t0 - ba_end <= B); /* one block after the BLOCK_ACK */
            CHECK(r.frame[1] & FART_FF_AGG);
            CHECK_EQ(!!(r.frame[1] & FART_FF_RDG), rdg);
            CHECK_EQ(fprof(&r), 10);
            n++;
        } while (!(ftype(&r) == FART_FT_DATA &&
                   (r.frame[1] & FART_FF_BA_REQ)));
        CHECK_EQ(n, 8);
        run_end(&r);
        rx_ba(&r, (uint16_t)(ssn + 8), 0, 30.0f);
        for (int i = 0; i < 200; i++)
            step(&r); /* longer than the wait for the BLOCK_ACK */
        fart_mac_get_stats(r.m, &s);
        CHECK_EQ(s.rdg_tx, rdg);
        CHECK_EQ(s.rate_tx[10], 8);
        CHECK_EQ(s.rate_tx[OWN], 0);
        CHECK_EQ(s.rate_select, 2);
        CHECK_EQ(s.rate_report, 2);
        CHECK_EQ(s.ba_timeout, 0);
        CHECK_EQ(s.msdu_delivered, 9);
        fart_mac_destroy(r.m);
    }
}

/* RTS, CTS and DATA are one exchange on one profile: the report of the
 * CTS counts from the next exchange on, because the duration field of
 * the RTS reserved the airtime of the DATA frame on its profile. */
static void test_mac_rts(void)
{
    struct rig r;
    struct fart_mac_params p;

    rig_init(&r, FART_MAC_RATE_SNR, 0, 1, false);
    fart_mac_get_params(r.m, &p);
    p.rts_threshold = 700; /* not for the MSDU that opens the link */
    CHECK_EQ(fart_mac_set_params(r.m, &p), 0);
    open_link(&r, CAPS, 30.0f);
    send_msdu(&r, PEER, 800);
    send_msdu(&r, PEER, 800);
    do
        CHECK(run_tx(&r, 20000));
    while (ftype(&r) != FART_FT_RTS);
    CHECK_EQ(fprof(&r), 10);
    rx_cts(&r, 12.0f);
    CHECK(run_start(&r, 20)); /* after SIFS */
    CHECK_EQ(ftype(&r), FART_FT_DATA);
    CHECK_EQ(fprof(&r), 10);
    run_end(&r);
    rx_ack(&r, 12.0f);
    do
        CHECK(run_tx(&r, 20000));
    while (ftype(&r) != FART_FT_RTS);
    CHECK_EQ(fprof(&r), 8);
    fart_mac_destroy(r.m);
}

/* The fragments of an MSDU that follow each other in one burst keep the
 * profile of the first one. The next MSDU has a new exchange and takes
 * the profile of the reports. */
static void test_mac_frag(void)
{
    struct rig r;
    struct fart_mac_params p;
    struct fart_mac_stats s;

    rig_init(&r, FART_MAC_RATE_SNR, 0, 1, false);
    fart_mac_get_params(r.m, &p);
    p.frag_threshold = 300;
    CHECK_EQ(fart_mac_set_params(r.m, &p), 0);
    CHECK(run_tx(&r, 20000)); /* our HELLO */
    rx_hello(&r, PEER, CAPS, ids, 3, 7);
    send_msdu(&r, PEER, 700);
    send_msdu(&r, PEER, 200);
    next_data(&r);
    CHECK(r.frame[1] & FART_FF_MORE_FRAG);
    CHECK_EQ(fprof(&r), 7); /* no report yet */
    rx_ack(&r, 30.0f);
    while (r.frame[1] & FART_FF_MORE_FRAG) {
        CHECK(run_start(&r, 20)); /* after SIFS, no access between them */
        CHECK_EQ(ftype(&r), FART_FT_DATA);
        CHECK_EQ(fprof(&r), 7);
        run_end(&r);
        rx_ack(&r, 30.0f);
    }
    next_data(&r);
    CHECK_EQ(fprof(&r), 10);
    fart_mac_get_stats(r.m, &s);
    CHECK_EQ(s.rate_select, 2);
    CHECK(s.rate_tx[7] >= 3);
    fart_mac_destroy(r.m);
}

/* An aggregate without its BLOCK_ACK: the next access starts with
 * BLOCK_ACK_REQ on the selected profile, and the aggregate that follows
 * its BLOCK_ACK after SIFS stays on that profile, whatever the report
 * of that BLOCK_ACK says. */
static void test_mac_bar(void)
{
    struct rig r;
    struct fart_mac_stats s;
    uint16_t ssn;

    rig_init(&r, FART_MAC_RATE_SNR, 0, 4, false);
    ssn = open_link(&r, CAPS, 30.0f);
    for (int i = 0; i < 4; i++)
        send_msdu(&r, PEER, 600);
    do
        next_data(&r);
    while (!(r.frame[1] & FART_FF_BA_REQ));
    CHECK_EQ(fprof(&r), 10);
    /* no BLOCK_ACK: 3 dB down, which is still profile 10 */
    do
        CHECK(run_tx(&r, 20000));
    while (ftype(&r) != FART_FT_BLOCK_ACK_REQ);
    CHECK_EQ(fprof(&r), 10);
    rx_ba(&r, ssn, 0, 12.0f); /* nothing arrived, and the link is worse now */
    for (int i = 0; i < 4; i++) {
        fart_sample_t t = i ? r.t1 : r.now;

        CHECK(run_start(&r, 200));
        CHECK(r.t0 - t <= 20 * B); /* after SIFS, without an access */
        CHECK_EQ(ftype(&r), FART_FT_DATA);
        CHECK(r.frame[1] & FART_FF_RETRY);
        CHECK_EQ(fprof(&r), 10);
    }
    CHECK(r.frame[1] & FART_FF_BA_REQ);
    run_end(&r);
    rx_ba(&r, (uint16_t)(ssn + 4), 0, 12.0f);
    /* the next exchange follows the reports */
    send_msdu(&r, PEER, 600);
    next_data(&r);
    CHECK_EQ(fprof(&r), 8);
    fart_mac_get_stats(r.m, &s);
    CHECK_EQ(s.tx_bar, 1);
    CHECK_EQ(s.rate_tx[10], 8);
    fart_mac_destroy(r.m);
}

/* One block of two stations that hear each other at a link quality of
 * q dB. A frame arrives when its burst ends, unless the other station
 * sent during it. */
/* q[i] is the link quality from station i to the other one. A frame
 * arrives when its profile loses less than half of the long MPDUs at
 * that quality, so the channel has no random part. */
static void pair_step2(struct rig *v, const float *q)
{
    bool end[2];

    for (int i = 0; i < 2; i++) {
        struct rig *r = &v[i];

        r->now += B;
        end[i] = r->on_air && r->t1 <= r->now;
        if (end[i]) {
            r->on_air = false;
            fart_mac_tx_done(r->m, r->now);
        }
    }
    for (int i = 0; i < 2; i++) {
        struct rig *r = &v[i], *o = &v[!i];
        uint8_t p = r->prof ? r->prof : OWN;
        unsigned k = kof(p);

        if (!end[i] || o->t1 > r->t0 || q[i] <= thr[k])
            continue;
        fart_mac_set_rx_profile(o->m, p);
        fart_mac_rx(o->m, r->frame, r->len, r->t1, -20.0f, q[i] - soff[k]);
    }
    for (int i = 0; i < 2; i++)
        fart_mac_tick(v[i].m, v[i].now, v[!i].on_air, -100.0f);
}

static void pair_step(struct rig *v, float q)
{
    const float qq[2] = { q, q };

    pair_step2(v, qq);
}

/* Two stations at 30 dB. Station 0 sends an MSDU every 50 ms and
 * station 1 answers each one, as in a ping or a game. With the grant
 * station 1 sends most of its data behind its BLOCK_ACKs, and these
 * aggregates go on the fast profile like the frames of station 0. No
 * response is missed, so the timeouts hold with the profiles mixed. */
static void test_mac_pair(void)
{
    for (int rdg = 0; rdg < 2; rdg++) {
        struct rig v[2];
        struct fart_mac_stats s[2];
        unsigned sent = 0, answered = 0;

        for (int i = 0; i < 2; i++)
            rig_init_addr(&v[i], i ? PEER : ME, FART_MAC_RATE_SNR,
                          rdg ? FART_MAC_F_RDG : 0, 8, false);
        for (int t = 0; t < 8000; t++) {
            pair_step(v, 30.0f);
            if (t >= 2000 && t < 7000 && t % 50 == 0) {
                send_msdu(&v[0], PEER, 300);
                sent++;
            }
            for (; answered < v[1].got; answered++)
                send_msdu(&v[1], ME, 300);
        }
        for (int i = 0; i < 2; i++)
            fart_mac_get_stats(v[i].m, &s[i]);
        CHECK_EQ(v[1].got, sent);
        CHECK_EQ(v[0].got, sent);
        /* before the first report the most robust profile, then the
         * fast one, and never the profile of the station by default */
        for (int i = 0; i < 2; i++) {
            CHECK(v[i].data[7] >= 1 && v[i].data[7] <= 2);
            CHECK_EQ(v[i].data[OWN], 0);
            CHECK_EQ(v[i].data[7] + v[i].data[10], sent);
            CHECK_EQ(s[i].ba_timeout + s[i].ack_timeout, 0);
            CHECK_EQ(s[i].tx_retry, 0);
        }
        /* most MSDUs of the answering station go in grants */
        CHECK_EQ(s[1].rdg_tx > 0, rdg);
        CHECK(v[1].grant[10] >= (rdg ? sent * 8u / 10u : 0u));
        CHECK_EQ(v[1].grant[10] > 0, rdg);
        for (int i = 0; i < 2; i++)
            fart_mac_destroy(v[i].m);
    }
}

/* The reverse link limits the profile of the DATA frames: the ACK comes
 * back on the profile of the frame, and a neighbour that this station
 * hears badly cannot answer on a fast profile, however well it hears
 * this station. */
static void test_mac_reverse(void)
{
    struct rig r;
    struct fart_mac_stats s;

    rig_init(&r, FART_MAC_RATE_SNR, 0, 1, false);
    CHECK(run_tx(&r, 20000)); /* our HELLO */
    rev_q = 10.0f; /* profile 8 arrives, profile 10 does not */
    rx_hello(&r, PEER, CAPS, ids, 3, 7);
    for (int i = 0; i < 12; i++)
        send_msdu(&r, PEER, 300);
    do
        CHECK(run_tx(&r, 20000));
    while (ftype(&r) != FART_FT_DATA);
    CHECK_EQ(fprof(&r), 7);
    /* the neighbour hears us at 30 dB, we hear it at 10 dB */
    for (int i = 0; i < 4; i++) {
        rx_ack(&r, 30.0f);
        do
            CHECK(run_tx(&r, 20000));
        while (ftype(&r) != FART_FT_DATA);
        CHECK_EQ(fprof(&r), 8);
    }
    /* the reverse link gets better: the fast profile */
    rev_q = 30.0f;
    rx_ack(&r, 30.0f);
    do
        CHECK(run_tx(&r, 20000));
    while (ftype(&r) != FART_FT_DATA);
    CHECK_EQ(fprof(&r), 10);
    fart_mac_get_stats(r.m, &s);
    CHECK_EQ(s.ack_timeout + s.ba_timeout, 0);
    /* the limit bound on the four frames on profile 8; the first frame
     * had no estimate and went on profile 7 anyway */
    CHECK_EQ(s.rate_rev_limit, 4);
    rev_q = 40.0f;
    fart_mac_destroy(r.m);
}

/* rate_min_profile with a reverse link too weak for every allowed
 * profile: the lowest allowed profile, never one below the minimum. */
static void test_mac_reverse_min(void)
{
    struct rig r;
    struct fart_mac_rate_config rc;
    struct fart_mac_stats s;

    rig_init(&r, FART_MAC_RATE_SNR, 0, 1, false);
    memset(&rc, 0, sizeof(rc));
    rc.mode = FART_MAC_RATE_SNR;
    rc.table = &tab;
    rc.min_profile = 8;
    CHECK_EQ(fart_mac_set_rate(r.m, &rc, ids, 3), 0);
    CHECK(run_tx(&r, 20000)); /* our HELLO */
    rev_q = 0.0f; /* not even profile 7 arrives */
    rx_hello(&r, PEER, CAPS, ids, 3, 7);
    for (int i = 0; i < 12; i++)
        send_msdu(&r, PEER, 300);
    do
        CHECK(run_tx(&r, 20000));
    while (ftype(&r) != FART_FT_DATA);
    CHECK_EQ(fprof(&r), 8);
    for (int i = 0; i < 4; i++) {
        rx_ack(&r, 30.0f);
        do
            CHECK(run_tx(&r, 20000));
        while (ftype(&r) != FART_FT_DATA);
        CHECK_EQ(fprof(&r), 8);
    }
    fart_mac_get_stats(r.m, &s);
    CHECK_EQ(s.rate_rev_limit, 4);
    rev_q = 40.0f;
    fart_mac_destroy(r.m);
}

/* Two stations on a link with two different directions: station 1
 * hears station 0 at q01, station 0 hears station 1 at q10. Station 0
 * sends `n` MSDUs, one every 50 ms. */
static void run_asym(struct rig *v, struct fart_mac_stats *s, float q01,
                     float q10, unsigned agg, unsigned n)
{
    const float q[2] = { q01, q10 };
    unsigned sent = 0;

    for (int i = 0; i < 2; i++)
        rig_init_addr(&v[i], i ? PEER : ME, FART_MAC_RATE_SNR, 0, agg,
                      false);
    for (int t = 0; t < 2000 + 50 * (int)n + 3000; t++) {
        pair_step2(v, q);
        if (t >= 2000 && sent < n && t % 50 == 0) {
            uint8_t pl[300];

            /* a full queue shows as MSDUs that did not arrive */
            memset(pl, 0x5A, sizeof(pl));
            (void)fart_mac_send(v[0].m, PEER, FART_PT_TEST, pl, sizeof(pl));
            sent++;
        }
    }
    for (int i = 0; i < 2; i++)
        fart_mac_get_stats(v[i].m, &s[i]);
}

/* The measured case: a strong station sends to a weak one. 30 dB
 * forward carries profile 10, but the ACK on profile 10 does not come
 * back over 12 dB. The data stays on profile 8, whose ACK arrives, and
 * no response is missed. */
static void test_mac_asym(void)
{
    for (unsigned agg = 1; agg <= 8; agg += 7) {
        struct rig v[2];
        struct fart_mac_stats s[2];

        run_asym(v, s, 30.0f, 12.0f, agg, 100);
        CHECK_EQ(v[1].got, 100);
        CHECK_EQ(s[0].ack_timeout + s[0].ba_timeout, 0);
        CHECK_EQ(s[0].tx_retry, 0);
        CHECK_EQ(v[0].data[10], 0);
        CHECK(v[0].data[7] >= 1 && v[0].data[7] <= 2);
        CHECK_EQ(v[0].data[7] + v[0].data[OWN], 100);
        for (int i = 0; i < 2; i++)
            fart_mac_destroy(v[i].m);
    }
}

/* The other direction of the same link, and a link with two equal
 * directions near the limit of profile 10: the reverse link does not
 * hold these back. */
static void test_mac_asym_free(void)
{
    struct rig v[2];
    struct fart_mac_stats s[2];

    /* the weak station sends: 12 dB forward, its ACKs come over 30 dB */
    run_asym(v, s, 12.0f, 30.0f, 1, 100);
    CHECK_EQ(v[1].got, 100);
    CHECK_EQ(s[0].ack_timeout + s[0].ba_timeout, 0);
    CHECK_EQ(v[0].data[10], 0);
    CHECK(v[0].data[OWN] >= 98);
    for (int i = 0; i < 2; i++)
        fart_mac_destroy(v[i].m);
    /* 20 dB both ways: profile 10 as before */
    run_asym(v, s, 20.0f, 20.0f, 1, 100);
    CHECK_EQ(v[1].got, 100);
    CHECK_EQ(s[0].ack_timeout + s[0].ba_timeout, 0);
    CHECK(v[0].data[10] >= 98);
    for (int i = 0; i < 2; i++)
        fart_mac_destroy(v[i].m);
}

/* hold_retry: the first retransmission keeps the profile. */
static void test_mac_hold(void)
{
    for (int hold = 0; hold < 2; hold++) {
        struct rig r;
        struct fart_mac_rate_config rc;

        rig_init(&r, FART_MAC_RATE_SNR, 0, 1, hold);
        /* 10 dB per missing ACK, so that one loss changes the profile */
        memset(&rc, 0, sizeof(rc));
        rc.mode = FART_MAC_RATE_SNR;
        rc.table = &tab;
        rc.hold_retry = hold;
        rc.loss_ddb = 100;
        CHECK_EQ(fart_mac_set_rate(r.m, &rc, ids, 3), 0);
        CHECK(run_tx(&r, 20000));
        rx_hello(&r, PEER, CAPS, ids, 3, 7);
        send_msdu(&r, PEER, 300);
        send_msdu(&r, PEER, 300);
        do
            CHECK(run_tx(&r, 20000));
        while (ftype(&r) != FART_FT_DATA);
        rx_ack(&r, 22.0f);
        do
            CHECK(run_tx(&r, 20000));
        while (ftype(&r) != FART_FT_DATA);
        CHECK_EQ(fprof(&r), 10);
        do
            CHECK(run_tx(&r, 20000));
        while (ftype(&r) != FART_FT_DATA);
        CHECK(r.frame[1] & FART_FF_RETRY);
        CHECK_EQ(fprof(&r), hold ? 10 : 8);
        do
            CHECK(run_tx(&r, 20000));
        while (ftype(&r) != FART_FT_DATA);
        CHECK_EQ(fprof(&r), 7); /* the second one is free again */
        fart_mac_destroy(r.m);
    }
}

/* fart_mac_set_rate(): the selection can be switched off and on. */
static void test_mac_set_rate(void)
{
    struct rig r;
    struct fart_mac_rate_config rc;

    rig_init(&r, FART_MAC_RATE_SNR, 0, 1, false);
    CHECK(run_tx(&r, 20000));
    CHECK_EQ(fart_mac_bcast_profile(r.m), 7);
    memset(&rc, 0, sizeof(rc));
    CHECK_EQ(fart_mac_set_rate(r.m, &rc, ids, 3), 0);
    CHECK_EQ(fart_mac_bcast_profile(r.m), OWN);
    CHECK(run_tx(&r, 20000)); /* the HELLO with the new capability */
    CHECK_EQ(ftype(&r), FART_FT_HELLO);
    CHECK_EQ(r.prof, 0);
    fart_mac_destroy(r.m);
}

int main(void)
{
    make_table();
    RUN(test_modes);
    RUN(test_bad_table);
    RUN(test_snr_report);
    RUN(test_softrate_report);
    RUN(test_loss);
    RUN(test_stale);
    RUN(test_spread);
    RUN(test_outer_loop);
    RUN(test_probe);
    RUN(test_energy);
    RUN(test_limits);
    RUN(test_arf);
    RUN(test_reverse);
    RUN(test_mac_hello);
    RUN(test_mac_data);
    RUN(test_mac_no_list);
    RUN(test_mac_bcast);
    RUN(test_mac_agg);
    RUN(test_mac_rdg);
    RUN(test_mac_pair);
    RUN(test_mac_reverse);
    RUN(test_mac_reverse_min);
    RUN(test_mac_asym);
    RUN(test_mac_asym_free);
    RUN(test_mac_rts);
    RUN(test_mac_frag);
    RUN(test_mac_bar);
    RUN(test_mac_hold);
    RUN(test_mac_set_rate);
    RUN(test_mac_rx_profile);
    RUN(test_mac_span);
    TEST_END();
}
