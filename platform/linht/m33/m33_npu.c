/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The table of NPU networks of the shared region, see m33_npu.h. */
#include "m33_npu.h"

#ifndef LINHT_M33_FIRMWARE
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#endif

#define ALIGNED(x) (((x) % LINHT_M33_NPU_ALIGN) == 0u)

const char *linht_m33_npu_strerror(int err)
{
    switch (err) {
    case LINHT_M33_NPU_OK: return "ok";
    case LINHT_M33_NPU_E_MAGIC: return "no table";
    case LINHT_M33_NPU_E_VERSION: return "table of another version";
    case LINHT_M33_NPU_E_COUNT: return "too many networks";
    case LINHT_M33_NPU_E_ID: return "id 0 or twice";
    case LINHT_M33_NPU_E_ALIGN: return "offset not aligned";
    case LINHT_M33_NPU_E_RANGE: return "part outside the NPU area";
    case LINHT_M33_NPU_E_OVERLAP: return "arena on a command stream or weights";
    case LINHT_M33_NPU_E_TENSOR: return "input or output outside the arena";
    case LINHT_M33_NPU_E_FAST: return "fast scratch too small";
    case LINHT_M33_NPU_E_CMS: return "command stream without COP1";
    }
    return "unknown";
}

/* [off, off + size) inside the area, without overflow */
static int inside(uint32_t off, uint32_t size)
{
    return off <= LINHT_M33_NPU_SIZE && size <= LINHT_M33_NPU_SIZE - off;
}

static int overlap(uint32_t a, uint32_t an, uint32_t b, uint32_t bn)
{
    return an != 0u && bn != 0u && a < b + bn && b < a + an;
}

static int tensor_ok(const struct linht_m33_npu_tensor *x, uint32_t arena)
{
    return x->size != 0u && x->off <= arena && x->size <= arena - x->off &&
           x->type >= LINHT_M33_NPU_INT8 && x->type <= LINHT_M33_NPU_INT16;
}

/* the read-only parts of net j against the parts that the NPU writes:
 * the arena of net i and the fast scratch of the table */
static int writes_on(const struct linht_m33_npu_table *t, const struct linht_m33_npu_net *i,
                     const struct linht_m33_npu_net *j)
{
    return overlap(i->arena_off, i->arena_size, j->cms_off, j->cms_size) ||
           overlap(i->arena_off, i->arena_size, j->flash_off, j->flash_size) ||
           overlap(t->fast_off, t->fast_size, j->cms_off, j->cms_size) ||
           overlap(t->fast_off, t->fast_size, j->flash_off, j->flash_size);
}

int linht_m33_npu_check(const struct linht_m33_npu_table *t, const volatile uint32_t *area,
                        int *bad)
{
    *bad = -1;
    if (t->magic != LINHT_M33_NPU_MAGIC)
        return LINHT_M33_NPU_E_MAGIC;
    if (t->version != LINHT_M33_VERSION)
        return LINHT_M33_NPU_E_VERSION;
    if (t->count > LINHT_M33_NPU_NETS)
        return LINHT_M33_NPU_E_COUNT;
    if (!ALIGNED(t->fast_off))
        return LINHT_M33_NPU_E_ALIGN;
    if (!inside(t->fast_off, t->fast_size))
        return LINHT_M33_NPU_E_RANGE;
    for (uint32_t k = 0; k < t->count; k++) {
        const struct linht_m33_npu_net *n = &t->net[k];
        *bad = (int)k;
        if (n->id == 0u)
            return LINHT_M33_NPU_E_ID;
        for (uint32_t m = 0; m < k; m++)
            if (t->net[m].id == n->id)
                return LINHT_M33_NPU_E_ID;
        if (!ALIGNED(n->cms_off) || !ALIGNED(n->flash_off) || !ALIGNED(n->arena_off))
            return LINHT_M33_NPU_E_ALIGN;
        if (!inside(n->cms_off, n->cms_size) || !inside(n->flash_off, n->flash_size) ||
            !inside(n->arena_off, n->arena_size))
            return LINHT_M33_NPU_E_RANGE;
        if (n->cms_size < 8u || n->cms_size % 4u != 0u)
            return LINHT_M33_NPU_E_CMS;
        if (!tensor_ok(&n->in, n->arena_size) || !tensor_ok(&n->out, n->arena_size))
            return LINHT_M33_NPU_E_TENSOR;
        if (n->fast_size > t->fast_size)
            return LINHT_M33_NPU_E_FAST;
        if (area && area[n->cms_off / 4u] != LINHT_M33_NPU_COP1)
            return LINHT_M33_NPU_E_CMS;
    }
    for (uint32_t k = 0; k < t->count; k++) {
        *bad = (int)k;
        for (uint32_t m = 0; m < t->count; m++)
            if (writes_on(t, &t->net[k], &t->net[m]))
                return LINHT_M33_NPU_E_OVERLAP;
    }
    *bad = -1;
    return LINHT_M33_NPU_OK;
}

