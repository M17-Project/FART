#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# build.sh: build the one-file installer of FART for the Raspberry Pi with
# the SX1255 HAT, fart-rpi-sx1255-VERSION-aarch64.run. It runs in the
# container of docker/rpi-pkg.Dockerfile (use "make package-rpi" on the
# PC), from the top of the source tree.
#
#   platform/rpi-sx1255/package/build.sh OUT VERSION COMMIT
#
# OUT      output directory (build/package-rpi): src/ holds the fetched
#          sources and the archive of 3GPP TS 38.212 that the LDPC code
#          is made from (kept between runs), the result is OUT/*.run
# VERSION  version of the package: TAG-COMMIT for a release, else
#          DATE-COMMIT of the FART tree (Makefile)
# COMMIT   git commit of the FART tree
#
# Environment: JOBS (parallel jobs, default nproc); HAT_SRC: a local clone
# of SX1255_HAT-hw to take the overlay from, in place of the commit of
# sources.conf (for an overlay that is not published yet).
set -eu

OUT=$1
VERSION=$2
COMMIT=$3
JOBS=${JOBS:-$(nproc)}
TOP=$(pwd)
PKG=$TOP/platform/rpi-sx1255/package
P=platform/rpi-sx1255
case $OUT in /*) ;; *) OUT=$TOP/$OUT ;; esac

SRC=$OUT/src
STAGE=$OUT/stage
PAY=$OUT/payload
FB=$OUT/fart
CC=aarch64-linux-gnu-gcc
AR=aarch64-linux-gnu-ar
STRIP=aarch64-linux-gnu-strip
CFLAGS="-O2 -fPIC -march=armv8-a+crc -mtune=cortex-a72.cortex-a53"
export FART_STAGE=$STAGE

say() { echo "build.sh: $*"; }
die() { echo "build.sh: $*" >&2; exit 1; }

mkdir -p "$SRC"
rm -rf "$STAGE" "$PAY"
mkdir -p "$STAGE/lib" "$STAGE/include" "$PAY"

# 1. Sources: a shallow fetch of each pinned commit, patches on top.
grep -v '^#' "$PKG/sources.conf" | while read -r name url commit patches; do
    [ -n "$name" ] || continue
    d=$SRC/$name
    if [ "$name" = sx1255-hat ] && [ -n "${HAT_SRC:-}" ]; then
        say "sx1255-hat from $HAT_SRC"
        rm -rf "$d"
        mkdir -p "$d"
        cp -r "$HAT_SRC/sw" "$d/"
        cp "$HAT_SRC/LICENSE"* "$d/" 2>/dev/null || true
        git -C "$HAT_SRC" rev-parse HEAD > "$d/COMMIT"
        continue
    fi
    if [ "$(git -C "$d" rev-parse HEAD 2>/dev/null || true)" != "$commit" ]; then
        say "fetch $name $commit"
        rm -rf "$d"
        git init -q "$d"
        git -C "$d" fetch -q --depth 1 "$url" "$commit"
        git -C "$d" -c advice.detachedHead=false checkout -q FETCH_HEAD
    fi
    git -C "$d" checkout -q -f "$commit"
    git -C "$d" clean -q -fdx
    for p in $patches; do
        say "patch $name: $p"
        git -C "$d" apply "$TOP/platform/linht/package/patches/$p"
    done
    echo "$commit" > "$d/COMMIT"
done

# 2. libgpiod: the libgpiod-dev of Debian 13 in the image, linked against
#    libgpiod.so.3, which the installer takes from Raspberry Pi OS
#    (libgpiod3), so the package carries no libgpiod.
[ -e /usr/lib/aarch64-linux-gnu/libgpiod.so.3 ] || die "no libgpiod.so.3 for arm64 (libgpiod-dev:arm64)"

# 3. libsx1255, static, private to FART.
say "libsx1255"
(cd "$SRC/libsx1255" && $CC $CFLAGS -I"$STAGE/include" -Wall -Wextra -c sx1255.c -o sx1255.o &&
    $AR rcs "$STAGE/lib/libsx1255.a" sx1255.o && cp sx1255.h "$STAGE/include/")

# 4. FART with the platform rpi-sx1255.
say "FART $COMMIT"
rm -f "$FB/CMakeCache.txt"
cmake -C "$TOP/$P/rpi.cmake" -S "$TOP" -B "$FB" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$PKG/aarch64-linux-gnu.cmake" \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$STAGE" \
    -DBUILD_TESTING=OFF -DFART_VERSION="$VERSION" -DFART_WITH_ALSA=ON -DFART_SPEC_DIR="$SRC" \
    -DFART_PLATFORM_RPI_SX1255=ON -DFART_PLATFORM_LINHT=OFF >"$OUT/fart-cmake.log" 2>&1 ||
    { tail -n 30 "$OUT/fart-cmake.log"; die "FART: configure failed"; }
grep -E 'fart-rpi-ctl|alsa backend' "$OUT/fart-cmake.log" || true
ninja -C "$FB" -j "$JOBS"

# 5. The overlay of the HAT.
say "overlay sx1255-hat"
dtc -q -@ -I dts -O dtb -o "$OUT/sx1255-hat.dtbo" "$SRC/sx1255-hat/sw/overlay/sx1255-hat.dts" ||
    die "overlay: dtc failed"

# 6. The payload: the files at their places on the Pi, the templates of
#    the configuration, the units and the installer.
say "payload"
B=$PAY/opt/fart/bin
S=$PAY/opt/fart/share
mkdir -p "$B" "$S/web" "$S/doc" "$S/overlay" "$PAY/templates/fart" "$PAY/systemd" \
    "$PAY/installer"
for f in src/daemon/fartd tools/fartctl/fartctl platform/rpi-sx1255/ctl/fart-rpi-ctl \
         tools/iqdecode/fart-iq-decode tools/radio/fart-alsa-tat \
         tools/phytest/fart-phytest tools/keygen/fart-keygen; do
    [ -x "$FB/$f" ] || die "not built: $f"
    install -m 0755 "$FB/$f" "$B/"
done
$STRIP "$B"/fart*
install -m 0755 tools/uplink/fart-uplink "$B/fart-uplink"
# the web UI (tools/web/README.md): the page and the font of the LinHT display
install -m 0755 tools/web/fart-web.py "$B/fart-web"
cp -r tools/web/static/. "$S/web/"
install -m 0644 docs/style/fonts/linht/LinHTField6x12.ttf docs/style/fonts/linht/font6x12-OFL.txt \
    "$S/web/"
install -m 0644 "$OUT/sx1255-hat.dtbo" "$S/overlay/"
install -m 0644 "$SRC/sx1255-hat/sw/overlay/sx1255-hat.dts" "$S/overlay/"
cp "$SRC/sx1255-hat/COMMIT" "$S/overlay/COMMIT"
# The overlay source is GPL-2.0 (its SPDX header). The rest of SX1255_HAT-hw,
# the hardware design, has its own licence and is not in this package.
install -m 0644 LICENSES/GPL-2.0-only.txt "$S/overlay/GPL-2.0-only.txt"
cat >"$S/overlay/README" <<'NOTE'
sx1255-hat.dts is the device tree overlay of the SX1255 HAT, written by the
FART team, and sx1255-hat.dtbo is compiled from it. Both come from the folder
sw/overlay of https://github.com/M17-Project/SX1255_HAT-hw at the commit in
the file COMMIT. The overlay is licensed under GPL-2.0, as the SPDX line in
its header says, and the text of that licence is GPL-2.0-only.txt. The
licence in the README of SX1255_HAT-hw covers the hardware design of the HAT,
which is not part of this package.
NOTE
python3 docs/manual-operator/gen-reference.py man "$S/man" "$VERSION" "$B"/*
for f in $P/configs/*.ini; do install -m 0644 "$f" "$PAY/templates/fart/"; done
for f in $P/systemd/*.service; do install -m 0644 "$f" "$PAY/systemd/"; done
install -m 0755 "$PKG/install.sh" "$PAY/installer/install.sh"
# the configuration merge of the LinHT installer, for the keys of fartd
install -m 0755 platform/linht/package/conf-merge.py "$PAY/installer/conf-merge.py"
python3 docs/manual-operator/gen-reference.py keys "$PAY/installer/fartd.keys"

# Licences, notices and the exact sources of the parts of other authors
# (scripts/package-notices.sh): THIRD-PARTY for people, SOURCES for scripts.
doc=$S/doc
. "$TOP/scripts/package-notices.sh"
cp platform/linht/package/patches/libsx1255-fast-turnaround.patch "$doc/"
{
    echo "fart $COMMIT (this package)"
    grep -v '^#' "$PKG/sources.conf" | grep -v '^$'
    echo "sx1255-hat overlay of the package: $(cat "$SRC/sx1255-hat/COMMIT")"
} > "$doc/SOURCES"
notices_begin "$VERSION" "$COMMIT"
notice_text "fart-rpi-ctl uses libgpiod of Raspberry Pi OS (libgpiod3," \
    "libgpiod.so.3), which the installer installs with apt-get and which is" \
    "not part of this package."
notice libsx1255 "$(cut -c 1-12 "$SRC/libsx1255/COMMIT")" GPL-3.0 \
    "opt/fart/bin/fart-rpi-ctl (linked statically)" \
    "$(grep '^libsx1255 ' "$PKG/sources.conf" | awk '{ print $2 " at commit " $3 }') with libsx1255-fast-turnaround.patch of this folder applied" \
    "$SRC/libsx1255/LICENSE"
notice monocypher 4.0.2 "BSD-2-Clause OR CC0-1.0" \
    "opt/fart/bin/fartd, opt/fart/bin/fart-keygen" \
    "third_party/monocypher of the FART source, unchanged from https://monocypher.org/download/monocypher-4.0.2.tar.gz" \
    third_party/monocypher/LICENCE.md
notice sx1255-hat-overlay "$(cut -c 1-12 "$SRC/sx1255-hat/COMMIT")" GPL-2.0 \
    "opt/fart/share/overlay (the source sx1255-hat.dts and sx1255-hat.dtbo made from it)" \
    "sw/overlay of https://github.com/M17-Project/SX1255_HAT-hw at the commit in opt/fart/share/overlay/COMMIT" \
    LICENSES/GPL-2.0-only.txt
notice_text "The overlay is written by the FART team and the README next to it" \
    "explains its licence."
notice Terminus-Font 12x6 OFL-1.1 "opt/fart/share/web/LinHTField6x12.ttf" \
    "Lat15-Terminus12x6 of console-setup by Dimitar Toshkov Zhekov, from which the field UI font is derived" \
    docs/style/fonts/linht/font6x12-OFL.txt

cat > "$PAY/VERSION" <<EOV
version=$VERSION
commit=$COMMIT
board=rpi-sx1255
arch=aarch64
built=$(date -u +%Y-%m-%dT%H:%M:%SZ)
EOV
(cd "$PAY" && find . -type f ! -name MANIFEST | LC_ALL=C sort | xargs sha256sum > MANIFEST)

# 7. The self-extracting file: header + tar.gz.
run=$OUT/fart-rpi-sx1255-$VERSION-aarch64.run
tar -C "$PAY" --owner=0 --group=0 --numeric-owner -czf "$OUT/payload.tar.gz" .
sum=$(sha256sum "$OUT/payload.tar.gz" | cut -d' ' -f1)
lines=$(($(wc -l < "$PKG/header.sh") + 1))
sed -e "s/@VERSION@/$VERSION/g" -e "s/@SHA256@/$sum/" -e "s/@LINES@/$lines/" \
    "$PKG/header.sh" > "$run.tmp"
[ "$(wc -l < "$run.tmp")" -eq $((lines - 1)) ] || die "header line count"
cat "$OUT/payload.tar.gz" >> "$run.tmp"
chmod 0755 "$run.tmp"
rm -f "$OUT"/fart-rpi-sx1255-*-aarch64.run
mv "$run.tmp" "$run"
say "$run ($(du -h "$run" | cut -f1))"
