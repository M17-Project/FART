#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# install.sh: the installer of FART for the LinHT Rev C. The .run file
# (platform/linht/package/build.sh) unpacks the payload and starts this
# script; a copy stays in /opt/fart/share/installer for --uninstall and
# --rollback. User documentation: the operator's manual, chapter "Install on a LinHT".
#
# Test hooks (platform/linht/tests/test_package.py): FART_ROOT installs
# into a directory tree instead of /, FART_SYSTEMCTL replaces systemctl,
# FART_DT replaces /proc/device-tree, FART_ARCH replaces uname -m,
# FART_KREL replaces uname -r.
set -eu

ROOT=${FART_ROOT:-}
SYSTEMCTL=${FART_SYSTEMCTL:-systemctl}
DT=${FART_DT:-/proc/device-tree}
ARCH=${FART_ARCH:-$(uname -m)}
KREL=${FART_KREL:-$(uname -r)}

OPT=$ROOT/opt/fart
ETC=$ROOT/etc/fart
ETCL=$ROOT/etc/linht
UNITDIR=$ROOT/etc/systemd/system
DBUSDIR=$ROOT/etc/dbus-1/system.d
SYSCONFD=$ROOT/etc/systemd/system.conf.d
LBIN=$ROOT/usr/local/bin
# The commands of FART in the PATH of every shell: the image has only
# /usr/bin:/bin:/usr/sbin:/sbin, also for a command over ssh, which reads
# no profile. So each program fart* of /opt/fart/bin and man get a
# relative link in /usr/bin (path_links).
UBIN=$ROOT/usr/bin
LINK_TO=../../opt/fart/bin
BACKUPS=$ROOT/var/backups/fart
STOCK_STATE=$BACKUPS/stock-state
LOG=$ROOT/var/log/fart-install.log
KEEP=5
# rtc1-hctosys.service: the package brings it, unless the image has its
# own (image v0.2.0). Then only this drop-in goes to the unit of the
# image: it adds the mark for the field UI that the clock came from rtc1.
RTC_DROPIN=$UNITDIR/rtc1-hctosys.service.d/50-fart-mark.conf
# The SoC watchdog (RuntimeWatchdogSec of systemd): the package sets it in
# /etc/systemd/system.conf.d/10-watchdog.conf, unless the image sets it
# itself (image v0.2.0: 10-linht-watchdog.conf).
IMAGE_WATCHDOG=
for f in lib/systemd/system.conf.d/10-linht-watchdog.conf \
         usr/lib/systemd/system.conf.d/10-linht-watchdog.conf; do
    [ -e "$ROOT/$f" ] && IMAGE_WATCHDOG=/$f
done
# The permanent drop-in of the USB network (fart-link usb-setup): the
# route to the FART link network in the DHCP lease of the laptop.
USB_DROPIN=60-fart-usb.conf
NETDIR=$ROOT/etc/systemd/network

# Units of FART that run in the background. A field test or a PA test
# must not be cut by an upgrade.
STOP_UNITS="fart-field.target fart-link.target fart-field-ui.service \
fart-field-log.service fart-link-net.service fart-link-quiet.service fartd.service"
TEST_UNITS="fart-field-test@* fart-pa-test@*"
# Stock units of the image that use what FART needs: the stock GUI drives
# the SX1255, the RF switch, the keypad and the display.
STOCK_GUI=linht-gui-test.service
# The volume knob service of the image: it reads the knob through the ADC
# of the SoC. Where that ADC is missing (Rev C stock image: "ADC
# calibration failed" at boot) it exits and systemd restarts it every 5 s.
VOLUME=linht-volume-ctrl.service
KNOB=${FART_KNOB:-/sys/bus/iio/devices/iio:device0/in_voltage0_raw}
DBUS_FILES="org.m17project.linht.Charger1.conf org.m17project.linht.Gnss1.conf"

# linht-chargerd and linht-gnssd: the stock image has neither, so the
# package brings them (/usr/local/bin, units in /etc/systemd/system). A
# daemon that the image ships itself (its unit in /lib/systemd/system or
# /usr/lib/systemd/system, or its program in /usr/bin) is the image's:
# the installer does not install or replace it and keeps its
# configuration. FART needs both running, so the installer enables a
# daemon that the image ships disabled (image v0.2.0: linht-gnssd), and
# --uninstall disables it again (record_stock_state). This goes away when
# the image ships both.
# image_unit UNIT: true when the image ships UNIT.
image_unit() {
    [ -e "$ROOT/lib/systemd/system/$1" ] || [ -e "$ROOT/usr/lib/systemd/system/$1" ]
}
OUR_DAEMONS= IMAGE_DAEMONS=
for dm in linht-chargerd linht-gnssd; do
    if image_unit "$dm.service" || [ -e "$ROOT/usr/bin/$dm" ]; then
        IMAGE_DAEMONS="$IMAGE_DAEMONS $dm"
    else
        OUR_DAEMONS="$OUR_DAEMONS $dm"
    fi
done
OUR_UNITS=$(for dm in $OUR_DAEMONS; do printf '%s.service ' "$dm"; done)
IMAGE_UNITS=$(for dm in $IMAGE_DAEMONS; do printf '%s.service ' "$dm"; done)
ENABLE_UNITS="rtc1-hctosys.service $OUR_UNITS $IMAGE_UNITS fart-field.target"

# image_file FILE: true for a file of the payload that the image ships
# itself: rtc1-hctosys.service, or a program, unit, D-Bus policy or
# configuration of a daemon of the image.
image_file() {
    case $(basename "$1") in
    rtc1-hctosys.service) image_unit rtc1-hctosys.service; return ;;
    linht-chargerd*|chargerd.conf|*.Charger1.conf) dm=linht-chargerd ;;
    linht-gnssd*|gnssd.conf|*.Gnss1.conf) dm=linht-gnssd ;;
    *) return 1 ;;
    esac
    case " $IMAGE_DAEMONS " in *" $dm "*) return 0 ;; esac
    return 1
}

PAYLOAD=
MODE=install
DRY=0
YES=0
FORCE=0
START=1
REBOOT=ask
PURGE=0
CALLSIGN='' ADDRESS='' IPV4='' RBSTAMP='' BACKUP_STAMP='' KEEP_BACKUP=''

usage() {
    cat <<'EOF'
FART installer for the LinHT Rev C (run as root on the unit)

  sh fart-linht-revC-VERSION-aarch64.run [OPTIONS]

Install or upgrade (the default):
  --callsign CALL   your callsign (asked on a first install)
  --address auto    node address from the callsign, radio0 10.73.H.L/16 (the
                    default of a first install)
  --address N       use a fixed station number from 1 to 254 (node address
                    N, radio0 10.73.0.N/24)
  --ipv4 A.B.C.D/N  IPv4 address of radio0 instead
  --yes             do not ask; a first install then needs --callsign
  --no-start        do not start FART now (it starts at the next boot)
  --reboot          reboot at the end without asking
  --no-reboot       do not reboot and do not ask
  --force           install even while a field or PA test runs, and stop
                    the test
  --dry-run         show what would change, change nothing

Other actions:
  --rollback [STAMP]  put back the files of the last backup (or of STAMP)
  --list-backups      list the backups in /var/backups/fart
  --uninstall         remove FART, start the stock GUI again; the
                      configuration in /etc/fart and /etc/linht stays
  --uninstall --purge also remove /etc/fart and /etc/linht (a backup is kept)
  --extract-only [DIR] unpack the package into DIR (default
                      fart-linht-revC-VERSION) and install nothing
  --version           version of this package
  --help              this text

Log: /var/log/fart-install.log (lost at reboot, a copy goes to /opt/fart/log).
EOF
}

# --- output and log --------------------------------------------------------

mkdir -p "$(dirname "$LOG")" 2>/dev/null || true
log() { echo "$(date -u +%Y-%m-%dT%H:%M:%SZ) $*" >>"$LOG" 2>/dev/null || true; }
say() { echo "fart-install: $*"; log "$*"; }
warn() { echo "fart-install: warning: $*" >&2; log "warning: $*"; }
die() { echo "fart-install: $*" >&2; log "error: $*"; exit 1; }

