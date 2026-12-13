# Platforms

Each directory under `platform/` contains the programs, configuration and
tests for one board that runs FART: the programs that own the RF path of the
board, its configuration, its systemd units and install script, its test
tools, and a short description of its hardware. Start with `rpi-sx1255/`
(a Raspberry Pi with the SX1255 HAT, the quickest way to a station), then
`linht/` for the LinHT handheld. The core that all boards share (`src/`,
`include/`, `tools/` and `scripts/`) is described in the README at the top
of the repository.

## Core dependencies

The core builds on every supported host, so it never includes, links or
names anything from `platform/`. The test `core_independent`
(`scripts/check-core-independent.py`, run by `ctest`) checks `src/` and
`include/` and fails when a file there does one of these things:

- has a path into `platform/`,
- names a library or header that only a board has (liblinht-ctrl,
  libsx1255, libgpiod, raylib, the charger lease) or a program of a
  platform,
- has a name with "linht" in its code.

Comments and messages in the core may name a board as an example. When a
platform needs a feature in the core, add it in a form that other boards can
use, such as a request of the RF path helper protocol (below) or a setting in
`fartd.ini`.

## Boards

The table also shows on which hardware FART has been tried:

| Directory | Hardware | Status |
|---|---|---|
| [`rpi-sx1255/`](rpi-sx1255/) | Raspberry Pi 3, 4 or Zero 2 W with the SX1255 HAT of the M17 Project: SX1255 transceiver on I2S and SPI, no PA | runs on a Raspberry Pi 3 with the HAT in revision A or B (B for a new build), installer for Raspberry Pi OS (64-bit) of Debian 13 |
| [`linht/`](linht/) | LinHT handheld: NXP i.MX93, SX1255 transceiver, GRF5604 PA, BQ25792 charger, keypad and 160x128 display | runs on LinHT Rev B and Rev C (Rev D not tested), installer for Rev C |
| [`generic/`](generic/) | any Linux host: the unit template `fartd@.service` for several instances and the example of a router with two radios (backhaul and hotspot) | no radio backend or helper of its own |

The Raspberry Pi with the SX1255 HAT uses the same `alsa` backend as the
LinHT, so `rpi-sx1255/` has only its helper, its configuration, its units
and its installer. The web UI `fart-web` (`tools/web/`) runs on both
boards.

The directory `platform/linht/` is laid out like this:

