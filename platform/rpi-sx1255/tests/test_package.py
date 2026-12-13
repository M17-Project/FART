#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check an installer of make package-rpi (platform/rpi-sx1255/package):
the version in its name and in the payload, the checksums of the payload,
the programs (aarch64 ELF), the ALSA period of the Pi in fartd, the
overlay of the HAT (a device tree blob with the overlay symbols), the web
UI with its font, the templates and the units, and THIRD-PARTY with the
licence texts it names. Python 3 standard library
only, no Pi needed.

    test_package.py build/package-rpi/fart-rpi-sx1255-VERSION-aarch64.run
"""
import hashlib
import io
import os
import re
import struct
import subprocess
import sys
import tarfile
import tempfile

fails = 0


def check(c, what):
    global fails
    if not c:
        fails += 1
        print("FAIL:", what)


def elf_needed(b):
    """The DT_NEEDED entries of a 64 bit little endian ELF file."""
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


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    path = sys.argv[1]
    m = re.fullmatch(r"fart-rpi-sx1255-(.+)-aarch64\.run", os.path.basename(path))
    check(m is not None, "name of the installer: %s" % path)
    data = open(path, "rb").read()
    head, sep, _ = data.partition(b"__FART_PAYLOAD_FOLLOWS__\n")
    check(sep, "payload marker")
    text = head.decode()
    skip = int(re.search(r"^SKIP=(\d+)$", text, re.M).group(1))
    want = re.search(r"^SHA256=([0-9a-f]{64})$", text, re.M).group(1)
    payload = b"\n".join(data.split(b"\n")[skip - 1:])
    check(hashlib.sha256(payload).hexdigest() == want, "checksum of the payload")
    tar = tarfile.open(fileobj=io.BytesIO(payload))
    files = {t.name.lstrip("./"): t for t in tar.getmembers() if t.isfile()}
    rd = lambda n: tar.extractfile(files[n]).read()

    ver = dict(l.split("=", 1) for l in rd("VERSION").decode().split())
    check(m and ver.get("version") == m.group(1), "version %r in VERSION" % ver.get("version"))
    check(ver.get("board") == "rpi-sx1255", "board in VERSION")
    for line in rd("MANIFEST").decode().splitlines():
        s, n = line.split("  ", 1)
        n = n.lstrip("./")
        check(n in files and hashlib.sha256(rd(n)).hexdigest() == s, "MANIFEST: %s" % n)

    for p in ("fartd", "fartctl", "fart-rpi-ctl", "fart-keygen", "fart-iq-decode",
              "fart-alsa-tat", "fart-phytest"):
        n = "opt/fart/bin/" + p
        b = rd(n) if n in files else b""
        # ELF, 64 bit, little endian, e_machine 183 (AArch64)
        check(b[:5] == b"\x7fELF\x02" and b[18:20] == b"\xb7\x00", "%s: aarch64 program" % n)
        check(files.get(n) is not None and files[n].mode & 0o111, "%s: executable" % n)
    # fart-rpi-ctl takes libgpiod3 of Raspberry Pi OS, which install.sh installs
    ctl = rd("opt/fart/bin/fart-rpi-ctl") if "opt/fart/bin/fart-rpi-ctl" in files else b""
    check("libgpiod.so.3" in elf_needed(ctl), "fart-rpi-ctl needs libgpiod.so.3: %s" % elf_needed(ctl))
    check(re.search(rb"need=\"\$need libgpiod3\"", rd("installer/install.sh")),
          "install.sh installs libgpiod3")
    check(not any("libgpiod" in n for n in files), "no libgpiod in the payload")
    fartd = rd("opt/fart/bin/fartd")
    check(b"alsa backend: period 512 us" in fartd, "fartd: ALSA period of rpi.cmake")
    check(m and m.group(1).encode() in fartd, "fartd: version of the package")
    for p in ("fart-uplink", "fart-web"):
        check("opt/fart/bin/" + p in files, "script %s" % p)

    dtbo = rd("opt/fart/share/overlay/sx1255-hat.dtbo")
    check(dtbo[:4] == b"\xd0\x0d\xfe\xed", "overlay: device tree blob")
    n = "opt/fart/share/overlay/GPL-2.0-only.txt"
    check(n in files and b"GNU GENERAL PUBLIC LICENSE" in rd(n), "overlay: its GPL-2.0 text")
    check(b"__fixups__" in dtbo and b"SX1255" in dtbo, "overlay: overlay of the HAT")

    for n in ("opt/fart/share/web/index.html", "opt/fart/share/web/LinHTField6x12.ttf",
              "opt/fart/share/web/font6x12-OFL.txt", "templates/fart/fartd.ini",
              "templates/fart/role-hotspot.ini", "templates/fart/role-client.ini",
              "systemd/fartd.service", "systemd/fart-web.service", "installer/install.sh",
              "installer/conf-merge.py", "installer/fartd.keys",
              "opt/fart/share/man/man5/fartd.ini.5", "opt/fart/share/doc/SOURCES"):
        check(n in files, "file %s" % n)
    # THIRD-PARTY (scripts/package-notices.sh) names each part of other
    # authors, and the licence texts it names are in the payload.
    doc = "opt/fart/share/doc/"
    tp = rd(doc + "THIRD-PARTY").decode() if doc + "THIRD-PARTY" in files else ""
    for name in ("libsx1255", "monocypher", "sx1255-hat-overlay", "Terminus-Font"):
        check(re.search(r"^%s " % re.escape(name), tp, re.M), "THIRD-PARTY: entry %s" % name)
    for t in re.findall(r"licences/[\w.+-]*\w", tp):
        check(doc + t in files, "THIRD-PARTY: %s in the payload" % t)
    check(doc + "licences/GPL-3.0-or-later.txt" in files, "the licence of FART")
    ini = rd("templates/fart/fartd.ini").decode()
    check(re.search(r"^backend = alsa", ini, re.M), "fartd.ini: backend alsa")
    check(re.search(r"^pa_allow = no", ini, re.M), "fartd.ini: no PA")
    check(re.search(r"^tx_enable = no", ini, re.M), "fartd.ini: transmitter off at the start")
    # The configuration merge of install.sh on a kept fartd.ini: a key that
    # fartd does not know (here tx_dc_selfcal) is commented out, the keys
    # of the template stay.
    if "installer/conf-merge.py" in files and "installer/fartd.keys" in files:
        with tempfile.TemporaryDirectory() as d:
            for n in ("installer/conf-merge.py", "installer/fartd.keys"):
                with open(os.path.join(d, os.path.basename(n)), "wb") as f:
                    f.write(rd(n))
            old = os.path.join(d, "fartd.ini")
            with open(old, "w") as f:
                f.write(ini.replace("[radio]\n", "[radio]\ntx_dc_selfcal = level\n", 1))
            p = subprocess.run([sys.executable, "-I", os.path.join(d, "conf-merge.py"),
                                "--keys-from", os.path.join(d, "fartd.keys"), old],
                               capture_output=True, text=True)
            merged = open(old).read()
            check(p.returncode == 0 and not re.search(r"^tx_dc_selfcal", merged, re.M) and
                  re.search(r"^#.*tx_dc_selfcal = level", merged, re.M),
                  "install.sh: a removed key is commented out (%s)" % p.stderr.strip())
            note = re.compile(r"^# \[radio\] tx_dc_selfcal is not a key .*\n# tx_dc_selfcal = level\n",
                              re.M)
            check(note.sub("", merged, count=1) == ini, "install.sh: the keys of the template stay")
    check(re.search(rb"--keys-from", rd("installer/install.sh")),
          "install.sh comments out the keys that fartd no longer knows")
    if fails:
        sys.exit("test_package: %d failed" % fails)
    print("test_package: all passed")


if __name__ == "__main__":
    main()
