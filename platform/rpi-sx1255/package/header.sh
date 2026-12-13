#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# FART installer for the Raspberry Pi with the SX1255 HAT, version @VERSION@.
# A shell script with a tar.gz archive after its last line.
#
#   sh fart-rpi-sx1255-@VERSION@-aarch64.run [OPTIONS]
#
# Run it as root on the Pi. "--help" lists the options. "--extract-only
# [DIR]" only unpacks the files. Built by platform/rpi-sx1255/package/build.sh
# of the FART repository.
set -eu
VERSION=@VERSION@
SHA256=@SHA256@
SKIP=@LINES@
SELF=$0

payload() { tail -n +"$SKIP" "$SELF"; }

check() {
    if command -v sha256sum >/dev/null 2>&1; then
        sum=$(payload | sha256sum | cut -d' ' -f1)
        [ "$sum" = "$SHA256" ] || {
            echo "fart-install: the installer checksum does not match, download the installer again" >&2
            exit 1
        }
    fi
}

case ${1:-} in
--extract-only)
    dir=${2:-fart-rpi-sx1255-$VERSION}
    check
    mkdir -p "$dir"
    payload | tar -xzmf - -C "$dir"
    echo "fart-install: files of $VERSION in $dir (run: sh $dir/installer/install.sh --help)"
    exit 0 ;;
--version)
    echo "$VERSION"
    exit 0 ;;
esac

check
tmp=$(mktemp -d "${TMPDIR:-/tmp}/fart-install.XXXXXX")
trap 'rm -rf "$tmp"' EXIT INT TERM HUP
payload | tar -xzmf - -C "$tmp"
rc=0
sh "$tmp/installer/install.sh" --payload "$tmp" "$@" || rc=$?
exit $rc
__FART_PAYLOAD_FOLLOWS__