# run CMD...: run a command that changes the system, or only show it.
run() {
    if [ "$DRY" = 1 ]; then
        echo "  [dry-run] $*"
        return 0
    fi
    log "+ $*"
    "$@" >>"$LOG" 2>&1
}

sctl() { $SYSTEMCTL "$@" 2>/dev/null; }
is_active() { sctl is-active -q "$1"; }
is_enabled() { sctl is-enabled -q "$1"; }
unit_known() { sctl cat "$1" >/dev/null; }
# One word: enabled, disabled, masked, static, not-found... or absent.
enable_state() {
    st=$(sctl is-enabled "$1" | head -n 1) || true
    echo "${st:-absent}"
}

# --- options ---------------------------------------------------------------

while [ $# -gt 0 ]; do
    case $1 in
    --payload) PAYLOAD=$2; shift 2 ;;
    --callsign) CALLSIGN=$2; shift 2 ;;
    --address) ADDRESS=$2; shift 2 ;;
    --ipv4) IPV4=$2; shift 2 ;;
    --yes|-y) YES=1; shift ;;
    --no-start) START=0; shift ;;
    --reboot) REBOOT=yes; shift ;;
    --no-reboot) REBOOT=no; shift ;;
    --force) FORCE=1; shift ;;
    --dry-run|-n) DRY=1; shift ;;
    --uninstall) MODE=uninstall; shift ;;
    --purge) PURGE=1; shift ;;
    --rollback)
        MODE=rollback; shift
        case ${1:-} in ''|-*) ;; *) RBSTAMP=$1; shift ;; esac ;;
    --list-backups) MODE=list; shift ;;
    --version) MODE=version; shift ;;
    -h|--help) usage; exit 0 ;;
    *) usage >&2; die "unknown option $1" ;;
    esac
done
[ -n "$PAYLOAD" ] || PAYLOAD=$(cd "$(dirname "$0")/.." && pwd)
[ -f "$PAYLOAD/VERSION" ] || die "no payload in $PAYLOAD"
NEW_VERSION=$(sed -n 's/^version=//p' "$PAYLOAD/VERSION")
NEW_COMMIT=$(sed -n 's/^commit=//p' "$PAYLOAD/VERSION")
STAMP=$(date -u +%Y%m%dT%H%M%SZ)
TMP=$(mktemp -d "${TMPDIR:-/tmp}/fart-install-work.XXXXXX")
trap 'rm -rf "$TMP"' EXIT INT TERM HUP

[ "$MODE" = version ] && { echo "$NEW_VERSION"; exit 0; }

# --- checks ----------------------------------------------------------------

dt_has() { tr '\0' '\n' <"$DT/$1" 2>/dev/null | grep -qx "$2"; }

check_board() {
    [ "$ARCH" = aarch64 ] || die "this is $ARCH, the package is for aarch64 (LinHT)"
    model=$(tr -d '\0' <"$DT/model" 2>/dev/null || true)
    case $model in
    LinHT*) ;;
    *) die "this is not a LinHT (device tree model: '${model:-none}')" ;;
    esac
    dt_has compatible fsl,imx93 || die "this is not an i.MX93 (device tree compatible)"
    # Rev C has its own 12 MHz clock for the audio codec (Y2) in the
    # device tree; Rev B takes the codec clock from the SAI and has the
    # GPIO3_IO7 hog. The model string is "LinHT" on both.
    if [ ! -e "$DT/clock-aic3100-mclk" ]; then
        die "this installer requires a LinHT Rev C with the stock image, and the device tree has no clock-aic3100-mclk"
    fi
}

# The module linht-m33 loads only into the kernel it was built for, and
# the release of that kernel is the first word of its vermagic. The module
# of a package for another kernel is left out (KMOD_SKIP), and the rest is
# installed, so that linht-hwd works and only linht-m33 is unavailable.
KMOD_SKIP=0
check_kmod() {
    ko=$PAYLOAD/opt/fart/lib/modules/linht-m33.ko
    [ -f "$ko" ] || return 0
    vm=$(tr '\0' '\n' <"$ko" | sed -n 's/^vermagic=//p' | head -n 1)
    [ "${vm%% *}" = "$KREL" ] && return 0
    KMOD_SKIP=1
    warn "the module linht-m33.ko of this package is built for the kernel '${vm%% *}', but this unit runs '$KREL', so it is not installed and the backend linht-m33 is unavailable (linht-hwd works). Build the module for the kernel of this image (its pins in platform/linht/m33/kmod/kernel.conf, then make -C platform/linht/m33/kmod kernel module, see platform/linht/m33/README.md) and the package with M33_KMOD=build/kmod/linht-m33.ko"
}

check_root() {
    [ -n "$ROOT" ] && return 0
    [ "$(id -u)" = 0 ] || die "run it as root"
}

check_first_boot() {
    if is_enabled linht-first-boot.service; then
        die "the first-boot set-up of the stock image has not run yet: switch the unit on, wait until it rebooted by itself, then run the installer"
    fi
}

running_tests() {
    sctl list-units --plain --no-legend --state=active $TEST_UNITS |
        awk '{print $1}' | grep . || true
}

check_tests() {
    t=$(running_tests)
    [ -z "$t" ] && return 0
    if [ "$FORCE" = 1 ]; then
        warn "stopping the running test: $t"
    else
        die "a test runs: $t. Stop it in the field UI (or use --force)"
    fi
}

