#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# build.sh: build the one-file installer of FART for the LinHT Rev C,
# fart-linht-revC-VERSION-aarch64.run. It runs in the container of
# docker/linht-pkg.Dockerfile (use "make package" on the PC), from the top
# of the source tree.
#
#   platform/linht/package/build.sh OUT VERSION COMMIT
#
# OUT      output directory (build/package): src/ holds the fetched
#          sources and the archive of 3GPP TS 38.212 that the LDPC code
#          is made from (kept between runs), the result is OUT/*.run
# VERSION  version of the package: TAG-COMMIT for a release, else
#          DATE-COMMIT of the FART tree (Makefile)
# COMMIT   git commit of the FART tree
#
# Environment: JOBS (parallel jobs, default nproc); M33_KMOD: a module
# linht-m33.ko built for the kernel of the image (platform/linht/m33/kmod,
# the CI job kmod)
# to put into the package, else it has none; M33_NPU: a folder of NPU
# networks (ID-NAME.cms, .flash and .layout of vela_extract) for
# /opt/fart/share/m33/npu, the default [radio] npu_dir of the backend
# linht-m33, else the package has none and the NPU stays unused;
# PROGRAMS: build only these programs of FART into OUT/programs, without
# the field UI, the daemons, mandoc, the firmware and the payload
# (fart-deploy); FART_TREE: the FART source tree for them, relative to the
# working directory, default the working directory.
set -eu

