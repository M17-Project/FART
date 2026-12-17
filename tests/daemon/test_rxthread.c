/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Receiver thread of the linear profiles
 * (src/daemon/rxthread.c): a stream of bursts with noise,
 * some of them too weak to decode, gives the same frames in the same
 * order with the same estimates as without the thread, while the same
 * instance also modulates and gives its HARQ statistics. With the argument "bench" it prints how many
 * times faster than real time both receivers take a busy channel.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fart/mac.h"
#include "fart/phy.h"
#include "rxthread.h"

#define NB 40
#define LEN 1500
#define BLK 256

struct rec { uint32_t sum; size_t len; struct fart_phy_rx_meta m; };
struct log { struct rec r[4 * NB]; unsigned n; };

static uint32_t rnd(uint32_t *s)
{
    *s ^= *s << 13; *s ^= *s >> 17; *s ^= *s << 5;
    return *s;
}

static float gauss(uint32_t *s)
{
    float a = ((float)(rnd(s) >> 8) + 1.0f) / 16777217.0f;
    float b = (float)(rnd(s) >> 8) / 16777216.0f;
    return sqrtf(-2.0f * logf(a)) * cosf(6.2831853f * b);
}

static void cb(void *u, const uint8_t *f, size_t len,
               const struct fart_phy_rx_meta *m)
{
    struct log *l = u;
    if (l->n == 4 * NB)
        return;
    struct rec *r = &l->r[l->n++];
    r->sum = 0;
    for (size_t i = 0; m->crc_ok && i < len; i++)
        r->sum = r->sum * 31u + f[i];
    r->len = len;
    r->m = *m;
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + 1e-9 * (double)t.tv_nsec;
}

static int near(float a, float b)
{
    return (isnan(a) && isnan(b)) || a == b;
}

static int run(unsigned prof, int bench)
{
    static struct log lg[2];
    struct fart_phy_config c = { .profile = prof, .rx_cb = cb };
    uint32_t s = 0x1234567u + prof, fs = fart_phy_profile_get(prof)->sample_rate;
    uint8_t frame[LEN];
    fart_phy_t *tx = fart_phy_create(&c);
    if (!tx)
        return 1;
    size_t nb = tx->ops->airtime(tx, LEN), step = nb + fs / 1000u;
    size_t n = NB * step + 20000, cap = nb;
    fart_cf32_t *iq = calloc(n, sizeof(*iq)), *t = calloc(cap, sizeof(*t));
    if (!iq || !t)
        return 1;
    for (unsigned k = 0; k < NB; k++) {
        for (size_t i = 0; i < LEN; i++)
            frame[i] = (uint8_t)rnd(&s);
        if (tx->ops->modulate(tx, frame, LEN, t, cap) != (long)nb)
            return 1;
        float g = !bench && k % 5 == 3 ? 0.06f : 1.0f;
        for (size_t i = 0; i < nb; i++)
            iq[5000 + k * step + i] = g * t[i];
    }
    for (size_t i = 0; i < n; i++)
        iq[i] += 0.004f * (gauss(&s) + I * gauss(&s));
    int bad = 0;
    for (int th = 0; th < 2; th++) {
        lg[th].n = 0;
        c.rx_user = &lg[th];
        fart_phy_t *p = fart_phy_create(&c);
        if (!p || (th && fd_rxthread_start(p) != 0))
            return 1;
        uint8_t mask[40];
        struct fart_phy_harq_stats hs;
        struct fart_phy_harq_config hc = { .entries = 16, .min_len = 100,
            .mask = mask, .mask_len = fart_mac_harq_mask(mask, sizeof(mask)) };
        if (!bench && fart_phy_set_harq(p, &hc) != 0)
            return 1;
        double t0 = now();
        for (size_t o = 0; o < n; o += BLK) {
            p->ops->receive(p, iq + o, n - o < BLK ? n - o : BLK, o);
            if (!bench && fart_phy_get_harq_stats(p, &hs) != 0)
                bad++;
            if (!bench && o % (BLK * 16) == 0)   /* share nothing with RX */
                p->ops->modulate(p, frame, 200 + o % 900, t, cap);
        }
        fart_phy_linear_rx_flush(p);
        if (!bench && fart_phy_get_harq_stats(p, &hs) != 0)
            bad++;
        t0 = now() - t0;
        if (p->ops->rx_busy(p))
            bad++;
        if (bench)
            printf("profile %u, %s: %.2f x real time\n", prof,
                   th ? "thread" : "one core", (double)n / fs / t0);
        p->ops->destroy(p);
    }
    unsigned ok = 0;
    for (unsigned i = 0; i < lg[0].n; i++)
        ok += lg[0].r[i].m.crc_ok;
    if (lg[0].n != lg[1].n)
        bad++;
    for (unsigned i = 0; !bad && i < lg[0].n; i++) {
        const struct rec *a = &lg[0].r[i], *b = &lg[1].r[i];
        if (a->sum != b->sum || a->len != b->len ||
            a->m.crc_ok != b->m.crc_ok || a->m.start != b->m.start ||
            a->m.end != b->m.end || a->m.burst != b->m.burst ||
            !near(a->m.snr_db, b->m.snr_db) ||
            !near(a->m.cfo_hz, b->m.cfo_hz) || !near(a->m.ber, b->m.ber))
            bad++;
    }
    if (!bench)
        printf("profile %u: %u bursts, %u decoded, %s\n", prof, lg[0].n, ok,
               bad ? "DIFFERENT" : "the same with the thread");
    /* destroy() with bursts still in the decoder */
    c.rx_user = &lg[1];
    fart_phy_t *p = fart_phy_create(&c);
    if (!p || fd_rxthread_start(p) != 0)
        return 1;
    p->ops->receive(p, iq, 3 * step, 0);
    p->ops->destroy(p);
    tx->ops->destroy(tx);
    free(iq);
    free(t);
    return bad || ok < NB / 2;
}

int main(int argc, char **argv)
{
    int bad = 0, bench = argc > 1 && !strcmp(argv[1], "bench");
    for (unsigned id = 1; id <= fart_phy_profile_count(); id++) {
        const struct fart_phy_profile *pr = fart_phy_profile_get(id);
        if (pr && pr->framing == FART_PHY_FRAMING_LINEAR &&
            pr->sample_rate > 125000)
            bad += run(id, bench);
    }
    return bad != 0;
}
