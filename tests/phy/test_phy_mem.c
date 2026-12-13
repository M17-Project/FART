/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Memory of a receiver instance: after fart_phy_create() the PHY
 * calls no malloc(), calloc() or realloc() while it receives bursts (good
 * and bad ones, with a gap in the stream), while its settings change
 * (carrier function, capture, equaliser, code) and while it
 * sends. destroy() frees all it took. The allocation functions of the
 * PHY library are wrapped at link time (-Wl,--wrap), so the count holds
 * the calls of the library and none of the C library itself.
 */
#include "phy_test_util.h"

void *__real_malloc(size_t n);
void *__real_calloc(size_t n, size_t m);
void *__real_realloc(void *p, size_t n);
void __real_free(void *p);

static long n_alloc, n_free;

void *__wrap_malloc(size_t n)
{
    void *p = __real_malloc(n);
    if (p)
        n_alloc++;
    return p;
}

void *__wrap_calloc(size_t n, size_t m)
{
    void *p = __real_calloc(n, m);
    if (p)
        n_alloc++;
    return p;
}

void *__wrap_realloc(void *p, size_t n)
{
    void *q = __real_realloc(p, n);
    if (q && !p)
        n_alloc++;
    else if (q)
        n_alloc += 1, n_free += 1;
    return q;
}

void __wrap_free(void *p)
{
    if (p)
        n_free++;
    __real_free(p);
}

static unsigned frames_ok;

static void cb(void *user, const uint8_t *f, size_t len,
               const struct fart_phy_rx_meta *m)
{
    (void)user;
    (void)f;
    (void)len;
    if (m->crc_ok)
        frames_ok++;
}

/* n bursts of len bytes at Es/N0 esn0 dB, in pieces of 1000 samples */
static void traffic(fart_phy_t *p, unsigned id, uint64_t *rs, unsigned n,
                    size_t len, double esn0, fart_sample_t *t)
{
    const struct fart_phy_profile *pr = fart_phy_profile_get(id);
    size_t cap = p->ops->airtime(p, len) + 3000;
    fart_cf32_t *x = __real_calloc(cap, sizeof(*x));
    uint8_t *fr = __real_malloc(len);
    double var = fart_phy_profile_symbol_energy(id) / pow(10.0, esn0 / 10.0);
    (void)pr;
    for (unsigned b = 0; b < n; b++) {
        rng_bytes(rs, fr, len);
        memset(x, 0, cap * sizeof(*x));
        long m = p->ops->modulate(p, fr, len, x + 1000, cap - 1000);
        CHECK(m > 0, "modulate");
        add_awgn(rs, x, cap, var);
        for (size_t o = 0; o < cap; o += 1000) {
            size_t k = cap - o < 1000 ? cap - o : 1000;
            p->ops->receive(p, x + o, k, *t + o);
        }
        *t += cap;
    }
    __real_free(x);
    __real_free(fr);
}

static void run(unsigned id)
{
    struct fart_phy_config c = { .profile = id, .rx_cb = cb };
    uint64_t rs = 1000 + id;
    fart_sample_t t = 5;
    long a0 = n_alloc, f0 = n_free;
    fart_phy_t *p = fart_phy_create(&c);
    CHECK(p != NULL, "profile %u: create", id);
    if (!p)
        return;
    long created = n_alloc;
    frames_ok = 0;
    traffic(p, id, &rs, 3, 200, 30, &t);
    traffic(p, id, &rs, 2, 60, -3, &t);           /* bad bursts */
    t += 777;                                     /* a gap */
    traffic(p, id, &rs, 1, 100, 30, &t);
    p->ops->rx_gap(p);
    fart_phy_set_carrier_cancel(p, true);
    fart_phy_set_capture(p, 3.0f);
    traffic(p, id, &rs, 2, 100, 30, &t);
    fart_phy_set_carrier_cancel(p, false);
    fart_phy_set_capture(p, 0.0f);
    if (id != 1) {
        CHECK(fart_phy_linear_set_equaliser(p, 15, 4) == 0, "equaliser");
    }
    fart_phy_set_code(p, FART_PHY_CODE_LDPC);
    traffic(p, id, &rs, 2, 150, 30, &t);
    (void)p->ops->rx_busy(p);
    struct fart_phy_stats st;
    fart_phy_get_stats(p, &st);
    CHECK(n_alloc == created, "profile %u: %ld allocations after the creation",
          id, n_alloc - created);
    CHECK(frames_ok >= 6, "profile %u: %u frames", id, frames_ok);
    p->ops->destroy(p);
    CHECK(n_alloc - a0 == n_free - f0, "profile %u: %ld allocations, %ld freed",
          id, n_alloc - a0, n_free - f0);
}

int main(void)
{
    for (unsigned id = 1; id <= fart_phy_profile_count(); id++)
        run(id);
    if (test_failures)
        fprintf(stderr, "%d failures\n", test_failures);
    else
        printf("phy_mem: ok\n");
    return test_failures ? 1 : 0;
}
