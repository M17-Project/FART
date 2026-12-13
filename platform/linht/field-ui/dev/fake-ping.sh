#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Fake ping for UI development on a PC: prints iputils-style lines fast.
# Arguments as fart-field-ui passes them: -n -O -I IFACE -c COUNT -i 1 -W 3 IP.
# The round-trip times are synthetic, not measurements.
count=4
while [ $# -gt 1 ]; do
    case "$1" in
        -c) count=$2; shift ;;
        -I|-i|-W) shift ;;
    esac
    shift
done
ip=$1
echo "PING $ip ($ip) from 10.73.0.1 radio0: 56(84) bytes of data."
seq=1
rx=0
while [ "$seq" -le "$count" ]; do
    sleep 0.2
    if [ $((seq % 5)) -eq 0 ]; then
        echo "no answer yet for icmp_seq=$seq"
    else
        echo "64 bytes from $ip: icmp_seq=$seq ttl=64 time=$((140 + (seq * 37) % 60)) ms"
        rx=$((rx + 1))
    fi
    seq=$((seq + 1))
done
echo
echo "--- $ip ping statistics ---"
echo "$count packets transmitted, $rx received, $(( (count - rx) * 100 / count ))% packet loss, time $((count * 1000))ms"
