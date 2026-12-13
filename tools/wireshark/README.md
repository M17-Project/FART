# FART Wireshark dissector

`fart.lua` is a Wireshark dissector for the MAC frames of FART. A MAC frame
on air is an MPDU (MAC protocol data unit), and it carries an MSDU (MAC
service data unit), which is usually one IP datagram. The `radio0` TUN
interface of a station carries only the IP datagrams, so Wireshark on
`radio0` shows no MAC frames. The station can therefore send a monitor
record of every MPDU it transmits or receives as a UDP datagram to a port
(the *monitor*), and each datagram holds one record:

    FART pseudo-header (64 bytes) + MPDU, exactly the bytes on air

Frames with a bad CRC are sent too when the PHY passes them on, with the flag
`crc_ok` = 0. The pseudo-header carries what the PHY knows about the burst,
which is the direction, the station address, the sample index of start and
end, the sample rate, the PHY profile, RSSI, SNR, EVM and CFO. For a received
frame it also carries the result of the signature check of the station
(`fart.ph.auth`, see below). Its layout is in `include/fart/monitor.h`.

`fart.lua` decodes the pseudo-header, the MAC header, every frame type, the
TLVs of the management frames (HELLO, BEACON, JOIN, ACCEPT, REJECT, LEAVE)
and the callsign field. It also reassembles fragmented MSDUs and gives IPv4
and IPv6 payloads to the Wireshark IP dissectors, so you see the ICMP, UDP or
TCP packet inside the DATA frame.

The default port is **UDP 17017**. We chose it because it is not in the list
of well-known services (`/etc/services`), Wireshark 4.2 has no dissector on
it, and it is not the GSMTAP port (4729).

## Install

You need Wireshark 4.2 or later with Lua, which the normal Debian and Ubuntu
packages have. Copy the dissector to your personal plugin folder:

    mkdir -p ~/.local/lib/wireshark/plugins
    cp tools/wireshark/fart.lua ~/.local/lib/wireshark/plugins/

Then restart Wireshark (or use *Analyze → Reload Lua Plugins*, Ctrl+Shift+L),
and `fart.lua` appears in the list under *Help → About Wireshark → Plugins*.

Wireshark does not run Lua plugins as root, so capture as a user in the
`wireshark` group, or decode a saved file as a normal user.

To use the dissector without installing it, load it on the command line:

    wireshark -X lua_script:tools/wireshark/fart.lua ...

## Live capture

The operator's manual (chapter "The daemon fartd", section "Monitor for Wireshark") says how to
switch the monitor on in `fartd` and how to send it from a LinHT to the PC. `fart-macsim` sends it
with `--udp 127.0.0.1:17017`. Then start Wireshark on the interface that carries the datagrams,
which is `lo` on the same machine and the USB interface of the PC (`enx...`) for a LinHT on USB,
and set the display filter `fart` (or `udp.port == 17017`):

    wireshark -k -i lo -f "udp port 17017"

Nothing needs to listen on the port, because Wireshark captures the UDP
datagrams on the interface. The station drops a datagram when its socket buffer
is full and never waits for the network.

`monitor_udp` takes up to four destinations, separated by commas, so a
station can feed a local program and a PC at the same time. Without the
right to capture on an interface, `tools/wireshark/fart-moncap.py` receives
the datagrams of one or more stations (one UDP port each) and writes them
to a capture file that Wireshark opens with the dissector:

    tools/wireshark/fart-moncap.py -p 17021 -p 17022 -o run.pcap --csv run.csv
    wireshark -X lua_script:tools/wireshark/fart.lua run.pcap

`fart-moncap.py` needs neither root rights nor tshark. The file has Ethernet, IPv4 and UDP headers
with the destination port 17017, which the dissector decodes, and the source port is the port on
which the datagram came, so the stations stay apart. Its options:

