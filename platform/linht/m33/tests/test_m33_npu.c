/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The shared region of the M33 and its table of NPU networks: the parts of
 * the region lie inside it without overlap, a .layout of vela_extract is
 * read as the loader needs it, networks placed by the loader and written
 * into a simulated region pass the check of the firmware with the
 * addresses that the firmware gives the driver, and the check refuses
 * every kind of bad table. The loader of fartd reads a folder of
 * networks named ID-NAME into the table, sorted by id, and empties the
 * table for a missing folder, a folder without networks and every kind of
 * bad folder.
 *
 * The networks are three examples: ident_t128 (the identity of
 * 128 I/Q pairs of 16 bit, the NPU hello world), tcn32_t128 and
 * tcn128x8_t1024, with the sizes and layouts that Vela 3.12.0 gave them,
 * and a command stream that is only its first words.
 */
#define _GNU_SOURCE
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "m33_npu.h"
#include "m33_shm.h"

static int failures;

#define CHECK(c)                                                                \
    do {                                                                        \
        if (!(c)) {                                                             \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c);             \
            failures++;                                                         \
        }                                                                       \
    } while (0)

/* the .layout files of vela_extract for the three example networks */
static const char *const layout_ident =
    "arena 1024\ncms 372\nflash 128\nscratch 0 1024\nscratch_fast 0 80\n"
    "input 0 512\noutput 512 512\n";
static const char *const layout_tcn32 =
    "arena 19104\ncms 772\nflash 14000\nscratch 0 1536\nscratch_fast 0 19104\n"
    "input 0 1024\noutput 1024 512\ninput_type int16\ninput_quant 0.000244140625 0\n"
    "output_type int8\noutput_quant 0.0625 -3\n";
static const char *const layout_tcn128 =
    "arena 346064\ncms 1180\nflash 601008\nscratch 0 139264\nscratch_fast 0 346064\n"
    "input 0 8192\noutput 8192 4096\n";

/* the parts of the region: none overlaps another, all inside */
static void region_layout(void)
{
    const struct {
        uint32_t off, size;
    } part[] = {
        { LINHT_M33_STATUS_OFF, sizeof(struct linht_m33_status) },
        { LINHT_M33_CTRL_OFF, sizeof(struct linht_m33_ctrl) },
        { LINHT_M33_CRASH_OFF, sizeof(struct linht_m33_crash) },
        { LINHT_M33_NPU_TABLE_OFF, sizeof(struct linht_m33_npu_table) },
        { LINHT_M33_NPU_OFF, LINHT_M33_NPU_SIZE },
        { LINHT_M33_UP_OFF, LINHT_M33_UP_SIZE },
        { LINHT_M33_EV_OFF, LINHT_M33_EV_SIZE },
        { LINHT_M33_DN_OFF, LINHT_M33_DN_SIZE },
        { LINHT_M33_TX_OFF, LINHT_M33_TX_FRAMES * 8u },
        { LINHT_M33_REPLAY_OFF, LINHT_M33_REPLAY_FRAMES * 8u },
    };
    const unsigned n = sizeof(part) / sizeof(part[0]);
    for (unsigned i = 0; i < n; i++) {
        CHECK(part[i].off % 4096u == 0u);
        CHECK(part[i].off + part[i].size <= LINHT_M33_SHM_SIZE);
        for (unsigned j = 0; j < i; j++)
            CHECK(part[i].off >= part[j].off + part[j].size ||
                  part[j].off >= part[i].off + part[i].size);
    }
    CHECK((LINHT_M33_SHM_BASE + LINHT_M33_NPU_OFF) % LINHT_M33_NPU_ALIGN == 0u);
}

static void fake_cms(uint8_t *p, uint32_t size, uint32_t tag)
{
    const uint32_t w[4] = { LINHT_M33_NPU_COP1, 0x10000001u, tag, 0x00000005u };
    memset(p, 0x5a, size);
    memcpy(p, w, size < sizeof(w) ? size : sizeof(w));
}

