# SPDX-License-Identifier: GPL-3.0-or-later
# CMake toolchain of the installer build for the Raspberry Pi
# (docker/rpi-pkg.Dockerfile): the aarch64 cross compiler and the arm64
# multiarch libraries of Debian 13, plus the stage directory with the
# libraries built for the package.
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)
set(CMAKE_C_COMPILER aarch64-linux-gnu-gcc)
set(CMAKE_LIBRARY_ARCHITECTURE aarch64-linux-gnu)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(ENV{PKG_CONFIG_LIBDIR} "$ENV{FART_STAGE}/lib/pkgconfig:/usr/lib/aarch64-linux-gnu/pkgconfig:/usr/share/pkgconfig")