check_libs() {
    # Every program finds its libraries and symbols on this image.
    [ -n "$ROOT" ] && return 0
    command -v ldd >/dev/null 2>&1 || { warn "no ldd: library check skipped"; return 0; }
    bad=
    for f in "$PAYLOAD"/opt/fart/bin/* "$PAYLOAD"/usr/local/bin/*; do
        head -c 4 "$f" 2>/dev/null | grep -q 'ELF' || continue
        out=$(ldd -r "$f" 2>&1 || true)
        if echo "$out" | grep -qE 'not found|undefined symbol|version .* not found'; then
            bad="$bad $(basename "$f")"
            echo "$out" | grep -E 'not found|undefined symbol' | head -n 5 >&2
        fi
    done
    [ -z "$bad" ] || die "libraries missing on this image for:$bad"
}

check_python() {
    [ -n "$ROOT" ] && return 0
    command -v python3 >/dev/null 2>&1 || die "python3 is not on this image"
}

# --- installed version and backups -----------------------------------------

old_version() {
    if [ -f "$OPT/VERSION" ]; then
        sed -n 's/^version=//p' "$OPT/VERSION"
    elif [ -x "$OPT/bin/fartd" ]; then
        echo "manual-$(cat "$OPT/COMMIT" 2>/dev/null || echo unknown)"
    fi
}

# The paths that the installer owns or changes (relative to /).
managed_paths() {
    echo opt/fart/bin opt/fart/share opt/fart/lib opt/fart/include \
        opt/fart/VERSION opt/fart/COMMIT \
        etc/fart etc/linht usr/local/bin/linht-chargerd usr/local/bin/linht-gnssd \
        etc/systemd/system.conf.d/10-watchdog.conf "${RTC_DROPIN#$ROOT/}" \
        lib/firmware/fart-m33.elf
    for f in "$PAYLOAD"/systemd/*; do echo "etc/systemd/system/$(basename "$f")"; done
    for f in $DBUS_FILES; do echo "etc/dbus-1/system.d/$f"; done
    usb_dropins | sed "s|^$ROOT/||"
}

# The drop-ins of the USB network that the installer wrote (one per
# .network file, in practice the one of usb0).
usb_dropins() {
    for f in "$NETDIR"/*.network.d/$USB_DROPIN; do
        [ -e "$f" ] && echo "$f"
    done
    return 0
}

usb_dropins_sum() {
    for f in $(usb_dropins); do echo "$f $(cksum < "$f")"; done
}

networkd_reload() {
    [ -n "$ROOT" ] && return 0
    command -v networkctl >/dev/null 2>&1 || return 0
    run networkctl reload || warn "networkctl reload failed"
}

# The route to the link network in the lease of the laptop on the USB
# link. It does not change any address: the unit keeps 10.17.x.17, the
# laptop 10.17.x.1. A laptop gets it at its next lease (a USB reconnect).
usb_route() {
    if [ "$DRY" = 1 ]; then
        out=$(python3 -I "$PAYLOAD/opt/fart/bin/fart-link" usb-setup ${ROOT:+--root "$ROOT"} \
              --conf "$TMP/stage/fart/link.conf" --fartd-ini "$TMP/stage/fart/fartd.ini" \
              --dry-run 2>&1) || { warn "laptop route: $out"; return 0; }
    else
        out=$(python3 -I "$OPT/bin/fart-link" usb-setup ${ROOT:+--root "$ROOT"} 2>&1) ||
            { warn "laptop route: $out (the link mode then needs a route on the laptop, see the manual)"; return 0; }
    fi
    say "laptop route: ${out#fart-link: }"
}

unit_states() {
    for f in "$PAYLOAD"/systemd/*; do
        image_file "$f" && continue
        u=$(basename "$f")
        case $u in *@.service) continue ;; esac
        echo "$u $(enable_state "$u")"
    done
    for u in $STOCK_GUI linht-zmq-proxy.service ntpd.service $VOLUME; do
        echo "$u $(enable_state "$u")"
    done
}

# backup: the managed files and the enable state of the units in
# /var/backups/fart/$STAMP. It is written under a hidden name and renamed
# when it is complete, so that a directory with a stamp as its name is
# always a whole backup. Then only the newest $KEEP stay; a rollback names
# its source in KEEP_BACKUP, which stays too.
backup() {
    if [ "$DRY" = 1 ]; then
        echo "  [dry-run] backup of the installed files to /var/backups/fart/$STAMP"
        return 0
    fi
    # Two runs in one second would share a stamp: the second waits for
    # its own, so that it does not take the place of the first backup.
    while [ -e "$BACKUPS/$STAMP" ]; do
        sleep 1
        STAMP=$(date -u +%Y%m%dT%H%M%SZ)
    done
    d=$BACKUPS/$STAMP
    part=$BACKUPS/.partial-$STAMP
    mkdir -p "$BACKUPS"
    # the remains of a run that stopped in the middle of its backup
    rm -rf "$BACKUPS"/.partial-*
    mkdir "$part"
    # the backup has the secret key of the unit
    chmod 0700 "$BACKUPS" "$part"
    list=
    for p in $(managed_paths); do
        [ -e "$ROOT/$p" ] && list="$list $p"
    done
    # shellcheck disable=SC2086
    tar -C "$ROOT/" -czf "$part/files.tar.gz" $list
    unit_states > "$part/units"
    echo "${OLD:-none}" > "$part/version"
    mv "$part" "$d"
    BACKUP_STAMP=$STAMP
    say "backup: /var/backups/fart/$STAMP ($(du -sh "$d" | cut -f1))"
    # keep the newest $KEEP
    ls -1d "$BACKUPS"/2*/ 2>/dev/null | sed 's|/$||' | grep -vxF "${KEEP_BACKUP:-/}" | sort -r |
        tail -n +$((KEEP + 1)) |
        while read -r old; do rm -rf "$old"; log "old backup removed: $old"; done
}

# The state of the stock units before the first install, for --uninstall.
record_stock_state() {
    # Stock units whose state the installer may change. A unit that is
    # not in the file yet (an older installer wrote it) is added with its
    # state now, before this run changes it.
    if [ "$DRY" = 1 ]; then
        [ -f "$STOCK_STATE" ] ||
            echo "  [dry-run] record the state of the stock units in /var/backups/fart/stock-state"
        return 0
    fi
    new=0
    [ -f "$STOCK_STATE" ] || new=1
    mkdir -p "$BACKUPS"
    touch "$STOCK_STATE"
    # a line without a state (written by 20261120-fe5c612 and older)
    sed -i '/^[^ ]*$/d' "$STOCK_STATE"
    for u in $STOCK_GUI ntpd.service $VOLUME $IMAGE_UNITS; do
        grep -q "^$u " "$STOCK_STATE" ||
            echo "$u $(enable_state "$u")" >> "$STOCK_STATE"
    done
    [ "$new" = 1 ] || return 0
    # Our units that the image or an earlier manual install had.
    for u in $ENABLE_UNITS; do
        [ -e "$UNITDIR/$u" ] && echo "$u preexisting" >> "$STOCK_STATE"
    done
    # A manual install before the package: the stock GUI state that
    # "fart-mode enable" recorded is the real stock state.
    if [ -f "$ETC/stock-gui-was-enabled" ] && [ "$(cat "$ETC/stock-gui-was-enabled")" = yes ]; then
        sed -i "s/^$STOCK_GUI .*/$STOCK_GUI enabled/" "$STOCK_STATE"
    fi
    return 0
}

# --- configuration ---------------------------------------------------------

