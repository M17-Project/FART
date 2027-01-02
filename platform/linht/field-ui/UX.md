# Field UI layout

This document holds the rules that every change of `fart-field-ui` must
follow. The operator's manual (chapter "The field UI") describes the
screens and keys, and README.md describes the code.

The LinHT has a 160 × 128 pixel ST7735 display (DRM driver `st7735r`) with
narrow viewing angles, and the unit is used outdoors in the sun, at arm's
length and often with gloves. That is why the UI uses large, bright text on
black and few colours.

## Palette

The screen uses nine colours, defined at the top of `src/ui.c`, and no
other colour may appear on it:

| Name | RGB | Use |
|---|---|---|
| `C_BG` | 0, 0, 0 | background |
| `C_BAR` | 0, 30, 90 | header and footer bars |
| `C_SEL` | 0, 70, 170 | the selected row, the selected tab, the number entry box |
| `C_TXT` | 255, 255, 255 | text that the operator must read: names, titles, selected rows |
| `C_DIM` | 180, 180, 180 | labels and things that are off (a locked PA, a station not heard) |
| `C_VAL` | 80, 230, 255 | measured or set values: frequency, RSSI, SNR, levels |
| `C_OK` | 60, 255, 60 | good: ACTIVE, fix, ping ok, the PA lock closed (SET), a verified key |
| `C_WARN` | 255, 200, 0 | attention: SEARCHING, TX inhibited, a PA level selected, RX gain reduced, a toast, a key heard and not confirmed, "does not know our key", the padlock of the locked keys |
| `C_BAD` | 255, 60, 50 | failure: no fartd, lost, over-temperature, refused, the stop box, a denied key, a changed key, a bad signature; danger: the PA lock open, the strike of the locked PA |

The battery indicator in the header shows the state of charge or the
battery voltage. Its colour follows the charger state from linht-chargerd
(`State` and `Quiet`):

| Colour | Charger |
|---|---|
| `C_TXT` white | on battery (discharging) |
| `C_VAL` cyan | charging |
| `C_OK` green | full (`full`, `full-hold`) |
| `C_WARN` amber | USB connected, charging disabled (charger in HIZ or `charge-off`) |
| `C_BAD` red | a charger fault or chip error, or below 15 % |
| `C_DIM` grey | `BAT--`: no linht-chargerd |

There is no "+" marker for charging, because the colour already shows it.

The state words of the header have their own box colours: OFF on
`C_BAR`, SEARCHING on `C_WARN`, CONNECTING on `C_VAL`, ACTIVE on `C_OK`,
BUSY on `C_WARN` (black text), NO FARTD on `C_BAD` (white text). READY
(a hotspot without a present client) is a frame of `C_VAL` on `C_BAR`
with the word in `C_VAL`, so that it differs from CONNECTING at a glance.

The link quality word (right-aligned on STA line 6 and in the PEER view
of the link peer) is `GOOD` in `C_OK`, `POOR` in `C_BAD` or `BUSY` in
`C_WARN`, and nothing is shown while the quality is not known. `QRM` in
`C_WARN` takes its place from the first busy state of the channel while
the link is on until the link is off: a foreign signal holds the channel,
and FART waits while it hears it.

The key of a station (the HEAR mark and the key line of the PEER view) is
`+` in `C_OK` when verified, `?` in `C_WARN` when only heard, `X` in `C_BAD`
when denied, `!` in `C_BAD` for a changed key, a bad signature, a clock far
off or a key without the hotspot mark, and `-` in `C_DIM` when the station
does not sign. The refusal reason (`refused: ...`) appears in `C_BAD` and
the fingerprint in `C_VAL`.

In the waterfall eight of the colours form a level scale, from the lowest
level to the highest: `C_BG`, `C_BAR`, `C_SEL`, `C_VAL`, `C_OK`, `C_WARN`,
`C_BAD`, `C_TXT`, which is the usual order of a waterfall from black
through blue, cyan, green and amber to red and white. There the colours
mean a level only, and red is a strong signal, not a failure. A grey row
(`C_DIM`) marks a change of the levels. Nowhere else does a colour of the
screen mean a level.

