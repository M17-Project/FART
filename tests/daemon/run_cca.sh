#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Carrier sense under impulsive noise, end to end: fart-channeld in
# free-run mode and two fartd. A sends saturated traffic of 100 byte
# MSDUs to B with profile 1 and the MAC timing of the LinHT (DIFS about
# 18 ms). The receivers have white noise at -73.5 dBFS and Poisson
# pulses of 0.26 ms, 13 dB above it: the battery charger of the LinHT.
# The stations use the random backoff: a false busy block freezes its
# counter and costs a new DIFS, which is the failure that the old carrier
# sense must show. The ordered access loses less to it.
#
#   run_cca.sh BUILD_DIR check
#       the old carrier sense (lowest block as the floor, busy in one
#       block) loses most of the goodput, the new one keeps it
#   run_cca.sh BUILD_DIR measure CCA PULSES_PER_S [SECONDS]
#       print the goodput of one run; CCA is new, old or a fixed
#       threshold in dBFS
#
# Blocks of 16 samples (0.256 ms), as in the measurement on the LinHT;
# BLOCK_LEN=64 in the environment gives the 1.02 ms of platform/linht/configs/fartd.ini.
set -u

BUILD=${1:?usage: run_cca.sh BUILD_DIR check|measure ...}
CMD=${2:?usage: run_cca.sh BUILD_DIR check|measure ...}
CHANNELD=$BUILD/tools/channeld/fart-channeld
FARTD=$BUILD/src/daemon/fartd
FARTCTL=$BUILD/tools/fartctl/fartctl
RATE=62500
NOISE=-73.5
PULSE_DB=-60.5     # 13 dB above the noise
T0=5               # start of the measurement, station time in s
BLOCK_LEN=${BLOCK_LEN:-16} # samples per block; the environment can change it

for b in "$CHANNELD" "$FARTD" "$FARTCTL"; do
    [ -x "$b" ] || { echo "FAIL: $b is missing" >&2; exit 1; }
done

DIR=$(mktemp -d "${TMPDIR:-/tmp}/fart-cca.XXXXXX") || exit 1
PIDS=""

cleanup() {
    for p in $PIDS; do kill "$p" 2>/dev/null; done
    wait 2>/dev/null
    rm -rf "$DIR"
}
trap cleanup EXIT
trap 'exit 1' INT TERM

val() {
    "$FARTCTL" -s "$DIR/$1.ctl" --raw all 2>/dev/null |
        sed -n "s/^$2=//p" | head -n 1
}

wait_time() {
    i=0
    while [ $i -lt 3000 ]; do
        t=$(val "$1" status.time_s)
        [ -n "$t" ] && [ "${t%.*}" -ge "$2" ] && return 0
        sleep 0.1
        i=$((i + 1))
    done
    echo "FAIL: station $1 did not reach t = $2 s" >&2
    return 1
}

# run CCA PULSES_PER_S SECONDS: prints "GOODPUT_BPS BUSY_PERMILLE"
run() {
    cca=$1; pr=$2; secs=$3
    case "$cca" in
    new) opts="" ;;
    old) opts="-o cca_noise_floor=min -o cca_min_busy_us=0" ;;
    *)   opts="-o cca_threshold_dbfs=$cca" ;;
    esac
    rm -f "$DIR"/*.sock "$DIR"/*.ctl
    PIDS=""
    nice -n 19 "$CHANNELD" -s "$DIR/m.sock" -r $RATE -b "$BLOCK_LEN" -m freerun -w 2 \
        -S 1 -n $NOISE -i 0 -q \
        -P "* impulse_rate_hz=$pr impulse_us=260 impulse_dbfs=$PULSE_DB" \
        2>"$DIR/medium.log" &
    PIDS="$PIDS $!"
    i=0
    while [ ! -S "$DIR/m.sock" ] && [ $i -lt 100 ]; do
        sleep 0.05
        i=$((i + 1))
    done
    for s in A:1 B:2; do
        n=${s%:*}; a=${s#*:}
        tr=""
        [ "$n" = A ] && tr="-T 2,0,100"
        # shellcheck disable=SC2086
        nice -n 19 "$FARTD" -n "$n" -g N0CALL -a "$a" -s "$DIR/m.sock" \
            -p 1 --no-tun -i "10.73.0.$a/24" -C "$DIR/$n.ctl" -S "$a" \
            -o auth.key="$DIR/$n.key" -o auth.known_keys="$DIR/$n.known_keys" \
            -x $((T0 + secs + 30)) -o hello_interval_ms=5000 \
            -o turnaround_us=3500 -o phy_rx_latency_us=10000 \
            -o agg_max_frames=1 -o access=random $tr $opts 2>"$DIR/$n.log" &
        PIDS="$PIDS $!"
    done
    wait_time B $T0 || return 1
    r0=$(val B test.rx_bytes); t0=$(val B status.time_s)
    b0=$(val A phy.blocks_cca_busy); n0=$(val A phy.blocks)
    wait_time B $((T0 + secs)) || return 1
    r1=$(val B test.rx_bytes); t1=$(val B status.time_s)
    b1=$(val A phy.blocks_cca_busy); n1=$(val A phy.blocks)
    for p in $PIDS; do kill "$p" 2>/dev/null; done
    wait 2>/dev/null
    PIDS=""
    awk -v r0="$r0" -v r1="$r1" -v t0="$t0" -v t1="$t1" -v b0="$b0" \
        -v b1="$b1" -v n0="$n0" -v n1="$n1" 'BEGIN {
        printf "%.0f %.1f\n", 8 * (r1 - r0) / (t1 - t0),
               1000 * (b1 - b0) / (n1 - n0) }'
}

case "$CMD" in
measure)
    out=$(run "${3:?CCA}" "${4:?PULSES_PER_S}" "${5:-20}") || exit 1
    set -- $out
    echo "goodput $1 bit/s, A busy in $2 per mille of its blocks"
    ;;
check)
    FAILS=0
    clean=$(run new 0 10) || exit 1
    new=$(run new 61 10) || exit 1
    old=$(run old 61 10) || exit 1
    echo "no pulses, new CCA: goodput ${clean% *} bit/s (busy ${clean#* } per mille)"
    echo "61 pulses/s, new CCA: goodput ${new% *} bit/s (busy ${new#* } per mille)"
    echo "61 pulses/s, old CCA: goodput ${old% *} bit/s (busy ${old#* } per mille)"
    # The busy count of A includes the ACK bursts of B (PHY carrier sense).
    if [ "${new% *}" -lt $(( ${clean% *} * 90 / 100 )) ]; then
        echo "FAIL: the new carrier sense loses goodput to the pulses" >&2
        FAILS=$((FAILS + 1))
    fi
    if [ "${old% *}" -gt $(( ${clean% *} * 60 / 100 )) ]; then
        echo "FAIL: the old carrier sense did not show the failure" >&2
        FAILS=$((FAILS + 1))
    fi
    [ "$FAILS" -eq 0 ] && echo "cca check: ok"
    exit "$FAILS"
    ;;
*)
    echo "unknown command '$CMD'" >&2
    exit 2
    ;;
esac
