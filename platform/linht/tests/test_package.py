#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Host tests of the LinHT installer (platform/linht/package): the
configuration merge (conf-merge.py) and install.sh in a directory tree
with a stand-in of systemctl: first install, the same version again,
upgrade with user settings, the PA lock, dry run, refusals, rollback and
uninstall, and the upgrade from the files of release v2026.11.24 (data/).
No root, no unit, no cross build: the programs of the payload are small
shell scripts. The real fartd and fart-pa-test of the build check the
merged files when ctest names them in FARTD and FART_PA_TEST.

With --run FILE it checks a real installer of make package instead: the
version in its name, in the payload, in fartd and in the man pages, the
ALSA period and capture buffer of the LinHT in fartd, and that the man
pages (one for every program), their index and the man command are in it,
and that THIRD-PARTY
names every part of other authors with licence texts that exist.

The host tests also check scripts/package-notices.sh, and that the
build.sh of both installers has a notice for every pinned source."""
import hashlib
import importlib.machinery
import importlib.util
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
LINHT = os.path.normpath(os.path.join(HERE, ".."))
PKG = os.path.join(LINHT, "package")
GEN_REF = os.path.normpath(os.path.join(LINHT, "../../docs/manual-operator/gen-reference.py"))
spec = importlib.util.spec_from_file_location(
    "cm", os.path.join(PKG, "conf-merge.py"))
cm = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cm)
fails = 0


def check(c, what):
    global fails
    if not c:
        fails += 1
        print("FAIL:", what)


# --- the notices of the parts of other authors --------------------------------

TOP = os.path.normpath(os.path.join(LINHT, "../.."))
# a pinned source of sources.conf whose notice has another name
NOTICE_OF = {"chargerd": "LinHT-utils", "gnssd": "LinHT-utils",
             "sx1255-hat": "sx1255-hat-overlay"}


def pinned(conf):
    """The names of the pinned sources of a sources.conf, as notice names."""
    with open(conf) as f:
        return {NOTICE_OF.get(l.split()[0], l.split()[0]) for l in f
                if l.strip() and not l.startswith("#")}


def m33_parts():
    """The SDK parts that platform/linht/m33/firmware/fetch-sdk.sh fetches."""
    with open(os.path.join(TOP, "platform/linht/m33/firmware/fetch-sdk.sh")) as f:
        return set(re.findall(r"^sparse ([\w.-]+) ", f.read(), re.M))


def notices_of(build_sh):
    """The names of the notice calls in a build.sh."""
    with open(build_sh) as f:
        return set(re.findall(r"^\s*notice ([\w.-]+) ", f.read(), re.M))


def third_party(text):
    """The entries of THIRD-PARTY: {name: [licence texts]}."""
    entries, name, field = {}, None, None
    for line in text.splitlines():
        if line and not line.startswith(" ") and not line.startswith("Third-party"):
            name, field = line.split()[0], None
            entries[name] = []
        elif line.startswith("  ") and not line.startswith("    "):
            field = line.split(":", 1)[0].strip()
            if name and field == "Texts":
                entries[name] += line.split(":", 1)[1].split()
        elif line.startswith("    ") and name and field == "Texts":
            entries[name] += line.split()
    return entries


def check_notices(doc, want):
    """THIRD-PARTY in the folder doc of a payload names every part of want,
    and each licence text it names is in the payload."""
    f = os.path.join(doc, "THIRD-PARTY")
    check(os.path.isfile(f), "THIRD-PARTY in the payload")
    if not os.path.isfile(f):
        return
    with open(f) as fh:
        entries = third_party(fh.read())
    check(want <= set(entries), "THIRD-PARTY lacks %s" % sorted(want - set(entries)))
    for name, texts in entries.items():
        for t in texts:
            check(os.path.isfile(os.path.join(doc, t)), "THIRD-PARTY: %s: no %s" % (name, t))
    check(os.path.isfile(os.path.join(doc, "licences/GPL-3.0-or-later.txt")),
          "the licence of FART in licences/")


# --- a real installer (--run FILE) ------------------------------------------

def elf_needed(path):
    """The DT_NEEDED entries of a 64 bit little endian ELF file."""
    import struct
    with open(path, "rb") as f:
        b = f.read()
    if b[:5] != b"\x7fELF\x02":
        return []
    phoff, = struct.unpack_from("<Q", b, 0x20)
    phentsize, phnum = struct.unpack_from("<HH", b, 0x36)
    loads, dyn = [], None
    for i in range(phnum):
        p_type, _, p_off, p_vaddr, _, p_filesz = struct.unpack_from("<IIQQQQ", b, phoff + i * phentsize)
        if p_type == 1:
            loads.append((p_vaddr, p_off, p_filesz))
        elif p_type == 2:
            dyn = (p_off, p_filesz)
    if dyn is None:
        return []
    needed, strtab = [], None
    for o in range(dyn[0], dyn[0] + dyn[1], 16):
        tag, val = struct.unpack_from("<qQ", b, o)
        if tag == 0:
            break
        if tag == 1:
            needed.append(val)
        elif tag == 5:
            strtab = next(off + val - va for va, off, sz in loads if va <= val < va + sz)
    return [b[strtab + n:b.index(b"\0", strtab + n)].decode() for n in needed]


MAN_PAGES = ("man1/fartctl.1", "man8/fartd.8", "man5/fartd.ini.5", "man8/fart-mode.8")
# programs of the payload whose man page does not come from FART
FOREIGN_PAGES = ("man",)


def check_run(path):
    m = re.match(r"fart-linht-revC-(.+)-aarch64\.run$", os.path.basename(path))
    check(m is not None, "%s: not the name of an installer" % path)
    if not m:
        return
    version = m.group(1)
    d = tempfile.mkdtemp(prefix="fart-run-test-")
    p = subprocess.run(["sh", path, "--extract-only", d], capture_output=True, text=True)
    check(p.returncode == 0, "--extract-only: " + p.stdout + p.stderr)
    with open(os.path.join(d, "VERSION")) as f:
        check("version=%s\n" % version in f.read(), "VERSION of the payload is %s" % version)
    with open(os.path.join(d, "opt/fart/bin/fartd"), "rb") as f:
        fartd = f.read()
    check(version.encode() in fartd, "fartd --version shows %s" % version)
    # the build loaded platform/linht/linht.cmake
    check(b"alsa backend: period 512 us, capture buffer 4000 us\n" in fartd,
          "fartd has the ALSA period and capture buffer of the LinHT")
    for page in MAN_PAGES:
        f = os.path.join(d, "opt/fart/share/man", page)
        check(os.path.isfile(f), "man page %s in the payload" % page)
        if os.path.isfile(f):
            with open(f) as fh:
                check('"FART %s"' % version in fh.read(), "%s shows the version" % page)
    for prog in sorted(os.listdir(os.path.join(d, "opt/fart/bin"))):
        pages = [os.path.join(d, "opt/fart/share/man", "man%s/%s.%s" % (s, prog, s)) for s in "18"]
        check(prog in FOREIGN_PAGES or any(os.path.isfile(p) for p in pages),
              "man page of opt/fart/bin/%s in the payload" % prog)
    # man is mandoc for aarch64 (ELF machine 183), and its default search
    # path has the pages of FART, so man needs no configuration file.
    with open(os.path.join(d, "opt/fart/bin/man"), "rb") as f:
        elf = f.read()
    check(elf[:4] == b"\x7fELF" and int.from_bytes(elf[18:20], "little") == 183,
          "opt/fart/bin/man is an aarch64 program")
    check(b"/opt/fart/share/man:" in elf, "man looks in /opt/fart/share/man")
    # fart-deploy builds on the PC, so the package has no libraries or
    # headers for a build on the unit
    lib = os.path.join(d, "opt/fart/lib")
    check(not os.path.exists(os.path.join(d, "opt/fart/include")) and
          (not os.path.isdir(lib) or os.listdir(lib) == ["modules"]),
          "no libraries or headers in opt/fart/lib and opt/fart/include")
    # fart-linht-ctl takes libgpiod of the image, and the package has none
    ctl = os.path.join(d, "opt/fart/bin/fart-linht-ctl")
    needed = elf_needed(ctl) if os.path.isfile(ctl) else []
    check("libgpiod.so.3" in needed, "fart-linht-ctl needs libgpiod.so.3: %s" % needed)
    # The index mandoc.db lists the pages, so man prints no "outdated
    # mandoc.db" warning. The check runs the host build of the same mandoc
    # that make package leaves next to the installer, once with the index
    # and once without it, to see that it notices the warning.
    mandir = os.path.join(d, "opt/fart/share/man")
    check(os.path.isfile(os.path.join(mandir, "mandoc.db")), "mandoc.db in the payload")
    man = os.path.join(os.path.dirname(os.path.abspath(path)), "mandoc-host", "man")
    names = [os.path.basename(p).rsplit(".", 1)[0] for p in MAN_PAGES]

    def man_w():
        return subprocess.run([man, "-M", mandir, "-w"] + names, capture_output=True, text=True)

    check(os.access(man, os.X_OK), "the host mandoc of make package: %s" % man)
    if os.access(man, os.X_OK):
        r = man_w()
        check(r.returncode == 0 and r.stderr == "" and
              all(os.path.join(mandir, p) in r.stdout for p in MAN_PAGES),
              "man -w %s: no warning: %r %r" % (" ".join(names), r.stdout, r.stderr))
        os.rename(os.path.join(mandir, "mandoc.db"), os.path.join(d, "mandoc.db"))
        check("outdated mandoc.db" in man_w().stderr, "man -w warns without mandoc.db")
    check_notices(os.path.join(d, "opt/fart/share/doc"),
                  notices_of(os.path.join(PKG, "build.sh")))
    tp = os.path.join(d, "opt/fart/share/doc/THIRD-PARTY")
    if os.path.isfile(tp):
        with open(tp) as fh:
            t = fh.read()
        check(re.search(r"(?m)^LinHT-utils \w+\n  Licence: GPL-3\.0-or-later\n", t) and
              third_party(t).get("LinHT-utils") == ["licences/LinHT-utils-LICENSE"],
              "THIRD-PARTY: LinHT-utils under GPL-3.0-or-later with its LICENSE")
    # GNSS on with FART: the empty settings of the gnssd.conf template
    g = os.path.join(d, "templates/linht/gnssd.conf")
    if os.path.isfile(g):
        with open(g) as fh:
            check(re.search(r"(?m)^settings =$", fh.read()), "gnssd.conf template: settings empty")
    shutil.rmtree(d)


if sys.argv[1:2] == ["--run"]:
    for run in sys.argv[2:]:
        check_run(run)
    if fails or len(sys.argv) < 3:
        print("%d failure(s)" % fails)
        sys.exit(1)
    print("test_package --run: all passed")
    sys.exit(0)

# --- conf-merge --------------------------------------------------------------

user = ("# mine\n[station]\ncallsign = N0ABCD   # me\naddress = 0x0003\n"
        "[txpower]\npa_allow = yes\n\ninclude = -/etc/fart/radio.ini\n")
tmpl = ("[station]\ncallsign = N0CALL\naddress = 0x0001\nname = linht\n"
        "[txpower]\npa_allow = no\nindex = 0\n[new]\nk = 1\n"
        "include = -/etc/fart/radio.ini\n")
out, ch = cm.merge(user.splitlines(True), tmpl.splitlines(True))
text = "".join(out)
check("callsign = N0ABCD   # me" in text, "merge keeps the user value")
check("pa_allow = yes" in text and "pa_allow = no" not in text,
      "merge keeps pa_allow")
check(text.index("name = linht") < text.index("[txpower]"),
      "new key at the end of its section")
check(text.index("index = 0") < text.index("include"), "new key before include")
check(text.rstrip().endswith("include = -/etc/fart/radio.ini"),
      "include stays the last line")
check(text.count("include =") == 1, "include not duplicated")
check("[new]\nk = 1" in text, "missing section added")
check(len(ch) == 3, "three changes: %r" % ch)
out2, ch2 = cm.merge(out, tmpl.splitlines(True))
check(ch2 == [] and out2 == out, "merge is idempotent")

out, ch = cm.merge(["[mac]\n", "a = 1\n"],
                   ["[mac]\n", "a = 2\n", "b = 1     # a comment that\n",
                    "          # goes on here\n"])
check("".join(out) == "[mac]\na = 1\nb = 1\n", "continued comment dropped: %r" % out)

ft_user = "pa_allow = yes\nlevel_a = 1:1:-9:-9     # old\nlevels_order = a\n"
ft_tmpl = "pa_allow = no\nlevel_a = 2:1:-9:-9     # new\nlevel_b = 3:1:-7:-9\nlevels_order = a, b\n"
out, ch = cm.merge(ft_user.splitlines(True), ft_tmpl.splitlines(True),
                   owned=["level_*"], tag="t")
text = "".join(out)
check("pa_allow = yes" in text, "flat file: pa_allow kept")
check("# before t: level_a = 1:1:-9:-9     # old\nlevel_a = 2:1:-9:-9     # new"
      in text, "owned key replaced, old line as a comment")
check("levels_order = a\n" in text, "levels_order is the user's")
check("level_b = 3:1:-7:-9" in text, "new level added")
check(cm.merge(out, ft_tmpl.splitlines(True), owned=["level_*"], tag="t")[1]
      == [], "owned merge is idempotent")

# A profile that the new version does not have: its [profile N] section and
# the keys that name it are commented out, a key of the template takes the
# template value. radio.ini has no template.
fartd_tmpl = open(os.path.join(LINHT, "configs/fartd.ini")).readlines()
valid = cm.profile_numbers(fartd_tmpl)
check(valid == set(range(1, 14)), "profiles of the template: %r" % sorted(valid))
user = ("[phy]\nprofile = 14       # mine\n[mac]\nrate_max_profile = 10\n"
        "[profile 13]\nphy_rx_latency_us = 5120\n"
        "[profile 14]\nphy_rx_latency_us = 5120\n# a note\n\n[net]\ntun = yes\n")
out, ch = cm.drop_profiles(user.splitlines(True), fartd_tmpl, valid | {0}, "fart-install-X")
text = "".join(out)
check("# profile 14 does not exist since fart-install-X: profile = 14       # mine\n"
      "profile = 1\n" in text, "[phy] profile falls back to the template: %r" % text)
check("rate_max_profile = 10\n" in text, "a profile that exists stays")
check("[profile 13]\nphy_rx_latency_us = 5120\n" in text, "[profile 13] stays")
check("# profile 14 does not exist since fart-install-X, so its section is commented out:\n"
      "# [profile 14]\n# phy_rx_latency_us = 5120\n# a note\n\n[net]\n" in text,
      "[profile 14] commented out: %r" % text)
check(ch == ["phy.profile: 14 -> 1, profile 14 does not exist",
             "[profile 14]: commented out, profile 14 does not exist"], "changes: %r" % ch)
check(cm.drop_profiles(out, fartd_tmpl, valid | {0})[1] == [], "profile rule is idempotent")
out, ch = cm.merge(out, fartd_tmpl)
check("[profile 14]" not in "".join(l for l in out if not l.startswith("#")) and
      not any("phy.profile" in c for c in ch), "the merge does not bring profile 14 back")
# A removed profile as the last section of fartd.ini, followed by the
# include line of radio.ini: conf-merge --profiles-from comments out only
# the keys of the section and keeps the include line.
user = ("[phy]\nprofile = 8\n\n[profile 14]\nphy_rx_latency_us = 5120\n\n"
        "# The settings of the radio menu of the field UI (missing file: none).\n"
        "include = -/etc/fart/radio.ini\n")
d = tempfile.mkdtemp(prefix="fart-merge-test-")
ini = os.path.join(d, "fartd.ini")
tini = os.path.join(d, "fartd.ini.new")
with open(ini, "w") as f:
    f.write(user)
shutil.copy(os.path.join(LINHT, "configs/fartd.ini"), tini)
p = subprocess.run([sys.executable, os.path.join(PKG, "conf-merge.py"), "--profiles-from", tini,
                    "--tag", "t", ini], capture_output=True, text=True)
with open(ini) as f:
    text = f.read()
check(p.returncode == 0 and "[profile 14]: commented out" in p.stdout, "--profiles-from: %r" % p.stdout)
check(text == "[phy]\nprofile = 8\n\n"
      "# profile 14 does not exist since t, so its section is commented out:\n"
      "# [profile 14]\n# phy_rx_latency_us = 5120\n\n"
      "# The settings of the radio menu of the field UI (missing file: none).\n"
      "include = -/etc/fart/radio.ini\n", "include after a removed profile stays: %r" % text)
shutil.rmtree(d)
# radio.ini: no template, the line is commented out (fartd.ini applies)
out, ch = cm.drop_profiles(["[radio]\n", "center_hz = 435000000\n", "[phy]\n", "profile = 14\n"],
                           [], valid | {0}, "t")
check("".join(out) == "[radio]\ncenter_hz = 435000000\n[phy]\n"
      "# profile 14 does not exist since t: profile = 14\n", "radio.ini: %r" % out)
check(ch == ["phy.profile = 14: commented out, profile 14 does not exist"], "radio.ini: %r" % ch)
# a schedule of the field test with two missing profiles: the template's
out, ch = cm.drop_profiles(["full_profiles = 1, 14, 15\n"], ["full_profiles = 1, 2\n"],
                           valid | {0}, "t")
check(out == ["# profiles 14, 15 do not exist since t: full_profiles = 1, 14, 15\n",
              "full_profiles = 1, 2\n"], "schedule: %r" % out)

# A key that the new fartd does not know is commented out, a key of a
# [profile N] section is looked up under [profile N], and the lines before
# the first section and the include lines stay.
known = cm.read_keys(["# keys\n", "[radio]\n", "center_hz\n", "block_len\n",
                      "[profile N]\n", "block_len\n"])
check(known == {"radio": {"center_hz", "block_len"}, "profile N": {"block_len"}},
      "read_keys: %r" % known)
user = ("top = 1\n[radio]\ncenter_hz = 435000000\nperiod_frames = 32   # ALSA\n"
        "include = -/etc/fart/radio.ini\n[profile 8]\nblock_len = 256\nperiod_frames = 64\n"
        "[gone]\nk = 1\n")
out, ch = cm.drop_unknown(user.splitlines(True), known, "t")
check("".join(out) == "top = 1\n[radio]\ncenter_hz = 435000000\n"
      "# [radio] period_frames is not a key since t, so the line is commented out:\n"
      "# period_frames = 32   # ALSA\n"
      "include = -/etc/fart/radio.ini\n[profile 8]\nblock_len = 256\n"
      "# [profile 8] period_frames is not a key since t, so the line is commented out:\n"
      "# period_frames = 64\n[gone]\n"
      "# [gone] k is not a key since t, so the line is commented out:\n# k = 1\n",
      "unknown keys commented out: %r" % "".join(out))
check(ch == ["radio.period_frames = 32: commented out, not a key of this version",
             "profile 8.period_frames = 64: commented out, not a key of this version",
             "gone.k = 1: commented out, not a key of this version"], "changes: %r" % ch)
check(cm.drop_unknown(out, known)[1] == [], "key rule is idempotent")
# The key list of this fartd: every key of its templates is in it, so the
# merge never adds a key that the rule would comment out.
d = tempfile.mkdtemp(prefix="fart-keys-test-")
KEYS = os.path.join(d, "fartd.keys")
p = subprocess.run([sys.executable, GEN_REF, "keys", KEYS], capture_output=True, text=True)
check(p.returncode == 0, "gen-reference.py keys: " + p.stderr)
with open(KEYS) as f:
    known = cm.read_keys(f.readlines())
check("period_frames" not in known.get("radio", ()) and "center_hz" in known.get("radio", ())
      and "block_len" in known.get("profile N", ()), "the key list of fartd: %r" % sorted(known))
for f in sorted(os.listdir(os.path.join(LINHT, "configs"))):
    if f.endswith(".ini"):
        with open(os.path.join(LINHT, "configs", f)) as fh:
            check(cm.drop_unknown(fh.readlines(), known)[1] == [],
                  "configs/%s: every key is a key of fartd" % f)
shutil.rmtree(d)

# --- install.sh in a directory tree ------------------------------------------

SYSTEMCTL = r'''#!/bin/sh
# stand-in of systemctl: state in $SCTL_STATE/{enabled,active,known}/UNIT
S=$SCTL_STATE
echo "$*" >> "$S/calls"
q=0
[ "${2:-}" = -q ] && q=1
case $1 in
is-active) u=${3:-$2}; [ $q = 1 ] || { [ -e "$S/active/$u" ] && echo active || echo inactive; }
    [ -e "$S/active/$u" ] ;;
is-enabled) u=${3:-$2}
    if [ -e "$S/enabled/$u" ]; then [ $q = 1 ] || echo enabled; exit 0; fi
    if [ -e "$S/known/$u" ] || [ -e "$FART_ROOT/etc/systemd/system/$u" ]; then
        [ $q = 1 ] || echo disabled; exit 1; fi
    exit 1 ;;
cat) [ -e "$S/known/$2" ] || [ -e "$FART_ROOT/etc/systemd/system/$2" ] ;;
enable) shift; [ "$1" = --now ] && { shift; touch "$S/active/$1"; }; touch "$S/enabled/$1" ;;
disable) shift; [ "$1" = --now ] && { shift; rm -f "$S/active/$1"; }; rm -f "$S/enabled/$1" ;;
start|restart) shift; for u in "$@"; do touch "$S/active/$u"; done
    for u in "$@"; do [ "$u" = fart-field.target ] && touch "$S/active/fartd.service"; done; true ;;
stop) shift; for u in "$@"; do rm -f "$S/active/$u"; done ;;
list-units) for f in "$S"/active/*; do b=$(basename "$f")
        case $b in fart-field-test@*|fart-pa-test@*) echo "$b loaded active running x";; esac
    done ;;
*) true ;;
esac
'''


def write(path, text, mode=0o644):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write(text)
    os.chmod(path, mode)


# stand-in of fart-keygen: "-c CALL -o FILE" makes FILE (32 random bytes,
# 0600) and FILE.pub, "-p FILE [-c CALL]" prints the public line. The
# "public key" is the hex of the file, the fingerprint its first digits.
KEYGEN = r'''#!/bin/sh
call=CALLSIGN out= pub=
while [ $# -gt 0 ]; do
    case $1 in
    -c) call=$2; shift 2 ;;
    -o) out=$2; shift 2 ;;
    -p) pub=$2; shift 2 ;;
    *) exit 2 ;;
    esac
done
call=$(echo "$call" | tr a-z A-Z)
if [ -n "$out" ]; then
    [ -e "$out" ] && { echo "fart-keygen: $out exists" >&2; exit 1; }
    (umask 077; head -c 32 /dev/urandom > "$out")
    key=$out
else
    key=$pub
    [ -f "$key" ] || { echo "fart-keygen: $key: no such file" >&2; exit 1; }
fi
hex=$(od -An -tx1 "$key" | tr -d ' \n')
[ -n "$out" ] && echo "$call $hex" > "$out.pub"
echo "fingerprint: $(echo "$hex" | cut -c1-4 | tr a-f A-F)-TEST-0000-0000" >&2
echo "$call $hex"
'''


# linht-m33.ko of the payloads: only the vermagic, which install.sh
# compares with the kernel release of the unit (FART_KREL)
KREL = "6.6.52-test"
KO = "ko\0vermagic=%s SMP preempt mod_unload modversions aarch64\0" % KREL


def make_payload(d, version, fartd_text="#!/bin/sh\necho fartd\n"):
    """A payload as build.sh makes it, with scripts in place of programs."""
    b = os.path.join(d, "opt/fart/bin")
    write(os.path.join(b, "fartd"), fartd_text, 0o755)
    write(os.path.join(b, "fart-keygen"), KEYGEN, 0o755)
    write(os.path.join(b, "fartctl"), "#!/bin/sh\nexit 0\n", 0o755)
    shutil.copy(os.path.join(LINHT, "scripts/fart-mode"), os.path.join(b, "fart-mode"))
    shutil.copy(os.path.join(LINHT, "link/fart-link.py"), os.path.join(b, "fart-link"))
    shutil.copy(os.path.join(LINHT, "../../tools/uplink/fart-uplink"), os.path.join(b, "fart-uplink"))
    write(os.path.join(d, "opt/fart/share/field-ui/README.md"), "ui\n")
    write(os.path.join(d, "opt/fart/share/m33/fart-m33.elf"), "ELF " + version + "\n")
    write(os.path.join(d, "opt/fart/lib/modules/linht-m33.ko"), KO)
    write(os.path.join(d, "usr/local/bin/linht-chargerd"), "#!/bin/sh\n", 0o755)
    write(os.path.join(d, "usr/local/bin/linht-gnssd"), "#!/bin/sh\n", 0o755)
    for f in os.listdir(os.path.join(LINHT, "configs")):
        os.makedirs(os.path.join(d, "templates/fart"), exist_ok=True)
        shutil.copy(os.path.join(LINHT, "configs", f), os.path.join(d, "templates/fart", f))
    write(os.path.join(d, "templates/linht/chargerd.conf"), "pfm = off\nquiet_max_s = 300\n")
    write(os.path.join(d, "templates/linht/gnssd.conf"), "device = /dev/ttyLP2\n")
    for f in os.listdir(os.path.join(LINHT, "systemd")):
        os.makedirs(os.path.join(d, "systemd"), exist_ok=True)
        shutil.copy(os.path.join(LINHT, "systemd", f), os.path.join(d, "systemd", f))
    for f in ("rtc1-hctosys.service",):
        shutil.copy(os.path.join(PKG, "files", f), os.path.join(d, "systemd", f))
    write(os.path.join(d, "systemd/linht-chargerd.service"), "[Service]\nExecStart=/usr/local/bin/linht-chargerd\n")
    write(os.path.join(d, "systemd/linht-gnssd.service"), "[Service]\nExecStart=/usr/local/bin/linht-gnssd\n")
    os.makedirs(os.path.join(d, "systemd-conf"), exist_ok=True)
    shutil.copy(os.path.join(PKG, "files/10-watchdog.conf"), os.path.join(d, "systemd-conf"))
    os.makedirs(os.path.join(d, "systemd-dropin"), exist_ok=True)
    shutil.copy(os.path.join(PKG, "files/rtc1-hctosys-mark.conf"), os.path.join(d, "systemd-dropin"))
    write(os.path.join(d, "dbus/org.m17project.linht.Charger1.conf"), "<busconfig/>\n")
    write(os.path.join(d, "dbus/org.m17project.linht.Gnss1.conf"), "<busconfig/>\n")
    os.makedirs(os.path.join(d, "installer"), exist_ok=True)
    for f in ("install.sh", "conf-merge.py"):
        shutil.copy(os.path.join(PKG, f), os.path.join(d, "installer", f))
    subprocess.run([sys.executable, GEN_REF, "keys", os.path.join(d, "installer/fartd.keys")],
                   check=True)
    write(os.path.join(d, "VERSION"), "version=%s\ncommit=abc%s\nboard=linht-revC\n" % (version, version[-1]))
    lines = []
    for top, _, files in os.walk(d):
        for f in sorted(files):
            p = os.path.join(top, f)
            with open(p, "rb") as fh:
                lines.append("%s  ./%s\n" % (hashlib.sha256(fh.read()).hexdigest(),
                                             os.path.relpath(p, d)))
    write(os.path.join(d, "MANIFEST"), "".join(sorted(lines)))


base = tempfile.mkdtemp(prefix="fart-pkg-test-")
root = os.path.join(base, "root")
state = os.path.join(base, "sctl")
for s in ("enabled", "active", "known"):
    os.makedirs(os.path.join(state, s))
# The stock image: the GUI enabled and running, the proxy, first boot done.
for u in ("linht-gui-test.service", "linht-zmq-proxy.service", "linht-first-boot.service",
          "linht-volume-ctrl.service"):
    open(os.path.join(state, "known", u), "w").close()
for u in ("linht-gui-test.service", "linht-zmq-proxy.service", "linht-volume-ctrl.service"):
    open(os.path.join(state, "enabled", u), "w").close()
    open(os.path.join(state, "active", u), "w").close()
write(os.path.join(root, "etc/hostname"), "linht\n")
# The USB network of the image, with the address that the user set on Rev C.
USBNET = ("[Match]\nName=usb0\n\n[Network]\nAddress=10.17.18.17/24\nDHCPServer=on\n\n"
          "[DHCPServer]\nEmitDNS=no\nEmitRouter=no\nPoolSize=1\n")
write(os.path.join(root, "etc/systemd/network/20-usb0.network"), USBNET)
DROPIN = "etc/systemd/network/20-usb0.network.d/60-fart-usb.conf"
write(os.path.join(root, "sys/devices/soc0/serial_number"), "0123456789abcdef\n")
sctl = os.path.join(base, "systemctl")
write(sctl, SYSTEMCTL, 0o755)
dt_c = os.path.join(base, "dt-c")
write(os.path.join(dt_c, "model"), "LinHT\0")
write(os.path.join(dt_c, "compatible"), "compulab,mcm-imx93\0fsl,imx93\0")
os.makedirs(os.path.join(dt_c, "clock-aic3100-mclk"))
dt_b = os.path.join(base, "dt-b")
shutil.copytree(dt_c, dt_b)
os.rmdir(os.path.join(dt_b, "clock-aic3100-mclk"))
pay1 = os.path.join(base, "pay1")
pay2 = os.path.join(base, "pay2")
make_payload(pay1, "20261120-aaaaaa1")
make_payload(pay2, "20261121-bbbbbb2", "#!/bin/sh\necho fartd 2\n")
# The second version has a new key, as an upgrade of the templates would.
with open(os.path.join(pay2, "templates/fart/link.conf"), "a") as f:
    f.write("new_link_key = 7\n")
# The second version has one more program, and the image has a file of its
# own named like a FART program: the installer leaves it alone.
write(os.path.join(pay2, "opt/fart/bin/fart-new"), "#!/bin/sh\necho new\n", 0o755)
# It also brings the man command (mandoc) with the man pages and their
# index mandoc.db.
write(os.path.join(pay2, "opt/fart/bin/man"), "#!/bin/sh\necho man\n", 0o755)
for page in MAN_PAGES + ("mandoc.db",):
    write(os.path.join(pay2, "opt/fart/share/man", page), ".TH X\n")
MANDB = os.path.join(root, "opt/fart/share/man/mandoc.db")
# Earlier packages had the libraries of the RF path helper with their
# headers for a build on the unit; the upgrade removes them.
SDK = ("lib/libsx1255.a", "lib/liblinht-ctrl.a", "lib/libgpiod.a",
       "include/sx1255.h", "include/liblinht-ctrl.h")
write(os.path.join(root, "usr/bin/fart-stock"), "#!/bin/sh\necho stock\n", 0o755)
write(os.path.join(pay2, "opt/fart/bin/fart-stock"), "#!/bin/sh\necho ours\n", 0o755)
# and linht-gnssd of the second version takes the time from GNSS, and
# GNSS stays on with the empty "settings" of the package
with open(os.path.join(pay2, "templates/linht/gnssd.conf"), "a") as f:
    f.write("system_clock = auto\nrtc = on\ntime_sync_threshold_s = 2\nsettings =\n")


def manifest(d):
    lines = []
    for top, _, files in os.walk(d):
        for f in sorted(files):
            p = os.path.join(top, f)
            if os.path.relpath(p, d) == "MANIFEST":
                continue
            with open(p, "rb") as fh:
                lines.append("%s  ./%s\n" % (hashlib.sha256(fh.read()).hexdigest(),
                                             os.path.relpath(p, d)))
    write(os.path.join(d, "MANIFEST"), "".join(sorted(lines)))


manifest(pay2)


def links():
    """The links of the FART programs in /usr/bin: name -> target."""
    ub = os.path.join(root, "usr/bin")
    return {f: os.readlink(os.path.join(ub, f)) for f in sorted(os.listdir(ub))
            if os.path.islink(os.path.join(ub, f))} if os.path.isdir(ub) else {}


def inst(pay, *args, dt=dt_c, arch="aarch64", krel=KREL, stdin=subprocess.DEVNULL):
    env = dict(os.environ, FART_KNOB=os.path.join(base, "no-knob"), FART_ROOT=root, FART_SYSTEMCTL=sctl, FART_DT=dt,
               FART_ARCH=arch, FART_KREL=krel, SCTL_STATE=state, TMPDIR=base)
    p = subprocess.run(["sh"] + (["-x"] if os.environ.get("SHX") else []) + [os.path.join(pay, "installer/install.sh"),
                        "--payload", pay] + list(args), env=env,
                       stdin=stdin, capture_output=True, text=True)
    return p.returncode, p.stdout + p.stderr


def tree(*dirs):
    """Hash of the files under the given parts of the root."""
    h = hashlib.sha256()
    for d in dirs:
        for top, sub, files in sorted(os.walk(os.path.join(root, d))):
            sub.sort()
            for f in sorted(files):
                p = os.path.join(top, f)
                h.update(p.encode())
                with open(p, "rb") as fh:
                    h.update(fh.read())
    return h.hexdigest()


def rd(rel):
    with open(os.path.join(root, rel)) as f:
        return f.read()


def en(u):
    return os.path.exists(os.path.join(state, "enabled", u))


def act(u):
    return os.path.exists(os.path.join(state, "active", u))


# The programs of the payload (build.sh) and of the developer install
# (fart-mode install): the bench tools are on the unit, so that a
# recording made there is processed there (fart-iq-decode).
def programs(path, start):
    with open(path) as f:
        text = f.read()
    i = text.index(start)
    return set(re.findall(r"[\w./-]+/(fart-[\w-]+)", text[i:text.index("; do", i)]))


pay_progs = programs(os.path.join(PKG, "build.sh"), "for f in src/daemon/fartd")
dev_progs = programs(os.path.join(LINHT, "scripts/fart-mode"), "for f in src/daemon/fartd")
for p in ("fart-iq-decode", "fart-phytest", "fart-keygen"):
    check(p in pay_progs, p + " in the payload")
    check(p in dev_progs, p + " in fart-mode install")
check(dev_progs <= pay_progs, "fart-mode installs no program that the payload lacks: %r"
      % (dev_progs - pay_progs))

# fartd.service: SIGTERM to fartd only, so that its RF path helper keys
# the LEAVE frames.
with open(os.path.join(LINHT, "systemd/fartd.service")) as f:
    unit = f.read()
check(re.search(r"^KillMode=mixed$", unit, re.M) is not None, "fartd.service: KillMode=mixed")

# Refusals before anything changes.
rc, o = inst(pay1, "--yes", "--callsign", "N0TEST", dt=dt_b)
check(rc != 0 and "requires a LinHT Rev C" in o, "Rev B refused: " + o)
rc, o = inst(pay1, "--yes", "--callsign", "N0TEST", arch="x86_64")
check(rc != 0 and "aarch64" in o, "x86_64 refused")
rc, o = inst(pay1, "--yes")
check(rc != 0 and "--callsign" in o, "first install without callsign refused")
check(not os.path.exists(os.path.join(root, "opt/fart")), "nothing installed after refusals")

# Dry run of the first install: nothing changes.
before = tree("etc", "opt", "usr")
rc, o = inst(pay1, "--yes", "--callsign", "n0test", "--address", "5", "--dry-run")
check(rc == 0, "dry run: " + o)
check(tree("etc", "opt", "usr") == before, "dry run changes no file")
check("[dry-run] new station key /etc/fart/station.key for N0TEST" in o and
      "key none yet, made at the install" in o, "dry run: the key would be made: " + o)
check(en("linht-gui-test.service"), "dry run leaves the stock GUI")

# First install.
rc, o = inst(pay1, "--yes", "--callsign", "n0test", "--address", "5")
check(rc == 0, "first install: " + o)
check(os.path.exists(os.path.join(root, "etc/systemd/system/fart-web.service")) and
      not en("fart-web.service") and not act("fart-web.service"), "the web UI installed and disabled")
ini = rd("etc/fart/fartd.ini")
check("callsign = N0TEST" in ini, "callsign set")
check("address = 0x0005" in ini, "address set")
check("ipv4 = 10.73.0.5/24" in ini, "radio0 address from the station number")
check(not os.path.exists(os.path.join(root, "etc/fart/radio.ini")), "no radio.ini")
# The roles of SET, Role: the files of the installer, and role.ini of the
# UI (none yet: the role peer) after the radio settings.
check(re.search(r"(?m)^include = -/etc/fart/radio.ini\n(#.*\n)*include = -/etc/fart/role.ini\n",
                ini) is not None, "fartd.ini includes role.ini after radio.ini")
check(rd("etc/fart/role-hotspot.ini") == open(os.path.join(LINHT, "configs/role-hotspot.ini")).read() and
      rd("etc/fart/role-client.ini") == open(os.path.join(LINHT, "configs/role-client.ini")).read() and
      not os.path.exists(os.path.join(root, "etc/fart/role.ini")), "role files installed")
check(os.access(os.path.join(root, "opt/fart/bin/fart-uplink"), os.X_OK) and
      links().get("fart-uplink") == "../../opt/fart/bin/fart-uplink",
      "fart-uplink installed, in the PATH: %r" % links())
check("pa_allow = no" in rd("etc/fart/field-test.conf"), "field test PA locked")
check("version=20261120-aaaaaa1" in rd("opt/fart/VERSION"), "VERSION written")
check(rd("opt/fart/COMMIT").strip() == "abc1", "COMMIT written")
check(rd("lib/firmware/fart-m33.elf").startswith("ELF ") and
      rd("opt/fart/lib/modules/linht-m33.ko") == KO,
      "the M33 firmware in /lib/firmware, the module in /opt/fart/lib/modules")
for u in ("fart-field.target", "linht-chargerd.service", "linht-gnssd.service",
          "rtc1-hctosys.service"):
    check(en(u), u + " enabled")
check(os.path.exists(os.path.join(root, "etc/systemd/system.conf.d/10-watchdog.conf")) and
      "SoC watchdog: 10-watchdog.conf, active after a reboot" in o,
      "an image without a watchdog setting: the one of the package: " + o)
RTC_UNIT = "etc/systemd/system/rtc1-hctosys.service"
RTC_DROPIN = "etc/systemd/system/rtc1-hctosys.service.d/50-fart-mark.conf"
check(os.path.exists(os.path.join(root, RTC_UNIT)) and
      not os.path.exists(os.path.join(root, RTC_DROPIN)),
      "an image without rtc1-hctosys: the unit of the package, no drop-in")
check(not en("linht-gui-test.service") and not act("linht-gui-test.service"),
      "stock GUI disabled and stopped")
check(rd("etc/fart/stock-gui-was-enabled").strip() == "yes", "note for fart-mode disable")
check(act("fart-field.target"), "FART started")
check("GNSS time:  system_clock auto, rtc on" in o,
      "summary: the GNSS time defaults of linht-gnssd: " + o)
check(en("linht-zmq-proxy.service"), "proxy stays enabled")
check(not en("linht-volume-ctrl.service"), "knob service without its ADC disabled")
st = rd("var/backups/fart/stock-state").splitlines()
check(all(len(l.split()) == 2 for l in st) and "ntpd.service absent" in st,
      "stock-state: one unit and one state per line: %r" % st)
check(os.path.exists(os.path.join(root, "etc/dbus-1/system.d/org.m17project.linht.Gnss1.conf")),
      "D-Bus policy installed")
check(os.path.exists(os.path.join(root, "opt/fart/share/installer/install.sh")),
      "installer kept for uninstall")
# The commands in the PATH of the image (/usr/bin), also for ssh without a
# login shell: relative links, so that they work in this test tree too.
l1 = links()
check(l1 == {p: "../../opt/fart/bin/" + p for p in
             ("fart-keygen", "fart-link", "fart-mode", "fart-uplink", "fartctl", "fartd")},
      "links in /usr/bin for every program fart*: %r" % l1)
check(subprocess.run([os.path.join(root, "usr/bin/fartctl")]).returncode == 0,
      "/usr/bin/fartctl runs /opt/fart/bin/fartctl")
check(os.path.exists(os.path.join(root, DROPIN)), "drop-in of the USB network written")
# Signed links: the key of the unit with the callsign, 0600; the
# directory of the replay state; [auth] of the template.
KEY = os.path.join(root, "etc/fart/station.key")
check(os.path.getsize(KEY) == 32 and os.stat(KEY).st_mode & 0o777 == 0o600,
      "station key made, mode 0600")
check(rd("etc/fart/station.key.pub").startswith("N0TEST "), "public line with the callsign")
check(os.path.isdir(os.path.join(root, "var/lib/fart")), "/var/lib/fart for the replay state")
check("\n[auth]\n" in ini and "\nmode = verify-if-known " in ini and
      "\nkey = /etc/fart/station.key " in ini and
      "known_keys = /etc/fart/known_keys" in ini and
      "state_file = /var/lib/fart/auth-state" in ini, "[auth] in fartd.ini")


def keyhex():
    with open(KEY, "rb") as f:
        return f.read().hex()


FP = keyhex()[:4].upper() + "-TEST-0000-0000"
check("signing:    verify-if-known, key %s (/etc/fart/station.key)" % FP in o,
      "summary: the mode and the fingerprint: " + o)
key0 = keyhex()
d = rd(DROPIN)
check("SendOption=121:string:\\x10\\x0a\\x49\\x0a\\x11\\x12\\x11\n" in d and
      "SendOption=249:" in d and "EmitRouter=no" in d,
      "route 10.73.0.0/16 via the address of usb0 (10.17.18.17)")
check("station 5." in d and "IPv6" not in d, "drop-in of station 5, no IPv6 of the link mode")
check(rd("etc/systemd/network/20-usb0.network") == USBNET, "the .network file is unchanged")
check("laptop route:" in o, "the install reports the laptop route: " + o)
check(not os.path.isdir(os.path.join(root, "var/backups/fart/")) or
      not [d for d in os.listdir(os.path.join(root, "var/backups/fart")) if d[0] == "2"],
      "no backup on a first install")

# The same version again: no change of the files, a backup.
before = tree("etc", "opt/fart/bin", "opt/fart/share", "usr")
rc, o = inst(pay1, "--yes")
check(rc == 0, "same version again: " + o)
check("again" in o and "configuration: no change" in o, "re-run says no change: " + o)
check(tree("etc", "opt/fart/bin", "opt/fart/share", "usr") == before,
      "re-run changes no file")
backups = sorted(d for d in os.listdir(os.path.join(root, "var/backups/fart")) if d[0] == "2")
check(len(backups) == 1, "one backup")
check(os.stat(os.path.join(root, "var/backups/fart", backups[0])).st_mode & 0o777 == 0o700,
      "the backup with the secret key is for root only")

# The user changes settings: SET screen (radio.ini with the PA open), the
# field test PA lock, a key removed from link.conf, a carrier.
# The UI of an older version chose profile 14, which this version does not
# have, and the configuration has its section and a schedule with it.
write(os.path.join(root, "etc/fart/radio.ini"),
      "[radio]\ncenter_hz = 435000000\n[phy]\nprofile = 14\n[txpower]\npa_allow = yes\nindex = 0\n")
ft = rd("etc/fart/field-test.conf").replace("pa_allow = no", "pa_allow = yes")
ft = re.sub(r"(?m)^quick_profiles = .*$", "quick_profiles = 1, 14", ft)
write(os.path.join(root, "etc/fart/field-test.conf"), ft)
# The fartd.ini of a version before signed links: no [auth] section.
old_ini = ini[:ini.index("\n[auth]\n")] + ini[ini.index("\n[radio]\n"):]
check("[auth]\n" not in old_ini and "callsign = N0TEST" in old_ini, "a fartd.ini without [auth]")
old_ini = old_ini.replace("\n[profile 13]\n", "\n[profile 14]\nphy_rx_latency_us = 5120\n[profile 13]\n")
write(os.path.join(root, "etc/fart/fartd.ini"),
      old_ini.replace("center_hz = 438100000", "center_hz = 432100000"))
# fartd heard and the operator confirmed a key: the upgrade keeps the file
write(os.path.join(root, "etc/fart/known_keys"), "N5CALL-B 00ff since=2026-11-22T10:00:00Z\n", 0o600)
link = "".join(l for l in rd("etc/fart/link.conf").splitlines(True)
               if not l.startswith("ui_link"))
write(os.path.join(root, "etc/fart/link.conf"), link)
radio_before = rd("etc/fart/radio.ini")
# The user keeps the AB1805 out of the time from GNSS.
# and an upstream gnssd.conf turns GNSS off unless settings.yaml says on
write(os.path.join(root, "etc/linht/gnssd.conf"), rd("etc/linht/gnssd.conf") + "rtc = off\n"
      "settings = /usr/share/linht/settings.yaml\n")
# The installed version is one from before the drop-in.
os.remove(os.path.join(root, DROPIN))
# A field test runs: refused without --force.
open(os.path.join(state, "active", "fart-field-test@full.service"), "w").close()
for f in SDK:
    write(os.path.join(root, "opt/fart", f), "sdk %s\n" % f)
rc, o = inst(pay2, "--yes")
check(rc != 0 and "fart-field-test@full.service" in o, "running field test refused")
os.remove(os.path.join(state, "active", "fart-field-test@full.service"))

# Upgrade. The operator has enabled the web UI.
open(os.path.join(state, "enabled", "fart-web.service"), "w").close()
rc, o = inst(pay2, "--yes", "--no-reboot")
check(rc == 0, "upgrade: " + o)
check("restart fart-web" in o and act("fart-web.service"), "the enabled web UI restarted: " + o)
check("upgrade 20261120-aaaaaa1 -> 20261121-bbbbbb2" in o, "upgrade detected")
check(rd("etc/fart/radio.ini") == radio_before.replace(
    "profile = 14\n", "# profile 14 does not exist since fart-install-20261121-bbbbbb2: profile = 14\n"),
    "radio.ini: only profile 14 commented out: %r" % rd("etc/fart/radio.ini"))
check(re.search(r"(?m)^# profile 14 does not exist since fart-install-20261121-bbbbbb2: "
                r"quick_profiles = 1, 14\nquick_profiles = 1, 2, 4, 8, 11$",
                rd("etc/fart/field-test.conf")), "field-test.conf: the schedule of the template")
check(re.search(r"(?m)^# \[profile 14\]\n# phy_rx_latency_us = 5120$", rd("etc/fart/fartd.ini")),
      "fartd.ini: [profile 14] commented out")
check("profiles:   commented out" in o and "radio.ini: phy.profile = 14: commented out" in o and
      "fartd.ini: [profile 14]: commented out" in o and
      "field-test.conf: quick_profiles: 1, 14 -> 1, 2, 4, 8, 11" in o,
      "summary names the profile changes: " + o)
check("pa_allow = yes" in rd("etc/fart/field-test.conf"), "field test PA lock kept open")
check("fartd yes, field test yes" in o, "PA lock shown as it was: " + o)
ini2 = rd("etc/fart/fartd.ini")
check("center_hz = 432100000" in ini2 and "callsign = N0TEST" in ini2,
      "fartd.ini user values kept")
check("\n[auth]\nsign = yes" in ini2 and
      "\nmode = verify-if-known\nkey = /etc/fart/station.key\n" in ini2 and
      "state_file = /var/lib/fart/auth-state" in ini2 and
      ini2.rstrip().endswith("# The settings of the SET screen of the field UI (missing file: none).\n"
                             "include = -/etc/fart/radio.ini\n"
                             "# The role of SET, Role (missing file: the role peer).\n"
                             "include = -/etc/fart/role.ini"),
      "upgrade: [auth] added before the includes: %r" % ini2[-600:])
check(keyhex() == key0 and os.stat(KEY).st_mode & 0o777 == 0o600, "upgrade keeps the key")
check(rd("etc/fart/known_keys").startswith("N5CALL-B 00ff") and
      os.stat(os.path.join(root, "etc/fart/known_keys")).st_mode & 0o777 == 0o600,
      "upgrade keeps the known keys and their mode")
l2 = rd("etc/fart/link.conf")
check("ui_link = no" in l2 and "new_link_key = 7" in l2, "new keys added to link.conf")
g2 = rd("etc/linht/gnssd.conf")
check("system_clock = auto" in g2 and "time_sync_threshold_s = 2" in g2 and
      "rtc = off" in g2 and "rtc = on" not in g2,
      "gnssd.conf: the new time keys added, rtc of the user kept: %r" % g2)
check(re.search(r"(?m)^# before fart-install-20261121-bbbbbb2: settings = /usr/share/linht/settings\.yaml\n"
                r"settings =\n", g2), "gnssd.conf: the empty settings of the package, GNSS on: %r" % g2)
check("GNSS time:  system_clock auto, rtc off" in o, "summary after the upgrade: " + o)
check("is not" not in o, "no warning about the GNSS time keys: " + o)
check("echo fartd 2" in rd("opt/fart/bin/fartd"), "new program installed")
check(links().get("fart-new") == "../../opt/fart/bin/fart-new" and
      "echo new" in rd("usr/bin/fart-new"), "upgrade: link of the new program")
check(links().get("man") == "../../opt/fart/bin/man" and
      all(os.path.isfile(os.path.join(root, "opt/fart/share/man", p)) for p in MAN_PAGES),
      "upgrade: man in /usr/bin and the man pages in /opt/fart/share/man")
check(os.path.isfile(MANDB), "upgrade: mandoc.db installed")
check(not any(os.path.exists(os.path.join(root, "opt/fart", f)) for f in SDK) and
      not os.path.exists(os.path.join(root, "opt/fart/include")),
      "upgrade: the libraries and headers of earlier packages removed")
check(not os.path.islink(os.path.join(root, "usr/bin/fart-stock")) and
      "echo stock" in rd("usr/bin/fart-stock") and
      "/usr/bin/fart-stock belongs to the image: no link" in o, "a file of the image stays: " + o)
check(len([d for d in os.listdir(os.path.join(root, "var/backups/fart")) if d[0] == "2"]) >= 1,
      "backup of the upgrade")
up = sorted(d for d in os.listdir(os.path.join(root, "var/backups/fart")) if d[0] == "2")[-1]
check("ROLLBACK to 20261120-aaaaaa1:\n  sh fart-linht-revC-*-aarch64.run --rollback %s\n" % up in o and
      "keeps the newest 5 backups" in o, "the upgrade prints its rollback stamp: " + o)
check(not any(d.startswith(".partial") for d in os.listdir(os.path.join(root, "var/backups/fart"))),
      "no partial backup left")
check(act("fart-field.target"), "FART running after the upgrade")
check(os.path.exists(os.path.join(root, DROPIN)), "upgrade: drop-in of the USB network written: " + o)

# After the upgrade: a new key from the field UI (the old one kept) and
# one more confirmed key. The rollback keeps both.
os.rename(KEY, KEY + ".old")
os.rename(KEY + ".pub", KEY + ".old.pub")
subprocess.run([os.path.join(pay2, "opt/fart/bin/fart-keygen"), "-c", "N0TEST", "-o", KEY],
               capture_output=True, check=True)
key1 = keyhex()
write(os.path.join(root, "etc/fart/known_keys"), rd("etc/fart/known_keys") + "N1CALL 11ee\n", 0o600)
# Rollback: the programs of the first version, the settings of before.
import time
time.sleep(1.1)  # a new time stamp for the backup of the rollback
rc, o = inst(pay2, "--rollback")
check(rc == 0, "rollback: " + o); print(o) if os.environ.get("SHOWRB") else None
check("echo fartd 2" not in rd("opt/fart/bin/fartd"), "rollback: old program")
check(links() == l1, "rollback: the links of the old version: %r" % links())
check("version=20261120-aaaaaa1" in rd("opt/fart/VERSION"), "rollback: old VERSION")
check("FART 20261120-aaaaaa1 on" in o, "rollback summary shows the restored version")
check(rd("etc/fart/radio.ini") == radio_before, "rollback keeps radio.ini")
check(not os.path.exists(MANDB), "rollback to a version without man pages: mandoc.db removed")
check(all(rd("opt/fart/" + f) == "sdk %s\n" % f for f in SDK),
      "rollback: the libraries of the old installation back")
check(not os.path.exists(os.path.join(root, DROPIN)),
      "rollback to a version before the drop-in: drop-in removed")
check(keyhex() == key1 and os.path.exists(KEY + ".old") and
      os.stat(KEY).st_mode & 0o777 == 0o600, "rollback keeps the key of now and the old one")
check("N1CALL 11ee" in rd("etc/fart/known_keys"), "rollback keeps the known keys of now")

# A rollback that cannot go through changes nothing: a stamp without a
# backup (the installer removed it as one of the older ones), a backup
# without some of its files and one whose archive is cut short. On the
# units such a rollback once stopped fartd and removed /opt/fart/VERSION
# and the M33 firmware before it found out.
BK = os.path.join(root, "var/backups/fart")


def stamps():
    return sorted(d for d in os.listdir(BK) if d[0] == "2")


def unchanged(what, *args):
    before = (tree("etc", "opt", "usr", "lib"), stamps(), act("fart-field.target"))
    rc, o = inst(pay2, "--rollback", *args)
    check(rc != 0 and "nothing was changed" in o and stamps()[-1] in o,
          "rollback %s fails and lists the backups: %s" % (what, o))
    check((tree("etc", "opt", "usr", "lib"), stamps(), act("fart-field.target")) == before,
          "rollback %s changes nothing" % what)
    return o


o = unchanged("to a missing stamp", "20200101T000000Z")
check("no backup 20200101T000000Z" in o, "missing stamp named: " + o)
unchanged("to a stamp of a wrong form", "../../etc")
good = os.path.join(BK, stamps()[-1])
part = os.path.join(BK, "20200102T000000Z")
os.makedirs(part)
shutil.copy(os.path.join(good, "version"), part)
shutil.copy(os.path.join(good, "files.tar.gz"), part)
o = unchanged("to a backup without units", "20200102T000000Z")
check("incomplete: it has no units" in o, "incomplete backup named: " + o)
shutil.copy(os.path.join(good, "units"), part)
with open(os.path.join(good, "files.tar.gz"), "rb") as f:
    whole = f.read()
with open(os.path.join(part, "files.tar.gz"), "wb") as f:
    f.write(whole[:len(whole) // 2])
o = unchanged("to a cut archive", "20200102T000000Z")
check("is damaged" in o, "damaged backup named: " + o)
shutil.rmtree(part)
# The oldest of the kept backups is a valid source: the backup that the
# rollback makes first must not remove it (it did, then the rollback
# went on without its files). It holds the second version here.
newest = stamps()[-1]
check(rd("var/backups/fart/%s/version" % newest).strip() == "20261121-bbbbbb2",
      "the backup of the rollback holds the second version")
for s in stamps()[:-1]:
    shutil.rmtree(os.path.join(BK, s))
oldest = "20200103T000000Z"
shutil.copytree(os.path.join(BK, newest), os.path.join(BK, oldest))
shutil.rmtree(os.path.join(BK, newest))
for i in range(4):
    shutil.copytree(os.path.join(BK, oldest), os.path.join(BK, "2020010%dT000000Z" % (4 + i)))
check(len(stamps()) == 5, "five backups, as many as the installer keeps: %r" % stamps())
time.sleep(1.1)
rc, o = inst(pay2, "--rollback", oldest)
check(rc == 0 and "echo fartd 2" in rd("opt/fart/bin/fartd") and
      "version=20261121-bbbbbb2" in rd("opt/fart/VERSION") and
      rd("lib/firmware/fart-m33.elf") == "ELF 20261121-bbbbbb2\n",
      "rollback to the oldest backup: " + o)
check(oldest in stamps() and len(stamps()) == 6, "the source of the rollback stays: %r" % stamps())
back = stamps()[-1]
check(re.search(r"ROLLBACK to 20261120-aaaaaa1:\n  sh fart-linht-revC-\*-aarch64\.run "
                r"--rollback %s\n  \(/var/backups/fart keeps the newest 5 backups, 6 now" % back, o),
      "the rollback prints the way back: " + o)
# and back to the first version with the stamp that it printed
time.sleep(1.1)
rc, o = inst(pay2, "--rollback", back)
check(rc == 0 and "version=20261120-aaaaaa1" in rd("opt/fart/VERSION") and links() == l1,
      "rollback with the printed stamp: " + o)
check(oldest not in stamps() and back in stamps() and len(stamps()) == 6,
      "the oldest backup removed, the source of the rollback kept: %r" % stamps())

# Uninstall: the stock GUI comes back, the configuration stays.
write(os.path.join(root, "etc/linht/gnssd.conf"), "device = /dev/ttyLP2\n"
      "# before fart-install-20261121-bbbbbb2: settings = /usr/share/linht/settings.yaml\n"
      "settings =\nrtc = off\n")
rc, o = inst(pay2, "--uninstall")
check(rc == 0, "uninstall: " + o)
check(rd("etc/linht/gnssd.conf") == "device = /dev/ttyLP2\n"
      "settings = /usr/share/linht/settings.yaml\nrtc = off\n",
      "uninstall: settings of gnssd.conf as before the install: %r" % rd("etc/linht/gnssd.conf"))
check(not os.path.exists(os.path.join(root, "opt/fart/bin")), "programs removed")
check(not os.path.exists(MANDB), "uninstall: mandoc.db removed")
check(not os.path.exists(os.path.join(root, "etc/systemd/system/fartd.service")), "units removed")
check(not os.path.exists(os.path.join(root, "usr/local/bin/linht-chargerd")), "daemons removed")
check(links() == {} and "echo stock" in rd("usr/bin/fart-stock"),
      "uninstall: links removed, the file of the image kept")
check(en("linht-gui-test.service") and act("linht-gui-test.service"), "stock GUI back")
check(en("linht-volume-ctrl.service"), "knob service back after uninstall")
check(not en("fart-field.target") and not en("linht-chargerd.service"), "FART units disabled")
check(os.path.exists(os.path.join(root, "etc/fart/fartd.ini")), "configuration kept")
check(keyhex() == key1, "uninstall keeps the station key")

# Install again over the kept configuration: no question, settings kept.
rc, o = inst(pay2, "--yes", "--no-start")
check(rc == 0, "install over a kept configuration: " + o)
check("callsign = N0TEST" in rd("etc/fart/fartd.ini"), "kept callsign used")
check(os.path.exists(os.path.join(root, DROPIN)), "install again: drop-in written")

# Dry run of an upgrade on an installed unit: no file changes.
before = tree("etc", "opt", "usr")
rc, o = inst(pay1, "--dry-run")
check(rc == 0 and "dry run" in o, "dry run upgrade: " + o)
check(tree("etc", "opt", "usr") == before, "dry run upgrade changes no file")

# Rollback with the drop-in in the backup: it stays.
time.sleep(1.1)
rc, o = inst(pay2, "--yes", "--no-reboot")
check(rc == 0, "upgrade again: " + o)
time.sleep(1.1)
rc, o = inst(pay2, "--rollback")
check(rc == 0 and os.path.exists(os.path.join(root, DROPIN)),
      "rollback to a version with the drop-in keeps it: " + o)

# Uninstall removes the drop-in, the .network file stays as it was, and
# an empty settings that the package added to gnssd.conf.
write(os.path.join(root, "etc/linht/gnssd.conf"), "device = /dev/ttyLP2\nsettings =\n")
rc, o = inst(pay2, "--uninstall")
check(rc == 0, "uninstall again: " + o)
check(rd("etc/linht/gnssd.conf") == "device = /dev/ttyLP2\n",
      "uninstall: the settings key of the package removed: %r" % rd("etc/linht/gnssd.conf"))
check(not os.path.exists(os.path.join(root, DROPIN)) and
      not os.path.exists(os.path.dirname(os.path.join(root, DROPIN))),
      "uninstall: drop-in removed")
check(rd("etc/systemd/network/20-usb0.network") == USBNET, "uninstall: .network unchanged")

# Automatic addresses: no station number is given. The node address
# comes from the callsign, radio0 and the laptop follow it.
time.sleep(1.1)
rc, o = inst(pay2, "--yes", "--no-reboot", "--callsign", "n5call", "--address", "auto")
check(rc == 0, "install with --address auto: " + o)
ini = rd("etc/fart/fartd.ini")
check("callsign = N5CALL" in ini and "\naddress = auto" in ini and "\nipv4 = auto" in ini,
      "address = auto and ipv4 = auto in fartd.ini")
check(keyhex() == key1 and rd("etc/fart/station.key.pub") == "N5CALL %s\n" % key1,
      "a new callsign: the same key, its public line with the new callsign: %r" %
      rd("etc/fart/station.key.pub"))
check("station key: /etc/fart/station.key.pub for the callsign N5CALL" in o, "the installer says so")
# The mode that the operator chose in SET stays over an upgrade.
write(os.path.join(root, "etc/fart/fartd.ini"),
      ini.replace("mode = verify-if-known", "mode = require"))
time.sleep(1.1)
rc, o = inst(pay2, "--yes", "--no-reboot")
check(rc == 0 and "\nmode = require" in rd("etc/fart/fartd.ini") and
      "\nmode = verify-if-known" not in rd("etc/fart/fartd.ini"),
      "the operator's mode kept: " + o)
check("signing:    require," in o, "summary with the mode of the operator: " + o)
check("address_file = /etc/fart/node-address" in ini, "the address file of the template")
d = rd(DROPIN)
check("\\x10\\x0a\\x49\\x0a\\x11\\x12\\x11\\x10\\x0a\\x4a\\x0a\\x11\\x12\\x11\n" in d,
      "routes 10.73.0.0/16 and 10.74.0.0/16 via the address of usb0")
check("IPv6" not in d and "station EC14" in d,
      "the drop-in of the node address of N5CALL (0xEC14)")
# an address that fartd stored after a conflict counts for the drop-in
write(os.path.join(root, "etc/fart/node-address"), "address=0x0123\ncallsign=N5CALL\n")
rc, o = inst(pay2, "--yes", "--no-reboot")
check(rc == 0 and "station 0123" in rd(DROPIN),
      "the stored node address in the drop-in: " + o)
check("address=0x0123" in rd("etc/fart/node-address"), "the upgrade keeps the address file")
# back to a fixed station number
time.sleep(1.1)
rc, o = inst(pay2, "--yes", "--no-reboot", "--address", "7")
ini = rd("etc/fart/fartd.ini")
check(rc == 0 and "address = 0x0007" in ini and "ipv4 = 10.73.0.7/24" in ini and
      "station 7." in rd(DROPIN), "a fixed station number again: " + o)
# A value of the GNSS time that linht-gnssd does not take is reported, the
# file stays as the user wrote it.
g = rd("etc/linht/gnssd.conf")
write(os.path.join(root, "etc/linht/gnssd.conf"), g.replace("system_clock = auto", "system_clock = sometimes"))
time.sleep(1.1)
rc, o = inst(pay2, "--yes", "--no-reboot")
check(rc == 0 and "system_clock = sometimes is not auto, off or always" in o,
      "a bad system_clock is reported: " + o)
check("system_clock = sometimes" in rd("etc/linht/gnssd.conf"), "gnssd.conf as the user wrote it")
rc, o = inst(pay2, "--uninstall")
check(rc == 0, "uninstall at the end: " + o)

# An image that ships linht-chargerd itself: its program, unit, D-Bus
# policy and configuration stay as the image made them, and our copy of an
# earlier install goes away so that the one of the image runs.
time.sleep(1.1)
rc, o = inst(pay2, "--yes", "--no-reboot")
check(rc == 0 and os.path.exists(os.path.join(root, "usr/local/bin/linht-chargerd")),
      "install with our linht-chargerd: " + o)
IMG_CONF = "i2c_dev = /dev/i2c-2\ncharge_voltage_v = 8.30\n"
write(os.path.join(root, "usr/lib/systemd/system/linht-chargerd.service"),
      "[Service]\nExecStart=/usr/bin/linht-chargerd\n")
write(os.path.join(root, "usr/bin/linht-chargerd"), "#!/bin/sh\necho image\n", 0o755)
write(os.path.join(root, "etc/linht/chargerd.conf"), IMG_CONF)
open(os.path.join(state, "known", "linht-chargerd.service"), "w").close()
open(os.path.join(state, "calls"), "w").close()
time.sleep(1.1)
rc, o = inst(pay2, "--yes", "--no-reboot")
check(rc == 0 and "linht-chargerd: the image has it, its version is used" in o,
      "image linht-chargerd: the installer says so: " + o)
check(not os.path.exists(os.path.join(root, "usr/local/bin/linht-chargerd")) and
      not os.path.exists(os.path.join(root, "etc/systemd/system/linht-chargerd.service")),
      "image linht-chargerd: our copy of the earlier install removed")
check(os.path.exists(os.path.join(root, "usr/local/bin/linht-gnssd")),
      "image linht-chargerd: our linht-gnssd stays")
calls = rd("../sctl/calls")
check("restart linht-chargerd.service" in calls, "the image's chargerd runs after it: %r" % calls)
check(rd("etc/linht/chargerd.conf") == IMG_CONF, "the configuration of the image kept")
check(en("linht-chargerd.service"), "the unit stays enabled")
# A second run changes nothing of it.
open(os.path.join(state, "calls"), "w").close()
time.sleep(1.1)
rc, o = inst(pay2, "--yes", "--no-reboot")
calls = rd("../sctl/calls")
check(rc == 0 and not re.search(r"(?m)^(enable|disable|start|stop|restart).*linht-chargerd", calls),
      "image linht-chargerd untouched: %r" % calls)
check(not os.path.exists(os.path.join(root, "etc/dbus-1/system.d/org.m17project.linht.Charger1.conf")) and
      os.path.exists(os.path.join(root, "etc/dbus-1/system.d/org.m17project.linht.Gnss1.conf")),
      "our D-Bus policy of the image's daemon removed, the one of gnssd kept")
# Uninstall and purge keep the daemon of the image and its configuration.
rc, o = inst(pay2, "--uninstall", "--purge")
check(rc == 0, "uninstall --purge with the image's chargerd: " + o)
calls = rd("../sctl/calls")
check("disable linht-chargerd.service" not in calls and "stop linht-chargerd.service" not in calls,
      "uninstall leaves the image's chargerd running: %r" % calls)
check(rd("etc/linht/chargerd.conf") == IMG_CONF and
      not os.path.exists(os.path.join(root, "etc/linht/gnssd.conf")),
      "purge removes only our configuration")
check(rd("usr/bin/linht-chargerd") == "#!/bin/sh\necho image\n" and
      not os.path.exists(os.path.join(root, "usr/local/bin/linht-gnssd")),
      "uninstall keeps the image's program, removes ours")

# An image that ships linht-gnssd itself: GNSS stays on with FART, so its
# gnssd.conf gets the empty settings through the merge, and the uninstall
# puts the value of the image back.
time.sleep(1.1)
rc, o = inst(pay2, "--yes", "--no-reboot", "--callsign", "N0TEST")
check(rc == 0, "install before the image's gnssd: " + o)
IMG_GNSS = "device = /dev/ttyLP2\nsettings = /usr/share/linht/settings.yaml\n"
write(os.path.join(root, "usr/lib/systemd/system/linht-gnssd.service"),
      "[Service]\nExecStart=/usr/bin/linht-gnssd\n")
write(os.path.join(root, "usr/bin/linht-gnssd"), "#!/bin/sh\n# /usr/share/linht/settings.yaml\n", 0o755)
write(os.path.join(root, "etc/linht/gnssd.conf"), IMG_GNSS)
open(os.path.join(state, "known", "linht-gnssd.service"), "w").close()
time.sleep(1.1)
rc, o = inst(pay2, "--yes", "--no-reboot", "--callsign", "N0TEST")
g = rd("etc/linht/gnssd.conf")
check(rc == 0 and "linht-gnssd: the image has it, its version is used" in o, "image linht-gnssd: " + o)
check(g == "device = /dev/ttyLP2\n# before fart-install-20261121-bbbbbb2: "
      "settings = /usr/share/linht/settings.yaml\nsettings =\n",
      "image gnssd.conf: settings empty, the value of the image kept in a comment: %r" % g)
time.sleep(1.1)
rc, o = inst(pay2, "--yes", "--no-reboot", "--callsign", "N0TEST")
check(rc == 0 and rd("etc/linht/gnssd.conf") == g, "image gnssd.conf: a second run changes nothing")
rc, o = inst(pay2, "--uninstall")
check(rc == 0 and rd("etc/linht/gnssd.conf") == IMG_GNSS,
      "uninstall: the gnssd.conf of the image as it was: %r" % rd("etc/linht/gnssd.conf"))
# The image's file without the key: added for a daemon that knows it,
# removed again by the uninstall.
write(os.path.join(root, "etc/linht/gnssd.conf"), "device = /dev/ttyLP2\n")
time.sleep(1.1)
rc, o = inst(pay2, "--yes", "--no-reboot", "--callsign", "N0TEST")
check(rc == 0 and re.search(r"(?m)^settings =$", rd("etc/linht/gnssd.conf")),
      "image gnssd.conf without the key: settings added: %r" % rd("etc/linht/gnssd.conf"))
rc, o = inst(pay2, "--uninstall")
check(rc == 0 and rd("etc/linht/gnssd.conf") == "device = /dev/ttyLP2\n",
      "uninstall: the added key removed: %r" % rd("etc/linht/gnssd.conf"))
# An older daemon of the image refuses a key that it does not know.
write(os.path.join(root, "usr/bin/linht-gnssd"), "#!/bin/sh\necho old\n", 0o755)
time.sleep(1.1)
rc, o = inst(pay2, "--yes", "--no-reboot", "--callsign", "N0TEST")
check(rc == 0 and rd("etc/linht/gnssd.conf") == "device = /dev/ttyLP2\n",
      "an older image gnssd: its gnssd.conf untouched: %r" % rd("etc/linht/gnssd.conf"))
rc, o = inst(pay2, "--uninstall")
check(rc == 0, "uninstall with the image's gnssd: " + o)
for f in ("usr/lib/systemd/system/linht-gnssd.service", "usr/bin/linht-gnssd",
          "etc/linht/gnssd.conf", "../sctl/state/known/linht-gnssd.service"):
    if os.path.exists(os.path.join(root, f)):
        os.remove(os.path.join(root, f))

# Upgrade from release v2026.11.24 (commit 38ac9c1). data/v2026.11.24 has
# the templates of that commit as they were on a unit, and the radio.ini
# that its SET screen wrote for profile 8 (a profile of the other sample
# rate). That fartd.ini and radio.ini have [radio] period_frames, a key
# that fartd removed later and refuses now: the upgrade comments it out.
OLD = os.path.join(HERE, "data", "v2026.11.24")
time.sleep(1.1)
rc, o = inst(pay1, "--yes", "--no-reboot", "--callsign", "n0test", "--address", "5")
check(rc == 0, "install before the v2026.11.24 files: " + o)
for f in os.listdir(OLD):
    with open(os.path.join(OLD, f)) as fh:
        text = fh.read()
    if f == "fartd.ini":
        # as its installer left it: the callsign and the station number,
        # and the include line of silent-hotspot.ini that its comment
        # asked for
        text = text.replace("callsign = N0CALL", "callsign = N0TEST")
        text += "include = /etc/fart/silent-hotspot.ini\n"
    write(os.path.join(root, "etc/fart", f), text)
time.sleep(1.1)
rc, o = inst(pay2, "--yes", "--no-reboot")
check(rc == 0, "upgrade from v2026.11.24: " + o)
# The silent hotspot is a role of SET now: its files are gone, its include
# line is commented out, and role.ini follows radio.ini.
ini = rd("etc/fart/fartd.ini")
check(not os.path.exists(os.path.join(root, "etc/fart/silent-hotspot.ini")) and
      not os.path.exists(os.path.join(root, "etc/fart/silent-client.ini")) and
      os.path.exists(os.path.join(root, "etc/fart/role-hotspot.ini")),
      "silent-*.ini removed, role-*.ini there")
check(re.search(r"(?m)^# removed by fart-install-20261121-bbbbbb2, choose the role in SET, "
                r"Role: include = /etc/fart/silent-hotspot.ini$", ini) is not None and
      not re.search(r"(?m)^include = /etc/fart/silent", ini),
      "the include of silent-hotspot.ini commented out")
check(ini.rstrip().endswith("include = -/etc/fart/role.ini") and
      ini.index("include = -/etc/fart/radio.ini") < ini.index("include = -/etc/fart/role.ini"),
      "role.ini included after radio.ini")
check("fartd.ini: include of silent-*.ini commented out" in o and
      "silent-hotspot.ini: removed" in o, "the upgrade says so: " + o)
for f in ("fartd.ini", "radio.ini"):
    check("%s: radio.period_frames = %s: commented out, not a key of this version"
          % (f, "32" if f == "fartd.ini" else "64") in o, "%s: period_frames commented out: %s" % (f, o))
    check(re.search(r"(?m)^# \[radio\] period_frames is not a key since "
                    r"fart-install-20261121-bbbbbb2, so the line is commented out:\n"
                    r"# period_frames = ", rd("etc/fart/" + f)), f + ": the note above the line")
check("keys:       commented out, this version does not have them:\n"
      "    fartd.ini: radio.period_frames = 32: commented out" in o, "the summary lists the keys: " + o)
check("center_hz = 437000000" in rd("etc/fart/radio.ini") and
      "profile = 8" in rd("etc/fart/radio.ini"), "radio.ini: the settings of SET kept")
up = tempfile.mkdtemp(prefix="fart-upgrade-test-")
FARTD = os.environ.get("FARTD")
if FARTD:
    # fartd of this build accepts every file of fartd, fartd.ini with the
    # radio.ini of the unit (its include line names /etc/fart)
    for f in sorted(os.listdir(os.path.join(root, "etc/fart"))):
        if not f.endswith(".ini") or f == "radio.ini":
            continue
        t = os.path.join(up, f)
        write(t, rd("etc/fart/" + f).replace(
            "include = -/etc/fart/radio.ini", "include = " + os.path.join(root, "etc/fart/radio.ini")))
        # (role-client.ini and role-hotspot.ini have no callsign of their own)
        p = subprocess.run([FARTD, "--check-config", "-c", t, "--callsign", "N0TEST"],
                           capture_output=True, text=True)
        check(p.returncode == 0, "fartd accepts %s after the upgrade: %s" % (f, p.stderr))
    # fartd.ini with role.ini of each role, as the field UI writes it
    for role, body in (("peer", ""),
                       ("client", "include = %s\n[client]\nnetwork = any\n"
                        % os.path.join(root, "etc/fart/role-client.ini")),
                       ("hotspot", "include = %s\n[hotspot]\nnetwork_name = N0TEST\nopen = no\n"
                        "beacon_mode = silent\n[uplink]\ninterface = usb0\nipv4 = routed\n"
                        % os.path.join(root, "etc/fart/role-hotspot.ini"))):
        write(os.path.join(up, "role.ini"), "[station]\nrole = %s\n%s" % (role, body))
        write(os.path.join(up, "fartd-role.ini"), rd("etc/fart/fartd.ini").replace(
            "include = -/etc/fart/radio.ini", "include = " + os.path.join(root, "etc/fart/radio.ini"))
            .replace("include = -/etc/fart/role.ini", "include = " + os.path.join(up, "role.ini")))
        p = subprocess.run([FARTD, "--check-config", "-c", os.path.join(up, "fartd-role.ini")],
                           capture_output=True, text=True)
        check(p.returncode == 0, "fartd accepts fartd.ini with role.ini of the role %s: %s"
              % (role, p.stderr))
    # and refuses the files of v2026.11.24, which is why the rule is there
    p = subprocess.run([FARTD, "--check-config", "-c", os.path.join(OLD, "radio.ini")],
                       capture_output=True, text=True)
    check(p.returncode == 2 and "unknown key 'period_frames'" in p.stderr,
          "fartd refuses the radio.ini of v2026.11.24: %r" % p.stderr)
else:
    print("test_package: FARTD not set, the merged files are not checked with fartd")
# The field test, the link mode and the PA test read their files.
p = subprocess.run([sys.executable, os.path.join(LINHT, "field-test/field-test.py"), "--conf",
                    os.path.join(root, "etc/fart/field-test.conf"), "plan", "--schedule", "all"],
                   capture_output=True, text=True)
check(p.returncode == 0, "the field test plans with field-test.conf after the upgrade: " + p.stderr)
loader = importlib.machinery.SourceFileLoader("fl", os.path.join(LINHT, "link/fart-link.py"))
fl = importlib.util.module_from_spec(importlib.util.spec_from_loader("fl", loader))
loader.exec_module(fl)
# (without new_link_key, the made-up key of the template of pay2)
write(os.path.join(up, "link.conf"), "".join(
    l for l in rd("etc/fart/link.conf").splitlines(True) if not l.startswith("new_link_key")))
try:
    fl.read_conf(os.path.join(up, "link.conf"))
except fl.LinkError as e:
    check(False, "fart-link reads link.conf after the upgrade: %s" % e)
PA_TEST = os.environ.get("FART_PA_TEST")
if PA_TEST:
    p = subprocess.run([PA_TEST, "--config", os.path.join(root, "etc/fart/pa-test.conf"),
                        "--print-schedule"], capture_output=True, text=True)
    check(p.returncode == 0, "fart-pa-test reads pa-test.conf after the upgrade: " + p.stderr)
shutil.rmtree(up)

# Image v0.2.0: linht-chargerd (enabled) and linht-gnssd (disabled) with
# their programs in /usr/bin, their units in /lib/systemd/system and their
# configuration in /etc/linht, its own rtc1-hctosys.service, enabled into
# sysinit.target, and its own setting of the SoC watchdog.
IMG_RTC = ("[Unit]\nDefaultDependencies=no\nConditionPathExists=/dev/rtc1\n[Service]\n"
           "Type=oneshot\nRemainAfterExit=yes\n"
           "ExecStart=-/sbin/hwclock --hctosys --utc --noadjfile --rtc=/dev/rtc1\n"
           "[Install]\nWantedBy=sysinit.target\n")
root = os.path.join(base, "root-v020")
state = os.path.join(base, "sctl-v020")
for s in ("enabled", "active", "known"):
    os.makedirs(os.path.join(state, s))
for u in ("linht-gui-test.service", "linht-zmq-proxy.service", "linht-first-boot.service",
          "linht-chargerd.service", "linht-gnssd.service", "rtc1-hctosys.service"):
    open(os.path.join(state, "known", u), "w").close()
for u in ("linht-gui-test.service", "linht-zmq-proxy.service", "linht-chargerd.service",
          "rtc1-hctosys.service"):
    open(os.path.join(state, "enabled", u), "w").close()
    open(os.path.join(state, "active", u), "w").close()
write(os.path.join(root, "etc/hostname"), "linht\n")
write(os.path.join(root, "etc/systemd/network/20-usb0.network"), USBNET)
write(os.path.join(root, "sys/devices/soc0/serial_number"), "0123456789abcdef\n")
for dm in ("linht-chargerd", "linht-gnssd"):
    write(os.path.join(root, "usr/bin", dm), "#!/bin/sh\necho image\n", 0o755)
    write(os.path.join(root, "lib/systemd/system/%s.service" % dm),
          "[Service]\nExecStart=/usr/bin/%s\n" % dm)
write(os.path.join(root, "etc/linht/chargerd.conf"), IMG_CONF)
write(os.path.join(root, "etc/linht/gnssd.conf"), "device = /dev/ttyLP2\n")
write(os.path.join(root, "lib/systemd/system/rtc1-hctosys.service"), IMG_RTC)
write(os.path.join(root, "lib/systemd/system.conf.d/10-linht-watchdog.conf"),
      "[Manager]\nRuntimeWatchdogSec=30s\n")
WATCHDOG = "etc/systemd/system.conf.d/10-watchdog.conf"
open(os.path.join(state, "calls"), "w").close()
time.sleep(1.1)
rc, o = inst(pay2, "--yes", "--no-reboot", "--callsign", "n0test", "--address", "5")
check(rc == 0, "install on image v0.2.0: " + o)
for dm in ("linht-chargerd", "linht-gnssd"):
    check("%s: the image has it, its version is used" % dm in o and
          not os.path.exists(os.path.join(root, "usr/local/bin", dm)) and
          not os.path.exists(os.path.join(root, "etc/systemd/system/%s.service" % dm)),
          "v0.2.0: the %s of the image is used: %s" % (dm, o))
# The GNSS time and the RTC need linht-gnssd also in link mode and with
# the stock GUI: enabled and started, its stock state recorded.
check(en("linht-gnssd.service") and act("linht-gnssd.service") and
      "enable linht-gnssd.service" in o, "v0.2.0: linht-gnssd enabled and started: " + o)
st = rd("var/backups/fart/stock-state").splitlines()
check("linht-gnssd.service disabled" in st and "linht-chargerd.service enabled" in st,
      "v0.2.0: the stock state of the daemons recorded: %r" % st)
check("linht-gnssd.service" in rd("etc/systemd/system/fart-link.target"),
      "v0.2.0: link mode wants linht-gnssd")
# rtc1-hctosys.service of the image: no unit of ours, the drop-in makes the
# mark for the field UI only when rtc1 can be read.
dropin = rd(RTC_DROPIN) if os.path.exists(os.path.join(root, RTC_DROPIN)) else ""
check(not os.path.exists(os.path.join(root, RTC_UNIT)) and
      "\nExecStartPost=-/bin/sh -c 'hwclock --show --utc --noadjfile --rtc=/dev/rtc1 "
      ">/dev/null 2>&1 && touch /run/rtc1-hctosys'\n" in dropin and
      "\nExecStart" not in dropin.replace("\nExecStartPost", "") and
      "rtc1-hctosys.service: the image has it" in o,
      "v0.2.0: a drop-in for the rtc1-hctosys of the image: %r %s" % (dropin, o))
check(en("rtc1-hctosys.service") and "enable rtc1-hctosys.service" not in o,
      "v0.2.0: the rtc1-hctosys of the image stays as it is")
check(not os.path.exists(os.path.join(root, WATCHDOG)) and
      "SoC watchdog: the image sets it (/lib/systemd/system.conf.d/10-linht-watchdog.conf)" in o
      and "active after a reboot" not in o, "v0.2.0: the watchdog setting of the image: " + o)
# An earlier install put our unit over the one of the image and our
# watchdog setting next to the one of the image: the upgrade removes both.
write(os.path.join(root, RTC_UNIT), "[Service]\nExecStart=/usr/sbin/hwclock\n")
write(os.path.join(root, WATCHDOG), "[Manager]\nRuntimeWatchdogSec=30s\n")
q = rd("etc/systemd/system/fart-link-quiet.service")
check("ExecStart=linht-chargerd quiet 0" in q and "ConditionPathExists=|/usr/bin/linht-chargerd" in q,
      "v0.2.0: the quiet lease of link mode with the chargerd of the image: %r" % q)
# An upgrade keeps the recorded stock state of the image.
time.sleep(1.1)
rc, o = inst(pay2, "--yes", "--no-reboot")
check(rc == 0 and rd("var/backups/fart/stock-state").count("linht-gnssd.service") == 1 and
      "linht-gnssd.service disabled" in rd("var/backups/fart/stock-state"),
      "v0.2.0: the upgrade keeps the stock state of linht-gnssd: " + o)
check(not os.path.exists(os.path.join(root, RTC_UNIT)) and os.path.exists(os.path.join(root, RTC_DROPIN)),
      "v0.2.0: our rtc1-hctosys unit of an earlier install removed, the drop-in stays")
check(not os.path.exists(os.path.join(root, WATCHDOG)),
      "v0.2.0: our watchdog setting of an earlier install removed")
open(os.path.join(state, "calls"), "w").close()
rc, o = inst(pay2, "--uninstall")
check(rc == 0, "uninstall on image v0.2.0: " + o)
calls = rd("../sctl-v020/calls")
check(not en("linht-gnssd.service") and not act("linht-gnssd.service"),
      "v0.2.0 uninstall: linht-gnssd disabled and stopped again: %r" % calls)
check(en("linht-chargerd.service") and act("linht-chargerd.service") and
      not re.search(r"(?m)^(enable|disable|start|stop|restart).*linht-chargerd", calls),
      "v0.2.0 uninstall: the chargerd of the image runs: %r" % calls)
# The rtc1-hctosys.service of the image keeps its link in sysinit.target.wants.
check(en("rtc1-hctosys.service") and "disable rtc1-hctosys.service" not in calls and
      rd("lib/systemd/system/rtc1-hctosys.service") == IMG_RTC,
      "v0.2.0 uninstall: the rtc1-hctosys of the image stays enabled: %r" % calls)
check(not os.path.exists(os.path.dirname(os.path.join(root, RTC_DROPIN))),
      "v0.2.0 uninstall: the drop-in of rtc1-hctosys removed")

# A module for another kernel: left out with a warning, the rest installed.
root = os.path.join(base, "root-kmod")
state = os.path.join(base, "sctl-kmod")
for s in ("enabled", "active", "known"):
    os.makedirs(os.path.join(state, s))
for u in ("linht-gui-test.service", "linht-zmq-proxy.service", "linht-first-boot.service"):
    open(os.path.join(state, "known", u), "w").close()
write(os.path.join(root, "etc/hostname"), "linht\n")
write(os.path.join(root, "etc/systemd/network/20-usb0.network"), USBNET)
write(os.path.join(root, "sys/devices/soc0/serial_number"), "0123456789abcdef\n")
rc, o = inst(pay1, "--yes", "--callsign", "n0test", krel="6.6.52-other")
check(rc == 0, "install with a module for another kernel: " + o)
check("warning: the module linht-m33.ko of this package is built for the kernel '%s', "
      "but this unit runs '6.6.52-other', so it is not installed" % KREL in o and
      "make -C platform/linht/m33/kmod" in o, "warning with the rebuild hint: " + o)
check(not os.path.exists(os.path.join(root, "opt/fart/lib/modules/linht-m33.ko")),
      "the module for another kernel is left out")
check(os.access(os.path.join(root, "opt/fart/bin/fartd"), os.X_OK) and
      rd("lib/firmware/fart-m33.elf").startswith("ELF ") and
      "callsign = N0TEST" in rd("etc/fart/fartd.ini"),
      "the rest is installed without the module")

# --- notices (scripts/package-notices.sh) -------------------------------------

# Every pinned source of both installers has a notice in its build.sh, and
# so do the parts that the build scripts fetch themselves.
RPI_PKG = os.path.join(TOP, "platform/rpi-sx1255/package")
linht_notices = notices_of(os.path.join(PKG, "build.sh"))
want = (pinned(os.path.join(PKG, "sources.conf")) | m33_parts() |
        {"mandoc", "monocypher", "newlib-nano"})
check(want <= linht_notices, "LinHT build.sh: no notice of %s" % sorted(want - linht_notices))
rpi_notices = notices_of(os.path.join(RPI_PKG, "build.sh"))
want = pinned(os.path.join(RPI_PKG, "sources.conf")) | {"monocypher"}
check(want <= rpi_notices, "Raspberry Pi build.sh: no notice of %s" % sorted(want - rpi_notices))
check(m33_parts() == {"mcux-sdk", "rpmsg-lite", "CMSIS_5", "ethos-u-core-driver"},
      "fetch-sdk.sh parts: %s" % sorted(m33_parts()))


def notices_sh(script):
    """Run script after sourcing package-notices.sh, with doc in base."""
    doc = os.path.join(base, "notices-doc")
    shutil.rmtree(doc, ignore_errors=True)
    os.makedirs(doc)
    p = subprocess.run(["sh", "-c", 'set -eu; die() { echo "die: $*" >&2; exit 1; }; '
                        'doc=$1; . scripts/package-notices.sh; ' + script, "sh", doc],
                       cwd=TOP, capture_output=True, text=True)
    return p, doc


lic = os.path.join(base, "LICENSE")
write(lic, "licence text\n")
srcdir = os.path.join(base, "nsrc")
write(os.path.join(srcdir, "a.c"), "/*\n * Copyright 2016-2023 NXP\n * All rights reserved.\n */\n")
write(os.path.join(srcdir, "sub/b.h"), "// Copyright (c) 2015, Freescale Semiconductor, Inc.\n"
      "/* Copyright 2016-2023 NXP */\n")
url = "https://example.org/" + "x" * 80 + ".tar.xz"
p, doc = notices_sh('notices_begin 1.0-abc 0123abc; '
                    'notices_copyrights "%s/COPYRIGHT" "%s"; '
                    'notice part 2.1 MIT "bin/a, bin/b" "%s, sha256 00" "%s" "%s/COPYRIGHT"; '
                    'notice_text "A note."'
                    % (base, srcdir, url, lic, base))
check(p.returncode == 0, "package-notices.sh: " + p.stderr)
if p.returncode == 0:
    with open(os.path.join(doc, "THIRD-PARTY")) as f:
        tp = f.read()
    check(tp.startswith("Third-party parts of FART 1.0-abc\n") and
          "commit 0123abc of https://github.com/" in tp, "THIRD-PARTY head: %r" % tp[:300])
    check("\npart 2.1\n  Licence: MIT\n  In: bin/a, bin/b\n" in tp, "THIRD-PARTY entry: %r" % tp)
    check("      %s,\n" % url in tp, "a long URL stays whole on its own line: %r" % tp)
    check(third_party(tp) == {"part": ["licences/part-LICENSE", "licences/part-COPYRIGHT"]},
          "THIRD-PARTY texts: %r" % third_party(tp))
    check(tp.endswith("\n\n  A note.\n"), "notice_text: %r" % tp[-40:])
    check(all(len(l) <= 72 + 2 or "://" in l for l in tp.splitlines()),
          "THIRD-PARTY lines of at most 74 columns")
    with open(os.path.join(doc, "licences/part-COPYRIGHT")) as f:
        check(f.read() == "Copyright (c) 2015, Freescale Semiconductor, Inc.\n"
              "Copyright 2016-2023 NXP\n", "notices_copyrights: one of each line, no comment marks")
    check(os.path.isfile(os.path.join(doc, "licences/GPL-3.0-or-later.txt")),
          "notices_begin copies the licence of FART from LICENSES/")
    check_notices(doc, {"part"})
p, doc = notices_sh('notices_begin 1 2; notice part 1 MIT x y "%s/no-such-file"' % base)
check(p.returncode != 0 and "die: notices: part: no file" in p.stderr,
      "a missing licence text stops the build: %r" % p.stderr)

shutil.rmtree(base) if not os.environ.get("KEEP") else print(base)
if fails:
    print("%d failure(s)" % fails)
    sys.exit(1)
print("test_package: all passed")
