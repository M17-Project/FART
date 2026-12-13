#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# install.sh: install FART on a Raspberry Pi with the SX1255 HAT. The
# self-extracting file fart-rpi-sx1255-VERSION-aarch64.run unpacks the
# payload and runs this script with --payload DIR, and "--help" lists the
# options. The operator's manual, chapter "Raspberry Pi with the SX1255
# HAT", describes each step.
set -eu

PREFIX=/opt/fart
ETC=/etc/fart
UNITDIR=/etc/systemd/system
BOOT=/boot/firmware
BACKUPS=/var/backups/fart
MARK="# sx1255-hat (FART installer)"
PRODUCT="SX1255 HAT"
UNITS="fartd.service fart-web.service"

PAY=
CALL=
START=yes
OVERLAY=auto
UNINSTALL=no
YES=no

say() { echo "fart-install: $*"; }
warn() { echo "fart-install: warning: $*" >&2; }
die() { echo "fart-install: $*" >&2; exit 1; }

usage() {
    cat <<'EOF'
Install FART on a Raspberry Pi with the SX1255 HAT.

  sh fart-rpi-sx1255-VERSION-aarch64.run [OPTIONS]

  --callsign CALL   your callsign, written to /etc/fart/fartd.ini (without
                    it N0CALL stays, so set your callsign in the web UI
                    before you transmit)
  --overlay auto|yes|no
                    the device tree overlay of the HAT in config.txt:
                    auto (default) = only when the ID EEPROM of the HAT
                    does not load it, yes = always, no = never
  --no-start        install, but do not enable and start fartd and fart-web
  --yes             do not ask before a change of config.txt
  --uninstall       stop and remove FART (/etc/fart and the overlay line
                    stay, remove them by hand)
  --help            this text

The installer keeps an existing /etc/fart/fartd.ini, in which it comments
out the keys that this version no longer has, and puts the template of
this version next to it as fartd.ini.new. It moves the old programs to
/var/backups/fart/STAMP. The web UI then listens on port 8017 of the Pi.
EOF
}

while [ $# -gt 0 ]; do
    case $1 in
    --payload) PAY=$2; shift ;;
    --callsign) CALL=$(echo "$2" | tr a-z A-Z); shift ;;
    --overlay) OVERLAY=$2; shift ;;
    --no-start) START=no ;;
    --yes) YES=yes ;;
    --uninstall) UNINSTALL=yes ;;
    --help|-h) usage; exit 0 ;;
    *) usage >&2; die "unknown option: $1" ;;
    esac
    shift
done
case $OVERLAY in auto|yes|no) ;; *) die "--overlay takes auto, yes or no" ;; esac
[ "$(id -u)" = 0 ] || die "run it as root: sudo sh $0"

# -- uninstall ---------------------------------------------------------------