int linht_m33_npu_find(const struct linht_m33_npu_table *t, uint32_t id)
{
    for (uint32_t k = 0; k < t->count && k < LINHT_M33_NPU_NETS; k++)
        if (t->net[k].id == id)
            return (int)k;
    return -1;
}

void linht_m33_npu_addr(const struct linht_m33_npu_table *t, unsigned k, uint64_t base[3],
                        uint32_t *cms, uint32_t *in, uint32_t *out)
{
    const struct linht_m33_npu_net *n = &t->net[k];
    const uint32_t a = LINHT_M33_SHM_BASE + LINHT_M33_NPU_OFF;
    base[0] = a + n->flash_off;
    base[1] = a + n->arena_off;
    base[2] = a + t->fast_off;
    *cms = a + n->cms_off;
    *in = a + n->arena_off + n->in.off;
    *out = a + n->arena_off + n->out.off;
}

#ifndef LINHT_M33_FIRMWARE

static int parse_type(const char *s, uint32_t *type)
{
    if (strncmp(s, "int8", 4) == 0)
        *type = LINHT_M33_NPU_INT8;
    else if (strncmp(s, "uint8", 5) == 0)
        *type = LINHT_M33_NPU_UINT8;
    else if (strncmp(s, "int16", 5) == 0)
        *type = LINHT_M33_NPU_INT16;
    else
        return -1;
    return 0;
}

/* "OFF SIZE" */
static int parse_pair(const char *s, uint32_t *a, uint32_t *b)
{
    char *e;
    long x = strtol(s, &e, 10);
    long y = strtol(e, &e, 10);
    if (x < 0 || y < 0 || e == s)
        return -1;
    *a = (uint32_t)x;
    *b = (uint32_t)y;
    return 0;
}

/* "SCALE ZERO" */
static int parse_quant(const char *s, struct linht_m33_npu_tensor *x)
{
    char *e, *f;
    float scale = strtof(s, &e);
    long zero = strtol(e, &f, 10);
    if (e == s || f == e || !(scale > 0.0f))
        return -1;
    x->scale = scale;
    x->zero = (int32_t)zero;
    return 0;
}

