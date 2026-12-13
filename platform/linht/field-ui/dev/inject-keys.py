#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
Press keys of the LinHT keypad without a finger, for bench tests of the
field UI on the unit: writes input events into the evdev device of the
keypad. The kernel delivers an event written to /dev/input/eventN to
every reader of that device (input_inject_event), so the UI gets them
through its normal input path.

    inject-keys.py [--dev /dev/input/eventN] KEY [KEY...]

KEY: enter esc up down left right (P1, P2) star hash 0..9, side:SECONDS
(the side button held, KEY_O), ptt:SECONDS (the PTT held, KEY_P),
hold:KEY:SECONDS (a key of the matrix held, for example hold:enter:2.3),
sleep:SECONDS.

The keypad driver of the images before 2026-11-15 reports KEY_O and KEY_P
inverted (0 = pressed) and holds both as pressed at rest; the later one
reports 1 = pressed. Like the UI, the script takes the old driver when
both are pressed at rest (--inverted, --no-inverted to choose).
"""
import argparse
import fcntl
import os
import struct
import sys
import time

EV_SYN, EV_KEY, SYN_REPORT = 0, 1, 0
CODES = {"esc": 1, "1": 2, "2": 3, "3": 4, "4": 5, "5": 6, "6": 7, "7": 8, "8": 9,
         "9": 10, "0": 11, "enter": 28, "backslash": 43, "hash": 43, "star": 55,
         "up": 103, "left": 105, "right": 106, "down": 108, "p1": 105, "p2": 106}
KEY_O = 24
KEY_P = 25
FMT = "llHHi"


def find_dev(name="matrix-keypad"):
    base = "/sys/class/input"
    for d in sorted(os.listdir(base)):
        if d.startswith("event"):
            try:
                with open(os.path.join(base, d, "device", "name")) as f:
                    if f.read().strip() == name:
                        return "/dev/input/" + d
            except OSError:
                pass
    sys.exit("no %s device" % name)


def key_state(dev):
    """The key bits of the device (EVIOCGKEY), or None."""
    n = 96
    buf = bytearray(n)
    req = (2 << 30) | (n << 16) | (ord("E") << 8) | 0x18
    try:
        fd = os.open(dev, os.O_RDONLY | os.O_NONBLOCK)
    except OSError:
        return None
    try:
        fcntl.ioctl(fd, req, buf)
    except OSError:
        return None
    finally:
        os.close(fd)
    return buf


def guess_inverted(bits):
    def down(code):
        return bool(bits[code // 8] & (1 << (code % 8)))
    return bits is not None and down(KEY_O) and down(KEY_P)


def ev(fd, typ, code, value):
    t = time.time()
    os.write(fd, struct.pack(FMT, int(t), int((t % 1) * 1e6), typ, code, value))


def key(fd, code, value):
    ev(fd, EV_KEY, code, value)
    ev(fd, EV_SYN, SYN_REPORT, 0)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dev")
    ap.add_argument("--gap", type=float, default=0.4, help="s between keys")
    ap.add_argument("--inverted", action=argparse.BooleanOptionalAction,
                    help="KEY_O and KEY_P: 0 = pressed (default: from the "
                         "key state at rest)")
    ap.add_argument("keys", nargs="+")
    a = ap.parse_args()
    dev = a.dev or find_dev()
    inv = a.inverted
    if inv is None:
        inv = guess_inverted(key_state(dev))
    on, off = (0, 1) if inv else (1, 0)
    fd = os.open(dev, os.O_WRONLY)
    for k in a.keys:
        k = k.lower()
        if k.startswith("sleep:"):
            time.sleep(float(k[6:]))
            continue
        if k.startswith("side:") or k.startswith("ptt:"):
            # A release first, so that the press is a change for the
            # kernel, then the press and the release.
            code = KEY_O if k.startswith("side:") else KEY_P
            key(fd, code, off)
            time.sleep(0.05)
            key(fd, code, on)
            time.sleep(float(k.split(":", 1)[1]))
            key(fd, code, off)
        elif k.startswith("hold:"):
            _, name, sec = k.split(":")
            key(fd, CODES[name], 0)
            key(fd, CODES[name], 1)
            time.sleep(float(sec))
            key(fd, CODES[name], 0)
        elif k in CODES:
            # A release first: the kernel passes only changes of the key
            # state, and the keypad can hold a key as pressed since boot
            # (seen on the units: the first injected press was dropped).
            key(fd, CODES[k], 0)
            key(fd, CODES[k], 1)
            time.sleep(0.05)
            key(fd, CODES[k], 0)
        else:
            sys.exit("unknown key %r" % k)
        print("key", k, flush=True)
        time.sleep(a.gap)
    os.close(fd)


if __name__ == "__main__":
    main()
