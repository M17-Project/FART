#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Node addresses end to end: fart-channeld in real-time mode and fartd
# processes without TUN, as in run_e2e.sh. Two stations start with the
# same node address and must end with two addresses and a working link.
#
#   run_addr.sh BUILD_DIR auto|hidden|fixed|copy
#
#   auto    N0CABH and N0CATJ have the same callsign hash (0x87A9). Both
#           start with address = auto. One moves, its new address is in
#           its address_file and it keeps it over a restart. The IPv4
#           address (ipv4 = auto) follows the node address.
#   hidden  the same two stations do not hear each other. A third
#           station hears both and reports the conflict.
#   fixed   two stations with the same configured address: both show the
#           conflict and stay. "fartctl address new" on one ends it.
#   copy    two stations with one callsign and address = auto (a copied
#           configuration), seeds 1 and 2: one moves.
set -u

BUILD=${1:?usage: run_addr.sh BUILD_DIR SCENARIO}
SCEN=${2:?usage: run_addr.sh BUILD_DIR SCENARIO}
CHANNELD=$BUILD/tools/channeld/fart-channeld
FARTD=$BUILD/src/daemon/fartd
FARTCTL=$BUILD/tools/fartctl/fartctl
PROFILE=8
RATE=250000
DUP=0x87a9

for b in "$CHANNELD" "$FARTD" "$FARTCTL"; do
    [ -x "$b" ] || { echo "FAIL: $b is missing" >&2; exit 1; }
done

DIR=$(mktemp -d "${TMPDIR:-/tmp}/fart-addr.XXXXXX") || exit 1
PIDS=""
FAILS=0