int linht_m33_npu_parse_layout(const char *text, struct linht_m33_npu_desc *d, int *line)
{
    const struct linht_m33_npu_tensor plain = { 0, 0, LINHT_M33_NPU_INT8, 1.0f, 0 };
    int have_arena = 0, have_in = 0, have_out = 0;
    uint32_t dummy, scratch_off = 0, scratch = 0;
    d->in = plain;
    d->out = plain;
    d->fast_size = 0;
    *line = 0;
    for (const char *p = text; *p;) {
        const char *end = strchr(p, '\n');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        char l[128];
        ++*line;
        if (len >= sizeof(l))
            return -1;
        memcpy(l, p, len);
        l[len] = '\0';
        p += len + (end ? 1u : 0u);
        char *v = strchr(l, ' ');
        if (len == 0)
            continue;
        if (!v)
            return -1;
        *v++ = '\0';
        int r = 0;
        if (!strcmp(l, "arena")) {
            char *e;
            long x = strtol(v, &e, 10);
            r = x > 0 && e != v ? 0 : -1;
            d->arena_size = (uint32_t)x;
            have_arena = 1;
        } else if (!strcmp(l, "scratch_fast")) {
            r = parse_pair(v, &dummy, &d->fast_size);
        } else if (!strcmp(l, "scratch")) {
            r = parse_pair(v, &scratch_off, &scratch);
        } else if (!strcmp(l, "input")) {
            r = have_in++ ? -1 : parse_pair(v, &d->in.off, &d->in.size);
        } else if (!strcmp(l, "output")) {
            r = have_out++ ? -1 : parse_pair(v, &d->out.off, &d->out.size);
        } else if (!strcmp(l, "input_type")) {
            r = parse_type(v, &d->in.type);
        } else if (!strcmp(l, "output_type")) {
            r = parse_type(v, &d->out.type);
        } else if (!strcmp(l, "input_quant")) {
            r = parse_quant(v, &d->in);
        } else if (!strcmp(l, "output_quant")) {
            r = parse_quant(v, &d->out);
        }
        /* cms and flash are known from the files */
        if (r)
            return -1;
    }
    *line = 0;
    if (!have_arena || have_in != 1 || have_out != 1)
        return -1;
    /* "arena" of vela_extract is the end of every tensor with an offset,
     * the fast scratch included; region 1 needs only the end of the
     * scratch, which holds the input and the output */
    if (scratch && scratch_off + scratch >= d->in.off + d->in.size &&
        scratch_off + scratch >= d->out.off + d->out.size)
        d->arena_size = scratch_off + scratch;
    return 0;
}

static uint32_t up(uint32_t x)
{
    return (x + LINHT_M33_NPU_ALIGN - 1u) & ~(LINHT_M33_NPU_ALIGN - 1u);
}

int linht_m33_npu_place(struct linht_m33_npu_table *t, const struct linht_m33_npu_desc *d,
                        unsigned n)
{
    memset(t, 0, sizeof(*t));
    if (n > LINHT_M33_NPU_NETS)
        return -1;
    t->magic = LINHT_M33_NPU_MAGIC;
    t->version = LINHT_M33_VERSION;
    uint64_t at = 0;
    uint32_t fast = 0;
    for (unsigned k = 0; k < n; k++) {
        struct linht_m33_npu_net *x = &t->net[k];
        x->id = d[k].id;
        x->cms_off = (uint32_t)at;
        x->cms_size = d[k].cms_size;
        at = up((uint32_t)(at + d[k].cms_size));
        x->flash_off = (uint32_t)at;
        x->flash_size = d[k].flash_size;
        at = up((uint32_t)(at + d[k].flash_size));
        x->arena_off = (uint32_t)at;
        x->arena_size = d[k].arena_size;
        at = up((uint32_t)(at + d[k].arena_size));
        x->fast_size = d[k].fast_size;
        x->in = d[k].in;
        x->out = d[k].out;
        memcpy(x->name, d[k].name, sizeof(x->name) - 1u);
        if (d[k].fast_size > fast)
            fast = d[k].fast_size;
        if (at > LINHT_M33_NPU_SIZE)
            return -1;
    }
    t->fast_off = (uint32_t)at;
    t->fast_size = up(fast);
    at += t->fast_size;
    if (at > LINHT_M33_NPU_SIZE)
        return -1;
    t->used = (uint32_t)at;
    t->count = n;
    return 0;
}

static void put(volatile uint32_t *shm, uint32_t off, const void *src, uint32_t n)
{
    const uint8_t *s = src;
    for (uint32_t i = 0; i < n; i += 4u) {
        uint32_t w = 0;
        if (s)
            memcpy(&w, s + i, n - i < 4u ? n - i : 4u);
        shm[(off + i) / 4u] = w;
    }
}