OUT=$1
VERSION=$2
COMMIT=$3
JOBS=${JOBS:-$(nproc)}
TOP=$(pwd)
PKG=$TOP/platform/linht/package
case $OUT in /*) ;; *) OUT=$TOP/$OUT ;; esac

SRC=$OUT/src
STAGE=$OUT/stage
PAY=$OUT/payload
FB=$OUT/fart
CROSS=aarch64-linux-gnu-
CC=${CROSS}gcc
AR=${CROSS}ar
STRIP=${CROSS}strip
CFLAGS="-O2 -fPIC"
TREE=${FART_TREE:-$TOP}
case $TREE in /*) ;; *) TREE=$TOP/$TREE ;; esac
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
        git -C "$d" apply "$PKG/patches/$p"
    done
done

# 2. libgpiod 2.1 for the link of fart-linht-ctl only. The image has its
#    own libgpiod 2.1 (libgpiod.so.3), which the helper uses at run time,
#    so the package carries no libgpiod. Ubuntu 24.04 has only 1.6.
GPIOD=libgpiod-2.1.3
GPIOD_SHA256=2be4c0b03e995d236c0e476e14aeb475d7b431dd1439609b6d65c540f91eaf58
if [ ! -f "$SRC/$GPIOD.tar.xz" ]; then
    say "fetch $GPIOD"
    curl -sfL -o "$SRC/$GPIOD.tar.xz.tmp" \
        "https://mirrors.edge.kernel.org/pub/software/libs/libgpiod/$GPIOD.tar.xz"
    mv "$SRC/$GPIOD.tar.xz.tmp" "$SRC/$GPIOD.tar.xz"
fi
echo "$GPIOD_SHA256  $SRC/$GPIOD.tar.xz" | sha256sum -c --quiet - || die "$GPIOD: checksum"
rm -rf "${OUT:?}/$GPIOD"
tar -xJf "$SRC/$GPIOD.tar.xz" -C "$OUT"
say "$GPIOD"
(cd "$OUT/$GPIOD" && ./configure -q --host=aarch64-linux-gnu --prefix="$STAGE" \
    --disable-static --enable-shared --disable-tools >"$OUT/gpiod.log" 2>&1 &&
    make -s -j "$JOBS" install >>"$OUT/gpiod.log" 2>&1) ||
    { tail -n 30 "$OUT/gpiod.log"; die "$GPIOD: build failed"; }
[ -e "$STAGE/lib/libgpiod.so.3" ] || die "$GPIOD: no libgpiod.so.3, the soname of the image"

# 3. Libraries of the RF path helper, static, private to FART.
say "libsx1255, liblinht-ctrl"
CFLAGS="$CFLAGS -I$STAGE/include"
(cd "$SRC/libsx1255" && $CC $CFLAGS -Wall -Wextra -c sx1255.c -o sx1255.o &&
    $AR rcs "$STAGE/lib/libsx1255.a" sx1255.o && cp sx1255.h "$STAGE/include/")
(cd "$SRC/liblinht-ctrl" && for f in src/gpio.c src/pwm.c src/backlight.c src/attenuator.c; do
        $CC $CFLAGS -Wall -Wextra -Iinclude -c "$f" -o "${f%.c}.o" || exit 1
    done && $AR rcs "$STAGE/lib/liblinht-ctrl.a" src/*.o &&
    cp include/liblinht-ctrl.h "$STAGE/include/")

# FART with CMake, the field UI on (ON) or off (OFF).
fart_cmake() {
    rm -f "$FB/CMakeCache.txt"   # find the libraries of this stage again
    cmake -C "$TREE/platform/linht/linht.cmake" -S "$TREE" -B "$FB" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="$PKG/aarch64-linux-gnu.cmake" \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$STAGE" \
        -DBUILD_TESTING=OFF -DFART_VERSION="$VERSION" -DFART_WITH_ALSA=ON -DFART_SPEC_DIR="$SRC" \
        -DFART_FIELD_UI="$1" -DFART_FIELD_UI_DESKTOP=OFF >"$OUT/fart-cmake.log" 2>&1 ||
        { tail -n 30 "$OUT/fart-cmake.log"; die "FART: configure failed"; }
}

# Only PROGRAMS (fart-deploy): step 7 without the field UI, then stop.
if [ -n "${PROGRAMS:-}" ]; then
    say "FART $COMMIT: $PROGRAMS"
    fart_cmake OFF
    ninja -C "$FB" -j "$JOBS" $PROGRAMS
    rm -rf "$OUT/programs"
    mkdir -p "$OUT/programs"
    for p in $PROGRAMS; do
        f=$(find "$FB" -name "$p" -type f -perm -u+x | head -n 1)
        [ -n "$f" ] || die "not built: $p"
        install -m 0755 "$f" "$OUT/programs/"
    done
    $STRIP "$OUT/programs"/*
    say "$OUT/programs: $PROGRAMS"
    exit 0
fi

# 4. raylib 5.5 for DRM, static (fart-field-ui only).
say "raylib"
cmake -S "$SRC/raylib" -B "$OUT/raylib" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$PKG/aarch64-linux-gnu.cmake" \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$STAGE" \
    -DPLATFORM=DRM -DBUILD_SHARED_LIBS=OFF -DBUILD_EXAMPLES=OFF \
    -DCUSTOMIZE_BUILD=OFF >"$OUT/raylib.log" 2>&1 ||
    { tail -n 30 "$OUT/raylib.log"; die "raylib: configure failed"; }
ninja -C "$OUT/raylib" -j "$JOBS" install >>"$OUT/raylib.log" 2>&1 ||
    { tail -n 30 "$OUT/raylib.log"; die "raylib: build failed"; }
# The raylib.pc of a static DRM build has no Libs.private: the libraries
# of the display path (Mesa on the image: libGLESv2, libEGL, libgbm, libdrm).
sed -i 's/^Libs.private:.*/Libs.private: -lGLESv2 -lEGL -lgbm -ldrm -lpthread -lm -ldl/' \
    "$STAGE/lib/pkgconfig/raylib.pc"

# 5. The LinHT-utils daemons, which the package may carry only with the
#    licence of the repository.
for d in chargerd gnssd; do
    [ -f "$SRC/$d/LICENSE" ] || die "LinHT-utils ($d) has no LICENSE at the pinned commit"
    say "linht-$d"
    make -s -C "$SRC/$d/$d" CC="$CC" CFLAGS="-O2" "linht-$d"
