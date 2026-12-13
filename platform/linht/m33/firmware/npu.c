/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The Ethos-U65 NPU of the i.MX 93, driven by the M33 itself with the
 * networks of the table in the shared region (m33_shm.h, m33_npu.h).
 *
 * The driver is the Ethos-U core driver of Arm, version 22.08
 * (Apache-2.0, fetched by fetch-sdk.sh), the version that NXP built the
 * ethosu_firmware of its BSP lf-6.6.52-2.2.0 from. The settings match
 * that firmware: base 0x4a900000, QCONFIG 2, REGIONCFG 0x555f (regions 0 and
 * 1 on AXI port M1, the others on M0), AXI limits with memory type 0xb,
 * secure and privileged off, interrupt ML_IRQn (178); see the Makefile.
 * Linux keeps the power domain of the NPU on (its driver ethosu stays
 * bound) and imx93-lpm owns the clock of the NPU (ml_root). The clock of
 * the register bus (ml_apb_root) is in no mode of imx93-lpm and stays at
 * 24 MHz after a boot, so npu_load() sets it to 133 MHz when nobody did.
 *
 * The NPU is touched only when the table has networks: npu_load() at the
 * start of a run or at the command "npu load" takes the table, checks it
 * and starts the driver the first time. A job is started with
 * npu_invoke() and runs while the caller goes on; its end comes by the
 * interrupt of the NPU at the lowest priority, so it never delays the TX
 * tick or the intake, and npu_poll() collects it. The invoke path is in
 * the code TCM, the start of the driver and the commands in the OCRAM.
 *
 * The driver allocates its device and its semaphores with malloc(); this
 * firmware has no heap, so the Makefile renames malloc() and free() of the
 * driver to npu_dev_alloc() and npu_dev_free() below, and the semaphores
 * are defined here.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "fsl_device_registers.h"
#include "ethosu_driver.h"

#include "fw.h"
#include "m33_npu.h"
#include "m33_shm.h"

#define ETHOSU_BASE       ((void *)0x4a900000u)
#define CCM_ROOT_MLAPB (*(volatile uint32_t *)(0x44450000u + 67u * 0x80u))
#define NPU_TIMEOUT_S  1u   /* a job that runs longer is reset */

/* a network of the table as the driver takes it */
struct npu_net {
    uint64_t base[3];        /* regions 0 to 2 */
    uint32_t id, cms, cms_size, in, out, out_size;
};

static struct npu_net nets[LINHT_M33_NPU_NETS] FART_TCM_BSS;
static struct ethosu_driver drv FART_TCM_BSS;
static uint32_t n_nets FART_TCM_BSS;
static bool ready FART_TCM_BSS;      /* the driver started */
static bool active FART_TCM_BSS;     /* a job of npu_invoke() not yet collected */
static uint32_t t_start FART_TCM_BSS;
static volatile uint32_t t_done FART_TCM_BSS;
static uint32_t jobs FART_TCM_BSS, errors FART_TCM_BSS, cyc_max FART_TCM_BSS;
static uint32_t cyc_last FART_TCM_BSS, cyc_invoke FART_TCM_BSS;

/* ---------------------------------------------- what the driver needs */

/* The one device of ethosu_dev_init() */
static uint32_t dev_mem[8] FART_TCM_BSS;
static bool dev_used FART_TCM_BSS;

void *npu_dev_alloc(size_t n);
void npu_dev_free(void *p);

FART_COLD void *npu_dev_alloc(size_t n)
{
    if (dev_used || n > sizeof(dev_mem))
        return NULL;
    dev_used = true;
    return dev_mem;
}

FART_COLD void npu_dev_free(void *p)
{
    if (p == dev_mem)
        dev_used = false;
}

struct sem {
    volatile uint32_t count;
};
static struct sem sems[2] FART_TCM_BSS;
static uint32_t sems_used FART_TCM_BSS;

FART_COLD void *ethosu_semaphore_create(void)
{
    if (sems_used >= sizeof(sems) / sizeof(sems[0]))
        return NULL;
    struct sem *s = &sems[sems_used++];
    s->count = 0;
    return s;
}

FART_COLD void ethosu_semaphore_destroy(void *sem)
{
    (void)sem;
}

/* ethosu_wait() takes it only after the interrupt gave it */
int ethosu_semaphore_take(void *sem)
{
    struct sem *s = sem;
    while (s->count == 0u)
        ;
    s->count = 0;
    return 0;
}

int ethosu_semaphore_give(void *sem)
{
    struct sem *s = sem;
    s->count = 1u;
    __SEV();
    return 0;
}

