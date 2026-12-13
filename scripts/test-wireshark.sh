#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Test of the Wireshark dissector tools/wireshark/fart.lua with real
# captures. In the container (docker/sim.Dockerfile, it has tshark):
#   1. build fart-macsim,
#   2. capture on lo with tshark while fart-macsim sends its frames to
#      the FART monitor port (UDP 17017),
#   3. decode the captures with the dissector and check the fields:
#      callsign (TLV and callsign field), IPv4 / ICMP inside DATA,
#      reassembly of fragments, a bad-CRC record, the SNR in the ACK,
#      the hotspot frames (BEACON, JOIN, ACCEPT, REJECT) and the AUTH
#      TLV of the signed control frames, aggregates with BLOCK_ACK and
#      BLOCK_ACK_REQ, the key exchange of two fartd (KEY_REQUEST,
#      PUBKEY, fingerprint, the signature check of the station in the
#      monitor header), no Lua error, no malformed frame.
#
#   scripts/test-wireshark.sh [-o OUTDIR]
#
#   -o OUTDIR   captures and decoded text (default build/wireshark)
#
# The captures stay in OUTDIR:
#   sample.pcapng   3 stations as station 1 sees them, 20 s in real time:
#                   HELLO, ICMP over DATA with 3 fragments, RTS/CTS, ACK,
#                   hidden-terminal collisions (bad-CRC records), retries
#   callsign.pcapng 2 stations, UDP payload, callsign field in every
#                   frame, TX records of all stations
#   hotspot.pcapng  4 stations, TX records of all: station 1 is a
#                   hotspot of a closed network, 2 and 3 join it and
#                   send ICMP, the hotspot does not know the key of 4
#                   and rejects it. All control frames are signed.
#   agg.pcapng      2 stations, 15 % frame loss: aggregates of ICMP
#                   DATA frames, BLOCK_ACK with a bitmap, BLOCK_ACK_REQ
#   keys.pcapng     2 fartd on the virtual medium, 1 kS/s real time, policy
#                   require, keys from fart-keygen, no key known at the
#                   start: KEY_REQUEST and PUBKEY, the keys stay heard and
#                   not verified until the operators confirm them
#                   (fartctl trust), then verified, then TESTQ denies TESTP.
#                   Records of both stations, RX and TX.
#   malformed.pcapng  broken records made by hand, and records with the
#                   signature states that fartd does not show on a clean
#                   link (bad signature, replay)
#   hc.pcapng       FART-HC: IPv4-HC and IPv6-HC payloads compressed with
#                   src/net/iphc.c (tools/wireshark/hc-sample.c), the
#                   HELLOs that give the IPv4 addresses, an ACCEPT with
#                   the pool length, a station without HELLO, a bad IPHC
set -eu

IMAGE=${FART_SIM_IMAGE:-fart-sim:dev}
OUT=""
while getopts "o:h" o; do
    case "$o" in
    o) OUT=$OPTARG ;;
    h) sed -n '3,48p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) exit 2 ;;
    esac
done

SRC=$(cd "$(dirname "$0")/.." && pwd)
[ -n "$OUT" ] || OUT="$SRC/build/wireshark"
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)

if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
    echo "error: docker image $IMAGE not found. Build it with:" >&2
    echo "  docker build -t $IMAGE -f docker/sim.Dockerfile docker" >&2
    exit 1
fi

# The archive of 3GPP TS 38.212 that the build downloads
# (src/phy/CMakeLists.txt) stays in build/spec between the runs.
SPEC=$SRC/build/spec
mkdir -p "$SPEC"

# FART_DOCKER_ARGS: extra arguments for docker run (CPU and memory limits)
# shellcheck disable=SC2086
exec nice -n 19 docker run --rm ${FART_DOCKER_ARGS:-} -v "$SRC":/src:ro -v "$OUT":/out \
    -v "$SPEC":/spec -e FART_SPEC_DIR=/spec \
    -e HOST_UID="$(id -u)" -e HOST_GID="$(id -g)" "$IMAGE" sh -c '
set -e
trap "chown -R $HOST_UID:$HOST_GID /out /spec" EXIT
echo "== build"
nice -n 19 cmake -S /src -B /tmp/build -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_TESTING=OFF >/out/build.log 2>&1 &&
nice -n 19 ninja -C /tmp/build fart-macsim fartd fart-channeld fartctl fart-keygen \
    >>/out/build.log 2>&1 || {
    echo "error: the build failed:" >&2; tail -n 30 /out/build.log >&2; exit 1; }
nice -n 19 cc -O1 -I/src/include -I/src/tests/net -o /tmp/hc-sample \
    /src/tools/wireshark/hc-sample.c /src/src/net/iphc.c /src/src/net/ip6map.c \
    >>/out/build.log 2>&1 || {
    echo "error: hc-sample did not build:" >&2; tail -n 30 /out/build.log >&2; exit 1; }
