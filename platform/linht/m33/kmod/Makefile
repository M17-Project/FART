# SPDX-License-Identifier: GPL-2.0-only
# linht-m33.ko, the out-of-tree module that holds SAI1 for the M33, for
# the kernel of the LinHT image of kernel.conf. The image has no kernel
# build tree, so build.sh builds that kernel from its public sources as the
# Yocto recipe does, which gives the configuration, the release string and
# the CRCs of CONFIG_MODVERSIONS without a unit. Everything runs in the
# image of docker/linht-kmod.Dockerfile and writes only into build/kmod of
# the top folder. From the top folder:
#
#   make -C platform/linht/m33/kmod image     the Docker image
#   make -C platform/linht/m33/kmod kernel    build/kmod/kernel (once per kernel.conf)
#   make -C platform/linht/m33/kmod module    build/kmod/linht-m33.ko
#
# CI does the same (job kmod) and gives the module to the LinHT package.
TOP   := $(abspath ../../../..)
IMAGE ?= fart-linht-kmod
JOBS  ?= $(shell nproc)
RUN    = docker run --rm -u $$(id -u):$$(id -g) -e HOME=/tmp -e JOBS=$(JOBS) \
         -v "$(TOP)":/work -w /work $(IMAGE)

all: module

image:
	docker build -t $(IMAGE) -f $(TOP)/docker/linht-kmod.Dockerfile $(TOP)/docker

kernel:
	$(RUN) platform/linht/m33/kmod/build.sh kernel

module:
	$(RUN) platform/linht/m33/kmod/build.sh module

.PHONY: all image kernel module