/* ML_IRQn (178), named after its slot in the startup file of the SDK */
void Reserved194_IRQHandler(void)
{
    t_done = DWT->CYCCNT;
    ethosu_irq_handler(&drv);
}

/* ---------------------------------------------- the table */

FART_COLD static int hw_start(char *out)
{
    if (((CCM_ROOT_MLAPB >> 8) & 3u) == 0u)
        CCM_ROOT_MLAPB = (2u << 8) | 2u; /* system PLL PFD1/2 divided by 3 */
    __DSB();
    if (ethosu_init(&drv, ETHOSU_BASE, NULL, 0, 0, 0) != 0)
        return fw_put_str(out, "the NPU driver did not start");
    NVIC_SetPriority(ML_IRQn, (1u << __NVIC_PRIO_BITS) - 1u);
    NVIC_ClearPendingIRQ(ML_IRQn);
    NVIC_EnableIRQ(ML_IRQn);
    ready = true;
    return 0;
}

FART_COLD int npu_load(char *out)
{
    const struct linht_m33_npu_table *t =
        (const struct linht_m33_npu_table *)(LINHT_M33_SHM_BASE + LINHT_M33_NPU_TABLE_OFF);
    const volatile uint32_t *area =
        (const volatile uint32_t *)(LINHT_M33_SHM_BASE + LINHT_M33_NPU_OFF);
    if (active)
        return fw_put_str(out, "a job of the NPU runs");
    n_nets = 0;
    if (t->magic != LINHT_M33_NPU_MAGIC)
        return 0; /* no table: the NPU stays as it is */
    int bad;
    int e = linht_m33_npu_check(t, area, &bad);
    if (e) {
        int n = fw_put_str(out, "NPU table: ");
        if (bad >= 0) {
            n += fw_put_kv(out + n, "network ", (uint32_t)bad);
            n += fw_put_str(out + n, ": ");
        }
        return n + fw_put_str(out + n, linht_m33_npu_strerror(e));
    }
    for (uint32_t k = 0; k < t->count; k++) {
        struct npu_net *x = &nets[k];
        linht_m33_npu_addr(t, k, x->base, &x->cms, &x->in, &x->out);
        x->id = t->net[k].id;
        x->cms_size = t->net[k].cms_size;
        x->out_size = t->net[k].out.size;
    }
    if (t->count && !ready) {
        int n = hw_start(out);
        if (n)
            return n;
    }
    n_nets = t->count;
    return 0;
}

uint32_t npu_count(void)
{
    return n_nets;
}

/* ---------------------------------------------- jobs */

const struct npu_net *npu_select(uint32_t id)
{
    for (uint32_t k = 0; k < n_nets; k++)
        if (nets[k].id == id)
            return &nets[k];
    return NULL;
}

void *npu_input(const struct npu_net *n)
{
    return (void *)(uintptr_t)n->in;
}

const void *npu_output(const struct npu_net *n)
{
    return (const void *)(uintptr_t)n->out;
}

int npu_invoke(const struct npu_net *n)
{
    if (!ready || active || !n)
        return -1;
    t_start = DWT->CYCCNT;
    if (ethosu_invoke_async(&drv, (const void *)n->cms, (int)n->cms_size, n->base, NULL, 3,
                            NULL) != 0) {
        errors++;
        return -1;
    }
    cyc_invoke = DWT->CYCCNT - t_start;
    active = true;
    return 0;
}

/* The NPU after a job that did not end: reset, as ethosu_release_driver()
 * does it, and a late interrupt away */
static void reset_job(void)
{
    NVIC_DisableIRQ(ML_IRQn);
    drv.power_request_counter = 0;
    (void)ethosu_soft_reset(&drv);
    memset(&drv.job, 0, sizeof(drv.job));
    drv.status_error = false;
    ((struct sem *)drv.semaphore)->count = 0;
    NVIC_ClearPendingIRQ(ML_IRQn);
    NVIC_EnableIRQ(ML_IRQn);
}

int npu_poll(void)
{
    if (!active)
        return -2;
    if (drv.job.state == ETHOSU_JOB_RUNNING) {
        if (DWT->CYCCNT - t_start < NPU_TIMEOUT_S * SystemCoreClock)
            return 1;
        reset_job();
        active = false;
        errors++;
        return -1;
    }
    const int r = ethosu_wait(&drv, false);
    active = false;
    jobs++;
    cyc_last = t_done - t_start;
    if (cyc_last > cyc_max)
        cyc_max = cyc_last;
    if (r != 0) {
        errors++;
        return -1;
    }
    return 0;
}

