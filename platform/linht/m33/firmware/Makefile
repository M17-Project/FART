# SPDX-License-Identifier: GPL-3.0-or-later
# fart-m33.elf, the receiver front end of FART for the Cortex-M33 of the
# LinHT, with arm-none-eabi-gcc. From the top folder of FART:
#
#   make -C platform/linht/m33/firmware        build/m33/fart-m33.elf
#
# The SDK parts are fetched into build/m33-sdk on the first build
# (fetch-sdk.sh), before a second make reads the sources: GNU make 4.3
# keeps the listing of a folder that it read once, so an SDK file fetched
# during the same run has no rule. The front end library is compiled from
# src/phy/fe with the flags of scripts/fe-m33/build.sh, so that the
# firmware runs the same code as the size check of the CI.
TOP     := $(abspath ../../../..)
OUT     ?= $(TOP)/build/m33
SDKROOT ?= $(TOP)/build/m33-sdk
CROSS   ?= arm-none-eabi-
CC       = $(CROSS)gcc
AR       = $(CROSS)ar
SIZE     = $(CROSS)size
NM       = $(CROSS)nm
VERSION ?= $(shell git -C $(TOP) describe --always --dirty 2>/dev/null || echo unknown)

SDK   = $(SDKROOT)/mcux-sdk
RPMSG = $(SDKROOT)/rpmsg-lite
CMSIS = $(SDKROOT)/CMSIS_5/CMSIS/Core/Include
DEV   = $(SDK)/devices/MIMX9352
PLAT  = imx93_m33

FW_SRCS  = main.c run.c sai_ring.c spectrum.c tx.c rsc_table.c npu.c m33_ring.c m33_npu.c \
           m33_obs.c
# m33_ring.c, m33_npu.c and m33_obs.c are shared with the A55 side and the
# host tests
vpath m33_ring.c ..
vpath m33_npu.c ..
vpath m33_obs.c ..
SDK_SRCS = $(DEV)/system_MIMX9352_cm33.c \
           $(SDK)/drivers/mu1/fsl_mu.c \
           $(SDK)/drivers/common/fsl_common.c \
           $(SDK)/drivers/common/fsl_common_arm.c \
           $(RPMSG)/lib/rpmsg_lite/rpmsg_lite.c \
           $(RPMSG)/lib/rpmsg_lite/rpmsg_ns.c \
           $(RPMSG)/lib/virtio/virtqueue.c \
           $(RPMSG)/lib/common/llist.c \
           $(RPMSG)/lib/rpmsg_lite/porting/environment/rpmsg_env_bm.c \
           $(RPMSG)/lib/rpmsg_lite/porting/platform/$(PLAT)/rpmsg_platform.c
