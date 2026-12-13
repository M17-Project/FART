#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# The screens of fart-field-ui for the operator's manual. Each screen is
# the frame that the UI draws after a key script, recorded by
# fart-field-ui-rec (the UI built against dev/rec/raylib.h) as NAME.json:
# the rectangles, lines and texts in pixels (dev/rec/rec.c has the format).
# docs/manual-operator/gen-screens.py draws them for the manual. Each
# screen runs in a work directory of its own against its own fake fartd
# (dev/fake-fartd.py) with fake D-Bus values, so the screens do not depend
# on each other and run in parallel. The values on them are synthetic.
#
# usage: dev/screens.sh BUILD_DIR/.../fart-field-ui-rec OUT_DIR [NAME...]
#   without NAME every screen, FU_JOBS parallel runs (default: CPUs)
set -euo pipefail

ui=$(realpath "${1:?pass the fart-field-ui-rec binary}")
out=$(realpath -m "${2:?pass the output directory}")
shift 2
only=" $* "
here=$(cd "$(dirname "$0")" && pwd)
jobs=${FU_JOBS:-$(nproc)}
work=$(mktemp -d)
statloop=
trap 'kill $statloop 2>/dev/null || true; wait 2>/dev/null || true; rm -rf "$work"' EXIT
mkdir -p "$out" "$work/session"
ln -s "$work/session" "$work/current"

# the logger status file, the CPU temperature (millidegrees) and the CPU
# load, read by every screen
cat > "$work/status.json" <<EOS
{"time":"2026-11-17T10:00:00Z","session":"$work/20261117T095900Z-N5CALL-C",
 "cpu_temp_c":48.2,
 "battery":{"vbat_v":7.86,"ibat_a":-0.42,"soc_pct":81,"charging":"not charging",
            "tdie_c":41.5},
 "gnss":{"fix":true,"lat":null,"lon":null,"alt_m":null,"sats":9,"utc":null},
 "fartd":{"up":true}}
EOS
sed 's/"cpu_temp_c":48.2/"cpu_temp_c":88.4/' "$work/status.json" > "$work/status-hot.json"
echo 48200 > "$work/cpu"
echo 88400 > "$work/cpu-hot"
# linht-chargerd and linht-gnssd as the UI reads them over D-Bus
cat > "$work/bus.txt" <<EOB
charger BatteryVoltage d 7.86
charger BatteryCurrent d -0.42
charger StateOfChargePercent d 81
charger State s on-battery
charger CapacityLearnedWh d 18.4
charger CapacityReliable b 1
charger RunTimeRemainingSec x 22320
charger TimeToFullSec x -1
gnss Fix s 3D
gnss Valid b 1
gnss SatellitesUsed u 9
gnss CnoBest d 44.0
gnss LastTimeSync s $(date -u -d '-12 min' +%Y-%m-%dT%H:%M:%SZ)
gnss SystemClockMode s auto
EOB
export FART_FIELD_UI_FAKE_BUS="$work/bus.txt"
# the clock: not kept by NTP (else the PC would show through), set by
# linht-gnssd 12 min ago
export FART_FIELD_UI_FAKE_NTP=0
# the info page of STA: uptime 3 d 4 h, load, the version of FART
echo "274563.12 541230.40" > "$work/uptime"
echo "0.42 0.38 0.40 1/123 4567" > "$work/loadavg"
printf 'version=v2026.11.26-5a32952\ncommit=5a32952\n' > "$work/VERSION"
# bytes through radio0
mkdir -p "$work/net/radio0/statistics"
echo 1234567 > "$work/net/radio0/statistics/rx_bytes"
echo 456789 > "$work/net/radio0/statistics/tx_bytes"
# /proc/stat with a load of about 30 % and 12 % on the two cores
( i=0; while :; do
    printf 'cpu  0\ncpu0 %d 0 0 %d 0 0 0 0\ncpu1 %d 0 0 %d 0 0 0 0\n' \
        $((i * 30)) $((i * 70)) $((i * 12)) $((i * 88)) > "$work/stat.tmp"
    mv "$work/stat.tmp" "$work/stat"; i=$((i + 1)); sleep 0.1
  done ) &
statloop=$!

