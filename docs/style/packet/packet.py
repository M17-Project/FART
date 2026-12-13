#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Draw Mr. Nibble, the mascot of FART, as a transparent PDF or SVG at its real size.

One call draws one figure into a PDF (or SVG) with a tight bounding box, a transparent background and
its real size in millimetres, so that \\includegraphics without a width puts it on the page at the size
it was drawn. A batch mode draws many figures from one JSON file.

    packet.py --pose walk1 --facing right --say "Is that a Yagi?" -o OUT.pdf
    packet.py --batch figures.json [--outdir DIR]
    packet.py --list

Colours are read from ../ham-palette.tex (names such as fmdial or hex values such as #E8A317). The
speech bubble uses the Terminus 12x6 bitmap font of the LinHT field UI
(../fonts/terminus/Lat15-Terminus12x6.psf.gz, SIL OFL 1.1), every pixel a vector square, with runs of
pixels merged into rectangles. Lat15 comes first, and Lat2, Uni2 and Greek of the same Terminus 12x6 add
Czech, more symbols and Greek. A character that none of them has becomes "?". The script needs Python 3
and matplotlib.

The batch outputs go to $OUT_DIR/figures/ when OUT_DIR is set, otherwise to build/<path of this
folder>/figures/ in the repository that holds this file. A figure is never written next to the sources
(see check_out).
"""
import argparse
import gzip
import json
import math
import os
import re
import sys
import textwrap

HERE = os.path.dirname(os.path.abspath(__file__))
TEX = os.path.dirname(HERE)                   # the style folder, which holds ham-palette.tex and fonts/
REPO = os.path.dirname(os.path.dirname(TEX))  # the top folder of the repository, two levels above it
PALETTE_TEX = os.path.join(TEX, "ham-palette.tex")
FONT_PSF = os.path.join(TEX, "fonts", "terminus", "Lat15-Terminus12x6.psf.gz")
# Lat15 is the font of the LinHT field UI and comes first, so its glyphs win. The other Terminus 12x6
# console fonts add what Lat15 lacks: Czech (Lat2), more symbols (Uni2) and Greek.
FONT_EXTRA = [os.path.join(TEX, "fonts", "terminus", f"{n}-Terminus12x6.psf.gz") for n in ("Lat2", "Uni2", "Greek")]
DEFAULT_OUT = os.environ.get("OUT_DIR") or os.path.join(REPO, "build", os.path.relpath(HERE, REPO))

K = 0.5523         # Bezier constant of a quarter circle
MOVE, LINE, CURVE, CLOSE = 1, 2, 4, 79   # matplotlib Path codes


# ------------------------------------------------------------------ palette
def read_palette(path=PALETTE_TEX):
    """Colour names of ham-palette.tex -> '#RRGGBB'."""
    pal = {}
    with open(path, encoding="utf-8") as f:
        text = f.read()
    for name, hexv in re.findall(r"\\definecolor\{(\w+)\}\{HTML\}\{([0-9A-Fa-f]{6})\}", text):
        pal[name] = "#" + hexv.upper()
    for a, b in re.findall(r"\\colorlet\{(\w+)\}\{(\w+)\}", text):
        if b in pal:
            pal[a] = pal[b]
    return pal


PAL = read_palette()


def colour(c):
    """A colour name of the palette, #RRGGBB or RRGGBB -> '#RRGGBB'; None and "none" stay "none"."""
    if c is None or c == "none":
        return "none"
    if c in PAL:
        return PAL[c]
    if re.fullmatch(r"#?[0-9A-Fa-f]{6}", c):
        return "#" + c.lstrip("#").upper()
    sys.exit("packet.py: unknown colour %r (use a name of ham-palette.tex or #RRGGBB)" % c)


# ------------------------------------------------------------------ geometry helpers
class Shape:
    """One path: vertices, codes, fill, stroke, line width in mm, layer (higher is drawn later)."""

    def __init__(self, verts, codes, fill="none", edge="none", lw=0.0, z=0, cap="round", clip=None, alpha=1.0):
        self.verts, self.codes = [tuple(v) for v in verts], list(codes)
        self.fill, self.edge, self.lw, self.z, self.cap, self.clip = fill, edge, lw, z, cap, clip
        self.alpha = alpha

    def map(self, f):
        self.verts = [f(x, y) for x, y in self.verts]
        return self


def rrect(x0, y0, x1, y1, r, rtop=None):
    """Rounded rectangle (closed). rtop: other radius for the two top corners."""
    rb = r
    rt = r if rtop is None else rtop
    v = [(x0 + rb, y0), (x1 - rb, y0),
         (x1 - rb + K * rb, y0), (x1, y0 + rb - K * rb), (x1, y0 + rb),
         (x1, y1 - rt),
         (x1, y1 - rt + K * rt), (x1 - rt + K * rt, y1), (x1 - rt, y1),
         (x0 + rt, y1),
         (x0 + rt - K * rt, y1), (x0, y1 - rt + K * rt), (x0, y1 - rt),
         (x0, y0 + rb),
         (x0, y0 + rb - K * rb), (x0 + rb - K * rb, y0), (x0 + rb, y0), (x0 + rb, y0)]
    c = [MOVE, LINE, CURVE, CURVE, CURVE, LINE, CURVE, CURVE, CURVE, LINE, CURVE, CURVE, CURVE, LINE,
         CURVE, CURVE, CURVE, CLOSE]
    return v, c


def ellipse(cx, cy, rx, ry=None):
    """Ellipse (closed) of four Bezier quarters; a circle when ry is not given."""
    ry = rx if ry is None else ry
    v = [(cx + rx, cy),
         (cx + rx, cy + K * ry), (cx + K * rx, cy + ry), (cx, cy + ry),
         (cx - K * rx, cy + ry), (cx - rx, cy + K * ry), (cx - rx, cy),
         (cx - rx, cy - K * ry), (cx - K * rx, cy - ry), (cx, cy - ry),
         (cx + K * rx, cy - ry), (cx + rx, cy - K * ry), (cx + rx, cy), (cx + rx, cy)]
    return v, [MOVE] + [CURVE] * 12 + [CLOSE]


def polyline(pts, closed=False):
    """Straight segments through the points, closed back to the first one on request."""
    c = [MOVE] + [LINE] * (len(pts) - 1)
    pts = list(pts)
    if closed:
        pts.append(pts[0])
        c.append(CLOSE)
    return pts, c


def quad(p0, p1, p2):
    """Quadratic curve as a cubic one."""
    c1 = (p0[0] + 2 / 3 * (p1[0] - p0[0]), p0[1] + 2 / 3 * (p1[1] - p0[1]))
    c2 = (p2[0] + 2 / 3 * (p1[0] - p2[0]), p2[1] + 2 / 3 * (p1[1] - p2[1]))
    return [p0, c1, c2, p2], [MOVE, CURVE, CURVE, CURVE]


def direction(a):
    """Unit vector of an angle in degrees: 0 points down, +90 points forward (+x)."""
    r = math.radians(a)
    return math.sin(r), -math.cos(r)


def rotate_about(px, py, deg):
    """A function (x, y) -> (x, y) that rotates by deg degrees (counter-clockwise) about (px, py)."""
    r = math.radians(deg)
    c, s = math.cos(r), math.sin(r)
    return lambda x, y: (px + c * (x - px) - s * (y - py), py + s * (x - px) + c * (y - py))


# ------------------------------------------------------------------ the character
# Dimensions in drawing units, the figure faces +x. transform() multiplies them by BASE x scale, so that
# the standing figure is about 18 mm tall at scale 1. Line widths are in mm and do not grow with BASE.
BASE = 1.3
BW, BH, BR = 10.0, 8.4, 1.5      # body width, height, corner radius
LEG = 2.5                         # length of thigh and of shin
HIPX = 2.0                        # hips at +-HIPX under the body
OUT = 0.30                        # outline width
LIMB = 0.42                       # width of legs and arms
HAND = 0.46                       # radius of a hand
UPPER, FORE = 2.1, 1.9            # arm segments
FACE = 0.9                        # the face sits this far towards the front

# A pose: body tilt (degrees, + leans forward), legs (front, back) as (hip, knee) angles, arms (front,
# back) as (shoulder, elbow) angles (0 = down, + forward), eyes, mouth, extras.
POSES = {
    "stand": dict(tilt=0, legs=((6, 0), (-6, 0)), arms=((14, 6), (-14, -6)), eyes="open", mouth="smile"),
    "walk1": dict(tilt=3, legs=((26, 0), (-24, -22)), arms=((-28, 10), (30, 25)), eyes="open", mouth="smile"),
    "walk2": dict(tilt=2, legs=((2, 0), (14, -62)), arms=((4, 8), (-4, 8)), eyes="open", mouth="smile"),
    "walk3": dict(tilt=3, legs=((-24, -22), (26, 0)), arms=((30, 25), (-28, 10)), eyes="open", mouth="smile"),
    "wave": dict(tilt=-2, legs=((6, 0), (-6, 0)), arms=((140, 30), (-14, -6)), eyes="happy", mouth="open",
                 extras=("wave",)),
    "point": dict(tilt=0, legs=((6, 0), (-8, 0)), arms=((88, 4), (-14, -6)), eyes="open", mouth="smile",
                  hand="point"),
    "point-up": dict(tilt=-2, legs=((6, 0), (-6, 0)), arms=((150, 20), (-14, -6)), eyes="up", mouth="smile",
                     hand="point"),
    "sit": dict(tilt=0, legs=((84, -70), (80, -92)), arms=((30, -18), (-30, 18)), eyes="open", mouth="smile",
                sit=True, hips=(2.9, 1.4)),
    "look-up": dict(tilt=-6, legs=((5, 0), (-5, 0)), arms=((10, 4), (-24, 60)), eyes="up", mouth="o"),
    "peek": dict(tilt=0, legs=((0, 0), (0, 0)), arms=((0, 0), (0, 0)), eyes="up", mouth="none", peek=True),
    "tired": dict(tilt=9, legs=((24, -40), (10, -36)), arms=((18, 6), (8, 4)), eyes="half", mouth="wobble",
                  extras=("sweat",)),
    "sit-tired": dict(tilt=6, legs=((84, -78), (80, -96)), arms=((26, -14), (-22, 14)), eyes="half",
                      mouth="wobble", sit=True, extras=("sweat",), hips=(2.9, 1.4)),
    "agitated": dict(tilt=-3, legs=((12, 0), (-12, 0)), arms=((150, -40), (-150, 40)), eyes="wide",
                     mouth="zigzag", extras=("brows", "stress")),
    "crouch": dict(tilt=20, legs=((118, -158), (104, -150)), arms=((58, 0), (-40, 20)), eyes="down",
                   mouth="o", hips=(2.6, -1.6), lens_eye=(20, 2.0, 40)),
    "generous": dict(tilt=-4, legs=((12, 0), (-12, 0)), arms=((102, 22), (-102, -22)), eyes="happy",
                     mouth="open"),
    "dash": dict(tilt=16, legs=((62, -84), (-38, -78)), arms=((62, 84), (-58, 70)), eyes="open", mouth="open",
                 extras=("lowbrows",), blur=True),
}
# admire: standing, a slight lean towards what he looks at, eyes to the front and the open smile of wave
POSES["admire"] = dict(tilt=4, legs=((6, 0), (-6, 0)), arms=((18, 8), (-12, -6)), eyes="front", mouth="open")
POSES["dash-wind"] = dict(POSES["dash"], wind=True)
POSES["dash-dust"] = dict(POSES["dash"], dust=True)
# puffed: out of breath after a run, bent forward with the hands on the knees, a tired but happy face with
# the mouth open, three sweat drops and a small breath curl in front of the mouth (never anything behind him)
POSES["puffed"] = dict(tilt=22, legs=((38, -52), (24, -48)), arms=((0, 0), (0, 0)), eyes="happy", mouth="pant",
                       extras=("sweat3", "breath"), hands_on_knees=True)
# crc-error: a corrupted packet, dizzy and swaying, a crack through the header, flipped bits flying off and a
# plaster over the CRC
POSES["crc-error"] = dict(tilt=-6, legs=((14, 0), (-10, 0)), arms=((62, 50), (-58, -46)), eyes="dizzy",
                          mouth="wobble", extras=("crack", "bits"), plaster=True)
# Expressions: a face that replaces the one of the pose (--expression), so that any pose can have it.
EXPRESSIONS = {
    "pose": {},
    "agitated": dict(eyes="wide", mouth="zigzag", extras=("brows", "stress")),
    "nervous": dict(eyes="open", mouth="wobble", extras=("brows", "drop")),
    "side-eye": dict(eyes="side", mouth="flat", extras=("lowbrows",)),
}
PROPS = ("none", "flag", "magnifier")
FLAG_ARM = (45, 75)   # the front arm that holds the flag: forward and bent up, so the pole stands clear of the body


def draw_packet(pose="stand", header="fmdial", body="fmpaper", pack="fmtrace",
                ink="fmink", prop="none", edge=0.0, cheeks=True, expression="pose", plaster=False):
    """Shapes of the character in mm, facing +x, scale 1. Returns (shapes, info)."""
    if pose not in POSES:
        sys.exit("packet.py: unknown pose %r, poses: %s" % (pose, ", ".join(POSES)))
    if expression not in EXPRESSIONS:
        sys.exit("packet.py: unknown expression %r, expressions: %s" % (expression, ", ".join(EXPRESSIONS)))
    P = dict(POSES[pose])
    E = EXPRESSIONS[expression]
    if E:
        P["eyes"] = E["eyes"]
        if not P.get("peek"):
            P["mouth"] = E["mouth"]
        P["extras"] = tuple(x for x in P.get("extras", ()) if x != "sweat") + E["extras"]
    INK, BODY, HEAD, PACK = colour(ink), colour(body), colour(header), colour(pack)
    PACKD = colour("fmink2")
    shapes = []
    by = 2 * LEG * 0.98                 # body bottom before grounding
    x0, x1, y0, y1 = -BW / 2, BW / 2, by, by + BH
    pivot = (0.0, by)
    rot = rotate_about(pivot[0], pivot[1], -P["tilt"])   # + tilt leans forward (clockwise for +x)

    body_sh = []   # shapes that move with the body
    # backpack behind the body, on the back side
    bv, bc = rrect(x0 - 1.45, y0 + 1.2, x0 + 2.4, y1 - 1.6, 0.9)
    body_sh.append(Shape(bv, bc, PACK, INK, OUT, z=1))
    fv, fc = rrect(x0 - 1.45, y1 - 3.6, x0 + 0.6, y1 - 1.6, 0.9, 0.9)   # flap of the backpack
    body_sh.append(Shape(fv, fc, colour("fmtracelight") if pack == "fmtrace" else PACK, INK, OUT * 0.8, z=1))
    # the body
    v, c = rrect(x0, y0, x1, y1, BR)
    body_sh.append(Shape(v, c, BODY, "none", 0, z=2))
    hb = 2.1                                   # header band
    hv, hc = rrect(x0, y1 - hb, x1, y1, 0.0, BR)
    hv = [(x, max(y, y1 - hb)) for x, y in hv]
    body_sh.append(Shape(hv, hc, HEAD, "none", 0, z=3))
    body_sh.append(Shape(*polyline([(x0, y1 - hb), (x1, y1 - hb)]), edge=INK, lw=OUT * 0.8, z=4))
    # sync word in the header: short and long ticks
    bits = "1011010"
    n = len(bits)
    w = 0.36
    span = BW - 2 * BR - 0.6
    for i, b in enumerate(bits):
        cx = x0 + BR + 0.3 + span * (i + 0.5) / n
        h = 1.05 if b == "1" else 0.45
        cy = y1 - hb / 2
        tv, tc = rrect(cx - w / 2, cy - h / 2, cx + w / 2, cy + h / 2, w / 2 * 0.9)
        body_sh.append(Shape(tv, tc, INK, "none", 0, z=4))
    # CRC: three small squares at the bottom on the back side
    for i in range(3):
        sx = x0 + 3.0 + i * 0.75
        sv, sc = rrect(sx, y0 + 0.65, sx + 0.45, y0 + 1.1, 0.08)
        body_sh.append(Shape(sv, sc, colour("fmmuted") if i != 1 else "none",
                             colour("fmmuted"), 0.12, z=4))
    face_y = y0 + (BH - hb) * 0.52
    # outline of the body on top of the fills
    body_sh.append(Shape(*rrect(x0, y0, x1, y1, BR), "none", INK, OUT, z=5))
    # strap of the backpack over the back shoulder
    sv = [(x0 + 1.05, y1 - hb), (x0 + 1.25, y0 + 1.8)]
    body_sh.append(Shape(*polyline(sv), edge=INK, lw=0.78, z=6, cap="butt"))
    body_sh.append(Shape(*polyline(sv), edge=PACK, lw=0.44, z=6, cap="butt"))

    # face
    fx = FACE
    ex = (fx - 1.15, fx + 1.15)
    ey = face_y + 0.75
    eyes = P["eyes"]
    for i, cx in enumerate(ex):
        if eyes == "dizzy":             # a spiral of two turns, turning the other way on each eye
            sgn = 1 if i else -1
            pts = [(cx + 0.1 * t / 3.0 * math.cos(sgn * t), ey + 0.1 * t / 3.0 * math.sin(sgn * t))
                   for t in [k * 0.25 for k in range(0, 54)]]
            body_sh.append(Shape(*polyline(pts), edge=INK, lw=0.2, z=7))
        elif eyes in ("open", "up", "down", "front"):
            dy = {"up": 0.22, "down": -0.22}.get(eyes, 0.0)
            dx = 0.3 if eyes == "front" else 0.08   # front: looks at something in front of him
            body_sh.append(Shape(*ellipse(cx + dx, ey + dy, 0.5, 0.56), fill=INK, z=7))
            body_sh.append(Shape(*ellipse(cx + dx + 0.16, ey + dy + 0.2, 0.15), fill=BODY, z=8))
        elif eyes == "wide":            # wide open: white with an outline and a small pupil
            body_sh.append(Shape(*ellipse(cx + 0.05, ey + 0.1, 0.62, 0.72), fill=colour("fmpaper"), edge=INK,
                                 lw=0.2, z=7))
            body_sh.append(Shape(*ellipse(cx + 0.12, ey + 0.08, 0.2, 0.24), fill=INK, z=8))
        elif eyes == "happy":           # closed arcs, upside down U
            body_sh.append(Shape(*quad((cx - 0.48, ey - 0.15), (cx, ey + 0.65), (cx + 0.48, ey - 0.15)),
                                 edge=INK, lw=0.34, z=7))
        elif eyes == "half":           # lid line over a lower half eye, the inner ends higher (weary)
            hv = [(cx - 0.5, ey), (cx + 0.5, ey), (cx + 0.5, ey - K * 0.5), (cx + K * 0.5, ey - 0.5),
                  (cx, ey - 0.5), (cx - K * 0.5, ey - 0.5), (cx - 0.5, ey - K * 0.5), (cx - 0.5, ey),
                  (cx - 0.5, ey)]
            tilt = rotate_about(cx, ey, 14 if cx < fx else -14)
            body_sh.append(Shape(hv, [MOVE, LINE, CURVE, CURVE, CURVE, CURVE, CURVE, CURVE, CLOSE],
                                 fill=INK, z=7).map(tilt))
            body_sh.append(Shape(*polyline([(cx - 0.62, ey + 0.1), (cx + 0.62, ey + 0.1)]), edge=INK,
                                 lw=0.26, z=7).map(tilt))
        elif eyes == "side":           # distrust: a heavy flat lid over a dark half eye pushed to the front
            r = 0.46
            px_ = cx + 0.16
            hv = [(px_ - r, ey), (px_ + r, ey), (px_ + r, ey - K * r), (px_ + K * r, ey - r), (px_, ey - r),
                  (px_ - K * r, ey - r), (px_ - r, ey - K * r), (px_ - r, ey), (px_ - r, ey)]
            body_sh.append(Shape(hv, [MOVE, LINE, CURVE, CURVE, CURVE, CURVE, CURVE, CURVE, CLOSE], fill=INK, z=7))
            body_sh.append(Shape(*ellipse(px_ + 0.2, ey - 0.16, 0.11), fill=BODY, z=8))
            body_sh.append(Shape(*polyline([(cx - 0.6, ey + 0.03), (cx + 0.66, ey + 0.03)]), edge=INK,
                                 lw=0.36, z=8))
    if "lowbrows" in P.get("extras", ()):   # lowered and flat, the inner ends down: suspicious
        for cx in ex:
            inner = 1 if cx < fx else -1
            body_sh.append(Shape(*polyline([(cx - 0.6 * inner, ey + 1.0), (cx + 0.45 * inner, ey + 0.7)]),
                                 edge=INK, lw=0.26, z=8))
    if "brows" in P.get("extras", ()):   # raised, the inner ends higher: worried and agitated
        for cx in ex:
            inner = 1 if cx < fx else -1
            body_sh.append(Shape(*polyline([(cx - 0.55 * inner, ey + 1.0), (cx + 0.5 * inner, ey + 1.42)]),
                                 edge=INK, lw=0.26, z=8))
    if cheeks and eyes not in ("half", "side", "dizzy"):
        for cx in ex:
            body_sh.append(Shape(*ellipse(cx + (0.55 if cx > fx else -0.55), ey - 0.95, 0.42, 0.24),
                                 fill=colour("fmalertlight"), z=6))
    my = ey - 1.35
    mx = fx + 0.05
    mouth = P["mouth"]
    if mouth == "smile":
        body_sh.append(Shape(*quad((mx - 0.62, my + 0.08), (mx, my - 0.5), (mx + 0.62, my + 0.08)),
                             edge=INK, lw=0.28, z=7))
    elif mouth == "open":
        mv = [(mx - 0.6, my + 0.1), (mx + 0.6, my + 0.1), (mx + 0.6, my - 0.45), (mx + 0.2, my - 0.62),
              (mx, my - 0.62), (mx - 0.2, my - 0.62), (mx - 0.6, my - 0.45), (mx - 0.6, my + 0.1),
              (mx - 0.6, my + 0.1)]
        body_sh.append(Shape(mv, [MOVE, LINE, CURVE, CURVE, CURVE, CURVE, CURVE, CURVE, CLOSE], fill=INK,
                             z=7))
    elif mouth == "pant":              # panting: wide open, a little taller, with a tongue
        mv = [(mx - 0.62, my + 0.12), (mx + 0.62, my + 0.12), (mx + 0.62, my - 0.62), (mx + 0.22, my - 0.86),
              (mx, my - 0.86), (mx - 0.22, my - 0.86), (mx - 0.62, my - 0.62), (mx - 0.62, my + 0.12),
              (mx - 0.62, my + 0.12)]
        body_sh.append(Shape(mv, [MOVE, LINE, CURVE, CURVE, CURVE, CURVE, CURVE, CURVE, CLOSE], fill=INK,
                             z=7))
        body_sh.append(Shape(*ellipse(mx + 0.1, my - 0.6, 0.34, 0.2), fill=colour("fmalertlight"), z=7.2))
    elif mouth == "o":
        body_sh.append(Shape(*ellipse(mx, my - 0.15, 0.26, 0.32), fill=INK, z=7))
    elif mouth == "zigzag":            # open and tense: a small dark mouth with zigzag teeth line
        mv = [(mx - 0.62, my + 0.05), (mx + 0.62, my + 0.05), (mx + 0.62, my - 0.55), (mx - 0.62, my - 0.55)]
        body_sh.append(Shape(*polyline(mv, closed=True), fill=INK, z=7))
        zz = [(mx - 0.62 + 0.248 * i, my - 0.25 + (0.13 if i % 2 else -0.13)) for i in range(6)]
        body_sh.append(Shape(*polyline(zz), edge=colour("fmpaper"), lw=0.14, z=8))
    elif mouth == "flat":              # a short straight line, a little lower at the front
        body_sh.append(Shape(*polyline([(mx - 0.45, my - 0.12), (mx + 0.45, my - 0.2)]), edge=INK, lw=0.26,
                             z=7))
    elif mouth == "wobble":
        pts = [(mx - 0.7 + 0.35 * i, my - 0.12 + (0.1 if i % 2 else -0.08)) for i in range(5)]
        body_sh.append(Shape(*polyline(pts), edge=INK, lw=0.26, z=7))

    # extras attached to the body
    if "sweat" in P.get("extras", ()):
        for (dx, dy, s) in ((x1 + 0.9, y1 - 1.2, 1.0), (x1 + 1.9, y1 - 2.6, 0.7)):
            r = 0.42 * s
            dv = [(dx, dy + 1.25 * s),
                  (dx + 0.15 * s, dy + 0.5 * s), (dx + r, dy + 0.3 * s), (dx + r, dy),
                  (dx + r, dy - K * r), (dx + K * r, dy - r), (dx, dy - r),
                  (dx - K * r, dy - r), (dx - r, dy - K * r), (dx - r, dy),
                  (dx - r, dy + 0.3 * s), (dx - 0.15 * s, dy + 0.5 * s), (dx, dy + 1.25 * s), (dx, dy + 1.25 * s)]
            body_sh.append(Shape(dv, [MOVE] + [CURVE] * 12 + [CLOSE], fill=colour("fmplotcyan"),
                                 edge=INK, lw=0.18, z=7))

    if "sweat3" in P.get("extras", ()):   # three drops flying up off the top of the head
        for (dx, dy, s, a) in ((x0 + 2.6, y1 + 1.0, 0.75, 25), (0.6, y1 + 1.6, 0.85, 0),
                               (x1 - 1.4, y1 + 1.1, 0.7, -25)):
            r = 0.42 * s
            dv = [(dx, dy + 1.25 * s),
                  (dx + 0.15 * s, dy + 0.5 * s), (dx + r, dy + 0.3 * s), (dx + r, dy),
                  (dx + r, dy - K * r), (dx + K * r, dy - r), (dx, dy - r),
                  (dx - K * r, dy - r), (dx - r, dy - K * r), (dx - r, dy),
                  (dx - r, dy + 0.3 * s), (dx - 0.15 * s, dy + 0.5 * s), (dx, dy + 1.25 * s), (dx, dy + 1.25 * s)]
            body_sh.append(Shape(dv, [MOVE] + [CURVE] * 12 + [CLOSE], fill=colour("fmplotcyan"),
                                 edge=INK, lw=0.18, z=7).map(rotate_about(dx, dy, a)))

    if "crack" in P.get("extras", ()):    # a crack from the top edge through the header, on the back side
        pts = [(x0 + 2.2, y1 + 0.05), (x0 + 2.8, y1 - 0.9), (x0 + 2.2, y1 - 1.7), (x0 + 3.0, y1 - 2.6),
               (x0 + 2.5, y1 - 3.4), (x0 + 3.1, y1 - 4.1)]
        body_sh.append(Shape(*polyline(pts), edge=INK, lw=0.26, z=8, cap="round"))
        body_sh.append(Shape(*polyline([pts[2], (x0 + 1.6, y1 - 2.2)]), edge=INK, lw=0.18, z=8))
        body_sh.append(Shape(*polyline([pts[3], (x0 + 3.7, y1 - 2.9)]), edge=INK, lw=0.18, z=8))

    if "drop" in P.get("extras", ()):     # one big sweat drop on the front top corner, as in manga
        dx, dy, s = x1 - 0.1, y1 - 3.4, 1.55
        r = 0.42 * s
        dv = [(dx, dy + 1.25 * s),
              (dx + 0.15 * s, dy + 0.5 * s), (dx + r, dy + 0.3 * s), (dx + r, dy),
              (dx + r, dy - K * r), (dx + K * r, dy - r), (dx, dy - r),
              (dx - K * r, dy - r), (dx - r, dy - K * r), (dx - r, dy),
              (dx - r, dy + 0.3 * s), (dx - 0.15 * s, dy + 0.5 * s), (dx, dy + 1.25 * s), (dx, dy + 1.25 * s)]
        body_sh.append(Shape(dv, [MOVE] + [CURVE] * 12 + [CLOSE], fill=colour("fmplotcyan"), edge=INK,
                             lw=0.2, z=7.5))
        body_sh.append(Shape(*quad((dx + 0.32, dy - 0.05), (dx + 0.3, dy + 0.35), (dx + 0.12, dy + 0.6)),
                             edge=colour("fmpaper"), lw=0.18, z=7.6))

    if plaster or P.get("plaster"):      # two crossed plaster strips over the CRC squares
        cx, cy = x0 + 3.75, y0 + 0.95
        for ang in (35, -35):
            pr = rotate_about(0, 0, ang)
            v, c = rrect(-1.6, -0.4, 1.6, 0.4, 0.35)
            body_sh.append(Shape(v, c, colour("fmdiallight"), colour("fmink2"), 0.18, z=8.5)
                           .map(pr).map(lambda x, y: (x + cx, y + cy)))
            for ddx in (-0.25, 0.25):
                body_sh.append(Shape(*ellipse(ddx, 0, 0.08), fill=colour("fmdial"), z=8.6)
                               .map(pr).map(lambda x, y: (x + cx, y + cy)))

    if "stress" in P.get("extras", ()):   # three short strokes off the front top corner
        cx, cy = x1 + 0.2, y1 + 0.2
        for a in (20, 50, 80):
            d = (math.cos(math.radians(a)), math.sin(math.radians(a)))
            body_sh.append(Shape(*polyline([(cx + 0.7 * d[0], cy + 0.7 * d[1]), (cx + 1.8 * d[0], cy + 1.8 * d[1])]),
                                 edge=INK, lw=0.26, z=7))
    for s in body_sh:
        s.map(rot)
    shapes += body_sh

    # legs
    hx_front, hx_back = P.get("hips", (HIPX, -HIPX))
    hips = [rot(hx_front, y0 + 0.2), rot(hx_back, y0 + 0.2)]
    feet = []
    knees = []
    for (ha, ka), hip in zip(P["legs"], hips):
        d1 = direction(ha)
        knee = (hip[0] + LEG * d1[0], hip[1] + LEG * d1[1])
        d2 = direction(ha + ka)
        ank = (knee[0] + LEG * d2[0], knee[1] + LEG * d2[1])
        shapes.append(Shape(*polyline([hip, knee, ank]), edge=INK, lw=LIMB, z=0))
        feet.append(ank)
        knees.append(knee)
        if P.get("blur"):    # running: a faded copy of the leg a little back in its swing
            sw = 1 if ha > 0 else -1          # the front leg swings forward, the back leg backward
            g1 = direction(ha - sw * 26)
            gk = (hip[0] + LEG * g1[0], hip[1] + LEG * g1[1])
            g2 = direction(ha + ka - sw * 26)
            ga = (gk[0] + LEG * g2[0], gk[1] + LEG * g2[1])
            shapes.append(Shape(*polyline([hip, gk, ga]), edge=colour("fmmuted"), lw=LIMB * 0.8, z=-0.5,
                                alpha=0.25))
    for (ha, ka), ank in zip(P["legs"], feet):
        shapes.append(Shape(*ellipse(ank[0] + 0.42, ank[1] - 0.12, 0.82, 0.42), fill=INK, z=0))
    if P.get("blur"):    # a dust kick: three tiny angular streaks on the ground behind the planted foot
        fx_, fy_ = min(feet, key=lambda f: f[1])
        gy = fy_ - 0.54
        for dx, ln, ang in ((-0.9, 1.1, 28), (-1.9, 0.8, 40), (-2.7, 0.55, 52)):
            d = (math.cos(math.radians(180 - ang)), math.sin(math.radians(180 - ang)))
            shapes.append(Shape(*polyline([(fx_ + dx, gy + 0.05), (fx_ + dx + ln * d[0], gy + 0.05 + ln * d[1])]),
                                edge=colour("fmmuted"), lw=0.2, z=-0.5))

    # arms
    shoulders = [rot(x1 - 0.1, y0 + BH * 0.42), rot(x0 + 0.1, y0 + BH * 0.42)]
    hands = []
    # lens_eye (handle, length, elbow): the lens of the magnifier is held on the front eye, its handle points
    # down at the angle handle, the hand holds it this length from the centre of the lens, and the upper arm of
    # the front arm points at the angle elbow, so that the arm is bent at the elbow
    lens = None
    if prop == "magnifier" and P.get("lens_eye") is not None:
        lc = rot(ex[1] + 0.08, ey)
        ang, hl, _ = P["lens_eye"]
        hd = direction(ang)
        lens = (lc, (lc[0] + 1.2 * hd[0], lc[1] + 1.2 * hd[1]), (lc[0] + hl * hd[0], lc[1] + hl * hd[1]))
    arms = list(P["arms"])
    if prop == "flag" and not P.get("peek"):
        arms[0] = FLAG_ARM
    for i, ((sa, ea), sh) in enumerate(zip(arms, shoulders)):
        if i == 0 and lens:
            ha = lens[2]
            d1 = direction(P["lens_eye"][2])
            el = (sh[0] + UPPER * d1[0], sh[1] + UPPER * d1[1])
            hands.append((ha, 0))
            shapes.append(Shape(*polyline([sh, el, ha]), edge=INK, lw=LIMB, z=9))
            shapes.append(Shape(*ellipse(ha[0], ha[1], HAND), fill=INK, z=10.9))
            continue
        if P.get("hands_on_knees"):     # two-link reach of the hand to just in front of the knee
            kx, ky = knees[i]
            tx, ty = kx + 0.35, ky + 0.25
            dx, dy = tx - sh[0], ty - sh[1]
            dd = min(math.hypot(dx, dy), UPPER + FORE - 1e-3)
            a = math.atan2(dy, dx)
            b = math.acos((UPPER ** 2 + dd ** 2 - FORE ** 2) / (2 * UPPER * dd))
            el = (sh[0] + UPPER * math.cos(a + b), sh[1] + UPPER * math.sin(a + b))   # the elbow bends out
            ha = (sh[0] + dd * math.cos(a), sh[1] + dd * math.sin(a))
            d2 = (ha[0] - el[0], ha[1] - el[1])
            ea = math.degrees(math.atan2(d2[0], -d2[1])) - sa
        else:
            d1 = direction(sa)
            el = (sh[0] + UPPER * d1[0], sh[1] + UPPER * d1[1])
            d2 = direction(sa + ea)
            ha = (el[0] + FORE * d2[0], el[1] + FORE * d2[1])
        hands.append((ha, sa + ea))
        if not P.get("peek"):
            za = 0.5 if P.get("hands_on_knees") and i == 1 else 9   # the far arm goes behind the body
            shapes.append(Shape(*polyline([sh, el, ha]), edge=INK, lw=LIMB, z=za))
            shapes.append(Shape(*ellipse(ha[0], ha[1], HAND), fill=INK, z=za))
    if P.get("hand") == "point":
        (hx, hy), a = hands[0]
        d = direction(a)
        shapes.append(Shape(*polyline([(hx, hy), (hx + 1.0 * d[0], hy + 1.0 * d[1])]), edge=INK,
                            lw=0.32, z=9))
    if "wave" in P.get("extras", ()):
        (hx, hy), a = hands[0]
        for r in (1.2, 1.9):
            pts = [(hx + r * math.cos(math.radians(t)), hy + r * math.sin(math.radians(t)))
                   for t in range(-20, 50, 10)]
            shapes.append(Shape(*polyline(pts), edge=colour("fmmuted"), lw=0.22, z=9))

    # props in the front hand
    (hx, hy), _ = hands[0]
    if prop == "flag":
        # a vertical pole through the fist, the pennant at its top pointing forward, away from the body
        top = (hx, hy + 8.4)
        shapes.append(Shape(*polyline([(hx, hy - 1.0), top]), edge=INK, lw=0.26, z=8))
        fv = [top, (top[0] + 3.2, top[1] - 0.85), (top[0], top[1] - 1.7)]
        shapes.append(Shape(*polyline(fv, closed=True), fill=HEAD, edge=INK, lw=0.2, z=8))
    elif prop == "magnifier":
        # held up in front, or for a pose with lens_eye held up to the front eye, which looks through it
        if lens:
            (cx, cy), he, hs = lens
            # the eye behind the glass, magnified
            dy = {"up": 0.22, "down": -0.22}.get(eyes, 0.0)
            shapes.append(Shape(*ellipse(cx, cy + dy * 1.6, 0.8, 0.9), fill=INK, z=10.5))
            shapes.append(Shape(*ellipse(cx + 0.26, cy + dy * 1.6 + 0.32, 0.24), fill=BODY, z=10.6))
        else:
            lx, ly = hx + 1.3, hy + 1.3
            cx, cy = lx + 0.35, ly + 0.35
            hs, he = (hx - 0.15, hy - 0.15), (lx - 0.7, ly - 0.7)
        shapes.append(Shape(*polyline([hs, he]), edge=INK, lw=0.55, z=10))
        shapes.append(Shape(*ellipse(cx, cy, 1.25), colour("fmtracelight"), "none", 0, z=10))
        shapes.append(Shape(*ellipse(cx, cy, 1.25), "none", INK, 0.32, z=10.8))
        shapes.append(Shape(*quad((cx - 0.55, cy + 0.55), (cx - 0.45, cy + 1.0), (cx + 0.1, cy + 1.05)),
                            edge=BODY, lw=0.2, z=10.8))

    if "breath" in P.get("extras", ()):   # a small breath curl in front of the mouth, forward and up
        bx, by_ = rot(x1 + 0.35, my + 0.4)
        pts = [(bx + 1.0 * t, by_ + 0.9 * t * t) for t in [k / 10 for k in range(11)]]
        cx_, cy_, r = pts[-1][0] + 0.45, pts[-1][1] + 0.05, 0.45
        pts += [(cx_ - r * math.cos(t), cy_ + r * math.sin(-t)) for t in [k * 0.35 for k in range(1, 14)]]
        shapes.append(Shape(*polyline(pts), edge=colour("fmmuted"), lw=0.22, z=9))
        pts = [(bx + 0.4 + 0.9 * t, by_ - 0.5 + 0.25 * t) for t in [k / 6 for k in range(7)]]
        shapes.append(Shape(*polyline(pts), edge=colour("fmmuted"), lw=0.2, z=9))

    if "bits" in P.get("extras", ()):     # flipped bits, 0 and 1, flying off the crack, up and back
        top = rot(x0 + 2.2, y1)
        for (dx, dy, g, a, h) in ((-1.3, 1.3, "1", 20, 1.2), (0.9, 2.3, "0", -15, 1.05), (-3.1, 1.9, "0", 35, 0.95),
                                  (-1.2, 3.3, "1", -25, 0.8)):
            gx, gy = top[0] + dx, top[1] + dy
            tr = rotate_about(gx, gy, a)
            if g == "0":
                v, c = ellipse(gx, gy, 0.32 * h, 0.5 * h)
            else:
                v, c = polyline([(gx - 0.25 * h, gy + 0.25 * h), (gx + 0.02 * h, gy + 0.5 * h), (gx + 0.02 * h, gy - 0.5 * h)])
            shapes.append(Shape(v, c, edge=colour("fmalert"), lw=0.26, z=9).map(tr))
            if g == "1":
                shapes.append(Shape(*polyline([(gx - 0.25 * h, gy - 0.5 * h), (gx + 0.3 * h, gy - 0.5 * h)]),
                                    edge=colour("fmalert"), lw=0.26, z=9).map(tr))
        for a in (60, 95, 130):          # short strokes where the bits leave the crack
            d = (math.cos(math.radians(a)), math.sin(math.radians(a)))
            shapes.append(Shape(*polyline([(top[0] + 0.5 * d[0], top[1] + 0.5 * d[1]),
                                           (top[0] + 1.1 * d[0], top[1] + 1.1 * d[1])]),
                                edge=INK, lw=0.2, z=9))

    if P.get("dust"):
        shapes += draw_dust(feet[1], min(f[1] for f in feet) - 0.54, INK)

    if P.get("wind"):
        corners = [rot(x0, y0), rot(x1, y0), rot(x0, y1), rot(x1, y1)]
        shapes += draw_wind(shapes, top=max(c[1] for c in corners), bottom=min(c[1] for c in corners))

    # peek: only the top over an edge, the hands on it
    clip_y = None
    if P.get("peek"):
        clip_y = rot(0, face_y - 0.95)[1]
        for s in shapes:
            s.clip = clip_y
        for hx in (fx - 3.3, fx + 3.3):
            shapes.append(Shape(*ellipse(hx, clip_y + 0.3, 0.72, 0.52), fill=INK, z=11))
        if edge:
            shapes.append(Shape(*polyline([(-edge / 2 + fx, clip_y - 0.2), (edge / 2 + fx, clip_y - 0.2)]),
                                edge=colour("fmink2"), lw=0.35, z=12, cap="butt"))

    seat = None
    if P.get("sit"):
        seat = rot(0, y0)[1] - 0.15
        if edge:
            front = min(k[0] for k in knees) - 0.45
            shapes.append(Shape(*polyline([(front - edge, seat), (front, seat)]), edge=colour("fmink2"),
                                lw=0.35, z=-1, cap="butt"))

    # ground: the lowest shoe on y = 0 (the clip line for peek)
    ground = min(f[1] for f in feet) - 0.54 if clip_y is None else clip_y - 0.4
    for s in shapes:
        s.map(lambda x, y: (x, y - ground))
        if s.clip is not None:
            s.clip -= ground
    head_top = max(y for s in body_sh for x, y in s.verts)
    head_x = rot(fx, y1)[0]
    info = dict(head=(head_x, head_top), seat=None if seat is None else seat - ground,
                clip=None if clip_y is None else clip_y - ground)
    return shapes, info


# The wind behind Nibble shows speed, and only the pose dash-wind has it: a packet that stands or waves has
# no wind behind it. The project is called FART, so it must never look like Nibble is
# farting: the gusts stream from behind the body at head, shoulder and body height and touch its back
# outline, with no part of them below the bottom of the body. No puff at the bottom or the rear below the
# waist, no round cloud near the base, nothing isolated right behind the lower body, and only a light sky
# blue, never brown, green or yellowish tints. Check every change as a PNG at full and at small size. The one
# exception is the dust cloud of dash-dust (below), which comes from the kicking foot and has no wind.
# the gusts as (height from 0 at the head to 1 at the bottom of the body, length of the stream, width,
# radius of the curl, the curl turns up (1) or down (-1))
WIND = ((-0.06, 11.0, 0.62, 1.5, -1), (0.28, 14.0, 0.55, 1.3, 1), (0.55, 9.0, 0.48, 1.0, -1),
        (0.85, 7.0, 0.40, 0.8, 1))
WIND_COLOUR = "fmplotcyan"      # a light sky blue of the palette


def gust(x, y, length, width, r, turn):
    """A cartoon gust of wind: a stroke that starts at (x, y) on the outline, streams back (-x) in a soft
    wave and ends in a curl of radius r, as a filled ribbon that is thin at the start, full early and
    tapers to a point in the curl."""
    pts = []
    n = 40
    for i in range(n + 1):                       # the stream, a little wave
        t = i / n
        pts.append((x - length * t, y + 0.35 * turn * math.sin(math.pi * t) * (r / 1.3)))
    ex, ey = pts[-1]
    cx, cy = ex, ey + turn * r                   # the curl turns towards its centre
    th0 = -90 if turn > 0 else 90
    for i in range(1, 46):                       # about 1.25 turns, the radius shrinking
        t = i / 45
        th = math.radians(th0 - turn * 450 * t)
        rr = r * (1 - 0.62 * t)
        pts.append((cx + rr * math.cos(th), cy + rr * math.sin(th)))
    seg = [math.hypot(pts[i + 1][0] - pts[i][0], pts[i + 1][1] - pts[i][1]) for i in range(len(pts) - 1)]
    total = sum(seg)
    left, right = [], []
    acc = 0.0
    for i, (px, py) in enumerate(pts):
        t = acc / total
        if i < len(seg):
            acc += seg[i]
        a, b = pts[max(i - 1, 0)], pts[min(i + 1, len(pts) - 1)]
        dx, dy = b[0] - a[0], b[1] - a[1]
        d = math.hypot(dx, dy) or 1.0
        w = width * (0.35 + 0.65 * min(t / 0.2, 1.0)) * (1 - 0.92 * t) / 2
        left.append((px - dy / d * w, py + dx / d * w))
        right.append((px + dy / d * w, py - dx / d * w))
    return polyline(left + right[::-1], closed=True)


def draw_wind(shapes, top, bottom):
    """Gusts of wind behind the figure (facing +x, so behind is -x), in drawing units before the grounding.
    top and bottom: heights of the head and of the bottom of the body. Each gust starts on the back outline
    at its height, so it touches the figure, and stays horizontal when the body leans."""
    def back(y, band=0.5):
        xs = [x for s in shapes for x, vy in s.verts if abs(vy - y) < band]
        return (min(xs) if xs else -BW / 2) + 0.25

    out = []
    for h, ln, w, r, turn in WIND:
        y = top - 0.6 - h * (top - 0.6 - bottom)
        out.append(Shape(*gust(back(y), y, ln, w, r, turn), fill=colour(WIND_COLOUR), z=-2))
    return out


# The dust cloud of dash-dust comes from the kicking back foot as Nibble runs, so here, and only in this pose, a
# round cloud sits low behind him. It follows the sketch: the outline is open on the side of the foot and
# three motion strokes run from the foot into the cloud, as if the foot blasted it backward; uneven speed
# dashes (the middle one longest) leave its back; a darker band on the lower back side gives it volume;
# two small irregular puffs with a curl fly up and back, one tiny round puff falls below. The outline is a
# little thinner and lighter than the one of the body.
DUST_TOP, DUST_SHADE, DUST_LINE = "fmstrip", "#C9D0DA", "fmink2"


def puff_pts(cx, cy, r, lobes, phase=0.0, jitter=(), a0=0.0, a1=360.0, n=180):
    """Points of a puffy cloud outline from angle a0 to a1 (degrees, counter-clockwise from +x): `lobes`
    bumps that meet in small notches; jitter scales the bumps one by one for an irregular puff."""
    pts = []
    for i in range(n + 1):
        th = math.radians(a0 + (a1 - a0) * i / n)
        k = lobes * ((th + phase) % (2 * math.pi)) / (2 * math.pi)
        j = jitter[int(k) % len(jitter)] if jitter else 1.0
        bump = abs(math.sin(math.pi * k))
        rr = r * (0.84 + 0.16 * bump ** 0.5) * j
        pts.append((cx + rr * math.cos(th), cy + 0.92 * rr * math.sin(th)))
    return pts


def puff(cx, cy, r, lobes, phase=0.0, jitter=()):
    """A closed puffy cloud (see puff_pts)."""
    return polyline(puff_pts(cx, cy, r, lobes, phase, jitter)[:-1], closed=True)


def draw_dust(foot, ground, ink):
    """The dust cloud behind the back foot (facing +x, behind is -x), in drawing units before the grounding.
    foot: the back ankle, ground: the height of the ground."""
    R = 2.1
    cx, cy = foot[0] - 0.55 - R, max(foot[1], ground + R * 0.95)
    line, lw = colour(DUST_LINE), OUT * 0.7
    out = [Shape(*puff(cx, cy, R, 9, 0.3), fill=colour(DUST_SHADE), z=-1.2),
           # the lighter top over the shade, so that a darker band stays on the lower back side
           Shape(*puff(cx + 0.12 * R, cy + 0.14 * R, 0.84 * R, 8, 0.6), fill=colour(DUST_TOP), z=-1.1),
           # the outline, open on the side of the foot
           Shape(*polyline(puff_pts(cx, cy, R, 9, 0.3, a0=28, a1=328)), edge=line, lw=lw, z=-1)]
    # motion strokes from the foot into the cloud
    for y0, y1, x0, x1, w in ((0.2, 0.2, 1.25, 0.45, 0.2), (0.0, -0.02, 0.95, 0.6, 0.18),
                              (-0.14, -0.36, 1.2, 0.5, 0.2)):
        out.append(Shape(*polyline([(cx + x0 * R, cy + y0 * R), (cx + x1 * R, cy + y1 * R)]), edge=ink,
                         lw=w, z=-0.9))
    # speed dashes from the back of the cloud, the middle one longest
    for dy, gap, ln in ((0.38, 0.3, 0.8), (0.02, 0.2, 1.5), (-0.38, 0.3, 0.7)):
        x = cx - R * math.sqrt(max(0.0, 1.0 - dy * dy)) - gap
        out.append(Shape(*polyline([(x, cy + dy * R), (x - ln, cy + dy * R)]), edge=ink, lw=0.24, z=-1))
    # small irregular puffs with a curl, flying up and back, and one tiny round puff below
    for dx, dy, r in ((-0.95, 1.05, 0.42), (0.95, 1.1, 0.38)):
        px, py = cx + dx * R, cy + dy * R
        out.append(Shape(*puff(px, py, r, 5, 0.4, (1.0, 0.8, 1.15, 0.9, 1.05)), fill=colour(DUST_TOP), edge=line,
                         lw=lw * 0.75, z=-1))
        out.append(Shape(*quad((px - 0.35 * r, py - 0.1 * r), (px, py - 0.45 * r), (px + 0.3 * r, py + 0.1 * r)),
                         edge=line, lw=lw * 0.6, z=-0.95))
    out.append(Shape(*puff(cx + 1.0 * R, cy - 0.95 * R, 0.24, 4, 0.5), fill=colour(DUST_TOP), edge=line,
                     lw=lw * 0.7, z=-1))
    return out


def transform(shapes, info, scale=1.0, mirror=False):
    """Scale (BASE x scale, the line widths only by scale) and mirror for facing left."""
    lscale = scale
    scale *= BASE
    sx = -scale if mirror else scale
    for s in shapes:
        s.map(lambda x, y: (sx * x, scale * y))
        s.lw *= lscale
        if s.clip is not None:
            s.clip *= scale
    hx, hy = info["head"]
    info["head"] = (sx * hx, scale * hy)
    for k in ("seat", "clip"):
        if info[k] is not None:
            info[k] *= scale
    return shapes, info


# ------------------------------------------------------------------ Terminus bitmap font
_FONT = None


def read_psf(path=FONT_PSF):
    """PSF1/PSF2 console font reader: width, height, glyph rows, unicode map."""
    data = gzip.open(path).read() if path.endswith(".gz") else open(path, "rb").read()
    if data[:2] == b"\x36\x04":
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
            e = data.index(b"\xff", p)
            for part in data[p:e].split(b"\xfe")[:1]:
                for ch in part.decode("utf-8", "replace"):
                    uni.setdefault(ord(ch), i)
            p = e + 1
            i += 1
    return w, h, glyphs, uni


def font():
    """The merged bubble font (width, height, glyphs, unicode map), read once."""
    global _FONT
    if _FONT is None:
        w, h, glyphs, uni = read_psf()
        glyphs = list(glyphs)
        for path in FONT_EXTRA:
            w2, h2, g2, u2 = read_psf(path)
            if (w2, h2) != (w, h):
                continue
            base = len(glyphs)
            glyphs += g2
            for c, i in u2.items():
                uni.setdefault(c, base + i)
        _FONT = (w, h, glyphs, uni)
    return _FONT


def wrap_text(text, width):
    """Manual breaks (newline or the two characters backslash n), then wrapping at width characters."""
    text = text.replace("\\n", "\n")
    lines = []
    for para in text.split("\n"):
        if not para.strip():
            lines.append("")
            continue
        lines += textwrap.wrap(para, width=width, break_long_words=True, break_on_hyphens=False) or [""]
    return lines


def text_bitmap(lines):
    """Bitmap of the lines (list of rows of 0/1), 6 x 12 pixels per character, as the field UI draws it."""
    w, h, glyphs, uni = font()
    cols = max((len(l) for l in lines), default=0) * w
    bm = [[0] * cols for _ in range(h * len(lines))]
    for li, line in enumerate(lines):
        for ci, ch in enumerate(line):
            g = glyphs[uni.get(ord(ch), uni.get(ord("?"), 0))]
            for r in range(h):
                byte = g[r]
                for b in range(w):
                    if byte & (0x80 >> b):
                        bm[li * h + r][ci * w + b] = 1
    return bm


def merge_rects(bm):
    """Rectangles (col, row, ncols, nrows) that cover the set pixels: horizontal runs, then runs with the
    same span in the following rows joined into one rectangle."""
    runs = {}
    rects = []
    for r, row in enumerate(bm):
        cur = {}
        c = 0
        n = len(row)
        while c < n:
            if row[c]:
                s = c
                while c < n and row[c]:
                    c += 1
                key = (s, c - s)
                if key in runs:
                    cur[key] = runs.pop(key)
                else:
                    cur[key] = r
            else:
                c += 1
        for (s, ln), r0 in runs.items():
            rects.append((s, r0, ln, r - r0))
        runs = cur
    for (s, ln), r0 in runs.items():
        rects.append((s, r0, ln, len(bm) - r0))
    return rects


def draw_bubble(text, head, facing_right, side=None, wrap=22, px=0.2, ink="fmink", fill="fmpaper",
                edge="fmink2", lift=2.0):
    """Speech bubble above the head with a tail pointing at it. Sizes in mm, independent of the scale."""
    lines = wrap_text(text, wrap)
    bm = text_bitmap(lines)
    rows, cols = len(bm), (len(bm[0]) if bm else 0)
    pad_x, pad_y = 1.5, 1.2
    tw, th = cols * px, rows * px
    bw, bh = tw + 2 * pad_x, th + 2 * pad_y
    right = facing_right if side in (None, "auto") else side == "right"
    hx, hy = head
    tail_h = max(lift, 1.4)
    by0 = hy + tail_h
    # the bubble starts a little behind the head and opens to the chosen side
    bx0 = hx - min(3.5, bw * 0.25) if right else hx - bw + min(3.5, bw * 0.25)
    bx1 = bx0 + bw
    r = 1.4
    # tail base on the bottom edge near the head, tip just above the head, leaning to it
    tb = min(max(hx + (1.2 if right else -1.2), bx0 + r + 1.2), bx1 - r - 1.2)
    tip = (hx + (0.7 if right else -0.7), hy + 0.55)
    half = 0.85
    v, c = rrect(bx0, by0, bx1, by0 + bh, r)
    # insert the tail into the bottom edge (first segment of rrect runs from x0+r to x1-r)
    v = [v[0], (tb - half, by0), tip, (tb + half, by0)] + v[1:]
    c = [MOVE, LINE, LINE, LINE] + c[1:]
    shapes = [Shape(v, c, colour(fill), colour(edge), 0.28, z=20, cap="round")]
    # text: one compound path of rectangles
    tv, tcodes = [], []
    ox, oy = bx0 + pad_x, by0 + pad_y + th
    for (cc, rr, nc, nr) in merge_rects(bm):
        xa, xb = ox + cc * px, ox + (cc + nc) * px
        ya, yb = oy - (rr + nr) * px, oy - rr * px
        tv += [(xa, ya), (xb, ya), (xb, yb), (xa, yb), (xa, ya)]
        tcodes += [MOVE, LINE, LINE, LINE, CLOSE]
    if tv:
        shapes.append(Shape(tv, tcodes, colour(ink), "none", 0, z=21))
    return shapes, len(tcodes) // 5


def draw_halo(shapes, width, col="fmpaper"):
    """An outline of the given width (mm) around the whole figure, under it: every shape again, stroked
    wider in one colour. It keeps the dark outline of the figure visible on a dark background."""
    out = []
    for s in shapes:
        if not s.verts:
            continue
        lw = (s.lw if s.edge != "none" else 0.0) + 2 * width
        out.append(Shape(s.verts, s.codes, colour(col) if s.fill != "none" else "none", colour(col), lw,
                         z=-50, cap="round", clip=s.clip))
    return out


# ------------------------------------------------------------------ output
def bbox(shapes):
    """Bounding box (x0, y0, x1, y1) in mm of the shapes, with half the stroke width and the clip lines."""
    xs0, ys0, xs1, ys1 = [], [], [], []
    for s in shapes:
        if not s.verts:
            continue
        pad = s.lw / 2 if s.edge != "none" else 0
        xs = [x for x, _ in s.verts]
        ys = [y for _, y in s.verts]
        lo = min(ys) - pad
        if s.clip is not None:
            lo = max(lo, s.clip)
        xs0.append(min(xs) - pad)
        xs1.append(max(xs) + pad)
        ys0.append(lo)
        ys1.append(max(ys) + pad)
    return min(xs0), min(ys0), max(xs1), max(ys1)


def render(shapes, out, margin=0.25):
    """Write the shapes to out (PDF or SVG) at 1:1 in mm. Returns the width, the height and the bottom y."""
    import matplotlib
    matplotlib.use("Agg")
    matplotlib.rcParams["pdf.compression"] = 9
    matplotlib.rcParams["svg.fonttype"] = "none"
    matplotlib.rcParams["path.simplify"] = False
    import matplotlib.pyplot as plt
    from matplotlib.patches import PathPatch, Rectangle
    from matplotlib.path import Path

    x0, y0, x1, y1 = bbox(shapes)
    x0, y0, x1, y1 = x0 - margin, y0 - margin, x1 + margin, y1 + margin
    W, H = x1 - x0, y1 - y0
    fig = plt.figure(figsize=(W / 25.4, H / 25.4))
    ax = fig.add_axes([0, 0, 1, 1])
    ax.set_xlim(x0, x1)
    ax.set_ylim(y0, y1)
    ax.set_aspect("equal")
    ax.axis("off")
    pt = 72 / 25.4
    for s in sorted(shapes, key=lambda s: s.z):
        p = PathPatch(Path(s.verts, s.codes), facecolor=s.fill, edgecolor=s.edge,
                      linewidth=s.lw * pt if s.edge != "none" else 0, capstyle=s.cap, joinstyle="round",
                      alpha=s.alpha)
        ax.add_patch(p)
        if s.clip is not None:
            cr = Rectangle((x0, s.clip), W, y1 - s.clip, transform=ax.transData)
            p.set_clip_path(cr)
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    meta = {"Creator": None, "Producer": None} if out.endswith(".pdf") else None
    fig.savefig(out, transparent=True, metadata=meta)
    plt.close(fig)
    return W, H, y0


def check_out(path):
    """The absolute path of an output, or exit when it lies in the source tree. In a git repository
    generated files belong in build/ or outputs/ of its top folder (or outside the repository), and
    without git at least the style folder itself stays free of them."""
    ap = os.path.abspath(path)

    def inside(d):
        return ap.startswith(os.path.join(d, ""))

    if os.path.exists(os.path.join(REPO, ".git")):
        bad = inside(REPO) and not (inside(os.path.join(REPO, "build")) or inside(os.path.join(REPO, "outputs")))
    else:
        bad = inside(TEX)
    if bad:
        sys.exit("packet.py: %s is in the source tree, write to build/ (OUT_DIR or --outdir) instead" % path)
    return ap


def make(spec, out):
    """Draw one figure from a dict of options into out. The keys are those of the command line with
    underscores (pose, facing, scale, header, body, pack, prop, edge, cheeks, expression, plaster, say,
    bubble, wrap, px, lift, halo, halo_colour). Returns the width and height in mm, the number of text
    rectangles and, for sit and peek, the height of the edge above the bottom of the figure (else None)."""
    s = dict(spec)
    facing = s.get("facing", "right")
    if facing not in ("left", "right"):
        sys.exit("packet.py: facing must be left or right, got %r" % facing)
    shapes, info = draw_packet(pose=s.get("pose", "stand"),
                               header=s.get("header", "fmdial"), body=s.get("body", "fmpaper"),
                               pack=s.get("pack", "fmtrace"), prop=s.get("prop", "none"),
                               edge=float(s.get("edge", 0)), cheeks=bool(s.get("cheeks", True)),
                               expression=s.get("expression", "pose"), plaster=bool(s.get("plaster", False)))
    shapes, info = transform(shapes, info, float(s.get("scale", 1.0)), mirror=facing == "left")
    nrect = 0
    if s.get("say"):
        b, nrect = draw_bubble(s["say"], info["head"], facing == "right", side=s.get("bubble", "auto"),
                               wrap=int(s.get("wrap", 22)), px=float(s.get("px", 0.2)),
                               lift=float(s.get("lift", 2.0)))
        shapes += b
    if float(s.get("halo", 0)) > 0:
        shapes += draw_halo(shapes, float(s["halo"]), s.get("halo_colour", "fmpaper"))
    W, H, bottom = render(shapes, check_out(out))
    seat = info["seat"] if info["seat"] is not None else info["clip"]
    return W, H, nrect, None if seat is None else seat - bottom


def main():
    """Command line: one figure (-o), a batch (--batch) or the list of poses (--list)."""
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0],
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--pose", default="stand", help="one of: " + ", ".join(POSES))
    ap.add_argument("--facing", default="right", choices=("left", "right"))
    ap.add_argument("--scale", type=float, default=1.0, help="1 = about 18 mm tall standing")
    ap.add_argument("--header", default="fmdial", help="colour of the header band")
    ap.add_argument("--body", default="fmpaper", help="body fill colour")
    ap.add_argument("--pack", default="fmtrace", help="colour of the backpack")
    ap.add_argument("--prop", default="none", choices=PROPS)
    ap.add_argument("--edge", type=float, default=0.0, help="length of the ledge in mm for the sit and peek poses")
    ap.add_argument("--no-cheeks", action="store_true")
    ap.add_argument("--expression", default="pose", choices=tuple(EXPRESSIONS),
                    help="face: that of the pose, agitated (wide eyes, raised brows, tense mouth), nervous (a big "
                         "sweat drop, worried brows) or side-eye (narrowed eyes looking forward, lowered brows)")
    ap.add_argument("--plaster", action="store_true", help="two crossed plaster strips over the CRC")
    ap.add_argument("--say", help="text of the speech bubble (\\n breaks the line)")
    ap.add_argument("--bubble", default="auto", choices=("auto", "left", "right"),
                    help="side on which to draw the speech bubble (auto: the side the mascot faces)")
    ap.add_argument("--wrap", type=int, default=22, help="characters per line of the bubble")
    ap.add_argument("--px", type=float, default=0.2, help="font pixel size in mm (0.2 mm gives a 2.4 mm line height)")
    ap.add_argument("--halo", type=float, default=0.0,
                    help="width in mm of an outline around the whole figure (for dark backgrounds)")
    ap.add_argument("--halo-colour", default="fmpaper", help="colour of the outline")
    ap.add_argument("-o", "--output", help="PDF or SVG file")
    ap.add_argument("--batch", help="JSON file: a list of objects with the keys above and \"name\"")
    ap.add_argument("--outdir", default=None, help="folder of the batch outputs (default: $OUT_DIR/figures, see above)")
    ap.add_argument("--list", action="store_true", help="list the poses")
    a = ap.parse_args()
    if a.list:
        for p, d in POSES.items():
            print("%-10s eyes %-6s mouth %-6s %s" % (p, d["eyes"], d["mouth"],
                                                     " ".join(d.get("extras", ())) + (" sit" if d.get("sit") else "")
                                                     + (" peek" if d.get("peek") else "")))
        return
    if a.batch:
        outdir = a.outdir or os.path.join(DEFAULT_OUT, "figures")
        with open(a.batch, encoding="utf-8") as f:
            specs = json.load(f)
        for sp in specs:
            if "name" not in sp:
                sys.exit("packet.py: every entry of %s needs a \"name\"" % a.batch)
            out = os.path.join(outdir, sp["name"] + ("" if sp["name"].endswith((".pdf", ".svg")) else ".pdf"))
            W, H, n, seat = make(sp, out)
            print("packet  %-28s %5.1f x %5.1f mm%s%s" % (
                os.path.basename(out), W, H, ", %d text rectangles" % n if n else "",
                ", edge %.1f mm above the bottom" % seat if seat is not None else ""))
        return
    if not a.output:
        ap.error("give -o OUT.pdf or --batch SPEC.json")
    spec = dict(pose=a.pose, facing=a.facing, scale=a.scale, header=a.header, body=a.body,
                pack=a.pack, prop=a.prop, edge=a.edge, cheeks=not a.no_cheeks, expression=a.expression,
                plaster=a.plaster,
                say=a.say, bubble=a.bubble, wrap=a.wrap, px=a.px, halo=a.halo, halo_colour=a.halo_colour)
    W, H, n, seat = make(spec, a.output)
    print("packet  %s %.1f x %.1f mm%s" % (a.output, W, H,
                                          ", edge %.1f mm above the bottom" % seat if seat is not None else ""))


if __name__ == "__main__":
    main()