SIM=/tmp/build/tools/sim/fart-macsim
LUA=/src/tools/wireshark/fart.lua
PORT=17017
PROBE=17018   # capture start probe, not FART
# Source port of the hand-made records. An ephemeral port falls into the
# traceroute range 33434-33534 now and then, and Wireshark then adds a
# "Possible traceroute" expert item to every record of the sender.
HANDPORT=17019

# capture NAME command...: capture on lo while the command sends
capture() {
    name=$1; shift
    rm -f /out/$name.pcapng /tmp/$name.cap.log
    tshark -q -i lo -f "udp port $PORT or udp port $PROBE" \
        -w /tmp/$name.pcapng >/tmp/$name.cap.log 2>&1 &
    pid=$!
    i=0
    until grep -q "Capturing on" /tmp/$name.cap.log; do
        i=$((i + 1)); [ $i -lt 100 ] || { cat /tmp/$name.cap.log; exit 1; }
        sleep 0.1
    done
    # "Capturing on" comes before the capture really runs. The first
    # frames of a fast scenario (warmup 0, not real time) were lost now and
    # then, so wait until a probe datagram on another port is in the file.
    i=0
    until python3 -c "import socket; socket.socket(socket.AF_INET, \
socket.SOCK_DGRAM).sendto(b\"probe\", (\"127.0.0.1\", $PROBE))" &&
          [ "$(tshark -r /tmp/$name.pcapng 2>/dev/null | wc -l)" -gt 0 ]; do
        i=$((i + 1)); [ $i -lt 100 ] || { echo "capture never started"; exit 1; }
        sleep 0.05
    done
    "$@" >/out/$name.log.txt
    sleep 1
    kill -INT $pid; wait $pid || true
    cp /tmp/$name.pcapng /out/$name.pcapng
    chmod 644 /out/$name.pcapng
    grep "^# monitor" /out/$name.log.txt || true
}

echo "== capture"
# Stations 2 and 3 send to station 1 and do not hear each other (hidden
# terminal). Real time, so the capture has the timing of the radio.
capture sample "$SIM" --udp 127.0.0.1:$PORT -n 3 --hidden --traffic sink --hello --payload icmp \
    --msdu 600 --frag 256 --rts 200 --load 1.5 --duration 20 --warmup 0 \
    --seed 3 --udp-station 1 ${FAST:---udp-realtime}
capture callsign "$SIM" --udp 127.0.0.1:$PORT -n 2 --hello --callsign --payload udp --msdu 100 --load 2 \
    --duration 5 --warmup 0 --seed 2
# Station 1 is a hotspot, 2 and 3 are its clients, 4 has a key that the
# hotspot does not know. Fixed keys and seed: the same bytes in each run.
capture hotspot "$SIM" --udp 127.0.0.1:$PORT -n 4 --hotspot-outsider --payload icmp --msdu 200 \
    --load 1 --duration 30 --warmup 0 --seed 5
# Aggregation with block acknowledgement on a link that loses 15 % of
# the frames: aggregates, BLOCK_ACK with a bitmap, BLOCK_ACK_REQ.
capture agg "$SIM" --udp 127.0.0.1:$PORT -n 2 --hello --payload icmp --msdu 300 --agg 8 \
    --agg-airtime 1000 --loss 0.15 --duration 12 --warmup 0 --seed 4