| Option | Meaning, default |
|---|---|
| `-o`, `--out FILE` | pcap file, required |
| `-p`, `--port PORT` | UDP port to listen on, 17017, once per station for several stations |
| `-t`, `--time SECONDS` | stop after this time, default until `SIGINT` or `SIGTERM` |
| `--csv FILE` | one line per record with the fields of the pseudo-header and the first bytes of the MPDU |

This example shows three simulated stations at wall-clock speed:

    wireshark -k -i lo -f "udp port 17017" &
    build/tools/sim/fart-macsim -n 3 --hello --payload icmp --msdu 600 \
        --frag 256 --rts 200 --load 1 --duration 60 --warmup 0 \
        --udp 127.0.0.1:17017 --udp-station 1 --udp-realtime

`--udp-station N` gives the view of station N (its TX and RX, bad frames
included), and without it you get one record per transmitted burst of all
stations. With `--payload icmp` or `--payload udp` the simulator sends IPv4
datagrams from 10.73.0.N to 10.73.0.M, which the IP dissector of Wireshark
decodes, so the hand-off to it is visible.

## Open a file

To open the sample capture in Wireshark:

    wireshark build/wireshark/sample.pcapng

`scripts/test-wireshark.sh` makes `build/wireshark/sample.pcapng`, which holds
three stations for 20 s in real time as station 1 sees them. Stations 2 and 3
send ICMP echo requests to station 1 and do not hear each other (hidden
terminal). In the capture you see HELLO, RTS / CTS, DATA in 3 fragments with
the reassembled ICMP packet, ACK, bad-CRC records of collided RTS frames, and
retries.

`build/wireshark/hotspot.pcapng` is a closed hotspot network (see below).

## Hotspot and signed control frames

This command runs a simulated hotspot with three clients, and the hotspot
does not know the key of the last one:

    build/tools/sim/fart-macsim -n 4 --hotspot-outsider --payload icmp \
        --msdu 200 --load 1 --duration 30 --warmup 0 --udp 127.0.0.1:17017

`--hotspot` makes station 1 a hotspot (network `SIM-NET`, closed) and the
other stations its clients. `--hotspot-outsider` implies `--hotspot` and also
gives the last station a key that the hotspot does not know. All control
frames are signed with fixed test keys, so each run gives the same bytes. The
capture shows these frames:

- BEACON (type 5), the HELLO of a hotspot, with the TLV AP_INFO: flags
  (`fart.ap.closed`, and `fart.ap.uplink` when the hotspot forwards the
  datagrams of its clients to another network), offer bits
  (`fart.ap.offer.*`), challenge lifetime, epoch, challenge
  (`fart.challenge`) and network name (`fart.ap.name`).
- JOIN (6) with REQUEST (`fart.request.*`), CHALLENGE and NONCE.
- ACCEPT (7) with the assigned IPv4 address, GATEWAY, LEASE, IPv6 prefix,
  DNS servers (`fart.dns`, `fart.dns6`) and DTN node (`fart.dtn.node` is
  `ipn:N.0` or the `dtn://` name).
- REJECT (13) with REASON (`fart.reason`, for example 1 = unknown-key).
- `fart.answer_to` in an ACCEPT or REJECT, which is the frame number of the
  JOIN with the same nonce.

The AUTH TLV is the Ed25519 signature of the frame, with the algorithm, the
key ID, the counter and the signature (`fart.auth.*`). The counter is the Unix
time of the signer in milliseconds, and `fart.auth.time` shows it as a time
when the value is plausible. The AUTH TLV must be the last TLV and have 81
value bytes, otherwise the frame is marked malformed.

**Wireshark does not verify the signature**, because it has no key database.
`signed` in the Info column and `fart.signed == 1` mean only that an AUTH TLV
is present. FART signs frames and never encrypts them, so every byte is
readable in the capture.

## Signature check results

The station that made the record checks the signature of each management
frame it receives and writes the result into byte 14 of the monitor header,
`fart.ph.auth`. The value is the result of that station with its own key
database, and Wireshark only shows it. This is a different thing from the
confirmation of a key by the operator. The values are:

| `fart.ph.auth` | Info column | Meaning |
|---|---|---|
| 0 | | not checked: no management frame, not for this station, policy off, or a TX record |
| 1 | `verified` | good signature of a verified key |
| 2 | `unknown key` | signed with a key the station does not have |
| 3 | `key not verified` | a good signature of a heard key that no operator confirmed yet |
| 4 | `BAD SIGNATURE` | the signature is wrong (expert error `fart.ph.auth.bad_signature`) |
| 5 | `denied` | the key has the deny mark (expert warning `fart.ph.auth.denied`) |
| 6 | `replay` | the station detected a replayed frame, its counter was not above the last one (expert error `fart.ph.auth.replay`) |
| 7 | `clock` | the signature time is too far from the clock of the station |
| 8 | `not signed` | management frame without a signature |

The word stands after `signed` in the Info column of each received
management frame, for example
`RX HELLO 0x0002 TESTQ 10.73.0.2/24, signed, verified`, and the header line of
the record says the same (`signature check: verified`).

## Key exchange and fingerprints

A station that hears a key it does not know can ask for the public key. The
KEY_REQUEST TLV (0x13, in HELLO and BEACON) holds 1 to 4 key IDs of 8 bytes
(`fart.key_request.key_id`), and the station with such a key answers with the
PUBKEY TLV (0x14, in HELLO, BEACON and JOIN), which holds its 32-byte Ed25519
public key (`fart.pubkey.key`). The first 8 bytes of the key are the key ID of
the AUTH TLV of the same frame. The dissector gives the TLV the expert warning
`fart.pubkey.key_id_mismatch` if these 8 bytes differ from the key ID in AUTH
or if the frame has no AUTH TLV.

For each PUBKEY the dissector computes the fingerprint that the operators
compare over another channel (in person, by phone or any other way) before
they confirm a key with `fartctl trust`.
The field is `fart.pubkey.fingerprint`, for example `VBGN-427J-6XZK-4V7T`, and
it is a BLAKE2b digest of 10 bytes over the 32 key bytes in Crockford base32,
the same value that `fart-keygen` and `fartctl keys` print.

To show who asked for whose key, each key ID of a KEY_REQUEST has the
generated field `fart.key_request.owner` with the address and callsign of the
station that signed a frame with this key earlier in the capture, and the Info
column says `asks for the key of 0x0002 TESTQ`. A PUBKEY has the field
`fart.pubkey.requested_in`, which points to the last KEY_REQUEST for this key
before it, and the Info column says `shows its key VBGN-427J-6XZK-4V7T`.

The bit `fart.caps.auth_req` of the CAPS TLV says that the station runs the
policy `require`, so it takes DATA only from stations whose key it knows. The
bit `fart.caps.client` is set in every HELLO and LEAVE of a client: a station
exchanges data only with the stations of its own role group (peers with peers,
a hotspot with its clients), and this bit and the BEACON tell the roles.

## Fragments

As with `ip.defragment`, a fragment shows as data with a link *Reassembled in
frame N*, and the MSDU is decoded once, in the frame with the last fragment.
That frame lists links to the fragments, for example
`3 FART fragments (600 bytes): #5(243), #7(243), #9(114)`. Each fragment
also has a *Fragment* subtree under *Sequence control*
(`fart.fragment.index`, `.more`, `.count`, `.offset`, `.reassembled_in`).

With the preference *Dissect fragments* (off by default) the first fragment
of an IPv4 / IPv6 MSDU also goes to the IP dissector. The packet is cut at the
end of the fragment, so IP and the layers above show length and checksum
problems, and the frame is marked `[IP truncated]` and has the note
`fart.fragment.partial`.

## Compressed IP headers (FART-HC)

