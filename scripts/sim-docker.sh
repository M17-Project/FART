#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# FART software simulation in a container: builds the tree, starts
# fart-channeld (real time) and N fartd, each in its own network
# namespace with radio0 = 10.73.0.K/24, and measures the network with
# ping, iperf3 and the traffic generator of fartd. See scripts/sim-run.py
# for the tests.
#
#   scripts/sim-docker.sh [-n STATIONS] [-p PROFILE] [-o OUTDIR] [-q] [-A]
#                         [-B BACKEND] [SCENARIO...]
#
#   -n 3|4        stations (default 4)
#   -p PROFILE    PHY profile 1 to 13; the medium runs at its sample rate
#                 (default 1, the GMSK profile of 25 kHz; 2 to 6 QPSK,
#                 16QAM, 64QAM and 256QAM of 25 kHz; 7 to 13 QPSK,
#                 16QAM, 64QAM and 256QAM of 110 kHz)
#   -o OUTDIR     results directory (default build/sim-results/pPROFILE)
#   -q            quick: half the test times
#   -A            frame aggregation off in all stations: one MPDU per
#                 channel access. The numbers in README.md are made with it
#   -B BACKEND    radio backend of the stations: virtual (default) or
#                 virtual-split, the front end of each station in a
#                 fart-fe process (the split station without hardware)
#   scenarios     estimate clean contention noisy hidden outage capture
#                 hotspot silent auth turnaround ipv6 hcmix order (default: all). capture: station A sends
#                 its MPDUs to the Wireshark monitor port; the result is
#                 capture/fartd-A.pcapng. hotspot: station A is a hotspot of
#                 a closed network with signed control frames; the other
#                 stations get their addresses from it and ping each other.
#                 silent: A is a silent hotspot; it must send nothing for
#                 20 s, then the clients switch their transmitters on, join
#                 and ping, and A must be silent again after their LEAVE.
#                 auth: signed links between stations with their own
#                 callsigns, keys and known-keys files. Peer-to-peer with
#                 the policy require (key exchange, trust, a stranger, an
#                 unsigned station, an impostor, a restart with the replay
#                 state, deny), then a closed hotspot that lets a client
#                 with an unknown key in after its operator trusts it.
#                 turnaround: one link with the MAC timing measured on the
#                 LinHT handheld (block 1.02 ms, turnaround 3.5 ms, receiver
#                 latency 10 blocks on profile 1 and 5 blocks on the
#                 linear profiles, cw_min 7). ipv6: IPv6 on radio0 with
#                 the radio prefix fd00:73::/64: ping6, all-nodes
#                 multicast, iperf3 over IPv6, IPv4 and IPv6 at once.
#                 hcmix: header compression with one station that does
#                 not take it (plain to it and to the broadcast address).
#                 order: a game-like UDP flow of datagrams from 60 to
#                 1200 bytes both ways over IPv4 and IPv6 with FART-HC,
#                 and a heavier one from A that its traffic classes must
#                 demote; no datagram may arrive after a later one
#                 On request only: hc. Header compression off and on with
#                 the LinHT timing: ping and the UDP flows of HC_FLOWS
#                 in sim-run.py, for -p 1, 2 and 11. harq: the weak
#                 link A <-> C with HARQ off, chase combining with the
#                 default MAC and without aggregation, incremental
#                 redundancy and a network in which C does not combine,
#                 at three levels and on a walk away (-n 3, for -p 1
#                 and the 110 kHz -p 11); it fails when combining with the default MAC
#                 loses against the run without aggregation or sends
#                 BLOCK_ACK_REQ. aggregation: one
#                 link with frame aggregation off and on (16 MPDUs, airtime limit 250 ms
#                 and 800 ms), with the timing of the medium and with the
#                 LinHT timing: ping, traffic generator, iperf3 UDP and
#                 TCP. Made for the linear profiles: -p 10 or -p 11.
#                 relay (-n 3): A is a hotspot, its clients B and C do
#                 not hear each other: without relay, with relay, with
#                 relay and COPE, with and without aggregation: ping, UDP
#                 and TCP both ways, a game-like flow both ways. access: the
#                 random backoff against the ordered slots with the LinHT
#                 timing: ping, a game-like flow, saturated traffic both
#                 ways and on a ring, the game next to saturated stations.
#                 starve: saturated TCP flows with the LinHT timing where
#                 one station receives a flow and sends another, among
#                 peers with MAC variants (FART_STARVE_VARIANTS,
#                 FART_STARVE_SETS) and with A as the hotspot of B and C
#                 (FART_STARVE_HOTSPOT_SETS, see sc_starve in sim-run.py)
#
# The image is docker/sim.Dockerfile:
#   docker build -t fart-sim:dev -f docker/sim.Dockerfile docker
#
# The container needs NET_ADMIN and SYS_ADMIN (network namespaces) and
# /dev/net/tun. The host needs no root rights beyond the use of docker.
set -eu

