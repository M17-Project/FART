#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# build.sh: linht-m33.ko for the kernel of the LinHT image of kernel.conf,
# without a unit. It runs in the image of docker/linht-kmod.Dockerfile,
# from the top folder of FART, and writes only into build/kmod.
#
#   platform/linht/m33/kmod/build.sh kernel    build/kmod/kernel
#   platform/linht/m33/kmod/build.sh module    build/kmod/linht-m33.ko
#
# kernel builds the kernel of the image as its Yocto recipe does (see
# kernel.conf) up to vmlinux, which gives the CRCs of CONFIG_MODVERSIONS
# of every exported symbol, and keeps in build/kmod/kernel what an
# out-of-tree module needs: the Makefiles, include, scripts with their
# host programs, the configuration and Module.symvers. These are the
# files of the package linux-headers of the CompuLab recipe. The rest of
# the kernel tree can go, and CI keeps only build/kmod/kernel in its
# cache. The build runs once per kernel.conf, about 2 GB of source and
# 4 GB of objects.
#
# module builds linht-m33.ko against build/kmod/kernel. modpost stops at a
# symbol without a CRC, and the vermagic of the module must start with
# RELEASE of kernel.conf.
#
# Environment: JOBS (parallel jobs, default nproc).
set -eu

TOP=$(pwd)
K=$TOP/platform/linht/m33/kmod
B=$TOP/build/kmod
JOBS=${JOBS:-$(nproc)}
. "$K/kernel.conf"
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-

say() { echo "kmod: $*"; }
die() { echo "kmod: $*" >&2; exit 1; }

# fetch DIR URL COMMIT: a shallow clone of one commit, clean
fetch() {
    if [ "$(git -C "$1" rev-parse HEAD 2>/dev/null || true)" != "$3" ]; then
        say "fetch $2 $3"
        rm -rf "$1"
        git init -q "$1"
        git -C "$1" fetch -q --depth 1 "$2" "$3"
    fi
    git -C "$1" -c advice.detachedHead=false checkout -q -f "$3"
    git -C "$1" clean -q -fdx
}

kernel() {
    S=$B/src/linux
    O=$B/obj
    fetch "$S" "$LINUX_URL" "$LINUX_COMMIT"
    fetch "$B/src/bsp" "$BSP_URL" "$BSP_COMMIT"
    fetch "$B/src/layer" "$LAYER_URL" "$LAYER_COMMIT"
    bb=$B/src/layer/$LAYER_BBAPPEND
    files=$(dirname "$bb")/files
    # the patches and the fragments of the bbappend, in its order
    for p in $(sed -n 's|^SRC_URI += "file://\(.*\.patch\)"$|\1|p' "$bb"); do
        say "patch $p"
        git -C "$S" apply "$files/$p"
    done
    frags=
    for f in $(sed -n 's|^SRC_URI += "file://\(.*\.cfg\)"$|\1|p' "$bb"); do
        frags="$frags $files/$f"
    done
    [ -n "$frags" ] || die "no .cfg fragment in $bb"

    # The configuration of kernel-yocto: the defconfig of the BSP layer
    # (KCONFIG_MODE --alldefconfig) and the fragments. The release string
    # is the one of the image, set whole, so the git state of this tree
    # adds nothing to it.
    rm -rf "$O"
    mkdir -p "$O"
    (cd "$S" && scripts/kconfig/merge_config.sh -O "$O" "$B/src/bsp/$BSP_DEFCONFIG" $frags) \
        > "$B/config.log" 2>&1 || { tail -n 30 "$B/config.log"; die "configuration failed"; }
    "$S/scripts/config" --file "$O/.config" --set-str LOCALVERSION "" --disable LOCALVERSION_AUTO
    make -s -C "$S" O="$O" olddefconfig
    version=$(make -s -C "$S" O="$O" kernelversion)
    suffix=${RELEASE#"$version"}
    [ "$suffix" != "$RELEASE" ] || die "RELEASE $RELEASE is not of kernel $version"
    # kernelrelease reads include/config/auto.conf, which syncconfig writes
    make -s -C "$S" O="$O" LOCALVERSION="$suffix" syncconfig
    rel=$(make -s -C "$S" O="$O" LOCALVERSION="$suffix" kernelrelease)
    [ "$rel" = "$RELEASE" ] || die "kernel release $rel, the image has $RELEASE"
    grep -qx 'CONFIG_MODVERSIONS=y' "$O/.config" || die "no CONFIG_MODVERSIONS"

    say "vmlinux $RELEASE (-j$JOBS)"
    # modules_prepare writes scripts/module.lds, which vmlinux does not need
    nice -n 19 make -s -C "$S" O="$O" LOCALVERSION="$suffix" -j "$JOBS" vmlinux modules_prepare \
        > "$B/vmlinux.log" 2>&1 || { tail -n 30 "$B/vmlinux.log"; die "vmlinux failed"; }
    [ "$(cat "$O/include/config/kernel.release")" = "$RELEASE" ] ||
        die "vmlinux of release $(cat "$O/include/config/kernel.release")"
    cp "$O/vmlinux.symvers" "$O/Module.symvers"

    # The tree for modules, with the file lists of the recipe
    # linux-compulab_6.6.52.bb of meta-bsp-imx9 (do_install, linux-headers).
    H=$B/kernel
    rm -rf "$H"
    mkdir -p "$H"
    (cd "$S" && {
        find . arch/arm64 -maxdepth 1 -name 'Makefile*'
        find include scripts -type f -o -type l
        find arch/arm64 -name Kbuild.platforms -o -name Platform
        find $(find arch/arm64 -name include -o -name scripts -type d) -type f
    } | tar -c -f - -T - | tar -x -f - -C "$H")
    (cd "$O" && find arch/arm64/include Module.symvers include scripts -type f |
        tar -c -f - -T - | tar -x -f - -C "$H")
    cp -p "$O/.config" "$H/.config"
    [ -f "$H/scripts/module.lds" ] || die "no scripts/module.lds in build/kmod/kernel"
    say "build/kmod/kernel ($(du -sh "$H" | cut -f1)), $(wc -l < "$H/Module.symvers") symbols"
}

module() {
    H=$B/kernel
    [ -f "$H/Module.symvers" ] || die "no build/kmod/kernel, run build.sh kernel first"
    rm -rf "$B/m"
    mkdir -p "$B/m"
    cp "$K/linht-m33.c" "$K/Kbuild" "$B/m/"
    make -s -C "$H" M="$B/m" -j "$JOBS" modules
    cp "$B/m/linht-m33.ko" "$B/linht-m33.ko"
    vm=$(modinfo -F vermagic "$B/linht-m33.ko")
    say "linht-m33.ko: vermagic $vm"
    case $vm in "$RELEASE "*) ;; *) die "vermagic '$vm' is not of $RELEASE" ;; esac
}

case ${1:-} in
kernel) kernel ;;
module) module ;;
*) die "usage: build.sh kernel|module" ;;
esac
