# fart-field-ui

`fart-field-ui` is the keypad UI for FART on the LinHT handheld, whose display has 160 × 128
pixels. We wrote it so that you can set up two radios in the field without a PC. You can check
which stations the radio hears, aim a Yagi with the help of a tone, set the radio and switch the
link on with the PTT. The UI can also send pings, run throughput and field tests, and record
waypoints in the session log. Every action and every result goes to the session log of the field
logger, so you can read it at home. The short procedure for a link is in the operator's manual
(chapter "The field UI", section "A link in the field"), and the rules of the screen (palette, font,
grid, keys, where each kind of information belongs) are in [`UX.md`](UX.md).

The UI is written in C and uses raylib to draw on the LinHT display through DRM, or in a window on
a PC. Its parts work as follows:

- The text uses a 6 × 12 pixel bitmap font (`font6x12.h`, derived from Terminus Font, SIL OFL 1.1,
  `assets/font6x12-OFL.txt`), which `dev/psf2c.py` makes from `assets/Lat15-Terminus12x6.psf.gz`
  at build time. It is drawn at whole pixels, and the large
  digits are drawn at exactly 2x, so every pixel of the screen has one of the 9 colours of the
  palette and there are no smoothed edges. The palette has bright text on black because the
  ST7735 LCD has poor viewing angles.
- The UI is one process with one `poll()` loop on the keypad, the ping pipe and a timer. It polls
  fartd once per second and redraws only when the frame differs from the one on the screen: each
  frame is first laid out as a hash of its rectangles, lines and texts, because a redraw costs
  about 80 ms on the unit (software rendering and the SPI transfer to the display). While the
  backlight is off no frame is drawn, and when it comes on again one is drawn only if the screen
  changed in the meantime.
- It talks to fartd only through the control socket. The battery comes from linht-chargerd
  (`org.m17project.linht.Charger1`) and the GNSS from linht-gnssd
  (`org.m17project.linht.Gnss1`), both on the system D-Bus (sd-bus, `GetAll` every 2 s, and at
  once on `PropertiesChanged` of Gnss1). A daemon that is not running shows `--`. The CPU
  temperature comes from the thermal zone and the log session from the logger status file.
- It never opens the SX1255, PA, SPI or I2C devices. It uses only the display with its backlight,
  the keypad, the speaker (tone and beeps) and one GPIO line, the green LED of the link. The red
  LED shows the transmitter and the RF path helper drives it.

## Screens and keys

The operator's manual describes everything the operator sees and presses in the chapter "The field
UI": the screens, the keys, the side menu, the PTT, the link states with their colours and LED
patterns, HEAR with the PEER view, signed links, the rows of SET, the roles, the backends, the PA
lock, the busy channel question and the tests. This README describes the code behind them.

The keypad of the Retevis C62, the commercial handheld whose case and keypad the LinHT uses, has no
keys marked left and right, so the keys that send KEY_LEFT and KEY_RIGHT (matrix row 1, columns 0
and 1) are called P1 and P2 after their labels, here and in the manual. The keypad driver reports
the side button as KEY_O and the PTT as KEY_P. Older LinHT images report both buttons inverted, so
the UI inverts their values when both read as pressed at the moment it opens the keypad. The
journal line `side button and PTT: ...` says which driver it found.

The keys of the side menu are the tables `fu_hot_keys` and `fu_hot_keys_wf` (the waterfall) in
`src/app.c`. The key guard works only while a TX power level with the PA is selected
(`status.txpower_pa=1`). The UI then drops key presses, never releases, from 5 ms before the start
of a burst to 50 ms (`--guard-ms`) after its end, and it judges each press by the kernel time of its
input event (the manual, section "Key guard with the PA"). The files that the UI writes (`radio.ini`,
`role.ini`, `ui.conf` and two keys of `link.conf`) are described in the operator's manual, chapter
"Files on a LinHT".

## Waterfall

"Waterfall" of TEST shows the spectrum of the received samples around the carrier, so that the
operator can pick a quiet frequency before the link goes on. The keys, the tuning and the recording
are described in the operator's manual, chapter "The field UI", section "Waterfall".