void npu_stats(uint32_t *n_jobs, uint32_t *n_errors, uint32_t *max_cycles)
{
    *n_jobs = jobs;
    *n_errors = errors;
    *max_cycles = cyc_max;
}

/* ---------------------------------------------- commands */

FART_COLD static int npu_info(char *out)
{
    int n = fw_put_kv(out, "npu nets=", n_nets);
    if (!ready)
        return n + fw_put_str(out + n, " off");
    struct ethosu_hw_info hw;
    ethosu_get_hw_info(&drv, &hw);
    n += fw_put_kv(out + n, " product=", hw.version.product_major);
    n += fw_put_kv(out + n, " arch=", hw.version.arch_major_rev);
    n += fw_put_kv(out + n, ".", hw.version.arch_minor_rev);
    n += fw_put_kv(out + n, ".", hw.version.arch_patch_rev);
    n += fw_put_kv(out + n, " macs=", hw.cfg.macs_per_cc);
    n += fw_put_kv(out + n, " jobs=", jobs);
    return n + fw_put_kv(out + n, " errors=", errors);
}

FART_COLD static uint32_t parse_u32(const char **s)
{
    uint32_t v = 0;
    while (**s == ' ')
        (*s)++;
    while (**s >= '0' && **s <= '9')
        v = v * 10u + (uint32_t)(*(*s)++ - '0');
    return v;
}

/* FNV-1a over the output of a job, word by word */
FART_COLD static uint32_t out_hash(const struct npu_net *n)
{
    const volatile uint32_t *o = (const volatile uint32_t *)(uintptr_t)n->out;
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n->out_size / 4u; i++)
        h = (h ^ o[i]) * 16777619u;
    return h;
}

/* "run ID N": N jobs of the network one after the other, with the M33
 * waiting for each; the cycles from the start of a job to its interrupt
 * (min, mean, max) and those of the start alone (mean). The output is
 * cleared before every job, and diff counts the jobs whose output
 * differs from that of the first. */
FART_COLD static int npu_run(const char *args, char *out)
{
    const uint32_t id = parse_u32(&args);
    uint32_t runs = parse_u32(&args);
    const struct npu_net *net = npu_select(id);
    if (!net)
        return fw_put_kv(out, "error npu: no network ", id);
    if (runs == 0u)
        runs = 1u;
    uint32_t lo = UINT32_MAX, hi = 0, i;
    uint64_t sum = 0, sum_start = 0;
    uint32_t first = 0, diff = 0;
    int r = 0;
    for (i = 0; i < runs; i++) {
        volatile uint32_t *o = (volatile uint32_t *)(uintptr_t)net->out;
        for (uint32_t w = 0; w < net->out_size / 4u; w++)
            o[w] = 0xa5a5a5a5u;
        __DSB();
        if (npu_invoke(net) != 0) {
            r = -1;
            break;
        }
        while ((r = npu_poll()) == 1)
            ;
        if (r != 0)
            break;
        const uint32_t h = out_hash(net);
        if (i == 0u)
            first = h;
        else if (h != first)
            diff++;
        sum_start += cyc_invoke;
        if (cyc_last < lo)
            lo = cyc_last;
        if (cyc_last > hi)
            hi = cyc_last;
        sum += cyc_last;
    }
    int n = fw_put_str(out, r ? "error npu run" : "npu run");
    n += fw_put_kv(out + n, " id=", id);
    n += fw_put_kv(out + n, " runs=", i);
    n += fw_put_kv(out + n, " done_min=", i ? lo : 0u);
    n += fw_put_kv(out + n, " done_mean=", i ? sum / i : 0u);
    n += fw_put_kv(out + n, " done_max=", hi);
    n += fw_put_kv(out + n, " start_mean=", i ? sum_start / i : 0u);
    n += fw_put_kv(out + n, " diff=", diff);
    return n + fw_put_kv(out + n, " clk=", fw_clock());
}

FART_COLD int npu_command(const char *args, char *out)
{
    while (*args == ' ')
        args++;
    if (strcmp(args, "load") == 0) {
        int n = npu_load(out);
        return n ? n : npu_info(out);
    }
    if (strcmp(args, "info") == 0)
        return npu_info(out);
    if (args[0] == 'r' && args[1] == 'u' && args[2] == 'n' && args[3] == ' ')
        return npu_run(args + 4, out);
    return fw_put_str(out, "error npu: load, info or run ID N");
}
