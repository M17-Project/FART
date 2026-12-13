# Tools

This directory holds the programs that are the same on every board. Some of them run on a
station, such as `fartctl`, `fart-keygen`, the web UI `fart-web`, the uplink helper `fart-uplink`
and the test programs `fart-phytest`, `fart-iq-decode` and `fart-alsa-tat`. The others are
simulators and measuring programs that run on a PC. The
operator's manual (`docs/manual-operator`, chapter "Programs on a station") describes the programs
that the installers put on a station. This file describes the programs for development, which are
built by the top-level build into `build/` and are never installed on a unit.

| Program | Directory | What it is for |
|---|---|---|
| `fart-channeld` | `channeld/` | the virtual RF medium of the backend `virtual` |
| `fart-fe` | `fe/` | the receiver front end and the last stage of the transmitter of one station in a process of its own, which `fartd` runs with the backend `virtual-split` on the medium of `fart-channeld` |
| `fart-macsim` | `sim/` | frame-level simulation of the MAC |
| `fart-wakesim` | `sim/` | simulation of the silent hotspot and its clients |
| `fart-ratesim` | `phytest/` | prototype of a rate selection with the real PHY |
| `fart-fectest` | `phytest/` | frame error rates of the payload codes and HARQ |
| `fart.lua`, `fart-moncap.py` | `wireshark/` | the Wireshark dissector and a capture tool, see [`wireshark/README.md`](wireshark/README.md) |

## fart-channeld

    fart-channeld [options]
    fart-channeld ctl CONTROL_SOCKET COMMAND...

`fart-channeld` is the virtual RF medium, which mixes the I/Q blocks of all stations of the backend
`virtual` in lockstep, with noise, link gains, fading and hidden terminals. The medium files
`configs/medium-*.ini` of the source tree describe typical channels, and the keys of the `[medium]`
section set the same values as the options. `ctl` sends one command to the control socket of a
running medium, and `ctl SOCKET help` lists the commands.

| Option | Meaning, default |
|---|---|
| `-c`, `--config FILE` | INI configuration |
| `-s`, `--socket PATH` | station socket, `fart-channel.sock` |
| `-C`, `--control PATH` | control socket, `SOCKET.ctl`, or `none` |
| `-r`, `--rate HZ` | sample rate, 250000 |
| `-b`, `--block-len N` | samples per block, 2 ms worth |
| `-m`, `--mode MODE` | `realtime` (the default) or `freerun` |
| `-S`, `--seed N` | seed of noise and fading, 1 |
| `-n`, `--noise DBFS` | noise floor in dBFS or `none`, -60 |
| `-w`, `--wait-stations N` | start when N stations joined |
| `-t`, `--tap FILE` | write raw complex float32 I/Q of the tap point |
| `-T`, `--tap-station NAME` | tap point: a station name or `sum` (the default) |
| `-i`, `--stats-interval S` | statistics period, 10 s, 0 for off |
| `-x`, `--stop-after N` | stop after N blocks |
| `-o`, `--set KEY=VALUE` | any key of `[medium]` |
| `-L`, `--link 'A -> B K=V...'` | link rule, also `A <-> B`, `*` for any station |
| `-P`, `--station 'A K=V...'` | station rule (`cfo_hz`, `noise_dbfs`, `impulse_rate_hz`, the foreign transmitter `qrm_dbfs` and the others of `ctl help`) |
| `-v`, `--verbose` | more log output |
| `-q`, `--quiet` | errors and warnings only |
| `-h`, `--help` | print the usage text |

`SIGHUP` reloads the configuration file and `SIGUSR1` prints the statistics. The exit status is 2
for a usage or configuration error and 1 when the medium fails or a `ctl` command gets no answer or
an error.

## fart-macsim

    fart-macsim [options]

`fart-macsim` is a fast frame-level simulation of N stations with the MAC code of `fartd` on one
half-duplex channel, with an analytic estimate for comparison. Without `-n` it runs a standard suite
of 2, 3, 4 and 8 saturated stations with and without RTS/CTS and a hidden terminal case. Its options
set the traffic, the MAC parameters and the exact airtime of a PHY profile (`--phy`), and `--help`
prints all of them. A hotspot with signed control frames is simulated with `--hotspot`, and `--udp`
sends a copy of the frames to the Wireshark monitor.

## fart-wakesim

    fart-wakesim [options] idle|join|walkin|multi|vanish|hello

`fart-wakesim` simulates the silent hotspot and the clients that probe for it. It runs one hotspot
and up to 24 clients with the real MAC code, real Ed25519 signatures and the exact airtime of the
profile, on a medium that is ideal except for collisions. The scenario names the case, from the hotspot alone (`idle`) to
a client that disappears without LEAVE (`vanish`), and `--mode` chooses the beacon mode. The head
comment of `sim/wakesim.c` lists the options.

## fart-ratesim

    fart-ratesim [options]

`fart-ratesim` is a prototype of a rate selection over the linear profiles of one group, with the
real PHY in the loop and the MAC timing of the LinHT. It compares fixed profiles with rules based on
loss, on the SNR byte and on the BER byte of the ACK. The head comment of `phytest/ratesim.c` lists
the options.

## fart-fectest

    fart-fectest code|softber|harq|hdr [options]

`fart-fectest` measures the payload codes and the link quality functions of the burst PHY. It gives
the frame error rate of the LDPC and the convolutional code, with HARQ by chase combining and by
incremental redundancy too. It also compares the bit error estimate of the receiver with the true
bit error rate, and it measures how well the PHY header is detected. The head comment of `phytest/fectest.c` lists the options.

## Tests of the uplink

The test `daemon_uplink` of `ctest` runs the state machine of the uplink against a fake program and
a fake `/proc/sys`, and `uplink_script` runs `fart-uplink` against a fake `nft` and with
`shellcheck`. The tests `generic_config_bh` and `generic_config_ap` load the two example
configurations of `platform/generic/examples/rru2`. The kernel side runs as root in the simulation container, with the
real `fartd`, `fart-uplink` and `nft` in network namespaces:

    scripts/sim-uplink.sh [-p PROFILE] [-o OUTDIR] [SCENARIO...]

Its scenarios are `routed`, `nat`, `auto`, `lannat`, `restart` and `two`, and `dns` on request. An
`nft` table on the internet host of the test counts the sources of what arrives, so the checks see
with which address a datagram left the hotspot.
