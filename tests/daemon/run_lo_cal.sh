#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# TX DC calibration (scripts/phy/lo-cal.py) on the virtual medium: the
# medium gives station A an LO leakage (and a small I/Q imbalance and a
# carrier offset), station B measures the carrier of A in each burst, and
# the script steps the TX DC correction of A until the carrier is gone.
# Real-time medium (the script waits for frames in wall time), no TUN, no
# privileges.
#
#   run_lo_cal.sh BUILD_DIR SOURCE_DIR coherent|search
set -u

BUILD=${1:?usage: run_lo_cal.sh BUILD_DIR SOURCE_DIR MODE}
SRC=${2:?usage: run_lo_cal.sh BUILD_DIR SOURCE_DIR MODE}
MODE=${3:?usage: run_lo_cal.sh BUILD_DIR SOURCE_DIR MODE}
CHANNELD=$BUILD/tools/channeld/fart-channeld
FARTD=$BUILD/src/daemon/fartd
FARTCTL=$BUILD/tools/fartctl/fartctl
LOCAL=$SRC/scripts/phy/lo-cal.py
PROFILE=1
RATE=62500
# leakage of A: 0.64 of full scale, 3.9 dB below its GMSK burst
LEAK_I=0.5
LEAK_Q=-0.4

for b in "$CHANNELD" "$FARTD" "$FARTCTL"; do
    [ -x "$b" ] || { echo "FAIL: $b is missing" >&2; exit 1; }
done
command -v python3 >/dev/null || { echo "SKIP: no python3"; exit 0; }

DIR=$(mktemp -d "${TMPDIR:-/tmp}/fart-localcal.XXXXXX") || exit 1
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
fail() { echo "FAIL: $*" >&2; FAILS=$((FAILS + 1)); }

nice -n 19 "$CHANNELD" -s "$DIR/m.sock" -r $RATE -m realtime -S 3 -n -22 \
    -i 0 -q \
    -P "A cfo_hz=60 lo_leak_i=$LEAK_I lo_leak_q=$LEAK_Q tx_iq_gain_db=0.5 tx_iq_phase_deg=1" \
    2>"$DIR/medium.log" &
PIDS="$PIDS $!"
i=0
while [ ! -S "$DIR/m.sock" ] && [ $i -lt 100 ]; do sleep 0.05; i=$((i + 1)); done
[ -S "$DIR/m.sock" ] || { fail "fart-channeld did not start"; exit 1; }

station() {
    name=$1; addr=$2; shift 2
    nice -n 19 "$FARTD" -n "$name" -g N0CALL -a "$addr" -s "$DIR/m.sock" \
        -p $PROFILE --no-tun -i "10.73.0.$addr/24" -C "$DIR/$name.ctl" \
        -S "$addr" -x 300 -o hello_interval_ms=2000 -o auth.key="$DIR/$name.key" \
        -o auth.known_keys="$DIR/$name.known_keys" "$@" \
        2>"$DIR/$name.log" &
    PIDS="$PIDS $!"
}
station A 1
station B 2 -o phy.carrier_cancel=yes
i=0
while [ $i -lt 100 ]; do
    [ -S "$DIR/A.ctl" ] && [ -S "$DIR/B.ctl" ] && break
    sleep 0.1; i=$((i + 1))
done

opt=""
[ "$MODE" = search ] && opt="--search"
python3 "$LOCAL" --tx-ctl "$DIR/A.ctl" --rx-ctl "$DIR/B.ctl" \
    --fartctl "$FARTCTL" --frames 5 --rate 10 --size 60 --timeout 20 \
    -o "$DIR/cal.csv" $opt >"$DIR/cal.out" 2>&1
rc=$?
cat "$DIR/cal.out"
[ $rc -eq 0 ] || fail "lo-cal.py: exit status $rc"
# FART_LO_CAL_CSV=FILE keeps the log of the measurements.
[ -n "${FART_LO_CAL_CSV:-}" ] && cp "$DIR/cal.csv" "$FART_LO_CAL_CSV"

# The correction must be the negative of the leakage. It is not exact:
# the correction goes through the I/Q imbalance of A, the leakage does
# not (0.5 dB and 1 degree move it by 0.024 here).
line=$(sed -n 's/^tx_dc = //p' "$DIR/cal.out")
python3 - "$line" "$LEAK_I" "$LEAK_Q" <<'PY' || fail "tx_dc '$line' is not the negative of the leakage"
import sys
i, q = (float(x) for x in sys.argv[1].split(",")[0].split(":"))
li, lq = float(sys.argv[2]), float(sys.argv[3])
err = abs(complex(i + li, q + lq))
print("tx_dc %+.4f %+.4f, leakage %+.4f %+.4f, error %.4f" % (i, q, li, lq, err))
sys.exit(0 if err < 0.05 else 1)
PY
# The medium kept its pace: the calibration saw real time.
lag=$("$CHANNELD" ctl "$DIR/m.sock.ctl" stats 2>/dev/null | sed -n 's/^lag last .* max \([0-9.]*\) ms.*/\1/p' | head -n 1)
echo "medium: largest lag ${lag:-?} ms"

[ "$FAILS" -eq 0 ] && echo "PASS" && exit 0
exit 1
