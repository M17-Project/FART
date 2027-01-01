#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# End-to-end test of fartd on the virtual medium, without TUN and without
# privileges: fart-channeld in real-time mode and three fartd processes
# that exchange real I/Q. The traffic generator of fartd (payload type
# FART_PT_TEST) makes the load; the checks read the counters with fartctl.
# Real time, because the script sends commands and reads counters at wall
# clock times: in free-run mode the medium runs many times faster than
# real time with the burst receivers, and the checks race with it.
#
#   run_e2e.sh BUILD_DIR basic|saturated|collision|cut|keys|ipclaim|hotspotsrc|hotspot|silent|leave|stopoff|roles|
#              netsel|runtime|stream|cfo|profile|active|respprof|rate|rategrant|
#              txbusy|busy|scan|rxsleep|burstlog|keychange|keysteal
set -u

BUILD=${1:?usage: run_e2e.sh BUILD_DIR SCENARIO}
SCEN=${2:?usage: run_e2e.sh BUILD_DIR SCENARIO}
CHANNELD=$BUILD/tools/channeld/fart-channeld
FARTD=$BUILD/src/daemon/fartd
FARTCTL=$BUILD/tools/fartctl/fartctl
KEYGEN=$BUILD/tools/keygen/fart-keygen
PROFILE=8          # qpsk-110k-r34, 100 kBd QPSK, rate 3/4, at 250 kS/s
# One MPDU per burst: the checks count one ACK per MSDU.
NOAGG="profile $PROFILE.agg_max_frames=1"
RATE=250000

for b in "$CHANNELD" "$FARTD" "$FARTCTL" "$KEYGEN"; do
    [ -x "$b" ] || { echo "FAIL: $b is missing" >&2; exit 1; }
done

DIR=$(mktemp -d "${TMPDIR:-/tmp}/fart-e2e.XXXXXX") || exit 1
PIDS=""
FAILS=0

cleanup() {
    for p in $PIDS; do kill "$p" 2>/dev/null; done
    wait 2>/dev/null
    if [ "$FAILS" -ne 0 ]; then
        for f in "$DIR"/*.log; do
            echo "---- $f (last lines)" >&2
            tail -n 15 "$f" >&2
        done
    fi
    rm -rf "$DIR"
}
trap cleanup EXIT
trap 'exit 1' INT TERM

# dump_counters: the counters of the stations that run, at the first
# failure, for its cause
dump_counters() {
    for c in "$DIR"/*.ctl; do
        [ -S "$c" ] || continue
        echo "---- $c (counters)" >&2
        "$FARTCTL" -s "$c" --raw all 2>/dev/null |
            grep -E '^(status\.time_s|assoc\.|auth\.|mac\.|test\.)' |
            tr '\n' ' ' | fold -w 200 >&2
        echo >&2
    done
}

fail() {
    echo "FAIL: $*" >&2
    [ "$FAILS" -eq 0 ] && dump_counters
    FAILS=$((FAILS + 1))
}

# val STATION KEY -> value of section.key
val() {
    "$FARTCTL" -s "$DIR/$1.ctl" --raw all 2>/dev/null |
        sed -n "s/^$2=//p" | head -n 1
}

# overlaps: how often two or more stations started to send at once on
# the medium (fart-channeld stats)
overlaps() {
    "$CHANNELD" ctl "$DIR/m.sock.ctl" stats 2>/dev/null |
        sed -n 's/.*, overlaps \([0-9]*\),.*/\1/p' | head -n 1
}

# check DESCRIPTION A OP B   (integers)
check() {
    if [ -z "$2" ] || [ -z "$4" ] || ! [ "$2" "$3" "$4" ]; then
        fail "$1: '$2' $3 '$4'"
    else
        echo "ok: $1 ($2 $3 $4)"
    fi
}

# wait_time STATION SECONDS: until the sample clock of the station is there
wait_time() {
    i=0
    while [ $i -lt 1200 ]; do
        t=$(val "$1" status.time_s)
        [ -n "$t" ] && [ "${t%.*}" -ge "$2" ] && return 0
        sleep 0.1
        i=$((i + 1))
    done
    fail "station $1 did not reach t = $2 s (last: '${t:-no answer}')"
    exit 1
}

# later STATION SECONDS: wait until at least SECONDS have passed on the
# sample clock of STATION. wait_time takes whole seconds, so the start
# is rounded up: with "time + N" from a clock at 12.9 s the wait would
# end at 15.0 s, 2.1 s instead of 3.
later() {
    t=$(val "$1" status.time_s)
    wait_time "$1" $(( ${t%.*} + 1 + $2 ))
}

# wait_val STATION KEY VALUE CLOCK SECONDS: until KEY of STATION has
# VALUE, or the sample clock of station CLOCK is at SECONDS. Station time:
# a slow host does not change it.
wait_val() {
    i=0
    while [ $i -lt 1200 ]; do
        [ "$(val "$1" "$2")" = "$3" ] && return 0
        t=$(val "$4" status.time_s)
        [ -n "$t" ] && [ "${t%.*}" -ge "$5" ] && return 0
        sleep 0.1
        i=$((i + 1))
    done
}

# now_s STATION: the sample clock of the station in whole seconds
now_s() {
    t=$(val "$1" status.time_s)
    echo "${t%.*}"
}

# wait_sent STATION PEER SECONDS: after "traffic off", until the queue of
# STATION is empty (PEER got every test MSDU) or the sample clock of
# STATION is at SECONDS. A saturated channel drains its queue in a time
# that depends on the start (discovery, first contention), so a check at a
# fixed time can come a few MSDUs early. Station time, not wall time: a
# slow host (sanitizers, a loaded CI runner) does not change it.
wait_sent() {
    i=0
    while [ $i -lt 1200 ]; do
        tx=$(val "$1" test.tx); rx=$(val "$2" test.rx)
        t=$(val "$1" status.time_s)
        [ -n "$tx" ] && [ "$tx" = "$rx" ] && return 0
        [ -n "$t" ] && [ "${t%.*}" -ge "$3" ] && return 0
        sleep 0.1
        i=$((i + 1))
    done
}

# station NAME ADDR [fartd options...]. The callsign is $CALL. Stations
# whose keys are in one known-keys file need a callsign each, because a
# callsign has one verified key.
CALL=N0CALL
station() {
    name=$1; addr=$2; shift 2
    nice -n 19 "$FARTD" -n "$name" -g "$CALL" -a "$addr" -s "$DIR/m.sock" \
        -p $PROFILE --no-tun -i "10.73.0.$addr/24" -C "$DIR/$name.ctl" \
        -S "$addr" -x 120 -o hello_interval_ms=2000 -o "$NOAGG" \
        -o auth.key="$DIR/$name.key" -o auth.known_keys="$DIR/$name.known_keys" "$@" \
        2>"$DIR/$name.log" &
    PIDS="$PIDS $!"
    eval "PID_$name=$!"
}

# medium [fart-channeld options...]: real time
medium() {
    nice -n 19 "$CHANNELD" -s "$DIR/m.sock" -r $RATE -m realtime -S 1 \
        -n -70 -i 0 -q "$@" 2>"$DIR/medium.log" &
    PIDS="$PIDS $!"
    i=0
    while [ ! -S "$DIR/m.sock" ] && [ $i -lt 100 ]; do
        sleep 0.05
        i=$((i + 1))
    done
    [ -S "$DIR/m.sock" ] || { fail "fart-channeld did not start"; exit 1; }
}

case "$SCEN" in
basic)
    # Clean channel. A -> B and C -> A; delivery, ACKs, discovery.
    medium
    echo 45000 > "$DIR/temp"
    station A 1 -T 2,10,100 -m '127.0.0.1:17917, 127.0.0.1:17918' \
        -o cpu_temp_path="$DIR/temp" -o max_cpu_temp_c=80
    station B 2
    station C 3 -T 1,1,1500
    wait_time A 12
    for s in A B C; do "$FARTCTL" -s "$DIR/$s.ctl" traffic off >/dev/null; done
    wait_time A 15
    tx=$(val A test.tx); rx=$(val B test.rx)
    # nice execs fartd, so $! is the process of fartd
    check "status.pid is the process of A" "$(val A status.pid)" -eq "$PID_A"
    check "A sent test MSDUs" "$tx" -ge 100
    check "B got all MSDUs of A" "$rx" -eq "$tx"
    check "B lost none" "$(val B test.rx_lost)" -eq 0
    check "B got every payload byte right" "$(val B test.rx_corrupt)" -eq 0
    check "A got every payload byte of C right" "$(val A test.rx_corrupt)" -eq 0
    check "A got the 1500 byte MSDUs of C" "$(val A test.rx)" -ge 10
    check "A got them all in bytes" "$(val A test.rx_bytes)" -eq "$(val C test.tx_bytes)"
    check "A received ACK frames" "$(val A mac.rx_ack)" -ge "$tx"
    # The sender counts what was acknowledged, the receiver what it got.
    check "A counts its MSDUs as delivered" "$(val A mac.msdu_delivered)" -eq "$tx"
    check "A delivered bytes = B received bytes" \
        "$(val A mac.msdu_bytes_delivered)" -eq "$(val B mac.msdu_bytes_received)"
    check "A delivered bytes = its test bytes" \
        "$(val A mac.msdu_bytes_delivered)" -eq "$(val A test.tx_bytes)"
    check "B received the MSDUs of A" "$(val B mac.msdu_received)" -eq "$tx"
    # Monitor with two destinations: every record goes to both.
    check "A has two monitor destinations" "$(val A monitor.destinations)" -eq 2
    mon=$(( $(val A monitor.sent) + $(val A monitor.dropped) ))
    check "A made monitor records for both" "$mon" -ge $((2 * tx))
    check "the monitor records come in pairs" $((mon % 2)) -eq 0
    check "A had no failed MSDU" "$(val A mac.tx_fail)" -eq 0
    check "B PHY decoded frames" "$(val B phy.crc_ok)" -ge "$tx"
    # Two stations can start in the same slot. A collision of DATA costs
    # a retry, but two HELLO frames (broadcast, never repeated) that
    # collide leave a CRC error without one. The medium counts every
    # moment two or more stations started to send at once. Any other CRC
    # error in this clean channel is a fault.
    retries=$(( $(val A mac.tx_retry) + $(val C mac.tx_retry) ))
    ov=$(overlaps)
    check "the medium counts the overlaps" "$ov" -ge 0
    check "B PHY CRC errors only from collisions" "$(val B phy.crc_fail)" -le $((retries + ${ov:-0}))
    check "A knows two neighbours" "$(val A status.neighbours)" -eq 2
    # Signed by default: each station made its key at the start, logged
    # its fingerprint and signs its HELLO frames, which the others pass
    # as not verified.
    for s in A B C; do
        [ -f "$DIR/$s.key" ] && [ -f "$DIR/$s.key.pub" ] ||
            fail "$s made no station key"
        fp=$(val $s auth.fp)
        grep -q "station key $DIR/$s.key made now, fingerprint $fp" "$DIR/$s.log" ||
            fail "$s did not log the fingerprint of its new key"
    done
    check "A signs" "$(val A auth.sign)" -eq 1
    check "A checks the keys it knows" "$(val A auth.mode)" = verify-if-known
    check "A dropped no frame of a station it does not know" "$(val A auth.auth_drop)" -eq 0
    check "A heard signed frames" "$(val A auth.auth_unknown_key)" -ge 1
    "$FARTCTL" -s "$DIR/A.ctl" --raw neighbours | grep -q 'addr=0x0002 callsign=N0CALL ipv4=10.73.0.2/24' ||
        fail "A did not learn the IPv4 address of B from its HELLO"
    "$FARTCTL" -s "$DIR/A.ctl" --raw net | grep -q 'peer ipv4=10.73.0.3 addr=0x0003 source=hello' ||
        fail "A has no IPv4 map entry for C"
    "$FARTCTL" -s "$DIR/A.ctl" --json status | grep -q '"address":"0x0001"' ||
        fail "fartctl --json status"
    # a wrong argument names the forms of the command, an unknown word
    # is refused, and the help needs no daemon
    "$FARTCTL" -s "$DIR/A.ctl" tx sideways 2>&1 | grep -q 'error: usage: tx; tx on | off' ||
        fail "fartctl: no usage for a wrong argument"
    "$FARTCTL" -s "$DIR/A.ctl" bogus 2>&1 | grep -q "unknown command 'bogus'" ||
        fail "fartctl: an unknown command is not refused"
    "$FARTCTL" -s /nonexistent help | grep -q '^  txpower N | next ' ||
        fail "fartctl help has no line for txpower"
    "$FARTCTL" -s /nonexistent help status | grep -q '^  tx_inhibit_reason$' ||
        fail "fartctl help status does not describe the fields"
    # Round trip without IP: B sends each MSDU back (like ping, 84 bytes).
    # Request 7.5 ms + ACK 3 ms and DIFS 10 ms + backoff + reply 7.5 ms.
    # 20 requests at 4 per second take 4.75 s plus the last round trip,
    # counted from the command: the checks above take their own time, so
    # a fixed end at 21 s came too early on a busy host.
    "$FARTCTL" -s "$DIR/A.ctl" traffic 2,4,84,20,echo >/dev/null
    later A 7
    check "all echo MSDUs came back" "$(val A test.echo_rx)" -eq 20
    check "the echo payloads came back unchanged" "$(val A test.rx_corrupt)" -eq 0
    rmin=$(val A test.rtt_min_ms); ravg=$(val A test.rtt_avg_ms)
    check "round-trip time is not shorter than the airtime" "${rmin%.*}" -ge 20
    check "mean round-trip time" "${ravg%.*}" -le 110
    # LEAVE: C stops, A drops it from the neighbour table and the map.
    "$FARTCTL" -s "$DIR/C.ctl" quit >/dev/null
    later A 2
    check "A dropped C after its LEAVE" "$(val A status.neighbours)" -eq 1
    # CPU temperature above the limit: TX inhibit, back 5 C below it.
    check "A reads the CPU temperature" "$(val A status.cpu_temp_c)" = 45.0
    check "A is not inhibited" "$(val A status.tx_inhibit_reason)" = none
    echo 81500 > "$DIR/temp"
    later A 3
    check "A is inhibited when hot" "$(val A status.tx_inhibit_reason)" = temp
    check "A reports TX off" "$(val A status.tx_enable)" -eq 0
    echo 77000 > "$DIR/temp"
    later A 3
    check "A stays inhibited inside the hysteresis" \
        "$(val A status.tx_inhibit_reason)" = temp
    echo 74900 > "$DIR/temp"
    later A 3
    check "A transmits again when cool" "$(val A status.tx_inhibit_reason)" = none
    check "A counted one temperature inhibit" "$(val A safety.temp_inhibits)" -eq 1
    ;;
saturated)
    # Traffic without a rate and aggregates larger than the queue
    # ([mac] queue_limit): the generator fills the queue and goes on.
    medium
    station A 1 -T 2,0,400 -o queue_limit=8 \
        -o "profile $PROFILE.agg_max_frames=16"
    station B 2
    wait_time A 8
    check "B got MSDUs" "$(val B test.rx)" -ge 50
    check "the queue refused none" "$(val A test.tx_refused)" -eq 0
    ;;