cleanup() {
    for p in $PIDS; do kill "$p" 2>/dev/null; done
    wait 2>/dev/null
    if [ "$FAILS" -ne 0 ]; then
        for f in "$DIR"/*.log; do
            echo "---- $f (last lines)" >&2
            tail -n 25 "$f" >&2
        done
    fi
    rm -rf "$DIR"
}
trap cleanup EXIT
trap 'exit 1' INT TERM

fail() {
    echo "FAIL: $*" >&2
    FAILS=$((FAILS + 1))
}

val() {
    "$FARTCTL" -s "$DIR/$1.ctl" --raw all 2>/dev/null |
        sed -n "s/^$2=//p" | head -n 1
}

check() {
    if [ -z "$2" ] || [ -z "$4" ] || ! [ "$2" "$3" "$4" ]; then
        fail "$1: '$2' $3 '$4'"
    else
        echo "ok: $1 ($2 $3 $4)"
    fi
}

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

# later STATION SECONDS: until the clock of the station is SECONDS further
later() {
    t=$(val "$1" status.time_s)
    wait_time "$1" $(( ${t%.*} + 1 + $2 ))
}

# station NAME CALLSIGN ADDRESS SEED [fartd options...]
station() {
    name=$1; call=$2; addr=$3; seed=$4; shift 4
    nice -n 19 "$FARTD" -n "$name" -g "$call" -a "$addr" -s "$DIR/m.sock" \
        -p $PROFILE --no-tun -i auto -C "$DIR/$name.ctl" -S "$seed" -x 120 \
        -o hello_interval_ms=2000 -o address_file="$DIR/$name.addr" \
        -o auth.key="$DIR/$name.key" -o auth.known_keys="$DIR/$name.known_keys" "$@" \
        2>"$DIR/$name.log" &
    PIDS="$PIDS $!"
    eval "PID_$name=$!"
}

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

# ipv4_of 0xHHLL -> 10.73.H.L
ipv4_of() {
    echo "10.73.$(( $1 >> 8 )).$(( $1 & 255 ))"
}

# traffic FROM TO: 20 test MSDUs from FROM to the address of TO arrive
traffic() {
    to=$(val "$2" status.address)
    rx0=$(val "$2" test.rx)
    "$FARTCTL" -s "$DIR/$1.ctl" traffic "$to,10,100,20" >/dev/null
    later "$1" 4
    check "$2 got the 20 MSDUs of $1" $(( $(val "$2" test.rx) - rx0 )) -eq 20
}

# one_moved A B: exactly one of the two left the address DUP
one_moved() {
    a=$(val "$1" status.address); b=$(val "$2" status.address)
    check "$1 and $2 have two addresses" "$a" != "$b"
    if [ "$a" = "$DUP" ]; then KEEP=$1; MOVE=$2; else KEEP=$2; MOVE=$1; fi
    check "$KEEP kept $DUP" "$(val "$KEEP" status.address)" = "$DUP"
    check "$KEEP did not move" "$(val "$KEEP" status.address_moved)" -eq 0
    check "$MOVE moved once" "$(val "$MOVE" status.address_moved)" -eq 1
    check "$MOVE says why" "$(val "$MOVE" status.address_source)" = moved
    check "$KEEP has no conflict left" "$(val "$KEEP" status.address_state)" = ok
    check "$MOVE has no conflict left" "$(val "$MOVE" status.address_state)" = ok
}

case "$SCEN" in
auto)
    medium
    station A N0CABH auto 11
    station B N0CATJ auto 12
    wait_time A 9
    one_moved A B
    new=$(val "$MOVE" status.address)
    # the IPv4 address follows the node address, and the neighbour learns it
    check "$MOVE has the IPv4 address of its node address" \
        "$(val "$MOVE" status.ipv4)" = "$(ipv4_of "$new")/16"
    check "$KEEP has the IPv4 address of $DUP" \
        "$(val "$KEEP" status.ipv4)" = "$(ipv4_of $DUP)/16"
    "$FARTCTL" -s "$DIR/$KEEP.ctl" --raw net |
        grep -q "peer ipv4=$(ipv4_of "$new") addr=$new source=hello" ||
        fail "$KEEP has no IPv4 map entry for the new address of $MOVE"
    check "$KEEP knows one neighbour" "$(val "$KEEP" status.neighbours)" -eq 1
    # names: a station that is heard, the station itself, and a guess
    [ "$MOVE" = A ] && mcall=N0CABH || mcall=N0CATJ
    out=$("$FARTCTL" -s "$DIR/$KEEP.ctl" --raw resolve "$mcall" | tr '\n' ' ')
    case $out in
    *"resolve.source=neighbour resolve.address=$new resolve.ipv4=$(ipv4_of "$new") "*) echo "ok: resolve $mcall" ;;
    *) fail "resolve $mcall on $KEEP: $out" ;;
    esac
    "$FARTCTL" -s "$DIR/$MOVE.ctl" --raw resolve "$mcall" | grep -q '^resolve.source=self$' ||
        fail "resolve of the own callsign"
    out=$("$FARTCTL" -s "$DIR/$KEEP.ctl" --raw resolve n9call | tr '\n' ' ')
    case $out in
    *"resolve.source=guess resolve.address=0x36e0 resolve.ipv4=10.73.54.224 "*) echo "ok: resolve of a station that is not heard" ;;
    *) fail "resolve n9call: $out" ;;
    esac
    traffic A B
    traffic B A
    # the moved address is stored, the address of the callsign is not
    grep -q "^address=$new\$" "$DIR/$MOVE.addr" ||
        fail "$MOVE did not store its new address"
    [ -e "$DIR/$KEEP.addr" ] && fail "$KEEP stored the address of its callsign"
    # restart of the station that moved: it comes back with the stored
    # address, and nobody moves again
    [ "$MOVE" = A ] && { call=N0CABH; seed=31; } || { call=N0CATJ; seed=32; }
    "$FARTCTL" -s "$DIR/$MOVE.ctl" quit >/dev/null
    eval "wait \$PID_$MOVE"
    rm -f "$DIR/$MOVE.ctl"
    station "$MOVE" "$call" auto "$seed"
    later "$KEEP" 8
    check "$MOVE is back with the stored address" \
        "$(val "$MOVE" status.address)" = "$new"
    check "$MOVE says where it is from" \
        "$(val "$MOVE" status.address_source)" = stored
    check "$MOVE did not move again" "$(val "$MOVE" status.address_moved)" -eq 0
    check "$KEEP still has $DUP" "$(val "$KEEP" status.address)" = "$DUP"
    traffic "$KEEP" "$MOVE"
    # back to the address of the callsign by hand: the conflict again,
    # and again one station moves
    out=$("$FARTCTL" -s "$DIR/$MOVE.ctl" --raw address auto 2>&1)
    echo "$out" | grep -q "is the address of" ||
        fail "address auto did not see that $DUP is the address of a neighbour: $out"
    out=$("$FARTCTL" -s "$DIR/$MOVE.ctl" --raw address 0x0042)
    echo "$out" | grep -q '^status.address=0x0042$' || fail "address 0x0042: $out"
    echo "$out" | grep -q '^status.address_mode=fixed$' || fail "address 0x0042: $out"
    later "$KEEP" 4
    check "$MOVE has the fixed IPv4 address" "$(val "$MOVE" status.ipv4)" = 10.73.0.66/16
    traffic "$KEEP" "$MOVE"
    ;;
copy)
    # One callsign on both, seeds 1 and 2 with the names A and B. The MAC
    # seed once mixed the seed and the name in one byte (1 ^ 'A' ==
    # 2 ^ 'B'): both drew one UID, took the frames of the other for their
    # own echo and never saw the conflict.
    medium
    station A N0CABH auto 1
    station B N0CABH auto 2
    wait_time A 9
    one_moved A B
    check "$MOVE saw the conflict" "$(val "$MOVE" mac.addr_conflict)" -ge 1
    traffic A B
    traffic B A
    ;;
hidden)
    # A and B do not hear each other; C hears both
    medium -L 'A <-> B gain_db=none'
    station A N0CABH auto 11
    station B N0CATJ auto 12
    station C N0CALL 7 13
    wait_time C 16
    one_moved A B
    check "C reported the conflict" "$(val C mac.addr_notice_tx)" -ge 1
    check "$MOVE got the report" "$(val "$MOVE" mac.addr_notice_rx)" -ge 1
    check "C knows two neighbours" "$(val C status.neighbours)" -eq 2
    traffic C A
    traffic C B
    traffic A C
    traffic B C
    ;;
fixed)
    # The same seed on both, as in a copied configuration: the callsign
    # goes into the seed of the MAC, so the two still have their own UID
    # (without it this conflict could not be seen).
    medium
    station A N0CABH 0x0100 11
    station B N0CATJ 0x0100 11
    wait_time A 8
    check "A keeps the fixed address" "$(val A status.address)" = 0x0100
    check "B keeps the fixed address" "$(val B status.address)" = 0x0100
    check "A shows the conflict" "$(val A status.address_state)" = conflict
    check "B shows the conflict" "$(val B status.address_state)" = conflict
    check "A names the other station" \
        "$(val A status.address_conflict_with)" = N0CATJ
    check "B names the other station" \
        "$(val B status.address_conflict_with)" = N0CABH
    grep -q "ADDRESS CONFLICT: N0CATJ uses our node address 0x0100" "$DIR/A.log" ||
        fail "A has no warning in its log"
    # the operator of B takes a new random address
    out=$("$FARTCTL" -s "$DIR/B.ctl" --raw address new)
    echo "$out" | grep -q '^status.address_mode=auto$' || fail "address new: $out"
    check "B left the address" "$(val B status.address)" != 0x0100
    check "B has no conflict" "$(val B status.address_state)" != conflict
    later A 9   # 3.5 HELLO intervals of 2 s after the last frame of B
    check "the conflict of A ended" "$(val A status.address_state)" = ok
    check "A knows B" "$(val A status.neighbours)" -eq 1
    traffic A B
    traffic B A
    ;;
*)
    echo "unknown scenario $SCEN" >&2
    exit 1
    ;;
esac

[ "$FAILS" -eq 0 ] && echo "PASS: $SCEN" || echo "FAILED: $SCEN ($FAILS)"
[ "$FAILS" -eq 0 ]