static void parse(void)
{
    struct linht_m33_npu_desc d;
    int line;
    memset(&d, 0, sizeof(d));
    CHECK(linht_m33_npu_parse_layout(layout_ident, &d, &line) == 0);
    CHECK(d.arena_size == 1024u && d.fast_size == 80u);
    CHECK(d.in.off == 0u && d.in.size == 512u && d.out.off == 512u && d.out.size == 512u);
    CHECK(d.in.type == LINHT_M33_NPU_INT8 && d.in.scale == 1.0f && d.in.zero == 0);

    /* region 1 is the scratch, not the "arena" with the fast scratch */
    CHECK(linht_m33_npu_parse_layout(layout_tcn128, &d, &line) == 0);
    CHECK(d.arena_size == 139264u && d.fast_size == 346064u);

    CHECK(linht_m33_npu_parse_layout(layout_tcn32, &d, &line) == 0);
    CHECK(d.arena_size == 1536u && d.fast_size == 19104u);
    CHECK(d.in.type == LINHT_M33_NPU_INT16 && d.in.scale == 0.000244140625f && d.in.zero == 0);
    CHECK(d.out.type == LINHT_M33_NPU_INT8 && d.out.scale == 0.0625f && d.out.zero == -3);

    CHECK(linht_m33_npu_parse_layout("arena 1024\ninput 0 512\n", &d, &line) == -1);
    CHECK(linht_m33_npu_parse_layout("arena 1024\ninput 0 512\noutput 512 512\n"
                                     "input_type float\n", &d, &line) == -1 && line == 4);
    CHECK(linht_m33_npu_parse_layout("arena 1024\ninput 0 512\ninput 0 512\n"
                                     "output 512 512\n", &d, &line) == -1);
    CHECK(linht_m33_npu_parse_layout("arena 1024\ninput 0 512\noutput 512 512\n"
                                     "output_quant 0 0\n", &d, &line) == -1);
}

/* three networks placed, written into a simulated region and checked as
 * the firmware checks them */
static void place_write_check(void)
{
    static const char *const layouts[3] = { layout_ident, layout_tcn32, layout_tcn128 };
    static const uint32_t cms_size[3] = { 372u, 772u, 1180u }, flash_size[3] = { 128u, 14000u,
                                                                                  601008u };
    struct linht_m33_npu_desc d[3];
    uint8_t *blob[6];
    for (unsigned k = 0; k < 3; k++) {
        int line;
        memset(&d[k], 0, sizeof(d[k]));
        CHECK(linht_m33_npu_parse_layout(layouts[k], &d[k], &line) == 0);
        d[k].id = 10u + k;
        snprintf(d[k].name, sizeof(d[k].name), "net%u", k);
        blob[2 * k] = malloc(cms_size[k]);
        blob[2 * k + 1] = malloc(flash_size[k]);
        fake_cms(blob[2 * k], cms_size[k], k);
        for (uint32_t i = 0; i < flash_size[k]; i++)
            blob[2 * k + 1][i] = (uint8_t)(i * 13u + k);
        d[k].cms = blob[2 * k];
        d[k].cms_size = cms_size[k];
        d[k].flash = blob[2 * k + 1];
        d[k].flash_size = flash_size[k];
    }
    struct linht_m33_npu_table t;
    CHECK(linht_m33_npu_place(&t, d, 3) == 0);
    CHECK(t.count == 3u && t.fast_size >= 346064u && t.used <= LINHT_M33_NPU_SIZE);

    uint32_t *shm = calloc(1, LINHT_M33_SHM_SIZE);
    memset(shm, 0xa5, LINHT_M33_SHM_SIZE);
    linht_m33_npu_write(shm, &t, d);
    const struct linht_m33_npu_table *w =
        (const struct linht_m33_npu_table *)(shm + LINHT_M33_NPU_TABLE_OFF / 4u);
    uint32_t *area = shm + LINHT_M33_NPU_OFF / 4u;
    int bad;
    CHECK(memcmp(w, &t, sizeof(t)) == 0);
    CHECK(linht_m33_npu_check(w, area, &bad) == LINHT_M33_NPU_OK && bad == -1);
    for (unsigned k = 0; k < 3; k++) {
        const struct linht_m33_npu_net *n = &w->net[k];
        CHECK(memcmp((const uint8_t *)area + n->cms_off, blob[2 * k], cms_size[k]) == 0);
        CHECK(memcmp((const uint8_t *)area + n->flash_off, blob[2 * k + 1], flash_size[k]) == 0);
        const uint8_t *arena = (const uint8_t *)area + n->arena_off;
        int zero = 1;
        for (uint32_t i = 0; i < n->arena_size; i++)
            zero &= arena[i] == 0u;
        CHECK(zero);
        CHECK(!strcmp(n->name, d[k].name));

        /* what the firmware gives the driver */
        CHECK(linht_m33_npu_find(w, 10u + k) == (int)k);
        uint64_t base[3];
        uint32_t cms, in, out;
        linht_m33_npu_addr(w, k, base, &cms, &in, &out);
        const uint32_t a = LINHT_M33_SHM_BASE + LINHT_M33_NPU_OFF;
        CHECK(base[0] == a + n->flash_off && base[1] == a + n->arena_off &&
              base[2] == a + w->fast_off);
        CHECK(cms % 16u == 0u && base[0] % 16u == 0u && base[1] % 16u == 0u &&
              base[2] % 16u == 0u);
        CHECK(in == base[1] + d[k].in.off && out == base[1] + d[k].out.off);
        CHECK(base[2] + w->fast_size <= LINHT_M33_SHM_BASE + LINHT_M33_NPU_OFF +
                                            LINHT_M33_NPU_SIZE);
    }
    CHECK(linht_m33_npu_find(w, 9u) == -1 && linht_m33_npu_find(w, 0u) == -1);

    /* a command stream that is not one */
    area[w->net[1].cms_off / 4u] ^= 1u;
    CHECK(linht_m33_npu_check(w, area, &bad) == LINHT_M33_NPU_E_CMS && bad == 1);
    CHECK(linht_m33_npu_check(w, NULL, &bad) == LINHT_M33_NPU_OK);

    /* too large for the area */
    d[2].flash_size = LINHT_M33_NPU_SIZE;
    CHECK(linht_m33_npu_place(&t, d, 3) == -1);
    CHECK(linht_m33_npu_place(&t, d, LINHT_M33_NPU_NETS + 1u) == -1);
    CHECK(linht_m33_npu_place(&t, d, 0) == 0 && t.count == 0u);
    CHECK(linht_m33_npu_check(&t, NULL, &bad) == LINHT_M33_NPU_OK);

    free(shm);
    for (unsigned k = 0; k < 6; k++)
        free(blob[k]);
}

