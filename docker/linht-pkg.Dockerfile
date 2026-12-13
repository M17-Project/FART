# Cross build of the LinHT installer (make package).
#
# Ubuntu 24.04 has the same glibc (2.39), libsystemd (255) and GCC (13)
# as the LinHT Rev C stock image (Yocto scarthgap), so programs linked
# here run on the unit. Its libgpiod is 1.6, the image has 2.1: build.sh
# builds libgpiod 2.1 to link against the libgpiod.so.3 of the image. The image installs the
# target libraries as arm64 packages (multiarch) and uses the aarch64
# cross compiler, so no QEMU is needed. The image also has the host
# compiler, and zlib for both architectures, because the configure script
# of mandoc runs its tests on the host. arm-none-eabi-gcc builds the M33
# firmware of the backend linht-m33.
FROM ubuntu:24.04

ENV DEBIAN_FRONTEND=noninteractive

# amd64 from the main archive, arm64 from the ports archive.
RUN sed -i 's/^Types: deb$/Types: deb\nArchitectures: amd64/' /etc/apt/sources.list.d/ubuntu.sources && \
    printf '%s\n' \
      'Types: deb' \
      'URIs: http://ports.ubuntu.com/ubuntu-ports' \
      'Suites: noble noble-updates noble-security' \
      'Components: main universe' \
      'Architectures: arm64' \
      'Signed-By: /usr/share/keyrings/ubuntu-archive-keyring.gpg' \
      > /etc/apt/sources.list.d/ports.sources && \
    dpkg --add-architecture arm64 && \
    apt-get update && \
    apt-get install -y --no-install-recommends \
      ca-certificates curl xz-utils git patch make cmake ninja-build pkg-config python3 file \
      gcc-aarch64-linux-gnu g++-aarch64-linux-gnu binutils-aarch64-linux-gnu libc6-dev-arm64-cross \
      libasound2-dev:arm64 libsystemd-dev:arm64 \
      libdrm-dev:arm64 libgbm-dev:arm64 libegl-dev:arm64 \
      libgles-dev:arm64 gcc libc6-dev zlib1g-dev zlib1g-dev:arm64 \
      gcc-arm-none-eabi libnewlib-arm-none-eabi && \
    rm -rf /var/lib/apt/lists/*
