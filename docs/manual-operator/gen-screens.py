#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
Draw the screens of the LinHT field UI for the operator's manual.

platform/linht/field-ui/dev/screens.sh records each screen with
fart-field-ui-rec, the field UI built against a raylib header that keeps
what the UI draws instead of drawing it. A screen is a JSON file with the
rectangles, outlines, lines and texts of one frame in pixels of the
160 x 128 display (dev/rec/rec.c has the format). A bitmap (the waterfall)
becomes filled rectangles, one for each run of equal pixels that the rows
below continue, so no pixel is interpolated. This script turns each
one into a TikZ picture, NAME.tex, that \\screen{NAME}{caption} of the
manual inputs. The texts are set in the 6 x 12 font of the UI
(LinHTField6x12.ttf in docs/style/fonts/linht, made from the same Terminus
font), so the picture has the pixels of the display at any size. The
manual sets the size of one pixel (\\lcdpx) and the font (\\lcdface).

    gen-screens.py JSON_DIR OUT_DIR

It fails when a screen that the chapters show was not recorded, when the
recording has a screen that no chapter shows, and when a screen shows
"NO FARTD", which means that the fake fartd of the recording did not answer.
"""
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
CHAPTERS = os.path.join(HERE, "chapters")
FONT_H = 12          # one character cell is 6 x 12 pixels
FONT_W = 6
BASELINE = 10        # pixels from the top of the cell to the baseline
# characters that TeX treats as markup, so they are set by their character code
SPECIAL = set("\\{}$&#^_%~")


def used_screens():
    names = set()
    for f in sorted(os.listdir(CHAPTERS)):
        if f.endswith(".tex"):
            with open(os.path.join(CHAPTERS, f), encoding="utf-8") as fh:
                names.update(re.findall(r"\\screen\{([^}]+)\}", fh.read()))
    return names


def tex_char(ch):
    if not " " < ch <= "~":
        raise ValueError("character %r is not in the font of the UI" % ch)
    return "\\char%d\\relax{}" % ord(ch) if ch in SPECIAL else ch


def text_runs(x, s, scale):
    """Return each word of a text with its x-coordinate. The words are drawn
    separately, so that a run of spaces keeps its width."""
    for m in re.finditer(r"[^ ]+", s):
        yield x + m.start() * FONT_W * scale, m.group(0)


def image_rects(op):
    """Return (x, y, w, h, colour) rectangles that cover a bitmap: the runs of
    equal pixels of each row, merged with the same run of the rows below."""
    rows, pal = op["rows"], op["palette"]
    if len(rows) != op["h"] or any(len(r) != op["w"] for r in rows):
        raise ValueError("image rows do not match its size")
    rects = []
    first = {}       # open run (x0, x1, colour) -> its first row
    for y, row in enumerate(rows + [""]):
        runs, x = set(), 0
        while x < len(row):
            e = x
            while e < len(row) and row[e] == row[x]:
                e += 1
            runs.add((x, e, pal[int(row[x], 16)]))
            x = e
        for r in [r for r in first if r not in runs]:
            y0 = first.pop(r)
            rects.append((op["x"] + r[0], op["y"] + y0, r[1] - r[0], y - y0, r[2]))
        for r in runs:
            first.setdefault(r, y)
    return sorted(rects, key=lambda r: (r[1], r[0]))


def picture(screen):
    colors = []

    def col(hexrgb):
        name = "lcd" + hexrgb.lower()
        if name not in colors:
            colors.append(name)
        return name

    body = []
    for op in screen["ops"]:
        kind = op["op"]
        c = col(op["color"]) if kind != "image" else None
        if kind == "clear":
            body.append("\\fill[%s] (0,0) rectangle (%d,%d);"
                        % (c, screen["width"], screen["height"]))
        elif kind == "rect":
            body.append("\\fill[%s] (%d,%d) rectangle (%d,%d);"
                        % (c, op["x"], op["y"], op["x"] + op["w"], op["y"] + op["h"]))
        elif kind == "image":
            for x, y, w, h, hexrgb in image_rects(op):
                body.append("\\fill[%s] (%d,%d) rectangle (%d,%d);"
                            % (col(hexrgb), x, y, x + w, y + h))
            continue
        elif kind == "frame":
            body.append("\\draw[%s,line width=\\lcdpx] (%g,%g) rectangle (%g,%g);"
                        % (c, op["x"] + 0.5, op["y"] + 0.5,
                           op["x"] + op["w"] - 0.5, op["y"] + op["h"] - 0.5))
        elif kind == "line":
            body.append("\\draw[%s,line width=\\lcdpx,line cap=square] (%g,%g) -- (%g,%g);"
                        % (c, op["x1"] + 0.5, op["y1"] + 0.5, op["x2"] + 0.5, op["y2"] + 0.5))
        elif kind == "text":
            k = op["scale"]
            for x, word in text_runs(op["x"], op["text"], k):
                body.append("\\node[lcd text=%d,text=%s] at (%d,%d) {%s};"
                            % (k, c, x, op["y"] + BASELINE * k,
                               "".join(tex_char(ch) for ch in word)))
        else:
            raise ValueError("unknown op %r" % kind)
    # define the colours inside the TikZ picture, so that TeX does not treat the line ends as spaces
    head = ["% made by docs/manual-operator/gen-screens.py, do not edit",
            "\\begin{tikzpicture}[x=\\lcdpx,y=-\\lcdpx]"]
    head += ["\\definecolor{%s}{HTML}{%s}" % (n, n[3:].upper()) for n in colors]
    return "\n".join(head + body + ["\\end{tikzpicture}%", ""])


def main():
    if len(sys.argv) != 3:
        sys.exit("usage: gen-screens.py JSON_DIR OUT_DIR")
    src, out = sys.argv[1], sys.argv[2]
    recorded = {f[:-5] for f in os.listdir(src) if f.endswith(".json")}
    used = used_screens()
    errors = ["screen %s is in the manual but was not recorded (dev/screens.sh)" % n
              for n in sorted(used - recorded)]
    errors += ["screen %s was recorded but no chapter shows it" % n
               for n in sorted(recorded - used)]
    os.makedirs(out, exist_ok=True)
    for name in sorted(recorded & used):
        with open(os.path.join(src, name + ".json"), encoding="utf-8") as fh:
            screen = json.load(fh)
        if any(op["op"] == "text" and "NO FARTD" in op["text"] for op in screen["ops"]):
            errors.append("screen %s shows NO FARTD: the fake fartd did not answer" % name)
        try:
            tex = picture(screen)
        except (KeyError, ValueError) as e:
            errors.append("screen %s: %s" % (name, e))
            continue
        tmp = os.path.join(out, name + ".tex.tmp")
        with open(tmp, "w", encoding="utf-8") as fh:
            fh.write(tex)
        os.replace(tmp, os.path.join(out, name + ".tex"))
    for e in errors:
        print("gen-screens.py: " + e, file=sys.stderr)
    if errors:
        sys.exit(1)
    print("gen-screens.py: %d screens in %s" % (len(used), out))


if __name__ == "__main__":
    main()