| Path | What |
|---|---|
| `backends/` | the radio backends of `fartd` for the LinHT: `linht-hwd` (`backend_hwd.c`) and `linht-m33` (`backend_m33.c`) |
| `ctl/` | `fart-linht-ctl`, the RF path helper (libsx1255, liblinht-ctrl), the quiet lease of the charger daemon |
| `patest/` | standalone PA test: `fart-pa-test`, `fart-pa-safe` |
| `m33/` | the receiver front end on the Cortex-M33: the firmware `fart-m33.elf`, the kernel module `linht-m33`, the boot script of the shared region and the test program `fart-m33` |
| `field-ui/` | `fart-field-ui`, the keypad UI on the display |
| `field-log/` | field logger (GNSS, battery), analysis, link budget |
| `field-test/` | the two-unit field test and its analysis |
| `link/` | `fart-link`, the link mode: the laptops on the USB links of the units reach each other over FART (the operator's manual, chapter "Link mode with a laptop") |
| `scripts/` | `fart-mode` (install, test mode on and off), `fart-deploy`, `chan-survey.py` |
| `package/` | the one-file installer for the Rev C (`make package`, the operator's manual, chapter "Install on a LinHT") |
| `systemd/` | the units: `fartd.service`, `fart-field.target` and the others |
| `configs/` | `fartd.ini`, `role-client.ini`, `role-hotspot.ini`, `pa-test.conf`, `field-test.conf`, `link.conf` (installed to `/etc/fart/`) |
| `docs/` | the LinHT documentation is the operator's manual (`docs/manual-operator`), and [`README.md`](linht/docs/README.md) says how to build it, the installer and FART on the unit, and describes the tools for development |
| `tests/` | host tests (no hardware): configuration, scripts, field UI |

## What a platform provides

To add a board, provide these six parts:

1. **A radio backend and its keys.** `fartd` selects the backend with
   `[radio] backend` in `fartd.ini`. A board with an I/Q transceiver on
   one I2S interface (capture and playback on one clock) uses `alsa`. Its keys
   are `rx_device`, `tx_device` (default `hw:SX1255,0` and `hw:SX1255,1`),
   `radio_rate`, `block_len` and the timing keys `tx_buffer_us`,
   `tx_cushion_us`, `tx_key_lead_us`, `tx_tail_us` and `rx_guard_us`.
   The ALSA period and the capture buffer are not keys of `fartd.ini`,
   because the build fixes them for each board. A platform sets them in an initial cache file
   for `cmake -C` (`FART_ALSA_PERIOD_US`, `FART_ALSA_RX_BUFFER_US`, the
   LinHT in `platform/linht/linht.cmake` with the measurements behind
   its values), and without one the build takes the generic defaults of
   `src/radio/CMakeLists.txt` (1024 us and 65536 us).

   A backend of `fartd` is a pair of a sample path (`include/fart/radio.h`)
   and the control of the RF path that goes with it, and the table in
   `src/daemon/backend.h` holds them by name. A sample path that does not
   depend on the board goes into `src/radio/`. A backend that belongs to
   one board stays in `platform/<board>/`: its file defines a
   `const struct fd_backend` with the name, the control, the open function
   and the counters, and its `CMakeLists.txt` calls
   `fart_radio_backend(ENTRY SOURCE...)`, which builds the file into
   `fartd` and puts the entry into the table. The core never names it.

   A board whose receiver front end runs on another core gives `fartd`
   no samples. Its sample path delivers blocks with the power and the
   busy flag of the front end instead. It hands the events of the front
   end to the sink that the station passes to the open function, takes
   the settings of `fart_radio_set_fe()` and sends the bursts of
   `fart_radio_send_burst()` at their start index. The records for all
   of this are in `include/fart/fe_proto.h`, and the flag
   `FD_BACKEND_SPLIT` of the entry tells `fartd` about the split. The backend
   `virtual-split` of the core (`src/radio/split.c` with `fart-fe` on
   the simulated medium) is the reference: with it the frames of a
   station are the same, bit for bit, as with `virtual`
   (`tests/daemon/run_split.sh`).

2. **An RF path helper.** The backend carries samples only, so one other
   program owns the T/R switch, the synthesizer, the gains and the PA. The
   section "RF path helper protocol" below specifies how `fartd` talks to it.

3. **A configuration.** This is `configs/fartd.ini` with the backend keys, the
   helper command, the `[txpower]` levels of the board, the MAC timing
   measured on the board (`turnaround_us`, `phy_rx_latency_us`, per
   `[profile N]` where it differs) and the `[safety]` limits. Settings
   that a program on the board changes (the SET screen of a UI) go to a
   small file of their own that `fartd.ini` loads with `include =
   -PATH` at its end, so the program never edits `fartd.ini`. A host test
   loads the configuration (see `linht/tests/test_linht_config.c`).

4. **Installation and services.** The board needs a script that installs the programs to
   `/opt/fart/bin`, the configuration to `/etc/fart/` and the units to
   `/etc/systemd/system`, and it makes the commands reachable in the `PATH`
   of the board, also for a command over ssh (on the LinHT: links in
   `/usr/bin`). It must not overwrite an existing `fartd.ini`
   (see `linht/scripts/fart-mode`). The installed paths and unit names are the
   same on every board.

5. **Build and tests.** The board has its `platform/<board>/CMakeLists.txt`,
   and its name is in the list of `platform/CMakeLists.txt`. Each board has the
   option `FART_PLATFORM_<BOARD>`, on by default. A part that needs a
   library of the board is built only when the library is found, so every
   host configures and builds the platform and runs its host tests.

6. **Documentation.** The operator's manual has an appendix for each radio board (the LinHT, the
   SX1255 HAT of the Raspberry Pi) that describes its hardware as FART uses it. The appendix
   covers the interfaces, the GPIO lines, the program responsible for each
   hardware interface, and the limits that matter for an operator or a developer.

## RF path helper protocol

`fartd` starts the RF path helper of the board with `[radio] ctl_cmd` through `/bin/sh -c`. `%f` in the
command is replaced by the LO frequency in Hz (`center_hz +
freq_corr_hz - low_if_hz`), and `%b` by the 99 % occupied bandwidth of
the profile plus twice the low IF, in Hz. `fartd` adds `--pa-allow --pa-max-drive DB` when `[txpower]
pa_allow = yes`. DB is `[txpower] pa_max_drive_db`, which is the highest
drive (mixer plus DAC gain) of a level with the PA. The helper reads
requests and sends answers through the same socket, which is its
standard input and output, one line per message (`include/fart/radio.h`,
`src/radio/ctl_cmd.c`):

| Request | Answer | Needed |
|---|---|---|
| (start) | `ready` when the radio is set up, within 5 s | yes |
| `tx`, `rx` | `ok` when the RF path is in that state, or `err TEXT` | yes |
| `level PA MIX DAC` | `ok pa=N mix=F dac=N` (the gains that the transceiver holds now) | for `[txpower]` levels |
| `atten DB1 DB2` | `ok` | for `fartctl atten` |
| `rxgain LNA PGA` | `ok lna=N pga=N` | for `fartctl rxgain` |
| `status` | `ok ... pa=N mix=F dac=N ...` | for the start without a level table |
| `observe`, then `tx observe STEPS`, `tx observe boot STEPS`, `tx observe temp` in place of `tx` | `ok`, and `ok pa=N err=-\|STEP` to the `rx` after an observed `tx` | for the online TX DC calibration and the die temperature; without it `fartd` uses the pairs of `[radio] tx_dc` |
| `freq HZ` | `ok hz=F` (the new LO frequency), in receive state only | for `fartctl freq` (carrier and correction at run time) |
| `span HZ` | `ok bw=F` (the signal width that the transmit range check uses now), or `err TEXT` when the signal leaves the range | for `fartctl profile N` (the new width, `%b` of the new profile) |
| `rate HZ` | `ok rate=F`, in receive state only; `err TEXT` for a rate that the transceiver does not take | for `fartctl profile N` to another sample rate |
| `mute`, `unmute` | `ok` | optional |
| `active 0 WHY` / `active 1 WHY` | `ok` (the LinHT helper adds its charger state) | optional: reports whether the radio is idle or in use, WHY is `[radio] active`: `tx` (the transmitter switch) or `always` (a test session) |
| `link 0` / `link 1` | `ok` (the LinHT helper answers `ok link=N`) | optional: a partner is associated (a client with a lease, a hotspot with a client, a peer with a partner), so an answer must come within the turnaround of the MAC |

`fartd` sends `active` after the start and at each change of the state,
never while a burst goes out. A board may hold resources only while the
radio is in use, and on the LinHT the RF helper uses it to decide when to
request a quiet lease of the charger (charger in the high-impedance
state). If the helper answers `err unknown request`, `fartd` stops
sending this request. `link` follows the same rules. It tells the
platform when the host must be able to answer within the turnaround.
The platform alone chooses its idle states from it, on the LinHT later
a mode of `imx93-lpm`, and `fartd` knows nothing of them.

`rate` comes while the I/Q stream is stopped (`fart_radio_reopen()`
in `include/fart/radio.h`). The helper then sets the transceiver to the
rate, sets the carrier and the RX and TX gains again, and goes to
receive state. The LinHT helper resets the SX1255 for this and repeats
the whole set-up of its start. `fartd` sends `rate` again, also for the
same rate, when the first DC estimate of the new stream is near full
scale (the I2S frames of the transceiver and of the PCM device do not
line up), at most three times. `fartd` first asks for the lowest of the profile
rate times 1, 2, 4 and 8 and takes the next one after `err` (the LinHT
helper takes 125000, 250000 and 500000, with 125000 for the 25 kHz
profiles and 250000 for the 110 kHz ones). A helper that answers
`err unknown request` cannot change the rate, so `fartd` keeps its
profile and reports the error, and the way to the new profile is a
restart of `fartd`. A helper without `span` is accepted only for a
profile that is not wider than the one of its start.

A helper that cannot handle a request while the RF path is keyed answers
`err in transmit state`. `fartd` does not send these requests during its
own bursts, but the T/R switch of a hardware backend can lag behind the
burst by a few milliseconds. A request from the control socket that
arrives during a burst, in `fartd` or in the helper, waits in `fartd` for the end
of the burst and is then done between two bursts. The client gets the
answer with the applied state at that moment, or `error: transmitting for
more than 1000 ms, not applied` when the station did not stop sending
for 1 s, so a script needs no retry loop.

`tx observe STEPS` is a `tx` whose transmit state keeps the receiver
on, so that it hears the burst. The RX LO is then `STEPS` synthesizer
steps above the TX LO. `STEPS` counts steps of the SX1255 (32 MHz /
2^20, 30.5 Hz) on every board, so the helper of another transceiver
puts its RX LO the same distance in hertz above the TX LO, because
`fartd` computes the rotation of the observed burst from it. The helper
chooses the path and the RX gains.
While the PA is off it uses the RF loop-back of the transceiver, and on
the LinHT with the PA on it uses the output of the PA, which reaches the
receiver on the board behind the attenuators. `tx observe boot STEPS`
holds the PA off for a bootstrap burst of a level without a pair.
`tx observe temp` puts the die temperature sensor of the SX1255 on the
RX ADC instead. The `rx` after it puts the receiver back
and answers `ok pa=N err=-`, with the PA state of the burst in `N`. In
place of `-` it gives the step that failed, and then the samples are
spoiled. `fartd` asks `observe` once at the start, and a helper that
answers `err unknown request` has no observation
(`platform/linht/ctl/fart-linht-ctl.c` has the details).

An answer takes at most 500 ms. A request that the board cannot carry
out gets `err TEXT`, and `fartd` reports the text. The helper must go to
receive state when its input closes, when it gets a signal, and when
`tx` lasts longer than its own time limit. It must refuse `tx` without
its own allow option and when the signal is outside the allowed range
(at the start and for each `freq`), it must refuse a PA level above
`--pa-max-drive`, and it must never enable a PA unless `--pa-allow` is
given. The reference implementation is `platform/linht/ctl/fart-linht-ctl.c`.