Payload types `0x44` (IPv4-HC) and `0x46` (IPv6-HC, RFC 6282 IPHC) carry
datagrams whose IP and UDP headers are compressed (`include/fart/iphc.h`).
The dissector shows the base bits and the inline fields in a *FART-HC*
subtree, rebuilds the whole datagram and gives it to the IP dissector as
the extra data source *FART-HC rebuilt*. The filters `ip`, `ipv6`, `udp`,
`icmp` and so on then work as for plain payloads.

- **IPv4-HC** leaves out the addresses that the receiver knows from the
  HELLO and BEACON frames, so the dissector learns them from the IPV4 TLV of
  those frames earlier in the capture. A frame before the first HELLO of its
  sender shows *address not known yet* (`fart.hc.unknown`) and is not handed
  on, which is why the capture should start one HELLO interval (10 s) before
  the traffic of interest. The dissector shows an omitted IPv4
  Identification field as 0 (RFC 6864) and computes the header checksum
  again.
- **IPv6-HC** link-local addresses follow from the node addresses
  (`fe80::ff:fe00:NNNN`) and need no state. Addresses with the radio prefix
  (context 0) need the preference *IPv6 radio prefix* (default
  `fd00:73::/64`), which you set to `net.ipv6` of the stations or to the
  sub-prefix 0 of the hotspot's IPv6 pool.

`fart.hc.saved` is the number of header bytes the compression saved on
air. A payload that does not decode has the expert info
`fart.hc.malformed`. The CAPS TLV shows the bits `fart.caps.hc` and
`fart.caps.hc_ula` (contexts of the callsign prefixes), and the
IPV6 TLV of an ACCEPT shows the pool length `fart.ipv6_pool_len`.

## Monitor port

The port is set in *Edit → Preferences → Protocols → FART*, and *Decode As… →
UDP port → FART* works for any port. A heuristic on the magic `FART` also finds
records on other UDP ports.

## Display filters

The table lists display filters that we use often:

| Filter | Shows |
|---|---|
| `fart` | all records |
| `fart.dir == 1` | frames this station transmitted (0 = received) |
| `fart.crc_ok == 0` | bursts with a bad CRC (collisions, noise) |
| `fart.type == 0` | DATA (1 ACK, 2 RTS, 3 CTS, 4 HELLO, 5 BEACON, 6 JOIN, 7 ACCEPT, 8 LEAVE, 13 REJECT) |
| `fart.src == 0x0002` | frames from node 0x0002 |
| `fart.addr == 0x0002` | frames from or to node 0x0002 |
| `fart.conv == "0x0001-0x0002"` | both directions between two nodes |
| `fart.dst == 0xffff` | broadcast |
| `fart.flags.retry == 1` | retransmissions |
| `fart.frag > 0 \|\| fart.flags.more_frag == 1` | fragments |
| `fart.flags.agg == 1` | DATA frames of aggregates |
| `fart.type == 9 && fart.ba.held_count > 0` | BLOCK_ACK frames that report a gap (`fart.ba.missing` has the sequence numbers) |
| `fart.type == 10` | BLOCK_ACK_REQ |
| `fart.msdu.len` | frames where an MSDU was reassembled |
| `fart.fragment.reassembled_in == 9` | the fragments of the MSDU decoded in frame 9 |
| `fart.callsign == "SIM-1"` | callsign in a HELLO TLV or in the callsign field |
| `fart.ipv4 == 10.73.0.3` | HELLO with this IPv4 address |
| `fart.ap.name == "SIM-NET"` | BEACONs of this network |
| `fart.type == 6 \|\| fart.type == 7 \|\| fart.type == 13` | the association: JOIN, ACCEPT, REJECT |
| `fart.reason == 1` | REJECT with the reason unknown-key |
| `fart.lease < 60` | ACCEPT with a short lease |
| `fart.signed == 0` | management frames without an AUTH TLV |
| `fart.auth.key_id == 14:c7:0c:7e:0c:4c:77:12` | frames signed with this key |
| `fart.ph.auth == 4` | frames in which the station found a bad signature |
| `fart.ph.auth >= 4 && fart.ph.auth <= 7` | frames the station refused for their signature |
| `fart.caps.auth_req == 1` | stations with the policy require |
| `fart.caps.client == 1` | HELLO and LEAVE of clients |
| `fart.ap.uplink == 1` | BEACONs of hotspots with an uplink |
| `fart.dns` | ACCEPT frames that give DNS servers |
| `fart.key_request.key_id` | KEY_REQUEST: who asks for a key (`fart.src`, `fart.callsign`) |
| `fart.key_request.owner contains "TESTQ"` | requests for the key of TESTQ |
| `fart.key_request.key_id == 14:c7:0c:7e:0c:4c:77:12` | requests for this key |
| `fart.pubkey.fingerprint == "VBGN-427J-6XZK-4V7T"` | the frames that show this key |
| `fart.pubkey.key_id_mismatch` | PUBKEY that does not fit the AUTH TLV |
| `fart.nonce == 13:6d:96:70:c3:d7:34:a0` | a JOIN and its answer |
| `fart.ack.snr < 10` | ACKs that report a low SNR |
| `fart.nav > 50000` | frames that reserve the medium for more than 50 ms |
| `fart.rssi > -60` | received bursts stronger than -60 dBFS |
| `fart.sim` | records from the frame-level simulator |
| `fart && icmp` | ICMP inside DATA frames |
| `fart.ph.gap` | monitor records were lost before this record |
| `_ws.expert.severity >= warning && fart` | FART expert warnings and errors |