done

# 6. mandoc, the man page reader: the stock image has no man command. Its
#    configure script runs test programs, so it runs with the compiler of
#    the host, whose glibc is the one of the image (docker/linht-pkg.Dockerfile),
#    and make builds with the cross compiler. man finds the pages of FART
#    and those of the image without a configuration file. A second build
#    for the host (mandoc-host, also for test_package.py --run) makes the
#    index mandoc.db of the pages: without it man finds a page only by
#    its file name and warns "outdated mandoc.db" before every page.
MANDOC=mandoc-1.14.6
MANDOC_SHA256=8bf0d570f01e70a6e124884088870cbed7537f36328d512909eb10cd53179d9c
if [ ! -f "$SRC/$MANDOC.tar.gz" ]; then
    say "fetch $MANDOC"
    curl -sfL -o "$SRC/$MANDOC.tar.gz.tmp" "https://mandoc.bsd.lv/snapshots/$MANDOC.tar.gz"
    mv "$SRC/$MANDOC.tar.gz.tmp" "$SRC/$MANDOC.tar.gz"
fi
echo "$MANDOC_SHA256  $SRC/$MANDOC.tar.gz" | sha256sum -c --quiet - || die "$MANDOC: checksum"
rm -rf "${OUT:?}/$MANDOC"
tar -xzf "$SRC/$MANDOC.tar.gz" -C "$OUT"
say "$MANDOC"
cat > "$OUT/$MANDOC/configure.local" <<'EOF'
CC=gcc
MANPATH_DEFAULT=/opt/fart/share/man:/usr/share/man:/usr/local/share/man
BINM_PAGER=less
EOF
(cd "$OUT/$MANDOC" && ./configure >"$OUT/mandoc.log" 2>&1 &&
    make -s -j "$JOBS" CC="$CC" mandoc >>"$OUT/mandoc.log" 2>&1) ||
    { tail -n 30 "$OUT/mandoc.log"; die "$MANDOC: build failed"; }
rm -rf "$OUT/mandoc-host"
cp -r "$OUT/$MANDOC" "$OUT/mandoc-host"
(cd "$OUT/mandoc-host" && make -s clean && make -s -j "$JOBS" CC=gcc mandoc &&
    ln -sf mandoc man && ln -sf mandoc makewhatis) >>"$OUT/mandoc.log" 2>&1 ||
    { tail -n 30 "$OUT/mandoc.log"; die "$MANDOC: host build failed"; }

# 7. FART.
say "FART $COMMIT"
fart_cmake ON
grep -E 'fart-linht-ctl|fart-field-ui|alsa backend' "$OUT/fart-cmake.log" || true
ninja -C "$FB" -j "$JOBS"

# The M33 firmware of the backend linht-m33 (the SDK parts are fetched
# into src/m33-sdk once). The version check stops a package that would
# carry the firmware of another tree.
say "M33 firmware"
make -s -C platform/linht/m33/firmware OUT="$OUT/m33" SDKROOT="$SRC/m33-sdk" \
    VERSION="$VERSION" >"$OUT/m33.log" 2>&1 ||
    { tail -n 30 "$OUT/m33.log"; die "M33 firmware failed"; }
grep -qaF "fart-m33 $VERSION" "$OUT/m33/fart-m33.elf" ||
    die "M33 firmware: $OUT/m33/fart-m33.elf is not of version $VERSION"

# 8. The payload: the files at their places on the unit, the templates
#    of the configuration, the units and the installer.
say "payload"
B=$PAY/opt/fart/bin
mkdir -p "$B" "$PAY/opt/fart/share/field-ui" "$PAY/opt/fart/share/field-test" \
    "$PAY/opt/fart/share/doc" "$PAY/usr/local/bin" "$PAY/templates/fart" \
    "$PAY/templates/linht" "$PAY/systemd" "$PAY/systemd-conf" "$PAY/systemd-dropin" \
    "$PAY/dbus" "$PAY/installer"