# set_key FILE SECTION KEY VALUE: change one key in place (as fart-mode).
set_key() {
    awk -v sec="[$2]" -v key="$3" -v val="$4" '
        /^\[/ { insec = ($0 == sec) }
        insec && $0 ~ "^[ \t]*" key "[ \t]*=" && !done {
            c = ""
            if (match($0, /[ \t]+#.*$/)) c = substr($0, RSTART)
            print key " = " val c; done = 1; next
        }
        { print }
        END { if (!done) exit 3 }
    ' "$1" > "$1.tmp" || { rm -f "$1.tmp"; die "key [$2] $3 not in $1"; }
    mv "$1.tmp" "$1"
}

get_key() {  # FILE SECTION KEY
    awk -v sec="[$2]" -v key="$3" '
        /^\[/ { insec = ($0 == sec) }
        insec && $0 ~ "^[ \t]*" key "[ \t]*=" {
            sub(/^[^=]*=[ \t]*/, ""); sub(/[ \t]+#.*$/, ""); sub(/[ \t]*$/, ""); print; exit
        }' "$1" 2>/dev/null || true
}

get_flat() {  # FILE KEY (no sections)
    sed -n "s/^[ \t]*$2[ \t]*=[ \t]*\([^# \t]*\).*/\1/p" "$1" 2>/dev/null | head -n 1
}

# Build the new /etc/fart and /etc/linht in $TMP/stage, from the files of
# the unit (if any) and the templates of the payload.
stage_config() {
    s=$TMP/stage
    mkdir -p "$s/fart" "$s/linht"
    [ -d "$ETC" ] && cp -p "$ETC"/* "$s/fart/" 2>/dev/null || true
    [ -d "$ETCL" ] && cp -p "$ETCL"/* "$s/linht/" 2>/dev/null || true
    # The keys are not configuration: the secret key keeps its mode 0600
    # and fartd writes the known keys (station_key() looks after them).
    for f in $KEY_FILES; do rm -f "$s/fart/$f"; done
    merge="python3 -I $PAYLOAD/installer/conf-merge.py --tag fart-install-$NEW_VERSION"
    # A profile that this version does not have is commented out of every
    # file of /etc/fart, so that fartd starts after the upgrade.
    profiles="--profiles-from $PAYLOAD/templates/fart/fartd.ini"
    # fartd refuses a key that it does not know: a key of its files (the
    # *.ini) that this version removed is commented out.
    keys="--keys-from $PAYLOAD/installer/fartd.keys"
    for t in "$PAYLOAD"/templates/fart/*; do
        f=$s/fart/$(basename "$t")
        if [ ! -f "$f" ]; then
            cp "$t" "$f"; chmod 0644 "$f"
            echo "$(basename "$t"): new"
        else
            case $(basename "$t") in
            # The TX levels of the field test are calibration data of
            # the package; pa_allow and pa_max_drive are the user's.
            field-test.conf) $merge $profiles --owned 'level_*' "$f" "$t" ;;
            *.ini) $merge $profiles $keys "$f" "$t" ;;
            *) $merge $profiles "$f" "$t" ;;
            esac | sed "s|^$s/fart/||"
        fi
    done
    # radio.ini of the SET screen has no template, only the profile and
    # key rules
    if [ -f "$s/fart/radio.ini" ]; then
        $merge $profiles $keys "$s/fart/radio.ini" | sed "s|^$s/fart/||"
    fi
    for t in "$PAYLOAD"/templates/linht/*; do
        image_file "$t" && continue
        f=$s/linht/$(basename "$t")
        if [ ! -f "$f" ]; then
            cp "$t" "$f"; chmod 0644 "$f"
            echo "linht/$(basename "$t"): new"
        else
            # GNSS on with FART: the empty "settings" of the package wins
            # over a path to settings.yaml (gnssd_settings_restore)
            case $(basename "$t") in
            gnssd.conf) $merge --owned settings "$f" "$t" ;;
            *) $merge "$f" "$t" ;;
            esac | sed "s|^$s/||"
        fi
    done
    gnssd_settings_image "$s/linht/gnssd.conf"
    gnss_time_check "$s/linht/gnssd.conf"
    ini=$s/fart/fartd.ini
    # As "fart-mode install": the include line of the SET screen, the
    # whole 70 cm band, and the TX power levels of the template.
    if ! grep -q '^include *= *-/etc/fart/radio.ini' "$ini"; then
        printf '\n# The settings of the radio menu of the field UI (missing file: none).\ninclude = -/etc/fart/radio.ini\n' >> "$ini"
        echo "fartd.ini: include of /etc/fart/radio.ini added"
    fi
    # The roles: role.ini of SET, Role after the radio settings. The
    # examples silent-client.ini and silent-hotspot.ini of older versions
    # are gone (role-client.ini and role-hotspot.ini replace them), so an
    # include line of theirs is commented out.
    if grep -q "$SILENT_INCLUDE" "$ini"; then
        sed -i "s@^\(${SILENT_INCLUDE#^}.*\)\$@# removed by fart-install-$NEW_VERSION, choose the role in SET, Role: \1@" "$ini"
        echo "fartd.ini: include of silent-*.ini commented out, choose the role in SET, Role"
    fi
    if ! grep -q '^include *= *-/etc/fart/role.ini' "$ini"; then
        printf '# The role of SET, Role (missing file: the role peer).\ninclude = -/etc/fart/role.ini\n' >> "$ini"
        echo "fartd.ini: include of /etc/fart/role.ini added"
    fi
    for f in $OLD_CONFIGS; do
        [ -f "$s/fart/$f" ] && rm -f "$s/fart/$f" && echo "$f: removed"
    done
    if grep -q -- '--tx-min-hz 438040000 --tx-max-hz 438160000' "$ini"; then
        sed -i 's/--tx-min-hz 438040000 --tx-max-hz 438160000/--tx-min-hz 430000000 --tx-max-hz 440000000 --tx-bw-hz %b/' "$ini"
        echo "fartd.ini: transmit range 430 to 440 MHz"
    fi
    sh "$PAYLOAD/opt/fart/bin/fart-mode" merge-levels "$ini" "$PAYLOAD/templates/fart/fartd.ini" |
        sed 's|^fart-mode: [^:]*: |fartd.ini: |'
    rm -f "$s"/fart/fartd.ini.bak-levels-*
    if [ -n "$CALLSIGN" ]; then
        set_key "$ini" station callsign "$CALLSIGN"; echo "fartd.ini: callsign $CALLSIGN"
    fi
    if [ -n "$ADDRESS" ]; then
        set_key "$ini" station address "$ADDRESS"; echo "fartd.ini: address $ADDRESS"
    fi
    if [ -n "$IPV4" ]; then
        set_key "$ini" net ipv4 "$IPV4"; echo "fartd.ini: radio0 $IPV4"
    fi
}

# The PA lock as fartd sees it: [txpower] pa_allow of fartd.ini, replaced
# by radio.ini when that file has it; and pa_allow of field-test.conf.
pa_state() {  # DIR
    a=$(get_key "$1/fartd.ini" txpower pa_allow)
    r=$(get_key "$1/radio.ini" txpower pa_allow)
    [ -n "$r" ] && a=$r
    echo "fartd ${a:-no}, field test $(get_flat "$1/field-test.conf" pa_allow)"
}

# --- station key -----------------------------------------------------------

# The files of signed links in /etc/fart: the key pair of the unit, the
# old pair of a "New key" of the field UI, the keys of the other stations.
# An install, an upgrade and a rollback never replace them.
KEY_FILES="station.key station.key.pub station.key.old station.key.old.pub known_keys"
# Files of /etc/fart that older versions installed and this one does not:
# role-client.ini and role-hotspot.ini replace the examples of the silent
# hotspot. SILENT_INCLUDE: an include line of theirs in fartd.ini.
OLD_CONFIGS="silent-client.ini silent-hotspot.ini"
SILENT_INCLUDE='^include *= *-\{0,1\}/etc/fart/silent-\(client\|hotspot\)\.ini'

# The station key configured by [auth] key of fartd.ini: the installer
# creates it with the callsign only if the file is missing and never
# replaces it. The callsign in the public key file follows the configured
# callsign. The
# directory of the replay state of fartd ([auth] state_file).
station_key() {  # FART_KEYGEN
    kg=$1
    ini=$ETC/fartd.ini
    [ "$DRY" = 1 ] && ini=$TMP/stage/fart/fartd.ini
    key=$(get_key "$ini" auth key)
    [ -n "$key" ] || { say "station key: not used (no [auth] key in fartd.ini)"; return 0; }
    call=$(get_key "$ini" station callsign)
    sf=$(get_key "$ini" auth state_file)
    if [ -n "$sf" ] && [ ! -d "$ROOT$(dirname "$sf")" ]; then
        run install -d -m 0755 "$ROOT$(dirname "$sf")"
    fi
    if [ ! -f "$ROOT$key" ]; then
        if [ "$DRY" = 1 ]; then
            echo "  [dry-run] new station key $key for $call"
            return 0
        fi
        "$kg" -c "$call" -o "$ROOT$key" >/dev/null 2>"$TMP/keygen" ||
            die "fart-keygen: $(cat "$TMP/keygen"). fartd needs the key: fart-keygen -c $call -o $key"
        log "station key made: $key, $(grep '^fingerprint' "$TMP/keygen")"
        say "station key: new, $key"
        return 0
    fi
    pub=$ROOT$key.pub
    [ "$(cut -d' ' -f1 "$pub" 2>/dev/null)" = "$call" ] && return 0
    if [ "$DRY" = 1 ]; then
        echo "  [dry-run] $key.pub for the callsign $call"
        return 0
    fi
    if "$kg" -p "$ROOT$key" -c "$call" >"$pub.tmp" 2>/dev/null; then
        chmod 0644 "$pub.tmp"
        mv "$pub.tmp" "$pub"
        say "station key: $key.pub for the callsign $call"
    else
        rm -f "$pub.tmp"
        warn "fart-keygen -p $key failed: $key.pub keeps its callsign"
    fi
}

# The fingerprint of the station key, for the summary.
key_fp() {  # INI
    key=$(get_key "$1" auth key)
    [ -n "$key" ] || { echo "none (no [auth] key in fartd.ini)"; return 0; }
    [ -f "$ROOT$key" ] || { echo "none yet, made at the install"; return 0; }
    fp=$("$OPT/bin/fart-keygen" -p "$ROOT$key" 2>&1 >/dev/null |
         sed -n 's/^fingerprint: //p')
    echo "${fp:-?} ($key)"
}

# --- station settings of a first install -----------------------------------

valid_call() {
    echo "$1" | grep -qE '^[A-Z0-9]{3,8}(-[A-Z0-9]{1,3})?(/[A-Z0-9]{1,4})?$' &&
        [ ${#1} -le 16 ]
}

# The callsign: the installer prompts for it unless --callsign is set. The
# node address is automatic (address = auto of the template, derived from
# the callsign) unless you use --address N.
ask_station() {
    if [ -z "$CALLSIGN" ]; then
        if [ "$YES" = 1 ] || [ ! -t 0 ]; then
            die "first install: give your callsign with --callsign CALL"
        fi
        while :; do
            printf 'Your callsign (sent in every HELLO): '
            read -r CALLSIGN || die "no answer"
            CALLSIGN=$(echo "$CALLSIGN" | tr 'a-z' 'A-Z')
            valid_call "$CALLSIGN" && break
            echo "  not a callsign (letters and digits, for example N5CALL or N1CALL-2)"
        done
    fi
}

check_station() {
    if [ -n "$CALLSIGN" ]; then
        CALLSIGN=$(echo "$CALLSIGN" | tr 'a-z' 'A-Z')
        valid_call "$CALLSIGN" || die "not a callsign: $CALLSIGN"
    fi
    if [ "$ADDRESS" = auto ]; then
        [ -n "$IPV4" ] || IPV4=auto
    elif [ -n "$ADDRESS" ]; then
        case $ADDRESS in
        0x*|0X*) n=$((ADDRESS)) ;;
        *[!0-9]*) die "--address: auto, a number 1..254 or 0xNNNN" ;;
        *) n=$ADDRESS ;;
        esac
        [ "$n" -ge 1 ] && [ "$n" -le 65534 ] || die "--address: 1..254 (or up to 0xFFFE)"
        ADDRESS=$(printf '0x%04x' "$n")
        if [ -z "$IPV4" ]; then
            if [ "$n" -le 254 ]; then
                IPV4=10.73.0.$n/24
            else
                warn "address $ADDRESS above 254: radio0 keeps its IPv4 address (use --ipv4)"
            fi
        fi
    fi
    if [ -n "$IPV4" ] && [ "$IPV4" != auto ]; then
        echo "$IPV4" | grep -qE '^([0-9]{1,3}\.){3}[0-9]{1,3}/[0-9]{1,2}$' ||
            die "--ipv4: A.B.C.D/N or auto"
    fi
}

# --- install steps ---------------------------------------------------------

# copy_if FILE DEST MODE: install a file when it differs; prints the name.
copy_if() {
    if [ -f "$2" ] && cmp -s "$1" "$2"; then
        return 1
    fi
    run install -D -m "$3" "$1" "$2"
    return 0
}

install_files() {
    n=0
    for f in "$PAYLOAD"/opt/fart/bin/*; do
        copy_if "$f" "$OPT/bin/$(basename "$f")" 0755 && n=$((n + 1)) || true
    done
    (cd "$PAYLOAD/opt/fart/share" && find . -type f | sed 's|^\./||') | while read -r f; do
        m=0644; [ -x "$PAYLOAD/opt/fart/share/$f" ] && m=0755
        copy_if "$PAYLOAD/opt/fart/share/$f" "$OPT/share/$f" $m || true
    done
    # the module linht-m33 when the package has one (it is built for one
    # kernel)
    for f in "$PAYLOAD"/opt/fart/lib/modules/*; do
        [ -f "$f" ] || continue
        [ "$KMOD_SKIP" = 1 ] && [ "$(basename "$f")" = linht-m33.ko ] && continue
        copy_if "$f" "$OPT/lib/modules/$(basename "$f")" 0644 || true
    done
    # Earlier packages had the static libraries of the RF path helper with
    # their headers for a build on the unit, which fart-deploy no longer
    # does.
    for f in "$OPT"/lib/*.a "$OPT"/include/*.h; do
        [ -f "$f" ] && run rm -f "$f"
    done
    [ "$DRY" = 1 ] || rmdir "$OPT/include" 2>/dev/null || true
    # the firmware of the backend linht-m33, where remoteproc looks for
    # it; the shared region comes from the device tree of the image, or on
    # an older image from a boot script (/opt/fart/share/m33/README.md)
    if [ -f "$PAYLOAD/opt/fart/share/m33/fart-m33.elf" ]; then
        copy_if "$PAYLOAD/opt/fart/share/m33/fart-m33.elf" "$ROOT/lib/firmware/fart-m33.elf" 0644 ||
            true
    fi
    for f in install.sh conf-merge.py; do
        copy_if "$PAYLOAD/installer/$f" "$OPT/share/installer/$f" 0755 || true
    done
    copy_if "$PAYLOAD/MANIFEST" "$OPT/share/installer/MANIFEST" 0644 || true
    say "programs: $n of $(ls "$PAYLOAD"/opt/fart/bin | wc -l) in /opt/fart/bin changed"
    DAEMONS_CHANGED=
    for dm in $IMAGE_DAEMONS; do
        say "$dm: the image has it, its version is used"
        # our copy of an earlier install (program, unit, D-Bus policy below)
        # would hide the one of the image
        for f in "$LBIN/$dm" "$UNITDIR/$dm.service"; do
            [ -e "$f" ] && run rm -f "$f" && DAEMONS_CHANGED="$DAEMONS_CHANGED $dm.service" || true
        done
    done
    if image_unit rtc1-hctosys.service; then
        # our unit of an earlier install would hide the one of the image
        if [ -e "$UNITDIR/rtc1-hctosys.service" ]; then
            run rm -f "$UNITDIR/rtc1-hctosys.service"
        fi
        copy_if "$PAYLOAD/systemd-dropin/rtc1-hctosys-mark.conf" "$RTC_DROPIN" 0644 &&
            say "rtc1-hctosys.service: the image has it, a drop-in adds the mark of the RTC time" || true
    fi
    for f in "$PAYLOAD"/usr/local/bin/*; do
        image_file "$f" && continue
        b=$(basename "$f")
        copy_if "$f" "$LBIN/$b" 0755 && DAEMONS_CHANGED="$DAEMONS_CHANGED $b.service" || true
    done
    for f in "$PAYLOAD"/systemd/*; do
        image_file "$f" && continue
        b=$(basename "$f")
        if copy_if "$f" "$UNITDIR/$b" 0644; then
            case $b in linht-*.service) DAEMONS_CHANGED="$DAEMONS_CHANGED $b" ;; esac
            say "unit $b"
        fi
    done
    if [ -n "$IMAGE_WATCHDOG" ]; then
        # our setting of an earlier install is not needed
        if [ -e "$SYSCONFD/10-watchdog.conf" ]; then
            run rm -f "$SYSCONFD/10-watchdog.conf"
        fi
        say "SoC watchdog: the image sets it ($IMAGE_WATCHDOG)"
    else
        for f in "$PAYLOAD"/systemd-conf/*; do
            copy_if "$f" "$SYSCONFD/$(basename "$f")" 0644 &&
                say "SoC watchdog: $(basename "$f"), active after a reboot" || true
        done
    fi
    DBUS_CHANGED=0
    for f in "$PAYLOAD"/dbus/*; do
        if image_file "$f"; then
            [ -e "$DBUSDIR/$(basename "$f")" ] && run rm -f "$DBUSDIR/$(basename "$f")" && DBUS_CHANGED=1 || true
            continue
        fi
        copy_if "$f" "$DBUSDIR/$(basename "$f")" 0644 && { DBUS_CHANGED=1; say "D-Bus policy $(basename "$f")"; } || true
    done
}

# Links /usr/bin/fart* -> ../../opt/fart/bin/fart*: one for each program
# fart* there and one for man (mandoc), none to a program that is gone. A
# file of the image with the same name stays.
path_links() {
    for f in "$OPT"/bin/fart* "$OPT"/bin/man; do
        [ -f "$f" ] || continue
        b=$(basename "$f")
        [ "$(readlink "$UBIN/$b" 2>/dev/null)" = "$LINK_TO/$b" ] && continue
        if [ -e "$UBIN/$b" ] || [ -L "$UBIN/$b" ]; then
            warn "/usr/bin/$b belongs to the image: no link"
            continue
        fi
        run mkdir -p "$UBIN"
        run ln -s "$LINK_TO/$b" "$UBIN/$b"
    done
    for l in "$UBIN"/fart* "$UBIN"/man; do
        t=$(readlink "$l" 2>/dev/null) || continue
        case $t in "$LINK_TO"/*) ;; *) continue ;; esac
        [ -f "$OPT/bin/${t#$LINK_TO/}" ] || run rm -f "$l"
    done
}

# All links of path_links.
path_links_remove() {
    for l in "$UBIN"/fart* "$UBIN"/man; do
        t=$(readlink "$l" 2>/dev/null) || continue
        case $t in "$LINK_TO"/*) run rm -f "$l" ;; esac
    done
}

install_config() {
    s=$TMP/stage
    for d in fart linht; do
        case $d in fart) dst=$ETC ;; linht) dst=$ETCL ;; esac
        for f in "$s/$d"/*; do
            b=$(basename "$f")
            [ -f "$dst/$b" ] && cmp -s "$f" "$dst/$b" && continue
            run install -D -m 0644 "$f" "$dst/$b"
        done
    done
    for f in $OLD_CONFIGS; do
        [ -f "$ETC/$f" ] && run rm -f "$ETC/$f"
    done
    return 0
}

# GNSS on with FART also when the image ships linht-gnssd: its gnssd.conf
# gets the empty "settings" through the same merge, when the daemon of the
# image knows the key (its default path settings.yaml is in the program, or
# the file has the key). An older daemon refuses a key it does not know,
# and it keeps the receiver on anyway.
gnssd_settings_image() { # STAGED-FILE
    image_file "$1" && [ -f "$1" ] || return 0
    grep -q '^settings *=' "$1" || grep -qa 'settings\.yaml' "$ROOT/usr/bin/linht-gnssd" 2>/dev/null ||
        return 0
    printf 'settings =\n' > "$TMP/gnssd-settings.conf"
    $merge --owned settings "$1" "$TMP/gnssd-settings.conf" | sed "s|^$TMP/stage/||"
}

# The installer sets "settings =" (empty) in gnssd.conf, so that GNSS
# stays on. The uninstall puts back the value that the merge kept in its
# "# before fart-install-...: settings = ..." line, or removes the empty key
# that the package added, so that linht-gnssd follows settings.yaml again.
gnssd_settings_restore() {
    f=$ETCL/gnssd.conf
    [ -f "$f" ] || return 0
    grep -q '^settings *= *$' "$f" || return 0
    if [ "$DRY" = 1 ]; then
        echo "  [dry-run] restore settings in $f"
        return 0
    fi
    awk '
        /^# before fart-install-[^:]*: settings *=/ { held = $0; next }
        /^settings *= *$/ {
            if (held != "") { sub(/^# before fart-install-[^:]*: /, "", held); print held }
            held = ""; next
        }
        { if (held != "") print held; held = ""; print }
        END { if (held != "") print held }
    ' "$f" > "$f.tmp" && mv "$f.tmp" "$f"
    say "gnssd.conf: settings as before the install"
}

stop_fart() {
    for t in $(running_tests); do run $SYSTEMCTL stop "$t"; done
    act=
    for u in $STOP_UNITS; do is_active "$u" && act="$act $u"; done
    if [ -n "$act" ]; then
        say "stop:$act"
        # shellcheck disable=SC2086
        run $SYSTEMCTL stop $act
    fi
}

stock_services() {
    # The stock GUI: off at boot and now (fart-mode keeps the same note).
    if unit_known $STOCK_GUI; then
        if is_enabled $STOCK_GUI; then
            [ -f "$ETC/stock-gui-was-enabled" ] || run sh -c "mkdir -p '$ETC' && echo yes > '$ETC/stock-gui-was-enabled'"
            say "stock GUI ($STOCK_GUI): disabled at boot"
            run $SYSTEMCTL disable $STOCK_GUI
        fi
        if is_active $STOCK_GUI; then
            say "stock GUI: stopped"
            run $SYSTEMCTL stop $STOCK_GUI
        fi
    fi
    # ntpd with only the local clock 127.127.1.0 (older images) says
    # "synchronized" without a source and moves the clock of the RTC.
    if unit_known ntpd.service && is_enabled ntpd.service &&
       [ -f "$ROOT/etc/ntp.conf" ] &&
       ! grep -E '^(server|pool)' "$ROOT/etc/ntp.conf" | grep -vq '127\.127\.1\.0'; then
        say "ntpd with only the local clock: disabled"
        run $SYSTEMCTL disable --now ntpd.service
    fi
    # The knob service without its ADC only restarts every 5 s.
    if unit_known $VOLUME && is_enabled $VOLUME && [ ! -r "$KNOB" ]; then
        say "volume knob service ($VOLUME): the ADC of the knob is missing, disabled"
        run $SYSTEMCTL disable --now $VOLUME
    fi
    # linht-zmq-proxy stays enabled: fartd.service stops it before fartd
    # starts and starts it again after fartd (fart-mode radio-owner).
}

enable_units() {
    for u in $ENABLE_UNITS; do
        if ! is_enabled "$u"; then
            say "enable $u"
            run $SYSTEMCTL enable "$u"
        fi
    done
}

wait_fartd() {
    i=0
    while [ $i -lt 30 ]; do
        "$OPT/bin/fartctl" -s /run/fart/fartd.ctl status >/dev/null 2>&1 && return 0
        sleep 1; i=$((i + 1))
    done
    return 1
}

start_fart() {
    for u in $DAEMONS_CHANGED; do
        if is_active "$u"; then
            say "restart $u (new version)"
            run $SYSTEMCTL restart "$u"
        fi
    done
    # rtc1-hctosys sets the clock at the next boot, not now.
    for u in $OUR_UNITS $IMAGE_UNITS; do
        is_active "$u" || run $SYSTEMCTL start "$u" || warn "$u did not start"
    done
    if [ "$START" = 0 ]; then
        say "not started (--no-start): FART starts at the next boot"
        return 0
    fi
    say "start fart-field.target (fartd, field logger, field UI)"
    run $SYSTEMCTL start fart-field.target || warn "fart-field.target did not start"
    # The installation leaves the web UI disabled. When the operator has
    # enabled it, it is restarted here so that it serves the new page.
    if is_enabled fart-web.service; then
        say "restart fart-web (enabled by the operator)"
        run $SYSTEMCTL restart fart-web.service || warn "fart-web did not start"
    fi
    [ "$DRY" = 1 ] && return 0
    [ -n "$ROOT" ] && return 0
    if wait_fartd; then
        say "fartd runs"
    else
        warn "fartd does not answer: journalctl -u fartd"
    fi
}

# The time from GNSS (linht-gnssd): system_clock = auto|off|always steps
# the system clock, rtc = on|off writes the AB1805. A missing key is the
# default of the daemon (auto, on). A value the daemon does not take is
# reported, the file stays as the user wrote it.
gnss_time() {  # FILE -> "SYSTEM_CLOCK RTC"
    sc=$(get_flat "$1" system_clock); r=$(get_flat "$1" rtc)
    echo "${sc:-auto} ${r:-on}"
}

gnss_time_check() {  # FILE
    [ -f "$1" ] || return 0
    set -- "$1" $(gnss_time "$1")
    case $2 in auto|off|always) ;; *)
        echo "linht/gnssd.conf: system_clock = $2 is not auto, off or always" ;; esac
    case $3 in on|off|yes|no|1|0) ;; *)
        echo "linht/gnssd.conf: rtc = $3 is not on or off" ;; esac
}

# The clock: the stock image sets it from rtc0, which is not backed up.
# rtc1-hctosys takes it from the AB1805 at boot, but only when the AB1805
# holds a valid time (after a flat backup cell it reports an oscillator
# failure). The installer does not guess a time: it says how to set it.
clock_note() {
    built=$(sed -n 's/^built=//p' "$PAYLOAD/VERSION")
    [ -n "$built" ] || return 0
    b=$(date -u -d "$built" +%s 2>/dev/null) || return 0
    [ "$(date -u +%s)" -lt "$b" ] || return 0
    echo "  clock:      $(date -u '+%Y-%m-%d %H:%M') UTC is before the build of this package."
    echo "              Set it (UTC) and store it in the backed-up RTC:"
    echo "              date -u -s 'YYYY-MM-DD HH:MM:SS' && hwclock -w -f /dev/rtc1 --utc"
    gt=$(gnss_time "$ETCL/gnssd.conf")
    [ "${gt% *}" = off ] ||
        echo "              or let linht-gnssd set it at the first stable GNSS fix."
    log "clock before the build date: $(date -u)"
}

summary() {
    ini=$ETC/fartd.ini
    [ "$DRY" = 1 ] && ini=$TMP/stage/fart/fartd.ini
    cfg=$(dirname "$ini")
    echo
    echo "FART $NEW_VERSION on $(cat "$ROOT/etc/hostname" 2>/dev/null || echo this unit)"
    [ -n "$OLD" ] && echo "  before:     $OLD" || echo "  before:     not installed"
    echo "  callsign:   $(get_key "$ini" station callsign)"
    echo "  address:    $(get_key "$ini" station address), radio0 $(get_key "$ini" net ipv4)"
    c=$(get_key "$cfg/radio.ini" radio center_hz); [ -n "$c" ] || c=$(get_key "$ini" radio center_hz)
    echo "  carrier:    $c Hz"
    echo "  PA lock:    pa_allow $(pa_state "$cfg") (\"no\" = locked)"
    m=$(get_key "$ini" auth mode)
    echo "  signing:    ${m:-off}, key $(key_fp "$ini")"
    gt=$(gnss_time "$(dirname "$cfg")/linht/gnssd.conf")
    echo "  GNSS time:  system_clock ${gt% *}, rtc ${gt#* } (/etc/linht/gnssd.conf)"
    # settings of a profile that this version does not have (stage_config)
    if grep -q 'not exist' "$TMP/config-changes" 2>/dev/null; then
        echo "  profiles:   commented out, this version does not have them:"
        grep 'not exist' "$TMP/config-changes" | sed 's/^/    /'
    fi
    # keys that this version of fartd does not know (stage_config)
    if grep -q 'not a key of this version' "$TMP/config-changes" 2>/dev/null; then
        echo "  keys:       commented out, this version does not have them:"
        grep 'not a key of this version' "$TMP/config-changes" | sed 's/^/    /'
    fi
    if [ "$DRY" = 0 ] && [ -z "$ROOT" ]; then
        printf '  %-24s %s at boot (starts the three below)\n' fart-field.target \
            "$(sctl is-enabled fart-field.target || true)"
        for u in fartd.service fart-field-ui.service fart-field-log.service; do
            printf '  %-24s %s\n' "$u" "$(sctl is-active "$u" || true)"
        done
        for dm in linht-chargerd linht-gnssd; do
            w=; image_file "$dm" && w=", of the image"
            printf '  %-24s %s, %s at boot%s\n' "$dm.service" "$(sctl is-active "$dm.service" || true)" \
                "$(sctl is-enabled "$dm.service" || true)" "$w"
        done
    fi
    echo "  log:        /var/log/fart-install.log"
    clock_note
    rollback_note
    echo
}

# The way back to the state before this run, when it made a backup.
rollback_note() {
    [ -n "$BACKUP_STAMP" ] || return 0
    n=$(ls -1d "$BACKUPS"/2*/ 2>/dev/null | wc -l)
    echo
    echo "ROLLBACK to ${OLD:-the state before}:"
    echo "  sh fart-linht-revC-*-aarch64.run --rollback $BACKUP_STAMP"
    echo "  (/var/backups/fart keeps the newest $KEEP backups, $n now: --list-backups)"
    log "rollback stamp: $BACKUP_STAMP"
}

offer_reboot() {
    [ "$DRY" = 1 ] && return 0
    [ -n "$ROOT" ] && return 0
    case $REBOOT in
    no) return 0 ;;
    yes) ;;
    ask)
        [ "$YES" = 1 ] && return 0
        [ -t 0 ] || return 0
        printf 'Reboot now, to check that everything starts at boot? [y/N] '
        read -r a || a=
        case $a in y|Y|yes) ;; *) return 0 ;; esac ;;
    esac
    say "reboot"
    sync
    $SYSTEMCTL reboot
}