void linht_m33_npu_write(volatile uint32_t *shm, const struct linht_m33_npu_table *t,
                         const struct linht_m33_npu_desc *d)
{
    const uint32_t a = LINHT_M33_NPU_OFF;
    /* no table while the parts change */
    shm[(LINHT_M33_NPU_TABLE_OFF + offsetof(struct linht_m33_npu_table, count)) / 4u] = 0u;
    __sync_synchronize();
    for (uint32_t k = 0; k < t->count; k++) {
        const struct linht_m33_npu_net *x = &t->net[k];
        put(shm, a + x->cms_off, d[k].cms, x->cms_size);
        put(shm, a + x->flash_off, d[k].flash, x->flash_size);
        put(shm, a + x->arena_off, NULL, x->arena_size);
    }
    put(shm, a + t->fast_off, NULL, t->fast_size);
    struct linht_m33_npu_table h = *t;
    h.count = 0;
    put(shm, LINHT_M33_NPU_TABLE_OFF, &h, sizeof(h));
    __sync_synchronize();
    shm[(LINHT_M33_NPU_TABLE_OFF + offsetof(struct linht_m33_npu_table, count)) / 4u] = t->count;
    __sync_synchronize();
}

static void errf(char *err, size_t errlen, const char *fmt, ...)
{
    va_list ap;
    if (!err || !errlen)
        return;
    va_start(ap, fmt);
    vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

/* a whole file with a 0 behind it, or NULL with errno */
static uint8_t *slurp(const char *path, uint32_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    uint8_t *b = NULL;
    long n = -1;
    if (fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) >= 0 && n <= LINHT_M33_NPU_SIZE &&
        fseek(f, 0, SEEK_SET) == 0 && (b = malloc((size_t)n + 1u)) != NULL &&
        fread(b, 1, (size_t)n, f) == (size_t)n) {
        b[n] = 0;
        *size = (uint32_t)n;
    } else {
        free(b);
        b = NULL;
        errno = n > LINHT_M33_NPU_SIZE ? EFBIG : errno ? errno : EIO;
    }
    fclose(f);
    return b;
}

int linht_m33_npu_read(struct linht_m33_npu_desc *d, uint32_t id, const char *name,
                       const char *prefix, char *err, size_t errlen)
{
    static const char *const ext[3] = { ".cms", ".flash", ".layout" };
    uint8_t *part[3] = { NULL, NULL, NULL };
    uint32_t size[3] = { 0, 0, 0 };
    char path[512];
    memset(d, 0, sizeof(*d));
    for (unsigned i = 0; i < 3; i++) {
        snprintf(path, sizeof(path), "%s%s", prefix, ext[i]);
        if (!(part[i] = slurp(path, &size[i]))) {
            errf(err, errlen, "%s: %s", path, strerror(errno));
            goto fail;
        }
    }
    int line;
    if (linht_m33_npu_parse_layout((const char *)part[2], d, &line) != 0) {
        errf(err, errlen, "%s: bad layout (line %d)", path, line);
        goto fail;
    }
    free(part[2]);
    d->id = id;
    snprintf(d->name, sizeof(d->name), "%s", name);
    d->cms = part[0];
    d->cms_size = size[0];
    d->flash = part[1];
    d->flash_size = size[1];
    return 0;
fail:
    for (unsigned i = 0; i < 3; i++)
        free(part[i]);
    memset(d, 0, sizeof(*d));
    return -1;
}

void linht_m33_npu_release(struct linht_m33_npu_desc *d, unsigned n)
{
    for (unsigned k = 0; k < n; k++) {
        free((void *)(uintptr_t)d[k].cms);
        free((void *)(uintptr_t)d[k].flash);
        d[k].cms = d[k].flash = NULL;
    }
}