for f in src/daemon/fartd tools/fartctl/fartctl \
         platform/linht/ctl/fart-linht-ctl \
         tools/iqdecode/fart-iq-decode platform/linht/patest/fart-pa-test \
         platform/linht/patest/fart-pa-safe tools/radio/fart-alsa-tat \
         tools/phytest/fart-phytest tools/keygen/fart-keygen \
         platform/linht/field-ui/fart-field-ui \
         platform/linht/field-ui/fart-field-linkq platform/linht/m33/fart-m33; do
    [ -x "$FB/$f" ] || die "not built: $f"
    install -m 0755 "$FB/$f" "$B/"
done
for d in chargerd gnssd; do
    install -m 0755 "$SRC/$d/$d/linht-$d" "$PAY/usr/local/bin/"
done
install -m 0755 "$OUT/$MANDOC/mandoc" "$B/man"
$STRIP "$B"/fart* "$B/man" "$PAY"/usr/local/bin/linht-*
L=platform/linht
install -m 0755 $L/scripts/fart-mode "$B/fart-mode"
# the M33 part of linht-m33: the firmware, the source of the boot script
# of the shared region and its README; the module only when M33_KMOD names
# one built for the kernel of the image (platform/linht/m33/kmod)
mkdir -p "$PAY/opt/fart/share/m33"
install -m 0644 "$OUT/m33/fart-m33.elf" "$L/m33/boot/boot-m33shm.txt" "$L/m33/README.md" \
    "$PAY/opt/fart/share/m33/"
