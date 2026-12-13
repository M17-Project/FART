/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fart-m33: the receiver front end of FART on the Cortex-M33 of the
 * LinHT. Linux loads it through remoteproc (/lib/firmware/fart-m33.elf).
 *
 * This file is the frame of the firmware: the memory map of the MPU, the
 * clock, SysTick, the fault handler and the RPMsg endpoint "rpmsg-raw",
 * which the kernel driver rpmsg_char gives to Linux as /dev/rpmsgN. A
 * message on it is one command, and every command gets one reply:
 *
 *   info     "fart-m33 VERSION shm=N clk=HZ up=MS", N the version of the
 *            shared region (LINHT_M33_VERSION of m33_shm.h)
 *   live     a live run from SAI1 with the control page and the settings
 *            of the shared region (m33_shm.h), until the A55 sets stop or
 *            the duration ends; the reply is the summary of the run
 *            (run.c)
 *   replay   the same with the frames of the replay ring, at the rate of
 *            the control page
 *   status   the summary of the last run
 *   npu load the table of NPU networks of the shared region (npu.c),
 *            the NPU on when it has networks; the reply as "npu info"
 *   npu info the networks taken and the NPU
 *   npu run ID N
 *            N jobs of network ID one after the other, with the cycles
 *            from the start of a job to its end
 *
 * A run blocks the command loop until it ends, so the A55 ends it
 * through the control page and not with a message. During a run the
 * firmware sends the doorbell "k" to the endpoint that sent the command
 * (fw_kick()).
 *
 * The clock of the M33 (m33_root) belongs to Linux, which sets it with
 * the mode of imx93-lpm (250 MHz in OD, 200 MHz in ND) also under a
 * running firmware. The firmware only reads it.
 */
#include <assert.h>
#include <stdint.h>
#include <string.h>

#include "fsl_device_registers.h"
#include "rpmsg_lite.h"
#include "rpmsg_ns.h"

#include "board.h"
#include "fw.h"
#include "m33_shm.h"

#ifndef FART_M33_VERSION
#define FART_M33_VERSION "unknown"
#endif

#define LINK_ID      RL_PLATFORM_IMX93_M33_A55_USER_LINK_ID
#define EPT_ADDR     31u
#define EPT_ANNOUNCE "rpmsg-raw"

#define CCM_ROOT_M33 (*(volatile uint32_t *)(0x44450000u + 3u * 0x80u))
#define CNTCV_LO     (*(volatile uint32_t *)0x44290008u)
#define CNTCV_HI     (*(volatile uint32_t *)0x4429000cu)

/* m33_root: mux 0 the 24 MHz oscillator, 1 system PLL PFD0/2, 2 PFD1/2 */
static const uint32_t m33_mux_hz[4] = { 24000000u, 500000000u, 400000000u, 0u };

void copy_resource_table(void);  /* rsc_table.c */

volatile uint32_t fw_uptime_ms;
static volatile uint32_t rx_len, rx_src;
static char rx_msg[RL_BUFFER_PAYLOAD_SIZE];
static struct rpmsg_lite_instance rpmsg_ctx;
static struct rpmsg_lite_ept_static_context ept_ctx;
static struct rpmsg_lite_instance *rpmsg;
static struct rpmsg_lite_endpoint *ept;
static uint32_t cmd_src;     /* the sender of the command that runs */

/* the cold code (fart-m33.ld): its place in the OCRAM and its image in
 * the data TCM; the variables of FART_TCM_BSS */
extern uint32_t __cold_start[], __cold_end[], __cold_load[];
extern uint32_t __tcm_bss_start[], __tcm_bss_end[];
extern uint8_t __cold_region_start[], __cold_region_end[];

/*
 * The right of the M33 to execute the cold code in the OCRAM. TF-A of the
 * LinHT (imx-atf lf_v2.10, plat/imx/imx93/trdc_config.h) lets the M33
 * (domain 2 of the TRDC) read and write the whole OCRAM, but selects for
 * it the access control GLBAC0 of the block checker MBC3 of the TRDC of
 * NICMIX, 0x6666, which has no execute right, so an instruction fetch
 * there ends in a bus fault (IBUSERR). GLBAC1 of the same checker is
 * 0x7777, read, write and execute. The M33 runs in secure state and
 * privileged, and TF-A gives every domain secure privileged access to the
 * registers of the TRDC, so the firmware selects GLBAC1 for the 16 KiB
 * blocks of the cold code in the words of its own domain (memory 0 of
 * MBC3, block 0 at 0x20480000). Nothing of the other domains changes.
 * TF-A writes its table again only when NICMIX was powered down in a
 * system suspend, so main() checks the words before every command.
 */