# run NAME KEYS VARIANT PEER NET: one screen in $work/NAME.
#   VARIANT  "", hot (over-temperature), pa (PA allowed), busy (saturated
#            MAC), qrm (a foreign signal holds the channel 45 % of the
#            time), conf (a fixed address that N3CALL has too), sleep
#            (the RX sleep of fartd: the receiver sleeps with the link off),
#            client (role.ini of a client that joins any network),
#            client-refused (the hotspot refuses its unknown key), hotspot
#            (role.ini of a closed hotspot with the uplink on USB, the pool
#            of role-hotspot.ini) or ft-NAME
#            (a field test that runs: the status file ft-NAME.json of the
#            runner, written below)
#   PEER     none, peer (N5CALL-B, 0x5a1e, heard) or gone (0x0009, not heard)
#   NET      no, or yes: Laptop net on, "fart-link on" reports the network up
run() {
    local name=$1 keys=$2 variant=$3 peer=$4 net=$5
    local d="$work/$name" flag="" status="$work/status.json" cpu="$work/cpu"
    local pa=no link_on=true
    mkdir -p "$d"
    : > "$d/role.ini"
    case $variant in
        client|client-refused)
            printf '[station]\nrole = client\ninclude = %s/role-client.ini\n[client]\nnetwork = any\n' \
                "$d" > "$d/role.ini"
            [ "$variant" = client-refused ] && flag="--reject unknown-key" ;;
        hotspot)
            printf '[hotspot]\nipv4_pool = 10.73.0.10-10.73.0.99\n' > "$d/role-hotspot.ini"
            printf '[station]\nrole = hotspot\ninclude = %s/role-hotspot.ini\n[hotspot]\nopen = no\nbeacon_mode = silent\n[uplink]\ninterface = usb0\nipv4 = routed\n' \
                "$d" > "$d/role.ini" ;;
    esac
    case $variant in
        hot) flag=--overtemp; status="$work/status-hot.json"; cpu="$work/cpu-hot" ;;
        pa) flag=--pa; pa=yes ;;
        busy) flag=--busy ;;
        qrm) flag=--qrm ;;
        conf) flag=--addr-conflict ;;
        sleep) flag=--rx-sleep ;;
        ft-*) mkdir -p "$d/ft"; cp "$work/$variant.json" "$d/ft/status.json" ;;
    esac
    case $peer in
        none) printf 'volume = 60\n' ;;
        peer) printf 'volume = 60\npeer = 0x5a1e\n' ;;
        gone) printf 'volume = 60\npeer = 0x0009\n' ;;
    esac > "$d/ui.conf"
    printf 'ui_link = %s\ncharge = no\n' "$net" > "$d/link.conf"
    [ "$net" = yes ] &&
        link_on="printf '{\"state\": \"up\", \"line\": \"LINK 1>2 PC\"}\\n' > $d/link-status.json"
    printf 'pa_allow = %s\n' "$pa" > "$d/ft.conf"
    python3 -I "$here/fake-fartd.py" "$d/fartd.ctl" $flag --role-ini "$d/role.ini" &
    local fake=$!
    for _ in $(seq 50); do [ -S "$d/fartd.ctl" ] && break; sleep 0.1; done
    "$ui" -s "$d/fartd.ctl" \
        --status "$status" --session "$work/current" \
        --fallback "$d/fallback.jsonl" \
        --ping-cmd "$here/fake-ping.sh" --keys "$keys" \
        --radio-ini "$d/radio.ini" --ui-conf "$d/ui.conf" \
        --fartd-ini "$here/../../configs/fartd.ini" \
        --link-conf "$d/link.conf" --link-state "$d/link" \
        --link-status "$d/link-status.json" \
        --link-on-cmd "$link_on" --link-off-cmd true \
        --restart-cmd true --keygen-cmd false --no-tone --no-led \
        --role-ini "$d/role.ini" --role-cmd true \
        --ft-conf "$d/ft.conf" --ft-dir "$d/ft" \
        --cpu-temp "$cpu" --proc-stat "$work/stat" --net-dir "$work/net" \
        --rtc-mark "" --backlight "" --uptime "$work/uptime" \
        --loadavg "$work/loadavg" --version-file "$work/VERSION" \
        --screenshot "$out/$name.json" 2>"$d/ui.log" || {
        kill "$fake" 2>/dev/null; cat "$d/ui.log" >&2
        echo "screens.sh: $name failed" >&2; return 1; }
    kill "$fake" 2>/dev/null || true
    wait "$fake" 2>/dev/null || true
    echo "$out/$name.json"
}

# field test runner states (status.json of fart-field-test): a listener
# started without the PA that heard a caller twice and got no run, the same
# listener while it answers, and a caller that has had no reply for 4 min
ftc='"sched":"quick","pa_conf":true,"elapsed_s":1520,"vbat":7.86,"pbat":2.1,"step":0,"steps":0'
cat > "$work/ft-listen.json" <<EOS
{"state":"listening","ft_role":"listener",$ftc,"antenna":false,"pa_local":false,
 "pa_why":"antenna not confirmed","txl":"b+9","heard_n":2,"heard_snr":5.9,"heard_call":"N5CALL-C"}
EOS
cat > "$work/ft-answer.json" <<EOS
{"state":"answering","ft_role":"listener",$ftc,"antenna":false,"pa_local":false,
 "pa_why":"antenna not confirmed","txl":"b+9","peer":"N5CALL-C","heard_n":0,"heard_snr":5.9,
 "heard_call":"N5CALL-C"}