Do not use a dim colour for a value that matters, and do not use a mid
blue for text, because both disappear at an angle.

## Font

There is one font of 6 x 12 pixels with ASCII only, `font6x12.h`. It is
derived from Terminus Font 12x6 (SIL OFL 1.1, `assets/font6x12-OFL.txt`), and
`dev/psf2c.py` makes it at build time. Rows 0 and 1 of each glyph are empty,
so a line of 12 px needs no extra spacing.

Text is drawn only at whole pixels with point filtering, because `text()`,
`textf()`, `rtext()` and `kv()` round the position. Never call the raylib
text functions with a float position or another size. Large digits (RSSI,
SNR, the number entry, the overlay box) are the same font at exactly 2x
(`big()`), so every pixel becomes a 2 x 2 block. There is no anti-aliasing
anywhere, and rectangles and lines are drawn at whole pixels too. The
only bitmap is the waterfall: `px_image()` draws a bitmap of palette
indices as one texture with point filtering at whole pixels, so no pixel
is interpolated and every pixel has a colour of the palette.

To check this, take a native-scale screenshot (`kill -USR1`, or
`--screenshot`), which must contain only palette colours. This command
lists the colours of a screenshot:

    convert shot.png -format %c histogram:info:- | sed 's/.*#\(......\).*/\1/' | sort -u

The list must be a subset of the table above. The documentation has no
screenshots: the operator's manual draws the frames of the screen recorder
(README, "Host development") as vector pictures.

## Grid

The screen is a grid of 26 columns by 10 rows of 6 x 12 pixels, with a
2 px margin on the left:

| Rows | Pixels | What |
|---|---|---|
| header | y 0 to 11 | callsign (left), link state box, the padlock while the keys are locked, battery (right) |
| lines 0 to 7 | y 14 to 109, 12 px each | the screen |
| footer | y 116 to 127 | the four tabs, or the keys of a sub-screen |

A line holds at most 26 characters. Labels start at x 2 and values are
right-aligned at x 158. A list shows at most 8 rows and scrolls with the
selection. The footer shows the tabs on the main screens, and on editors,
questions and run screens it shows the keys ("ENT save  ESC cancel").

## Where information belongs

Each piece of information has one place:

| Place | What |
|---|---|
| Header | global state only: who (callsign), the link state, the battery, the padlock of the locked keys |
| STA | this station: carrier, profile, PA lock, TX and RX, bytes through radio0, GNSS, CPU, date and time with the source of the clock; the peer only while the link is on, in one line (a client and a hotspot: their network, also with the link off). DOWN: the information about the unit (version, uptime, the clock and its age, the battery of linht-chargerd with its capacity and run time, CPU, load), for a client and a hotspot the network of the role (address, gateway or pool, DNS, lease, uplink), then the counters of fartd |
| HEAR, PEER view | other stations, in sections by the role (below): the list (`*` = the link peer, the key mark left of the time), one station with its values, its key and fingerprint and actions; the link peer is chosen here ("Link with this station"), else the strongest partner (a hotspot: the present client with the best SNR, a client: always its hotspot). The key of another station is confirmed, denied or forgotten here, and a client joins a network here |
| SET | every setting of the station, one editor, also the role and its settings, the mode of signed links and the local station's key (its fingerprint, a new key); not the link peer (it changes with the stations around: HEAR) |
| TEST | the field test, the PA test, the waterfall (the spectrum around the carrier, tuned for the receiver only), the mark in the log, and below a rule the last ping or perf test (started in the PEER view or in the side menu) with its station |

The STA screen holds these lines:

| Line | Left | Right (column 23) |
|---|---|---|
| 0 | carrier `438.100 MHz`, the correction after it when not 0 | PA lock mark |
| 1 | profile `P1 gmsk-25k-r34`, or the rate selection (below), then the backend `hwd` or `m33` in column 19 | CAL mark |
| 2 | `RF  RX  -12dB  TX -63dBm*` | |
| 3 | `IP  RX   1.2M  TX 456.8k` | |
| 4 | `GNSS 3D 9 sat 44dB` | |
| 5 | `CPU 48C` and the load of each core in % (columns 8 and 12) | column 17: `HIZ` green while a link lease holds the charger in its high-impedance state, `HIZ fault` red when refused, with the reason |
| 6 | while the link is on: the peer with its RSSI and SNR (`N5CALL-B -58dBFS 21dB`) or `searching`; fartd restarting; with the link off a busy channel, `channel busy 45 %` or `carrier +22 dB` in `C_WARN`. With the quality word the left part has at most 21 characters (`dBFS` becomes `dB` when needed). A client and a hotspot: see below | the link quality `GOOD`, `POOR`, `BUSY`, or `QRM` |
| 7 | date and time, centred: local with the zone, or UTC as `08:37Z`. While the link is on or the link mode runs: the laptop network, `NET up 1>2 PC` green, `NET starting` amber, `NET down` red, `NET off` grey | the time only, `08:37Z`, two columns left of the edge; in column 25 the source of the clock: `G` (GNSS) and `N` (NTP) in `C_OK`, `R` (the RTC at boot) in `C_TXT`, `-` (none) in `C_WARN` |

Line 1 while the rate selection of fartd runs (`mac.rate_profile_lo` is
not 0), in columns 0 to 17:

| Situation | Text |
|---|---|
| no DATA frame to or from the link peer yet, or no peer in the table | `AUTO P7-13`: `AUTO` in `C_TXT`, the profiles that the selection chooses from in `C_VAL` |
| DATA frames with the link peer | `AUTO TX P13 RX P12`: `AUTO` in `C_TXT`, the labels in `C_DIM`, the profile of our last DATA frame to the peer (`neighbour.tx_profile`) and of its last DATA frame to us (`neighbour.rx_profile`) in `C_VAL`, `--` in `C_DIM` for a direction without a DATA frame |

The two profiles differ when the two directions of the link differ. With
one fixed profile line 1 shows that profile, also when the other station
selects its profile, because the choice of the other station is not shown.
The row Profile of SET reads `7 auto 7-13` while the selection runs, the
profile of the station and the profiles that the selection chooses from.

Line 6 of a client and a hotspot, at most 26 characters (a busy channel
with the link off comes first, as for a peer):

| Situation | Text |
|---|---|
| client, link off | `CLIENT any` or `CLIENT FART-NET` in `C_DIM`: the network it wants |
| client, scans | `scan  2 nets` in `C_WARN`, the rows of the network table |
| client, joins | `joining N0HOST` in `C_VAL` |
| client, refused | `refused: unknown key` in `C_BAD`, from `assoc.reject_reason` |
| client, associated | `N0HOST -61dBFS 20dB` as the peer of a peer, the quality at the right |
| hotspot, link off | `HOTSPOT NAME closed` in `C_DIM`, the name cut to 12 characters |
| hotspot, link on | `no client  UP usb0` or `3 clients  UP usb0`: the count in `C_OK` (`C_VAL` without a client), the uplink `UP usb0` in `C_OK`, `failed` in `C_BAD`, `waiting` or `starting` in `C_WARN`, `no uplink` in `C_DIM` |

The RF and IP rows form a small table, with the label RX at column 3 and
TX at column 14 on both rows and the values right after them. RF RX is the
gain reduction R as a negative dB value (0 dB at full gain, amber when
reduced), and RF TX is the level in dBm (`*` marks an estimate, amber with
a PA level). IP RX and TX are the bytes of radio0 since fartd made it.

The top right corner has two marks. The PA lock mark is `PA` in `C_BAD`
when the lock is open, and when it is locked it is `PA` in `C_DIM` with a
diagonal strike in `C_BAD`, drawn pixel by pixel. There is no lock glyph
and no "PA LOCK" text. The CAL mark shows the TX carrier (LO leakage)
calibration of the current level, that is `status.txdc_state` of fartd. It
is `CAL` in `C_OK` for `track`, in `C_WARN` for `none`, `boot` or
`converge` and in `C_DIM` for `off`, and `--` for a fartd without the key.