The waterfall is a module of its own, so that it can later become a program that the UI starts:
`src/wfall.c` is the picture (the rows of fartd, the colours, the shift of the older rows),
`src/wfall_app.c` the state, the keys, the question on leaving, the requests to fartd and the
"rec" cell of the side menu, and `src/wfall_ui.c` the screen. The rest of the UI only calls the
interface of `src/wfall_app.h` (open, key, tick, draw, the rec cell, close): app.c switches to the
screen and forwards the keys, ui.c calls the drawing, and main.c gives the module its host, a small
table of functions for the control socket, the toasts, the event log, the band check and the Freq
row of SET, and calls the tick in its loop. The module draws through the operations of
`src/ui_draw.h`, which go through the same hash pass and screen recorder as every other screen.
The rows are one texture of palette indices (`px_image()` of `src/ui.c`).

Each row is the maximum of each bin over 250 ms, so a short burst of another station is not lost.
The colours are the eight level colours of `UX.md` from `C_BG` to `C_TXT`, and their range follows
the rows since the last grey row (the UI puts one in when the attenuation, the gain or the profile
changes): the bottom is the 25th percentile of the mean values minus 2 dB,
so the noise falls into the two darkest colours, and the top is the 99.5th percentile of the
maximum values, between 24 and 56 dB above the bottom. Both ends move by at most 1 dB per row, so
the picture does not pump with every burst.

## Link quality

While the link is on, the UI rates the link with the link peer as GOOD, POOR or BUSY after every
poll of fartd (`src/linkq.c`). What the operator sees and does with the rating is in the operator's
manual, chapter "The field UI", section "Link quality", and this section describes the algorithm.

Each channel access of FART costs the idle time before it (DIFS, or the shorter XIFS after the
last frame of an exchange), the backoff or the wait for the own slot, the frame, SIFS and the
ACK. For a small
packet the frame is only a small part of that cost, so it is the packet rate that fills the
channel and not the number of bytes. In the simulation `dev/linkq-sim-docker.sh`, a game with 20
small datagrams per second in each direction saturates profile 8, and the probe ping then waits in
the queues for seconds. Before we added BUSY, the missing probe replies changed the header to
CONNECTING even though the SNR of the peer was still above the ACTIVE threshold.

The rating uses these quantities, taken from the counters of fartd over the last 6 s:

| Name | What | From |
|---|---|---|
| SNR | SNR of the last frame of the peer, against the limit of the profile (as for ACTIVE) | neighbour row |
| use | airtime: our TX time and the time the carrier sense is busy, per second | `mac.airtime_tx_s`, `phy.blocks_cca_busy` / `phy.blocks` |
| acc | MAC time per second, measured: the airtime of both stations, the wait for the medium of our accesses with one SIFS each, and for each access of the peer (one BLOCK_ACK per aggregate or one single DATA frame) the wait that our accesses had plus SIFS. Before our first access the wait is the model of fartd, `timing.access_wait_us` | `mac.airtime_tx_s`, `phy.blocks_cca_busy`, `mac.access_n`, `mac.access_wait_s`, `mac.rx_data`, `mac.rx_agg_mpdu`, `mac.tx_ba`, `timing.*` |
| backlog | mean number of MSDUs in the MAC (Little's law) | growth of `mac.msdu_delay_s` per second |
| queue | MSDUs in the MAC now | `status.queue_len` |
| delay | mean MAC delay of the acknowledged MSDUs | `mac.msdu_delay_s` / `mac.msdu_delivered` |
| retry | retry fraction of our DATA frames | `mac.tx_retry` / `mac.tx_data` |
| probe | RTT of the last probe (or of a ping of the operator to the peer), or lost. A reply is late when its RTT exceeds the larger of three times the expected RTT and the expected RTT plus 300 ms. The expected RTT is two channel accesses (t_acc, the estimated time of one access including the frame, the ACK and the receiver latency) plus 10 ms for the hosts, or 300 ms when fartd does not report its timing | the ping |

From them the UI derives two conditions. Load means that use, acc or backlog is at least 0.5, or
that the queue holds at least 4 MSDUs. Delay means that the last probe (within 25 s) was late or
lost, or that the MAC delay is above max(2 t_acc, 200 ms). The quality then follows this table:

| Quality | When |
|---|---|
| POOR (red) | the SNR below the limit, or the retry fraction at least 50 % (collisions alone stay far below it, 6 % in the simulation), or the last probe late or lost on a channel without load, or load and delay but nothing of ours acknowledged for 20 s |
| BUSY (amber) | the SNR at least the limit, load and delay, and our frames acknowledged (or a probe answered) within 20 s |
| GOOD (green) | everything else, also a full channel that still delivers in time |

To keep the display from flickering, each threshold has a lower exit value while the shown
quality holds it (load 0.35, queue 2, half the MAC delay, retry 30 %, SNR 2 dB below the limit),
and a new quality is shown only after it has held for 3 s (6 s back to GOOD). A probe lost under
load does not count as evidence for POOR after the load has ended.

The aiming tone does not use the quality, because its pitch must follow the RSSI or the SNR of
the station and never a delay.

Each change of the quality goes to the log (`link_quality`, with the quantities).
`fart-field-linkq` runs the same link logic without the display and prints one JSON line per
poll (`-s SOCKET`, `--peer ADDR`, `--record`). It only reads fartd and pings, so it can run on
the unit next to the UI or in the simulation. The simulation, `dev/linkq-sim-docker.sh`, goes
through these phases: idle, a game at 20 datagrams per second in both directions, idle again, 40
datagrams per second from the peer only, idle again, and a weak link.

## Backlight

The operator's manual (chapter "The field UI", section "Backlight") describes the row "Backlight
off" of SET and what a press in the dark does, and this section describes the hardware that the UI
switches.

On the LinHT the SoM pin 99, GPIO2_IO24 (LCD_PWM), drives the gate of the BSS138 Q3, which switches
the cathode of the LCD backlight (J5 pin 20 through R37, 10 ohm), with R35 (47 kOhm) holding the
gate low. Rev B and Rev C have the same circuit (checked in the netlists of the tags `revB` and
`revC` of LinHT-hw). The device tree of the LinHT image muxes the pad as TPM3_CH3, so the line
is not a GPIO line: the kernel log says "pin IMX93_IOMUXC_GPIO_IO24 already requested by
424e0000.pwm". The UI therefore drives channel 3 of the PWM chip of TPM3 through sysfs, as
`linht_ctrl_lcd_backlight_on()` and `_off()` of liblinht-ctrl do: period 50 us, duty 0 for off
and the whole period for on. It finds the chip by its device `424e0000.pwm` in `/sys/class/pwm`
instead of the fixed `pwmchip0` of the library, because the number depends on the kernel.

The keypad LEDs have a low-side switch of their own: the SoM pin 95, GPIO2_IO25, drives the net
KBD_PWM through R45 (100 ohm) to the gate of the N-MOSFET Q5, with R44 pulling the gate down, so
high is lit. The device tree muxes that pad as TPM4_CH3, which is channel 3 of the PWM chip
`424f0000.pwm`. The UI switches it with the display, with the same writes, so the keypad goes dark
and comes back together with the display. Until the UI first writes the channel, the keypad stays
lit as the image leaves it. `--backlight DIR` names a directory like `/sys/class/pwm` in which
both chips are found, and `--backlight ""` switches the control off. A board without the keypad
chip keeps only the display control.

With `never` the UI does not write the PWM at all. When it has switched the backlight off, it
switches it on again at its end. When the chip is missing or a write fails, the backlight stays on,
no press is dropped, and the UI tries again after the same time. The UI does not dim (a duty between
0 and the period).

## Log

Each action and result is one JSON line, appended with one `write()` on an `O_APPEND` descriptor
to `/var/lib/fart-field/current/events.jsonl`, which is the session of `fart-field-log`. When
there is no session, the line goes to `/var/lib/fart-field/ui-events.jsonl`. The keys `time`
(UTC), `src` (`ui`) and `type` are always present, and the other keys depend on the type:

| type | keys |
|---|---|
| `ui_start` | `callsign`, `fartd` |
| `ping_start` | `target`, `target_addr`, `target_ipv4`, `count`, `iface` |
| `ping_result` | target keys, `status`, `note`, `count`, `sent`, `received`, `loss_pct`, `rtt_min_ms`, `rtt_avg_ms`, `rtt_max_ms` |
| `perf_start` | target keys, `minutes`, `msdu_size`, `fartd_cmd` |
| `perf_sample` | target keys, `elapsed_s`, `goodput_bps`, `goodput_avg_bps` (every 10 s) |
| `perf_result` | target keys, `status`, `note`, `minutes`, `duration_s`, `msdu_size`, `bytes_delivered`, `goodput_avg_bps`, `goodput_peak_bps`, `msdu_submitted`, `msdu_refused`, `msdu_delivered`, `msdu_dropped`, `tx_retry`, `tx_fail`, `airtime_tx_s` |
| `test_stop` | `test` |
| `tx_on`, `tx_off` | `ok` |
| `mark` | `number`, `neighbours` (`src` = `side` from the side menu) |
| `side_menu` | `key` (1 to 9), `action` (`keylock`, `profile`, `txpower`, `rx_att`, `ping`, `perf`, `link`, `mark`, `volume`; in the waterfall also `rec`), `keylock` |
| `keys_locked`, `keys_unlocked` | (none) |
| `txpower_change` | `ok`, `name`, `index`, `pa`, `pa_ok` (PA levels may be chosen) |
| `patest_start` | `mode` (`dry`, `real`), `cmd` |
| `patest_stop` | `how`, `mode`, `phase`, `step`, `pa_selected`, `test_elapsed_s` |
| `patest_key` | `key`, `result` and the test keys of `patest_stop` |
| `patest_input` | `device`, `ev_type`, `ev_code`, `ev_value` and the test keys |
| `patest_result` | `state`, `reason`, `steps_done` |
| `ftest_start` | `schedule`, `antenna`, `role` (`listener`, `caller`), `pa_conf`, `cmd` |
| `ftest_stop` | `how`, `state`, `run`, `step`, `test`, `test_elapsed_s` |
| `ftest_key`, `ftest_input` | as `patest_key`, `patest_input`, with the field test keys |
| `ftest_result` | `state`, `reason`, `run`, `ok`, `fail`, `skip` |
| `radio_set` | `what` (`txpower`, `profile`, `freq`, `freq_corr`, `rx_att`), `value`, `ok`, `error`, `how` (`live` or `restart` for a profile, `side` for the RX attenuation, `waterfall` for the frequency of "USE ... MHz?") |
| `radio_save` | `center_hz`, `freq_corr_hz`, `profile`, `backend` (when `radio.ini` sets it), `radio_rate` (with the keys of the rate), `ok` |
| `backend_set` | `backend`, `old` (the backend of fartd before), `profile` (the one it gets, 0 = none fits), `old_profile` |
| `fartd_restart` | `cmd`, `profile`, `why` (`profile`, `freq`, `backend`, `restore`), `pid` (the fartd before the restart) |
| `fartd_back` | `what`, `profile` (another fartd than the one before the restart answers, with the settings) |
| `fartd_new` | `pid`, `profile`, `tx_enable` (as it started): a fartd that the UI sees for the first time, outside a test, and sets up |
| `settings_failed`, `settings_restored` | `what`, `profile`, `error` |
| `fartd_down` | `error` (the old settings did not start either) |
| `linkconf_save` | `ui_link`, `charge`, `ok` |
| `pa_lock`, `pa_unlock` | `field_test_conf`, `radio_ini` (written), `fartd_pa_before`, `antenna` (unlock) |
| `peer_set` | target keys (address 0 = none) |
| `backlight` | `on`, `ok` (the PWM was written) |
| `ptt_hold` | `link_was_on` |
| `link_on`, `link_off` | `peer`, `laptop_net` |
| `link_state` | `from`, `to`, `rssi_dbfs`, `snr_db` |
| `link_quality` | `from`, `to` (`GOOD`, `POOR`, `BUSY`), `why` (`ok`, `ok_load`, `snr`, `retry`, `late`, `no_ack`, `load`), `snr_db`, `snr_min_db`, `own`, `chan`, `use`, `acc`, `backlog`, `queue`, `mac_delay_ms`, `retry`, `rtt_ms`, `probe_lost`, `rtt_exp_ms`, `delivered` |
| `tx_on`, `tx_off` with `by` = `link` | `ok` (the transmitter follows the link); at a poll that found fartd out of step also `why` = `enforce` and `refused` (tries refused before this one) |
| `aim_on`, `aim_off` | target keys, `hello_ok`, `hello_ms` |
| `tune` | target keys, `cfo_hz`, `frames`, `old_corr_hz`, `new_corr_hz`, `this_unit_tunes` |
| `search_start`, `search_stop` | `offsets_hz`, `dwell_s`, `base_corr_hz` |
| `search_found` | `freq_corr_hz`, `offset_hz` |
| `key_guard` | `ev_code`, `ev_value`, `tx_active`, `ms_after_end` |
| `waterfall_open` | `freq_hz` (the setting), `link` |
| `waterfall_close` | `freq_hz` (where it looked last), `home_hz` |
| `scan` | `freq_hz`, `home_hz`, `ok`, `error` |
| `rec_start`, `rec_stop` | `ok`, `freq_hz`, `path`, `error` (`src` = `side`) |
| `channel_busy` | `state` (`unknown`, `clear`, `busy`), `cause`, `share_pct`, `carrier_db`, `link`, at each change of the state |
| `link_busy_question` | `cause`, `share_pct`, `carrier_db`, `peak_dbfs`, `floor_dbfs` (the question at link on) |
| `link_on_busy` | `cause`, `share_pct`, `carrier_db` ("link on anyway") |

Events of the side button and the side menu have `"src":"side"` (`ping_start`, `ping_result`,
`side_menu`, `keys_locked`, `keys_unlocked`, `txpower_change`, and `mark` from the menu), and all
others have `"src":"ui"`.

## Interfaces

The table lists what the UI reads and runs, with the default and the option that changes it:

| What | Default | Option |
|---|---|---|
| fartd control socket | `/run/fart/fartd.ctl` | `-s`, env `FART_FIELD_UI_SOCKET` |
| battery | `org.m17project.linht.Charger1` (system D-Bus) | |
| GNSS | `org.m17project.linht.Gnss1` (system D-Bus) | |
| CPU temperature | `/sys/class/thermal/thermal_zone0/temp` | `--cpu-temp` |
| field test configuration (PA lock) | `/etc/fart/field-test.conf` | `--ft-conf` |
| the clock set from the RTC at boot | `/run/rtc1-hctosys` | `--rtc-mark` |
| uptime, load (info page) | `/proc/uptime`, `/proc/loadavg` | `--uptime`, `--loadavg` |
| version of FART (info page) | `/opt/fart/VERSION` | `--version-file` |
| the clock kept by NTP | `adjtimex()` | env `FART_FIELD_UI_FAKE_NTP` (0 or 1) |
| logger status (the session only) | `/run/fart-field/status.json` | `--status` |
| logger session link | `/var/lib/fart-field/current` | `--session` |
| events without a session | `/var/lib/fart-field/ui-events.jsonl` | `--fallback` |
| keypad | evdev device named `matrix-keypad` | `--input` |
| radio interface for ping | `radio0` | `--iface` |
| radio settings (included by fartd.ini) | `/etc/fart/radio.ini` | `--radio-ini` |
| fartd.ini (radio keys of its rate) | `/etc/fart/fartd.ini` | `--fartd-ini` |
| the unit can run linht-m33 (SET, Backend) | `/proc/device-tree/reserved-memory/m33-shm@a4220000`, `/lib/firmware/fart-m33.elf` | `--m33-shm`, `--m33-fw` |
| UI settings | `/var/lib/fart-field/ui.conf` | `--ui-conf` |
| link mode configuration | `/etc/fart/link.conf` | `--link-conf` |
| link mode on, off | `/opt/fart/bin/fart-link on`, `off` | `--link-on-cmd`, `--link-off-cmd` |
| link mode status | `/run/fart-link/status.json` | `--link-status` |
| the link of the UI is on | `/run/fart-field-ui/link` | `--link-state` |
| restart of fartd | `systemctl reset-failed fartd.service; systemctl restart --no-block fartd.service` | `--restart-cmd` |
| role of SET (included by fartd.ini) | `/etc/fart/role.ini` | `--role-ini` |
| apply a new role.ini | `/opt/fart/bin/fart-mode role-apply` | `--role-cmd` |
| a new key of the station | `/opt/fart/bin/fart-keygen` | `--keygen-cmd` |
| fartd back after a restart | 30 s | `--restart-s` |
| last error of fartd | `journalctl -u fartd.service ...` | `--fartd-err-cmd` |
| green LED | GPIO2_IO04 (liblinht-ctrl) | `--no-led` |
| display backlight | channel 3 of the PWM chip of TPM3 (`424e0000.pwm` in `/sys/class/pwm`) | `--backlight DIR` |
| transmit band | 430 to 440 MHz | `--band HZ:HZ` |
| tone player | `aplay ... -D DEVICE -` | `--player`, `--no-tone` |

The UI uses these fartd commands: `all` (status, neighbours, MAC, PHY, timing, test counters,
and for the link quality `mac.access_n`, `mac.access_wait_s`, `mac.msdu_delay_s`, `phy.blocks`,
`phy.blocks_cca_busy`, `timing.data_air_ping_us` and `timing.access_wait_us` when fartd has
them), `tx on|off`, `tx` (key guard), `traffic ...|off`, `freq HZ CORR`, `hello MS|default`,
`profiles`, `profile N` (when fartd has it, otherwise a restart), `txpower` (the level list),
`txpower N`, `atten DB1 DB2` (the side menu), `radio` (the attenuators and gains), `busy` (at
link on), and in the waterfall `spectrum SINCE`, `scan HZ`, `scan off`, `rec`, `rec start waterfall`
and `rec stop`. The current
level comes from `status.txpower` and `status.txpower_pa` in `all`. For signed links the UI sends `keys` (the known keys and the
strangers, at every poll when `all` has `auth.mode`), `trust FP [hotspot]`, `deny FP` and
`forget FP`, and it reads `auth.mode`, `auth.sign` and `auth.fp` from `all` together with the
neighbour keys `auth`, `key`, `fp`, `key_state`, `asked_key_age_s`, `role` and `partner`. For the
roles it reads `status.role`, `status.uplink`, the sections `assoc` (`state`, `hotspot`,
`hotspot_callsign`, `network_name`, `network_want`, `closed`, `open`, `reject_reason`,
`lease_left_s`, `ipv4`, `gateway`, `dns`, `uplink`, `clients`), `wake` (`state`,
`clients_present`) and `uplink` (`interface`, `state`, `ipv4`), the tables `client` and `network`
and the stranger column `joined`, all from `all`, and it sends `network NAME` and `network any`. The optional
neighbour keys `cfo_hz`, `rx_frames` and `tx_retry` are shown when fartd sends them. The
frequency comes from `status.rf_center_hz`, and the transmitter state from `status.tx_enable` and
`status.tx_inhibit_reason` (`none`, `operator`, `idle`, `temp`). `status.pid` tells the UI that
another fartd answers: after a restart the old fartd goes on answering for a few seconds while it
exits, and the poll may never find the socket closed. Every new fartd gets the transmitter and the
HELLO interval of the link and the PA level of the session, whatever restarted it, and a restart
of the UI is done only when a new fartd answers with the new settings.

From D-Bus the UI reads the Charger1 properties `BatteryVoltage`, `BatteryCurrent`,
`StateOfChargePercent`, `State`, `CapacityLearnedWh`, `CapacityReliable`, `RunTimeRemainingSec`
and `TimeToFullSec`, and the Gnss1 properties `Fix`, `Valid`, `SatellitesUsed`,
`CnoBest`, `LastTimeSync` and `SystemClockMode`. Of the logger status file it reads only `session`.

## Build and run on the LinHT

The image has raylib 5.5 (DRM), GCC, CMake and Python 3, which the build needs for the font
header, so the UI is built natively on the unit:

    cmake -S platform/linht/field-ui -B build-ui -DCMAKE_INSTALL_PREFIX=/opt/fart
    make -C build-ui -j2 && cmake --install build-ui

This installs `/opt/fart/bin/fart-field-ui` and the font in `/opt/fart/share/field-ui/`. In the
full tree (`cmake -S .`) the program is built by default on aarch64, and elsewhere with
`-DFART_FIELD_UI=ON`.

The unit `fart-field-ui.service` is part of `fart-field.target` (FART test mode) and conflicts
with `linht-gui-test.service`, so the stock GUI stops when the UI starts. It runs as root, because
it needs DRM, the keypad, the fartd socket and ping, with `Nice=10`.

To take a screenshot of the running UI, `kill -USR1 $(pidof fart-field-ui)` saves
`/tmp/fart-field-ui-N.png`. raylib reads the frame back before the buffer swap, because
`/dev/fb0` does not show the DRM plane.

## Host development

Build raylib 5.5 for the desktop once, then build the UI with it:

    git clone --depth 1 --branch 5.5 https://github.com/raysan5/raylib.git
    cmake -S raylib -B raylib/build -DBUILD_EXAMPLES=OFF -DCMAKE_INSTALL_PREFIX=$PWD/raylib-host
    cmake --build raylib/build --target install
    PKG_CONFIG_PATH=$PWD/raylib-host/lib/pkgconfig cmake -S . -B build -G Ninja -DFART_FIELD_UI=ON
    ninja -C build fart-field-ui

Run it in a window against the fake fartd. On the PC the arrow keys stand for the keypad (left =
P1, right = P2), together with Enter, Esc or Backspace and the digits, and you hold `S` for the
side button and `P` for the PTT:

    platform/linht/field-ui/dev/fake-fartd.py /tmp/fartd.ctl &
    build/platform/linht/field-ui/fart-field-ui -s /tmp/fartd.ctl \
        --ping-cmd platform/linht/field-ui/dev/fake-ping.sh --fallback /tmp/ui-events.jsonl

`fake-fartd.py SOCKET --overtemp` reports `status.tx_enable=0` and
`status.tx_inhibit_reason=temp`, as fartd does while it inhibits the transmitter for
over-temperature. `kill -USR1` of the fake fartd is a restart: the old instance goes on answering
for `--restart-lag` seconds (3), then a new one answers with another `status.pid` and the
transmitter on, and `--log FILE` writes each command with the pid that got it (the test
`platform/linht/tests/test_field_ui_restart.py` uses it). The fake fartd answers the commands of
the waterfall with a seeded synthetic spectrum (noise, a steady carrier, a signal with bursts and a
wide signal at fixed radio frequencies, so that they move when the waterfall tunes) and a
recording with a budget of 200 MB, and `--qrm` makes its channel busy with 45 %. `--role
client|hotspot` and `--role-ini FILE` give it a role (the file is read at every start, as fartd
reads its include): a client that scans, joins and is associated with `FART-NET` of `N0HOST`
3 s and 4 s after the transmitter went on (`--reject REASON` keeps it refused), or a hotspot whose
client comes 5 s after the transmitter went on (`--uplink STATE` sets its uplink). For the CPU temperature give the UI a file with millidegrees 
(`--cpu-temp FILE`). For the battery and the GNSS set `FART_FIELD_UI_FAKE_BUS=FILE` to a file with lines such
as `charger BatteryVoltage d 7.86` and `gnss Fix s 3D` (see `dev/screens.sh`), and set
`FART_FIELD_UI_FAKE_NTP=0` so that the NTP state of the PC does not reach the clock letter.

`--keys enter,p2,sleep:2,sidedown,sideup,pttdown,pttup,...` plays keys, and `--screenshot FILE`
saves the screen after them and exits.

The screens of the operator's manual come from the screen recorder `fart-field-ui-rec`, which is
the same `main.c` and `ui.c` built against `dev/rec/raylib.h` instead of raylib. It draws nothing,
and `--screenshot FILE` writes the rectangles, lines and texts of the frame as JSON (the format is
described in `dev/rec/rec.c`). Because it needs neither raylib nor a display, every build makes
it, and so does the LaTeX image of the manual. `dev/screens.sh` records all screens of the manual
in about 20 s, each one against its own fake fartd:

    ninja -C build fart-field-ui-rec
    platform/linht/field-ui/dev/screens.sh build/platform/linht/field-ui/fart-field-ui-rec build/screens

`make manual` does the same and then draws the screens with `docs/manual-operator/gen-screens.py`.
The test `field_ui_screens` runs both and checks that every screen of the manual is recorded and
that the fake fartd answered on each of them.

Run `ctest -R field_ui` for the host tests, which do not need raylib. They cover these groups:

- control replies of fartd: the reply parser, the TX inhibit text, the TX power answers and the
  status file reader,
- system inputs: the battery and GNSS properties of D-Bus, the CPU temperature levels and the
  event lines,
- keyboard input: the key mapping, the side menu from the press to the release, the hold of the
  PTT with the values of both keypad drivers (also through `fu_input_read()`),
- UI state and settings: the PA lock, the TEST menu and run screen, the side ping target, the side
  menu (layout, every action, the lock), the backlight (time, the dropped press, the PWM files in
  a directory of plain files), the Link
  row of SET, the screens and keys of every tab, the SET editor, the link state machine, the LED
  pattern, the radio keys of the profile rate, the link.conf keys and the ping and perf
  bookkeeping,
- signed links: the key and stranger rows of `keys`, the key fields of the neighbours, the mark
  and the key line of each state, the actions of the PEER view with the command that each one
  sends, and the rows Signed links and Station key of SET,
- the waterfall and the busy channel: the parser of `spectrum`, the colour range and its limits,
  the mapping to the eight colours, the shift of the rows of an earlier tuning, the grey row, the
  tune steps and the band limit, the question on leaving with "no" and "yes", the PTT refused
  while tuned, the side menu of the waterfall and the recording, no idle close with the backlight off, the view
  only with the link on, the three answers of the channel busy question and the QRM mark held
  until the link is off. `test_field_ui_draw` checks that a new row redraws the frame and that the
  bitmap has only palette colours, and `test_field_ui_waterfall.py` runs the UI against the fake
  fartd and checks the commands it sent and `radio.ini`.

Run `ctest -R field_ui_linkq` to test the link quality calculation against synthetic status
sequences and a recording of the simulation. `ctest -R daemon_linht_config` loads fartd.ini with
the radio.ini of the UI for profiles 8, 11, 1 and 4 in the same way as fartd does.

On the units, `dev/inject-keys.py` presses keys through the keypad device, for example
`inject-keys.py 3 down enter`, `side:0.2` (the side button for 0.2 s, which opens and closes the side menu) or `ptt:1.8` (PTT held). Like the
UI, it takes the polarity of KEY_O and KEY_P from the key state, and `--inverted` or
`--no-inverted` chooses it by hand. The installer puts it into `/opt/fart/share/field-ui`:

    /opt/fart/share/field-ui/inject-keys.py [--dev DEV] [--gap S] [--inverted | --no-inverted] KEY...

It writes input events into the evdev device of the keypad, and the kernel delivers them to every
reader of the device, so the UI gets them through its normal input path. A KEY is `enter`, `esc`,
`up`, `down`, `left`, `right`, `star`, `hash`, `0` to `9`, `side:SECONDS` (the side button held),
`ptt:SECONDS` (the PTT held), `hold:KEY:SECONDS` or `sleep:SECONDS`. `--dev` names the device
(default: found by the name `matrix-keypad`) and `--gap` is the time between keys (0.4 s).

## Files

| File | What |
|---|---|
| `src/main.c` | poll loop, actions, event log calls, settings files, the guarded restart of fartd, the link (TX, HELLO, probe, fart-link) |
| `src/radio.c` | settings logic without I/O (level list, radio.ini and the radio keys of the rate, link.conf, ui.conf, band, tune, search, tone pitch, key guard) |
| `src/tone.c` | the aiming tone and the beeps (a thread, `aplay`, the mixer) |
| `src/led.c` | the green LED (liblinht-ctrl) |
| `src/backlight.c` | the display and keypad backlight (PWM of TPM3 and TPM4 in sysfs) |
| `src/role.c` | the roles of SET: `role.ini` and the role of the station and of each neighbour |
| `src/app.c` | screens and keys, the link state and the LED pattern, ping and perf bookkeeping (no I/O) |
| `src/linkq.c` | the link quality GOOD, POOR, BUSY (no I/O) |
| `dev/linkq-mon.c` | `fart-field-linkq`, the link logic without the display |
| `dev/linkq-sim-docker.sh` | the simulation of `fart-field-linkq` |
| `src/model.c` | parser of the fartd control socket reply |
| `src/fieldlog.c`, `src/json.c` | logger status file, the D-Bus properties of the battery and the GNSS, event lines |
| `src/sysbus.c` | the system D-Bus (sd-bus) |
| `dev/psf2c.py` | makes the bitmap font header `font6x12.h` in the build directory |
| `src/ctlc.c` | control socket client |
| `src/pinger.c` | ping process |
| `src/input.c` | evdev keypad |
| `src/ui.c` | drawing; `src/ui_draw.h` exports its operations to the screens of other modules |
| `src/wfall.c`, `src/wfall_app.c`, `src/wfall_ui.c` | the waterfall module: picture, state with keys and requests (interface `src/wfall_app.h`), screen |
| `src/keys.h` | the keys as the screens get them |
| `assets/Lat15-Terminus12x6.psf.gz` | the console font the bitmap font comes from |
| `assets/font6x12-OFL.txt` | the licence of the font |
