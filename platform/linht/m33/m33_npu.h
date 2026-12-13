/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The table of NPU networks in the shared region of the M33 (m33_shm.h):
 * its check, which the firmware and the A55 share, and on the A55 the
 * loader, which places the parts of the networks in the NPU area and
 * writes them with the table.
 *
 * A network comes from Vela as the three files of vela_extract: PREFIX.cms
 * (the payload of the ethos-u operator, "COP1" and the command stream),
 * PREFIX.flash (the weights, region 0) and PREFIX.layout (text lines
 * "arena N", "scratch_fast OFF N", "input OFF N", "output OFF N", and
 * optionally "input_type int8|uint8|int16", "input_quant SCALE ZERO" and
 * the same for the output; without them a tensor is int8 with scale 1 and
 * zero 0).
 */
#ifndef LINHT_M33_NPU_H
#define LINHT_M33_NPU_H

#include <stddef.h>
#include <stdint.h>

#include "m33_shm.h"

/* results of linht_m33_npu_check() */
enum linht_m33_npu_err {
    LINHT_M33_NPU_OK = 0,
    LINHT_M33_NPU_E_MAGIC,    /* no table */
    LINHT_M33_NPU_E_VERSION,  /* a table of another layout version */
    LINHT_M33_NPU_E_COUNT,    /* more than LINHT_M33_NPU_NETS networks */
    LINHT_M33_NPU_E_ID,       /* id 0 or twice */
    LINHT_M33_NPU_E_ALIGN,    /* an offset not a multiple of LINHT_M33_NPU_ALIGN */
    LINHT_M33_NPU_E_RANGE,    /* a part outside the NPU area */
    LINHT_M33_NPU_E_OVERLAP,  /* an arena or the fast scratch on a command stream or weights */
    LINHT_M33_NPU_E_TENSOR,   /* input or output outside the arena, or of no known type */
    LINHT_M33_NPU_E_FAST,     /* the network needs more fast scratch than the table has */
    LINHT_M33_NPU_E_CMS,      /* the command stream is not "COP1..." */
};

const char *linht_m33_npu_strerror(int err);

/*
 * The table t against an NPU area of LINHT_M33_NPU_SIZE bytes; area, when
 * not NULL, is that area, for the first word of each command stream.
 * Returns LINHT_M33_NPU_OK or the error, and in *bad the index of the
 * network at fault (-1 for the head of the table).
 */
int linht_m33_npu_check(const struct linht_m33_npu_table *t, const volatile uint32_t *area,
                        int *bad);

/* The index of the network id in a checked table, or -1 */
int linht_m33_npu_find(const struct linht_m33_npu_table *t, uint32_t id);

/*
 * The addresses of network k of a checked table as the M33 and the NPU
 * see them (the same map for the DDR): base[0] to base[2] are regions 0
 * to 2 for the driver, *cms the payload of the operator, *in and *out the
 * input and the output in the arena.
 */
void linht_m33_npu_addr(const struct linht_m33_npu_table *t, unsigned k, uint64_t base[3],
                        uint32_t *cms, uint32_t *in, uint32_t *out);

#ifndef LINHT_M33_FIRMWARE
/* One network for the loader (A55) */
struct linht_m33_npu_desc {
    uint32_t id;
    char name[24];
    const void *cms;          /* the payload of the ethos-u operator */
    uint32_t cms_size;
    const void *flash;        /* the weights, region 0 */
    uint32_t flash_size;
    uint32_t arena_size;      /* region 1 */
    uint32_t fast_size;       /* region 2 */
    struct linht_m33_npu_tensor in, out;
};

/*
 * The sizes and tensors of a .layout text of vela_extract into d (id,
 * name and the blobs are left as they are). Returns 0, or -1 with the
 * line at fault in *line.
 */
int linht_m33_npu_parse_layout(const char *text, struct linht_m33_npu_desc *d, int *line);

/*
 * A table for the n networks of d: each gets its command stream, its
 * weights and its arena in this order, aligned, and all share one fast
 * scratch of the largest size behind them. Returns 0, or -1 when they do
 * not fit into the NPU area or n is too large. The table passes
 * linht_m33_npu_check() when the descriptions are sound.
 */
int linht_m33_npu_place(struct linht_m33_npu_table *t, const struct linht_m33_npu_desc *d,
                        unsigned n);

/*
 * The command streams and weights of d and the table t (from
 * linht_m33_npu_place()) into the shared region mapped at shm, with
 * aligned 32 bit stores, as the mapping of the region needs; the count
 * of the table last. The arenas are cleared.
 */
void linht_m33_npu_write(volatile uint32_t *shm, const struct linht_m33_npu_table *t,
                         const struct linht_m33_npu_desc *d);

/*
 * Network id named name from the files PREFIX.cms, PREFIX.flash and
 * PREFIX.layout into d, the blobs in memory of malloc(). Returns 0, or -1
 * with a message in err.
 */
int linht_m33_npu_read(struct linht_m33_npu_desc *d, uint32_t id, const char *name,
                       const char *prefix, char *err, size_t errlen);

/* The blobs of the n networks of linht_m33_npu_read() */
void linht_m33_npu_release(struct linht_m33_npu_desc *d, unsigned n);

/*
 * linht_m33_npu_place(), linht_m33_npu_check() and linht_m33_npu_write()
 * of the n networks of d into the shared region at shm, with the table
 * in *t. n = 0 writes an empty table, which tells the firmware to leave
 * the NPU alone. Returns 0, or -1 with a message in err and nothing
 * written.
 */
int linht_m33_npu_load(volatile uint32_t *shm, struct linht_m33_npu_table *t,
                       const struct linht_m33_npu_desc *d, unsigned n, char *err,
                       size_t errlen);

/*
 * The networks of the folder dir into the shared region at shm, as fartd
 * loads them before the M33 starts its run. Each network is the three
 * files ID-NAME.cms, ID-NAME.flash and ID-NAME.layout of vela_extract,
 * with the id in decimal (1 or more) and NAME the name in the table (up
 * to 23 characters); the table lists them by id. Other files are ignored.
 * Returns the number of networks: 0 with an empty table when dir is NULL
 * or empty, does not exist or has no network. On an error (a part
 * missing, a bad layout, an id twice, too many or too large networks)
 * -1 with a message in err and an empty table.
 */
int linht_m33_npu_load_dir(volatile uint32_t *shm, struct linht_m33_npu_table *t,
                           const char *dir, char *err, size_t errlen);
#endif

#endif /* LINHT_M33_NPU_H */