Do not repeat on a screen what the header shows. The log session and the
file names do not go on the screen either, because they belong to the
logger. The only date on the screen is the clock of STA.

The PEER view holds these lines:

| Line | What |
|---|---|
| 0 | callsign, `PEER` for the link peer, at the right the time since the last frame or `not heard` |
| 1, 2 | RSSI and SNR, large |
| 3 | `CFO -412 Hz`, at the right `AIM` and the link quality |
| 4 | the key: `key verified`, `key heard, not verified`, `refused: unknown key` (none for an older fartd) |
| 5 | `FP 7K3M-Q9TX-B2HD-0VNC`, `FP --` while the key is not received (none for a station that does not sign) |
| next | `does not know our key` while it asked for our key within 120 s |
| next | by the section of HEAR: a network `net FART-NET closed up`, a client of a hotspot `10.73.0.12 lease 412s`, a station that wants to join `wants to join` in `C_WARN`, another station `not a link partner` in `C_DIM` |
| next | while the rate selection of fartd runs and DATA frames went to or from the station: `TX P13       RX P12`, the labels in `C_DIM` at columns 0 and 13, the profiles as in line 1 of STA in `C_VAL` (`C_DIM` when the station is not heard for 5 s). The line is left out when it would take the last row of the actions |
| the rest | the actions, scrolling with the selection. A refused station, a station that wants to join and a station that is not a partner have only their key actions |

Line 0 has the role of a hotspot or a client (`hotspot`, `client`) in
`C_DIM` left of the time.

## Roles

The role of the station (SET, Role) decides the rows of SET, the
sections of HEAR, the link peer and the link states. The role on the
screen is `status.role` of fartd, else the role of role.ini.