/* the check against each kind of bad table */
static void refuse(void)
{
    struct linht_m33_npu_desc d[2];
    struct linht_m33_npu_table g, t;
    int line, bad;
    for (unsigned k = 0; k < 2; k++) {
        memset(&d[k], 0, sizeof(d[k]));
        CHECK(linht_m33_npu_parse_layout(layout_ident, &d[k], &line) == 0);
        d[k].id = k + 1u;
        d[k].cms_size = 372u;
        d[k].flash_size = 128u;
    }
    CHECK(linht_m33_npu_place(&g, d, 2) == 0);
    CHECK(linht_m33_npu_check(&g, NULL, &bad) == LINHT_M33_NPU_OK);

#define BAD(change, err, at)                                                    \
    do {                                                                        \
        t = g;                                                                  \
        change;                                                                 \
        CHECK(linht_m33_npu_check(&t, NULL, &bad) == (err) && bad == (at));     \
    } while (0)
    BAD(t.magic = 0, LINHT_M33_NPU_E_MAGIC, -1);
    BAD(t.version = LINHT_M33_VERSION - 1u, LINHT_M33_NPU_E_VERSION, -1);
    BAD(t.count = LINHT_M33_NPU_NETS + 1u, LINHT_M33_NPU_E_COUNT, -1);
    BAD(t.fast_off += 4u, LINHT_M33_NPU_E_ALIGN, -1);
    BAD(t.fast_size = LINHT_M33_NPU_SIZE, LINHT_M33_NPU_E_RANGE, -1);
    BAD(t.net[1].id = 0, LINHT_M33_NPU_E_ID, 1);
    BAD(t.net[1].id = t.net[0].id, LINHT_M33_NPU_E_ID, 1);
    BAD(t.net[0].cms_off += 4u, LINHT_M33_NPU_E_ALIGN, 0);
    BAD(t.net[1].flash_off += 8u, LINHT_M33_NPU_E_ALIGN, 1);
    BAD(t.net[1].arena_off = 0xfffffff0u, LINHT_M33_NPU_E_RANGE, 1);
    BAD(t.net[1].arena_size = 0xffffff00u, LINHT_M33_NPU_E_RANGE, 1);
    BAD(t.net[0].cms_size = 370u, LINHT_M33_NPU_E_CMS, 0);
    BAD(t.net[0].out.off = 768u, LINHT_M33_NPU_E_TENSOR, 0);
    BAD(t.net[0].in.size = 0u, LINHT_M33_NPU_E_TENSOR, 0);
    BAD(t.net[1].out.type = 0u, LINHT_M33_NPU_E_TENSOR, 1);
    BAD(t.net[1].fast_size = t.fast_size + 1u, LINHT_M33_NPU_E_FAST, 1);
    /* the NPU would write its arena over the weights of the other network */
    BAD(t.net[1].arena_off = t.net[0].flash_off, LINHT_M33_NPU_E_OVERLAP, 1);
    BAD(t.fast_off = t.net[1].cms_off, LINHT_M33_NPU_E_OVERLAP, 0);
#undef BAD
    for (int e = LINHT_M33_NPU_OK; e <= LINHT_M33_NPU_E_CMS; e++)
        CHECK(strcmp(linht_m33_npu_strerror(e), "unknown") != 0);
}