collision)
    # Hidden terminal: A and C do not hear each other and both send
    # saturated traffic to B. Their bursts collide at B, and the check is
    # that the retransmissions still deliver the frames.
    # The share of A and C depends on who wins the first collisions, and
    # so on the time at which each one joins: C 0.1 s after A gets more
    # than A, C at once gets 11 MSDUs to 181. A loaded host makes these
    # times random. The medium starts its clock when all three are there
    # (-w 3), so each run is the same run in station time.
    medium -L 'A <-> C gain_db=none' -w 3
    station A 1 -T 2,0,400
    station B 2
    station C 3 -T 2,0,400
    wait_time B 14
    ra=$(val A mac.tx_retry); rc=$(val C mac.tx_retry)
    check "collisions made retries" "$((ra + rc))" -ge 5
    check "A saw ACK timeouts" "$(val A mac.ack_timeout)" -ge 1
    check "C saw ACK timeouts" "$(val C mac.ack_timeout)" -ge 1
    check "B still got MSDUs" "$(val B test.rx)" -ge 50
    da=$(val A mac.msdu_sent); dc=$(val C mac.msdu_sent)
    check "A delivered MSDUs" "$da" -ge 10
    check "C delivered MSDUs" "$dc" -ge 10
    check "no duplicate reached the user" "$(val B test.rx_reorder)" -eq 0
    ;;
cut)
    # Link cut through the control socket of the medium, then recovery.
    medium
    station A 1 -T 2,10,200
    station B 2
    station C 3
    wait_time A 4
    before=$(val B test.rx)
    check "traffic before the cut" "$before" -ge 20
    "$CHANNELD" ctl "$DIR/m.sock.ctl" link 'A <-> B' gain_db=none for_ms=5000 >/dev/null ||
        fail "fart-channeld ctl link"
    wait_time A 6
    mid1=$(val B test.rx)
    wait_time A 8
    mid2=$(val B test.rx)
    check "nothing arrives during the cut" "$mid2" -eq "$mid1"
    check "A saw ACK timeouts" "$(val A mac.ack_timeout)" -ge 8
    check "A gave up at least one MSDU" "$(val A mac.tx_fail)" -ge 1
    wait_time A 11
    r1=$(val B test.rx)
    wait_time A 15
    r2=$(val B test.rx)
    check "traffic after the cut" "$((r2 - r1))" -ge 30
    ;;
stream)
    # Profile 1 with phy_stream (experimental): A makes its bursts in
    # parts, B has the default (off). Both directions, short frames and
    # long ones.
    PROFILE=1
    RATE=62500
    NOAGG="profile 1.agg_max_frames=1"
    medium
    # The two flows fill the channel of profile 1. Traffic classes and
    # with them CoDel are off, so that the test of the bursts in parts
    # can count every MSDU.
    station A 1 -T 2,3,200 -o "profile 1.phy_stream=yes" -o qos=no
    station B 2 -T 1,1,1000 -o qos=no
    wait_time A 12
    for s in A B; do "$FARTCTL" -s "$DIR/$s.ctl" traffic off >/dev/null; done
    wait_time A 16
    # The channel is saturated: A drains its queue about 4 s after the
    # end of the traffic, sometimes later.
    wait_sent A B 40
    check "A sends its bursts in parts" "$(val A phy.stream)" -eq 1
    check "B sends whole bursts" "$(val B phy.stream)" -eq 0
    tx=$(val A test.tx)
    check "A sent test MSDUs" "$tx" -ge 20
    check "B got all MSDUs of A" "$(val B test.rx)" -eq "$tx"
    check "A got the 1000 byte MSDUs of B" "$(val A test.rx)" -ge 5
    check "A got them all in bytes" "$(val A test.rx_bytes)" -eq "$(val B test.tx_bytes)"
    check "A had no failed MSDU" "$(val A mac.tx_fail)" -eq 0
    check "B had no failed MSDU" "$(val B mac.tx_fail)" -eq 0
    retries=$(( $(val A mac.tx_retry) + $(val B mac.tx_retry) ))
    crc=$(( $(val A phy.crc_fail) + $(val B phy.crc_fail) ))
    check "CRC errors only from collisions" "$crc" -le "$retries"
    ;;
keys)
    # Two peers that require known keys start without any known key.
    # Each hears the key of the other and stores it as "heard". The
    # operators confirm the keys (fartctl trust), one by fingerprint and
    # one by callsign, and then the link works. A denied key ends it.
    for k in P Q; do
        "$KEYGEN" -c TEST$k -o "$DIR/$k.key" >/dev/null 2>"$DIR/$k.keygen" ||
            { fail "fart-keygen"; exit 1; }
    done
    FPQ=$(sed -n 's/^fingerprint: //p' "$DIR/Q.keygen")
    medium
    peer() {
        station "$1" "$2" -g "TEST$1" -o auth.mode=require \
            -o auth.key="$DIR/$1.key" -o auth.known_keys="$DIR/$1.keys" \
            -o auth.state_file="$DIR/$1.state"
    }
    peer P 1
    PID_P=$!
    peer Q 2
    wait_val P auth.keys_heard 1 P 20
    wait_val Q auth.keys_heard 1 P 20
    T0=$(now_s P)
    check "P heard one key" "$(val P auth.keys_heard)" -eq 1
    check "Q heard one key" "$(val Q auth.keys_heard)" -eq 1
    check "P verified nobody" "$(val P auth.keys_verified)" -eq 0
    check "P has no neighbour" "$(val P status.neighbours)" -eq 0
    check "P shows its fingerprint" "$(val Q auth.fp)" = "$FPQ"
    grep -q "^TESTQ $(cut -d' ' -f2 "$DIR/Q.key.pub") heard since=20" "$DIR/P.keys" ||
        fail "the heard key of Q is not in the file of P"
    "$FARTCTL" -s "$DIR/P.ctl" --raw keys |
        grep -q "^key callsign=TESTQ fp=$FPQ state=heard .* present=1 " ||
        fail "P does not list the key of Q as heard"
    "$FARTCTL" -s "$DIR/P.ctl" --raw keys |
        grep -q "^stranger addr=0x0002 callsign=TESTQ why=unknown-key fp=$FPQ " ||
        fail "P does not list Q as a stranger"
    # no link: DATA of Q is dropped
    "$FARTCTL" -s "$DIR/Q.ctl" traffic 1,4,84,4 >/dev/null
    wait_time P $((T0 + 4))
    check "P took no DATA of Q" "$(val P test.rx)" -eq 0
    check "P dropped DATA of Q" "$(val P mac.rx_not_partner)" -ge 4
    # a wrong fingerprint is no key
    "$FARTCTL" -s "$DIR/P.ctl" trust 0000-0000-0000-0000 >/dev/null 2>&1 &&
        fail "trust took a fingerprint that no key has"
    # the operators confirm
    "$FARTCTL" -s "$DIR/P.ctl" trust "$FPQ" >/dev/null || fail "trust by fingerprint"
    "$FARTCTL" -s "$DIR/Q.ctl" trust testp >/dev/null || fail "trust by callsign"
    # The station that confirms asks for the key once more, and the HELLO
    # that answers is verified: no wait for the next periodic HELLO (2 s
    # here, 10 s on the air).
    wait_val P status.neighbours 1 P $((T0 + 14))
    wait_val Q status.neighbours 1 P $((T0 + 14))
    T1=$(now_s P)
    check "the link is there soon after the second trust" "$T1" -le $((T0 + 7))
    check "P verified one key" "$(val P auth.keys_verified)" -eq 1
    check "P has no stranger" "$(val P auth.strangers)" -eq 0
    "$FARTCTL" -s "$DIR/P.ctl" --raw neighbours |
        grep -q "addr=0x0002 callsign=TESTQ .*auth=verified .*fp=$FPQ key_state=verified auth_req=1 " ||
        fail "P does not list Q as a verified neighbour"
    # a neighbour row has more than 16 columns: the last ones are the key
    "$FARTCTL" -s "$DIR/P.ctl" --json neighbours | grep -q '"key_state":"verified"' ||
        fail "fartctl --json lost the key columns of a neighbour"
    grep -q "^TESTQ $(cut -d' ' -f2 "$DIR/Q.key.pub") since=20" "$DIR/P.keys" ||
        fail "the confirmed key of Q is not in the file of P"
    "$FARTCTL" -s "$DIR/P.ctl" traffic 2,4,84,8,echo >/dev/null
    wait_time P $((T1 + 4))
    check "the echo MSDUs of P came back" "$(val P test.echo_rx)" -eq 8
    # P starts again: its replay state is in the file, Q still takes it.
    # fartd removes its control socket first and writes the state on the
    # way out, so the end of the process tells that the file is complete.
    "$FARTCTL" -s "$DIR/P.ctl" quit >/dev/null
    wait "$PID_P"
    grep -q '^self [0-9]' "$DIR/P.state" || fail "P wrote no replay state"
    grep -qE '^[0-9a-f]{16} [0-9]' "$DIR/P.state" || fail "no counter of Q in the state of P"
    mv "$DIR/P.log" "$DIR/P1.log"
    peer P 1
    wait_val P status.neighbours 1 Q $(( $(now_s Q) + 12 ))
    check "P has Q again after its restart" "$(val P status.neighbours)" -eq 1
    grep -q 'replay state: own counter above' "$DIR/P.log" || fail "P did not load the replay state"
    check "Q saw no replay" "$(val Q auth.auth_replay)" -eq 0
    check "no bad signature" "$(($(val P auth.auth_bad_sig) + $(val Q auth.auth_bad_sig)))" -eq 0
    # Q denies P: the link ends at once
    "$FARTCTL" -s "$DIR/Q.ctl" deny TESTP >/dev/null || fail "deny"
    check "Q has no neighbour right after the deny" "$(val Q status.neighbours)" -eq 0
    T2=$(now_s Q); R0=$(val Q test.rx)
    "$FARTCTL" -s "$DIR/P.ctl" traffic 2,4,84,4 >/dev/null
    wait_time Q $((T2 + 5))
    check "Q takes no DATA of the denied key" "$(val Q test.rx)" -eq "$R0"
    "$FARTCTL" -s "$DIR/Q.ctl" --raw keys | grep -q "^key callsign=TESTP .* state=denied " ||
        fail "Q does not list the key of P as denied"
    # P is a stranger of Q from its first HELLO after the deny. The HELLO
    # is due 1.5 to 2.5 s after the one before, but it waits for the end
    # of the MSDU in service, and each MSDU that Q does not acknowledge
    # takes 8 attempts, about 1 to 2 s. So the HELLO can come 4.5 s after
    # the deny, and the window above (T2 in whole seconds) can be 4 s.
    wait_val Q auth.strangers 1 Q $((T2 + 10))
    "$FARTCTL" -s "$DIR/Q.ctl" --raw keys | grep -q "^stranger addr=0x0001 callsign=TESTP why=denied " ||
        fail "Q does not list P as a denied stranger"
    "$FARTCTL" -s "$DIR/Q.ctl" forget TESTP >/dev/null || fail "forget"
    check "Q has no key left" "$(val Q auth.known_keys)" -eq 0
    ;;
ipclaim)
    # The IPv4 address of a verified station (src/daemon/ipbind.h). O
    # has the key of V in the default mode verify-if-known. S signs
    # with a key that nobody knows and announces the address of V. O
    # keeps the map entry of V and counts the claim. V knows no key, so
    # it takes O as a station without a key, as before. Then the
    # stations send UDP datagrams through the IP adapter (traffic with
    # udp): O gives those of V to the kernel and drops those that S
    # sends with the address of V. Without a TUN interface a datagram
    # for the kernel is counted in net.drop_no_tun. At the end a fourth
    # station of another subnet takes the place of V and S.
    for k in O V; do
        "$KEYGEN" -c N0CALL-$k -o "$DIR/$k.key" >/dev/null 2>&1 ||
            { fail "fart-keygen"; exit 1; }
    done
    cp "$DIR/V.key.pub" "$DIR/O.known_keys"
    medium
    CALL=N0CALL-O
    station O 1 -o net.hc=on
    CALL=N0CALL-V
    station V 2 -o net.hc=on
    wait_val O status.neighbours 1 O 12
    "$FARTCTL" -s "$DIR/O.ctl" --raw neighbours |
        grep -q "addr=0x0002 callsign=N0CALL-V .*auth=verified " ||
        fail "O does not list V as verified"
    "$FARTCTL" -s "$DIR/O.ctl" --raw net | grep -q '^peer ipv4=10.73.0.2 addr=0x0002 ' ||
        fail "O has no IPv4 map entry for V"
    CALL=N0CALL-S
    station S 3 -o net.ipv4=10.73.0.2/24 -o net.hc=off
    wait_val O status.neighbours 2 O $(( $(now_s O) + 12 ))
    T0=$(now_s O)
    wait_time O $((T0 + 5)) # two more HELLO of S
    check "O has S as a neighbour" "$(val O status.neighbours)" -eq 2
    check "O refused the claims of S" "$(val O net.claim_refused)" -ge 1
    "$FARTCTL" -s "$DIR/O.ctl" --raw net | grep -q '^peer ipv4=10.73.0.2 addr=0x0002 ' ||
        fail "the address of V is not with V any more"
    "$FARTCTL" -s "$DIR/O.ctl" --raw net | grep -q '^peer .*addr=0x0003 ' &&
        fail "O has a map entry for S"
    grep -q 'neighbour 0x0003 claims 10.73.0.2, it belongs to the verified station 0x0002: refused' "$DIR/O.log" ||
        fail "O did not log the refused claim"
    check "no frame broke a pin" "$(val O auth.auth_pin_addr)" -eq 0
    # open operation at V: O has no key that V knows, and V has its entry
    "$FARTCTL" -s "$DIR/V.ctl" --raw net | grep -q '^peer ipv4=10.73.0.1 addr=0x0001 ' ||
        fail "V has no IPv4 map entry for O"
    check "V refused no claim" "$(val V net.claim_refused)" -eq 0
    grep -q 'neighbour 0x0003 announces our IPv4 address' "$DIR/V.log" ||
        fail "V did not log that S announces its address"
    # Datagrams of V for O, with FART-HC: O rebuilds them and they pass
    # the check of the source address.
    "$FARTCTL" -s "$DIR/V.ctl" traffic 1,4,84,8,udp >/dev/null
    wait_val O net.drop_no_tun 8 O $((T0 + 12))
    check "V sent its datagrams compressed" "$(val V net.hc_tx)" -eq 8
    check "O rebuilt the datagrams of V" "$(val O net.hc_rx)" -eq 8
    check "O took the datagrams of V" "$(val O net.drop_no_tun)" -eq 8
    check "O dropped none of them" "$(val O net.drop_src)" -eq 0
    # Datagrams of S for O with the source address of V: dropped.
    T1=$(now_s O)
    "$FARTCTL" -s "$DIR/S.ctl" traffic 1,4,84,8,udp >/dev/null
    wait_val O net.drop_src 8 O $((T1 + 8))
    check "S sent its datagrams" "$(val S test.tx)" -eq 8
    check "O dropped the datagrams of S" "$(val O net.drop_src)" -eq 8
    check "O gave none of them to the kernel" "$(val O net.drop_no_tun)" -eq 8
    grep -q 'datagram from 0x0003 with the source address 10.73.0.2' "$DIR/O.log" ||
        fail "O did not log the dropped datagram"
    # Without keys nothing is dropped: V takes the datagrams of O, which
    # it knows only by its HELLO.
    T2=$(now_s O)
    "$FARTCTL" -s "$DIR/O.ctl" traffic 2,4,84,8,udp >/dev/null
    wait_val V net.drop_no_tun 8 O $((T2 + 8))
    check "V took the datagrams of O" "$(val V net.drop_no_tun)" -eq 8
    check "V dropped no datagram" "$(val V net.drop_src)" -eq 0
    # A neighbour in another subnet. O makes no map entry for its
    # address, but it still takes its datagrams, also with FART-HC,
    # which leaves the source address out and rebuilds it from the
    # address of the HELLO. X reaches the subnet of O by a static entry.
    for s in V S; do "$FARTCTL" -s "$DIR/$s.ctl" quit >/dev/null; done
    CALL=N0CALL-X
    station X 4 -o net.ipv4=10.74.0.4/24 -o net.hc=on -o "net.peer=10.73.0.0/24 1"
    T3=$(now_s O)
    wait_val O net.claim_outside 3 O $((T3 + 12)) # after three HELLO of X
    check "O counts the claims of X" "$(val O net.claim_outside)" -ge 3
    "$FARTCTL" -s "$DIR/O.ctl" --raw net | grep -q '^peer .*addr=0x0004 ' &&
        fail "O has a map entry for the address of X"
    H0=$(val O net.hc_rx); N0=$(val O net.drop_no_tun)
    "$FARTCTL" -s "$DIR/X.ctl" traffic 1,4,84,8,udp >/dev/null
    wait_val O net.drop_no_tun $((N0 + 8)) O $(( $(now_s O) + 8 ))
    check "X sent its datagrams compressed" "$(val X net.hc_tx)" -eq 8
    check "O rebuilt the datagrams of X" "$(( $(val O net.hc_rx) - H0 ))" -eq 8
    check "O took the datagrams of X" "$(( $(val O net.drop_no_tun) - N0 ))" -eq 8
    check "O rebuilt every compressed datagram" "$(val O net.hc_err)" -eq 0
    check "O dropped only the datagrams of S" "$(val O net.drop_src)" -eq 8
    ;;
