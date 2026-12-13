/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Memory of a front end object: one block that the caller gives. The
 * object is laid out twice with the same code, first without a block
 * (base NULL) to learn its size, then in the block. Every piece is
 * aligned to 16 bytes.
 */
#ifndef FART_FE_MEM_H
#define FART_FE_MEM_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

struct fe_mem {
    unsigned char *base;   /* NULL: only count */
    size_t size, used;
    int short_;            /* the block was too small */
};

static inline void fe_mem_start(struct fe_mem *m, void *base, size_t size)
{
    m->base = base;
    m->size = size;
    m->used = 0;
    m->short_ = 0;
}

/* n bytes, zeroed; NULL while counting or when the block is too small */
static inline void *fe_mem_take(struct fe_mem *m, size_t n)
{
    size_t o = (m->used + 15u) & ~(size_t)15u;
    m->used = o + n;
    if (!m->base)
        return NULL;
    if (m->used > m->size) {
        m->short_ = 1;
        return NULL;
    }
    memset(m->base + o, 0, n);
    return m->base + o;
}

/* Bytes taken so far, rounded up so that blocks can follow each other. */
static inline size_t fe_mem_size(const struct fe_mem *m)
{
    return (m->used + 15u) & ~(size_t)15u;
}

#endif