keep_log() {
    [ "$DRY" = 1 ] && return 0
    mkdir -p "$OPT/log" && cp "$LOG" "$OPT/log/install-$STAMP.log" 2>/dev/null || true
}

do_install() {
    check_root
    check_board
    check_kmod
    check_python
    check_first_boot
    check_tests
    check_libs
    OLD=$(old_version)
    check_station
    if [ -z "$OLD" ] && [ ! -f "$ETC/fartd.ini" ]; then
        ask_station
        check_station
        what="first install of $NEW_VERSION"
    elif [ -z "$OLD" ]; then
        what="install of $NEW_VERSION (configuration of an earlier install kept)"
    elif [ "$OLD" = "$NEW_VERSION" ]; then
        what="$NEW_VERSION again (installed: $OLD)"
    else
        what="upgrade $OLD -> $NEW_VERSION"
    fi
    [ "$DRY" = 1 ] && what="$what, dry run: nothing changes"
    log "==== $what (options: callsign=$CALLSIGN address=$ADDRESS ipv4=$IPV4)"
    say "$what"

    stage_config > "$TMP/config-changes" 2>&1 || { cat "$TMP/config-changes" >&2; die "configuration merge failed"; }
    if [ -s "$TMP/config-changes" ]; then
        say "configuration:"
        sed 's/^/  /' "$TMP/config-changes"
        sed 's/^/config: /' "$TMP/config-changes" >>"$LOG" 2>/dev/null || true
    else
        say "configuration: no change"
    fi
    if [ "$DRY" = 1 ]; then
        for d in fart linht; do
            case $d in fart) dst=$ETC ;; linht) dst=$ETCL ;; esac
            [ -d "$dst" ] && diff -ru "$dst" "$TMP/stage/$d" -x '*.bak*' | grep -v '^Only in /' | head -n 200 || true
        done
    fi
    ps=$(pa_state "$TMP/stage/fart")
    say "PA lock: pa_allow $ps"

    record_stock_state
    [ -n "$OLD" ] && backup
    stop_fart
    install_files
    path_links
    install_config
    station_key "$PAYLOAD/opt/fart/bin/fart-keygen"
    if [ "$DRY" = 0 ]; then
        cp "$PAYLOAD/VERSION" "$OPT/VERSION"
        echo "$NEW_COMMIT" > "$OPT/COMMIT"
        [ "$(pa_state "$ETC")" = "$ps" ] || die "PA lock changed during the install (internal error)"
    fi
    usb_route
    run $SYSTEMCTL daemon-reload
    if [ "${DBUS_CHANGED:-0}" = 1 ] && [ -z "$ROOT" ]; then
        run $SYSTEMCTL reload dbus.service || true
    fi
    stock_services
    enable_units
    start_fart
    summary
    keep_log
    offer_reboot
}