if [ -n "${M33_NPU:-}" ]; then
    mkdir -p "$PAY/opt/fart/share/m33/npu"
    for f in "$M33_NPU"/*.cms "$M33_NPU"/*.flash "$M33_NPU"/*.layout; do
        if [ -f "$f" ]; then install -m 0644 "$f" "$PAY/opt/fart/share/m33/npu/"; fi
    done
fi
if [ -n "${M33_KMOD:-}" ]; then
    mkdir -p "$PAY/opt/fart/lib/modules"
    install -m 0644 "$M33_KMOD" "$PAY/opt/fart/lib/modules/linht-m33.ko"
fi
for f in $L/field-log/*.py; do install -m 0755 "$f" "$B/"; done
install -m 0755 $L/field-test/field-test.py "$B/fart-field-test"
install -m 0755 $L/link/fart-link.py "$B/fart-link"
# NAT of the roles client and hotspot ([net] netfilter_cmd of fartd)
install -m 0755 tools/uplink/fart-uplink "$B/fart-uplink"
# the web UI (tools/web/README.md), disabled at the start (fart-web.service)
install -m 0755 tools/web/fart-web.py "$B/fart-web"
mkdir -p "$PAY/opt/fart/share/web"
cp -r tools/web/static/. "$PAY/opt/fart/share/web/"
install -m 0644 docs/style/fonts/linht/LinHTField6x12.ttf docs/style/fonts/linht/font6x12-OFL.txt \
    "$PAY/opt/fart/share/web/"
echo "$COMMIT" > "$PAY/opt/fart/share/field-test/gitrev"
# The man pages of the programs in the payload and fartd.ini(5), from the tool pages of
# the manual and the tables of the code.
python3 docs/manual-operator/gen-reference.py man "$PAY/opt/fart/share/man" "$VERSION" "$B"/*
"$OUT/mandoc-host/makewhatis" "$PAY/opt/fart/share/man" || die "makewhatis failed"
cp -r $L/field-ui/assets $L/field-ui/README.md "$PAY/opt/fart/share/field-ui/"
install -m 0755 $L/field-ui/dev/inject-keys.py "$PAY/opt/fart/share/field-ui/"
for f in $L/configs/*.conf $L/configs/*.ini; do install -m 0644 "$f" "$PAY/templates/fart/"; done
install -m 0644 "$SRC/chargerd/chargerd/chargerd.conf" "$PAY/templates/linht/chargerd.conf"
# GNSS on with FART: the field UI, the field log and the clock need the
# fix, and an empty "settings" keeps the receiver running whatever the
# settings.yaml of linht-menu says.
grep -q '^settings = ' "$SRC/gnssd/gnssd/gnssd.conf" || die "gnssd.conf has no settings key"
sed 's|^settings = .*|settings =|' "$SRC/gnssd/gnssd/gnssd.conf" > "$PAY/templates/linht/gnssd.conf"
chmod 0644 "$PAY/templates/linht/gnssd.conf"
for f in $L/systemd/*.service $L/systemd/*.target "$PKG"/files/*.service; do
    install -m 0644 "$f" "$PAY/systemd/"
done
for d in chargerd gnssd; do
    # The daemons live in /usr/local/bin: the stock image has nothing of
    # them, and /usr stays as the image made it.
    sed 's|/usr/bin/linht-|/usr/local/bin/linht-|g' "$SRC/$d/$d/linht-$d.service" \
        > "$PAY/systemd/linht-$d.service"
done
install -m 0644 "$PKG/files/10-watchdog.conf" "$PAY/systemd-conf/"
install -m 0644 "$PKG/files/rtc1-hctosys-mark.conf" "$PAY/systemd-dropin/"
install -m 0644 "$SRC/chargerd/chargerd/org.m17project.linht.Charger1.conf" "$PAY/dbus/"
install -m 0644 "$SRC/gnssd/gnssd/org.m17project.linht.Gnss1.conf" "$PAY/dbus/"
install -m 0755 "$PKG/install.sh" "$PAY/installer/install.sh"
install -m 0755 "$PKG/conf-merge.py" "$PAY/installer/conf-merge.py"
python3 docs/manual-operator/gen-reference.py keys "$PAY/installer/fartd.keys"

# Licences, notices and the exact sources of the parts of other authors
# (scripts/package-notices.sh): THIRD-PARTY for people, SOURCES for scripts.
doc=$PAY/opt/fart/share/doc
. "$TOP/scripts/package-notices.sh"
cp "$PKG"/patches/*.patch "$doc/"
{
    echo "fart $COMMIT (this package)"
    echo "$MANDOC https://mandoc.bsd.lv/snapshots/$MANDOC.tar.gz sha256 $MANDOC_SHA256"
    grep -v '^#' "$PKG/sources.conf" | grep -v '^$'
    for d in "$SRC"/m33-sdk/*/; do
        echo "m33-$(basename "$d") $(git -C "$d" remote get-url origin) $(git -C "$d" rev-parse HEAD)"
    done
} > "$doc/SOURCES"
pin() { grep "^$1 " "$PKG/sources.conf" | awk '{ print $2 " at commit " $3 }'; }
m33tag() { # the tag that fetch-sdk.sh pins for the part NAME, and its commit
    m33t=$(sed -e ':a' -e '/\\$/N; s/\\\n//; ta' platform/linht/m33/firmware/fetch-sdk.sh |
        awk -v n="$1" '$1 == "sparse" && $2 == n { print $4 }')
    [ -n "$m33t" ] || die "fetch-sdk.sh: no tag of $1"
    echo "$m33t (commit $(git -C "$SRC/m33-sdk/$1" rev-parse HEAD))"
}
notices_begin "$VERSION" "$COMMIT"
notice_text "fart-linht-ctl uses libgpiod of the image (libgpiod.so.3), which is" \
    "not part of this package."
notice libsx1255 "$(git -C "$SRC/libsx1255" rev-parse --short=12 HEAD)" GPL-3.0 \
    "opt/fart/bin/fart-linht-ctl (linked statically)" \
    "$(pin libsx1255) with libsx1255-fast-turnaround.patch of this folder applied" \
    "$SRC/libsx1255/LICENSE"
