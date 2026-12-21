# The front end on the Cortex-M33

The i.MX 93 of the LinHT has a Cortex-M33 next to the two A55 cores. This folder lets the M33 run
the front end of FART (`libfartfe`, `include/fart/fe.h`) on the SX1255, so that the A55 no longer
serves the sample stream. The M33 reads SAI1 itself through the eDMA, runs the stage `cond` (DC
removal and decimation), the receiver of one profile, the energy detector and the spectrum rows of
the busy detector, and it sends the bursts of the station through the stage `txcond` and SAI1. It
talks to `fartd` in the records of `include/fart/fe_proto.h` through shared memory, as `fart-fe`
talks to the split backend through a socket, so the back end of FART on the A55 gets the events of
the receiver and one block record per block instead of the samples.

`fartd` uses all this as its radio backend `linht-m33` (`../backends/backend_m33.c` and
`radio_m33.c`). The other LinHT backend, `linht-hwd`, keeps the front end in `fartd` with the
samples from ALSA, and one line of `fartd.ini` chooses between them:

```
[radio]
backend = linht-m33          # or linht-hwd
```

After `systemctl restart fartd` the unit runs the other backend, because `fart-mode radio-owner
start` (`ExecStartPre` of `fartd.service`) gives SAI1 to the backend of the line. The field UI
chooses the backend at run time in SET, Backend. It writes the same line into
`/etc/fart/radio.ini`, which `fartd.ini` includes at its end, and restarts `fartd`, while
`fart-mode` reads the line from both files. When the module,
the firmware or the shared region is missing, `fartd` stops with the reason in its log and does not
fall back to `linht-hwd`. The backend runs the stream of the SX1255 at 125 kS/s, for the profiles of
62.5 kS/s. The 110 kHz profiles need 250 kS/s, where the front end on the M33 falls behind the eDMA, so
`radio_rate = 250000` (which the field UI writes into `radio.ini` with a 110 kHz profile) stops `fartd`
with that reason too, and a switch to a 110 kHz profile at run time is refused.

| Path | What |
|---|---|
| `firmware/` | `fart-m33.elf`, the firmware (GPL-3.0-or-later), built with `arm-none-eabi-gcc` against parts of the NXP MCUXpresso SDK, rpmsg-lite, CMSIS and the Ethos-U core driver of Arm (BSD-3-Clause and Apache-2.0), which `fetch-sdk.sh` fetches at pinned tags |
| `kmod/` | `linht-m33.ko`, the out-of-tree kernel module (GPL-2.0-only) that holds SAI1 for the M33 and gives the shared region to user space as `/dev/linht-m33` |
| `boot/` | `boot-m33shm.txt`, the U-Boot script that reserves the shared region |
| `m33_shm.h` | the layout of the shared region, used by the firmware, the backend and `fart-m33` |
| `m33_ring.c` | the record rings of the shared region, the same code in the firmware and on the A55 |
| `m33_npu.c` | the table of NPU networks in the shared region: its check, the same code in the firmware and on the A55, and on the A55 the loader |
| `radio_m33.c` | the sample path of the backend `linht-m33` on the A55 |
| `fart-m33.c` | `fart-m33`, a test program: runs the firmware live or over a recording and writes the events into a file, prints the status page, loads NPU networks and runs them |
| `tests/` | host tests of the rings, of the table of NPU networks and of the backend against a simulated firmware on a simulated region |

## How it works

The pins stay with Linux. The RF path helper (`fart-linht-ctl`) sets up the SX1255 over SPI and
switches the RF path between receive and transmit state, as it does for `linht-hwd`, and the
firmware touches only SAI1 and eDMA1 channels 22 (receive) and 21 (transmit). In a run of `fartd`
the transmitter of SAI1 sends a TX ring frame by frame, zeros or a burst, as the ALSA backend plays
zeros while it does not transmit. In a run of `fart-m33` its data line is off. SAI1 normally belongs to the ALSA driver `fsl-sai`, which is unbound for an M33
session, and the module `linht-m33` is bound in its place. The module keeps the bus clock of SAI1 on,
which the M33 cannot do itself, and maps the region for user space. It also watches the frame count
of the firmware: when the count stands still for 100 ms during a live run, the firmware has died with
the eDMA still running, and the module stops SAI1 and the eDMA channels. Bound back to `fsl-sai`, the
ALSA card works as before for every other program.

