#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The packages of the CI jobs build (gcc, clang, asan-ubsan), fe-m33,
# fe-32bit and reuse on Ubuntu 26.04. docker/ci.Dockerfile runs this script to make the
# prebuilt image of these jobs, and a job runs it in a clean ubuntu:26.04
# when the image cannot be pulled (.github/ci-image.sh), so the list is
# kept in one place. The REUSE tool goes into its own virtual environment
# in /opt/reuse, because Ubuntu does not package the pinned version.
set -eu

export DEBIAN_FRONTEND=noninteractive
apt-get update
apt-get install -y --no-install-recommends \
    build-essential gcc-multilib clang cmake ninja-build libasound2-dev libsystemd-dev \
    python3 python3-venv git ca-certificates xz-utils zstd procps iproute2 file shellcheck \
    gcc-arm-none-eabi binutils-arm-none-eabi libnewlib-arm-none-eabi
rm -rf /var/lib/apt/lists/*

python3 -m venv /opt/reuse
/opt/reuse/bin/pip install --no-cache-dir 'reuse[charset-normalizer]==6.3.0'