#define OCRAM_BASE   0x20480000u
#define MBC3_BLK_LOG 14u
#define MBC3_M33_MEM0_BLK_CFG ((volatile uint32_t *)(0x49010000u + 0x10000u + 3u * 0x2000u \
                                                    + 2u * 0x200u + 0x40u))
#define MBC_SECURE_GLBAC1 0x1u

static void cold_exec_allow(void)
{
    const uint32_t first = ((uint32_t)__cold_region_start - OCRAM_BASE) >> MBC3_BLK_LOG;
    const uint32_t last = ((uint32_t)__cold_region_end - 1u - OCRAM_BASE) >> MBC3_BLK_LOG;
    for (uint32_t b = first; b <= last; b++) {
        volatile uint32_t *w = &MBC3_M33_MEM0_BLK_CFG[b / 8u];
        const uint32_t sh = 4u * (b % 8u);
        const uint32_t v = (*w & ~(0xfu << sh)) | (MBC_SECURE_GLBAC1 << sh);
        if (*w != v)
            *w = v;
    }
    __DSB();
    __ISB();
}

/*
 * First in main(): the cold code from its image, which remoteproc loaded
 * into the arena of the front end in the data TCM (it cannot load into
 * the OCRAM), to its place in the OCRAM, before any cold function and
 * before anything uses the arena, and the variables of FART_TCM_BSS
 * cleared.
 */
static void cold_load(void)
{
    fw_cold_cache(false);
    const uint32_t *s = __cold_load;
    for (uint32_t *d = __cold_start; d < __cold_end; d++, s++)
        *d = *s;
    /* the TCM has ECC: every word written before it is read */
    for (uint32_t *d = __tcm_bss_start; d < __tcm_bss_end; d++)
        *d = 0u;
    cold_exec_allow();
}

/*
 * The cache of the system bus (LPCAC_PS), which keeps only the cold code
 * (config_mpu()). An instruction of the cold code from the OCRAM costs
 * about ten times as much as from the TCM, and the set-up of the receiver
 * at a change of the profile, during which the TX tick waits, took 46 ms
 * instead of 10.8 ms, and 11.2 ms with the cache. With the cache on all
 * the time, the longest TX tick grew from 0.64 to 0.94 and 1.26 ms (the
 * shared DDR, which the tick reads and writes without cache, also passes
 * the cache), so it is on only during the set-up of a run and of new
 * settings, while the TX tick waits anyway. The cold code is never
 * written after cold_load(), so the cache needs no write-back, only an
 * invalidation when it goes on.
 */
void fw_cold_cache(bool on)
{
    if (on) {
        LPCAC_PS->CCR = XCACHE_CCR_INVW0_MASK | XCACHE_CCR_INVW1_MASK | XCACHE_CCR_GO_MASK;
        while (LPCAC_PS->CCR & XCACHE_CCR_GO_MASK)
            ;
        LPCAC_PS->CCR = XCACHE_CCR_ENCACHE_MASK;
    } else {
        LPCAC_PS->CCR = 0u;
    }
    __DSB();
    __ISB();
}

/*
 * DDR and the OCRAM window 0x20480000 to 0x204dffff as normal memory
 * without cache: the A55 and the eDMA write both, the RPMsg buffers and
 * the shared region lie in the DDR, and the copies into them are
 * unaligned. The part of the OCRAM with the cold code is read only, the
 * only part of the window that may be executed, and write-through
 * cacheable, the only memory that LPCAC_PS keeps (the TCMs are never
 * cached, and nothing else of the default map with a cache is used).
 * Everything else keeps the default map.
 */
FART_COLD static void config_mpu(void)
{
    ARM_MPU_Disable();
    ARM_MPU_SetMemAttr(1u, ARM_MPU_ATTR(ARM_MPU_ATTR_NON_CACHEABLE,
                                        ARM_MPU_ATTR_NON_CACHEABLE));
    ARM_MPU_SetRegion(0u, ARM_MPU_RBAR(0x80000000u, ARM_MPU_SH_OUTER, 0u, 1u, 0u),
                      ARM_MPU_RLAR(0xdfffffffu, 1u));
    ARM_MPU_SetRegion(1u, ARM_MPU_RBAR(OCRAM_BASE, ARM_MPU_SH_OUTER, 0u, 1u, 1u),
                      ARM_MPU_RLAR((uint32_t)__cold_region_start - 1u, 1u));
    const uint8_t wt = ARM_MPU_ATTR_MEMORY_(0u, 0u, 1u, 0u);
    ARM_MPU_SetMemAttr(2u, ARM_MPU_ATTR(wt, wt));
    ARM_MPU_SetRegion(2u, ARM_MPU_RBAR((uint32_t)__cold_region_start, ARM_MPU_SH_NON, 1u, 1u, 0u),
                      ARM_MPU_RLAR((uint32_t)__cold_region_end - 1u, 2u));
    ARM_MPU_Enable(MPU_CTRL_HFNMIENA_Msk | MPU_CTRL_PRIVDEFENA_Msk);
    __DSB();
    __ISB();
}