The shared region is 8 MiB of DDR at `0xa4220000`, the node `m33-shm@a4220000` of `/reserved-memory`
with `no-map` and the compatible string `linht,m33-shm`. The device tree of meta-linht-hardware has the
node, and on an older image the boot script of `boot/` adds it (see below). The other reserved memory
of the image ends at `0xa4220000` with the buffers of RPMsg, and the region follows it. It holds a
status page written by the M33, a control page written by the A55, a crash record of the fault
handler, the table of NPU networks with an area of 1984 KiB for their command streams, weights and
arenas, the up ring and the event ring of 2 MiB each (records from the M33), the down
ring of 1 MiB (records to the M33), the TX ring of 512 KiB that eDMA1 channel 21 reads and the replay
ring of 512 KiB (`m33_shm.h`).

The A55 writes the stream (radio rate, DC corner, I/Q sense, TX level and the mute times around a
burst) into the control page, the SETTINGS record into the down ring, and sends a command over the
RPMsg endpoint `rpmsg-raw` (`/dev/rpmsg0` through the kernel driver `rpmsg_char`):

| Command | Reply | What |
|---|---|---|
| `info` | `fart-m33 VERSION shm=N clk=HZ up=MS` | the version (`git describe` of the build), the version of the shared region and the clock |
| `live` | summary of the run | a live run from SAI1 until the A55 sets `stop` or the duration ends |
| `replay` | summary of the run | the same over frames that the A55 writes into the replay ring, at the radio rate, without a transmitter |
| `status` | summary of the last run | |

A run sends INFO first and then, for every block, the events of the receiver, a spectrum row when
one is due (at most every `fe_spectrum_ms`), and the BLOCK record with the power of the energy
detector and the flags busy and blanked. After a BLOCK record the A55 gets the message `k` as a
doorbell, which wakes `fartd` as the period interrupt of ALSA does, and the M33 sends the next one
only after the A55 has counted the last one in the control page. A burst comes as TX records with
its start index, goes through `txcond` into the TX ring at the frame of that index and ends with
TXDONE. The receiver is muted from `tx_key_lead_us` before the burst to `tx_tail_us + rx_guard_us`
after it. The T/R switch stays with `fart-linht-ctl`. The keyer of `fartd` keys it at the times that
the clock pair of the status page gives, which is the frame count of the receive ring with the
system counter of the i.MX 93 at the same moment (the A55 reads that counter as `cntvct_el0`). A burst leaves `tx_cushion_us +
tx_key_lead_us` after its start index (1.8 ms with the values of the LinHT). That is the time of the
station after its block, as with `linht-hwd`, and the lead of the keyer in place of the playback
buffer of `linht-hwd` (`tx_buffer_us`, 1.5 ms), which the M33 does not need. A burst therefore leaves
0.7 ms earlier than with `linht-hwd`, which is inside `turnaround_us` of the MAC, so units on the two
backends work together. A burst that `fartd` hands over less than the lead of the keyer
(`tx_key_lead_us`, 100 frames at 800 µs, and at least the 48 frames of the eDMA margin) before its
first frame gets a later start in its TX records, and `fartd` tells the station by how much. So a
late burst goes on air one key lead after the hand-over, and the T/R switch gets its full lead as
for a burst in time. When the M33 takes the first TX record of a burst, it writes the frame where
the burst begins into the status page (the start report of `m33_shm.h`). That frame is later than
the records say when the M33 read them after their start less its margin, for example in a long pass
of its receiver. The keyer releases the T/R switch only after it has read the report, for the end of
the burst where the M33 put it, so the RF path covers every frame on air. Transmit state was asked
for the start of the records, so it comes early by the move, while the M33 sends zeros.
`fe_tx_late` counts the bursts that the M33 moved, `fe_tx_head_lost` those whose first frame the eDMA
had sent before the M33 wrote it (a check of the margin, it must stay 0), and `fe_tx_handover_us` the time from the end of
the block of a tick to the hand-over of its burst.

On a quiet channel, 100 ms after the last event, busy block or burst, `fartd` leaves the last
doorbell uncounted, so that the M33 sends no more of them, and takes four blocks at a time when
the clock pair says that they are due. That saves the A55 most of the interrupts and task switches
that a station which only listens costs. With traffic every block rings again.