# --- rollback, uninstall ---------------------------------------------------

list_backups() {
    for d in $(ls -1d "$BACKUPS"/2*/ 2>/dev/null | sort -r); do
        printf '%s  %s\n' "$(basename "$d")" "$(cat "$d/version" 2>/dev/null)"
    done
}

# rb_fail WHY: stop a rollback before it changes anything, with the list
# of the backups that there are.
rb_fail() {
    {
        echo "fart-install: $1"
        b=$(list_backups)
        if [ -n "$b" ]; then
            echo "fart-install: the backups in /var/backups/fart (the newest $KEEP are kept):"
            echo "$b" | sed 's/^/  /'
        else
            echo "fart-install: there is no backup in /var/backups/fart"
        fi
        echo "fart-install: nothing was changed"
    } >&2
    log "error: $1"
    exit 1
}

# check_backup DIR: the backup is whole (its files, an archive that reads
# to the end, the programs of a version in it), or the rollback stops.
# The list of the archive goes to $TMP/inbackup.
check_backup() {
    s=$(basename "$1")
    [ -d "$1" ] || rb_fail "no backup $s"
    for f in files.tar.gz version units; do
        [ -s "$1/$f" ] || rb_fail "the backup $s is incomplete: it has no $f"
    done
    tar -tzf "$1/files.tar.gz" > "$TMP/backup-list" 2>"$TMP/backup-err" ||
        rb_fail "the backup $s is damaged: $(grep . "$TMP/backup-err" | head -n 1)"
    sed 's|/$||' "$TMP/backup-list" | sort -u > "$TMP/inbackup"
    grep -qx opt/fart/bin/fartd "$TMP/inbackup" ||
        rb_fail "the backup $s holds no installed FART ($(cat "$1/version")), nothing to roll back to"
}

