<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# fart-web

fart-web is the web interface of a FART station. It is one Python 3 program without any package
outside the standard library, and one page of plain HTML, CSS and JavaScript without external
resources, so it works offline in the field. The same program runs on the Raspberry Pi with the
SX1255 HAT and on the LinHT. The page learns what the radio has from the fartd answers (the TX
power levels with their PA flags, the attenuators, the backend) and the network interfaces from
fart-web, so nothing in it is written for one board.

The page shows the state of the station at a glance (fartd, carrier and profile, transmitter, busy
channel, role and forwarding, the stations heard), the waterfall with I/Q recording, the
neighbours and their keys, the settings, the tests and the journal. Its Help page explains the
values and the actions, and a label with a dotted line explains itself when you hold the pointer
over it or tap it.

## Run it from the source tree

fart-web talks to fartd through its control socket and writes the configuration in `--etc`:

    python3 tools/web/fart-web.py --listen 127.0.0.1:8017 --ctl /run/fart/fartd.ctl \
        --etc /etc/fart --static tools/web/static

The other options are described in `man fart-web`.

To work on the page without a radio, start `mock-fartd.py`. It answers on a control socket with
made-up values and keeps what the page changes in memory, so it touches no radio and no file:

    python3 tools/web/mock-fartd.py /tmp/mock.ctl --board linht --role hotspot
    python3 tools/web/fart-web.py --listen 127.0.0.1:8017 --ctl /tmp/mock.ctl \
        --etc /tmp/etc-copy --static tools/web/static

`--board rpi` gives the level table of the HAT without a PA, `--board linht` the PA levels and the
two attenuators, `--busy` a busy channel and `--empty` a station that hears nobody.

## Security

fart-web has no login, and it runs as root because it writes `/etc/fart` and restarts fartd. Anyone
who reaches its port can switch the transmitter and change the settings. It listens on port 8017
of every interface by default (`0.0.0.0:8017`, so the page is at `http://ADDRESS:8017/`), and never
on port 80 on its own. The radio side is closed: fart-web drops every connection whose answers the
kernel would send through the radio interface (`[net] tun_name`, `radio0`). Only the option
`--allow-radio` (`FART_WEB_OPTS` in the systemd unit) opens the page to the stations of the radio
network. Keep it in a network you trust, or let it listen on `127.0.0.1:8017` and put
a web server with TLS and a login on port 80 or 443 in front of it, for example nginx with
`proxy_pass http://127.0.0.1:8017;` and `auth_basic`.

Every POST needs the header `X-FART: 1`, which a page of another web site cannot send without the
consent of fart-web, so such a page cannot switch the transmitter through the operator's
browser. Control commands go through a whitelist with a check of their arguments (`ALLOWED` in
`fart-web.py`). The raw command box of the page takes only reading commands (`READ_ONLY`).
Commands that write files at a path given by the caller (`iqtap`, `burstlog`) and `quit` are not
allowed. The PA lock (`[txpower] pa_allow`) is only shown: fart-web keeps the line of `radio.ini` as
it is and never sends a command that opens it.

## API

The API serves the page of fart-web and nothing else, so its calls and
JSON names may change with any release. A script that needs a stable
interface talks to fartd through `fartctl --raw`, whose fields are
documented.

| Call | What |
|---|---|
| `GET /api/state` | status, tx, rx, busy, txpower, uplink, safety, auth, neighbours, keys, radio, rec and assoc of fartd in one JSON object (`{"section": {...}, "+table": [...]}`), with `running`, `service` and `restart` (the state of the last restart of the settings page) |
| `GET /api/info` | host name, installed version, the network interfaces with their state and addresses, the PHY profiles, whether `fart-mode role-apply` exists |
| `GET /api/fields` | the description of every field, from `fartctl help` |
| `GET /api/spectrum?since=N` | the waterfall rows after row N |
| `GET /api/read?cmd=WORD` | the raw answer of one reading command |
| `POST /api/cmd` | `{"cmd": "tx on"}`, one command of `ALLOWED` |
| `GET /api/config` | the settings of the files, with what the radio supports (`gains`, `tx_min_hz`, `tx_max_hz`, `pa_allow`) |
| `POST /api/config` | write the settings and restart fartd under a guard: when fartd does not come back with a new process and the new role within 30 s, the old files come back |
| `GET /api/log?n=N` | the last N lines of the fartd journal |
| `GET /api/file/NAME` | `fartd.ini`, `radio.ini`, `role.ini`, `role-hotspot.ini`, `role-client.ini` |
| `GET /api/rec`, `GET /api/rec/NAME` | the I/Q recordings and their download |
| `POST /api/service` | `{"action": "restart" or "stop" or "start"}` |
| `POST /api/ping` | `{"addr": "10.73.1.5", "count": 5}`, ping through radio0 |

