/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * SAI1 of the SX1255 read by eDMA1 channel 22 into a ring, and written by
 * channel 21 from a second ring.
 *
 * Linux holds the bus clock of SAI1 on through the module linht-m33,
 * which is bound to SAI1 in place of fsl-sai, and the RF path helper on
 * the A55 sets up the SX1255. This file touches SAI1 and eDMA1 channels 21
 * and 22 only: no LPSPI3, no GPIO, no register of the SX1255 and no other
 * eDMA channel. The transmitter of SAI1 is always enabled, because the
 * receiver is synchronous to it. Without a TX ring it has no data line
 * and every word is masked. With one, channel 21 copies 32 bytes from the
 * TX ring for every request of the transmit FIFO and wraps by SLAST, so
 * SAI1 sends the ring frame by frame, zeros or a burst, as the ALSA
 * backend plays zeros while it does not transmit. The FIFO is filled
 * before the transmitter is enabled, so frame f of the TX ring leaves
 * when frame f of the receive ring comes in. Whether the SX1255 sends it
 * is a matter of the RF path helper on the A55.
 *
 * The channel copies 32 bytes (4 frames of I and Q, 32 bits each) for
 * every request of the receive FIFO into the ring and wraps by DLAST,
 * without interrupts, so nothing reaches the interrupt controller of the
 * A55. The ring lies in the data TCM, which the eDMA reaches at the TCM
 * address plus 0x200000, or in the OCRAM. Every 1 ms SysTick reads the
 * destination address of the channel and adds the frames since the last
 * tick to a 64 bit count.
 */
#include <stdint.h>

#include "fsl_device_registers.h"
#include "fw.h"

#define SAI1_ADDR 0x443b0000u
#define SAI(o)    (*(volatile uint32_t *)(SAI1_ADDR + (o)))
#define TCSR      SAI(0x08)
#define TCR1      SAI(0x0c)
#define TCR2      SAI(0x10)
#define TCR3      SAI(0x14)
#define TCR4      SAI(0x18)
#define TCR5      SAI(0x1c)
#define TDR0_ADDR (SAI1_ADDR + 0x20u)
#define TMR       SAI(0x60)
#define RCSR      SAI(0x88)
#define RCR1      SAI(0x8c)
#define RCR2      SAI(0x90)
#define RCR3      SAI(0x94)
#define RCR4      SAI(0x98)
#define RCR5      SAI(0x9c)
#define RMR       SAI(0xe0)
#define RDR0_ADDR (SAI1_ADDR + 0xa0u)
#define LPCG_SAI1 (*(volatile uint32_t *)0x44458880u)

#define CSR_TERE  (1ul << 31)
#define CSR_FR    (1ul << 25)
#define CSR_WSF   (1ul << 20)
#define CSR_SEF   (1ul << 19)
#define CSR_FEF   (1ul << 18)
#define CSR_FRDE  (1ul << 0)

/* eDMA1 channels 22 and 21, to which the receive and the transmit
 * request of SAI1 are fixed. The words at 0x14 to 0x1c of a channel do
 * not exist on this eDMA and fault, so they are never touched. */
#define CH22           0x44170000u
#define CH21           0x44160000u
#define CHR(b, o)      (*(volatile uint32_t *)((b) + (o)))
#define CH(o)          CHR(CH22, o)
#define CH_CSR         CH(0x00)
#define CH_ES          CH(0x04)
#define CH_INT         CH(0x08)
#define CH_SBR         CH(0x0c)
#define TCD_SADDR      CH(0x20)
#define TCD_SOFF_ATTR  CH(0x24)
#define TCD_NBYTES     CH(0x28)
#define TCD_SLAST      CH(0x2c)
#define TCD_DADDR      CH(0x30)
#define TCD_DOFF_CITER CH(0x34)
#define TCD_DLAST_SGA  CH(0x38)
#define TCD_CSR_BITER  CH(0x3c)
#define CH_CSR_ERQ     (1ul << 0)
#define CH_CSR_DONE    (1ul << 30)
#define CH_CSR_ACTIVE  (1ul << 31)
#define CH_ES_ERR      (1ul << 31)
#define CH_SBR_RD      (1ul << 22)
#define CH_SBR_WR      (1ul << 21)

#define NBYTES      32u        /* 8 words per request, watermark RCR1 = 7 */
#define FRAME_BYTES 8u
#define DTCM_LO     0x20000000u
#define DTCM_HI     0x20020000u
#define DTCM_DMA    0x200000u  /* the data TCM as the eDMA sees it */

static uint32_t ring_bus, ring_bytes, tx_bus, tx_ring_bytes;
static volatile int running;
static int tx_on;
static uint64_t frames, start_cnt;
static uint32_t last_pos, fifo_err, tx_fifo_err, dma_es;

