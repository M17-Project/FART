#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The uplink of a hotspot, the NAT of a client and two instances of fartd
# on one host, in a container: builds fartd, fart-channeld and fartctl and
# runs scripts/sim-uplink.py (hotspot, client, laptop and an "internet"
# host in network namespaces, with fart-uplink and nft).
#
#   scripts/sim-uplink.sh [-p PROFILE] [-o OUTDIR] [SCENARIO...]
#
#   -p PROFILE    PHY profile (default 1)
#   -o OUTDIR     results (default build/sim-uplink)
#   scenarios     routed nat auto lannat restart two (default: these six);
#                 on request: dns
#
# The image is docker/sim.Dockerfile (fart-sim:dev).
set -eu

IMAGE=${FART_SIM_IMAGE:-fart-sim:dev}
OUT=""
ARGS=""
while getopts "p:o:h" o; do
    case "$o" in
    o) OUT=$OPTARG ;;
    p) ARGS="$ARGS -p $OPTARG" ;;
    h) sed -n '3,17p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) exit 2 ;;
    esac
done
shift $((OPTIND - 1))
SRC=$(cd "$(dirname "$0")/.." && pwd)
[ -n "$OUT" ] || OUT="$SRC/build/sim-uplink"
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
# The archive of 3GPP TS 38.212 that the build downloads
# (src/phy/CMakeLists.txt) stays in build/spec between the runs.
SPEC=$SRC/build/spec
mkdir -p "$SPEC"
# shellcheck disable=SC2086
exec nice -n 19 docker run --rm ${FART_DOCKER_ARGS:-} \
    --cap-add NET_ADMIN --cap-add SYS_ADMIN --cap-add NET_RAW --device /dev/net/tun \
    --security-opt apparmor=unconfined --security-opt systempaths=unconfined \
    -v "$SRC":/src:ro -v "$OUT":/out -v "$SPEC":/spec -e FART_SPEC_DIR=/spec \
    -e HOST_UID="$(id -u)" -e HOST_GID="$(id -g)" \
    "$IMAGE" sh -c '
        trap "chown -R $HOST_UID:$HOST_GID /out /spec" EXIT
        set -e
        echo "== build"
        nice -n 19 cmake -S /src -B /tmp/build -G Ninja -DCMAKE_BUILD_TYPE=Release \
            -DBUILD_TESTING=OFF >/out/build.log 2>&1 &&
        nice -n 19 ninja -j2 -C /tmp/build fartd fart-channeld fartctl >>/out/build.log 2>&1 || {
            echo "error: the build failed:" >&2; tail -n 30 /out/build.log >&2; exit 1; }
        python3 /src/scripts/sim-uplink.py --build /tmp/build --src /src --out /out "$@"
    ' sim $ARGS "$@"
