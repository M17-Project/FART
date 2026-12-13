#!/bin/sh
# Static routes of site A, for example in ExecStartPost of fartd@bh or in
# the network configuration of the host. Site B (hotspot network
# 10.73.2.0/24, backhaul 10.200.0.2) has the mirror of it:
#     ip route replace 10.73.1.0/24 via 10.200.0.1 dev radio1
# radio1 exists only while fartd@bh runs, so the route goes with it.
set -e
ip route replace 10.73.2.0/24 via 10.200.0.2 dev radio1