EOS
cat > "$work/ft-call.json" <<EOS
{"state":"calling","ft_role":"caller",$ftc,"antenna":true,"pa_local":true,"pa_why":"",
 "txl":"2W","call_s":252,"call_lv":"b+9-2W","call_heard":false}
EOS
# the caller on a channel with a foreign signal (busy detector of fartd)
cat > "$work/ft-call-qrm.json" <<EOS
{"state":"calling","ft_role":"caller",$ftc,"antenna":true,"pa_local":true,"pa_why":"",
 "txl":"b+9","call_s":95,"call_lv":"b+9","call_heard":false,"busy":"busy","busy_pct":45,
 "busy_cause":"share","iq_snaps":1}
EOS


failed=0
# shot NAME KEYS [VARIANT] [PEER] [NET]: run one screen in the background,
# at most $jobs at a time
shot() {
    [ "$only" = "  " ] || [[ "$only" == *" $1 "* ]] || return 0
    while [ "$(jobs -rp | wc -l)" -gt "$jobs" ]; do wait -n || failed=1; done
    run "$1" "$2" "${3:-}" "${4:-none}" "${5:-no}" &
}

PTT="pttdown,sleep:1.7,pttup"
# STA with the link off
shot status ""
# STA with the receiver asleep, the link with N5CALL-B, and the link
# searching for a peer that is no longer heard
shot status-sleep "sleep:3" sleep peer
shot link-active "$PTT,sleep:4" "" peer
shot link-search "$PTT,sleep:3" "" gone
# the link with Laptop net on: STA shows NET up on its last line
shot link-net "$PTT,sleep:4" "" peer yes
shot counters "down,down"
shot status-pa-open "" pa
# HEAR and the PEER view of a station
shot hear "right" "" peer
shot peer "right,enter,sleep:1.5" "" peer
shot peer-aim "right,enter,enter,sleep:1.5" "" peer
# signed links: a key heard and not confirmed (N1CALL-1, it asked for our
# key), the question with its fingerprint, a station refused for its
# denied key (N3CALL)
shot peer-key "right,down,down,enter,sleep:1"
shot key-confirm "right,down,down,enter,up,up,enter"
shot peer-refused "right,down,down,down,enter,sleep:1"
# perf needs the transmitter: the link on first (PTT)
shot perf "$PTT,sleep:0.5,right,enter,down,down,down,down,enter,1,enter,enter,sleep:12" "" peer
# SET
shot set "right,right" "" peer
shot set-freq "right,right,down,down,down,enter,4,3,5,0,0,0"
shot set-power "right,right,down,down,down,down,down,down,down,enter"
shot set-callsign "right,right,enter,left,9,9"
# the node address: the choice, and the overlay of a fixed address that
# another station has too
shot set-address "right,right,down,enter,down,down"
shot address-conflict "sleep:0.3" conf
shot pa-unlock "right,right,down,down,down,down,down,down,down,down,enterdown,sleep:2.3,enterup"
# SET, Signed links and Station key
shot set-auth "right,right,up,up,enter,down"
shot station-key "right,right,up,enter"
# TEST after a ping of the side button
shot test "sidedown,5,sideup,sleep:3,left" "" peer
# the side menu held open, and the keys locked (key 1) with the padlock
# in the header
shot side-menu "sidedown,sleep:0.5" "" peer
shot keylock "sidedown,1,sideup,sleep:0.3,right,sleep:0.3" "" peer
# the field test: the antenna question of a listener with "No" selected,
# and the run screens of the runner states above
shot ft-ask-listener "left,enter,enter,up,enter,down" pa
shot ft-listen-nopa "" ft-listen
shot ft-answer-nopa "" ft-answer
shot ft-call-noreply "" ft-call
shot ft-call-qrm "" ft-call-qrm
# the waterfall of TEST: 6 s of rows, and tuned 25 kHz up (the rows before
# the retune shifted)
WF="left,down,down,enter"
shot waterfall "$WF,sleep:6"
shot waterfall-tuned "$WF,sleep:4,up,sleep:3"
# a busy channel: the question at link on, and the link switched on
# anyway (QRM on the peer line)
shot link-busy-ask "$PTT,sleep:0.5" qrm peer
shot link-qrm "$PTT,sleep:0.5,down,down,enter,sleep:3" qrm peer
shot overtemp "" hot
# the roles: SET, Role; an associated client and its HEAR; a hotspot with
# clients, its HEAR and its rows of SET
shot set-role "right,right,down,down,enter"
shot client-active "$PTT,sleep:7" client
shot hear-client "$PTT,sleep:7,right" client
shot hotspot-active "$PTT,sleep:7" hotspot
shot hear-hotspot "$PTT,sleep:7,right" hotspot
shot set-hotspot "right,right,down,down" hotspot
while [ "$(jobs -rp | wc -l)" -gt 1 ]; do wait -n || failed=1; done
exit $failed