hotspotsrc)
    # The source addresses that an open hotspot takes from its clients
    # (src/daemon/ipbind.h). A has a lease. B asks for no IPv4 address
    # and keeps one of its own outside the subnet of the hotspot, as a
    # client that routes a network of its own, and a static entry
    # reaches the subnet of the hotspot. Both send UDP datagrams to the
    # hotspot through the IP adapter. H gives those of A to the kernel
    # (net.drop_no_tun without a TUN interface) and drops those of B.
    # A second hotspot H2 has the static entry for the network of B
    # that the manual names: it takes the datagrams of B, also after B
    # left and joined again.
    medium
    CALL=N0CALL-H
    station H 1 -o role=hotspot -o open=yes -o network_name=E2E-NET \
        -o ipv4_pool=10.73.0.10-10.73.0.20 -o dtn_ipn=7300-7399 \
        -o beacon_mode=periodic
    CALL=N0CALL-A
    station A 2 -o role=client -o net.ipv4=none
    client_b() {
        CALL=N0CALL-B
        station B 3 -o role=client -o net.ipv4=192.168.77.3/24 -o request=ipn \
            -o "net.peer=10.73.0.0/24 $1" -o "network=$2"
    }
    client_b 1 E2E-NET
    wait_val A assoc.state associated H 20
    wait_val B assoc.state associated H 20
    check "A is associated" "$(val A assoc.state)" = associated
    check "B is associated" "$(val B assoc.state)" = associated
    check "B has no lease" "$(val B assoc.ipv4)" = -
    T0=$(now_s H)
    wait_time H $((T0 + 3)) # the HELLO of the clients after the ACCEPT
    "$FARTCTL" -s "$DIR/A.ctl" traffic 1,4,84,8,udp >/dev/null
    wait_val H net.drop_no_tun 8 H $((T0 + 10))
    check "A sent its datagrams" "$(val A test.tx)" -eq 8
    check "H took the datagrams of A" "$(val H net.drop_no_tun)" -eq 8
    check "H dropped none of them" "$(val H net.drop_src)" -eq 0
    T1=$(now_s H)
    "$FARTCTL" -s "$DIR/B.ctl" traffic 1,4,84,8,udp >/dev/null
    wait_val H net.drop_src 8 H $((T1 + 8))
    check "B sent its datagrams" "$(val B test.tx)" -eq 8
    check "H dropped the datagrams of B" "$(val H net.drop_src)" -eq 8
    check "H gave none of them to the kernel" "$(val H net.drop_no_tun)" -eq 8
    grep -q 'datagram from 0x0003 with the source address 192.168.77.3' "$DIR/H.log" ||
        fail "H did not log the dropped datagram"
    # H2 with the static entry, and B joins it
    for s in A B H; do "$FARTCTL" -s "$DIR/$s.ctl" quit >/dev/null; done
    wait "$PID_B"
    mv "$DIR/B.log" "$DIR/B1.log"
    CALL=N0CALL-G
    station H2 5 -o role=hotspot -o open=yes -o network_name=E2E-NET2 \
        -o ipv4_pool=10.73.0.10-10.73.0.20 -o dtn_ipn=7300-7399 \
        -o beacon_mode=periodic -o "net.peer=192.168.77.0/24 3"
    client_b 5 E2E-NET2
    T2=$(now_s H2)
    wait_val B assoc.state associated H2 $((T2 + 20))
    check "B is associated with H2" "$(val B assoc.state)" = associated
    T2=$(now_s H2)
    wait_time H2 $((T2 + 3))
    "$FARTCTL" -s "$DIR/B.ctl" traffic 5,4,84,8,udp >/dev/null
    wait_val H2 net.drop_no_tun 8 H2 $((T2 + 10))
    check "H2 took the datagrams of B with the static entry" "$(val H2 net.drop_no_tun)" -eq 8
    check "H2 dropped none of them" "$(val H2 net.drop_src)" -eq 0
    # B leaves and joins again: the static entry is still there
    "$FARTCTL" -s "$DIR/B.ctl" quit >/dev/null
    wait "$PID_B"
    mv "$DIR/B.log" "$DIR/B2.log"
    T3=$(now_s H2)
    wait_val H2 assoc.clients 0 H2 $((T3 + 6))
    check "H2 has no client after the LEAVE" "$(val H2 assoc.clients)" -eq 0
    client_b 5 E2E-NET2
    wait_val B assoc.state associated H2 $((T3 + 30))
    check "B is associated again" "$(val B assoc.state)" = associated
    T4=$(now_s H2)
    wait_time H2 $((T4 + 3))
    "$FARTCTL" -s "$DIR/B.ctl" traffic 5,4,84,8,udp >/dev/null
    wait_val H2 net.drop_no_tun 16 H2 $((T4 + 10))
    check "H2 took the datagrams of B after its return" "$(val H2 net.drop_no_tun)" -eq 16
    check "H2 dropped none of them" "$(val H2 net.drop_src)" -eq 0
    ;;
hotspot)
    # Closed network with signed control frames. H is the hotspot, A is a
    # client with a known key, X is a client whose key the hotspot does
    # not have. No TUN: the checks read the association with fartctl.
    for k in H A X; do
        "$KEYGEN" -c N0CALL-$k -o "$DIR/$k.key" >/dev/null 2>&1 ||
            { fail "fart-keygen"; exit 1; }
    done
    { sed 's/$/ hotspot/' "$DIR/H.key.pub"; cat "$DIR/A.key.pub"; } >"$DIR/known_keys"
    { sed 's/$/ hotspot/' "$DIR/H.key.pub"; cat "$DIR/X.key.pub"; } >"$DIR/known_keys.x"
    # each station has its own file: fartd adds the keys it hears
    cp "$DIR/known_keys" "$DIR/known_keys.a"
    AUTH="-o auth.mode=require -o auth.known_keys=$DIR/known_keys"
    medium
    # The periodic BEACON here; the scenario "silent" tests the silent
    # hotspot.
    CALL=N0CALL-H
    station H 1 -o role=hotspot -o auth.key="$DIR/H.key" $AUTH \
        -o network_name=E2E-NET -o ipv4_pool=10.73.0.10-10.73.0.20 \
        -o dtn_ipn=7300-7399 -o dtn_domain=e2e.test \
        -o ipv6_pool=fd00:73::/48 -o lease_time_s=12 -o beacon_mode=periodic
    CALL=N0CALL-A
    station A 2 -o role=client -o net.ipv4=none -o auth.key="$DIR/A.key" \
        -o auth.mode=require -o auth.known_keys="$DIR/known_keys.a" \
        -o request=ipv4,ipv6,ipn,dtn
    CALL=N0CALL-X
    station X 3 -o role=client -o net.ipv4=none -o auth.key="$DIR/X.key" \
        -o auth.mode=require -o auth.known_keys="$DIR/known_keys.x"
    # A and X answer the same BEACON. When their JOIN frames collide, the
    # second JOIN goes 3 s + 0.5 to 1.5 s later: a check at a fixed time
    # came too early on a loaded host. Wait for the states instead, then
    # count the rest of the scenario from that time T0.
    wait_time H 6
    wait_val A assoc.state associated H 20
    wait_val X assoc.state rejected H 20
    T0=$(now_s H)
    check "A is associated" "$(val A assoc.state)" = associated
    check "A trusts the hotspot" "$(val A assoc.hotspot_auth)" = verified
    check "A got the first IPv4 address of the pool" "$(val A assoc.ipv4)" = 10.73.0.10/24
    check "the interface address of A follows" "$(val A status.ipv4)" = 10.73.0.10/24
    check "A got the gateway" "$(val A assoc.gateway)" = 10.73.0.1
    check "A got an IPv6 prefix" "$(val A assoc.ipv6)" = fd00:73:0:1::/64
    check "A got a DTN node number" "$(val A assoc.dtn_ipn)" = ipn:7300.0
    check "A got a DTN name" "$(val A assoc.dtn_eid)" = dtn://n0call-a.e2e.test/
    check "A sees the network name" "$(val A assoc.network_name)" = E2E-NET
    check "X is rejected" "$(val X assoc.state)" = rejected
    check "X: the reason is its key" "$(val X assoc.reject_reason)" = unknown-key
    check "X has no address" "$(val X assoc.ipv4)" = -
    check "the hotspot has one client" "$(val H assoc.clients)" -eq 1
    # one REJECT, or two if X lost the first and asked again
    check "the hotspot sent a REJECT" "$(val H mac.tx_reject)" -ge 1
    check "the hotspot verified signatures" "$(val H auth.auth_ok)" -ge 2
    check "the hotspot saw the unknown key" "$(val H auth.auth_unknown_key)" -ge 1
    "$FARTCTL" -s "$DIR/H.ctl" --raw assoc |
        grep -q 'client addr=0x0002 callsign=N0CALL-A auth=verified .* active=1 .* ipv4=10.73.0.10/24 ipv6=fd00:73:0:1::/64 dtn_ipn=ipn:7300.0 dtn_eid=dtn://n0call-a.e2e.test/' ||
        fail "client row of the hotspot"
    "$FARTCTL" -s "$DIR/H.ctl" --raw net | grep -q 'peer ipv4=10.73.0.10 addr=0x0002' ||
        fail "the hotspot has no IPv4 map entry for its client"
    "$FARTCTL" -s "$DIR/A.ctl" --raw neighbours | grep -q 'addr=0x0001 .*auth=verified .*key_state=verified .*role=hotspot partner=1' ||
        fail "A does not list the hotspot as a verified partner"
    # DATA: the client talks to the hotspot (echo). The outsider is not a
    # client, so its MAC refuses its MSDUs for the hotspot.
    "$FARTCTL" -s "$DIR/A.ctl" traffic 1,4,84,12,echo >/dev/null
    "$FARTCTL" -s "$DIR/X.ctl" traffic 1,4,84,12 >/dev/null
    wait_time H $((T0 + 6))
    check "the echo MSDUs of A came back" "$(val A test.echo_rx)" -eq 12
    check "the hotspot took only the MSDUs of A" "$(val H test.rx)" -eq 12
    check "X refused its MSDUs for the hotspot" "$(val X mac.tx_not_partner)" -ge 12
    check "X sent no DATA" "$(val X mac.tx_data)" -eq 0
    check "the hotspot dropped no DATA" "$(val H mac.rx_not_partner)" -eq 0
    # The lease is 12 s: A has renewed it by now and kept its address.
    # A renewal starts at half of the lease and waits join_timeout_ms
    # (3 s) plus 0.5 to 1.5 s before it asks again, so one lost ACCEPT
    # does not end the lease within 10 s.
    wait_time H $((T0 + 10))
    check "A renewed the lease" "$(val A mac.tx_join)" -ge 2
    check "A is still associated" "$(val A assoc.state)" = associated
    check "A kept its address" "$(val A assoc.ipv4)" = 10.73.0.10/24
    check "one association, no loss" "$(val A assoc.disassociated)" -eq 0
    check "no bad signature anywhere" "$(($(val H auth.auth_bad_sig) + $(val A auth.auth_bad_sig)))" -eq 0
    # The hotspot heard the key of X with its JOIN. Its operator confirms
    # it: X is in at its next JOIN, half a minute later at most.
    "$FARTCTL" -s "$DIR/H.ctl" --raw keys |
        grep -q '^stranger addr=0x0003 callsign=N0CALL-X why=unknown-key fp=[0-9A-Z-]* .*key_changed=0 .* joined=1 ' ||
        fail "the hotspot does not list X as a stranger that asked to join"
    check "the hotspot heard the key of X" "$(val H auth.keys_heard)" -eq 1
    XID=$(cut -d" " -f2 "$DIR/X.key.pub" | cut -c1-16)
    "$FARTCTL" -s "$DIR/H.ctl" trust "$XID" >/dev/null || fail "trust by key id $XID"
    # A callsign has one verified key: a second key for the callsign of A
    # is refused until the operator removes the first one.
    "$KEYGEN" -c N0CALL-A -o "$DIR/Y.key" >/dev/null 2>&1 || fail "fart-keygen"
    "$FARTCTL" -s "$DIR/H.ctl" trust N0CALL-A "$(cut -d" " -f2 "$DIR/Y.key.pub")" >/dev/null 2>&1 &&
        fail "trust took a second key for a callsign that has a verified key"
    check "the hotspot has three verified keys" "$(val H auth.keys_verified)" -eq 3
    wait_val X assoc.state associated H $((T0 + 50))
    check "X is associated after the operator confirmed its key" "$(val X assoc.state)" = associated
    # A leaves: the hotspot ends the lease at once. X quits first, so that
    # the LEAVE of A (broadcasts without an ACK) meets no LEAVE of X.
    "$FARTCTL" -s "$DIR/X.ctl" quit >/dev/null
    i=0
    while [ $i -lt 50 ] && [ -n "$(val X status.time_s)" ]; do
        sleep 0.1
        i=$((i + 1))
    done
    T1=$(now_s H)
    "$FARTCTL" -s "$DIR/A.ctl" quit >/dev/null
    wait_val H assoc.clients 0 H $((T1 + 4))
    check "the hotspot has no client after the LEAVE" "$(val H assoc.clients)" -eq 0
    ;;
