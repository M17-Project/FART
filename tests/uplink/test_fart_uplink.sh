#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# tools/uplink/fart-uplink against a fake nft that records its input: the
# rules of a hotspot and of a client, the name of the table, stop, the
# exit status without nft, and shellcheck when it is installed. The
# kernel side (a real nft in network namespaces) is scripts/sim-uplink.sh.
#
#   test_fart_uplink.sh SOURCE_DIR WORK_DIR
set -u

SCRIPT=$1/tools/uplink/fart-uplink
W=$2/uplink-test
FAILS=0
rm -rf "$W"
mkdir -p "$W/bin" "$W/nonft"

check() {
    if [ "$1" = 0 ]; then
        echo "ok: $2"
    else
        echo "FAIL: $2"
        FAILS=$((FAILS + 1))
    fi
}

# The fake nft: "list tables" fails with FAKE_NFT_FAIL=list, every call
# appends its arguments and its standard input to $W/nft.log.
cat >"$W/bin/nft" <<EOF
#!/bin/sh
PATH=/usr/bin:/bin
echo "nft \$*" >>"$W/nft.log"
if [ "\$1" = list ]; then
    [ "\${FAKE_NFT_FAIL:-}" = list ] && exit 1
    exit 0
fi
[ "\$1" = -f ] && cat >>"$W/nft.log"
exit 0
EOF
chmod +x "$W/bin/nft"
ln -s "$(command -v tr)" "$W/bin/tr"
ln -s "$(command -v tr)" "$W/nonft/tr"

run() {
    : >"$W/nft.log"
    env -i PATH="$W/bin" "$@" /bin/sh "$SCRIPT" "$CMD" >"$W/out" 2>&1
    echo $?
}

CMD=start
rc=$(run FART_NAME=ap FART_ROLE=hotspot FART_IN_IF=radio0 FART_OUT_IF=usb0 \
    FART_IPV4=nat FART_NET4=10.73.0.0/24)
check $((rc != 0)) "hotspot start exits with 0 (got $rc)"
grep -q '^add table inet fart_ap$' "$W/nft.log" &&
    grep -q '^delete table inet fart_ap$' "$W/nft.log" &&
    grep -q '^table inet fart_ap {$' "$W/nft.log"
check $? "start replaces the table in one transaction"
grep -q 'type nat hook postrouting priority srcnat; policy accept;' "$W/nft.log"
check $? "a NAT chain with the policy accept"
grep -q '^ *oifname "usb0" ip saddr 10.73.0.0/24 masquerade$' "$W/nft.log"
check $? "hotspot: masquerade of the pool network to the uplink"
check $(($(grep -c masquerade "$W/nft.log") != 1)) "one rule"
check $(($(grep -c -e drop -e reject -e filter -e input "$W/nft.log") != 0)) \
    "no filter: nothing dropped, no input chain"

rc=$(run FART_NAME=a-b.c FART_ROLE=client FART_IN_IF=usb0 FART_OUT_IF=radio0 \
    FART_IPV4=nat)
check $((rc != 0)) "client start exits with 0"
grep -q '^table inet fart_a_b_c {$' "$W/nft.log"
check $? "the name of the table has only letters, digits and _"
grep -q '^ *oifname "radio0" meta nfproto ipv4 masquerade$' "$W/nft.log"
check $? "client: masquerade of IPv4 to the radio, never IPv6"

rc=$(run FART_NAME=ap FART_IN_IF=radio0 FART_OUT_IF=usb0 FART_IPV4=routed)
check $((rc != 0)) "start without NAT exits with 0"
check $(($(grep -c masquerade "$W/nft.log") != 0)) "start without NAT loads no rule"
grep -q '^delete table inet fart_ap$' "$W/nft.log"
check $? "start without NAT removes the rules of an earlier start"

rc=$(run FART_NAME=ap FART_IN_IF='radio0" accept' FART_OUT_IF=usb0 FART_IPV4=nat)
check $((rc != 2)) "a bad interface name is refused with 2 (got $rc)"
rc=$(run FART_NAME=ap FART_IN_IF=radio0 FART_OUT_IF=usb0 FART_IPV4=nat \
    FART_NET4='10.0.0.0/8 accept')
check $((rc != 2)) "a bad network is refused with 2 (got $rc)"
rc=$(run FART_NAME=ap FART_IN_IF=radio0 FART_OUT_IF=usb0 FART_IPV4=nat \
    FART_NET4=10.0.0.1)
check $((rc != 2)) "a network without a prefix length is refused with 2"
rc=$(run FART_IN_IF=radio0 FART_OUT_IF=usb0 FART_IPV4=nat)
check $((rc != 2)) "no FART_NAME: 2"

rc=$(run FAKE_NFT_FAIL=list FART_NAME=ap FART_IN_IF=radio0 FART_OUT_IF=usb0 \
    FART_IPV4=nat)
check $((rc != 3)) "no nf_tables (nft list fails): 3 (got $rc)"
: >"$W/nft.log"
env -i PATH="$W/nonft" FART_NAME=ap /bin/sh "$SCRIPT" start >"$W/out" 2>&1
rc=$?
check $((rc != 3)) "no nft: 3 (got $rc)"
grep -q 'nft not found' "$W/out"
check $? "no nft: the message says so"

CMD=stop
rc=$(run FART_NAME=ap)
check $((rc != 0)) "stop exits with 0"
grep -q '^add table inet fart_ap$' "$W/nft.log" &&
    grep -q '^delete table inet fart_ap$' "$W/nft.log"
check $? "stop removes the table, a missing table is no error"

CMD=bogus
rc=$(run FART_NAME=ap)
check $((rc != 2)) "an unknown word: 2"

if command -v shellcheck >/dev/null 2>&1; then
    shellcheck "$SCRIPT"
    check $? "shellcheck"
else
    echo "shellcheck not installed, skipped"
fi

[ "$FAILS" = 0 ] || { echo "$FAILS checks failed"; exit 1; }
echo "all checks passed"
