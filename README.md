<img src="docs/images/readme-banner.png" alt="FART, Fast Amateur Radio Transport: the logo with its subtitle, and Mr. Nibble, a packet with a backpack, waving at the reader" width="100%">

[![ci](https://github.com/M17-Project/FART/actions/workflows/ci.yml/badge.svg)](https://github.com/M17-Project/FART/actions/workflows/ci.yml)
![status: experimental](https://img.shields.io/badge/status-experimental-orange)
![code: GPL-3.0-or-later](https://img.shields.io/badge/code-GPL--3.0--or--later-blue)
![docs: CC BY 4.0](https://img.shields.io/badge/docs-CC%20BY%204.0-blue)

**Fast Amateur Radio Transport** (FART) is an open packet radio network for radio amateurs that
carries IP on the 70 cm band. Several stations share one radio channel, in the way the stations of a
Wi-Fi network do. Each station appears in Linux as `radio0`, a TUN interface with an MTU of
1500 bytes that carries IP datagrams without ARP or neighbour discovery on the air, so programs such
as `ping`, `ssh` and `iperf3` work over the radio without any change. Over a cable between two LinHT
handhelds a link carried from 14 to 400 kbit/s of payload, depending on the profile.

The quickest way to a working station is a Raspberry Pi 3, 4 or Zero 2 W with the
[SX1255 HAT](https://github.com/M17-Project/SX1255_HAT-hw) of the M17 Project, which is installed
from one file and operated from a web page on the Pi. Revisions A and B of the HAT both work, and
revision B, designed by Vlastimil OK5VAS, is recommended for a new build. FART also runs on the
[LinHT](https://linux-radio.eu/), a handheld software-defined radio with Linux, but the LinHT cannot
be bought today.

The getting started guide, a PDF on the [Releases](https://github.com/M17-Project/FART/releases/latest)
page, takes you from a Pi with the HAT to a first link in about half an hour and then explains how
FART works.

## Peer mode

<img src="docs/images/readme-link.png" alt="Two stations: a laptop on the USB port of N0CALL's LinHT, a radio link in the 70 cm band, N1CALL's LinHT with a Yagi antenna and its laptop, each interface with its IP addresses" width="880">

In the peer mode the stations talk to each other directly, without a hotspot. The addresses of
`radio0` follow from the operator's callsign, so two operators need not agree on any number before
the first ping. On a LinHT a laptop on the USB port also gets an address on FART, which the handheld
translates 1:1 to the address of the laptop on the USB link, so the laptop keeps the same USB address
on every unit. The drawing shows the addresses of two example stations, and a Pi with the HAT works
in the same way, only without the laptop.

## Hotspot

<img src="docs/images/readme-hotspot.png" alt="A hotspot in the middle and four clients around it, each with the IPv4 address that the hotspot gave it" width="880">

In the hotspot mode one station runs a network for the others: its clients join it, get their
addresses from it and reach other networks through its uplink, if its operator allows that. The
drawing shows the addresses of the example in [`configs/hotspot.ini`](configs/hotspot.ini).

## Profiles

A profile is one combination of modulation, error-correcting code and symbol rate. FART has 15 of
them in three bandwidth classes, named after the channel that they fit: the profiles 1 to 6 occupy
about 22 kHz (99 % of the power) and fit a 25 kHz channel, the profiles 7 to 13 occupy about
110 kHz, and the experimental profiles 14 and 15 about 330 kHz. Every profile uses the LDPC code of 5G NR, and profile 1 is the default. Two stations hear
each other only on the same carrier and in the same group of profiles, which the getting started
guide explains.

| Profile | Class | Modulation, code rate | Goodput (kbit/s) | Es/N0 for 1 % PER (dB) | LinHT sensitivity (dBm) |
|---:|---|---|---:|---:|---:|
| 1 | 25 kHz | GMSK, 3/4 | 14† | 2.5 | −118 |
| 2 | 25 kHz | QPSK, 3/4 | 24 | 5.0 | −115 |
| 3 | 25 kHz | 16-QAM, 1/2 | 30 | 8.0 | −112 |
| 4 | 25 kHz | 16-QAM, 3/4 | 44 | 11.0 | −109 |
| 5 | 25 kHz | 64-QAM, 3/4 | 60 | 17.0 | −103 |
| 6 | 25 kHz | 256-QAM, 3/4 | 88 | 23.0 | −97 |
| 7 | 110 kHz | QPSK, 1/2 | 73* | 2.5 | −111 |
| 8 | 110 kHz | QPSK, 3/4 | 114* | 5.0 | −108 |
| 9 | 110 kHz | 16-QAM, 1/2 | 142 | 8.0 | −105 |
| 10 | 110 kHz | 16-QAM, 3/4 | 231* | 11.5 | −102 |
| 11 | 110 kHz | 64-QAM, 3/4 | 314 | 17.0 | −96 |
| 12 | 110 kHz | 64-QAM, 5/6 | 349 | 18.5 | −95 |
| 13 | 110 kHz | 256-QAM, 3/4 | 400 | 22.5 | −91 |
| 14 | 350 kHz | 64-QAM, 3/4 | 1010‡ | 17.0 | −91 |
| 15 | 350 kHz | 64-QAM, 5/6 | 1080‡ | 18.5 | −89 |

Goodput is the application payload that one saturated link delivers in one direction, after the
headers, the acknowledgements and the waiting for the channel. It was measured in November 2026
over a coaxial cable with attenuators between two LinHT handhelds, except the values marked *, which
come from the real `fartd` on a simulated channel with the timing of the LinHT. The simulation gives
154 kbit/s for profile 9 against 142 kbit/s measured, so these values are probably a little high.
Profile 1 (†) was measured with the convolutional code that it used then, and its goodput with the
LDPC code has not been measured yet. The profiles 14 and 15 (‡) were measured in December 2026 on the
air between a LinHT and a Raspberry Pi Zero 2 W with the SX1255 HAT (UDP, mean of both directions).

Es/N0 is the energy of one symbol divided by the noise power density, which is the SNR that the
stations report. The column gives the lowest Es/N0 at which no more than 1 % of the packets are lost
(packet error rate, PER), simulated by `make phy-tables` with 2000 frames of 256 bytes per point in
white noise. The sensitivity is the signal at the antenna connector of a LinHT that gives this
Es/N0, with a 3 dB margin for what the simulation leaves out. The chapter "Link budget" of the
operator's manual describes the method of both columns and gives the expected range.

On an idle link a ping took 148 ms on profile 1 and 18 ms on profile 13, measured between two LinHT
handhelds on a cable with attenuators. TCP reached 73 to 93 % of the UDP goodput of the same profile
in these runs.

## Status

FART is still experimental, and these parts of it work today:

- The peer mode works between two or more stations, with carrier sense, acknowledgements,
  retransmission, fragmentation and frame aggregation. Ordered channel access gives each active
  station its own slot.
- Laptops on the USB ports of the LinHT handhelds reach each other over the radio in the link mode.
- In the hotspot mode clients join a hotspot and get their addresses and a lease from it.
- A Raspberry Pi with the SX1255 HAT is installed from one file and operated from its web UI.
- Control frames are signed with Ed25519, and data frames are neither signed nor encrypted.
- `radio0` has IPv4 and IPv6, with header compression on the 25 kHz profiles.
- The same programs run on a simulated channel, and there is a frame-level simulator of the MAC and
  a Wireshark dissector.

The field test over 162 km on 22 November 2026 ran the peer mode with a laptop at each station, on
profiles 1, 4 and 9 with 2 W and Yagi antennas, and ping, a text chat and Quake III worked over it.
It ran on 437.000 MHz, which was a short experiment inside the satellite segment of the IARU Region 1
band plan, and the getting started guide tells you to avoid that segment for regular use. That build
still had the random channel access of IEEE 802.11. Everything else in the list has run in the lab
(two stations in one room or on a cable) and in simulation, and is ready for the next field test.

## Repository

| Path | What |
|---|---|
| `include/fart/` | contract headers between the layers (I/Q clock, radio, PHY, MAC, monitor) |
| `src/` | the radio backends, the PHY, the MAC, the IP interface with header compression, and the station daemon `fartd` |
| `tools/` | `fartctl`, the simulated channel `fart-channeld`, the front end of a split station on it `fart-fe`, the simulators `fart-macsim` and `fart-phytest`, the Wireshark dissector |
| `platform/` | board support ([`platform/README.md`](platform/README.md)): `rpi-sx1255/` for the Raspberry Pi with the SX1255 HAT, `linht/` for the LinHT handheld, `generic/` for any other Linux host |
| `tests/` | unit and end-to-end tests (CTest) |
| `configs/` | example configurations of stations and of the simulated channel |
| `scripts/` | the simulation in Docker, the Wireshark test, generators of the PHY tables |
| `docker/` | build images for the simulation, the documents and the two installers |
| `docs/` | getting started guide, operator's manual, brand guide, their LaTeX style, logos and the drawings of this page ([`docs/README.md`](docs/README.md)) |

## Build and test

FART is written in C11 and builds with CMake and Ninja. It needs the ALSA headers and Python 3,
because the build generates some of its sources, and no DSP library. On Ubuntu 26.04 (24.04 works
too) you install the build dependencies, configure the build with CMake, compile it with Ninja and
run the tests with CTest:

    sudo apt install build-essential cmake ninja-build libasound2-dev python3
    cmake -S . -B build -G Ninja
    ninja -C build
    ctest --test-dir build

The first build downloads the archive of 3GPP TS 38.212 from the 3GPP server into `build/spec/`,
and a build without network, such as a package build in Yocto, sets `FART_SPEC_DIR` (a CMake
variable or an environment variable) to a directory that already holds `38212-f20.zip`.

The end-to-end tests run several stations on the simulated channel, and they need no root. The
network simulation needs network namespaces, so it runs in a container, and the documents and the
installer are built in containers too. The host therefore needs only Docker for these commands:

    docker build -t fart-sim:dev -f docker/sim.Dockerfile docker
    scripts/sim-docker.sh -n 3 -p 11 clean hidden   # 3 stations, profile 11, two scenarios
    make manual           # the operator's manual and the man pages, in build/manual/
    make getting-started  # the getting started guide, in build/getting-started/
    make package-rpi      # the installer for the Raspberry Pi with the SX1255 HAT, in build/package-rpi/
    make package          # the installer for the LinHT Rev C, in build/package/

`scripts/sim-docker.sh -h` lists the scenarios, and the results land in `build/sim-results/`. The
script runs every scenario when you name none.

## Documentation

Start with the getting started guide, a PDF of 16 pages that takes you from a Raspberry Pi
with the SX1255 HAT to a first link and then explains how FART works. The operator's manual
describes the installation on a Raspberry Pi and on a LinHT, the operation of a station, and every
command, output field, configuration key and program. On a station the same reference is in the man
pages `fartctl(1)`, `fartd(8)` and `fartd.ini(5)`. The sources of both documents are in
[`docs/`](docs/), and [`docs/README.md`](docs/README.md) says how they are built.

Releases are tagged by date, as `vYYYY.MM.DD`, and the first public release is `v2026.12.13`. Each
release on the [Releases](https://github.com/M17-Project/FART/releases) page has the two installers,
the getting started guide, the operator's manual and the brand guide, and every run of the
[`ci` workflow](https://github.com/M17-Project/FART/actions/workflows/ci.yml) on `master` keeps the
two PDFs as artifacts.

A specification of FART (the PHY and the MAC as they are on the air) is planned as a separate
document, and until then the contract headers in `include/fart/` describe the protocol.
[`tools/wireshark/README.md`](tools/wireshark/README.md) explains how to watch the MAC frames in
Wireshark.

## Mr. Nibble

<img src="docs/images/fart-sticker.svg" alt="The FART logo with Mr. Nibble standing on the R" width="280">

Mr. Nibble is the FART mascot. He is drawn as a data packet, and his name comes from the term for
half a byte. You may use him in educational material, in manuals, on stickers and anywhere else FART
appears. The brand guide shows his poses and the rules for his use,
[`docs/style/packet/packet.py`](docs/style/packet/packet.py) draws him with a speech bubble, and
`make brand` makes the sticker above in files ready for a print shop.

## Regulatory note

FART is for licensed radio amateurs, and you are responsible for your own transmissions. Stations
identify by callsign in HELLO frames at start-up and every 10 s, and in LEAVE frames at shutdown.
Which frequencies, bandwidths and powers a station may use, and what an unattended hotspot needs,
depends on the country, and the getting started guide lists what FART does about each of these
points.

## References

These are the outside works that this README names. The manuals list the works they cite at their
end.

- 3GPP TS 38.212 V15.2.0, *NR; Multiplexing and channel coding*, June 2018. The LDPC code of the
  profiles uses base graph 2 of its clause 5.3.2, and the build generates the table of this base
  graph from the specification. Implementations of this code may be covered by patents that are
  essential to the 5G standard.
- D. J. Bernstein, N. Duif, T. Lange, P. Schwabe and B.-Y. Yang, "High-speed high-security
  signatures", *Journal of Cryptographic Engineering* 2(2), 77-89, 2012,
  [doi:10.1007/s13389-012-0027-1](https://doi.org/10.1007/s13389-012-0027-1). This is Ed25519,
  with which the stations sign their control frames.
- Loup Vaillant, [Monocypher](https://monocypher.org), the library that makes and checks these
  signatures.

## Authors

- Vlastimil OK5VAS ([uart.cz](https://uart.cz))
- Andreas OE3ANC
- Wojciech SP5WWP

FART started in a private chat of the three with the question whether Doom can run in multiplayer
over RF, and it builds on their earlier work on M17, on the LinHT handheld and on the SX1255 HAT.
Vlastimil OK5VAS designed and implemented most of FART, designed the LinHT hardware and revision B of
the HAT and measured the profiles, OK5VAS and OE3ANC held the 162 km link, and Wojciech SP5WWP
measured the PA levels of the LinHT. FART is a project of the M17 Foundation, and "FART" is a
working name.

## Contributing

Issues help us most at the moment: a problem with the steps to repeat it, a regulatory question with
a link to the rules of your country, or an improvement with the reason why you need it. Read
[`CONTRIBUTING.md`](CONTRIBUTING.md) before you open an issue or a pull request.

## Licence

FART is copyright 2026 Vlastimil OK5VAS, Andreas OE3ANC and Wojciech SP5WWP. Every file states its
licence, either in an SPDX line at its top or, for files without comments such as configs, images
and fonts, in [`REUSE.toml`](REUSE.toml), and the full texts of all licences are in
[`LICENSES/`](LICENSES). CI checks this with the [REUSE](https://reuse.software) tool, so
`reuse lint` tells you the licence of any file in the tree.

| Part | Licence |
|---|---|
| The code, build files, configs, scripts and test data | GPL-3.0-or-later ([`LICENSE`](LICENSE)) |
| The kernel module in `platform/linht/m33/kmod/`, because the Linux kernel requires it | GPL-2.0-only |
| The documentation (the README files, `docs/`, `platform/*/docs/`), the LaTeX style, the brand guide, the logo files, the drawings and Mr. Nibble | CC-BY-4.0 |
| The fonts in `docs/style/fonts/` and the bitmap font of the field UI | OFL-1.1, each family with the copyright of its authors |
| Monocypher in `third_party/monocypher/` | BSD-2-Clause or CC0-1.0, unchanged from its authors |

The code is free software: you may share and change it under the GNU General Public License,
version 3 or (at your option) any later version. A text or a drawing under CC BY 4.0 may be reused
with the attribution "FART, by Vlastimil OK5VAS, Andreas OE3ANC and Wojciech SP5WWP" and a link to
this repository.