keychange)
    # A station with a new key. P and Q require known keys and have
    # verified each other. Q starts again with another key: P keeps it
    # out and shows it as a stranger with a changed key. trust refuses
    # the second key of the callsign, and replace CALLSIGN FINGERPRINT
    # verifies the new key and denies the old one in one step. Before
    # that Q runs for a moment with a third key, so that P has two heard
    # keys of TESTQ, and a replace that cannot write the file changes
    # nothing. The old key has the hotspot mark, and the new key keeps
    # it.
    for k in P Q; do
        "$KEYGEN" -c TEST$k -o "$DIR/$k.key" >/dev/null 2>"$DIR/$k.keygen" ||
            { fail "fart-keygen"; exit 1; }
    done
    FPOLD=$(sed -n 's/^fingerprint: //p' "$DIR/Q.keygen")
    OLDPUB=$(cut -d' ' -f2 "$DIR/Q.key.pub")
    sed 's/$/ hotspot/' "$DIR/Q.key.pub" >"$DIR/P.keys"
    cp "$DIR/P.key.pub" "$DIR/Q.keys"
    medium
    peer() {
        station "$1" "$2" -g "TEST$1" -o auth.mode=require \
            -o auth.key="$DIR/$1.key" -o auth.known_keys="$DIR/$1.keys"
    }
    peer P 1
    peer Q 2
    wait_val P status.neighbours 1 P 12
    check "P has Q as a neighbour" "$(val P status.neighbours)" -eq 1
    "$FARTCTL" -s "$DIR/Q.ctl" quit >/dev/null
    wait "$PID_Q"
    mv "$DIR/Q.log" "$DIR/Q1.log"
    # heard_keys PUB: wait until P has the key PUB of TESTQ as heard
    heard_key() {
        i=0
        while [ $i -lt 200 ] && ! grep -q "^TESTQ $1 heard" "$DIR/P.keys"; do
            sleep 0.1
            i=$((i + 1))
        done
        grep -q "^TESTQ $1 heard" "$DIR/P.keys"
    }
    rm -f "$DIR/Q.key" "$DIR/Q.key.pub"
    "$KEYGEN" -c TESTQ -o "$DIR/Q.key" >/dev/null 2>&1 ||
        { fail "fart-keygen for the third key"; exit 1; }
    PUB3=$(cut -d' ' -f2 "$DIR/Q.key.pub")
    peer Q 2
    heard_key "$PUB3" || fail "P did not store the third key of Q as heard"
    "$FARTCTL" -s "$DIR/Q.ctl" quit >/dev/null
    wait "$PID_Q"
    mv "$DIR/Q.log" "$DIR/Q3.log"
    rm -f "$DIR/Q.key" "$DIR/Q.key.pub"
    "$KEYGEN" -c TESTQ -o "$DIR/Q.key" >/dev/null 2>"$DIR/Q.keygen" ||
        { fail "fart-keygen for the new key"; exit 1; }
    FPNEW=$(sed -n 's/^fingerprint: //p' "$DIR/Q.keygen")
    NEWPUB=$(cut -d' ' -f2 "$DIR/Q.key.pub")
    [ -n "$FPNEW" ] && [ "$FPNEW" != "$FPOLD" ] || fail "Q has no new key"
    peer Q 2
    T0=$(now_s P)
    i=0
    while [ $i -lt 200 ] && ! "$FARTCTL" -s "$DIR/P.ctl" --raw keys |
            grep -q "^stranger addr=0x0002 callsign=TESTQ .*fp=$FPNEW .*key_changed=1 "; do
        sleep 0.1
        i=$((i + 1))
    done
    "$FARTCTL" -s "$DIR/P.ctl" --raw keys |
        grep -q "^stranger addr=0x0002 callsign=TESTQ .*fp=$FPNEW .*key_changed=1 " ||
        fail "P does not list Q as a stranger with a changed key"
    wait_val P status.neighbours 0 P $((T0 + 12))
    check "P keeps Q out" "$(val P status.neighbours)" -eq 0
    heard_key "$NEWPUB" || fail "the new key of Q is not in the file of P as heard"
    "$FARTCTL" -s "$DIR/P.ctl" trust "$FPNEW" >"$DIR/trust.out" 2>&1 &&
        fail "trust took a second key for the callsign"
    grep -q "fartctl replace TESTQ $FPNEW" "$DIR/trust.out" ||
        fail "the error of trust does not name the replace command"
    # what replace does not take: one word, a callsign in the place of
    # the key, the verified key, a key that nobody heard, and the new
    # key under another callsign
    no_replace() {
        "$FARTCTL" -s "$DIR/P.ctl" replace "$@" >/dev/null 2>&1 &&
            fail "replace took: $*"
    }
    no_replace TESTQ
    no_replace "$FPNEW"
    no_replace TESTQ TESTQ
    no_replace TESTQ "$FPOLD"
    no_replace TESTQ 0000-0000-0000-0000
    no_replace TESTX "$FPNEW"
    no_replace TESTQ "$FPNEW" peer
    no_replace TESTQ "$FPNEW" hotspot
    # two heard keys of TESTQ: the callsign alone names none of them
    "$FARTCTL" -s "$DIR/P.ctl" trust TESTQ >"$DIR/trust2.out" 2>&1 &&
        fail "trust by the callsign chose one of two heard keys"
    grep -q "give the fingerprint" "$DIR/trust2.out" ||
        fail "the error of trust does not ask for the fingerprint"
    # the file cannot be written: the temporary file is a directory
    mkdir "$DIR/P.keys.new.$PID_P"
    no_replace TESTQ "$FPNEW"
    rmdir "$DIR/P.keys.new.$PID_P"
    check "the old key is still the verified one" "$(val P auth.keys_verified)" -eq 1
    check "P has two heard keys" "$(val P auth.keys_heard)" -eq 2
    grep -q "^TESTQ $OLDPUB hotspot\$" "$DIR/P.keys" ||
        fail "the old key of Q is not the verified key in the file of P"
    grep -q "^TESTQ $NEWPUB heard" "$DIR/P.keys" ||
        fail "the new key of Q is not in the file of P as heard"
    "$FARTCTL" -s "$DIR/P.ctl" --raw replace testq "$FPNEW" >"$DIR/replace.out" 2>&1 ||
        fail "replace by the callsign and the new fingerprint"
    grep -q "^key callsign=TESTQ fp=$FPNEW state=verified hotspot=1 " "$DIR/replace.out" ||
        fail "the answer of replace does not list the new key as verified, hotspot"
    grep -q "^key callsign=TESTQ fp=$FPOLD state=denied " "$DIR/replace.out" ||
        fail "the answer of replace does not list the old key as denied"
    check "P has one verified key" "$(val P auth.keys_verified)" -eq 1
    check "P has one denied key" "$(val P auth.keys_denied)" -eq 1
    grep -q "^TESTQ $NEWPUB hotspot since=" "$DIR/P.keys" ||
        fail "the new key is not the verified key in the file, with the hotspot mark"
    grep -q "^TESTQ $PUB3 heard" "$DIR/P.keys" ||
        fail "the third key of Q is not heard any more"
    grep -q "^TESTQ $OLDPUB deny since=" "$DIR/P.keys" ||
        fail "the old key has no deny mark in the file"
    ls "$DIR"/P.keys.new.* >/dev/null 2>&1 && fail "replace left a temporary file"
    T1=$(now_s P)
    wait_val P status.neighbours 1 P $((T1 + 12))
    "$FARTCTL" -s "$DIR/P.ctl" --raw neighbours |
        grep -q "addr=0x0002 callsign=TESTQ .*auth=verified .*fp=$FPNEW key_state=verified " ||
        fail "P does not list Q as verified with the new key"
    grep -q 'key of TESTQ replaced by the operator' "$DIR/P.log" ||
        fail "P did not log the replaced key"
    # the old key does not come back with one command: it is denied
    no_replace TESTQ "$FPOLD"
    "$FARTCTL" -s "$DIR/P.ctl" trust "$FPOLD" >/dev/null 2>&1 &&
        fail "trust took the old key back"
    check "still one verified key" "$(val P auth.keys_verified)" -eq 1
    # nothing to replace: the callsign has one key, and it is verified
    "$FARTCTL" -s "$DIR/Q.ctl" replace TESTP "$(sed -n 's/^fingerprint: //p' "$DIR/P.keygen")" >/dev/null 2>&1 &&
        fail "replace took a key that is verified"
    ;;
keysteal)
    # A new key must not get the callsign of another station. P has the
    # verified keys of TESTQ and TESTM in the default mode
    # verify-if-known. The station M has a new key. It sends its first
    # frames with the callsign TESTQ, so P stores the key as heard for
    # TESTQ, and then it runs as TESTM. P shows it as TESTM with a
    # changed key. The operator compares the fingerprint with the
    # operator of TESTM, it is the same, and sends replace for TESTM.
    # fartd refuses, because it heard the key as TESTQ: with the
    # fingerprint alone the key would have taken the callsign TESTQ.
    for k in P Q M; do
        "$KEYGEN" -c TEST$k -o "$DIR/$k.key" >/dev/null 2>"$DIR/$k.keygen" ||
            { fail "fart-keygen"; exit 1; }
    done
    cat "$DIR/Q.key.pub" "$DIR/M.key.pub" >"$DIR/P.known_keys"
    QPUB=$(cut -d' ' -f2 "$DIR/Q.key.pub")
    MPUB=$(cut -d' ' -f2 "$DIR/M.key.pub")
    rm -f "$DIR/M.key" "$DIR/M.key.pub"
    "$KEYGEN" -c TESTM -o "$DIR/M.key" >/dev/null 2>"$DIR/M2.keygen" ||
        { fail "fart-keygen for the new key"; exit 1; }
    FPM2=$(sed -n 's/^fingerprint: //p' "$DIR/M2.keygen")
    M2PUB=$(cut -d' ' -f2 "$DIR/M.key.pub")
    medium
    CALL=TESTP
    station P 1
    CALL=TESTQ
    station Q 2
    wait_val P status.neighbours 1 P 12
    "$FARTCTL" -s "$DIR/P.ctl" --raw neighbours |
        grep -q "addr=0x0002 callsign=TESTQ .*auth=verified " ||
        fail "P does not list Q as verified"
    # the new key is heard once with the callsign TESTQ
    station M 3
    i=0
    while [ $i -lt 300 ] && ! grep -q "^TESTQ $M2PUB heard" "$DIR/P.known_keys"; do
        sleep 0.1
        i=$((i + 1))
    done
    grep -q "^TESTQ $M2PUB heard" "$DIR/P.known_keys" ||
        fail "P did not store the new key as heard for TESTQ"
    "$FARTCTL" -s "$DIR/M.ctl" quit >/dev/null
    wait "$PID_M"
    mv "$DIR/M.log" "$DIR/M1.log"
    # then the station runs with its own callsign
    CALL=TESTM
    station M 3
    i=0
    while [ $i -lt 300 ] && ! "$FARTCTL" -s "$DIR/P.ctl" --raw keys |
            grep -q "^stranger addr=0x0003 callsign=TESTM .*fp=$FPM2 .*key_changed=1 "; do
        sleep 0.1
        i=$((i + 1))
    done
    "$FARTCTL" -s "$DIR/P.ctl" --raw keys |
        grep -q "^stranger addr=0x0003 callsign=TESTM .*fp=$FPM2 .*key_changed=1 " ||
        fail "P does not show the station as TESTM with a changed key"
    "$FARTCTL" -s "$DIR/P.ctl" replace TESTM "$FPM2" >"$DIR/replace.out" 2>&1 &&
        fail "replace gave the key that was heard as TESTQ to TESTM"
    grep -q "was heard with the callsign TESTQ, not TESTM" "$DIR/replace.out" ||
        fail "the error of replace does not name the two callsigns"
    check "P has its two verified keys" "$(val P auth.keys_verified)" -eq 2
    grep -q "^TESTQ $QPUB\$" "$DIR/P.known_keys" ||
        fail "the key of TESTQ is not the verified key of TESTQ any more"
    grep -q "^TESTM $MPUB\$" "$DIR/P.known_keys" ||
        fail "the old key of TESTM is not its verified key any more"
    grep -q "^TESTQ $M2PUB heard" "$DIR/P.known_keys" ||
        fail "the refused replace changed the heard key"
    "$FARTCTL" -s "$DIR/P.ctl" --raw neighbours |
        grep -q "addr=0x0002 callsign=TESTQ .*auth=verified " ||
        fail "P lost Q as a verified neighbour"
    # The way for a key that was heard with a wrong callsign: forget it,
    # it is heard again with the callsign that the station sends now,
    # and then it can replace the old key of that callsign.
    "$FARTCTL" -s "$DIR/P.ctl" forget "$FPM2" >/dev/null || fail "forget"
    i=0
    while [ $i -lt 300 ] && ! grep -q "^TESTM $M2PUB heard" "$DIR/P.known_keys"; do
        sleep 0.1
        i=$((i + 1))
    done
    grep -q "^TESTM $M2PUB heard" "$DIR/P.known_keys" ||
        fail "P did not hear the key again as TESTM"
    "$FARTCTL" -s "$DIR/P.ctl" replace TESTQ "$FPM2" >/dev/null 2>&1 &&
        fail "replace gave the key of TESTM to TESTQ"
    "$FARTCTL" -s "$DIR/P.ctl" replace TESTM "$FPM2" >/dev/null ||
        fail "replace for TESTM after the key was heard as TESTM"
    grep -q "^TESTM $M2PUB since=" "$DIR/P.known_keys" ||
        fail "the new key is not the verified key of TESTM, without the hotspot mark of a key that had none"
    grep -q "^TESTM $MPUB deny since=" "$DIR/P.known_keys" ||
        fail "the old key of TESTM has no deny mark"
    grep -q "^TESTQ $QPUB\$" "$DIR/P.known_keys" ||
        fail "the key of TESTQ changed"
    check "P has two verified keys" "$(val P auth.keys_verified)" -eq 2
    T1=$(now_s P)
    wait_val P status.neighbours 2 P $((T1 + 12))
    "$FARTCTL" -s "$DIR/P.ctl" --raw neighbours |
        grep -q "addr=0x0003 callsign=TESTM .*auth=verified .*fp=$FPM2 key_state=verified " ||
        fail "P does not list M as verified with its new key"
    "$FARTCTL" -s "$DIR/P.ctl" --raw neighbours |
        grep -q "addr=0x0002 callsign=TESTQ .*auth=verified " ||
        fail "P lost Q as a verified neighbour"
    check "no frame of Q broke a pin" "$(val P auth.auth_pin_key)" -eq 0
    ;;
silent)
    # Silent hotspot. H sends nothing while nobody looks for it. A starts
    # with its transmitter off, so H hears nothing; then A switches it on,
    # probes, gets the answer BEACON, joins, sends DATA and leaves. H is
    # silent again after the LEAVE.
    for k in H A; do
        "$KEYGEN" -c N0CALL-$k -o "$DIR/$k.key" >/dev/null 2>&1 ||
            { fail "fart-keygen"; exit 1; }
    done
    { sed 's/$/ hotspot/' "$DIR/H.key.pub"; cat "$DIR/A.key.pub"; } >"$DIR/known_keys"
    # each station has its own file: fartd adds the keys it hears
    cp "$DIR/known_keys" "$DIR/known_keys.a"
    AUTH="-o auth.mode=require -o auth.known_keys=$DIR/known_keys"
    medium
    CALL=N0CALL-H
    station H 1 -o role=hotspot -o auth.key="$DIR/H.key" $AUTH \
        -o network_name=E2E-NET -o ipv4_pool=10.73.0.10-10.73.0.20 \
        -o lease_time_s=60
    CALL=N0CALL-A
    station A 2 -o role=client -o net.ipv4=none -o auth.key="$DIR/A.key" \
        -o auth.mode=require -o auth.known_keys="$DIR/known_keys.a" \
        -o tx_enable=0
    wait_time H 8
    check "the silent hotspot sent nothing" "$(val H mac.tx_mpdu)" -eq 0
    check "the hotspot is silent" "$(val H status.hotspot)" = silent
    check "the hotspot is in the mode silent" "$(val H wake.mode)" = silent
    check "A scans" "$(val A assoc.state)" = scan
    check "A probes" "$(val A status.probing)" = 1
    T0=$(now_s H)
    "$FARTCTL" -s "$DIR/A.ctl" tx on >/dev/null
    wait_val A assoc.state associated H $((T0 + 15))
    T1=$(now_s H)
    check "A is associated" "$(val A assoc.state)" = associated
    check "A got its address" "$(val A assoc.ipv4)" = 10.73.0.10/24
    check "A joined within 5 s of its first probe" "$((T1 - T0))" -le 5
    check "the hotspot heard a probe" "$(val H wake.probes_rx)" -ge 1
    check "the hotspot answered it" "$(val H wake.tx_beacon_reply)" -ge 1
    check "the hotspot is awake" "$(val H status.hotspot)" = awake
    check "one client is present" "$(val H status.hotspot_clients)" -eq 1
    check "A stopped probing" "$(val A status.probing)" = 0
    "$FARTCTL" -s "$DIR/A.ctl" traffic 1,4,84,12,echo >/dev/null
    wait_time H $((T1 + 6))
    check "the echo MSDUs of A came back" "$(val A test.echo_rx)" -eq 12
    check "the awake hotspot beacons" "$(val H wake.tx_beacon_periodic)" -ge 1
    "$FARTCTL" -s "$DIR/A.ctl" quit >/dev/null
    wait_time H $((T1 + 8))
    check "the hotspot is silent after the LEAVE" "$(val H status.hotspot)" = silent
    check "it went to sleep once" "$(val H wake.sleeps)" -eq 1
    n0=$(val H mac.tx_mpdu)
    wait_time H $((T1 + 14))
    check "the silent hotspot sent nothing for 6 s" "$(val H mac.tx_mpdu)" -eq "$n0"
    ;;
