# SPDX-License-Identifier: GPL-3.0-or-later
#
# Build settings of the Raspberry Pi with the SX1255 HAT. An initial cache
# file: every build of FART for the HAT loads it with
# "cmake -C platform/rpi-sx1255/rpi.cmake" (the installer build and the
# build on the Pi in the operator's manual).
#
# Compiler. One build runs on every supported board: the Raspberry Pi 3
# and Zero 2 W (BCM2837 and RP3A0, four Cortex-A53) and the Raspberry Pi 4
# (BCM2711, four Cortex-A72), all with the 64-bit Raspberry Pi OS. These
# CPUs share Armv8.0-A with the floating point unit and Advanced SIMD
# (NEON), which every Armv8-A CPU has, and the CRC32 instructions. None of
# them has the cryptography extension (/proc/cpuinfo: fp asimd crc32), so
# the build may not use it. -mtune makes gcc schedule for the A72 and the
# A53. Floating point and the vector code of the PHY (the vector extension
# of gcc in src/phy) run on the FPU and NEON. The PHY is built without
# fused multiply-add on every CPU (src/phy/CMakeLists.txt), so that the
# Pi decodes to the same bits as the PC and the LinHT.
set(CMAKE_C_FLAGS "-march=armv8-a+crc -mtune=cortex-a72.cortex-a53" CACHE STRING
  "C compiler flags (Raspberry Pi)")
#
# Platforms: the build for the Pi has only the platform of the HAT,
# because the LinHT platform (field UI, M33 front end and their tests) is
# of no use on the Pi.
set(FART_PLATFORM_RPI_SX1255 ON CACHE BOOL "platform rpi-sx1255 (Raspberry Pi)")
set(FART_PLATFORM_LINHT OFF CACHE BOOL "platform linht (Raspberry Pi build)")
#
# Sample loop of the alsa backend. ALSA period of 0.512 ms: 64 frames at
# 125 kS/s. Measured with fart-alsa-tat loop on a Raspberry Pi 3 at 125 kS/s
# (helper with --rx-on-in-tx, 20 bursts, SCHED_FIFO 60): the first own
# sample came back after 1.69 ms (mean) against 2.13 ms with the generic
# period of 1.024 ms, without an xrun, and fartd took 29 % of one core
# while it received. The capture buffer keeps the generic 65536 us,
# because the DMA driver of the Pi (bcm2835-dma) does not walk the buffer
# on each position query, which is what made the LinHT shorten its buffer.
set(FART_ALSA_PERIOD_US 512 CACHE STRING
  "alsa backend: ALSA period, us (Raspberry Pi)")
