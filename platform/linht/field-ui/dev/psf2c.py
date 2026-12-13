#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
Convert the printable ASCII glyphs (32 to 126) of a PSF console font into
the C header of the bitmap font of the field UI (font6x12.h). The build
runs it on assets/Lat15-Terminus12x6.psf.gz (the PSF console font of
console-setup) and puts the header in the build directory:

    psf2c.py assets/Lat15-Terminus12x6.psf.gz -o BUILD/gen/font6x12.h

Without -o the header goes to the standard output.

The 6x12 font of the UI is derived from Terminus Font 12x6 (SIL Open Font
License 1.1, assets/font6x12-OFL.txt). The glyphs are taken as they are.
"""
import gzip
import os
import sys


def read_psf(path):
    data = gzip.open(path).read() if path.endswith(".gz") else open(path, "rb").read()
    if data[:2] == b"\x36\x04":                  # PSF1
        mode, h = data[2], data[3]
        n = 512 if mode & 1 else 256
        w, size, off = 8, h, 4
        glyphs = [data[off + i * size:off + (i + 1) * size] for i in range(n)]
        uni = {}
        if mode & 2:
            p = off + n * size
            for i in range(n):
                while True:
                    c = int.from_bytes(data[p:p + 2], "little")
                    p += 2
                    if c == 0xFFFF:
                        break
                    if c != 0xFFFE:
                        uni.setdefault(c, i)
        return w, h, glyphs, uni
    if data[:4] != b"\x72\xb5\x4a\x86":
        sys.exit("not a PSF font")
    hdr = [int.from_bytes(data[i:i + 4], "little") for i in range(0, 32, 4)]
    _, _, hsize, flags, n, size, h, w = hdr
    glyphs = [data[hsize + i * size:hsize + (i + 1) * size] for i in range(n)]
    uni = {}
    if flags & 1:
        p = hsize + n * size
        i = 0
        while i < n and p < len(data):
            # UTF-8 sequences separated by 0xFE, the entry ends with 0xFF
            e = data.index(b"\xff", p)
            for part in data[p:e].split(b"\xfe")[:1]:
                for ch in part.decode("utf-8", "replace"):
                    uni.setdefault(ord(ch), i)
            p = e + 1
            i += 1
    return w, h, glyphs, uni


def main():
    args = sys.argv[1:]
    out = None
    if len(args) == 3 and args[1] == "-o":
        out = args[2]
    elif len(args) != 1:
        sys.exit("usage: psf2c.py FONT.psf[.gz] [-o OUT.h]")
    w, h, glyphs, uni = read_psf(args[0])
    if w > 8:
        sys.exit("only fonts up to 8 pixels wide")
    if out:
        # write to a temporary file first: a failed run leaves no half header
        sys.stdout = open(out + ".tmp", "w")
    print("/* SPDX-License-Identifier: OFL-1.1 */")
    print("/*")
    print(" * Bitmap font of the field UI: %d x %d pixels, ASCII 32 to 126." % (w, h))
    print(" * Derived from Terminus Font 12x6, Copyright (c) 2010 Dimitar Toshkov")
    print(" * Zhekov, SIL Open Font License 1.1 (assets/font6x12-OFL.txt).")
    print(" * Made by dev/psf2c.py; do not edit. One byte per row, the left")
    print(" * pixel is bit 7.")
    print(" */")
    print("#ifndef FU_FONT6X12_H")
    print("#define FU_FONT6X12_H")
    print("#define FU_FONT_W %d" % w)
    print("#define FU_FONT_H %d" % h)
    print("#define FU_FONT_FIRST 32")
    print("#define FU_FONT_COUNT 95")
    print("static const unsigned char fu_font6x12[FU_FONT_COUNT][FU_FONT_H] = {")
    for c in range(32, 127):
        g = glyphs[uni.get(c, c)]
        rows = ", ".join("0x%02x" % b for b in g[:h])
        print("    { %s }, /* %r */" % (rows, chr(c)) if chr(c) not in "\\*/" else
              "    { %s }, /* 0x%02x */" % (rows, c))
    print("};")
    print("#endif")
    if out:
        sys.stdout.close()
        os.replace(out + ".tmp", out)


if __name__ == "__main__":
    main()
