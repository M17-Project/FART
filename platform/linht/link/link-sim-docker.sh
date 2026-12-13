#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Link mode end to end in the simulation container: builds fartd, fartctl
# and fart-channeld in the container and runs link_sim.py (two stations and
# two laptops in network namespaces, real fartd and fart-link, virtual
# medium): laptop A pings laptop B, a game-like UDP flow, iperf3 UDP, the
# firewall, routes that go and come back with a station.
#
#   platform/linht/link/link-sim-docker.sh [-o OUTDIR] [-p PROFILE] [-q] [-a]
#
# -a: automatic node addresses. The two stations have callsigns with the
# same node address; one moves by itself, and the laptops reach each other
# at 10.74.H.L. Then a new address by hand and a restart.
#
# Image: docker/sim.Dockerfile (it has iptables for the firewall checks;
# an older image without it skips them). FART_DOCKER_ARGS in the
# environment adds arguments to docker run, for example CPU limits.
set -eu
IMAGE=${FART_SIM_IMAGE:-fart-sim:dev}
OUT=""
ARGS=""
while getopts "o:p:qah" o; do
    case "$o" in
    o) OUT=$OPTARG ;;
    p) ARGS="$ARGS -p $OPTARG" ;;
    q) ARGS="$ARGS --quick" ;;
    a) ARGS="$ARGS --auto" ;;
    h) sed -n '3,18p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) exit 2 ;;
    esac
done
SRC=$(cd "$(dirname "$0")/../../.." && pwd)
[ -n "$OUT" ] || OUT="$SRC/build/link-sim"
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
# The archive of 3GPP TS 38.212 that the build downloads
# (src/phy/CMakeLists.txt) stays in build/spec between the runs.
SPEC=$SRC/build/spec
mkdir -p "$SPEC"

# shellcheck disable=SC2086
exec nice -n 19 docker run --rm ${FART_DOCKER_ARGS:-} \
    --cap-add NET_ADMIN --cap-add SYS_ADMIN --device /dev/net/tun \
    --security-opt apparmor=unconfined --security-opt systempaths=unconfined \
    -v "$SRC":/src:ro -v "$OUT":/out -v "$SPEC":/spec -e FART_SPEC_DIR=/spec \
    -e HOST_UID="$(id -u)" -e HOST_GID="$(id -g)" \
    "$IMAGE" sh -c '
        trap "chown -R $HOST_UID:$HOST_GID /out /spec" EXIT
        set -e
        echo "== build"
        nice -n 19 cmake -S /src -B /tmp/build -G Ninja -DCMAKE_BUILD_TYPE=Release \
            -DBUILD_TESTING=OFF >/out/build.log 2>&1 &&
        nice -n 19 ninja -C /tmp/build fartd fart-channeld fartctl >>/out/build.log 2>&1 || {
            echo "error: the build failed:" >&2; tail -n 30 /out/build.log >&2; exit 1; }
        python3 /src/platform/linht/link/link_sim.py --build /tmp/build --src /src --out /out/sim "$@"
    ' sim $ARGS
