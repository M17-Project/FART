#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The split station without hardware: two stations on the free-run medium
# of fart-channeld exchange test traffic for 10 s of the station clock,
# once with the backend virtual and once with virtual-split, where the
# front end of each station runs in a fart-fe process and fartd gets
# events, block powers and spectrum rows instead of the samples. The
# medium, the seeds and the keys are fixed and the control frames are not
# signed, so a run depends on nothing but the backend. Every frame that
# the stations send and receive (length, CRC, RSSI, SNR, CFO, start of a
# burst) must be the same in both runs, in the order of the logs, and so
# must the burst logs ([test] burst_log) but for the wall clock.
#
#   run_split.sh BUILD_DIR PROFILE
set -u

BUILD=${1:?usage: run_split.sh BUILD_DIR PROFILE}
PROFILE=${2:?usage: run_split.sh BUILD_DIR PROFILE}
CHANNELD=$BUILD/tools/channeld/fart-channeld
FARTD=$BUILD/src/daemon/fartd
FE=$BUILD/tools/fe/fart-fe
KEYGEN=$BUILD/tools/keygen/fart-keygen

for b in "$CHANNELD" "$FARTD" "$FE" "$KEYGEN"; do
    [ -x "$b" ] || { echo "FAIL: $b is missing" >&2; exit 1; }
done

DIR=$(mktemp -d "${TMPDIR:-/tmp}/fart-split.XXXXXX") || exit 1
trap 'rm -rf "$DIR"' EXIT
trap 'exit 1' INT TERM

seed() { printf "$1%.0s" $(seq 32); }
"$KEYGEN" -c N0CALL -o "$DIR/A.key" --seed "$(seed 11)" >/dev/null &&
    "$KEYGEN" -c N0CALL -o "$DIR/B.key" --seed "$(seed 22)" >/dev/null ||
    { echo "FAIL: keys" >&2; exit 1; }

# run NAME [fartd options...]: one run; the frames of each station into
# NAME.A and NAME.B
run() {
    out=$1; shift
    rm -f "$DIR/m.sock"
    "$CHANNELD" -s "$DIR/m.sock" -r 250000 -m freerun -S 1 -n -70 -i 0 -q \
        -w 2 2>"$DIR/$out.medium.log" &
    pm=$!
    i=0
    while [ ! -S "$DIR/m.sock" ] && [ $i -lt 100 ]; do
        sleep 0.05
        i=$((i + 1))
    done
    for s in A B; do
        case $s in
        A) a=1; dst=2; seed=1; traffic=2,20,100 ;;
        B) a=2; dst=1; seed=2; traffic=1,5,300 ;;
        esac
        "$FARTD" -n $s -g N0CALL -a $a -s "$DIR/m.sock" -p "$PROFILE" --no-tun \
            -S $seed -x 10 -T $traffic -o auth.key="$DIR/$s.key" \
            -o auth.known_keys="$DIR/$out.$s.known_keys" -o auth.sign=no \
            -o auth.mode=off -o test.burst_log="$DIR/$out.$s.blog" -l trace "$@" \
            2>"$DIR/$out.$s.log" &
        eval "p$s=\$!"
        # A joins the medium first in both runs
        [ $s = A ] && sleep 0.5
    done
    wait "$pA"; ra=$?
    wait "$pB"; rb=$?
    kill $pm 2>/dev/null
    wait $pm 2>/dev/null
    [ $ra -eq 0 ] && [ $rb -eq 0 ] ||
        { echo "FAIL: $out: fartd exit $ra $rb" >&2
          tail -n 5 "$DIR/$out.A.log" "$DIR/$out.B.log" >&2; exit 1; }
    for s in A B; do
        grep -E ' trace: (rx|tx) [0-9]+ bytes' "$DIR/$out.$s.log" |
            sed 's/^.* trace: //' >"$DIR/$out.$s"
    done
}

run one
run split -o radio.backend=virtual-split -o radio.fe_cmd="$FE"
fails=0
for s in A B; do
    n=$(grep -c 'crc ok' "$DIR/one.$s")
    if [ "$n" -lt 20 ]; then
        echo "FAIL: station $s received only $n frames in one process" >&2
        fails=$((fails + 1))
    elif ! cmp -s "$DIR/one.$s" "$DIR/split.$s"; then
        echo "FAIL: station $s: the frames differ with the front end in" \
             "fart-fe" >&2
        diff "$DIR/one.$s" "$DIR/split.$s" | head -n 10 >&2
        fails=$((fails + 1))
    else
        echo "ok: station $s: $(wc -l <"$DIR/one.$s") frames, $n good," \
             "the same with the front end in fart-fe"
    fi
    [ $s = A ] && other=0x0002 || other=0x0001
    # the burst logs without the wall clock (column 5) and the first lines
    for r in one split; do
        tail -n +3 "$DIR/$r.$s.blog" | cut -f 1-4,6- >"$DIR/$r.$s.bl"
    done
    nb=$(grep -c '^rx' "$DIR/one.$s.bl")
    if [ "$nb" -lt 20 ]; then
        echo "FAIL: station $s logged only $nb received bursts" >&2
        fails=$((fails + 1))
    elif ! cmp -s "$DIR/one.$s.bl" "$DIR/split.$s.bl"; then
        echo "FAIL: station $s: the burst logs differ with the front end in" \
             "fart-fe" >&2
        diff "$DIR/one.$s.bl" "$DIR/split.$s.bl" | head -n 10 >&2
        fails=$((fails + 1))
    elif ! head -n 1 "$DIR/split.$s.blog" | grep -q ' backend=virtual-split '; then
        echo "FAIL: station $s: first line of the burst log" >&2
        fails=$((fails + 1))
    elif [ "$PROFILE" = 4 ] && [ "$(awk -F '\t' -v src="$other" \
              '$1 == "rx" && $9 == "warm" && $12 == src' "$DIR/split.$s.blog" | wc -l)" -lt 10 ]; then
        # columns 9 train, 12 chan_src: the warm starts from the row that
        # fartd named after the other station
        echo "FAIL: station $s: too few warm starts from a row of $other" >&2
        fails=$((fails + 1))
    else
        echo "ok: station $s: burst log of $(wc -l <"$DIR/one.$s.bl") lines," \
             "$(cut -f 1 "$DIR/one.$s.bl" | sort | uniq -c | tr -s ' \n' ' ')," \
             "the same with the front end in fart-fe"
    fi
    if grep -E ' (error|warn): ' "$DIR/split.$s.log" | grep -qv 'busy channel'; then
        echo "FAIL: station $s logged errors with virtual-split:" >&2
        grep -E ' (error|warn): ' "$DIR/split.$s.log" | head -n 5 >&2
        fails=$((fails + 1))
    fi
done
[ $fails -eq 0 ]