int linht_m33_npu_load(volatile uint32_t *shm, struct linht_m33_npu_table *t,
                       const struct linht_m33_npu_desc *d, unsigned n, char *err,
                       size_t errlen)
{
    if (linht_m33_npu_place(t, d, n) != 0) {
        errf(err, errlen, n > LINHT_M33_NPU_NETS ? "more than %u networks" :
             "the networks do not fit into the NPU area of %u bytes",
             n > LINHT_M33_NPU_NETS ? LINHT_M33_NPU_NETS : LINHT_M33_NPU_SIZE);
        return -1;
    }
    int bad;
    int e = linht_m33_npu_check(t, NULL, &bad);
    for (unsigned k = 0; e == LINHT_M33_NPU_OK && k < n; k++) {
        uint32_t w = 0;
        memcpy(&w, d[k].cms, d[k].cms_size < 4u ? d[k].cms_size : 4u);
        if (w != LINHT_M33_NPU_COP1) {
            e = LINHT_M33_NPU_E_CMS;
            bad = (int)k;
        }
    }
    if (e) {
        errf(err, errlen, "network %u (%s): %s", bad >= 0 ? d[bad].id : 0u,
             bad >= 0 ? d[bad].name : "table", linht_m33_npu_strerror(e));
        return -1;
    }
    linht_m33_npu_write(shm, t, d);
    return 0;
}

static int by_id(const void *a, const void *b)
{
    const struct linht_m33_npu_desc *x = a, *y = b;
    return x->id < y->id ? -1 : x->id > y->id;
}

int linht_m33_npu_load_dir(volatile uint32_t *shm, struct linht_m33_npu_table *t,
                           const char *dir, char *err, size_t errlen)
{
    struct linht_m33_npu_desc d[LINHT_M33_NPU_NETS];
    unsigned n = 0;
    int rc = 0;
    DIR *dp = dir && dir[0] ? opendir(dir) : NULL;
    if (!dp && dir && dir[0] && errno != ENOENT) {
        errf(err, errlen, "%s: %s", dir, strerror(errno));
        rc = -1;
    }
    for (struct dirent *e; rc == 0 && dp && (e = readdir(dp)) != NULL;) {
        const size_t len = strlen(e->d_name);
        if (len < 7u || strcmp(e->d_name + len - 7u, ".layout") != 0)
            continue;
        char *dash;
        const unsigned long id = strtoul(e->d_name, &dash, 10);
        const size_t nlen = len - 7u - (size_t)(dash + 1 - e->d_name);
        if (e->d_name[0] < '0' || e->d_name[0] > '9' || *dash != '-' || id == 0u || id > UINT32_MAX ||
            dash + 1 >= e->d_name + len - 7u || nlen >= sizeof(d[0].name)) {
            errf(err, errlen, "%s/%s: not named ID-NAME.layout (NAME up to %zu characters)",
                 dir, e->d_name, sizeof(d[0].name) - 1u);
            rc = -1;
            break;
        }
        if (n == LINHT_M33_NPU_NETS) {
            errf(err, errlen, "%s: more than %u networks", dir, LINHT_M33_NPU_NETS);
            rc = -1;
            break;
        }
        char name[sizeof(d[0].name)], prefix[512];
        memcpy(name, dash + 1, nlen);
        name[nlen] = '\0';
        snprintf(prefix, sizeof(prefix), "%s/%.*s", dir, (int)(len - 7u), e->d_name);
        if (linht_m33_npu_read(&d[n], (uint32_t)id, name, prefix, err, errlen) != 0) {
            rc = -1;
            break;
        }
        n++;
    }
    if (dp)
        closedir(dp);
    if (rc == 0) {
        qsort(d, n, sizeof(d[0]), by_id);
        rc = linht_m33_npu_load(shm, t, d, n, err, errlen) == 0 ? (int)n : -1;
    }
    linht_m33_npu_release(d, n);
    if (rc < 0)
        (void)linht_m33_npu_load(shm, t, NULL, 0, NULL, 0);
    return rc;
}

#endif