START    = $(DEV)/gcc/startup_MIMX9352_cm33.S
# The Ethos-U core driver of Arm (Apache-2.0) without its PMU part
ETHOSU   = $(SDKROOT)/ethos-u-core-driver
NPU_SRCS = $(ETHOSU)/src/ethosu_driver.c $(ETHOSU)/src/ethosu_device_u55_u65.c
FE_SRCS  = $(wildcard $(TOP)/src/phy/fe/*.c)

CPU  = -mcpu=cortex-m33 -mthumb -mfpu=fpv5-sp-d16 -mfloat-abi=hard
DEFS = -DCPU_MIMX9352DVVXM_cm33 -DMCUXPRESSO_SDK -D__STARTUP_CLEAR_BSS -DSDK_OS_BAREMETAL
INC  = -I. -I.. -I$(TOP)/include -I$(TOP)/lib/otxcal -I$(CMSIS) -I$(DEV) -I$(DEV)/drivers -I$(SDK)/drivers/mu1 \
       -I$(SDK)/drivers/common -I$(RPMSG)/lib/include -I$(RPMSG)/lib/include/environment/bm \
       -I$(RPMSG)/lib/include/platform/$(PLAT) -I$(ETHOSU)/include
SDKFLAGS = $(CPU) $(DEFS) $(INC) -Os -g -std=gnu99 -ffunction-sections -fdata-sections \
           -fno-common -ffreestanding -fno-builtin
# The firmware with -O2, the SDK with its own flags (-Os, no builtins).
FWFLAGS  = $(CPU) $(DEFS) $(INC) -g -std=gnu11 -ffunction-sections -fdata-sections \
           -fno-common -Wall -Wextra -Wshadow -Wno-unused-parameter -Werror -ffp-contract=off
FWOPT    = -O2 -ffreestanding
# make RACE_HUNT=1: the race-hunting build of run.c, with random waits in
# the intake (up to 100 us) and in the receiver (up to 3 ms, one block in 8)
FWFLAGS += $(if $(RACE_HUNT),-DFART_M33_RACE_HUNT)
# m33_npu.c without the loader of the A55
FWFLAGS += -DLINHT_M33_FIRMWARE
# lib/otxcal, the estimator of the online TX DC calibration, with the taps
# of fartd (lib/otxcal/CMakeLists.txt) and in single precision only, as
# the front end library; m33_obs.c with the same checks
OTX_TAPS ?= 3
FWFLAGS += -DOTX_TAPS=$(OTX_TAPS)
$(OUT)/fw/m33_obs.o: FWFLAGS += -Wdouble-promotion -Wfloat-conversion
# The NPU driver with the settings of the ethosu_firmware of NXP
# lf-6.6.52-2.2.0 (npu.c), without log and asserts, and with the one
# device of npu.c in place of malloc(), as the firmware has no heap
NPUFLAGS = $(SDKFLAGS) -I$(ETHOSU)/src -DETHOSU_ARCH=u65 -DETHOSU65 -DETHOSU_LOG_SEVERITY=-1 -DNDEBUG \
           -DNPU_QCONFIG=2 -DNPU_REGIONCFG_0=3 -DNPU_REGIONCFG_1=3 -DNPU_REGIONCFG_2=1 \
           -DNPU_REGIONCFG_3=1 -DNPU_REGIONCFG_4=1 -DNPU_REGIONCFG_5=1 -DNPU_REGIONCFG_6=1 \
           -DNPU_REGIONCFG_7=1 -DAXI_LIMIT0_MEM_TYPE=0xb -DAXI_LIMIT1_MEM_TYPE=0xb \
           -DAXI_LIMIT2_MEM_TYPE=0xb -DAXI_LIMIT3_MEM_TYPE=0xb \
           -Dmalloc=npu_dev_alloc -Dfree=npu_dev_free
# the flags of scripts/fe-m33/build.sh
FEFLAGS  = $(CPU) -std=gnu11 -O2 -ffunction-sections -fdata-sections \
           -Wall -Wextra -Wshadow -Wno-unused-parameter \
           -Wdouble-promotion -Wfloat-conversion -Werror \
           -DFART_PHY_NO_VECTOR -ffp-contract=off -I$(TOP)/include
LDFLAGS  = $(CPU) -T fart-m33.ld -Wl,--gc-sections -Wl,-Map=$(OUT)/fart-m33.map \
           --specs=nano.specs --specs=nosys.specs

FW_OBJS  = $(addprefix $(OUT)/fw/,$(FW_SRCS:.c=.o))
SDK_OBJS = $(addprefix $(OUT)/sdk/,$(notdir $(SDK_SRCS:.c=.o)) $(notdir $(START:.S=.o)))
NPU_OBJS = $(addprefix $(OUT)/npu/,$(notdir $(NPU_SRCS:.c=.o)))
FE_OBJS  = $(addprefix $(OUT)/fe/,$(notdir $(FE_SRCS:.c=.o)))
OTX_OBJ  = $(OUT)/fe/otxcal.o
# -MMD: every object depends on the headers it included in its last build,
# and on this Makefile for its flags
DEPFLAGS = -MMD -MP

all: $(SDKROOT)/.fetched
	@$(MAKE) --no-print-directory firmware

firmware: $(OUT)/fart-m33.elf

# again when fetch-sdk.sh changed: it fetches only what is not there
$(SDKROOT)/.fetched: fetch-sdk.sh
	./fetch-sdk.sh $(SDKROOT)
	touch $@

# The version goes into main.o, so main.o depends on a file that changes
# with it, and a package of another commit cannot keep an older firmware.
$(OUT)/version: FORCE | $(OUT)/fw
	@echo '$(VERSION)' | cmp -s - $@ || echo '$(VERSION)' >$@
$(OUT)/fw/main.o: $(OUT)/version
$(OUT)/fw/main.o: FWFLAGS += -DFART_M33_VERSION='"$(VERSION)"'

$(OUT)/fw $(OUT)/sdk $(OUT)/fe $(OUT)/npu:
	mkdir -p $@

$(OUT)/fw/%.o: %.c Makefile $(SDKROOT)/.fetched | $(OUT)/fw
	$(CC) $(FWFLAGS) $(FWOPT) $(DEPFLAGS) -c $< -o $@

$(OUT)/fe/%.o: $(TOP)/src/phy/fe/%.c Makefile | $(OUT)/fe
	$(CC) $(FEFLAGS) $(DEPFLAGS) -c $< -o $@

$(OTX_OBJ): $(TOP)/lib/otxcal/otxcal.c Makefile | $(OUT)/fe
	$(CC) $(FEFLAGS) -std=c99 -DOTX_TAPS=$(OTX_TAPS) $(DEPFLAGS) -c $< -o $@

vpath %.c $(sort $(dir $(SDK_SRCS)))
vpath %.S $(dir $(START))
$(OUT)/sdk/%.o: %.c Makefile $(SDKROOT)/.fetched | $(OUT)/sdk
	$(CC) $(SDKFLAGS) $(DEPFLAGS) -c $< -o $@
$(OUT)/sdk/%.o: %.S Makefile $(SDKROOT)/.fetched | $(OUT)/sdk
	$(CC) $(SDKFLAGS) $(DEPFLAGS) -c $< -o $@

$(OUT)/npu/%.o: $(ETHOSU)/src/%.c Makefile $(SDKROOT)/.fetched | $(OUT)/npu
	$(CC) $(NPUFLAGS) $(DEPFLAGS) -c $< -o $@

$(OUT)/libfartfe.a: $(FE_OBJS)
	rm -f $@
	$(AR) rcs $@ $^

$(OUT)/fart-m33.elf: $(FW_OBJS) $(SDK_OBJS) $(NPU_OBJS) $(OTX_OBJ) $(OUT)/libfartfe.a fart-m33.ld
	$(CC) $(LDFLAGS) $(FW_OBJS) $(SDK_OBJS) $(NPU_OBJS) $(OTX_OBJ) $(OUT)/libfartfe.a -lm -o $@
	$(SIZE) $@
	@$(NM) $@ | awk '{ a[$$3] = $$1 } END { print a["__tcm_bss_end"], a["__tcm_work_start"], \
	    a["__cold_start"], a["__cold_end"] }' | { read d w cs ce; \
	    echo "code TCM free $$((0x$$w - 0x$$d)) B, cold code in the OCRAM $$((0x$$ce - 0x$$cs)) B"; }

-include $(wildcard $(OUT)/fw/*.d $(OUT)/fe/*.d $(OUT)/sdk/*.d $(OUT)/npu/*.d)

clean:
	rm -rf $(OUT)

.PHONY: all firmware clean FORCE