# Broken records, made by hand: the dissector must flag them, not fail.
capture malformed python3 -c "
import socket, struct
def rec(mpdu, flags=1, auth=0, d=0):
    h = b\"FART\" + struct.pack(\"<BBBBHHHBBIIQQQffff\", 1, 64, d, 0, flags, 1,
        len(mpdu), auth, 0, 0, 250000, 0, 0, 1, *([float(\"nan\")] * 4))
    return h + mpdu
hdr = lambda t, fl=0: bytes([t, fl]) + struct.pack(\"<HHHH\", 0x4D17, 0xFFFF, 2, 0)
# HELLO with UID 0xa10000NN, AUTH, PUBKEY and KEY_REQUEST TLVs
mg = lambda n, tlvs: hdr(4) + struct.pack(\"<I\", 0xa1000000 + n) + tlvs
auth = lambda pk: b\"\\x09\\x51\\x01\" + pk[:8] + struct.pack(\"<Q\", 1790000000000) + bytes(64)
pub = lambda pk: b\"\\x14\\x20\" + pk
kreq = lambda *pks: bytes([0x13, 8 * len(pks)]) + b\"\".join(pk[:8] for pk in pks)
PK1 = bytes.fromhex(\"d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a\")
PK2 = bytes.fromhex(\"3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c\")
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind((\"127.0.0.1\", $HANDPORT))
for m in (hdr(0)[:6],                                   # shorter than the header
          hdr(4) + b\"\\1\\2\\3\\4\" + b\"\\x01\\x10AB\",          # TLV past the end
          hdr(4) + b\"\\1\\2\\3\\4\" + b\"\\x02\\x03\\1\\2\\3\",    # IPV4 TLV, bad length
          hdr(1),                                       # ACK too short
          hdr(11) + b\"\\0\\0\",                           # reserved type GRANT
          hdr(9) + b\"\\x40\\x06\\x28\",                   # BLOCK_ACK too short
          bytes([0x20]) + hdr(0)[1:] + b\"\\0\\0\\4\",        # version 1
          hdr(2, 0x10) + b\"\\0\" * 5,                       # CALLSIGN flag, no field
          hdr(4) + b\"\\1\\0\\0\\xa1\" + b\"\\x09\\x51\\1\" + bytes(80)
              + b\"\\x06\\x02\\x14\\0\",                     # AUTH TLV is not the last TLV
          hdr(4) + b\"\\2\\0\\0\\xa1\" + b\"\\x09\\x10\\1\" + bytes(15),  # AUTH TLV, bad length
          hdr(5) + b\"\\3\\0\\0\\xa1\" + b\"\\x08\\x05\" + bytes(5),     # AP_INFO too short
          mg(9, b\"\\x13\\x0c\" + bytes(12))):                # KEY_REQUEST, bad length
    s.sendto(rec(m), (\"127.0.0.1\", $PORT))
s.sendto(rec(mg(10, auth(PK1)), auth=1, d=1), (\"127.0.0.1\", $PORT))  # TX record with a check state
# Signature states, as fartd writes them into the monitor header, and the
# key exchange TLVs with the test vectors of the fingerprint.
for m, a in ((mg(4, pub(PK1) + auth(PK1)), 1),           # verified, PUBKEY fits
             (mg(5, pub(PK2) + auth(PK1)), 4),           # bad signature, PUBKEY does not fit
             (mg(6, auth(PK1)), 5),                      # denied key
             (mg(7, auth(PK1)), 6),                      # replay
             (mg(8, kreq(PK1, PK2) + auth(PK2)), 2),     # asks for two keys
             (mg(11, pub(PK2)), 0)):                     # PUBKEY without AUTH
    s.sendto(rec(m, auth=a), (\"127.0.0.1\", $PORT))
s.sendto(rec(hdr(1) + b\"\\x11\\x01\\x2b\"), (\"127.0.0.1\", $PORT))  # good ACK, SNR 43 x 0.5 dB
# good BLOCK_ACK: window start 100, SNR 20 dB, BER not known, 102 and 103 held
s.sendto(rec(hdr(9) + b\"\\x40\\x06\\x28\\xff\\x0c\" + bytes(7)), (\"127.0.0.1\", $PORT))
# good BLOCK_ACK_REQ, window start 100
s.sendto(rec(hdr(10) + b\"\\x40\\x06\"), (\"127.0.0.1\", $PORT))
s.sendto(b\"FART\\1\\x08xx\", (\"127.0.0.1\", $PORT))           # bad header length
# a BEACON with the flags CLOSED and UPLINK, and an ACCEPT whose DNS TLV
# holds two whole addresses and one byte more
s.sendto(rec(hdr(5) + b\"\\x20\\0\\0\\xa1\" + b\"\\x08\\x13\\x03\\x01\\0\\x3c\\0\" + bytes(12) + b\"UP\"), (\"127.0.0.1\", $PORT))
s.sendto(rec(hdr(7) + b\"\\x21\\0\\0\\xa1\" + b\"\\x15\\x09\\x2c\\1\\1\\1\\x0a\\x49\\0\\1\\0\"), (\"127.0.0.1\", $PORT))
"

# FART-HC payloads, compressed by the code of fartd
capture hc /tmp/hc-sample 127.0.0.1 $PORT

# Key exchange of two fartd that take only stations whose key they know
# (as the scenario keys of tests/daemon/run_e2e.sh). Each station starts
# with an empty known-keys file. It asks the other for its key
# (KEY_REQUEST), gets the PUBKEY and keeps it as heard, not verified.
# The operators confirm the keys, the frames are verified from then on.
# At the end TESTQ denies the key of TESTP.
B=/tmp/build
KD=/tmp/keys
kval() { "$B/tools/fartctl/fartctl" -s "$KD/$1.ctl" --raw all 2>/dev/null |
    sed -n "s/^$2=//p" | head -n 1; }
kwait() { # station key value seconds
    i=0
    while [ "$(kval "$1" "$2")" != "$3" ]; do
        i=$((i + 1)); [ $i -lt $(($4 * 10)) ] || { echo "# $1 $2 is not $3"; return 0; }
        sleep 0.1
    done
}
keys_run() {
    rm -rf $KD; mkdir -p $KD
    pids=""
    "$B/tools/channeld/fart-channeld" -s $KD/m.sock -r 250000 -m realtime -S 1 \
        -n -70 -i 0 -q 2>$KD/medium.log &
    pids="$pids $!"
    i=0
    until [ -S $KD/m.sock ]; do
        i=$((i + 1)); [ $i -lt 100 ] || { echo "fart-channeld did not start"; exit 1; }
        sleep 0.05
    done
    a=1
    for k in P Q; do
        "$B/tools/keygen/fart-keygen" -c TEST$k -o $KD/$k.key >/dev/null 2>$KD/$k.keygen
        "$B/src/daemon/fartd" -n $k -g TEST$k -a $a -s $KD/m.sock -p 8 --no-tun \
            -i 10.73.0.$a/24 -C $KD/$k.ctl -S $a -x 120 -o hello_interval_ms=2000 \
            -o auth.mode=require -o auth.key=$KD/$k.key -o auth.known_keys=$KD/$k.keys \
            -o auth.state_file=$KD/$k.state -m 127.0.0.1:$PORT 2>$KD/$k.log &
        pids="$pids $!"
        a=2
    done
    kwait P auth.keys_heard 1 30
    kwait Q auth.keys_heard 1 30
    sleep 5   # frames of a heard key that is not verified
    "$B/tools/fartctl/fartctl" -s $KD/P.ctl trust TESTQ >/dev/null
    "$B/tools/fartctl/fartctl" -s $KD/Q.ctl trust TESTP >/dev/null
    kwait P status.neighbours 1 20
    kwait Q status.neighbours 1 20
    sleep 5   # verified frames
    "$B/tools/fartctl/fartctl" -s $KD/Q.ctl deny TESTP >/dev/null
    sleep 5   # frames of a denied key
    echo "# keys: P heard $(kval P auth.keys_heard) verified $(kval P auth.keys_verified)," \
        "Q strangers $(kval Q auth.strangers)"
    kill $pids 2>/dev/null; wait $pids 2>/dev/null || true
}
capture keys keys_run
grep "^# keys" /out/keys.log.txt || true

echo "== decode"
fail=0
# Wireshark does not run Lua plugins as root: decode as user nobody.
# DEC_OPTS: extra tshark options (preferences) for count / check.
DEC_OPTS=""
dec() { HOME=/tmp setpriv --reuid=65534 --regid=65534 --clear-groups \
    tshark -X lua_script:$LUA $DEC_OPTS -2 -r "$@" 2>&1; }
# count FILE FILTER: number of frames that match
count() { dec /out/$1.pcapng -Y "$2" -T fields -e frame.number | grep -c "^[0-9]" || true; }
check() { # name file filter min [max]
    n=$(count "$2" "$3")
    if [ "$n" -ge "$4" ] && { [ $# -lt 5 ] || [ "$n" -le "$5" ]; }; then
        printf "ok    %-40s %5s frames  (%s)\n" "$1" "$n" "$3"
    else
        printf "FAIL  %-40s %5s frames  (%s)\n" "$1" "$n" "$3"; fail=1
    fi
}
for f in sample callsign hotspot agg malformed hc keys; do
    dec /out/$f.pcapng -V >/tmp/$f-V.txt; cp /tmp/$f-V.txt /out/
    dec /out/$f.pcapng >/tmp/$f.txt; cp /tmp/$f.txt /out/
    if grep -q "Lua Error\|Lua: Error" /out/$f-V.txt /out/$f.txt; then
        echo "FAIL  Lua error in $f:"; grep -m3 "Lua" /out/$f-V.txt; fail=1
    fi
done
check "all records decoded as FART"     sample  "udp.port == $PORT && !fart" 0 0
check "HELLO with callsign TLV"         sample  "fart.type == 4 && fart.callsign == \"SIM-2\"" 1
check "HELLO IPv4 TLV"                  sample  "fart.type == 4 && fart.ipv4 == 10.73.0.3 && fart.ipv4_prefix == 24" 1
check "HELLO address claim, fixed"       sample  "fart.type == 4 && fart.addr.fixed == 1 && fart.addr.tentative == 0 && fart.caps.addr == 1" 1
check "no unknown capability bit"       sample  "fart.type == 4 && fart.caps.other != 0" 0 0
check "ICMP echo inside DATA"           sample  "fart.type == 0 && icmp.type == 8 && ip.dst == 10.73.0.1" 1
check "reassembled MSDU, 3 fragments"   sample  "fart.msdu.len == 600 && icmp" 1
check "fragment points to reassembly"   sample  "fart.fragment.reassembled_in && !fart.msdu.len" 1
check "Fragment subtree, first fragment" sample "fart.fragment.index == 0 && fart.fragment.more == 1 && fart.fragment.count == 3" 1
check "fragment list in reassembled frame" sample "fart.fragments.count == 3 && fart.fragments.fragment" 1
check "fragments are data by default"   sample  "fart.fragment.more == 1 && icmp" 0 0
if grep -q "Flags: 0x02 (MORE_FRAG)" /out/sample-V.txt; then
    echo "ok    collapsed Flags line names the flags"
else
    echo "FAIL  collapsed Flags line names the flags"; fail=1
fi
if grep -q "FART fragments (600 bytes): #" /out/sample-V.txt; then
    echo "ok    fragment list line in the reassembled frame"
else
    echo "FAIL  fragment list line in the reassembled frame"; fail=1
fi
DEC_OPTS="-o fart.dissect_frags:TRUE"
check "pref: first fragment to IP"      sample  "fart.fragment.index == 0 && fart.fragment.more == 1 && icmp.type == 8" 1
check "pref: partial note"              sample  "fart.fragment.partial" 1
check "pref: middle fragment stays data" sample "fart.fragment.index == 1 && icmp" 0 0
DEC_OPTS=""
check "bad CRC record"                  sample  "fart.crc_ok == 0" 1
check "bad CRC expert info"             sample  "fart.crc_bad" 1
check "ACK SNR byte decoded"            sample  "fart.type == 1 && fart.snr_report_raw" 1
check "ACK SNR 21.5 dB (hand-made)"     malformed "fart.type == 1 && fart.ack.snr == 21.5" 1 1
check "RTS and CTS"                     sample  "fart.type == 2 || fart.type == 3" 2
check "retry flag"                      sample  "fart.flags.retry == 1" 1
check "no malformed frame"              sample  "_ws.malformed || fart.malformed || fart.ph.bad" 0 0
check "no lost monitor record"          sample  "fart.ph.gap" 0 0
check "callsign field in every frame"   callsign "fart && !fart.callsign_field" 0 0
check "callsign field decoded"          callsign "fart.type == 0 && fart.callsign == \"SIM-1\"" 1
check "UDP inside DATA"                 callsign "fart.type == 0 && udp.dstport == 9 && ip.src == 10.73.0.1" 1
check "no malformed frame"              callsign "_ws.malformed || fart.malformed || fart.ph.bad" 0 0
# Hotspot mode and signed control frames. Wireshark shows the AUTH TLV;
# it does not verify the signature.
H=hotspot
SIGNED="fart.auth.alg == 1 && fart.auth.key_id && fart.auth.counter > 1767225600000 && fart.auth.time && len(fart.auth.signature) == 64"
check "all records decoded as FART"     $H "udp.port == $PORT && !fart" 0 0
check "BEACON: AP_INFO name, challenge" $H "fart.type == 5 && fart.ap.name == \"SIM-NET\" && fart.ap.closed == 1 && fart.ap.offer == 0x000f && fart.ap.epoch && len(fart.challenge) == 8" 1
check "BEACON: hotspot capability bit"  $H "fart.type == 5 && fart.caps.ap == 1 && fart.ipv4 == 10.73.0.1" 1
check "HELLO of a client: probe bit"    $H "fart.type == 4 && fart.caps.scan == 1" 1
check "BEACON is no probe"              $H "fart.type == 5 && fart.caps.scan == 1" 0 0
check "HELLO of a client: role bit"     $H "fart.type == 4 && fart.caps.client == 1" 1
check "BEACON has no client bit"        $H "fart.type == 5 && fart.caps.client == 1" 0 0
check "BEACON: no uplink"               $H "fart.type == 5 && fart.ap.uplink == 0" 1
check "no unknown capability bit"       $H "fart.caps.other != 0" 0 0
check "JOIN: address claim"             $H "fart.type == 6 && fart.addr.flags == 0x01" 2
check "JOIN: REQUEST, CHALLENGE, NONCE" $H "fart.type == 6 && fart.request == 0x000f && fart.request.dtn_ipn == 1 && len(fart.challenge) == 8 && len(fart.nonce) == 8" 2
check "ACCEPT: IPv4, gateway, lease"    $H "fart.type == 7 && fart.ipv4 == 10.73.0.10 && fart.ipv4_prefix == 24 && fart.gateway == 10.73.0.1 && fart.lease == 600" 1
check "ACCEPT: IPv6 prefix"             $H "fart.type == 7 && fart.ipv6 == fd00:73:0:1:: && fart.ipv6_prefix == 64" 1
check "ACCEPT: DNS and DNS6 servers"    $H "fart.type == 7 && fart.dns == 10.73.0.1 && fart.dns6 == fd00:73::53" 1
check "ACCEPT: DTN node ipn and dtn"    $H "fart.type == 7 && fart.dtn.ipn == 7300 && fart.dtn.node == \"ipn:7300.0\" && fart.dtn.node == \"dtn://sim-2.sim.test/\"" 1
check "ACCEPT points to its JOIN"       $H "fart.type == 7 && fart.answer_to" 2
check "REJECT: reason unknown-key"      $H "fart.type == 13 && fart.reason == 1 && fart.dst == 0x0004 && fart.answer_to" 1
check "no ACCEPT for the outsider"      $H "fart.type == 7 && fart.dst == 0x0004" 0 0
check "AUTH TLV in HELLO"               $H "fart.type == 4 && $SIGNED" 1
check "AUTH TLV in BEACON, key id"      $H "fart.type == 5 && $SIGNED && fart.auth.key_id == 14:c7:0c:7e:0c:4c:77:12" 1
check "AUTH TLV in JOIN"                $H "fart.type == 6 && $SIGNED" 2
check "AUTH TLV in ACCEPT"              $H "fart.type == 7 && $SIGNED" 2
check "AUTH TLV in REJECT and LEAVE"    $H "(fart.type == 13 || fart.type == 8) && $SIGNED" 2
check "every management frame is signed" $H "fart.uid && fart.signed == 0" 0 0
check "DATA from the lease address"     $H "fart.type == 0 && icmp.type == 8 && ip.src == 10.73.0.10 && ip.dst == 10.73.0.1" 1
check "no reserved type or TLV"         $H "fart.reserved" 0 0
check "no malformed frame"              $H "_ws.malformed || fart.malformed || fart.ph.bad" 0 0
check "no lost monitor record"          $H "fart.ph.gap" 0 0
# The nonce of each ACCEPT / REJECT is the nonce of a JOIN.
nonces() { dec /out/$H.pcapng -Y "$1" -T fields -e fart.nonce | grep "^[0-9a-f]" | sort -u; }
nonces "fart.type == 6" >/tmp/nonce-join.txt
nonces "fart.type == 7 || fart.type == 13" >/tmp/nonce-answer.txt
if [ -s /tmp/nonce-answer.txt ] && ! grep -qvxFf /tmp/nonce-join.txt /tmp/nonce-answer.txt; then
    echo "ok    nonce of each ACCEPT / REJECT is the nonce of a JOIN ($(wc -l </tmp/nonce-answer.txt) nonces)"
else
    echo "FAIL  nonce of each ACCEPT / REJECT is the nonce of a JOIN"; fail=1
fi
info() { # name pattern [capture]: a line of the Info column
    if grep -q "$2" /out/${3:-$H}.txt; then
        echo "ok    $1"
    else
        echo "FAIL  $1  ($2)"; fail=1
    fi
}
info "Info: BEACON"  "BEACON 0x0001 SIM-1 \"SIM-NET\" closed 10.73.0.1/24, signed"
info "Info: JOIN"    "JOIN 0x0002 SIM-2 → hotspot 0x0001, wants IPv4+IPv6+ipn+dtn, signed"
info "Info: ACCEPT"  "ACCEPT 0x0001 SIM-1 → 0x0002 10.73.0.10/24 fd00:73:0:1::/64 ipn:7300.0 lease 600 s, signed"
info "Info: REJECT"  "REJECT 0x0001 SIM-1 → 0x0004 unknown-key, signed"
if grep -q "signature not verified by Wireshark" /out/$H-V.txt; then
    echo "ok    AUTH TLV says that the signature is not verified"
else
    echo "FAIL  AUTH TLV says that the signature is not verified"; fail=1
fi
# Aggregation and block acknowledgement.
A=agg
check "all records decoded as FART"     $A "udp.port == $PORT && !fart" 0 0
check "HELLO: block ACK capability"     $A "fart.type == 4 && fart.caps.block_ack == 1" 1
check "no unknown capability bit"       $A "fart.caps.other != 0" 0 0
check "DATA of an aggregate, ICMP"      $A "fart.type == 0 && fart.flags.agg == 1 && icmp.type == 8" 8
check "last MPDU asks for BLOCK_ACK"    $A "fart.flags.agg == 1 && fart.flags.ba_req == 1" 2
check "repeated MPDU in an aggregate"   $A "fart.flags.agg == 1 && fart.flags.retry == 1" 1
check "BLOCK_ACK, nothing missing"      $A "fart.type == 9 && fart.ba.held_count == 0" 1
check "BLOCK_ACK with a gap"            $A "fart.type == 9 && fart.ba.held_count > 0 && fart.ba.missing && fart.ba.held" 1
check "BLOCK_ACK: BER byte not known"   $A "fart.type == 9 && fart.ba.ber != 255" 0 0
check "first MSDU alone, opens the window" $A "fart.type == 0 && fart.flags.agg == 0" 2
check "BLOCK_ACK_REQ after a lost BLOCK_ACK" $A "fart.type == 10" 1
# (only the first MSDU of each station and its copies have an ACK)
check "no ACK for aggregated DATA"      $A "fart.type == 1" 2 4
check "no reserved type or flag"        $A "fart.reserved" 0 0
check "no malformed frame"              $A "_ws.malformed || fart.malformed || fart.ph.bad" 0 0
if grep -q "BLOCK_ACK 0x000[12] → 0x000[12] next [0-9]*, [0-9]* held, [0-9]* missing" /out/$A.txt &&
   grep -q "BLOCK_ACK_REQ 0x000[12] → 0x000[12] from [0-9]* NAV" /out/$A.txt &&
   grep -q "\[aggregate, last: BLOCK_ACK requested\]" /out/$A.txt; then
    echo "ok    Info: aggregate, BLOCK_ACK, BLOCK_ACK_REQ"
else
    echo "FAIL  Info: aggregate, BLOCK_ACK, BLOCK_ACK_REQ"; fail=1
fi
if grep -q "Flags: 0xc0 (AGG, BA_REQ)" /out/$A-V.txt; then
    echo "ok    collapsed Flags line names AGG and BA_REQ"
else
    echo "FAIL  collapsed Flags line names AGG and BA_REQ"; fail=1
fi
check "BLOCK_ACK (hand-made): bitmap"   malformed "fart.type == 9 && fart.ba.ssn == 100 && fart.ba.held == 102 && fart.ba.held == 103 && fart.ba.missing == 100 && fart.ba.missing == 101 && fart.ba.snr == 20 && !fart.malformed" 1 1
check "BLOCK_ACK_REQ (hand-made)"      malformed "fart.type == 10 && fart.bar.ssn == 100 && fart.bar.reserved == 0 && !fart.malformed" 1 1
check "BLOCK_ACK too short flagged"     malformed "fart.type == 9 && fart.malformed" 1 1
check "BEACON (hand-made): uplink flag" malformed "fart.uid == 0xa1000020 && fart.ap.uplink == 1 && fart.ap.closed == 1 && !fart.malformed" 1 1
check "ACCEPT (hand-made): two DNS servers" malformed "fart.uid == 0xa1000021 && fart.dns == 44.1.1.1 && fart.dns == 10.73.0.1 && !fart.malformed" 1 1
check "all broken records flagged"      malformed "fart.malformed || fart.ph.bad" 12 12
check "AUTH TLV not last flagged"       malformed "fart.uid == 0xa1000001 && fart.malformed && fart.auth.signature" 1 1
check "AUTH TLV wrong length flagged"   malformed "fart.uid == 0xa1000002 && fart.malformed && !fart.auth.alg" 1 1
check "AP_INFO too short flagged"       malformed "fart.uid == 0xa1000003 && fart.type == 5 && fart.malformed && !fart.ap.flags" 1 1
check "reserved frame type noted"       malformed "fart.reserved && fart.type == 11" 1 1
check "unknown version noted"           malformed "fart.bad_version" 1 1
# Key exchange TLVs and signature states, made by hand. The fingerprints
# are the test vectors of tests/crypto (fart_key_fingerprint()).
M=malformed
check "PUBKEY: fingerprint, test vector 1" $M "fart.uid == 0xa1000004 && fart.pubkey.fingerprint == \"VBGN-427J-6XZK-4V7T\" && !fart.pubkey.key_id_mismatch" 1 1
check "PUBKEY: fingerprint, test vector 2" $M "fart.uid == 0xa1000005 && fart.pubkey.fingerprint == \"VS26-JA5Z-FG63-MWDM\"" 1 1
check "PUBKEY not fitting the AUTH key id" $M "fart.pubkey.key_id_mismatch && (fart.uid == 0xa1000005 || fart.uid == 0xa100000b)" 2 2
check "station: verified"               $M "fart.uid == 0xa1000004 && fart.ph.auth == 1 && !_ws.expert" 1 1
check "station: bad signature, error"   $M "fart.ph.auth == 4 && fart.ph.auth.bad_signature && _ws.expert.severity == error" 1 1
check "station: denied key, warning"    $M "fart.ph.auth == 5 && fart.ph.auth.denied" 1 1
check "station: replay, error"          $M "fart.ph.auth == 6 && fart.ph.auth.replay" 1 1
check "KEY_REQUEST: two key ids, owner" $M "fart.uid == 0xa1000008 && fart.key_request.key_id == d7:5a:98:01:82:b1:0a:b7 && fart.key_request.key_id == 3d:40:17:c3:e8:43:89:5a && fart.key_request.owner == \"0x0002\"" 1 1
check "PUBKEY answers the KEY_REQUEST"  $M "fart.uid == 0xa100000b && fart.pubkey.requested_in" 1 1
check "KEY_REQUEST, bad length flagged" $M "fart.uid == 0xa1000009 && fart.malformed && !fart.key_request.key_id" 1 1
check "check state in a TX record flagged" $M "fart.uid == 0xa100000a && fart.ph.bad" 1 1
info "Info: bad signature"  "HELLO 0x0002, signed, BAD SIGNATURE, shows its key VS26-JA5Z-FG63-MWDM" $M
info "Info: replay"         "HELLO 0x0002, signed, replay" $M
info "Info: key request"    "HELLO 0x0002, signed, unknown key, asks for the key of 0x0002, 0x0002" $M
# FART-HC: after the dissector reconstructs the datagrams, the test checks
# the checksums of the IPv4 header and of the transport layers.
C=hc
check "HELLO: FART-HC capability bit"   $C "fart.type == 4 && fart.caps.hc == 1" 2 2
check "ACCEPT: IPv6 pool length"        $C "fart.type == 7 && fart.ipv6_pool_len == 48 && fart.ipv6_prefix == 64" 1 1
check "IPv4-HC ping rebuilt"            $C "fart.payload_type == 0x44 && icmp.type == 8 && ip.src == 10.73.0.1 && ip.dst == 10.73.0.2 && ip.ttl == 64 && ip.flags.df == 1" 1 1
check "IPv4-HC UDP limited broadcast"   $C "fart.payload_type == 0x44 && udp.dstport == 5000 && ip.dst == 255.255.255.255" 1 1
check "IPv4-HC routed source inline"    $C "fart.payload_type == 0x44 && udp && ip.src == 44.1.2.3" 1 1
check "IPv6-HC ping link-local"         $C "fart.payload_type == 0x46 && icmpv6.type == 128 && ipv6.src == fe80::ff:fe00:1 && ipv6.dst == fe80::ff:fe00:2 && ipv6.flow == 0x5a5a5" 1 1
check "IPv6-HC ping radio prefix"       $C "fart.payload_type == 0x46 && icmpv6.type == 128 && ipv6.src == fd00:73::ff:fe00:1" 1 1
check "IPv6-HC UDP all nodes"           $C "fart.payload_type == 0x46 && udp && ipv6.dst == ff02::1 && ipv6.hlim == 1" 1 1
check "IPv6-HC TCP with timestamps"     $C "fart.payload_type == 0x46 && tcp.options.timestamp.tsval && tcp.len == 100" 1 1
check "station without HELLO noted"     $C "fart.hc.unknown && fart.src == 0x0003 && !(udp.dstport == 5000)" 1 1
check "bad IPHC flagged"                $C "fart.hc.malformed" 1 1
check "header bytes saved shown"        $C "fart.hc.saved > 0" 8 8
DEC_OPTS="-o ip.check_checksum:TRUE -o udp.check_checksum:TRUE -o tcp.check_checksum:TRUE"
# (layer 1 of ip and udp is the capture on lo, layer 2 the rebuilt datagram)
check "rebuilt IPv4 header checksum"    $C "fart.payload_type == 0x44 && ip.checksum.status#2 == 1" 3 3
check "rebuilt transport checksum good" $C "udp.checksum.status#2 == 1 || tcp.checksum.status == 1 || icmp.checksum.status == 1 || icmpv6.checksum.status == 1" 7 7
check "no bad checksum"                 $C "ip.checksum.status#2 == 0 || udp.checksum.status#2 == 0 || tcp.checksum.status == 0 || icmp.checksum.status == 0 || icmpv6.checksum.status == 0" 0 0
DEC_OPTS=""
check "no other malformed frame"        $C "(_ws.malformed || fart.malformed || fart.ph.bad) && !fart.hc.malformed" 0 0
# Key exchange of two fartd. The fingerprints that the dissector computes
# must be the ones that fart-keygen printed.
K=keys
FPP=$(sed -n "s/^fingerprint: //p" $KD/P.keygen)
FPQ=$(sed -n "s/^fingerprint: //p" $KD/Q.keygen)
check "all records decoded as FART"     $K "udp.port == $PORT && !fart" 0 0
check "HELLO: policy require bit"       $K "fart.type == 4 && fart.caps.auth_req == 1" 2
check "no unknown capability bit"       $K "fart.caps.other != 0" 0 0
check "KEY_REQUEST of TESTP for TESTQ"  $K "fart.src == 0x0001 && fart.key_request.owner == \"0x0002 TESTQ\"" 1
check "KEY_REQUEST of TESTQ for TESTP"  $K "fart.src == 0x0002 && fart.key_request.owner == \"0x0001 TESTP\"" 1
check "PUBKEY of TESTP, its fingerprint" $K "fart.src == 0x0001 && fart.pubkey.fingerprint == \"$FPP\"" 1
check "PUBKEY of TESTQ, its fingerprint" $K "fart.src == 0x0002 && fart.pubkey.fingerprint == \"$FPQ\"" 1
check "PUBKEY answers a KEY_REQUEST"    $K "fart.pubkey.requested_in" 2
check "PUBKEY fits the AUTH key id"     $K "fart.pubkey.key_id_mismatch" 0 0
check "RX: unknown key"                 $K "fart.dir == 0 && fart.ph.auth == 2" 2
check "RX: key heard, not verified"     $K "fart.dir == 0 && fart.ph.auth == 3" 2
check "RX: verified"                    $K "fart.dir == 0 && fart.ph.auth == 1" 2
check "RX: denied key at TESTQ"         $K "fart.station == 0x0002 && fart.ph.auth == 5 && fart.ph.auth.denied" 1
check "no bad signature, no replay"     $K "fart.ph.auth == 4 || fart.ph.auth == 6" 0 0
check "TX records have no check state"  $K "fart.dir == 1 && fart.ph.auth != 0" 0 0
check "no malformed frame"              $K "_ws.malformed || fart.malformed || fart.ph.bad" 0 0
check "no lost monitor record"          $K "fart.ph.gap" 0 0
info "Info: verified"         "RX HELLO 0x0002 TESTQ.*, signed, verified" $K
info "Info: key not verified" "RX HELLO 0x000[12] TEST[PQ].*, signed, key not verified" $K
info "Info: denied"           "RX HELLO 0x0001 TESTP.*, signed, denied" $K
info "Info: asks for a key"   "HELLO 0x0001 TESTP.*, asks for the key of 0x0002 TESTQ" $K
info "Info: shows its key"    "HELLO 0x0002 TESTQ.*, shows its key $FPQ" $K
[ $fail -eq 0 ] && echo "PASS" || echo "FAILED"
exit $fail
'