The settings page writes the lines `callsign` and `[auth] mode` of `fartd.ini`, the file
`radio.ini` (carrier, correction, the profile choice in `[phy] profile` and `[mac] rate`, the RX gains and the stream rate in `ctl_cmd` when they
differ from `fartd.ini`, the transmitter at the start) and `role.ini` (as the field UI of the LinHT
writes it). Keys of `radio.ini` that the page does not set stay as they are. When `fart-mode
role-apply` exists (on the LinHT), a change of the role runs it, because it also sets up the USB
network of the role.

## Files and assets

| File | Licence | What |
|---|---|---|
| `fart-web.py` | GPL-3.0-or-later | the server |
| `static/index.html`, `app.js`, `theme.js`, `style.css` | GPL-3.0-or-later | the page |
| `static/brand/fart-logo.svg`, `fart-logo-dark.svg` | CC-BY-4.0 | copies of `docs/images/` |
| `static/favicon.svg` | CC-BY-4.0 | the T of the wordmark with its waves |
| `static/nibble/*.svg` | CC-BY-4.0 | Mr. Nibble, drawn by `docs/style/packet/packet.py` |
| `make-assets.py` | GPL-3.0-or-later | makes the logo copies, the favicon and Mr. Nibble |
| `mock-fartd.py` | GPL-3.0-or-later | a control socket with made-up values, for work on the page |
| `test_fart_web.py` | GPL-3.0-or-later | host tests |

The pictures are under the Creative Commons Attribution 4.0 licence like `docs/brand/`
(`LICENSES/CC-BY-4.0.txt`). To make them again after a change of the logo or of `packet.py`:

    uv run --with matplotlib python3 tools/web/make-assets.py

The output is reproducible, so an unchanged source gives no diff in git.

The pixel font is the 6x12 font of the LinHT display, `docs/style/fonts/linht/LinHTField6x12.ttf`,
derived from Terminus Font under the SIL Open Font License 1.1 (`font6x12-OFL.txt` in the same
folder). It is not copied into `static/`: fart-web serves it from the source tree when `static/`
has no copy. The installer copies the two files next to the page, as
`platform/rpi-sx1255/package/build.sh` does:

    docs/style/fonts/linht/LinHTField6x12.ttf  ->  /opt/fart/share/web/LinHTField6x12.ttf
    docs/style/fonts/linht/font6x12-OFL.txt    ->  /opt/fart/share/web/font6x12-OFL.txt
    tools/web/static/ (with brand/, nibble/)   ->  /opt/fart/share/web/
    tools/web/fart-web.py                      ->  /opt/fart/bin/fart-web

The page uses the font at 12, 24, 36 and 48 px only, so every font pixel covers whole screen pixels.
The help paragraphs use the sans serif font of the system, because running text of several lines
is easier to read in a proportional font.

## Tests

    cd tools/web && python3 -m unittest test_fart_web

The tests check the parser of the fartd answers and of `fartctl help`, the whitelist, the ini helpers and
the files that the settings page writes (the PA lock and the backend of the LinHT stay in
`radio.ini`, the rate keys appear only when needed, the profile choice sets `[phy] profile` and `[mac] rate`, a LinHT client keeps `usb0` of
`role-client.ini`), the limit of the request body, and that the server drops the connections over the radio
interface (with the loopback in its place). They need no fartd.