if [ "$UNINSTALL" = yes ]; then
    for u in $UNITS; do
        systemctl disable --now "$u" >/dev/null 2>&1 || true
        rm -f "$UNITDIR/$u"
    done
    systemctl daemon-reload
    for f in "$PREFIX"/bin/fart*; do
        [ -e "$f" ] && rm -f "/usr/bin/$(basename "$f")"
    done
    for p in "$PREFIX"/share/man/man*/*; do
        [ -e "$p" ] && rm -f "/usr/local/share/man/$(basename "$(dirname "$p")")/$(basename "$p")"
    done
    stamp=$(date +%Y%m%d-%H%M%S)
    if [ -d "$PREFIX" ]; then
        mkdir -p "$BACKUPS/$stamp"
        mv "$PREFIX" "$BACKUPS/$stamp/opt-fart"
    fi
    say "removed, the programs are in $BACKUPS/$stamp and /etc/fart stays"
    if grep -qF "$MARK" "$BOOT/config.txt" 2>/dev/null; then
        say "config.txt still loads the overlay sx1255-hat (the lines after \"$MARK\")"
    fi
    exit 0
fi

[ -n "$PAY" ] && [ -f "$PAY/VERSION" ] || die "run the .run file, not install.sh"
VERSION=$(sed -n 's/^version=//p' "$PAY/VERSION")

# -- checks --------------------------------------------------------------------

[ "$(uname -m)" = aarch64 ] ||
    die "this is $(uname -m): FART needs the 64-bit Raspberry Pi OS (aarch64)"
model=$(tr -d '\0' < /proc/device-tree/model 2>/dev/null || true)
case $model in
"Raspberry Pi 3"*|"Raspberry Pi 4"*|"Raspberry Pi Zero 2"*|"Raspberry Pi Compute Module 4"*)
    say "board: $model" ;;
"Raspberry Pi"*)
    warn "board: $model, FART supports only the Raspberry Pi 3, 4 and Zero 2 W" ;;
*)
    die "not a Raspberry Pi: ${model:-no /proc/device-tree/model}" ;;
esac
codename=$(. /etc/os-release && echo "${VERSION_CODENAME:-?}")
[ "$codename" = trixie ] ||
    warn "Raspberry Pi OS $codename: the package is built for trixie (Debian 13)"
[ -f "$BOOT/config.txt" ] || die "no $BOOT/config.txt"
(cd "$PAY" && sha256sum -c --quiet MANIFEST) || die "the payload does not match its MANIFEST"

hat=$(tr -d '\0' < /proc/device-tree/hat/product 2>/dev/null || true)
case $hat in
"$PRODUCT"*) say "HAT: $hat, the ID EEPROM loads the overlay" ;;
"") say "HAT: no ID EEPROM (empty or not written)" ;;
*) warn "HAT: \"$hat\" is not the $PRODUCT" ;;
esac

# Runtime packages: the ALSA library, libgpiod for fart-rpi-ctl, Python for
# fart-web, nft for the NAT of the forwarding, ping for the tests.
need=
dpkg -s libasound2t64 >/dev/null 2>&1 || need="$need libasound2t64"
dpkg -s libgpiod3 >/dev/null 2>&1 || need="$need libgpiod3"
command -v python3 >/dev/null 2>&1 || need="$need python3"
command -v nft >/dev/null 2>&1 || need="$need nftables"
command -v ping >/dev/null 2>&1 || need="$need iputils-ping"
if [ -n "$need" ]; then
    say "apt install$need"
    apt-get install -y --no-install-recommends $need >/dev/null ||
        die "apt-get install$need failed (check the network, or run apt-get update first)"
fi

# -- overlay -------------------------------------------------------------------

reboot=no
use_overlay=no
case $OVERLAY in
yes) use_overlay=yes ;;
auto) case $hat in "$PRODUCT"*) ;; *) use_overlay=yes ;; esac ;;
esac
install -m 0644 "$PAY/opt/fart/share/overlay/sx1255-hat.dtbo" "$BOOT/overlays/sx1255-hat.dtbo"
if [ "$use_overlay" = yes ] && ! grep -qF "$MARK" "$BOOT/config.txt"; then
    if grep -q '^dtoverlay=sx1255-hat' "$BOOT/config.txt"; then
        say "config.txt already loads sx1255-hat"
    else
        if [ "$YES" != yes ] && [ -t 0 ]; then
            printf 'fart-install: add dtoverlay=sx1255-hat to %s? [Y/n] ' "$BOOT/config.txt"
            read -r a
            case $a in n*|N*) die "stopped, --overlay no installs without the overlay" ;; esac
        fi
        cp "$BOOT/config.txt" "$BOOT/config.txt.before-fart"
        printf '\n%s\n[all]\ndtoverlay=sx1255-hat\n' "$MARK" >> "$BOOT/config.txt"
        say "config.txt: dtoverlay=sx1255-hat (old file: config.txt.before-fart)"
        reboot=yes
    fi
fi
if ! grep -q ' \[SX1255 *\]' /proc/asound/cards 2>/dev/null; then
    reboot=yes
fi

# -- programs ------------------------------------------------------------------

stamp=$(date +%Y%m%d-%H%M%S)
was_active=
for u in $UNITS; do
    if systemctl is-active -q "$u" 2>/dev/null; then
        was_active="$was_active $u"
        systemctl stop "$u"
    fi
done
if [ -d "$PREFIX" ]; then
    mkdir -p "$BACKUPS/$stamp"
    cp -a "$PREFIX" "$BACKUPS/$stamp/opt-fart"
    [ -d "$ETC" ] && cp -a "$ETC" "$BACKUPS/$stamp/etc-fart"
    say "backup of the old installation: $BACKUPS/$stamp"
fi
rm -rf "$PREFIX.new"
cp -a "$PAY/opt/fart" "$PREFIX.new"
cp "$PAY/VERSION" "$PREFIX.new/VERSION"
rm -rf "$PREFIX.old"
[ -d "$PREFIX" ] && mv "$PREFIX" "$PREFIX.old"
mv "$PREFIX.new" "$PREFIX"
rm -rf "$PREFIX.old"
for f in "$PREFIX"/bin/fart*; do
    ln -sf "$f" "/usr/bin/$(basename "$f")"
done
# man pages: man-db reads /usr/local/share/man
for d in "$PREFIX"/share/man/man*; do
    [ -d "$d" ] || continue
    mkdir -p "/usr/local/share/man/$(basename "$d")"
    for p in "$d"/*; do ln -sf "$p" "/usr/local/share/man/$(basename "$d")/"; done
done

# -- configuration -------------------------------------------------------------

mkdir -p "$ETC" /var/lib/fart/iq
T=$PAY/templates/fart
for f in role-hotspot.ini role-client.ini; do
    install -m 0644 "$T/$f" "$ETC/$f"
done
if [ -f "$ETC/fartd.ini" ]; then
    if ! cmp -s "$T/fartd.ini" "$ETC/fartd.ini"; then
        install -m 0644 "$T/fartd.ini" "$ETC/fartd.ini.new"
        say "kept /etc/fart/fartd.ini, the template of $VERSION is fartd.ini.new"
    fi
    # fartd refuses a key that it does not know: a key that this version
    # removed is commented out, with a line above it that says why
    python3 -I "$PAY/installer/conf-merge.py" --tag "fart-install-$VERSION" \
        --keys-from "$PAY/installer/fartd.keys" "$ETC/fartd.ini" |
        sed 's|^|fart-install: |'
else
    install -m 0644 "$T/fartd.ini" "$ETC/fartd.ini"
    say "new /etc/fart/fartd.ini"
fi
if [ -n "$CALL" ]; then
    echo "$CALL" | grep -Eq '^[A-Z0-9]{1,3}[0-9][A-Z0-9]{0,4}(-[0-9]{1,2})?$' ||
        die "--callsign $CALL: not a callsign"
    sed -i "s/^callsign = [A-Z0-9-]*/callsign = $CALL/" "$ETC/fartd.ini"
