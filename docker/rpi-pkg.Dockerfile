# Cross build of the installer for the Raspberry Pi with the SX1255 HAT
# (make package-rpi).
#
# Debian 13 (trixie) is the base of Raspberry Pi OS trixie: the same glibc
# (2.41), libsystemd (257), ALSA library and GCC (14), so programs linked
# here run on the Pi. The image installs the target libraries as arm64
# packages (multiarch) and uses the aarch64 cross compiler, so no QEMU is
# needed. libgpiod-dev:arm64 links fart-rpi-ctl against libgpiod.so.3 of
# Debian, which the installer installs on the Pi (libgpiod3). dtc compiles the
# device tree overlay of the HAT, and python3 makes the man pages.
FROM debian:trixie

ENV DEBIAN_FRONTEND=noninteractive

RUN dpkg --add-architecture arm64 && \
    apt-get update && \
    apt-get install -y --no-install-recommends \
      ca-certificates curl xz-utils git patch make cmake ninja-build pkg-config python3 file \
      gcc-aarch64-linux-gnu binutils-aarch64-linux-gnu libc6-dev-arm64-cross \
      libasound2-dev:arm64 libsystemd-dev:arm64 libgpiod-dev:arm64 device-tree-compiler && \
    rm -rf /var/lib/apt/lists/*