static void put_file(const char *dir, const char *name, const void *data, size_t n)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "wb");
    CHECK(f && fwrite(data, 1, n, f) == n);
    if (f)
        fclose(f);
}

/* the three files of network IDNAME, with a command stream of cms bytes */
static void put_net(const char *dir, const char *idname, const char *layout, uint32_t cms,
                    uint32_t flash)
{
    char name[128];
    uint8_t *b = malloc(cms > flash ? cms : flash);
    fake_cms(b, cms, cms);
    snprintf(name, sizeof(name), "%s.cms", idname);
    put_file(dir, name, b, cms);
    for (uint32_t i = 0; i < flash; i++)
        b[i] = (uint8_t)(i * 7u + cms);
    snprintf(name, sizeof(name), "%s.flash", idname);
    put_file(dir, name, b, flash);
    snprintf(name, sizeof(name), "%s.layout", idname);
    put_file(dir, name, layout, strlen(layout));
    free(b);
}

static void rm_net(const char *dir, const char *idname)
{
    static const char *const ext[3] = { "cms", "flash", "layout" };
    char path[512];
    for (unsigned i = 0; i < 3; i++) {
        snprintf(path, sizeof(path), "%s/%s.%s", dir, idname, ext[i]);
        unlink(path);
    }
}

/* the table in the region passes the check with count networks */
static int table_has(const uint32_t *shm, uint32_t count)
{
    const struct linht_m33_npu_table *w =
        (const struct linht_m33_npu_table *)(shm + LINHT_M33_NPU_TABLE_OFF / 4u);
    int bad;
    return w->magic == LINHT_M33_NPU_MAGIC && w->count == count &&
           linht_m33_npu_check(w, shm + LINHT_M33_NPU_OFF / 4u, &bad) == LINHT_M33_NPU_OK;
}

