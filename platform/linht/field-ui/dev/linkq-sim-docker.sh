#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Link quality of the field UI (GOOD, POOR, BUSY) end to end in the
# simulation container: builds fartd, fart-channeld, fartctl and
# fart-field-linkq in the container (ninja -j2) and runs
# platform/linht/tests/linkq_sim.py (two stations in network namespaces,
# idle, a game-like UDP flow, idle, a flow from the peer only, idle, a
# weak link).
#
#   platform/linht/field-ui/dev/linkq-sim-docker.sh [-o OUTDIR] [-- ARGS of linkq_sim.py]
#
# Image: docker/sim.Dockerfile (fart-sim:dev). FART_DOCKER_ARGS in the
# environment adds arguments to docker run, for example CPU limits.
set -eu
IMAGE=${FART_SIM_IMAGE:-fart-sim:dev}
OUT=""
while getopts "o:h" o; do
    case "$o" in
    o) OUT=$OPTARG ;;
    h) sed -n '3,14p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) exit 2 ;;
    esac
done
shift $((OPTIND - 1))
[ "${1:-}" != "--" ] || shift
SRC=$(cd "$(dirname "$0")/../../../.." && pwd)
[ -n "$OUT" ] || OUT="$SRC/build/linkq-sim"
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
        nice -n 19 ninja -C /tmp/build -j2 fartd fart-channeld fartctl fart-field-linkq \
            >>/out/build.log 2>&1 || {
            echo "error: the build failed:" >&2; tail -n 30 /out/build.log >&2; exit 1; }
        python3 /src/platform/linht/tests/linkq_sim.py --build /tmp/build --src /src --out /out/sim "$@"
    ' sim "$@"
