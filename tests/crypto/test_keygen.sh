#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# fart-keygen: a key from a fixed seed (RFC 8032 test 1) gives the public
# key of the RFC; the files have the documented format and mode.
set -u
KEYGEN=${1:?usage: test_keygen.sh FART_KEYGEN}
DIR=$(mktemp -d "${TMPDIR:-/tmp}/fart-keygen.XXXXXX") || exit 1
trap 'rm -rf "$DIR"' EXIT
fails=0
fail() { echo "FAIL: $*" >&2; fails=$((fails + 1)); }

SEED=9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60
PUB=d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a

out=$("$KEYGEN" -c n0call -o "$DIR/a.key" --seed $SEED 2>/dev/null) || fail "keygen failed"
[ "$out" = "N0CALL $PUB" ] || fail "public line: '$out'"
[ "$(cat "$DIR/a.key.pub")" = "N0CALL $PUB" ] || fail "public key file"
[ "$(stat -c %a "$DIR/a.key")" = 600 ] || fail "mode of the secret key file"
[ "$(stat -c %s "$DIR/a.key")" = 32 ] || fail "size of the secret key file"
[ "$("$KEYGEN" -p "$DIR/a.key" -c N0CALL)" = "N0CALL $PUB" ] || fail "read back"
"$KEYGEN" -c N0CALL -o "$DIR/a.key" 2>/dev/null && fail "replaced an existing key"
chmod 644 "$DIR/a.key"
"$KEYGEN" -p "$DIR/a.key" 2>/dev/null && fail "read a key file that others can read"
"$KEYGEN" -c 'BAD CALL' -o "$DIR/b.key" 2>/dev/null && fail "took a bad callsign"
# two random keys differ
"$KEYGEN" -c N0CALL -o "$DIR/c.key" >/dev/null 2>&1 || fail "random key"
"$KEYGEN" -c N0CALL -o "$DIR/d.key" >/dev/null 2>&1 || fail "random key"
cmp -s "$DIR/c.key" "$DIR/d.key" && fail "two random keys are equal"
# the benchmark signs, checks its own signatures and prints both times
"$KEYGEN" --bench 20 | grep -q '^bench.verify_ms=' || fail "bench"
[ $fails -eq 0 ] && echo "keygen: ok"
exit $fails
