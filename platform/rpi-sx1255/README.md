# Raspberry Pi with the SX1255 HAT

This platform runs FART on a Raspberry Pi 3, 4 or Zero 2 W with the SX1255 HAT of the M17 Project
under Raspberry Pi OS Lite (64-bit) of Debian 13. FART works with the HAT in revision A and B, and
revision B is recommended for a new build. The HAT has the same SX1255 transceiver as the LinHT,
with its samples on I2S and its registers on SPI, so `fartd` uses the same `alsa` backend. The
board has no PA, no T/R switch and no attenuators. Its helper observes the bursts of the station
through the RF loop-back of the SX1255 (`tx observe`) for the online TX DC calibration of `fartd`.
What these bursts mean on the air is described in the operator's manual, appendix "The SX1255 HAT"
and section "Carrier leakage" of the appendix "The LinHT hardware". This README describes the
build.

The device tree overlay of the HAT is not in this directory, because it lives in the HAT
repository (SX1255_HAT-hw, `sw/overlay`) together with the ID EEPROM image that loads it. The
installer takes the overlay from the commit pinned in `package/sources.conf` and installs it with
the text of its licence, GPL-2.0 as its SPDX header says, in `/opt/fart/share/overlay`. The licence
in the README of SX1255_HAT-hw covers the hardware design, which the installer does not contain.

| Path | What |
|---|---|
| `ctl/` | `fart-rpi-ctl`, the RF path helper (libsx1255 with the fast-turnaround patch, libgpiod): reset on GPIO25, SPI on `/dev/spidev0.0` |
| `rpi.cmake` | the initial cache file of every build for the Pi: compiler flags of the CPUs of the boards and the ALSA period, with the measurements behind them |
| `configs/` | `fartd.ini`, `role-hotspot.ini`, `role-client.ini` (installed to `/etc/fart/`) |
| `systemd/` | `fartd.service`, `fart-web.service`, both enabled by the installer |
| `package/` | the one-file installer: `build.sh`, `install.sh`, `header.sh`, `sources.conf`, the CMake toolchain file |
| `tests/` | `test_package.py`, the content check of a built installer (CI) |

The web UI `fart-web` is not part of the platform, because it is the same program on every board
(`tools/web/`).

The getting started guide (section "Install on the Pi") and the operator's manual (chapter
"Raspberry Pi with the SX1255 HAT") say how to install FART on the Pi and open its web UI.

## Build the installer

`make package-rpi` builds the installer in a Docker container of Debian 13
(`docker/rpi-pkg.Dockerfile`), which has the glibc, the ALSA library and the GCC of Raspberry Pi OS
trixie and cross-compiles for aarch64. The script `package/build.sh` fetches the pinned sources of
`package/sources.conf` (libsx1255 with the fast-turnaround patch of the LinHT package, and the HAT
repository for the overlay), builds FART against the libgpiod of Debian, compiles the overlay with
`dtc` and packs the result into `build/package-rpi/fart-rpi-sx1255-VERSION-aarch64.run`.
`HAT_SRC=DIR` takes the overlay from a local clone of the HAT repository.

The build uses the instructions that all supported boards have: ARMv8-A with the floating point
unit, Advanced SIMD (NEON) and CRC32, tuned for the Cortex-A72 and the Cortex-A53. The processors of
these boards have no cryptography extension, so the build does not use it.

## Build on the Pi

For development, FART builds on the Pi itself in about five minutes on a Pi 3. Install the tools and
libsx1255 with the fast-turnaround patch, then build with the initial cache file of the Pi:

    sudo apt install build-essential cmake ninja-build libasound2-dev libgpiod-dev \
        libsystemd-dev device-tree-compiler
    cmake -C platform/rpi-sx1255/rpi.cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DFART_PLATFORM_RPI_SX1255=ON -DFART_WITH_ALSA=ON
    ninja -C build

`fart-rpi-ctl` is built only when the `sx1255.h` that CMake finds has the fast-turnaround API
(`SX1255_MODE_DRIVER`). Step 3 of `package/build.sh` shows how to build libsx1255 with the patch.