leave)
    # The LEAVE of a client: first at "tx off" (link off) of a client that
    # runs on, then on the real stop path of fartd: SIGTERM to the
    # daemon, which sends its three LEAVE copies, exits 0, and the silent
    # hotspot sleeps at once. A has an RF path helper as on the LinHT (on
    # the virtual medium it keys nothing). With KillMode=control-group
    # systemd sent SIGTERM to the whole unit, fart-linht-ctl un-keyed and
    # exited, and fartd failed on the next key after one LEAVE or none,
    # so fartd.service has KillMode=mixed (test_package.py).
    cat >"$DIR/helper.sh" <<'HELPER'
#!/bin/sh
echo ready
while read -r line; do
    echo ok
done
HELPER
    chmod +x "$DIR/helper.sh"
    medium
    station H 1 -o role=hotspot -o open=yes -o network_name=E2E-NET \
        -o ipv4_pool=10.73.0.10-10.73.0.20 -o lease_time_s=60
    nice -n 19 "$FARTD" -n A -g N0CALL -a 2 -s "$DIR/m.sock" -p $PROFILE \
        --no-tun -i none -C "$DIR/A.ctl" -S 2 -x 120 \
        -o hello_interval_ms=2000 -o "$NOAGG" -o role=client \
        -o sim_helper=yes -o "ctl_cmd=$DIR/helper.sh" -o auth.key="$DIR/A.key" \
        -o auth.known_keys="$DIR/A.known_keys" 2>"$DIR/A.log" &
    APID=$!
    PIDS="$PIDS $APID"
    wait_val A assoc.state associated H 20
    check "A is associated" "$(val A assoc.state)" = associated
    T1=$(now_s H)
    wait_time H $((T1 + 4))
    check "the hotspot is awake" "$(val H status.hotspot)" = awake
    check "the hotspot has its client" "$(val H assoc.clients)" -eq 1
    # Link off on a client that runs on ("tx off" of the field UI): the
    # command answers at once, the LEAVE frames go out first, and the
    # hotspot ends the lease at once and does not wait for its end
    # (60 s). On hardware the hotspot once kept the client.
    "$FARTCTL" -s "$DIR/A.ctl" tx off >/dev/null || fail "A: tx off"
    check "the operator switch of A is off at once" "$(val A status.tx_enable)" -eq 0
    T2=$(now_s H)
    wait_val H assoc.clients 0 H $((T2 + 2))
    check "the hotspot has no client within 2 s of tx off" "$(val H assoc.clients)" -eq 0
    check "it was the LEAVE, not the lease" "$(val H mac.lease_expired)" -eq 0
    wait_val A status.tx_leaving 0 H $((T2 + 4))
    check "A sent all its LEAVE frames" "$(val A safety.leave_sent)" -eq 1
    check "A cut none" "$(val A safety.leave_cut)" -eq 0
    check "A left in the MAC" "$(val A mac.leave_start)" -eq 1
    check "A scans" "$(val A assoc.state)" = scan
    check "the transmitter of A is off" "$(val A status.tx_enable)" -eq 0
    check "the radio of A is idle again" "$(val A status.radio_active)" -eq 0
    grep -q 'LEAVE sent in [0-9]* ms: transmitter off' "$DIR/A.log" ||
        fail "A did not log the LEAVE of tx off"
    n0=$(val A mac.tx_mpdu)
    later H 2
    check "A sends nothing after the LEAVE" "$(val A mac.tx_mpdu)" -eq "$n0"
    check "the hotspot sleeps after the LEAVE" "$(val H status.hotspot)" = silent
    # link on again: A joins again
    "$FARTCTL" -s "$DIR/A.ctl" tx on >/dev/null
    T3=$(now_s H)
    wait_val A assoc.state associated H $((T3 + 15))
    check "A joins again after tx on" "$(val A assoc.state)" = associated
    wait_val H status.hotspot awake H $((T3 + 17))
    check "the hotspot is awake again" "$(val H status.hotspot)" = awake
    n0=$(val A mac.tx_mpdu)
    kill -TERM "$APID"
    wait "$APID"
    rc=$?
    T2=$(now_s H)
    check "fartd A exits 0 after SIGTERM" "$rc" -eq 0
    n1=$(sed -n 's/.*mpdu tx \([0-9]*\) .*/\1/p' "$DIR/A.log" | tail -n 1)
    check "A sent its three LEAVE copies" "$((n1 - n0))" -ge 3
    grep -q 'radio send' "$DIR/A.log" && fail "A: a radio send failed"
    wait_val H status.hotspot silent H $((T2 + 2))
    check "the hotspot is silent within 2 s" "$(val H status.hotspot)" = silent
    check "it went to sleep twice (tx off, SIGTERM)" "$(val H wake.sleeps)" -eq 2
    ;;
stopoff)
    # SIGTERM with the transmitter off, as the field UI starts fartd: no
    # LEAVE frame can go out, so fartd exits at once and does not wait
    # for the time limit of a stop (3 s). On the LinHT that wait held up
    # every return to the menu. With the transmitter on, the LEAVE copies
    # still go out first (scenario leave).
    medium
    station A 1
    station B 2
    wait_time A 4
    "$FARTCTL" -s "$DIR/A.ctl" tx off >/dev/null || fail "A: tx off"
    check "the operator switch of A is off" "$(val A status.tx_enable)" -eq 0
    n0=$(val A mac.tx_mpdu)
    t0=$(date +%s%N)
    kill -TERM "$PID_A"
    wait "$PID_A"
    rc=$?
    ms=$(( ($(date +%s%N) - t0) / 1000000 ))
    check "fartd A exits 0 after SIGTERM" "$rc" -eq 0
    check "A exits within 1 s with the transmitter off (took $ms ms)" "$ms" -lt 1000
    n1=$(sed -n 's/.*mpdu tx \([0-9]*\) .*/\1/p' "$DIR/A.log" | tail -n 1)
    check "A sent nothing on its way out" "$((n1 - n0))" -eq 0
    ;;
runtime)
    # Control commands for test programs: aggregation and a bounded I/Q
    # tap at run time.
    medium
    station A 1
    station B 2
    wait_time A 3
    c() { "$FARTCTL" -s "$DIR/A.ctl" --raw "$@"; }
    c agg | grep -q '^agg.max_frames=1$' || fail "agg: not 1 at the start"
    c agg 8 300 | grep -q '^agg.max_frames=8$' || fail "agg 8 300"
    c agg | grep -q '^agg.max_airtime_ms=300$' || fail "agg airtime"
    c agg 0 2>&1 | grep -q error || fail "agg 0 must be refused"
    c agg 1 | grep -q '^agg.max_frames=1$' || fail "agg 1"
    # 0.5 s of samples at 250 kS/s as sc16 = 500000 bytes; the limit cuts
    # the tap at 100000 bytes.
    c iqtap "$DIR/a.sc16" 100000 sc16 | grep -q '^iqtap.active=1$' ||
        fail "iqtap start"
    c iqtap "$DIR/x" 10 bad 2>&1 | grep -q error || fail "iqtap bad format"
    wait_time A 5
    c iqtap | grep -q '^iqtap.active=0$' || fail "iqtap did not stop at its limit"
    check "sc16 tap size" "$(stat -c %s "$DIR/a.sc16")" -eq 100000
    c iqtap "$DIR/a.cf32" 0 cf32 >/dev/null
    wait_time A 6
    c iqtap off | grep -q '^iqtap.active=0$' || fail "iqtap off"
    n=$(stat -c %s "$DIR/a.cf32")
    check "cf32 tap has samples" "$n" -ge 100000
    check "cf32 tap in whole samples" $((n % 8)) -eq 0
    c iqtap | grep -q '^iqtap.bytes='"$n"'$' || fail "iqtap bytes"
    # HELLO interval at run time (aiming an antenna): 2000 ms from the
    # command line, 500 ms for a while, then back.
    c hello | grep -q '^hello.interval_ms=2000$' || fail "hello: not 2000"
    c hello 50 2>&1 | grep -q error || fail "hello 50 must be refused"
    h0=$(val A mac.tx_hello)
    c hello 500 | grep -q '^hello.interval_ms=500$' || fail "hello 500"
    wait_time A 10
    h1=$(val A mac.tx_hello)
    check "HELLOs at 500 ms" $((h1 - h0)) -ge 5
    c hello default | grep -q '^hello.interval_ms=2000$' || fail "hello default"
    # transmitter timing for a UI that ignores keys while it transmits
    c tx | grep -q '^tx.active=[01]$' || fail "tx: no tx.active"
    # -1 while a burst is on air: ask again between the bursts
    i=0
    while [ $i -lt 50 ]; do
        e=$(c tx | sed -n 's/^tx.since_end_ms=//p')
        [ "${e:--1}" -ge 0 ] && break
        sleep 0.02
        i=$((i + 1))
    done
    check "tx.since_end_ms after HELLOs" "${e:--1}" -ge 0
    # carrier and correction at run time (the virtual radio stores them)
    # a radio setting during a HELLO waits for its end (txbusy)
    c freq 435000000 -250 | grep -q '^freq.corr_hz=-250$' || fail "freq set"
    c freq corr 120 | grep -q '^freq.corr_hz=120$' || fail "freq corr"
    check "status.freq_corr_hz" "$(val A status.freq_corr_hz)" -eq 120
    check "status.rf_center_hz" "$(val A status.rf_center_hz)" -eq 435000000
    c freq x 2>&1 | grep -q error || fail "freq x must be refused"
    check "profiles" "$(c profiles | grep -c '^profile id=')" -eq 15
    # Routes through a neighbour (the subnet of the hosts behind B), as
    # the link mode of a platform adds them. Without TUN only the map.
    c route add 10.73.2.0/24 0x0002 |
        grep -q '^route prefix=10.73.2.0/24 addr=0x0002 source=route$' ||
        fail "route add"
    c route add fd73:0:0:2::/64 0x0002 |
        grep -q '^route prefix=fd73:0:0:2::/64 addr=0x0002 source=route$' ||
        fail "route add IPv6"
    c route add 10.73.3.7/24 0x0003 | grep -q '^route prefix=10.73.3.0/24 ' ||
        fail "route add clears the host bits"
    c route del 10.73.3.0/24 | grep -q '10.73.3.0' && fail "route del"
    c route del 10.73.3.0/24 2>&1 | grep -q error || fail "route del twice"
    c route add 10.73.4.0/24 0x0001 2>&1 | grep -q error ||
        fail "a route to the own address must be refused"
    c peer 10.73.5.0/24 0x0002 >/dev/null || fail "peer with a prefix"
    c route add 10.73.5.0/24 0x0003 2>&1 | grep -q 'static' ||
        fail "a route must not replace a static entry"
    c net | grep -q '^route prefix=10.73.5.0/24 addr=0x0002 source=static$' ||
        fail "net shows the static prefix"
    # B leaves: its routes go with it, the static entry stays.
    "$FARTCTL" -s "$DIR/B.ctl" quit >/dev/null
    t0=$(val A status.time_s)
    wait_time A $((${t0%.*} + 9))
    c route | grep -q 'source=route' && fail "the routes of B did not go"
    c route | grep -q '^route prefix=10.73.5.0/24 ' || fail "the static prefix went"
    ;;
txbusy)
    # Radio settings while A sends a stream of long bursts: each waits for
    # the end of the burst on air and is answered with the applied state.
    # Profile 1 and 1000 byte MSDUs: a burst lasts about 0.5 s.
    PROFILE=1
    RATE=62500
    NOAGG="profile 1.agg_max_frames=1"
    medium
    station A 1 -T 2,0,1000 -o qos=no -o radio.tx_level=0.5 \
        -o "txpower.levels=est:0:-7.5:-9:no, est:0:-17.5:-9:no"
    station B 2
    c() { "$FARTCTL" -s "$DIR/A.ctl" --raw "$@"; }
    wait_time A 6
    # on_air: until A is in a burst (tx.active=1), at most 2 s
    on_air() {
        i=0
        while [ $i -lt 100 ]; do
            c tx | grep -q '^tx.active=1$' && return 0
            sleep 0.02
            i=$((i + 1))
        done
        return 1
    }
    tx0=$(val A mac.tx_mpdu)
    for k in 1 0 1 0 1 0; do
        on_air || fail "A does not transmit"
        out=$(c txpower $k 2>&1)
        echo "$out" | grep -q "^txpower.index=$k$" ||
            fail "txpower $k during a burst: $out"
        check "level $k is the level of A" \
            "$(c txpower | sed -n 's/^txpower.index=//p')" -eq $k
    done
    on_air || fail "A does not transmit"
    c freq 435000000 -250 | grep -q '^freq.corr_hz=-250$' ||
        fail "freq during a burst"
    check "A sent bursts meanwhile" $(( $(val A mac.tx_mpdu) - tx0 )) -ge 4
    check "the settings waited for a burst" "$(val A radio.ctl_waits)" -ge 5
    check "no setting waited in vain" "$(val A radio.ctl_wait_fails)" -eq 0
    check "the longest wait" "$(val A radio.ctl_wait_max_ms)" -le 1000
    ;;
