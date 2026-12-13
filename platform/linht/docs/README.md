# LinHT documentation

The operator's manual describes how to install and operate FART on the LinHT handheld (sources in
[`docs/manual-operator/`](../../../docs/manual-operator/), `make manual` builds it). This file is for developers: it says how to
build the installer, how to build FART on a unit or put a build of the source tree on it, and which
tools and tests run on a PC.

## Building the installer

You can build the installer on a PC from the source tree. The build needs Docker, because it runs
in the image of `docker/linht-pkg.Dockerfile`. That image is Ubuntu 24.04 with the aarch64 cross
compiler, and it has the same glibc (2.39), libsystemd (255) and GCC (13) as the stock image of the
LinHT.

    make package

The result is `build/package/fart-linht-revC-VERSION-aarch64.run`. The first run builds the Docker
image and fetches the sources of the libraries and of the two daemons, which are pinned by commit in
`platform/linht/package/sources.conf`, so it needs a network connection. Later runs keep the fetched
sources in `build/package/src`. The version of the file is the date and the short hash of the last
commit, with `-dirty` added when the tree has changes that are not committed. At a commit with a
release tag the tag takes the place of the date, and `make package RELEASE=TAG` does the same for a
test build. The libraries libsx1255, liblinht-ctrl and raylib are built into the programs, and
`fart-linht-ctl` uses libgpiod of the image, so the package needs only the libraries of the stock
image.

The build puts two patches of `platform/linht/package/patches/` on top of the pinned commits, one for
libsx1255 and one for liblinht-ctrl. The first one switches the mode of the SX1255 with one SPI
transfer and lets the SPI clock be raised, and the second one keeps the GPIO lines of the RF switch
and the PA enable requested between calls. Together they make the change between transmit and
receive fast enough for the MAC. The host test of the installer,
`platform/linht/tests/test_package.py`, runs in `ctest` as `linht_package`. It installs, upgrades,
runs again, rolls back and uninstalls in a directory tree with a stand-in of `systemctl`.

## Building on the unit

On a Rev C the installer is the way to go, and for development `fart-deploy` builds the core
programs on the PC and installs them on a unit with the package (next section). On a Rev B, FART
builds on the unit, which has GCC, CMake and the stock libsx1255 and liblinht-ctrl. Everything goes
under `/opt/fart`, and the two libraries of the branch `fast-turnaround` go there as private static
copies, so that nothing in `/usr` changes:

    cd /opt/fart/src/libsx1255 && make libsx1255.a &&
        cp libsx1255.a /opt/fart/lib/ && cp sx1255.h /opt/fart/include/
    cd /opt/fart/src/liblinht-ctrl && make liblinht-ctrl.a &&
        cp liblinht-ctrl.a /opt/fart/lib/ && cp include/liblinht-ctrl.h /opt/fart/include/
    cd /opt/fart/src/fart
    cmake -C platform/linht/linht.cmake -S . -B build -DCMAKE_PREFIX_PATH=/opt/fart \
          -DCMAKE_BUILD_RPATH=/opt/fart/lib -DCMAKE_BUILD_TYPE=Release
    cmake --build build -j2
    platform/linht/scripts/fart-mode install --callsign N0CALL

The CMake option `FART_WITH_ALSA` (`AUTO`, `ON` or `OFF`) selects the `alsa` backend, and
`fart-linht-ctl` is built when both libraries are found. The initial cache file
`platform/linht/linht.cmake` sets the ALSA period and the capture buffer of the LinHT, which the
manual describes in the appendix on the LinHT hardware, section "Timing". It also lets the compiler
use the Cortex-A55 (`-mcpu=cortex-a55` and fused multiply-add in the burst detector).
`fart-mode install` installs such a build of the source tree, and it is not used on a unit that has
the package.

## fart-deploy

    fart-deploy [--rev REV] [--no-restart] UNIT...
    fart-deploy --rollback STAMP UNIT...
    fart-deploy --status UNIT...

`fart-deploy` (`platform/linht/scripts/`) runs on a PC in the source tree and updates only `fartd`,
`fartctl` and `fart-linht-ctl` on one or more units, which it reaches as `root@UNIT` over `ssh`. It
builds the three programs of the git revision REV (default `HEAD`) once on the PC with the
toolchain and the pinned libraries of the installer (`make deploy-programs`, in a container of the
image of `make package-image`). Then it works on all units at the same time: on each it copies them
over with `scp`, keeps the installed ones in `/opt/fart/bin.snap-STAMP`, installs the new ones and
writes REV to `/opt/fart/COMMIT`. The configuration, the units, the field UI and the other tools
stay as they are, and changes in the working tree that are not committed are not deployed.

