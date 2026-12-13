#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The parts of the NXP MCUXpresso SDK, rpmsg-lite, CMSIS and the Ethos-U
# core driver that the M33 firmware builds from (BSD-3-Clause and
# Apache-2.0), fetched at pinned tags into a folder that is not part of
# the repository:
#
#   fetch-sdk.sh DIR          (the Makefile uses build/m33-sdk)
#
# mcux-sdk: the device headers, the startup code and the messaging unit
# driver of the MIMX9352; rpmsg-lite: the RPMsg link to Linux; CMSIS_5:
# the core headers of Arm, which the SDK of this version keeps apart;
# ethos-u-core-driver: the driver of the NPU by Arm, 22.08, the version
# that NXP built the ethosu_firmware of lf-6.6.52-2.2.0 from.
set -eu
DIR=${1:?folder}
mkdir -p "$DIR"
sparse() { # NAME URL TAG PATH...
    name=$1 url=$2 tag=$3
    shift 3
    [ -d "$DIR/$name/.git" ] && return 0
    git -c advice.detachedHead=false clone -q --depth 1 --filter=blob:none --sparse -b "$tag" "$url" "$DIR/$name"
    git -C "$DIR/$name" sparse-checkout set "$@"
}
sparse mcux-sdk https://github.com/nxp-mcuxpresso/mcux-sdk MCUX_2.16.100 \
    devices/MIMX9352 drivers/mu1 drivers/common
sparse rpmsg-lite https://github.com/nxp-mcuxpresso/rpmsg-lite v5.1.2 lib
sparse CMSIS_5 https://github.com/ARM-software/CMSIS_5 5.9.0 CMSIS/Core/Include
sparse ethos-u-core-driver \
    https://git.gitlab.arm.com/artificial-intelligence/ethos-u/ethos-u-core-driver.git 22.08 \
    include src