RX sleep (`rx_sleep`) works as with `linht-hwd`: the backend ends the live run, so that SAI1, its
eDMA and the M33 rest, and it starts a new run when the receiver wakes.

For the online TX DC calibration and the die temperature the M33 observes the burst itself
(`m33_obs.h`), so the backend has no measurement mode. `fartd` sends an OBSERVE record with the
kind of the observation and the settings of `lib/otxcal` at the radio rate, each field in its own
place in the record, and the M33 observes the next burst that begins after it. The keyer of the
backend asks the RF path helper for the same burst with `tx observe`. The TX tick copies its frames
as it writes them into the TX ring, and the intake copies the RX frames of the same numbers plus the
delay window from the RX ring, which holds them although the receiver is muted. The capture ends
with the last of these frames. The receiver then runs the job of `lib/otxcal` (delay search and
estimate) in slices, or the mean of the sensor for the die temperature, and sends the result in an
OBS record through the event ring. TX and RX run on the clock of SAI1, so the delay through the
loop-back stays inside one window of 128 frames. The tracker, the bootstrap and the store stay in
`fartd` as with `linht-hwd`.

The eDMA writes the samples into a ring of 32 KiB in the data TCM when it fits behind the block of
the front end, else into 64 KiB of the OCRAM, and `fartd` always asks for the OCRAM so that a change
of the profile cannot run into the ring. The stack lies at the end of the code TCM with the work area
of the energy detector, the transmitter and the spectrum below it, which leaves the data TCM to the
block of the front end and the ring. The work area was in the OCRAM first, but the MPU maps the
OCRAM without cache, and `txcond` took 16 µs per sample there, nearly all of the M33 at the rate of
the 25 kHz profiles. `cond` gets periods of 64 frames, as from ALSA in `fartd`, and `cond` and
`txcond` have the settings of the ALSA backend (`fart_fe_cond_stream()`), so a replay gives the same
events, byte for byte, as the front end of FART on a PC. The receiver takes its samples in pieces of
256 samples, because the receive ring holds only 65 ms at 125 kS/s.

The code that runs rarely lies in the top 64 KiB of the OCRAM window of the M33 (0x204d0000, which
the A55 cannot write), so that the code TCM keeps room for the receiver and the NPU driver. It is the
start of the firmware and of rpmsg-lite, the set-up and the end of a run, a change of the settings
with the set-up of the receiver, and the commands (`FART_COLD` in `firmware/fw.h` and the list in
`firmware/fart-m33.ld`). remoteproc loads segments only into the TCM, so the image of that code is
loaded into the arena of the data TCM and copied to the OCRAM at the start of `main()`, before the
arena is used. TF-A gives the M33 read and write access to the OCRAM but no right to execute there,
so the firmware first selects the access control with that right for the blocks of the cold code in
the TRDC words of its own domain (`cold_exec_allow()` in `firmware/main.c`). An instruction from the
OCRAM costs about ten times as much as from the TCM. The TX tick, the intake, the receiver of a
block, the status page and everything else that runs with the interrupts masked therefore stay in
the TCM. The set-up of a run and of new settings runs with the cache of the system bus on, which
keeps only the cold code, and with it a change of the profile holds the TX tick for 11.2 ms instead
of 10.8 ms with all code in the TCM. The build prints the free bytes of the code TCM and the size of
the cold code.

Linux sets the clock of the M33 with the mode of `imx93-lpm`: 250 MHz in OD and 200 MHz in ND. After
a boot the clock stays at 24 MHz until the first switch of the mode, so switch it once before a run
(`echo 1 > /sys/devices/platform/imx93-lpm/mode` for ND, then `0` for OD). `fart-m33 -k HZ` makes the
firmware refuse a run at another clock.

## The NPU