respprof)
    # Responses on the data profile (ack_on_data_profile). The stations
    # run different profiles of the 110 kHz group, so each decodes the
    # bursts of the other. The link has about 15 dB of SNR: profile 7
    # decodes, profile 11 does not. One pair after the other on one
    # medium, so that the pairs do not disturb each other.
    PROFILE=11
    NOAGG="profile 11.agg_max_frames=1"
    medium -L 'A <-> B gain_db=-54' -L 'C <-> D gain_db=-54'
    # 1. A (profile 11) answers the profile 7 DATA of B on profile 7:
    #    B gets its ACKs.
    station A 1
    PA=$!
    station B 2 -p 7 -o "profile 7.agg_max_frames=1" -T 1,5,500
    PB=$!
    wait_time B 14
    check "A answered on profile 7" "$(val A mac.tx_resp_profile)" -ge 50
    check "A could always use profile 7" "$(val A mac.resp_profile_fail)" -eq 0
    # B first: an ACK reaches B after A counted the MSDU, so A read later
    # has at least what B had
    bd=$(val B mac.msdu_delivered)
    check "B got its MSDUs acknowledged" "$bd" -ge 50
    check "B gave up none" "$(val B mac.msdu_dropped)" -eq 0
    check "A got the MSDUs of B" "$(val A test.rx)" -ge "$bd"
    # FART_CAP_RESP_PROFILE is bit 8 (0x100) of the capabilities
    nb=$("$FARTCTL" -s "$DIR/A.ctl" --raw neighbours)
    caps=$(printf '%s\n' "$nb" | sed -n 's/.*caps=\(0x[0-9a-f]*\) profile=7 .*/\1/p' | head -n 1)
    [ -n "$caps" ] && [ $(( caps & 0x100 )) -ne 0 ] ||
        fail "A does not see the bit and profile 7 of B"
    mem_a=$(val A phy.harq_mem_bytes)
    kill "$PA" "$PB" 2>/dev/null
    wait "$PA" "$PB" 2>/dev/null || true
    # 2. The same with the option off at the station on profile 11: its
    #    ACKs on profile 11 do not reach the other station.
    station C 3 -o ack_on_data_profile=no
    PC=$!
    station D 4 -p 7 -o "profile 7.agg_max_frames=1" -T 3,5,500
    PD=$!
    wait_time D 14
    check "C answered on its own profile" "$(val C mac.tx_resp_profile)" -eq 0
    # the modulators of A for the profiles 7 to 13 keep no bursts:
    # Chase combining costs A what it costs C, which has none
    check "C combines" "$(val C phy.harq)" -eq 1
    check "the modulators of A hold no combining memory" \
        "$mem_a" -eq "$(val C phy.harq_mem_bytes)"
    check "D lost its ACKs" "$(val D mac.ack_timeout)" -ge 30
    check "D got few MSDUs acknowledged" "$(val D mac.msdu_delivered)" -le 5
    kill "$PC" "$PD" 2>/dev/null
    # C and D send their LEAVE frames and D its last retries before they
    # exit: E and F start on a quiet medium
    wait "$PC" "$PD" 2>/dev/null || true
    # 3. A new station (E, profile 11) and an old one (F, profile 7, the
    #    option off) on a clean link, traffic both ways, with
    #    aggregation: F answers on its own profile and E waits for the
    #    longer response; E answers on profile 7.
    #    E sends at saturation. Traffic classes and with them CoDel are
    #    off, so that the check can count every MSDU of F.
    NOAGG="profile 11.agg_max_frames=8"
    station E 5 -T 6,0,800 -o qos=no
    PE=$!
    station F 6 -p 7 -o ack_on_data_profile=no -T 5,10,300 -o qos=no
    PF=$!
    wait_time E 14
    check "E got MSDUs of F" "$(val E test.rx)" -ge 80
    check "F got MSDUs of E" "$(val F test.rx)" -ge 200
    check "E answered on profile 7" "$(val E mac.tx_resp_profile)" -ge 20
    check "F answered on its own profile" "$(val F mac.tx_resp_profile)" -eq 0
    check "E lost no MSDU" "$(val E mac.msdu_dropped)" -eq 0
    check "F lost no MSDU" "$(val F mac.msdu_dropped)" -eq 0
    check "E had few response timeouts" \
        $(( $(val E mac.ack_timeout) + $(val E mac.ba_timeout) )) -le 3
    nb=$("$FARTCTL" -s "$DIR/E.ctl" --raw neighbours)
    caps=$(printf '%s\n' "$nb" | sed -n 's/.*caps=\(0x[0-9a-f]*\) profile=7 .*/\1/p' | head -n 1)
    [ -n "$caps" ] && [ $(( caps & 0x100 )) -eq 0 ] ||
        fail "E sees F without the bit, on profile 7"
    nb=$("$FARTCTL" -s "$DIR/F.ctl" --raw neighbours)
    caps=$(printf '%s\n' "$nb" | sed -n 's/.*caps=\(0x[0-9a-f]*\) .*/\1/p' | head -n 1)
    [ -n "$caps" ] && [ $(( caps & 0x100 )) -ne 0 ] ||
        fail "F sees the bit of E"
    kill "$PE" "$PF" 2>/dev/null
    ;;
profile)
    # The PHY profile at run time, while traffic runs, without a restart:
    # both stations go 1 -> 4 -> 8 -> 11 -> 1. The medium runs at 250 kS/s;
    # the virtual backend decimates it by 4 for the profiles 1 to 6, so
    # 4 -> 8 and 11 -> 1 change the sample rate of the station: the stream
    # is reopened (fart_radio_reopen) and the RF path helper of B (a
    # script that logs its requests) gets "rate". Then a helper without
    # "rate" (an older one): the change to another rate is refused, the
    # station stays on its profile and keeps its link.
    PROFILE=1
    NOAGG="profile 1.agg_max_frames=1"
    cat >"$DIR/helper.sh" <<'HELPER'
#!/bin/sh
echo ready
while read -r line; do
    echo "$line" >>"$1"
    case "$line" in
    rate*) if [ -e "$1.norate" ]; then echo "err unknown request"; else echo ok; fi ;;
    *) echo ok ;;
    esac
done
HELPER
    chmod +x "$DIR/helper.sh"
    medium
    # a load that profile 1 (15.6 kbit/s raw) carries
    station A 1 -T 2,4,60
    PA=$!
    station B 2 -T 1,1,200 -o sim_helper=yes \
        -o "ctl_cmd=$DIR/helper.sh $DIR/B.req"
    PB=$!
    wait_time A 4
    check "A starts with profile 1" "$(val A status.phy_profile)" -eq 1
    check "A runs at 62500 S/s" "$(val A status.sample_rate)" -eq 62500
    check "the medium runs at 250000 S/s" "$(val A status.radio_rate)" -eq 250000
    check "the virtual backend runs other radio rates too" \
        "$(val A status.radio_rate_fixed)" -eq 0
    check "A knows B" "$(val A status.neighbours)" -eq 1
    n=0
    for p in 4 8 11 1; do
        n=$((n + 1))
        ra0=$(val B test.rx); rb0=$(val A test.rx)
        "$FARTCTL" -s "$DIR/A.ctl" --raw profile $p >"$DIR/pa.out" 2>&1 &
        ja=$!
        "$FARTCTL" -s "$DIR/B.ctl" --raw profile $p >"$DIR/pb.out" 2>&1
        wait $ja
        grep -q "^profile.id=$p\$" "$DIR/pa.out" || fail "A: profile $p: $(cat "$DIR/pa.out")"
        grep -q "^profile.id=$p\$" "$DIR/pb.out" || fail "B: profile $p: $(cat "$DIR/pb.out")"
        check "A has profile $p" "$(val A status.phy_profile)" -eq $p
        check "B has profile $p" "$(val B status.phy_profile)" -eq $p
        later A 4
        check "traffic A -> B goes on with profile $p" $(( $(val B test.rx) - ra0 )) -ge 12
        check "traffic B -> A goes on with profile $p" $(( $(val A test.rx) - rb0 )) -ge 3
        check "A still knows B with profile $p" "$(val A status.neighbours)" -eq 1
        check "B still knows A with profile $p" "$(val B status.neighbours)" -eq 1
        check "A counted $n changes" "$(val A status.profile_changes)" -eq $n
    done
    check "two changes reopened the stream of A" "$(val A status.radio_reopens)" -eq 2
    check "two changes reopened the stream of B" "$(val B status.radio_reopens)" -eq 2
    check "A runs at 62500 S/s again" "$(val A status.sample_rate)" -eq 62500
    check "the station clock of A did not change" "$(val A status.clock_rate)" -eq 62500
    kill -0 "$PA" 2>/dev/null || fail "fartd A is gone"
    kill -0 "$PB" 2>/dev/null || fail "fartd B is gone"
    check "the helper of B got rate requests" "$(grep -c '^rate ' "$DIR/B.req")" -eq 2
    check "the helper of B got span requests" "$(grep -c '^span ' "$DIR/B.req")" -ge 2
    check "B lost few MSDUs of A in four changes" "$(val B test.rx_lost)" -le 4
    # an older helper: no "rate"
    touch "$DIR/B.req.norate"
    "$FARTCTL" -s "$DIR/B.ctl" --raw profile 8 >"$DIR/pb.out" 2>&1
    grep -q 'no "rate" request' "$DIR/pb.out" ||
        fail "B: the refusal names the missing rate request: $(cat "$DIR/pb.out")"
    check "B stays on profile 1" "$(val B status.phy_profile)" -eq 1
    check "B stays at 62500 S/s" "$(val B status.sample_rate)" -eq 62500
    check "B counted the refusal" "$(val B profile.fails)" -eq 1
    rb0=$(val B test.rx)
    later A 3
    check "the link of B goes on after the refusal" $(( $(val B test.rx) - rb0 )) -ge 9
    # a profile of the same rate needs no "rate"
    "$FARTCTL" -s "$DIR/A.ctl" --raw profile 2 >/dev/null &
    ja=$!
    "$FARTCTL" -s "$DIR/B.ctl" --raw profile 2 | grep -q '^profile.reopen=0$' ||
        fail "B: profile 2 without the rate request"
    wait $ja
    check "B has profile 2" "$(val B status.phy_profile)" -eq 2
    "$FARTCTL" -s "$DIR/B.ctl" profile 16 2>&1 | grep -q 'unknown profile' ||
        fail "profile 16 must be refused"
    ;;
active)
    # The radio in use or idle, told to the RF path helper ("active 0|1",
    # include/fart/radio.h): the LinHT helper holds the charger quiet
    # only while the radio is in use. The helpers are scripts that log
    # their requests. A: [radio] active = tx, the radio follows the
    # transmitter switch ("tx on|off"). B: active = always with the
    # transmitter off (the silent listener of a field test). C: an older
    # helper without the request: fartd asks once and runs on.
    cat >"$DIR/helper.sh" <<'HELPER'
#!/bin/sh
echo ready
while read -r line; do
    echo "$line" >>"$1"
    case "$line" in
    active*) if [ -e "$1.old" ]; then echo "err unknown request"
             else set -- "$1" $line; echo "ok charger=none mode=auto active=$3"; fi ;;
    *) echo ok ;;
    esac
done
HELPER
    chmod +x "$DIR/helper.sh"
    # lines LIST PATTERN: how many lines of the request log match
    lines() { grep -c "$2" "$DIR/$1.req" 2>/dev/null || true; }
    # wait_lines LIST PATTERN N: up to 5 s until N lines match
    wait_lines() {
        i=0
        while [ "$(lines "$1" "$2")" -lt "$3" ] && [ $i -lt 50 ]; do
            sleep 0.1
            i=$((i + 1))
        done
    }
    medium
    station A 1 -o sim_helper=yes -o "ctl_cmd=$DIR/helper.sh $DIR/A.req"
    station B 2 -o sim_helper=yes -o "ctl_cmd=$DIR/helper.sh $DIR/B.req" \
        -o radio.active=always -o safety.tx_enable=no
    touch "$DIR/C.req.old"
    station C 3 -o sim_helper=yes -o "ctl_cmd=$DIR/helper.sh $DIR/C.req"
    wait_time A 2
    wait_lines A '^active 1 tx$' 1
    check "A: transmitter on at the start, the helper got active 1" \
        "$(lines A '^active 1 tx$')" -eq 1
    check "A: no active 0 yet" "$(lines A '^active 0 tx$')" -eq 0
    check "A: status.radio_active" "$(val A status.radio_active)" -eq 1
    check "A: the helper has it" "$(val A status.radio_active_helper)" -eq 1
    "$FARTCTL" -s "$DIR/A.ctl" --raw tx off >/dev/null
    wait_lines A '^active 0 tx$' 1
    check "A: tx off, the helper got active 0" "$(lines A '^active 0 tx$')" -eq 1
    check "A: idle" "$(val A status.radio_active)" -eq 0
    check "A: the helper has idle" "$(val A status.radio_active_helper)" -eq 0
    "$FARTCTL" -s "$DIR/A.ctl" --raw tx off >/dev/null
    "$FARTCTL" -s "$DIR/A.ctl" --raw tx on >/dev/null
    wait_lines A '^active 1 tx$' 2
    check "A: tx on, the helper got active 1 again" \
        "$(lines A '^active 1 tx$')" -eq 2
    "$FARTCTL" -s "$DIR/A.ctl" --raw tx on >/dev/null
    later A 2
    check "A: no request without a change" "$(lines A '^active ')" -eq 3
    check "B: transmitter off" "$(val B status.tx_enable)" -eq 0
    check "B: active = always, in use" "$(val B status.radio_active)" -eq 1
    check "B: the helper got active 1 always" "$(lines B '^active 1 always$')" -eq 1
    check "B: and never active 0" "$(lines B '^active 0')" -eq 0
    "$FARTCTL" -s "$DIR/B.ctl" --raw tx on >/dev/null
    "$FARTCTL" -s "$DIR/B.ctl" --raw tx off >/dev/null
    later B 2
    check "B: tx on and off change nothing" "$(lines B '^active ')" -eq 1
    "$FARTCTL" -s "$DIR/B.ctl" --raw radio | grep -q '^radio.active=always$' ||
        fail "B: radio.active=always in the radio keys"
    check "C: an older helper was asked once" "$(lines C '^active ')" -eq 1
    check "C: no answer from the helper" \
        "$(val C status.radio_active_helper)" -eq -1
    check "C: in use all the same" "$(val C status.radio_active)" -eq 1
    for s in A B C; do
        [ -S "$DIR/$s.ctl" ] || fail "fartd $s is gone"
    done
    grep -q 'no "active" request' "$DIR/C.log" ||
        fail "C: the log names the older helper"
    # "link 0|1": no partner at the start, then A and C are peers and
    # partners once they heard each other. The helper of A is told each
    # change once, not at each block.
    wait_lines A '^link 1$' 1
    check "A: no partner at the start, link 0" "$(sed -n '/^link /{p;q}' "$DIR/A.req")" = "link 0"
    check "A: a partner, the helper got link 1" "$(lines A '^link 1$')" -eq 1
    check "A: status.radio_link" "$(val A status.radio_link)" -eq 1
    check "A: the helper has the link" "$(val A status.radio_link_helper)" -eq 1
    check "A: link 0 once" "$(lines A '^link 0$')" -eq 1
    ;;
cfo)
    # The sign of the CFO in the neighbour table, which "tune" of the
    # field UI adds to the correction: B transmits 1500 Hz above the
    # medium, A reports B at about +1500 Hz.
    medium -P 'B cfo_hz=1500'
    station A 1
    station B 2
    wait_time A 8
    cfo=$("$FARTCTL" -s "$DIR/A.ctl" --raw neighbours |
          sed -n 's/.*addr=0x0002 .*cfo_hz=\(-*[0-9]*\) .*/\1/p')
    check "CFO of B at A (Hz)" "${cfo:-0}" -ge 1400
    check "CFO of B at A (Hz)" "${cfo:-0}" -le 1600
    ;;
