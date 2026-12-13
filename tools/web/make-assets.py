#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
Make the pictures of the web UI in tools/web/static/ from the brand
sources, as "make brand-images" does for the README:

    uv run --with matplotlib python3 tools/web/make-assets.py

- brand/fart-logo.svg, brand/fart-logo-dark.svg: copies of the logo
  (docs/images/), for light and dark backgrounds
- favicon.svg: the T of the wordmark (the centre-fed dipole) with its
  waves, cut from the logo, on a white tile
- nibble/*.svg: Mr. Nibble in a few poses, drawn by
  docs/style/packet/packet.py, each in a light version and a dark one with
  the white halo of the brand guide

The output is reproducible: the date and the program name that
matplotlib writes into an SVG are removed. Run it from any directory,
with Python 3 and matplotlib for Mr. Nibble (uv provides it).
The pictures are under CC-BY-4.0, like docs/brand.
"""
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.normpath(os.path.join(HERE, "..", ".."))
STATIC = os.path.join(HERE, "static")
SPDX = "<!-- SPDX-License-Identifier: CC-BY-4.0 -->\n"

# Name, pose and options of packet.py for each picture. The speech
# bubbles are dry remarks, so the page needs none of their text (brand
# guide, Mr. Nibble).
NIBBLES = [
    ("hello", ["--pose", "wave", "--say", "Hello."]),
    ("search", ["--pose", "crouch", "--prop", "magnifier", "--say", "Quiet band."]),
    ("wait", ["--pose", "sit-tired", "--facing", "left", "--say", "Nobody home."]),
    ("broken", ["--pose", "crc-error"]),
]


def clean_svg(text):
    """Without the XML declaration, the DOCTYPE and the metadata, with
    the licence line first."""
    text = re.sub(r"<\?xml[^>]*\?>\s*", "", text)
    text = re.sub(r"<!DOCTYPE[^>]*>\s*", "", text, flags=re.S)
    text = re.sub(r"\s*<metadata>.*?</metadata>", "", text, flags=re.S)
    return SPDX + text.lstrip()


def logos():
    os.makedirs(os.path.join(STATIC, "brand"), exist_ok=True)
    for n in ("fart-logo.svg", "fart-logo-dark.svg"):
        with open(os.path.join(REPO, "docs", "images", n), encoding="utf-8") as f:
            t = clean_svg(f.read())
        with open(os.path.join(STATIC, "brand", n), "w", encoding="utf-8") as f:
            f.write(t)
        print("brand/" + n)


def favicon():
    """The T with its waves: the logo is 186.2 x 66.4, the T starts at
    x = 117.6 and the outer wave ends at about x = 185."""
    with open(os.path.join(REPO, "docs", "images", "fart-logo.svg"), encoding="utf-8") as f:
        t = clean_svg(f.read())
    x0, y0, s = 112.0, 1.0, 76.0
    t = re.sub(r'width="[^"]*" height="[^"]*" viewBox="[^"]*"',
               'width="%g" height="%g" viewBox="%g %g %g %g"' % (s, s, x0, y0 - 5, s, s), t, count=1)
    tile = ('<rect x="%g" y="%g" width="%g" height="%g" rx="10" fill="#ffffff"/>\n' %
            (x0, y0 - 5, s, s))
    t = re.sub(r"(</defs>\n)", r"\1" + tile, t, count=1)
    with open(os.path.join(STATIC, "favicon.svg"), "w", encoding="utf-8") as f:
        f.write(t)
    print("favicon.svg")


def nibbles():
    out = os.path.join(STATIC, "nibble")
    os.makedirs(out, exist_ok=True)
    packet = os.path.join(REPO, "docs", "style", "packet", "packet.py")
    with tempfile.TemporaryDirectory() as tmp:
        # a fixed salt for the clip-path ids, which are random otherwise
        with open(os.path.join(tmp, "matplotlibrc"), "w") as f:
            f.write("svg.hashsalt: fart-web\n")
        env = dict(os.environ, MPLCONFIGDIR=tmp)
        for name, opts in NIBBLES:
            for theme, extra in (("light", []), ("dark", ["--halo", "0.6"])):
                svg = os.path.join(tmp, "%s-%s.svg" % (name, theme))
                subprocess.run([sys.executable, packet] + opts + extra + ["-o", svg],
                               check=True, stdout=subprocess.DEVNULL, env=env)
                with open(svg, encoding="utf-8") as f:
                    t = clean_svg(f.read())
                with open(os.path.join(out, os.path.basename(svg)), "w", encoding="utf-8") as f:
                    f.write(t)
                print("nibble/" + os.path.basename(svg))


def main():
    logos()
    favicon()
    nibbles()


if __name__ == "__main__":
    main()