The firmware drives the Ethos-U65 NPU itself (`firmware/npu.c`) with the Ethos-U core driver of Arm,
version 22.08 (Apache-2.0, fetched by `fetch-sdk.sh` without its PMU part), and the settings of the
`ethosu_firmware` of NXP. Linux keeps the power domain of the NPU on, because its driver `ethosu`
stays bound, and `imx93-lpm` owns the clock of the NPU. The networks are compiled by Vela and split
by `vela_extract` into a command stream, the weights and a layout. The backend `linht-m33` of fartd
reads them at its start from the folder of `[radio] npu_dir` (default `/opt/fart/share/m33/npu`),
places them into the NPU area of the shared region and writes the table before the first run
(`linht_m33_npu_load_dir()` of `m33_npu.h`). A network there is the three files `ID-NAME.cms`,
`ID-NAME.flash` and `ID-NAME.layout`, with the id in decimal. A missing folder or one without networks
gives an empty table, and a network that does not load gives an empty table with a warning in the log
of fartd, so the radio runs in both cases without the NPU. `make package M33_NPU=DIR` puts the
networks of a folder under the top folder into the installer. The
firmware takes the table at the start of every run and at the command `npu load`, refuses a run with
a bad table, and starts the driver only when the table has networks. A receiver selects a network by
its id (`npu_select()`), writes its input into the arena in DDR, starts the job (`npu_invoke()`) and
collects it (`npu_poll()`) while it goes on with its own work. The end of a job comes by the
interrupt of the NPU at the lowest priority, so a job never delays the TX tick or the intake. The
start of a job and its end are in the code TCM, the start of the driver and the table check in the
OCRAM.

| Command | Reply | What |
|---|---|---|
| `npu load` | `npu nets=N product=.. arch=.. macs=..` | the table of the shared region, the NPU on when it has networks |
| `npu info` | the same | |
| `npu run ID N` | `npu run id=ID runs=N done_min= done_mean= done_max= start_mean= diff= clk=` | N jobs of network ID one after the other, in cycles of the M33 from the start of a job to its interrupt, and of the start alone; the output is cleared before every job, and `diff` counts the jobs whose output differs from that of the first |

`fart-m33 npu-load` is the same loader for the lab, with the networks named on its command line. It
replaces the table of fartd, so use it only while fartd does not run.

```
fart-m33 npu-load 1:ident_t128 2:tcn32_t128        # ID:PREFIX of the files of vela_extract
fart-m33 npu-run 1 100 input.bin output.bin        # 100 jobs, the input and the output in files
```

## Build

The firmware, from the top folder (the SDK parts go into `build/m33-sdk` on the first build):

```
make -C platform/linht/m33/firmware          # build/m33/fart-m33.elf
```

The CI job `fe-m33` builds it on every push to `master` and in every pull request that changes the
front end or the firmware, and `make package` builds it into the LinHT installer.
`fart-m33` and the host tests are part of the normal CMake build. On the unit `fart-m33` can also be
built with its compiler:

```
gcc -O2 -ffunction-sections -Wl,--gc-sections -Iinclude -Iplatform/linht/m33 -o fart-m33 \
    platform/linht/m33/fart-m33.c platform/linht/m33/m33_ring.c platform/linht/m33/m33_npu.c \
    src/phy/fe/proto.c -lm
```

The image has no kernel build tree, so `kmod/build.sh` builds the kernel of the image from its
public sources, as the Yocto recipe of the image does, in the Docker image of
`docker/linht-kmod.Dockerfile`. `kmod/kernel.conf` pins the commit of linux-compulab, the defconfig
of meta-bsp-imx9 and the patches and configuration fragments of meta-linht-hardware, and the
release string of the image, which the Yocto build makes from its own commits and which is copied
from the image. The kernel is built up to `vmlinux`, because only that gives the CRCs of
`CONFIG_MODVERSIONS` that the running kernel checks, and its tree for modules stays in
`build/kmod/kernel` (the build needs about 6 GB once, the kept tree much less).

```
make -C platform/linht/m33/kmod image
make -C platform/linht/m33/kmod kernel       # once per kernel.conf
make -C platform/linht/m33/kmod module       # build/kmod/linht-m33.ko
```

The script stops when the release or the `vermagic` of the module differs from `RELEASE` of
`kernel.conf`, and modpost stops at a symbol without a CRC. The CI job `kmod` does the same, keeps
the tree for modules in its cache and gives the module to the LinHT package, so a release installer
carries it. `make package M33_KMOD=build/kmod/linht-m33.ko` does that on the PC. A new image needs
new pins in `kernel.conf`.

## Install on a unit