static uint32_t ring_pos(void)
{
    uint32_t off = TCD_DADDR - ring_bus;
    /* At the end of the major loop the address may read one past the
     * ring before DLAST brings it back. */
    if (off >= ring_bytes)
        off = 0;
    return off / FRAME_BYTES;
}

void sai_ring_tick(void)
{
    if (!running)
        return;
    /* With the bus clock gated a read of SAI1 faults: linht-m33 went away
     * under the running ring. */
    if ((LPCG_SAI1 & 1u) == 0u) {
        running = 0;
        dma_es = 0xffffffffu;
        return;
    }
    uint32_t pos = ring_pos();
    frames += (pos - last_pos) & (ring_bytes / FRAME_BYTES - 1u);
    last_pos = pos;
    if (RCSR & CSR_FEF) {
        fifo_err++;
        RCSR = CSR_TERE | CSR_FRDE | CSR_FEF;
    }
    if (tx_on && (TCSR & CSR_FEF)) {
        tx_fifo_err++;
        TCSR = CSR_TERE | CSR_FRDE | CSR_FEF;
    }
    uint32_t es = CH_ES;
    if (es & CH_ES_ERR) {
        dma_es = es;
        CH_ES = CH_ES_ERR;
    }
    if (tx_on) {
        es = CHR(CH21, 0x04);
        if (es & CH_ES_ERR) {
            dma_es = es;
            CHR(CH21, 0x04) = CH_ES_ERR;
        }
    }
}

static void sai_off(void)
{
    RCSR = 0;
    TCSR = 0;
    __DSB();
    for (uint32_t i = 0; i < 1000000u && ((RCSR | TCSR) & CSR_TERE); i++)
        ;
    RCSR = CSR_FR | CSR_FEF | CSR_SEF | CSR_WSF;
    TCSR = CSR_FR | CSR_FEF | CSR_SEF | CSR_WSF;
}

static void dma_off(uint32_t ch)
{
    CHR(ch, 0x00) = 0;
    __DSB();
    for (uint32_t i = 0; i < 1000000u && (CHR(ch, 0x00) & CH_CSR_ACTIVE); i++)
        ;
    CHR(ch, 0x00) = CH_CSR_DONE;
    CHR(ch, 0x04) = CH_ES_ERR;
    CHR(ch, 0x08) = 1u;
}

/* The eDMA address of addr as the M33 sees it */
static uint32_t bus_addr(uint32_t addr)
{
    return addr >= DTCM_LO && addr < DTCM_HI ? addr + DTCM_DMA : addr;
}

/*
 * Start the receive ring at addr (as the M33 sees it) of bytes, a power of
 * two of at least 1 KiB, aligned to 32 bytes, and with tx_addr not 0 the
 * transmit ring of tx_bytes, of the same kind. Returns 0, or the length of
 * an error text in out.
 */
