/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Memory map of fart-m33 in the TCM of the Cortex-M33 of the i.MX 93.
 *
 * Code TCM (128 KiB at 0x0ffe0000): the vector table, the code, the
 * constants, the image of .data, the variables of FART_TCM_BSS (fw.h),
 * then 12.5 KiB of work area for run.c
 * (energy detector, transmitter, spectrum: __tcm_work_start to
 * __tcm_work_end) and the stack of 8 KiB at its end, so that the data TCM
 * is left to the block of the front end. A run of profile 3 used 2.6 KiB
 * of the stack. The work area is not in the OCRAM because the MPU maps the
 * OCRAM without cache, and the transmitter took 16 us per sample there.
 *
 * Data TCM (128 KiB at 0x20000000): 12 KiB kept for the suspend code of
 * the NXP power firmware, .data, .bss, and the rest up to the resource
 * table at 0x2001e000 as the arena of the front end (__fe_arena_start to
 * __fe_arena_end, see run.c). The startup code of the SDK
 * (startup_MIMX9352_cm33.S) needs the symbols __etext, __data_start__,
 * __data_end__, __bss_start__, __bss_end__, __HeapBase and __StackTop.
 *
 * Cold code (m_cold, 64 KiB at the top of the OCRAM window of the M33,
 * below TF-A at 0x204e0000, which the A55 cannot write): the functions
 * that run rarely, FART_COLD of fw.h and those of the libraries named in
 * .cold below (the set-up of the front end, of cond, txcond and the
 * energy detector, powf, the start of rpmsg-lite). remoteproc of the
 * kernel of the LinHT (imx_rproc, 6.6.52) loads a segment only into the
 * TCM or into a reserved region of the cm33 node, so the image of .cold
 * lies in the arena in the data TCM at COLD_LOAD, and cold_load() of
 * main.c copies it to the OCRAM before anything uses the arena. The M33
 * may execute there only after cold_exec_allow() of main.c, and the
 * cache of the system bus keeps it during the set-up of a run and of new
 * settings (fw_cold_cache() of main.c). Something
 * that runs before main() at every start of the M33 writes the data TCM
 * from 0x2000f000 to 0x200139bf and from 0x2001df00 to 0x2001dfff (seen
 * on the LinHT image with kernel 6.6.52), so the image must end below
 * 0x2000f000.
 */
ENTRY(Reset_Handler)

STACK_SIZE = DEFINED(__stack_size__) ? __stack_size__ : 0x2000;
WORK_SIZE = 0x3200;
COLD_LOAD = 0x20006000;

MEMORY
{
  m_interrupts (RX) : ORIGIN = 0x0FFE0000, LENGTH = 0x00000478
  m_text       (RX) : ORIGIN = 0x0FFE0478, LENGTH = 0x0001FB88
  m_data       (RW) : ORIGIN = 0x20003000, LENGTH = 0x0001B000
  m_rsc_tbl    (RW) : ORIGIN = 0x2001E000, LENGTH = 0x00001000
  m_cold       (RX) : ORIGIN = 0x204D0000, LENGTH = 0x00010000
}