static uint32_t m33_hz(void)
{
    uint32_t c = CCM_ROOT_M33;
    return m33_mux_hz[(c >> 8) & 3u] / ((c & 0xffu) + 1u);
}

FART_COLD static void systick_start(void)
{
    SystemCoreClock = m33_hz();
    SysTick_Config(SystemCoreClock / TICK_HZ);
    /* above the intake (PendSV) and the MU interrupt, see run.c */
    NVIC_SetPriority(SysTick_IRQn, 1u);
}

/* The clock again, with SysTick set to its rate when the clock moved */
uint32_t fw_clock(void)
{
    if (m33_hz() != SystemCoreClock)
        systick_start();
    return SystemCoreClock;
}

uint64_t fw_cntcv(void)
{
    uint32_t hi, lo;
    do {
        hi = CNTCV_HI;
        lo = CNTCV_LO;
    } while (hi != CNTCV_HI);
    return ((uint64_t)hi << 32) | lo;
}

void SysTick_Handler(void)
{
    static uint32_t n;
    if (++n == TICK_HZ / 1000u) {
        n = 0;
        fw_uptime_ms++;
    }
    sai_ring_tick();
    run_systick();
}

/*
 * The TCM has ECC, and a word that was never written reads as an error.
 * The startup code of the SDK clears the data TCM from the heap to the
 * top of the stack, which is the stack only when the stack lies there.
 * Ours lies at the end of the code TCM (fart-m33.ld), so this hook of
 * SystemInit(), which runs first, clears it from its limit up to the
 * current stack pointer with word stores, without a stack of its own.
 * The words above the pointer were written by the calls that led here.
 */
__attribute__((naked)) void SystemInitHook(void)
{
    __asm__ volatile("ldr r0, =__StackLimit\n"
                     "mov r1, sp\n"
                     "movs r2, #0\n"
                     "1: cmp r0, r1\n"
                     "itt lo\n"
                     "strlo r2, [r0], #4\n"
                     "blo 1b\n"
                     "bx lr\n"
                     ".ltorg\n");
}

/* ------------------------------------------------------------------ faults */

void fw_fault(uint32_t *sp)
{
    volatile struct linht_m33_crash *c =
        (volatile struct linht_m33_crash *)(LINHT_M33_SHM_BASE + LINHT_M33_CRASH_OFF);
    uint64_t now = fw_cntcv();
    c->cfsr = SCB->CFSR;
    c->hfsr = SCB->HFSR;
    c->bfar = SCB->BFAR;
    c->mmfar = SCB->MMFAR;
    c->pc = sp[6];
    c->lr = sp[5];
    c->psr = sp[7];
    c->sp = (uint32_t)sp;
    c->cnt_lo = (uint32_t)now;
    c->cnt_hi = (uint32_t)(now >> 32);
    __DMB();
    c->magic = LINHT_M33_MAGIC;
    __DSB();
    for (;;)
        ;
}

/* assert() of the SDK drivers (fsl_mu.c): a crash record with the line of
 * the assertion in lr. The __assert_func of newlib prints to stderr and
 * brought about 5 KiB of stdio into the code TCM. */
FART_COLD void __assert_func(const char *file, int line, const char *func, const char *expr)
{
    (void)file;
    (void)func;
    (void)expr;
    uint32_t frame[8] = { 0 };
    frame[5] = (uint32_t)line;
    frame[6] = (uint32_t)(uintptr_t)__builtin_return_address(0);
    fw_fault(frame);
    for (;;)
        ;
}

__attribute__((naked)) void HardFault_Handler(void)
{
    __asm__ volatile("tst lr, #4\n"
                     "ite eq\n"
                     "mrseq r0, msp\n"
                     "mrsne r0, psp\n"
                     "b fw_fault\n");
}

/* ------------------------------------------------------------------ text */

FART_COLD int fw_put_str(char *p, const char *s)
{
    int n = 0;
    while (s[n] != '\0') {
        p[n] = s[n];
        n++;
    }
    return n;
}