SET has the row Role after Address. ENTER opens the choice of PEER,
CLIENT and HOTSPOT and then the question `ROLE HOTSPOT?` with `fartd
restarts` and "no" first. With the link on, the row says `link off
first`. A hotspot has the rows Net name (text entry, up to 32
characters, the callsign when empty), Network (`closed`, `open` after the
question `OPEN NETWORK?` with "no" first), Beacon and Uplink (`off`,
`USB routed`, `USB NAT`), a client the row Network (`any` and the
networks heard, at once with "network NAME", no restart). The rows of
the other roles are not shown. Signed links is grey `closed net` on a
closed hotspot and Laptop net grey `by role` on a client and a hotspot.
The UI writes role.ini (the whole file is the UI's) and runs the role
command (fart-mode role-apply) with the guard of every restart.

The sections of HEAR, each separated by a thin `C_DIM` line:

| Role | Sections |
|---|---|
| peer | the partners (two lines each), the stations refused by signed links (two lines), the others (one line, `C_DIM`), the link peer not heard |
| client | the networks, the clients of its network, the refused stations, the others |
| hotspot | its clients, the stations that want to join, the others (also the refused ones, one line) |

One line of the client and hotspot sections has 26 columns:

| Section | Example | Note |
|---|---|---|
| network | `*FART-NET   20dB U +  3s` | `*` the network it joins, the name cut to 12, `U` an uplink in `C_OK`, the key mark (`!` in `C_WARN` for a closed network without a verified hotspot key), the age |
| client of a hotspot | `*N0CALL-B  .12 21dB + 412s` | `*` the link peer, the last number of its lease address, the lease left; a client not present all `C_DIM` |
| wants to join | `JOIN? N0CALL-1   18dB ?` | a stranger with `joined = 1`, `JOIN?` in `C_WARN` |
| client of the own network | `C N0CALL-1    11dB ?  4s` | |
| other | `H N0HOST         20dB` | not a partner: `H` hotspot, `C` client, `P` peer, all `C_DIM` |

The actions of the PEER view depend on the section of the station:

| Section | Actions |
|---|---|
| network | Join this network, Join any, Aim, Tune, Search, the key, and for its own hotspot Ping and Perf |
| client of the own network | Ping, Perf, the key |
| client of a hotspot | Link with this station, Aim, Ping, Perf, the key (Deny key ends its lease) |
| the rest | the key only |

Confirm key of a
hotspot asks `TRUST AS HOTSPOT?` and sends `trust WHO hotspot`. A
station with a changed key has Replace key in place of Confirm key: it
asks with the line `NEW KEY, OLD ONE DENIED` and sends
`replace CALLSIGN WHO`.

The Confirm key and Station key screens show the fingerprint at twice the
usual text size, with two groups of four characters per line and a space
between them, because the operators compare it over another channel.

## Keys

Each key has one rule:

| Key | Rule |
|---|---|
| P1, P2 (LEFT, RIGHT) | tabs, on every main screen, the PEER view and the run screen; in the waterfall they tune by half of the span |
| UP, DOWN | select a row; in an editor change the value by a step; in the waterfall tune by 25 kHz |
| ENTER | open, do, save |
| ESC | back, cancel; never changes a setting. On a tab it leaves the UI after a question when a menu started it (`--exit-cmd`), otherwise it does nothing there |
| digits | numbers in an editor (P1 deletes one), `#` the sign; in the text entry multi-tap like a phone keypad (2 = A B C 2, 1 = 1 -), the same key within 1 s steps on, UP/DOWN pick the last character, P2 starts the next one |
| `*`, `#`, `0`, digits outside an entry | nothing: no hidden shortcuts. Every action has its place in a menu (SET, HEAR and PEER, TEST, the side menu) or on the PTT and the side button |
| digits 1 to 9 with the side button held | the action of the cell of the side menu (see below) |
| PTT | only a hold of 1.5 s: link on or off; a short press does nothing. On a busy channel the link on asks first. The Link row of SET does the same after a question |
| side button | the side menu from the press to the release |

Every setting uses the same editor, in which ENTER opens, ENTER saves and
ESC cancels.

Only the PTT (held 1.5 s) and the Link row of SET switch the link, and
with it the transmitter, while no other key of the keypad does. The Link
row asks both ways ("LINK ON?", "LINK OFF?", with "no" first, UP/DOWN and
ENTER), so a stray ENTER on SET does nothing. The PTT needs no question on
a clear channel, because holding it is already a deliberate act. On a busy
channel it asks, as every other way to switch the link on does, because
the hold cannot include a fact that the operator did not know: the
question CHANNEL BUSY with the values of fartd and "cancel" first,
"waterfall" and "link on anyway".

The UI asks for confirmation before it selects a PA level, runs perf,
tunes, confirms a key or makes a new key, and a hold is needed to open the
PA lock or to switch the link, while making the radio safer never asks (PA
lock, link off with the PTT). Deny key and Forget key
do not ask either, because they only take trust away, and Forget key is
offered for a verified key only. The Link row of SET is the exception, with
one question for on and off on the same screen both ways. Opening the PA lock
needs ENTER held for 2 s and the antenna question.

Actions leave the current tab selected, so an action shows its result
where it was started. A ping or perf test has its own run screen until ESC.

The key guard drops a key press from 5 ms before the start of a burst to
50 ms after its end while a PA level is selected, because the RF of the burst causes ghost key
presses. Releases always pass. During the field test and the PA test only
the side button held for 1.5 s acts.

## Backlight

With "Backlight off" of SET (`backlight_off_min` of ui.conf) the
backlight of the display and of the keypad goes off after that many minutes without a press of a key, the
side button or the PTT. The first press in the dark only turns it on and
is dropped, on every screen and in every state, so that nobody acts on a
screen that he cannot see. No other event turns it on: an overlay, a
toast or a new link state waits until the operator looks.

## Side menu

What each key of the side menu does is described in the operator's
manual, chapter "The field UI", section "Side button". The menu opens as
soon as the side button goes down and closes when it comes up, and it
covers the screen from line 0 to line 6:

| Line | What |
|---|---|
| 0 | the title `SIDE MENU` in `C_TXT`, at the right `keys locked` in `C_WARN` while the keys are locked |
| 1, 3, 5 | the keys 1 2 3, 4 5 6 and 7 8 9 laid out like the keypad of the Retevis C62 (the commercial handheld whose case and keypad the LinHT uses), each the digit in `C_WARN` and after a space its label of at most 6 characters in `C_VAL`, in columns of 53 px (x 2, 55, 108) |
| 2, 4, 6 | under each label the state of its action now, at most 8 characters in `C_VAL` (`P8`, `b+9`, `20dB`, `N5CALL-B`, `next 4`, `60%`, `MUTE`) |

A thin line in `C_DIM` (1 px) above each row of keys separates the rows,
and there are no frames around the cells. Line 7 stays free for the
toast of an action, and the footer says `1-9 act   release closes`. The
screen below stays as it was, and the menu is drawn over the overlay box
and under the toast. Cells that cannot act (the keys are locked) are all
in `C_DIM`.

The tables `fu_hot_keys` (STA, HEAR and SET) and `fu_hot_keys_wf` (the
waterfall) in `src/app.c` are the only place that maps the keys to the
actions. In the waterfall the cells that stay keep their place, and the
cells 3, 6 and 7 are empty, because nothing transmits from there. While
the keys are locked, the header shows a padlock in `C_WARN` left of the
battery, drawn pixel by pixel.

## Field test

The operator's manual describes the field test and its screens in the
chapter "The field test". The run screen shows the role on its first line
and the state of the runner on line 1, and line 2 tells the operator what
the other unit cannot, for example the SNR of the caller on a listener
that answers.

The result list shows the step name in 8 columns, then at most 15
characters. A step that passed shows the SNR, the goodput in kbit/s and
the PER when it is 1 % or more: `30dB 141k 2%`. FULL and ALL also measure the goodput
with aggregation, shown after a slash: `30dB 118/163k`. A text that is
too long drops the `k` of the pair first (`14dB 118/163 1%`), then the
`dB` (`11 118/163 12%`).

## Waterfall

The keys and the tuning of the waterfall are described in the operator's
manual, chapter "The field UI", section "Waterfall". The screen uses the
grid of the other screens:

| Rows (y) | What |
|---|---|
| header, 0 to 11 | unchanged |
| line 0, 14 to 25 | left the frequency it looks at, `437.2125 MHz`, in `C_VAL` at the setting and in `C_WARN` when tuned away; right the strongest bin of the newest row `pk -48dB`, `CLIP` in `C_BAD`, or `REC 0:12` in `C_BAD` while recording |
| 26 to 28 | ticks in `C_DIM` at the centre of the channel and at the edges of its occupied bandwidth |
| 29 to 109 | the waterfall, 160 by 81 pixels, the newest row at the top |
| 111 to 114 | the eight colours of the scale as a strip |
| footer | `UP/DN 25k P1/P2 span ESC`, `link on: view  ESC back`, or the recording with the time left |

In the waterfall P1 and P2 tune and do not change the tab. ESC after
tuning asks "USE ... MHz?" with "no" first, and only "yes" changes the
setting, which keeps the rule that ESC never changes a setting.

## LEDs and sounds

The patterns of the green LED and the sounds are listed in the operator's
manual, chapter "The field UI", sections "LEDs" and "Tones". The red LED
shows the transmitter, and only the RF path helper drives it. One volume,
"Tone vol" of SET, applies to every sound of the UI and of the field
test, and at 0 % the player is not started at all. The UI makes no sound
and no LED pattern of its own for the field test states, so a listening
unit stays quiet and the green LED shows the link state only.

## Text on the screen

The text on the screen follows four rules:

- Use short words that the operator reads at a glance, such as "locked",
  "searching" or "not heard".
- Give no hints for things the manual explains (how to switch the link,
  which key scrolls). A hint is allowed only on a screen that would
  otherwise trap the operator: the footer of an editor, a question or a
  run screen.
- Use no semicolons and no abbreviations that the manual does not define.
- Show a missing value as `--`, never as an empty place or a zero.
