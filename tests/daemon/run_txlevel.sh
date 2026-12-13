#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The TX level over a restart ([txpower] index = last), end to end: one
# fartd on the virtual medium, restarted with different limits.
#
#   run_txlevel.sh BUILD_DIR
#
# The chosen level (fartctl txpower N) is in level_file and is the start
# level of the next fartd. A start with a lower limit (pa_max_drive_db,
# pa_allow = no) takes the highest allowed level below it and says why,
# and the file keeps the choice, so the level comes back with the limit.
# A numeric index neither reads nor writes the file.
set -u

BUILD=${1:?usage: run_txlevel.sh BUILD_DIR}
CHANNELD=$BUILD/tools/channeld/fart-channeld
FARTD=$BUILD/src/daemon/fartd
FARTCTL=$BUILD/tools/fartctl/fartctl
LEVELS="est:0:-7.5:-9:no, est:0:-7.5:0:no, 20:1:-23.5:-9:yes, 30:1:-17.5:-6:yes, 33:1:-11.5:-9:yes, 34.8:1:-9.5:-9:yes"

for b in "$CHANNELD" "$FARTD" "$FARTCTL"; do
    [ -x "$b" ] || { echo "FAIL: $b is missing" >&2; exit 1; }
done

DIR=$(mktemp -d "${TMPDIR:-/tmp}/fart-txlevel.XXXXXX") || exit 1
PIDS=""
FAILS=0
PID_A=""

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
    "$FARTCTL" -s "$DIR/A.ctl" --raw txpower 2>/dev/null |
        sed -n "s/^$1=//p" | head -n 1
}

is() {
    if [ "$2" = "$3" ]; then
        echo "ok: $1 ($2)"
    else
        fail "$1: '$2', expected '$3'"
    fi
}

nice -n 19 "$CHANNELD" -s "$DIR/m.sock" -r 62500 -m realtime -S 1 -n -70 -i 0 -q \
    2>"$DIR/medium.log" &
PIDS="$PIDS $!"
i=0
while [ ! -S "$DIR/m.sock" ] && [ $i -lt 100 ]; do
    sleep 0.05
    i=$((i + 1))
done
[ -S "$DIR/m.sock" ] || { fail "fart-channeld did not start"; exit 1; }

# start [fartd options...]: a new fartd A (the old one ends first)
start() {
    stop
    : > "$DIR/A.log"
    nice -n 19 "$FARTD" -n A -g N0TEST -a 0x0001 -s "$DIR/m.sock" -p 1 --no-tun \
        -C "$DIR/A.ctl" -S 7 -o auth.key="$DIR/A.key" \
        -o auth.known_keys="$DIR/A.known_keys" -o radio.tx_level=0.5 -o "txpower.levels=$LEVELS" \
        -o txpower.pa_off_loss_db=53 -o txpower.pa_allow=yes \
        -o txpower.index=last -o "txpower.level_file=$DIR/level" "$@" \
        2>"$DIR/A.log" &
    PID_A=$!
    PIDS="$PIDS $PID_A"
    i=0
    while [ -z "$(val txpower.index)" ] && [ $i -lt 100 ]; do
        sleep 0.05
        i=$((i + 1))
    done
    [ -n "$(val txpower.index)" ] || { fail "fartd did not start: $*"; exit 1; }
}

stop() {
    [ -n "$PID_A" ] || return 0
    kill "$PID_A" 2>/dev/null
    wait "$PID_A" 2>/dev/null
    PID_A=""
}

choose() {
    r=$("$FARTCTL" -s "$DIR/A.ctl" --raw txpower "$1" 2>&1)
    case $r in
    *error*) fail "txpower $1: $r" ;;
    esac
}

stored() {
    sed -n 's/^index=//p' "$DIR/level" 2>/dev/null
}

# first start, nothing stored: level 0
start
is "first start" "$(val txpower.index) $(val txpower.start)" "0 default"
[ ! -e "$DIR/level" ] || fail "the start wrote level_file"

# 2 W chosen: stored, the start level of the next fartd
choose 4
is "stored after the choice" "$(stored)" "4"
start
is "restart on the chosen level" "$(val txpower.index) $(val txpower.name) $(val txpower.start)" \
    "4 2W stored"

# 3 W with the drive limit raised
start -o txpower.pa_max_drive_db=-18.5
choose 5
is "3 W chosen" "$(val txpower.index) $(stored)" "5 5"
# the default limit again: 2 W, and the log says why
start
is "3 W above pa_max_drive_db: 2 W" "$(val txpower.index) $(val txpower.start)" "4 limited"
grep -q "stored level 3W is not allowed now (drive above txpower pa_max_drive_db), 2W instead" \
    "$DIR/A.log" || fail "no reason in the log: $(grep txpower "$DIR/A.log" | head -3)"
# the PA lock closed: the strongest level without the PA
start -o txpower.pa_allow=no
is "PA lock closed: b+9" "$(val txpower.index) $(val txpower.pa) $(val txpower.start)" "1 0 limited"
is "the file keeps the choice" "$(stored)" "5"
# the limit raised again: 3 W is back
start -o txpower.pa_max_drive_db=-18.5
is "3 W back with the limit" "$(val txpower.index) $(val txpower.start)" "5 stored"

# a numeric index (the tools that make their own fartd.ini): no file
start -o txpower.index=2
is "numeric index" "$(val txpower.index) $(val txpower.start)" "2 config"
choose 3
is "numeric index stores nothing" "$(stored)" "5"
stop

echo "txlevel: $FAILS failures"
[ "$FAILS" -eq 0 ]