/* the loader of fartd over a folder */
static void load_dir(void)
{
    char dir[] = "/tmp/test_m33_npu.XXXXXX", sub[600], path[600], err[256];
    struct linht_m33_npu_table t;
    uint32_t *shm = calloc(1, LINHT_M33_SHM_SIZE);
    const struct linht_m33_npu_table *w =
        (const struct linht_m33_npu_table *)(shm + LINHT_M33_NPU_TABLE_OFF / 4u);
    if (!mkdtemp(dir)) {
        CHECK(0);
        free(shm);
        return;
    }
    snprintf(sub, sizeof(sub), "%s/none", dir);

    /* nothing to load: an empty table and no error */
    memset(shm, 0xa5, LINHT_M33_SHM_SIZE);
    CHECK(linht_m33_npu_load_dir(shm, &t, NULL, err, sizeof(err)) == 0 && table_has(shm, 0));
    memset(shm, 0xa5, LINHT_M33_SHM_SIZE);
    CHECK(linht_m33_npu_load_dir(shm, &t, "", err, sizeof(err)) == 0 && table_has(shm, 0));
    memset(shm, 0xa5, LINHT_M33_SHM_SIZE);
    CHECK(linht_m33_npu_load_dir(shm, &t, sub, err, sizeof(err)) == 0 && table_has(shm, 0));
    put_file(dir, "README", "x", 1);
    memset(shm, 0xa5, LINHT_M33_SHM_SIZE);
    CHECK(linht_m33_npu_load_dir(shm, &t, dir, err, sizeof(err)) == 0 && table_has(shm, 0));

    /* two networks, read in any order, listed by id */
    put_net(dir, "12-tcn32_t128", layout_tcn32, 772u, 14000u);
    put_net(dir, "3-ident_t128", layout_ident, 372u, 128u);
    memset(shm, 0xa5, LINHT_M33_SHM_SIZE);
    CHECK(linht_m33_npu_load_dir(shm, &t, dir, err, sizeof(err)) == 2 && table_has(shm, 2));
    CHECK(w->net[0].id == 3u && !strcmp(w->net[0].name, "ident_t128") &&
          w->net[1].id == 12u && !strcmp(w->net[1].name, "tcn32_t128"));
    CHECK(w->net[0].arena_size == 1024u && w->net[1].arena_size == 1536u &&
          w->net[1].in.type == LINHT_M33_NPU_INT16 && w->net[1].out.zero == -3);
    const uint8_t *area = (const uint8_t *)(shm + LINHT_M33_NPU_OFF / 4u);
    CHECK(w->net[1].cms_size == 772u && w->net[1].flash_size == 14000u);
    CHECK(area[w->net[1].flash_off + 100u] == (uint8_t)(100u * 7u + 772u));
    CHECK(memcmp(&t, w, sizeof(t)) == 0);

    /* every kind of bad folder: -1, the reason and an empty table */
#define REFUSED(what)                                                           \
    do {                                                                        \
        memset(shm, 0xa5, LINHT_M33_SHM_SIZE);                                  \
        err[0] = '\0';                                                          \
        CHECK(linht_m33_npu_load_dir(shm, &t, dir, err, sizeof(err)) == -1 &&   \
              strstr(err, what) && table_has(shm, 0));                          \
        if (!strstr(err, what))                                                 \
            fprintf(stderr, "  err: %s\n", err);                                \
    } while (0)
    snprintf(path, sizeof(path), "%s/3-ident_t128.flash", dir);
    unlink(path);
    REFUSED("3-ident_t128.flash");
    put_net(dir, "3-ident_t128", "arena 1024\ninput 0 512\n", 372u, 128u);
    REFUSED("bad layout");
    put_net(dir, "3-ident_t128", layout_ident, 6u, 128u);
    REFUSED("command stream");
    put_net(dir, "3-ident_t128", layout_ident, 372u, 128u);
    put_net(dir, "3-copy", layout_ident, 372u, 128u);
    REFUSED("id 0 or twice");
    rm_net(dir, "3-copy");
    put_net(dir, "ident", layout_ident, 372u, 128u);
    REFUSED("ID-NAME");
    rm_net(dir, "ident");
    put_net(dir, "0-zero", layout_ident, 372u, 128u);
    REFUSED("ID-NAME");
    rm_net(dir, "0-zero");
    put_net(dir, "4-a_name_longer_than_23_chars", layout_ident, 372u, 128u);
    REFUSED("ID-NAME");
    rm_net(dir, "4-a_name_longer_than_23_chars");
    put_net(dir, "5-big", layout_ident, 372u, LINHT_M33_NPU_SIZE - 1024u);
    REFUSED("do not fit");
    rm_net(dir, "5-big");
    for (unsigned k = 0; k < LINHT_M33_NPU_NETS; k++) {
        char idname[32];
        snprintf(idname, sizeof(idname), "%u-n", 100u + k);
        put_net(dir, idname, layout_ident, 372u, 128u);
    }
    REFUSED("more than");
    for (unsigned k = 0; k < LINHT_M33_NPU_NETS; k++) {
        char idname[32];
        snprintf(idname, sizeof(idname), "%u-n", 100u + k);
        rm_net(dir, idname);
    }
#undef REFUSED

    /* and good again */
    CHECK(linht_m33_npu_load_dir(shm, &t, dir, err, sizeof(err)) == 2 && table_has(shm, 2));

    rm_net(dir, "3-ident_t128");
    rm_net(dir, "12-tcn32_t128");
    snprintf(path, sizeof(path), "%s/README", dir);
    unlink(path);
    CHECK(rmdir(dir) == 0);
    free(shm);
}

int main(void)
{
    region_layout();
    parse();
    place_write_check();
    refuse();
    load_dir();
    if (failures) {
        fprintf(stderr, "%d failures\n", failures);
        return 1;
    }
    printf("m33_npu: ok\n");
    return 0;
}