notice liblinht-ctrl "$(git -C "$SRC/liblinht-ctrl" rev-parse --short=12 HEAD)" GPL-3.0 \
    "opt/fart/bin/fart-linht-ctl (linked statically)" \
    "$(pin liblinht-ctrl) with liblinht-ctrl-fast-turnaround.patch of this folder applied" \
    "$SRC/liblinht-ctrl/LICENSE"
notice raylib 5.5 Zlib "opt/fart/bin/fart-field-ui (linked statically)" \
    "$(pin raylib), built for PLATFORM=DRM" "$SRC/raylib/LICENSE"
# qoi.h states only its copyright and the SPDX line MIT: the MIT text with
# it is the one that stb_image.h of the same folder quotes.
qoi=$SRC/raylib/src/external/qoi.h
{
    grep -m 1 '^Copyright (c) .* Szablewski' "$qoi" && grep -m 1 -x 'SPDX-License-Identifier: MIT' "$qoi"
} > "$OUT/qoi-MIT.txt" || die "qoi.h: no copyright and MIT line"
echo >> "$OUT/qoi-MIT.txt"
sed -n '/^Permission is hereby granted/,/^SOFTWARE\.$/p' "$SRC/raylib/src/external/stb_image.h" \
    >> "$OUT/qoi-MIT.txt"
grep -q '^SOFTWARE\.$' "$OUT/qoi-MIT.txt" || die "qoi: no MIT text in stb_image.h"
notice raylib-external 5.5 "MIT (qoi), public domain or MIT, Zlib" \
    "opt/fart/bin/fart-field-ui (linked statically)" \
    "src/external of $(pin raylib)" "$OUT/qoi-MIT.txt"
notice_text "raylib links single-file libraries of other authors from its folder" \
    "src/external: qoi (Dominic Szablewski, MIT, with the notice and the MIT" \
    "text in licences/raylib-external-qoi-MIT.txt), stb_image, stb_image_write," \
    "stb_image_resize2, stb_truetype and stb_rect_pack (Sean Barrett), msf_gif," \
    "sdefl and sinfl, which their authors offer as public domain or MIT, used" \
    "here as public domain, and rl_gputex and rprand of the raylib authors" \
    "under Zlib."
notice mandoc "${MANDOC#mandoc-}" ISC "opt/fart/bin/man" \
    "https://mandoc.bsd.lv/snapshots/$MANDOC.tar.gz, sha256 $MANDOC_SHA256" \
    "$OUT/$MANDOC/LICENSE"
notice monocypher 4.0.2 "BSD-2-Clause OR CC0-1.0" \
    "opt/fart/bin/fartd, opt/fart/bin/fart-keygen" \
    "third_party/monocypher of the FART source, unchanged from https://monocypher.org/download/monocypher-4.0.2.tar.gz" \
    third_party/monocypher/LICENCE.md
# The M33 firmware: the four SDK parts of fetch-sdk.sh and newlib-nano.
M33SDK=$SRC/m33-sdk
mkdir -p "$OUT/notices/mcux-sdk" "$OUT/notices/rpmsg-lite"
notices_copyrights "$OUT/notices/mcux-sdk/COPYRIGHT" "$M33SDK/mcux-sdk/devices/MIMX9352" \
    "$M33SDK/mcux-sdk/drivers"
notice mcux-sdk "$(m33tag mcux-sdk)" BSD-3-Clause "opt/fart/share/m33/fart-m33.elf" \
    "https://github.com/nxp-mcuxpresso/mcux-sdk, devices/MIMX9352 and drivers" \
    "$M33SDK/mcux-sdk/COPYING-BSD-3" "$OUT/notices/mcux-sdk/COPYRIGHT"