IMAGE=${FART_SIM_IMAGE:-fart-sim:dev}
N=4
PROFILE=1
OUT=""
QUICK=""
FOPTS=""
BACKEND=virtual
while getopts "n:p:o:AqB:h" o; do
    case "$o" in
    n) N=$OPTARG ;;
    p) PROFILE=$OPTARG ;;
    o) OUT=$OPTARG ;;
    q) QUICK=--quick ;;
    A) FOPTS=--no-aggregation ;;
    B) BACKEND=$OPTARG ;;
    h) sed -n '3,74p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) exit 2 ;;
    esac
done
shift $((OPTIND - 1))

SRC=$(cd "$(dirname "$0")/.." && pwd)
[ -n "$OUT" ] || OUT="$SRC/build/sim-results/p$PROFILE"
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)

if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
    echo "error: docker image $IMAGE not found. Build it with:" >&2
    echo "  docker build -t $IMAGE -f docker/sim.Dockerfile docker" >&2
    exit 1
fi

# The archive of 3GPP TS 38.212 that the build downloads
# (src/phy/CMakeLists.txt) stays in build/spec between the runs.
SPEC=$SRC/build/spec
mkdir -p "$SPEC"

# The container runs as root (namespaces); it gives the results back to
# the calling user at the end. The build stays inside the container.
# FART_DOCKER_ARGS: extra arguments for docker run (CPU and memory limits).
# shellcheck disable=SC2086
exec nice -n 19 docker run --rm ${FART_DOCKER_ARGS:-} \
    --cap-add NET_ADMIN --cap-add SYS_ADMIN --device /dev/net/tun \
    --security-opt apparmor=unconfined --security-opt systempaths=unconfined \
    -v "$SRC":/src:ro -v "$OUT":/out -v "$SPEC":/spec -e FART_SPEC_DIR=/spec \
    -e HOST_UID="$(id -u)" -e HOST_GID="$(id -g)" \
    -e FART_STARVE_VARIANTS -e FART_STARVE_SETS -e FART_STARVE_HOTSPOT_SETS \
    "$IMAGE" sh -c '
        trap "chown -R $HOST_UID:$HOST_GID /out /spec" EXIT
        set -e
        echo "== build"
        nice -n 19 cmake -S /src -B /tmp/build -G Ninja -DCMAKE_BUILD_TYPE=Release \
            -DBUILD_TESTING=OFF >/out/build.log 2>&1 &&
        nice -n 19 ninja -C /tmp/build >>/out/build.log 2>&1 || {
            echo "error: the build failed:" >&2; tail -n 30 /out/build.log >&2; exit 1; }
        echo "== simulation"
        python3 /src/scripts/sim-run.py --build /tmp/build --src /src --out /out "$@"
    ' sim --stations "$N" --profile "$PROFILE" --backend "$BACKEND" $QUICK $FOPTS "$@"