FART_COLD int fw_put_u64(char *p, uint64_t v)
{
    char tmp[20];
    int n = 0, k = 0;
    do {
        tmp[n++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v != 0u);
    while (n > 0)
        p[k++] = tmp[--n];
    return k;
}

FART_COLD int fw_put_kv(char *p, const char *key, uint64_t v)
{
    int n = fw_put_str(p, key);
    return n + fw_put_u64(p + n, v);
}

/* ------------------------------------------------------------------ RPMsg */

/* In the MU interrupt: copy the message out, the main loop answers it. */
static int32_t rx_cb(void *payload, uint32_t len, uint32_t src, void *priv)
{
    (void)priv;
    if (rx_len == 0u) {
        if (len >= sizeof(rx_msg))
            len = sizeof(rx_msg) - 1u;
        memcpy(rx_msg, payload, len);
        rx_msg[len] = '\0';
        rx_src = src;
        rx_len = len;
    }
    return RL_RELEASE;
}

/* rpmsg-lite has no locks in the bare metal environment and the MU
 * interrupt walks the same virtqueues, so send with the lowest priority
 * masked (the MU interrupt and the intake of a run, PendSV, which sends
 * the doorbell) and without blocking. The TX tick above them never waits
 * for a send. Returns RL_SUCCESS or the error. */
static int32_t send_now(uint32_t dst, const void *p, uint32_t n)
{
    const uint32_t prev = __get_BASEPRI();
    __set_BASEPRI(((1u << __NVIC_PRIO_BITS) - 1u) << (8u - __NVIC_PRIO_BITS));
    __ISB();
    int32_t r = rpmsg_lite_send(rpmsg, ept, dst, (char *)(uintptr_t)p, n, RL_DONT_BLOCK);
    __set_BASEPRI(prev);
    __ISB(); /* a pending MU interrupt frees the buffers of a retry */
    return r;
}

/* The doorbell of a run. Without a free buffer it is dropped: the A55
 * reads the up ring at its next doorbell or time-out anyway. */
void fw_kick(void)
{
    static const char k = 'k';
    (void)send_now(cmd_src, &k, 1u);
}

FART_COLD static int command(const char *cmd, char *out)
{
    if (strcmp(cmd, "info") == 0) {
        int n = fw_put_str(out, "fart-m33 " FART_M33_VERSION);
        n += fw_put_kv(out + n, " shm=", LINHT_M33_VERSION);
        n += fw_put_kv(out + n, " clk=", fw_clock());
        return n + fw_put_kv(out + n, " up=", fw_uptime_ms);
    }
    if (cmd[0] == 'n' && cmd[1] == 'p' && cmd[2] == 'u' && (cmd[3] == ' ' || cmd[3] == '\0'))
        return npu_command(cmd + 3, out);
    int n = run_command(cmd, out);
    if (n >= 0)
        return n;
    return fw_put_str(out, "error unknown command");
}

/* The start of the firmware, after cold_load() */
FART_COLD static void fw_init(void)
{
    config_mpu();
    copy_resource_table();

    /* lazy stacking of the FPU registers in the handlers (the reset
     * value, set again so that the handlers can rely on it) */
    FPU->FPCCR |= FPU_FPCCR_ASPEN_Msk | FPU_FPCCR_LSPEN_Msk;
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CYCCNT = 0u;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
    systick_start();

    rpmsg = rpmsg_lite_remote_init((void *)VDEV1_VRING_BASE, LINK_ID, RL_NO_FLAGS, &rpmsg_ctx);
    rpmsg_lite_wait_for_link_up(rpmsg, RL_BLOCK);
    ept = rpmsg_lite_create_ept(rpmsg, EPT_ADDR, rx_cb, NULL, &ept_ctx);
    (void)rpmsg_ns_announce(rpmsg, ept, EPT_ANNOUNCE, (uint32_t)RL_NS_CREATE);
    /* The intake of a run (PendSV) sends the doorbell: it and the MU
     * interrupt, which walks the same virtqueues, have the same lowest
     * priority, so that neither breaks into the other. */
    const uint32_t lowest = (1u << __NVIC_PRIO_BITS) - 1u;
    NVIC_SetPriority(PendSV_IRQn, lowest);
    NVIC_SetPriority(RPMSG_LITE_M33_A55_MU_IRQn, lowest);
}

int main(void)
{
    cold_load();
    fw_init();

    static char out[RL_BUFFER_PAYLOAD_SIZE];
    for (;;) {
        /* The check runs with interrupts masked, so a message that comes
         * just before WFI leaves its interrupt pending, which wakes WFI.
         * The ISB after CPSIE takes that interrupt: without it the M33
         * may run on to the CPSID of the next check, and built with -O2,
         * which puts the two instructions next to each other, it never
         * took an interrupt again and WFI returned at once forever. */
        __disable_irq();
        if (rx_len == 0u) {
            __DSB();
            __WFI();
            __enable_irq();
            __ISB();
            continue;
        }
        __enable_irq();
        static char cmd[RL_BUFFER_PAYLOAD_SIZE];
        memcpy(cmd, rx_msg, sizeof(cmd));
        cmd_src = rx_src;
        rx_len = 0u;
        cold_exec_allow();
        int n = command(cmd, out);
        /* the reply, again while no buffer is free */
        while (send_now(cmd_src, out, (uint32_t)n) == RL_ERR_NO_MEM)
            ;
    }
}