rate)
    # Rate selection ([mac] rate = snr-v): the link gain changes while A
    # sends, and the profile of its DATA frames follows. Noise -70 dBFS:
    # a gain of -40 dB is a link quality of 30 dB (profile 13), -61 dB is
    # 9 dB (profile 8), -53 dB is 17 dB (profile 10).
    PROFILE=7
    NOAGG="profile 7.agg_max_frames=1"
    txprof() {
        "$FARTCTL" -s "$DIR/A.ctl" --raw neighbours 2>/dev/null |
            sed -n 's/.*addr=0x0002 .* tx_profile=\([0-9]*\) .*/\1/p'
    }
    medium -L 'A <-> B gain_db=-40'
    station A 1 -o rate=snr-v -T 2,0,1000
    station B 2 -o rate=snr-v
    wait_time A 8
    check "strong link: profile 13" "$(txprof)" -eq 13
    check "B: the DATA of A came on profile 13" \
        "$("$FARTCTL" -s "$DIR/B.ctl" --raw neighbours |
           sed -n 's/.*addr=0x0001 .* rx_profile=\([0-9]*\) .*/\1/p')" -eq 13
    check "the selection starts at profile 7" \
        "$(val A mac.rate_profile_lo)" -eq 7
    check "and ends at profile 13" "$(val A mac.rate_profile_hi)" -eq 13
    check "DATA went on profile 13" "$(val A mac.rate_tx_p13)" -ge 40
    check "the first DATA went on profile 7" "$(val A mac.rate_tx_p7)" -ge 1
    check "B answered on the data profile" "$(val B mac.tx_resp_profile)" -ge 40
    check "management frames on profile 7" "$(val A mac.bcast_profile)" -eq 7
    "$FARTCTL" -s "$DIR/B.ctl" --raw neighbours |
        grep -Eq 'caps=0x[0-9a-f]*[13579bdf][0-9a-f] .*phy_mask=0x3f80 ' ||
        fail "B does not see the rate bit and the profile list of A"
    "$CHANNELD" ctl "$DIR/m.sock.ctl" link 'A <-> B' gain_db=-61 >/dev/null ||
        fail "fart-channeld ctl link"
    wait_time A 14
    check "weak link: profile 8" "$(txprof)" -eq 8
    p8=$(val A mac.rate_tx_p8)
    check "DATA went on profile 8" "$p8" -ge 15
    d1=$(val A mac.msdu_delivered)
    "$CHANNELD" ctl "$DIR/m.sock.ctl" link 'A <-> B' gain_db=-53 >/dev/null ||
        fail "fart-channeld ctl link"
    wait_time A 20
    check "better link: profile 10" "$(txprof)" -eq 10
    check "DATA went on profile 10" "$(val A mac.rate_tx_p10)" -ge 30
    check "traffic went on after the changes" \
        "$(( $(val A mac.msdu_delivered) - d1 ))" -ge 40
    check "A gave up no MSDU" "$(val A mac.msdu_dropped)" -eq 0
    check "A changed the profile a few times only" \
        "$(val A mac.rate_change)" -le 40
    # A counts an MSDU at its ACK, B counts it a little later in the test
    # receiver, and traffic still runs: take A first, then give B up to 1 s.
    ad=$(val A mac.msdu_delivered)
    i=0
    while [ "$(val B test.rx)" -lt "$ad" ] && [ $i -lt 50 ]; do
        sleep 0.02
        i=$((i + 1))
    done
    check "B got what A counted" "$(val B test.rx)" -ge "$ad"
    ;;
rategrant)
    # Rate selection and the reverse direction grant: A sends and B sends
    # each MSDU back, as in a ping. B answers the aggregates of A with a
    # BLOCK_ACK and sends its own aggregate behind it, without a channel
    # access. These aggregates take the selected profile like the frames
    # of A: at a link quality of 30 dB that is profile 13 (profile 12 for
    # the first ones), and profile 7 only before the first report. A
    # missing BLOCK_ACK is a collision here: a HELLO, or the first MSDU
    # of B, which has its own access, starts in the block in which A
    # sends its next MSDU. A timeout that does not fit the profile of
    # the grant would show at every grant.
    PROFILE=7
    NOAGG="profile 7.agg_max_frames=8"
    medium -L 'A <-> B gain_db=-40'
    station A 1 -o rate=snr-v
    station B 2 -o rate=snr-v
    wait_time A 5
    "$FARTCTL" -s "$DIR/A.ctl" traffic 2,20,84,200,echo >/dev/null
    later A 13
    check "all echo MSDUs came back" "$(val A test.echo_rx)" -eq 200
    check "B sent most of them in grants" "$(val B mac.rdg_tx)" -ge 150
    check "B: its DATA went on profile 13" "$(val B mac.rate_tx_p13)" -ge 170
    check "B: profile 7 before the first report only" \
        "$(val B mac.rate_tx_p7)" -le 5
    check "A: its DATA went on profile 13" "$(val A mac.rate_tx_p13)" -ge 170
    check "B got the BLOCK_ACKs of its grants" "$(val B mac.ba_timeout)" -le 10
    check "A got its BLOCK_ACKs" "$(val A mac.ba_timeout)" -le 10
    ;;
busy)
    # The busy channel detector with the foreign transmitter of
    # fart-channeld in the receiver of A: FART traffic is not busy, a
    # spur (an unmodulated line) does not stop A, a steady FM signal
    # keeps A silent and does not become its noise floor, a keyed noise
    # of 45 % is busy by its share, and the snapshot of the busy state is
    # written.
    medium
    chctl() { "$CHANNELD" ctl "$DIR/m.sock.ctl" "$@" >/dev/null; }
    station A 1 -o busy.snapshot=yes -o rec.dir="$DIR/iq"
    station B 2 -T 1,20,100
    wait_time A 10
    check "B traffic is FART, not busy (share x10)" \
        "$(val A busy.share_pct | awk '{ printf "%d", 10 * $1 }')" -le 5
    check "A sees FART traffic (fart % x10)" \
        "$(val A busy.fart_pct | awk '{ printf "%d", 10 * $1 }')" -gt 0
    [ "$(val A busy.state)" = clear ] || fail "busy.state with FART traffic: $(val A busy.state)"
    floor=$(val A busy.floor_dbfs)
    "$FARTCTL" -s "$DIR/B.ctl" traffic off >/dev/null
    "$FARTCTL" -s "$DIR/A.ctl" traffic 2,20,100 >/dev/null
    # a spur: an unmodulated line about 22 dB above the noise of its bin
    # (5 dB on the power of the channel), 20 kHz from the centre
    chctl station A qrm_kind=carrier qrm_dbfs=-70 qrm_offset_hz=20000
    later A 2
    b0=$(val A phy.bursts_tx)
    later A 10
    [ "$(val A busy.carrier)" = 0 ] || fail "spur: busy.carrier $(val A busy.carrier)"
    [ "$(val A busy.state)" = clear ] || fail "spur: busy.state $(val A busy.state)"
    check "A sends next to the spur" "$(val A phy.bursts_tx)" -gt $((b0 + 20))
    # the floor with the spur (the line adds its power to the channel)
    floor=$(val A busy.floor_dbfs)
    # a steady FM signal 25 dB above the noise, 10 kHz from the centre
    chctl station A qrm_kind=fm qrm_dbfs=-45 qrm_offset_hz=10000
    later A 4
    [ "$(val A busy.state)" = busy ] || fail "FM signal: busy.state $(val A busy.state)"
    [ "$(val A busy.carrier)" = 1 ] || fail "FM signal: busy.carrier $(val A busy.carrier)"
    b0=$(val A phy.bursts_tx)
    later A 12
    check "A sends nothing over the FM signal" "$(val A phy.bursts_tx)" -eq "$b0"
    check "A floor stays (x10, was $floor)" \
        "$(val A busy.floor_dbfs | awk '{ printf "%d", 10 * $1 }')" -le \
        "$(echo "$floor" | awk '{ printf "%d", 10 * $1 + 20 }')"
    [ "$(val A busy.cause)" = share+carrier ] || [ "$(val A busy.cause)" = carrier ] ||
        fail "FM signal: busy.cause $(val A busy.cause)"
    check "A carrier test (dB)" "$(val A busy.carrier_db | cut -d. -f1)" -ge 15
    check "A signal offset (Hz)" "$(val A busy.carrier_hz | tr -d -)" -le 14000
    check "snapshots" "$(val A busy.snapshots)" -eq 1
    snap=$(val A busy.snapshot_path)
    check "snapshot of 3 s at 250 kS/s" "$(stat -c %s "$snap" 2>/dev/null)" \
        -eq 3000000
    python3 -c 'import json, sys; d = json.load(open(sys.argv[1]));
assert d["global"]["fart:trigger"] == "busy"' "${snap%.sigmf-data}.sigmf-meta" ||
        fail "snapshot description"
    # the signal goes: clear after the window, and A sends again
    chctl station A qrm_dbfs=none
    later A 14
    [ "$(val A busy.state)" = clear ] || fail "after the FM signal: $(val A busy.state)"
    check "A sends again" "$(val A phy.bursts_tx)" -gt "$b0"
    # keyed noise, 450 ms of every second: busy by its share
    "$FARTCTL" -s "$DIR/A.ctl" traffic off >/dev/null
    chctl station A qrm_kind=noise qrm_dbfs=-50 qrm_on_ms=450 qrm_period_ms=1000
    later A 12
    [ "$(val A busy.state)" = busy ] || fail "keyed noise: $(val A busy.state)"
    [ "$(val A busy.cause)" = share ] || fail "keyed noise: cause $(val A busy.cause)"
    sh=$(val A busy.share_pct | cut -d. -f1)
    check "share of the keyed noise above 35 %" "$sh" -ge 35
    check "share of the keyed noise below 55 %" "$sh" -le 55
    check "one snapshot in 10 minutes" "$(val A busy.snapshots)" -eq 1
    ;;
scan)
    # The receive-only retune, the spectrum and a recording on the
    # virtual radio.
    medium
    station A 1 -o rec.dir="$DIR/rec" -o center_hz=437000000
    station B 2 -T 1,5,100
    wait_time A 3
    c() { "$FARTCTL" -s "$DIR/A.ctl" --raw "$@"; }
    c scan | grep -q '^scan.active=0$' || fail "scan: active at the start"
    c scan 437100000 2>&1 | grep -q 'error: the transmitter is on' ||
        fail "scan must be refused with the transmitter on"
    c tx off >/dev/null
    c scan 437100000 | grep -q '^scan.active=1$' || fail "scan 437100000"
    # The watchdog of the scan counts wall time (10 s), the waits below
    # station time, and under the sanitizers of a loaded runner fartd runs
    # at about 0.4 x real time: a client that reads the spectrum keeps the
    # scan alive until the watchdog is tested, as the waterfall does.
    ( while :; do c spectrum >/dev/null; sleep 2; done ) &
    KEEP=$!
    PIDS="$PIDS $KEEP"
    [ "$(val A status.rf_center_hz)" = 437000000 ] ||
        fail "rf_center_hz during the scan: $(val A status.rf_center_hz)"
    [ "$(val A status.tx_inhibit_reason)" = scan ] ||
        fail "tx_inhibit_reason: $(val A status.tx_inhibit_reason)"
    [ "$(val A status.scan)" = 1 ] || fail "status.scan"
    c tx on 2>&1 | grep -q 'error: the receiver scans' ||
        fail "tx on must be refused during the scan"
    c freq 437050000 2>&1 | grep -q error || fail "freq must be refused"
    c spectrum | grep -q '^spectrum.center_hz=437100000$' ||
        fail "spectrum centre during the scan"
    later A 2
    out=$(c spectrum 0)
    n=$(echo "$out" | grep -c '^specrow ')
    check "spectrum rows" "$n" -ge 4
    echo "$out" | grep '^specrow ' | head -n 1 |
        grep -Eq ' center_hz=437100000 max=[0-9a-f]{512} avg=[0-9a-f]{512}$' ||
        fail "specrow format"
    seq=$(echo "$out" | sed -n 's/^spectrum.seq=//p')
    # Since seq: exactly the rows made after the first call, none of the
    # rows it had. A row takes 250 ms of station time, so under load more
    # than one can come between the two calls (two did once on a loaded
    # PC), and the count alone does not tell.
    out=$(c spectrum "$seq")
    seq2=$(echo "$out" | sed -n 's/^spectrum.seq=//p')
    rows=$(echo "$out" | sed -n 's/^specrow seq=\([0-9]*\) .*/\1/p' | tr '\n' ' ')
    want=""
    i=$((seq + 1))
    [ "$i" -gt "$((seq2 - 7))" ] || i=$((seq2 - 7))     # the last 8 rows are kept
    while [ "$i" -le "$seq2" ]; do want="$want$i "; i=$((i + 1)); done
    if [ "$rows" = "$want" ]; then
        echo "ok: since $seq: rows '$rows'"
    else
        fail "since $seq: rows '$rows', want the rows after it up to $seq2: '$want'"
    fi
    # B transmits, but A hears nothing during the scan
    r0=$(val A mac.rx_data)
    later A 3
    check "A decodes nothing during the scan" "$(val A mac.rx_data)" -eq "$r0"
    # a recording with a retune in it
    c rec start test | grep -q '^rec.active=1$' || fail "rec start"
    later A 2
    c scan 437125000 >/dev/null
    later A 2
    out=$(c rec stop)
    echo "$out" | grep -q '^rec.active=0$' || fail "rec stop"
    p=$(echo "$out" | sed -n 's/^rec.path=//p')
    check "recording of about 4 s (bytes / 1000)" \
        "$(( $(stat -c %s "$p") / 1000 ))" -ge 3500
    python3 -c 'import json, sys; d = json.load(open(sys.argv[1]));
assert [c["core:frequency"] for c in d["captures"]] == [437100000, 437125000]' \
        "${p%.sigmf-data}.sigmf-meta" || fail "recording description"
    # the watchdog: no scan or spectrum command for 10 s
    kill "$KEEP" 2>/dev/null
    later A 12
    [ "$(val A scan.active)" = 0 ] || fail "watchdog: still scanning"
    grep -q 'scan: receiver back at 437000000 Hz (watchdog)' "$DIR/A.log" ||
        fail "watchdog log line"
    c tx on >/dev/null || fail "tx on after the scan"
    later A 3
    check "A decodes again" "$(val A mac.rx_data)" -gt "$r0"
    ;;
rxsleep)
    # RX sleep ([radio] rx_sleep): with the transmitter off and nothing
    # else that needs samples, A leaves the medium and the helper gets
    # "mute"; the control socket answers and the station clock goes on.
    # rx listen, the spectrum and tx on wake it, each with "unmute" and a
    # new verdict of the busy detector a few seconds later (also a busy
    # one: the question of a user interface after the wake), and A
    # sleeps again 2 s after the last hold. C has active = always (the
    # listener of a field test) and never sleeps. A stops at once while
    # it sleeps.
    cat >"$DIR/helper.sh" <<'HELPER'
#!/bin/sh
echo ready
while read -r line; do
    echo "$line" >>"$1"
    case "$line" in
    active*) set -- "$1" $line; echo "ok charger=none mode=auto active=$3" ;;
    *) echo ok ;;
    esac
