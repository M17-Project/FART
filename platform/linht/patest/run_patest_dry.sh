#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# fart-pa-test end to end on the PC: the real runner and the real fartd on
# the virtual medium (fart-channeld). The virtual backend runs no RF path
# helper, so this checks the runner, the configuration that fartd
# accepts, the level table and the logs. A short dry schedule:
# the runner must finish, and no configuration may allow the PA.
#
#   run_patest_dry.sh BUILD_DIR SOURCE_DIR
set -u
BUILD=${1:?usage: run_patest_dry.sh BUILD_DIR SOURCE_DIR}
SRC=${2:?usage: run_patest_dry.sh BUILD_DIR SOURCE_DIR}
CHANNELD=$BUILD/tools/channeld/fart-channeld
FARTD=$BUILD/src/daemon/fartd
RUNNER=$BUILD/platform/linht/patest/fart-pa-test
for b in "$CHANNELD" "$FARTD" "$RUNNER"; do
    [ -x "$b" ] || { echo "FAIL: $b is missing" >&2; exit 1; }
done
DIR=$(mktemp -d "${TMPDIR:-/tmp}/fart-patest.XXXXXX") || exit 1
PIDS=""
FAILS=0
cleanup() {
    for p in $PIDS; do kill "$p" 2>/dev/null; done
    wait 2>/dev/null
    if [ "$FAILS" -ne 0 ]; then
        tail -n 40 "$DIR/runner.out" >&2
        tail -n 20 "$DIR"/log/*/fartd.log >&2
    fi
    [ -n "${KEEP:-}" ] && echo "kept $DIR" >&2 || rm -rf "$DIR"
}
trap cleanup EXIT
trap 'exit 1' INT TERM
fail() { echo "FAIL: $*" >&2; FAILS=$((FAILS + 1)); }

# PATEST_TAP=FILE keeps the I/Q of the medium, PATEST_ARGS adds options of
# fart-pa-test.
nice -n 19 "$CHANNELD" -s "$DIR/m.sock" -r 62500 -m realtime -n -60 -i 0 -q \
    ${PATEST_TAP:+-t "$PATEST_TAP"} \
    2>"$DIR/medium.log" &
PIDS="$PIDS $!"
i=0
while [ ! -S "$DIR/m.sock" ] && [ $i -lt 100 ]; do sleep 0.05; i=$((i + 1)); done
[ -S "$DIR/m.sock" ] || { fail "fart-channeld did not start"; exit 1; }

cat >"$DIR/base.ini" <<EOI
[station]
name = revc
callsign = N5CALL
address = 0x0001
[radio]
backend = virtual
medium = $DIR/m.sock
[net]
tun = no
EOI
nice -n 19 "$RUNNER" --mode dry \
    --base "$DIR/base.ini" --fartd "$FARTD" --helper /bin/false \
    --pa-safe /bin/true --chargerd none --cpu-temp none --run-dir "$DIR/run" \
    --log-dir "$DIR/log" --steps -15.5:-9,-13.5:-9 --extra none \
    --train 2 --rate 10 --pause 1 --sync 2 --gap 6 --id 2 \
    --power-bursts 1 ${PATEST_ARGS:-} >"$DIR/runner.out" 2>&1
rc=$?
[ $rc -eq 0 ] || fail "runner exit $rc"
L=$(ls -d "$DIR"/log/*-dry 2>/dev/null | head -n 1)
[ -n "$L" ] || { fail "no log directory"; exit 1; }
n=$(($(wc -l <"$L/steps.csv") - 1))
[ "$n" -eq 4 ] || fail "$n step rows, expected 4"
grep -q '"type":"safe_exit"' "$L/events.jsonl" || fail "no safe exit event"
grep -q '"state":"done"' "$DIR/run/status.json" || fail "status not done"
grep -q '^pa_allow = yes' "$L"/fartd-run*.ini && fail "pa_allow in a dry run"
grep '^levels' "$L"/fartd-run*.ini | grep -q ':1:' && fail "a PA level"
grep -q '"type":"stop"' "$L/events.jsonl" && fail "the test stopped"
grep -q -- '--pa-allow' "$L"/fartd-run*.ini && fail "--pa-allow in a dry run"
awk -F, 'NR > 1 && $13 < 1 { bad = 1 } END { exit bad }' "$L/steps.csv" ||
    fail "a step without bursts"
[ "$FAILS" -eq 0 ] && echo "patest dry run: ok ($n steps)"
exit $FAILS