notices_copyrights "$OUT/notices/rpmsg-lite/COPYRIGHT" "$M33SDK/rpmsg-lite/lib"
notice rpmsg-lite "$(m33tag rpmsg-lite)" BSD-3-Clause "opt/fart/share/m33/fart-m33.elf" \
    "https://github.com/nxp-mcuxpresso/rpmsg-lite" \
    "$M33SDK/rpmsg-lite/LICENSE" "$OUT/notices/rpmsg-lite/COPYRIGHT"
notice CMSIS_5 "$(m33tag CMSIS_5)" Apache-2.0 "opt/fart/share/m33/fart-m33.elf (the core headers)" \
    "https://github.com/ARM-software/CMSIS_5" "$M33SDK/CMSIS_5/LICENSE.txt"
notice ethos-u-core-driver "$(m33tag ethos-u-core-driver)" Apache-2.0 \
    "opt/fart/share/m33/fart-m33.elf" \
    "https://git.gitlab.arm.com/artificial-intelligence/ethos-u/ethos-u-core-driver.git" \
    "$M33SDK/ethos-u-core-driver/LICENSE.txt"
nl=/usr/share/doc/libnewlib-arm-none-eabi/copyright
notice newlib-nano "$(dpkg-query -W -f '${Version}' libnewlib-arm-none-eabi)" \
    "BSD-style licences of its authors, listed in its copyright file" "opt/fart/share/m33/fart-m33.elf" \
    "the Ubuntu 24.04 package libnewlib-arm-none-eabi of the build (docker/linht-pkg.Dockerfile)" \
    "$nl"
if [ -n "${M33_KMOD:-}" ]; then
    notice_text "opt/fart/lib/modules/linht-m33.ko is part of FART" \
        "(platform/linht/m33/kmod) under GPL-2.0-only, the licence of the" \
        "kernel it is built for, with the text in licences/GPL-2.0-only.txt."
    cp LICENSES/GPL-2.0-only.txt "$doc/licences/"
fi
notice LinHT-utils "$(git -C "$SRC/chargerd" rev-parse --short=12 HEAD)" GPL-3.0-or-later \
    "/usr/local/bin/linht-chargerd, /usr/local/bin/linht-gnssd, their units, configuration and D-Bus policy" \
    "$(pin chargerd), unchanged, except settings in the gnssd.conf template (empty: GNSS always on)" \
    "$SRC/chargerd/LICENSE"
notice Terminus-Font 12x6 OFL-1.1 \
    "opt/fart/bin/fart-field-ui, opt/fart/share/field-ui/assets, opt/fart/share/web/LinHTField6x12.ttf" \
    "Lat15-Terminus12x6 of console-setup by Dimitar Toshkov Zhekov, from which the field UI font is derived" \
    $L/field-ui/assets/font6x12-OFL.txt

cat > "$PAY/VERSION" <<EOF
version=$VERSION
commit=$COMMIT
board=linht-revC
arch=aarch64
built=$(date -u +%Y-%m-%dT%H:%M:%SZ)
EOF
(cd "$PAY" && find . -type f ! -name MANIFEST | LC_ALL=C sort | xargs sha256sum > MANIFEST)

# 9. The self-extracting file: header + tar.gz.
run=$OUT/fart-linht-revC-$VERSION-aarch64.run
tar -C "$PAY" --owner=0 --group=0 --numeric-owner -czf "$OUT/payload.tar.gz" .
sum=$(sha256sum "$OUT/payload.tar.gz" | cut -d' ' -f1)
lines=$(($(wc -l < "$PKG/header.sh") + 1))
sed -e "s/@VERSION@/$VERSION/" -e "s/@SHA256@/$sum/" -e "s/@LINES@/$lines/" \
    "$PKG/header.sh" > "$run.tmp"
[ "$(wc -l < "$run.tmp")" -eq $((lines - 1)) ] || die "header line count"
cat "$OUT/payload.tar.gz" >> "$run.tmp"
chmod 0755 "$run.tmp"
rm -f "$OUT"/fart-linht-revC-*-aarch64.run
mv "$run.tmp" "$run"
say "$run ($(du -h "$run" | cut -f1))"