done
HELPER
    chmod +x "$DIR/helper.sh"
    lines() { grep -c "$2" "$DIR/$1.req" 2>/dev/null || true; }
    # wait_rx STATION STATE SECONDS: wall clock, the station clock of a
    # sleeping station is not a medium clock
    wait_rx() {
        i=0
        while [ "$(val "$1" rx.state)" != "$2" ] && [ $i -lt $(($3 * 10)) ]; do
            sleep 0.1
            i=$((i + 1))
        done
        [ "$(val "$1" rx.state)" = "$2" ] || fail "$1: rx.state not $2 after $3 s ($(val "$1" rx.state), hold $(val "$1" rx.hold))"
    }
    # verdict STATION SECONDS: until busy.state is not unknown or SECONDS
    # of station time have passed; prints the station seconds it took.
    # Station time: under the sanitizers of a loaded CI runner fartd runs
    # at about 0.4 x real time, and the detector counts samples.
    verdict() {
        t0=$(now_s "$1"); i=0
        while [ "$(val "$1" busy.state)" = unknown ] && [ $i -lt 1200 ]; do
            t=$(now_s "$1")
            [ -n "$t" ] && [ "$t" -ge $((t0 + $2)) ] && break
            sleep 0.1
            i=$((i + 1))
        done
        echo $(($(now_s "$1") - t0))
    }
    chctl() { "$CHANNELD" ctl "$DIR/m.sock.ctl" "$@" >/dev/null; }
    medium
    station A 1 -o sim_helper=yes -o "ctl_cmd=$DIR/helper.sh $DIR/A.req" \
        -o radio.rx_sleep=yes -o safety.tx_enable=no
    station B 2 -T 1,5,100
    station C 3 -o radio.rx_sleep=yes -o radio.active=always \
        -o safety.tx_enable=no
    wait_time B 3
    wait_rx A asleep 6
    check "A: the helper got mute" "$(lines A '^mute$')" -eq 1
    check "A: rx.mute" "$(val A rx.mute)" -eq 1
    [ "$(val A rx.hold)" = - ] || fail "A: rx.hold asleep: $(val A rx.hold)"
    [ "$(val A status.rx_state)" = asleep ] || fail "A: status.rx_state"
    [ "$(val A busy.state)" = unknown ] || fail "A: busy.state asleep: $(val A busy.state)"
    "$CHANNELD" ctl "$DIR/m.sock.ctl" stats 2>/dev/null | grep -q ', 2 stations$' ||
        fail "A did not leave the medium"
    r0=$(val A mac.rx_data); t0=$(now_s A)
    sleep 3
    check "A decodes nothing while it sleeps" "$(val A mac.rx_data)" -eq "$r0"
    check "A: the station clock goes on" "$(now_s A)" -ge $((t0 + 2))
    [ "$(val C rx.state)" = awake ] || fail "C sleeps with active = always"
    check "C: no sleep" "$(val C rx.sleeps)" -eq 0
    [ "$(val C rx.hold)" = always ] || fail "C: rx.hold $(val C rx.hold)"
    # rx listen: awake at once, a verdict within a few seconds (the
    # listen is long: it counts wall time, the detector station time)
    "$FARTCTL" -s "$DIR/A.ctl" --raw rx listen 20 | grep -q '^rx.state=awake$' ||
        fail "rx listen: not awake in the answer"
    check "A: unmute" "$(lines A '^unmute$')" -eq 1
    [ "$(val A rx.hold)" = listen ] || fail "A: rx.hold $(val A rx.hold)"
    n=$(verdict A 8)
    [ "$(val A busy.state)" = clear ] || fail "A after the wake: busy.state $(val A busy.state)"
    check "A: first verdict after the wake (station seconds)" "$n" -le 5
    "$FARTCTL" -s "$DIR/A.ctl" --raw rx listen 1 >/dev/null
    wait_rx A asleep 12
    check "A: asleep again, second sleep" "$(val A rx.sleeps)" -eq 2
    # a busy channel after the wake: the foreign signal of the medium
    # belongs to the connection, so it is set after the join
    "$FARTCTL" -s "$DIR/A.ctl" --raw rx listen 30 >/dev/null
    chctl station A qrm_kind=fm qrm_dbfs=-45 qrm_offset_hz=10000
    n=$(verdict A 8)
    [ "$(val A busy.state)" = busy ] || fail "A, FM signal after the wake: busy.state $(val A busy.state)"
    check "A: busy verdict after the wake (station seconds)" "$n" -le 5
    "$FARTCTL" -s "$DIR/A.ctl" --raw rx listen 1 >/dev/null
    chctl station A qrm_dbfs=none
    # the spectrum of a waterfall keeps it awake
    "$FARTCTL" -s "$DIR/A.ctl" --raw spectrum >/dev/null
    wait_rx A awake 3
    i=0
    while [ $i -lt 8 ]; do
        "$FARTCTL" -s "$DIR/A.ctl" --raw spectrum >/dev/null
        sleep 1
        i=$((i + 1))
    done
    [ "$(val A rx.state)" = awake ] || fail "A sleeps while the spectrum is read"
    out=$("$FARTCTL" -s "$DIR/A.ctl" --raw spectrum 0)
    check "spectrum rows after the wake" "$(echo "$out" | grep -c '^specrow ')" -ge 4
    wait_rx A asleep 10
    # the transmitter switch: awake, A decodes B, asleep after tx off
    s0=$(val A rx.sleeps)
    "$FARTCTL" -s "$DIR/A.ctl" --raw tx on >/dev/null
    wait_rx A awake 3
    [ "$(val A rx.hold)" = tx ] || fail "A: rx.hold with tx on: $(val A rx.hold)"
    r0=$(val A mac.rx_data)
    later A 6
    check "A decodes B with the transmitter on" "$(val A mac.rx_data)" -gt "$r0"
    "$FARTCTL" -s "$DIR/A.ctl" --raw tx off >/dev/null
    wait_rx A asleep 6
    check "A: one more sleep" "$(val A rx.sleeps)" -eq $((s0 + 1))
    check "A: the helper got as many unmute as mute - 1" \
        "$(lines A '^unmute$')" -eq $(($(lines A '^mute$') - 1))
    # rx listen refuses a wrong time
    "$FARTCTL" -s "$DIR/A.ctl" --raw rx listen 61 2>&1 | grep -q error ||
        fail "rx listen 61 not refused"
    # a stop while asleep
    t=$(date +%s)
    "$FARTCTL" -s "$DIR/A.ctl" --raw quit >/dev/null
    i=0
    while kill -0 "$PID_A" 2>/dev/null && [ $i -lt 50 ]; do
        sleep 0.1
        i=$((i + 1))
    done
    kill -0 "$PID_A" 2>/dev/null && fail "A did not stop while asleep"
    check "A stopped within 3 s" "$(($(date +%s) - t))" -le 3
    ;;
roles)
    # Roles on one channel: an open hotspot H with its client C, and two
    # peers P and Q. The peers exchange data with each other, the client
    # with its hotspot, and no station takes data of the other side.
    medium
    station H 1 -o role=hotspot -o open=yes -o network_name=E2E-NET \
        -o ipv4_pool=10.73.0.10-10.73.0.20 -o beacon_mode=periodic
    station C 2 -o role=client -o net.ipv4=none
    station P 3
    station Q 4
    wait_val C assoc.state associated H 20
    T0=$(now_s H)
    check "C is associated" "$(val C assoc.state)" = associated
    wait_time H $((T0 + 3)) # the fast HELLO of C after its ACCEPT
    # neighbour STATION ADDR ROLE PARTNER
    neighbour() {
        "$FARTCTL" -s "$DIR/$1.ctl" --raw neighbours |
            grep -q "^neighbour addr=$2 .* role=$3 partner=$4\$" ||
            fail "$1 does not list $2 with role=$3 partner=$4"
    }
    neighbour P 0x0001 hotspot 0
    neighbour P 0x0002 client 0
    neighbour P 0x0004 peer 1
    neighbour C 0x0001 hotspot 1
    neighbour C 0x0003 peer 0
    neighbour H 0x0002 client 1
    neighbour H 0x0003 peer 0
    # unicast for a station of the other side: the MAC refuses it
    "$FARTCTL" -s "$DIR/C.ctl" traffic 3,4,84,8 >/dev/null
    "$FARTCTL" -s "$DIR/P.ctl" traffic 2,4,84,8 >/dev/null
    "$FARTCTL" -s "$DIR/Q.ctl" traffic 3,4,84,8,echo >/dev/null
    wait_time H $((T0 + 7))
    check "C refused its MSDUs for P" "$(val C mac.tx_not_partner)" -ge 8
    check "P refused its MSDUs for C" "$(val P mac.tx_not_partner)" -ge 8
    check "the peers exchanged data" "$(val Q test.echo_rx)" -eq 8
    check "P took the MSDUs of Q only" "$(val P test.rx)" -eq 8
    check "C took nothing" "$(val C test.rx)" -eq 0
    # A broadcast of the client: its hotspot takes it, the peers drop
    # it. A broadcast has no ACK, so one that meets a HELLO is lost.
    R0=$(val P mac.rx_not_partner); RQ=$(val Q mac.rx_not_partner)
    "$FARTCTL" -s "$DIR/C.ctl" traffic broadcast,4,84,8 >/dev/null
    wait_time H $((T0 + 12))
    check "H took the broadcasts of C" "$(val H test.rx)" -ge 6
    check "P took no MSDU of C" "$(val P test.rx)" -eq 8
    check "P dropped the broadcasts of C" "$(( $(val P mac.rx_not_partner) - R0 ))" -ge 6
    check "Q dropped the broadcasts of C" "$(( $(val Q mac.rx_not_partner) - RQ ))" -ge 6
    ;;
netsel)
    # Choice of the network: two open hotspots, NET-A (H1, address 1) and
    # NET-B (H2, address 5), and a client that wants NET-B. Then the
    # operator switches it to NET-A at run time.
    medium
    station H1 1 -o role=hotspot -o open=yes -o network_name=NET-A \
        -o ipv4_pool=10.73.0.10-10.73.0.20 -o beacon_mode=periodic
    station H2 5 -o role=hotspot -o open=yes -o network_name=NET-B \
        -o ipv4_pool=10.73.0.30-10.73.0.40 -o beacon_mode=periodic
    station C 2 -o role=client -o net.ipv4=none -o network=NET-B
    wait_val C assoc.state associated H1 20
    check "C joined NET-B" "$(val C assoc.hotspot)" = 0x0005
    check "C wants NET-B" "$(val C assoc.network_want)" = NET-B
    check "C got an address of NET-B" "$(val C assoc.ipv4)" = 10.73.0.30/24
    nets=$("$FARTCTL" -s "$DIR/C.ctl" --raw networks)
    echo "$nets" | grep -q '^network addr=0x0001 callsign=N0CALL name=NET-A closed=0 .* selected=0 ' ||
        fail "C does not list NET-A"
    echo "$nets" | grep -q '^network addr=0x0005 callsign=N0CALL name=NET-B closed=0 uplink=0 offer=ipv4 .* selected=1 ' ||
        fail "C does not list NET-B as selected"
    "$FARTCTL" -s "$DIR/H1.ctl" network NET-B 2>&1 | grep -q 'not a client' ||
        fail "a hotspot took the command network"
    T0=$(now_s H1)
    "$FARTCTL" -s "$DIR/C.ctl" --raw network NET-A | grep -q '^assoc.network_want=NET-A$' ||
        fail "network NET-A"
    wait_val C assoc.hotspot 0x0001 H1 $((T0 + 15))
    wait_val C assoc.state associated H1 $((T0 + 15))
    check "C joined NET-A" "$(val C assoc.hotspot)" = 0x0001
    check "C got an address of NET-A" "$(val C assoc.ipv4)" = 10.73.0.10/24
    check "C ended one association" "$(val C assoc.disassociated)" -eq 1
    "$FARTCTL" -s "$DIR/C.ctl" --raw network any | grep -q '^assoc.network_want=any$' ||
        fail "network any"
    later H1 2
    check "C stays with NET-A" "$(val C assoc.hotspot)" = 0x0001
    ;;
burstlog)
    # Burst log ([test] burst_log and "burstlog"): A sends 40 broadcast
    # test MSDUs that B logs, then 20 more while the link is cut. Every
    # line has all 49 columns; A logs all 60 bursts with their header, B
    # the first 40 with the header and the bytes that A sent and none of
    # the others. A writes files of 16 KiB and keeps nine older ones.
    medium
    station A 1 -o test.burst_log="$DIR/A.blog" -o test.burst_log_max_mb=0.015625 \
        -o test.burst_log_files=9
    # B sends no HELLO during the test: a broadcast is not repeated, and
    # one that overlaps a burst of B is lost
    station B 2 -o hello_interval_ms=600000
    wait_time A 3
    "$FARTCTL" -s "$DIR/B.ctl" --raw burstlog "$DIR/B.blog" nobytes |
        grep -q '^burstlog.bytes=0$' || fail "burstlog on B without bytes"
    "$FARTCTL" -s "$DIR/B.ctl" --raw burstlog "$DIR/B.blog" bytes |
        grep -q '^burstlog.bytes=1$' || fail "burstlog on B again, with bytes"
    "$FARTCTL" -s "$DIR/B.ctl" burstlog "$DIR/B.blog" maybe 2>&1 |
        grep -q "error: burstlog PATH" || fail "burstlog with a bad word"
    "$FARTCTL" -s "$DIR/A.ctl" traffic broadcast,10,300,40 >/dev/null
    later A 6
    "$CHANNELD" ctl "$DIR/m.sock.ctl" link 'A <-> B' gain_db=none for_ms=4000 >/dev/null ||
        fail "fart-channeld ctl link"
    "$FARTCTL" -s "$DIR/A.ctl" traffic broadcast,10,300,20 >/dev/null
    later A 4
    for s in A B; do
        "$FARTCTL" -s "$DIR/$s.ctl" --raw burstlog off |
            grep -q '^burstlog.active=0$' || fail "burstlog off on $s"
    done
    part=$("$FARTCTL" -s "$DIR/A.ctl" --raw burstlog | sed -n 's/^burstlog.part=//p')
    check "A filled at least two files" "${part:-0}" -ge 2
    [ -f "$DIR/A.blog.$part" ] && [ ! -f "$DIR/A.blog.$((part + 1))" ] ||
        fail "A has the files A.blog.1 to A.blog.$part"
    : >"$DIR/A.all"
    for k in $(seq "$part" -1 0); do
        f=$DIR/A.blog; [ "$k" -gt 0 ] && f=$DIR/A.blog.$k
        check "$(basename "$f") is at most 16 KiB" "$(wc -c <"$f")" -le 16384
        head -n 1 "$f" | grep -q "^# fart-burstlog 3 station=0x0001 .* part=$((part - k)) " ||
            fail "first line of $f"
        grep -v '^#' "$f" | grep -v '^kind' >>"$DIR/A.all"
    done
    for f in "$DIR/A.all" "$DIR/B.blog"; do
        bad=$(awk -F '\t' '!/^#/ && NF != 49' "$f" | wc -l)
        check "every line of $(basename "$f") has 49 columns" "$bad" -eq 0
    done
    # columns: 1 kind, 8 hdr, 9 train, 10 nerr, 11 chan_row, 12 chan_src,
    # 17 crc, 27 why, 33 test, 34 test_seq, 35 test_ok, 36 fnv64, 49 mpdu
    check "A logged its 60 test bursts" "$(awk -F '\t' \
        '$1 == "tx" && $33 == "ftst" && $35 == 1 && $8 != "-"' "$DIR/A.all" |
        wc -l)" -eq 60
    check "B decoded the first 40" "$(awk -F '\t' '$1 == "rx" && $17 == 1 &&
        $33 == "ftst" && $35 == 1 && $34 < 40 && $9 == "cold" && $10 <= 9' \
        "$DIR/B.blog" | wc -l)" -eq 40
    check "B got none during the cut" "$(awk -F '\t' '$1 == "rx" &&
        $33 == "ftst" && $34 >= 40' "$DIR/B.blog" | wc -l)" -eq 0
    a=$(awk -F '\t' '$1 == "tx" && $34 == 7 { print $8, $36, $49 }' "$DIR/A.all")
    b=$(awk -F '\t' '$1 == "rx" && $34 == 7 { print $8, $36, $49 }' "$DIR/B.blog")
    [ -n "$a" ] && [ "$a" = "$b" ] || fail "MSDU 7: A sent '$a', B got '$b'"
    head -n 1 "$DIR/B.blog" | grep -q '^# fart-burstlog 3 station=0x0002 .* backend=virtual ' ||
        fail "first line of the burst log of B"
    ;;
*)
    echo "unknown scenario '$SCEN'" >&2
    exit 2
    ;;
esac

[ "$FAILS" -eq 0 ] && echo "e2e $SCEN: ok"
exit "$FAILS"