do_rollback() {
    check_root
    if [ -n "$RBSTAMP" ]; then
        case $RBSTAMP in
        2[0-9][0-9][0-9][01][0-9][0-3][0-9]T[0-2][0-9][0-5][0-9][0-5][0-9]Z) ;;
        *) rb_fail "$RBSTAMP is not the stamp of a backup (YYYYMMDDTHHMMSSZ)" ;;
        esac
        rb=$BACKUPS/$RBSTAMP
    else
        rb=$(ls -1d "$BACKUPS"/2*/ 2>/dev/null | sort -r | head -n 1)
        rb=${rb%/}
        [ -n "$rb" ] || rb_fail "no backup to roll back to"
    fi
    # Everything is checked before the first change: a rollback that
    # stopped after stop_fart left a unit without programs.
    check_backup "$rb"
    OLD=$(old_version)
    say "rollback to $(basename "$rb") ($(cat "$rb/version")), installed now: ${OLD:-none}"
    check_tests
    # the backup of now must not remove the source of the rollback
    KEEP_BACKUP=$rb
    backup
    stop_fart
    # Files of the package that the backup does not have go away.
    if [ -f "$OPT/share/installer/MANIFEST" ]; then
        for p in $(sed 's/^[0-9a-f]*  \.\///' "$OPT/share/installer/MANIFEST"); do
            case $p in
            opt/fart/share/m33/fart-m33.elf) t=lib/firmware/fart-m33.elf ;;
            opt/fart/*|usr/local/bin/*) t=$p ;;
            systemd/*) t=etc/systemd/system/${p#systemd/} ;;
            systemd-conf/*) t=etc/systemd/system.conf.d/${p#systemd-conf/} ;;
            systemd-dropin/rtc1-hctosys-mark.conf) t=${RTC_DROPIN#$ROOT/} ;;
            dbus/*) t=etc/dbus-1/system.d/${p#dbus/} ;;
            *) continue ;;
            esac
            grep -qx "$t" "$TMP/inbackup" || { [ -e "$ROOT/$t" ] && run rm -f "$ROOT/$t"; } || true
        done
    fi
    [ -f "$OPT/VERSION" ] && ! grep -qx opt/fart/VERSION "$TMP/inbackup" && run rm -f "$OPT/VERSION"
    # The drop-in of the USB network: as in the backup (none in a backup
    # of a version before it).
    before=$(usb_dropins_sum)
    for f in $(usb_dropins); do
        grep -qx "${f#$ROOT/}" "$TMP/inbackup" || run rm -f "$f"
    done
    # The keys stay as they are now: a backup may hold an older key pair
    # or an older list of the keys of the other stations.
    mkdir -p "$TMP/keys"
    for f in $KEY_FILES; do
        [ -f "$ETC/$f" ] && cp -p "$ETC/$f" "$TMP/keys/"
    done
    run tar -C "$ROOT/" -xzf "$rb/files.tar.gz"
    if [ "$DRY" = 0 ]; then
        for f in $KEY_FILES; do
            [ -f "$TMP/keys/$f" ] && cp -p "$TMP/keys/$f" "$ETC/$f"
        done
    fi
    [ "$DRY" = 1 ] || [ ! -x "$OPT/bin/fart-keygen" ] ||
        station_key "$OPT/bin/fart-keygen"
    path_links
    [ "$(usb_dropins_sum)" = "$before" ] || networkd_reload
    [ "$DRY" = 1 ] || NEW_VERSION=$(old_version)
    run $SYSTEMCTL daemon-reload
    if [ -f "$rb/units" ]; then
        while read -r u st; do
            case $st in
            enabled) is_enabled "$u" || run $SYSTEMCTL enable "$u" ;;
            disabled) ! is_enabled "$u" || run $SYSTEMCTL disable "$u" ;;
            esac
        done < "$rb/units"
    fi
    DAEMONS_CHANGED=$OUR_UNITS
    if is_enabled fart-field.target; then START=1; else START=0; fi
    start_fart
    summary
    keep_log
}

do_uninstall() {
    check_root
    OLD=$(old_version)
    [ -n "$OLD" ] || [ -d "$ETC" ] || die "FART is not installed"
    say "uninstall ${OLD:-FART}"
    check_tests
    backup
    stop_fart
    for u in fart-field.target fart-link.target $OUR_UNITS rtc1-hctosys.service; do
        # A unit of the image keeps its links: "systemctl disable" of the
        # rtc1-hctosys.service of image v0.2.0 would remove its link in
        # sysinit.target.wants.
        image_unit "$u" && continue
        is_enabled "$u" && run $SYSTEMCTL disable "$u"
    done
    for u in $OUR_UNITS; do
        is_active "$u" && run $SYSTEMCTL stop "$u"   # the charger goes back to stock
    done
    for f in "$PAYLOAD"/systemd/*; do
        b=$(basename "$f")
        # a unit that the stock image already had stays
        grep -qx "$b preexisting" "$STOCK_STATE" 2>/dev/null && continue
        [ -e "$UNITDIR/$b" ] && run rm -f "$UNITDIR/$b"
    done
    [ -d "$UNITDIR/fart-pa-test@.service.d" ] && run rm -rf "$UNITDIR/fart-pa-test@.service.d"
    if [ -e "$RTC_DROPIN" ]; then
        run rm -f "$RTC_DROPIN"
        [ "$DRY" = 1 ] || rmdir "$(dirname "$RTC_DROPIN")" 2>/dev/null || true
    fi
    for f in $DBUS_FILES; do image_file "$f" || [ ! -e "$DBUSDIR/$f" ] || run rm -f "$DBUSDIR/$f"; done
    [ -e "$SYSCONFD/10-watchdog.conf" ] && run rm -f "$SYSCONFD/10-watchdog.conf"
    gone=
    for f in $(usb_dropins); do
        run rm -f "$f"
        [ "$DRY" = 1 ] || rmdir "$(dirname "$f")" 2>/dev/null || true
        gone=1
        say "laptop route removed: ${f#$ROOT}"
    done
    [ -z "$gone" ] || networkd_reload
    for dm in $OUR_DAEMONS; do run rm -f "$LBIN/$dm"; done
    path_links_remove
    run rm -rf "$OPT/bin" "$OPT/share" "$OPT/lib" "$OPT/include" "$OPT/VERSION" "$OPT/COMMIT"
    gnssd_settings_restore
    if [ "$PURGE" = 1 ]; then
        run rm -rf "$ETC" "$ROOT/var/lib/fart"
        for f in "$ETCL"/*; do image_file "$f" || run rm -rf "$f"; done
        [ "$DRY" = 1 ] || rmdir "$ETCL" 2>/dev/null || true
        say "configuration removed (in the backup /var/backups/fart/$STAMP)"
    else
        say "configuration kept: /etc/fart, /etc/linht"
    fi
    run $SYSTEMCTL daemon-reload
    # The stock units as they were before the first install.
    gui=enabled
    [ -f "$STOCK_STATE" ] && gui=$(awk -v u=$STOCK_GUI '$1 == u { print $2 }' "$STOCK_STATE")
    if unit_known $STOCK_GUI && [ "$gui" = enabled ]; then
        run $SYSTEMCTL enable $STOCK_GUI
        run $SYSTEMCTL start $STOCK_GUI || true
        say "stock GUI enabled and started"
    fi
    vol=$(awk -v u=$VOLUME '$1 == u { print $2 }' "$STOCK_STATE" 2>/dev/null || true)
    if [ "$vol" = enabled ] && unit_known $VOLUME && ! is_enabled $VOLUME; then
        run $SYSTEMCTL enable --now $VOLUME
    fi
    ntp=$(awk '$1 == "ntpd.service" { print $2 }' "$STOCK_STATE" 2>/dev/null || true)
    if [ "$ntp" = enabled ] && unit_known ntpd.service && ! is_enabled ntpd.service; then
        run $SYSTEMCTL enable --now ntpd.service
    fi
    # A daemon that the image ships disabled and the installer enabled.
    for u in $IMAGE_UNITS; do
        st=$(awk -v u="$u" '$1 == u { print $2 }' "$STOCK_STATE" 2>/dev/null || true)
        if [ "$st" = disabled ] && is_enabled "$u"; then
            say "$u: disabled and stopped, as the image has it"
            run $SYSTEMCTL disable --now "$u"
        fi
    done
    [ "$DRY" = 1 ] || rm -f "$ETC/stock-gui-was-enabled" 2>/dev/null || true
    say "done: the stock image runs as before (a reboot is good)"
    rollback_note
}

case $MODE in
install) do_install ;;
rollback) do_rollback ;;
uninstall) do_uninstall ;;
list) list_backups ;;
esac