SECTIONS
{
  .interrupts :
  {
    __VECTOR_TABLE = .;
    __Vectors = .;
    . = ALIGN(4);
    KEEP(*(.isr_vector))
    . = ALIGN(4);
  } > m_interrupts

  /* before .text, which would take the input sections first */
  .cold : AT(COLD_LOAD)
  {
    . = ALIGN(8);
    __cold_start = .;
    *(.cold.text)
    /* the front end library: set-up and settings */
    *libfartfe.a:fe.o(.text.fart_fe_init .text.fart_fe_mem_size .text.fart_fe_set_*)
    *libfartfe.a:proto.o(.text.fart_fe_settings_apply)
    *libfartfe.a:lfe.o(.text.lfe_init .text.lfe_layout* .text.lfe_params .text.lfe_mem_size
                       .text.lfe_set_*)
    *libfartfe.a:lburst.o(.text.lp_pulse_build .text.lp_sync_syms)
    *libfartfe.a:gfe.o(.text.gfe_init .text.gfe_layout* .text.gfe_params .text.gfe_mem_size
                       .text.calibrate .text.gfe_set_*)
    *libfartfe.a:gburst.o(.text.cg_pulse_build .text.cg_c0_at)
    *libfartfe.a:fir.o(.text.fart_firdes_kaiser .text.fart_fir_*_init .text.fart_fir_*_mem_size
                       .text.decim_layout* .text.interp_layout*)
    *libfartfe.a:cond.o(.text.fart_fe_cond_init .text.fart_fe_cond_stream
                        .text.fart_fe_cond_mem_size .text.layout* .text.cfg_ok)
    *libfartfe.a:txcond.o(.text.fart_fe_txcond_init .text.fart_fe_txcond_stream
                          .text.fart_fe_txcond_mem_size .text.txc_layout*)
    *libfartfe.a:energy.o(.text.fart_fe_energy_init .text.fart_fe_energy_mem_size
                          .text.energy_layout*)
    *libfartfe.a:conv.o(.text.fart_viterbi_init .text.fart_viterbi_mem_size .text.vit_layout*)
    /* libm and libc: only the set-up calls them (expf stays in the TCM,
     * erff of the receiver calls it) */
    *libm.a:libm_a-ef_pow.o(.text*)
    *libm.a:libm_a-wf_pow.o(.text*)
    *libc_nano.a:libc_a-strcmp.o(.text*)
    /* the start of rpmsg-lite */
    *rpmsg_lite.o(.text.rpmsg_lite_remote_init .text.rpmsg_lite_create_ept
                  .text.rpmsg_lite_wait_for_link_up)
    *rpmsg_ns.o(.text.rpmsg_ns_announce)
    *virtqueue.o(.text.virtqueue_create_static)
    *rpmsg_platform.o(.text.platform_init .text.platform_init_interrupt)
    *rpmsg_env_bm.o(.text.env_init .text.env_wait_for_link_up)
    *fsl_mu.o(.text.MU_Init .rodata*.str*)
    *llist.o(.text.add_to_list)
    /* the table of the NPU networks and the start of the NPU driver */
    *m33_npu.o(.text* .rodata*)
    *ethosu_driver.o(.text.ethosu_init .text.ethosu_get_hw_info)
    *ethosu_device_u55_u65.o(.text.ethosu_dev_init .text.ethosu_dev_get_hw_info)
    /* the texts of the replies and errors */
    */fw/*.o(.rodata*.str*)
    . = ALIGN(8);
    __cold_end = .;
  } > m_cold
  __cold_load = LOADADDR(.cold);
  __cold_region_start = ORIGIN(m_cold);
  __cold_region_end = ORIGIN(m_cold) + LENGTH(m_cold);

  .resource_table :
  {
    . = ALIGN(8);
    KEEP(*(.resource_table))
    . = ALIGN(8);
  } > m_text

  .text :
  {
    . = ALIGN(4);
    *(.text)
    *(.text*)
    *(.rodata)
    *(.rodata*)
    *(.glue_7)
    *(.glue_7t)
    *(.eh_frame)
    KEEP(*(.init))
    KEEP(*(.fini))
    . = ALIGN(4);
  } > m_text

  .ARM.extab : { *(.ARM.extab* .gnu.linkonce.armextab.*) } > m_text

  .ARM :
  {
    __exidx_start = .;
    *(.ARM.exidx*)
    __exidx_end = .;
  } > m_text

  .preinit_array :
  {
    PROVIDE_HIDDEN(__preinit_array_start = .);
    KEEP(*(.preinit_array*))
    PROVIDE_HIDDEN(__preinit_array_end = .);
  } > m_text

  .init_array :
  {
    PROVIDE_HIDDEN(__init_array_start = .);
    KEEP(*(SORT(.init_array.*)))
    KEEP(*(.init_array*))
    PROVIDE_HIDDEN(__init_array_end = .);
  } > m_text

  .fini_array :
  {
    PROVIDE_HIDDEN(__fini_array_start = .);
    KEEP(*(SORT(.fini_array.*)))
    KEEP(*(.fini_array*))
    PROVIDE_HIDDEN(__fini_array_end = .);
  } > m_text

  __etext = .;

  .data : AT(__etext)
  {
    . = ALIGN(4);
    __data_start__ = .;
    *(.data)
    *(.data*)
    . = ALIGN(4);
    __data_end__ = .;
  } > m_data
  __DATA_END = __etext + (__data_end__ - __data_start__);

  /* behind the image of .data, cleared by main() */
  .tcm_bss ALIGN(__DATA_END, 8) (NOLOAD) :
  {
    __tcm_bss_start = .;
    *(.tcm_bss)
    . = ALIGN(8);
    __tcm_bss_end = .;
  } > m_text

  .bss :
  {
    . = ALIGN(4);
    __bss_start__ = .;
    *(.bss)
    *(.bss*)
    *(COMMON)
    . = ALIGN(4);
    __bss_end__ = .;
  } > m_data

  /* No heap: the firmware does not allocate. */
  .heap (NOLOAD) :
  {
    . = ALIGN(8);
    __end__ = .;
    PROVIDE(end = .);
    __HeapBase = .;
    __HeapLimit = .;
  } > m_data

  .fe_arena (NOLOAD) :
  {
    . = ALIGN(32);
    __fe_arena_start = .;
  } > m_data
  __fe_arena_end = ORIGIN(m_data) + LENGTH(m_data);

  __StackTop = ORIGIN(m_text) + LENGTH(m_text);
  __StackLimit = __StackTop - STACK_SIZE;
  PROVIDE(__stack = __StackTop);
  /* the work area of run.c below the stack */
  __tcm_work_end = __StackLimit;
  __tcm_work_start = __tcm_work_end - WORK_SIZE;
  ASSERT(__tcm_bss_end <= __tcm_work_start, "code TCM overflowed with code, data, work and the stack")
  ASSERT(__fe_arena_start <= __fe_arena_end, "data TCM overflowed")
  ASSERT(__cold_load >= __fe_arena_start, "the image of the cold code is not in the arena")
  ASSERT(__cold_load + SIZEOF(.cold) <= 0x2000f000, "the image of the cold code reaches 0x2000f000")

  .ARM.attributes 0 : { *(.ARM.attributes) }
}