To show a field such as `fart.seq`, `fart.rssi`, `fart.snr` or
`fart.radio_time` as a column, right-click it and choose *Apply as Column*.

## Times

A record carries several times, and they mean different things:

- The capture time (Wireshark *Time* column) is the wall clock of the
  capturing host.
- `fart.sample.start` / `fart.sample.end` are the sample index of the radio,
  that is the exact radio time. `fart.radio_time` is start / sample rate, in
  seconds.
- `fart.time` is the clock of the sender when it made the record. With
  `fart.sim` it is `fart.time_sim`, the simulated time.

## Simulator records

`fart-macsim` works on frames and not on samples, so its records have the
flag `sim`, and RSSI, SNR, EVM and CFO are NaN ("not measured"). A bad-CRC record from
the simulator holds the bytes that were sent, because the simulator has no
bit errors. The simulator gives the MAC no SNR, so the SNR byte of each ACK
and CTS is -128 ("not known").

## Test

This command runs the dissector tests in the `fart-sim:dev` container:

    scripts/test-wireshark.sh

The container has tshark. The script captures on `lo` while `fart-macsim`
sends, decodes with `fart.lua` and checks the fields. It keeps these captures
in `build/wireshark/`:

- `sample`, the three stations of the section "Open a file"
- `callsign`, frames with the callsign field
- `hotspot`, the closed hotspot network
- `agg`, aggregates with BLOCK_ACK and BLOCK_ACK_REQ
- `malformed`, broken records made by hand that the dissector must flag,
  among them the signature states bad signature and replay and the test
  vectors of the fingerprint
- `hc`, FART-HC payloads
- `keys`, two `fartd` that exchange their keys

The `hc` payloads are compressed by the code of `fartd`
(`tools/wireshark/hc-sample.c` builds them), and tshark checks the checksums
of the rebuilt datagrams. In the `keys` capture two `fartd` instances on the
virtual medium run the policy require and exchange their keys. The test
confirms the keys with `fartctl trust`, denies one of them, and checks that
the dissector shows the same fingerprints as `fart-keygen` printed.

The fingerprint code is plain Lua with 32-bit halves of the 64-bit words, so
it runs with Lua 5.2 (Wireshark 4.2) as well as with Lua 5.4 (Wireshark 4.4
and later, which the container has).