| Option | Meaning |
|---|---|
| `--rev REV` | the revision to build, `HEAD` |
| `--no-restart` | do not restart `fartd`, without it `fartd` restarts only when it was running |
| `--rollback STAMP` | put the programs of `/opt/fart/bin.snap-STAMP` back; a snapshot that is missing or lacks one of the three programs is refused before `fartd` stops |
| `--status` | the installed revision, the state of `fartd` and its profile |
| `-h`, `--help` | print the usage text |

It needs Docker on the PC, root access over `ssh` and a full package on each unit, because only the
three programs change. The exit status is 1 when a unit failed, and the message names the snapshot
for the rollback.

## Tools on the PC

`field-test-analyse.py` (`platform/linht/field-test/`) merges the logs of both units of a field test
by run id:

    field-test-analyse.py [-o OUTDIR] [--run RUN_ID] [--plots] DIR [DIR...]

A DIR is a copy of `/var/lib/fart-ftest` of a unit, or any directory that holds run directories at
any depth. For each run it writes `OUTDIR/RUN_ID/summary.md` and `summary.csv` with one row per step
and both units merged, and with `--plots` also `plots.png` with SNR, PER, goodput and battery power
per step, for which it needs matplotlib. `-o`, `--out` sets OUTDIR (default `field-test-report`) and
`--run` limits the output to one run id. The exit status is 0, and 1 when it finds nothing to
analyse.

`chan-survey.py` (`platform/linht/scripts/`) shows the occupancy of the channels from an I/Q capture
of complex float32 samples, for example of the control command `iqtap`, which you make before the
first transmission on a frequency:

    chan-survey.py FILE --rate S/S --center HZ [--lo HZ] [--hi HZ] [--raster HZ]
                   [--nfft N] [--slice S] [--dc-guard HZ] [--json FILE]

For each channel of the raster it prints the mean power, the highest power of one time slice and the
share of slices that are more than 6 dB above the median of the channel. The power is in dBFS,
because the tool does not know the gain of the receiver. It needs numpy.

| Option | Meaning, default |
|---|---|
| `--rate S/S` | sample rate of the file, required |
| `--center HZ` | carrier of the capture, required |
| `--lo HZ`, `--hi HZ` | edges of the span, default the whole capture |
| `--raster HZ` | channel width, 25000 |
| `--nfft N` | FFT length, 4096 |
| `--slice S` | time slice, 0.1 s |
| `--dc-guard HZ` | ignore this many Hz on both sides of the carrier (DC, own LO), 500 |
| `--json FILE` | write the result to FILE too |

`inject-keys.py` (`platform/linht/field-ui/dev/`) presses keys of the keypad without a finger, for
bench tests of the field UI on the unit, and the installer puts it into `/opt/fart/share/field-ui`.
[`field-ui/README.md`](../field-ui/README.md) describes it.

## Tests

The scripts of the LinHT have host tests in `ctest`. `field_scripts`
(`platform/linht/tests/test_field.py`) tests the NMEA parser, the distance, the parsers of the
control and monitor output and the link budget models against Table 9 of ITU-R P.1411. It also runs
the logger against a stand-in of `fartd` and then analyses two sessions. `field_test` tests
the schedules, the interlock and the verdicts of the field test without `fartd`, and `field_ui` tests
the field UI. `ctest -R 'patest|field_ui'` runs the host tests of the PA test and the field UI. The
whole two-unit test runs as root in a container, with the real `fartd` in network namespaces and the
front end model of the virtual radio (`[radio] sim_frontend`):

    platform/linht/field-test/field-test-sim-docker.sh [-o OUTDIR] [SCENARIO...]

Its scenarios are `run`, `cut`, `pa`, `range`, `stop`, `multi`, `twins` and `samecall`, and without a
scenario it runs all of them.

The link mode with a laptop (operator's manual, chapter "Link mode with a laptop") runs end to end
in the same way, with two stations and two laptops in network namespaces, the real `fartd` and
`fart-link` and a simulated channel, and both laptops have the address 10.17.17.1:

    platform/linht/link/link-sim-docker.sh [-o OUTDIR] [-p PROFILE] [-q] [-a]

`-p` chooses the profile, `-q` makes a quick run and `-a` uses automatic node addresses. The host
tests are `ctest -R link_mode` and, for the routes of `fartd`, `ctest -R daemon_e2e_runtime`. The
station on a LinHT answers later than the simulated channel (`[mac] phy_rx_latency_us`), so the
round trip times on the units are longer than in this simulation.