fi
call=$(sed -n 's/^callsign *= *\([A-Z0-9-]*\).*/\1/p' "$ETC/fartd.ini" | head -n 1)
if [ ! -f "$ETC/station.key" ]; then
    "$PREFIX/bin/fart-keygen" -c "${call:-N0CALL}" -o "$ETC/station.key" >/dev/null 2>/dev/null ||
        die "fart-keygen failed"
    say "station key made: $ETC/station.key"
fi
"$PREFIX/bin/fartd" -c "$ETC/fartd.ini" --check-config >/dev/null 2>"$ETC/.check" ||
    { cat "$ETC/.check" >&2; rm -f "$ETC/.check"; die "fartd refuses /etc/fart/fartd.ini"; }
rm -f "$ETC/.check"

# -- units -----------------------------------------------------------------------

for u in $UNITS; do
    install -m 0644 "$PAY/systemd/$u" "$UNITDIR/$u"
done
systemctl daemon-reload
if [ "$START" = yes ]; then
    systemctl enable -q $UNITS
    if [ "$reboot" = yes ]; then
        say "the sound card of the HAT is not there yet, so fartd and fart-web start after the reboot"
    else
        systemctl restart $UNITS
        say "fartd and fart-web started"
    fi
elif [ -n "$was_active" ]; then
    systemctl start $was_active
fi

ip=$(hostname -I 2>/dev/null | cut -d' ' -f1)
say "FART $VERSION installed"
say "web UI: http://${ip:-this-pi}:8017/ (no login, closed to the radio side)"
[ "${call:-N0CALL}" = N0CALL ] && say "set your callsign in the web UI (SET) before you transmit"
[ "$reboot" = yes ] && say "reboot now: sudo reboot"
exit 0