The installer puts the firmware into `/lib/firmware/fart-m33.elf`, `fart-m33` into `/opt/fart/bin`,
the module into `/opt/fart/lib/modules/linht-m33.ko` when the package has one, and the boot script
with this README into `/opt/fart/share/m33`. When the module of the package is built for another
kernel than the one of the unit (the first word of `vermagic` against `uname -r`), it leaves the
module out with a warning and installs the rest, so that only `linht-m33` is unavailable. Two steps
may stay with the operator:

1. The shared region, only on an image whose device tree has no `m33-shm` node (before the change of
   meta-linht-hardware that added it). `ls /proc/device-tree/reserved-memory` shows whether the
   image has it. If not, build the script and copy it to the FAT boot partition with a file that
   switches it on:

   ```
   mkimage -A arm64 -O linux -T script -C none -n m33shm -d boot/boot-m33shm.txt boot.scr
   mount /dev/mmcblk0p1 /mnt && cp boot.scr /mnt/ && touch /mnt/m33shm.on && umount /mnt
   ```

   After a reboot `/proc/device-tree/reserved-memory/m33-shm@a4220000` exists. With `m33shm.once`
   in place of `m33shm.on` the region is there for one boot only, and deleting `boot.scr` from the
   partition undoes the whole step. On an image that has the node, delete `boot.scr` and `m33shm.on`
   from the partition, because the script is not needed there.

2. The module, when the package has none: copy a `linht-m33.ko` built for the kernel of the unit to
   `/opt/fart/lib/modules/`.

Then `backend = linht-m33` in `/etc/fart/fartd.ini` and a restart of `fartd`. `fart-mode
radio-owner start` unbinds `fsl-sai`, loads the module and binds it to SAI1, starts the firmware,
switches the mode of `imx93-lpm` once when the M33 still runs at 24 MHz, and waits for
`/dev/rpmsg0`. `fart-mode radio-owner stop` stops the M33 and gives SAI1 back to `fsl-sai`.

The M33 must be quiet when it is stopped, because the kernel of the image (`imx_rproc`, 6.6.52) frees
the mailbox of the M33 while a message that came just before is still in its work queue, and then
oopses in `mbox_send_message()`. So `fartd` ends its run when it closes the backend: it sets `stop`,
waits until the state of the status page leaves `live` and reads the reply of the run, the last
message of the firmware. `fart-mode radio-owner stop` runs after `fartd` has exited
(`ExecStopPost`). When `fartd` crashed, the run is still live but sends nothing, because the firmware
rings the doorbell only after the A55 has seen the one before, so `fart-mode` only logs it and stops
the M33 after a short wait. `fartctl status` shows the run as `status.backend_state`.

## A session

`fart-m33` runs the firmware without `fartd`. A live session takes SAI1 from ALSA, so `fartd` must be
stopped. The RF path helper runs in receive state without `--tx-allow`, and `fart-m33` asks for no
transmitter.

```
fart-linht-ctl --freq HZ --rate 125 < ctl.in &       # "rx" on its input, then leave it running
echo 443b0000.sai > /sys/bus/platform/drivers/fsl-sai/unbind
insmod linht-m33.ko
echo linht-m33 > /sys/bus/platform/devices/443b0000.sai/driver_override
echo 443b0000.sai > /sys/bus/platform/drivers/linht-m33/bind
echo fart-m33.elf > /sys/class/remoteproc/remoteproc0/firmware
echo start > /sys/class/remoteproc/remoteproc0/state
modprobe rpmsg_char                                   # /dev/rpmsg0
fart-m33 -p 1 -t 60 -o events.fev live
```

To end it, stop the M33 (`echo stop > /sys/class/remoteproc/remoteproc0/state`) after every program
has closed `/dev/rpmsg0`, unbind `linht-m33`, clear `driver_override` and bind `fsl-sai` again.
`/sys/bus/platform/devices/443b0000.sai/status` shows the watch of the module while it is bound.

A replay needs neither SAI1 nor the module. `fart-m33 -d /dev/mem ... replay FRAMES` writes the
frames of a file (S32_LE I and Q at the radio rate, or `-f ci16` for an I/Q recording of `fartd`) into
the replay ring ahead of the M33. `fartd` may keep running meanwhile.

`fart-m33 status` prints the status page of a run, also while `fartd` runs it: the load of the
M33 (`busy_pm`), the most frames that waited for `cond` (`backlog_max`), the bursts and their late
starts, and the crash record of the fault handler.
