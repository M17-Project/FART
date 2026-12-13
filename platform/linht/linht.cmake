# SPDX-License-Identifier: GPL-3.0-or-later
#
# Build settings of the LinHT (i.MX93: two Cortex-A55 cores, SAI with the
# fsl-edma-v3 DMA engine). An initial cache file: every build of FART for
# the LinHT loads it with "cmake -C platform/linht/linht.cmake" (make
# package in platform/linht/package/build.sh, fart-deploy, the build on
# the unit in the operator's manual). Other platforms keep the generic
# values or bring their own file.
#
# Compiler. The code stays the same for every CPU, but gcc may use what
# the A55 has (Armv8.2-A with FP16, dot product and LSE atomics) and
# schedule for its in-order pipeline. The PHY is built without fused
# multiply-add on every CPU (src/phy/CMakeLists.txt), so that the A55
# gives the bits of the PC and of the M33. In fart-phytest cpu on one
# core of a unit this costs 0.1 to 0.25 % of a core on noise and 0.1 to
# 1.8 % with traffic (profile 8: 4.45 instead of 4.21 % on noise, 18.4
# instead of 17.1 % with traffic).
set(CMAKE_C_FLAGS "-mcpu=cortex-a55" CACHE STRING "C compiler flags (LinHT)")
#
# Sample loop of the alsa backend.
#
# Capture buffer of 4 ms. The eDMA driver walks the descriptors of all
# periods of the buffer, in uncached memory, each time ALSA asks for the
# stream position: in each period interrupt and in each read, write and
# delay call. With 64 periods of 64 frames at 250 kS/s this cost about
# 20 % of a core, so the buffer covers only the time that the I/O thread
# of fartd may really be late (the backend keeps at least 4 periods).
set(FART_ALSA_RX_BUFFER_US 4000 CACHE STRING
  "alsa backend: capture buffer, us (LinHT)")
#
# ALSA period of 0.512 ms: 128 frames at 250 kS/s, 64 at 125 kS/s. Each
# period costs one wake-up of the I/O thread and two period interrupts.
# An idle unit took 48 % of one core at 0.256 ms and 34 % at 0.512 ms
# (fartd and the eDMA tasklets, measured on a LinHT). A longer period
# adds to the turnaround, because the playback level is two periods at
# least and the receive side waits up to one period for a block. At
# 1.024 ms the answer would no longer fit mac.turnaround_us (3.5 ms), and
# two periods of playback underran 4 to 9 times a minute. At 0.512 ms the
# time from the decision of the MAC to the air is still the 2.5 ms of
# tx_cushion_us and tx_buffer_us, inside the 4 idle blocks (4.1 ms) that a
# profile change waits for (PROF_IDLE_BLOCKS in src/daemon/switch.c).
set(FART_ALSA_PERIOD_US 512 CACHE STRING
  "alsa backend: ALSA period, us (LinHT)")