int sai_ring_start(uint32_t addr, uint32_t bytes, uint32_t tx_addr, uint32_t tx_bytes,
                   char *out)
{
    if ((LPCG_SAI1 & 1u) == 0u)
        return fw_put_str(out, "SAI1 bus clock gated, linht-m33 not bound");
    if (running)
        return fw_put_str(out, "ring runs already");
    if (CH_CSR & (CH_CSR_ERQ | CH_CSR_ACTIVE))
        return fw_put_str(out, "eDMA channel 22 in use by Linux");
    if (tx_addr && (CHR(CH21, 0x00) & (CH_CSR_ERQ | CH_CSR_ACTIVE)))
        return fw_put_str(out, "eDMA channel 21 in use by Linux");
    if (bytes < 1024u || (bytes & (bytes - 1u)) != 0u || (addr & 31u) != 0u ||
        bytes / NBYTES > 32767u)
        return fw_put_str(out, "bad ring");
    if (tx_addr && (tx_bytes < 1024u || (tx_bytes & (tx_bytes - 1u)) != 0u ||
                    (tx_addr & 31u) != 0u || tx_bytes / NBYTES > 32767u))
        return fw_put_str(out, "bad TX ring");
    ring_bytes = bytes;
    ring_bus = bus_addr(addr);
    tx_on = tx_addr != 0u;
    tx_bus = tx_on ? bus_addr(tx_addr) : 0u;
    tx_ring_bytes = tx_on ? tx_bytes : 0u;

    /* SAI1 with the values of fsl-sai for S32_LE, two channels, the
     * SX1255 as bit clock and frame master */
    sai_off();
    TCR1 = 0x00000018u;
    TCR2 = 0x02000000u;
    TCR3 = tx_on ? 0x00010000u : 0u;   /* TCE: data line 0 */
    TCR4 = 0x18011f3au;
    TCR5 = 0x1f1f1f00u;
    TMR = tx_on ? 0xfffffffcu : 0xffffffffu;
    RCR1 = 0x00000007u;
    RCR2 = 0x42000000u;
    RCR3 = 0x00010000u;
    RCR4 = 0x18011f1au;
    RCR5 = 0x1f1f1f00u;
    RMR = 0xfffffffcu;

    dma_off(CH22);
    dma_off(CH21);
    if (tx_on) {
        CHR(CH21, 0x0c) = (CHR(CH21, 0x0c) & ~CH_SBR_RD) | CH_SBR_WR;
        CHR(CH21, 0x20) = bus_addr(tx_addr);                  /* SADDR */
        CHR(CH21, 0x24) = (0x0202u << 16) | 4u;               /* 32 bit, SOFF 4 */
        CHR(CH21, 0x28) = NBYTES;
        CHR(CH21, 0x2c) = (uint32_t)(-(int32_t)tx_bytes);    /* SLAST */
        CHR(CH21, 0x30) = TDR0_ADDR;                          /* DADDR */
        CHR(CH21, 0x34) = (tx_bytes / NBYTES) << 16;          /* CITER, DOFF 0 */
        CHR(CH21, 0x38) = 0;                                  /* DLAST */
        CHR(CH21, 0x3c) = (tx_bytes / NBYTES) << 16;          /* BITER, no interrupt */
    }
    CH_SBR = CH_SBR | CH_SBR_RD;
    TCD_SADDR = RDR0_ADDR;
    TCD_SOFF_ATTR = 0x0202u << 16;                        /* SOFF 0, 32 bit */
    TCD_NBYTES = NBYTES;
    TCD_SLAST = 0;
    TCD_DADDR = ring_bus;
    TCD_DOFF_CITER = ((bytes / NBYTES) << 16) | 4u;       /* CITER, DOFF 4 */
    TCD_DLAST_SGA = (uint32_t)(-(int32_t)bytes);
    TCD_CSR_BITER = (bytes / NBYTES) << 16;               /* no interrupt */
    __DSB();

    frames = 0;
    last_pos = 0;
    fifo_err = 0;
    tx_fifo_err = 0;
    dma_es = 0;
    if (tx_on) {
        /* the transmit FIFO full before the frame clock starts it */
        CHR(CH21, 0x00) = CH_CSR_ERQ;
        TCSR = CSR_FRDE;
        __DSB();
        for (uint32_t i = 0; i < 100000u && CHR(CH21, 0x00) & CH_CSR_ACTIVE; i++)
            ;
        for (volatile uint32_t i = 0; i < 2000u; i++)
            ;
    }
    __disable_irq();
    CH_CSR = CH_CSR_ERQ;
    RCSR = CSR_TERE | CSR_FRDE;
    TCSR = tx_on ? CSR_TERE | CSR_FRDE : CSR_TERE;
    __DSB();
    start_cnt = fw_cntcv();
    running = 1;
    __enable_irq();
    return 0;
}

FART_COLD void sai_ring_stop(void)
{
    __disable_irq();
    running = 0;
    __enable_irq();
    if (LPCG_SAI1 & 1u)
        sai_off();
    dma_off(CH22);
    dma_off(CH21);
    tx_on = 0;
}

/* Up to the last request of the eDMA, not only up to the last tick. Also
 * from the handlers and with the interrupts masked by the caller. */
uint64_t sai_ring_frames(void)
{
    const uint32_t mask = __get_PRIMASK();
    __disable_irq();
    uint64_t f = frames;
    if (running)
        f += (ring_pos() - last_pos) & (ring_bytes / FRAME_BYTES - 1u);
    __set_PRIMASK(mask);
    return f;
}

/* The frame of the run that channel 21 reads next from the TX ring: the
 * frames of the receiver and the lead of the transmit FIFO, which is less
 * than half of the TX ring. Without a TX ring the frames of the receiver. */
uint64_t sai_ring_tx_frames(void)
{
    const uint64_t rx = sai_ring_frames();
    if (!tx_on || !running)
        return rx;
    const uint32_t nf = tx_ring_bytes / FRAME_BYTES;
    uint32_t off = CHR(CH21, 0x20) - tx_bus;    /* SADDR */
    if (off >= tx_ring_bytes)
        off = 0;
    const uint32_t d = (off / FRAME_BYTES - (uint32_t)rx) & (nf - 1u);
    return d < nf / 2u ? rx + d : rx;
}

uint64_t sai_ring_start_cnt(void)
{
    return start_cnt;
}

int sai_ring_running(void)
{
    return running;
}

uint32_t sai_ring_fifo_err(void)
{
    return fifo_err;
}

uint32_t sai_ring_tx_fifo_err(void)
{
    return tx_fifo_err;
}

uint32_t sai_ring_dma_es(void)
{
    return dma_es;
}
