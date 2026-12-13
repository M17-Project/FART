#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
check-core-independent: the core (src/ and include/) stays independent of
the hardware. Board support lives in platform/<board>/ (platform/README.md),
and the core never includes, links or names anything from there.

    check-core-independent.py [SOURCE_DIR]     check the tree (default: ..)
    check-core-independent.py --self-test      check the checker

Two rules, for every file under src/ and include/:

1. Never, not even in a comment or a string: a path into platform/, a
   header or library that only a board has (liblinht-ctrl, libsx1255,
   libgpiod, the charger lease, raylib), a program or library of a
   platform (fart-linht-ctl, patest, the field UI), or a part number of
   a board (GRF5604, BQ25792, i.MX93, LG77L).
2. In the code itself (C and CMake, without comments and strings): no
   name with "linht" in it.

Comments and messages may still name a board as an example ("on LinHT:
stop the stock linht-zmq-proxy"), because the check examines the code and excludes
comments and strings.
Python 3 standard library only. Exit status 0 = clean, 1 = violations.
"""
import os
import re
import sys
import tempfile

FORBIDDEN = [
    (r"\bplatform/", "path into platform/"),
    (r"liblinht|linht[-_]ctrl", "liblinht-ctrl (board library)"),
    (r"libsx1255|[<\"]sx1255\.h[>\"]", "libsx1255 (board library)"),
    (r"\bgpiod\b|libgpiod", "libgpiod (board library)"),
    (r"linht[-_]charger|linht-chargerd", "charger lease (platform code)"),
    (r"\braylib\b", "raylib (field UI)"),
    (r"fart-linht-ctl|fart-pa-test|fart-pa-safe|\bpatest\b",
     "program of a platform"),
    (r"field[-_]ui", "field UI (platform code)"),
    (r"\bgrf5604\b|\bbq25792\b|\bi\.?mx ?93\b|\blg77l\b",
     "part number of a board"),
]
FORBIDDEN = [(re.compile(p, re.I), why) for p, why in FORBIDDEN]

LINHT = re.compile(r"linht", re.I)

C_EXT = (".c", ".h")


def strip_c(text):
    """C source without comments and without the text of string and
    character literals (newlines kept, so line numbers stay)."""
    out = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append("".join(ch if ch == "\n" else " " for ch in text[i:j]))
            i = j
        elif text.startswith("//", i):
            j = text.find("\n", i)
            j = n if j < 0 else j
            i = j
        elif c in "\"'":
            j = i + 1
            while j < n and text[j] != c and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            out.append(c + c)
            i = j + 1
        else:
            out.append(c)
            i += 1
    return "".join(out)


def strip_cmake(text):
    """CMake code without comments and quoted arguments."""
    out = []
    for line in text.split("\n"):
        res, q, k = [], False, 0
        while k < len(line):
            ch = line[k]
            if q:
                if ch == "\\":
                    k += 1
                elif ch == '"':
                    q = False
                    res.append('""')
            elif ch == '"':
                q = True
            elif ch == "#":
                break
            else:
                res.append(ch)
            k += 1
        out.append("".join(res))
    return "\n".join(out)


def check_file(path, rel, problems):
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            text = f.read()
    except OSError as e:
        problems.append("%s: %s" % (rel, e))
        return
    for no, line in enumerate(text.split("\n"), 1):
        for rx, why in FORBIDDEN:
            if rx.search(line):
                problems.append("%s:%d: %s: %s" % (rel, no, why, line.strip()))
    name = os.path.basename(path)
    if name.endswith(C_EXT):
        code, tok = strip_c(text), re.compile(r"[A-Za-z_]\w*")
    elif name == "CMakeLists.txt" or name.endswith(".cmake"):
        code, tok = strip_cmake(text), re.compile(r"[A-Za-z0-9_.+-]+")
    else:
        return
    for no, line in enumerate(code.split("\n"), 1):
        for m in tok.finditer(line):
            t = m.group(0)
            if LINHT.search(t):
                problems.append("%s:%d: board name in the code: %s"
                                % (rel, no, t))


def check_tree(root):
    problems = []
    for top in ("src", "include"):
        base = os.path.join(root, top)
        if not os.path.isdir(base):
            problems.append("%s/: not found in %s" % (top, root))
            continue
        for d, dirs, files in os.walk(base):
            dirs.sort()
            for f in sorted(files):
                p = os.path.join(d, f)
                check_file(p, os.path.relpath(p, root), problems)
    return problems


def self_test():
    cases = {
        # file: (content, expected number of problems)
        "src/a/ok.c": ('/* on LinHT: stop linht-zmq-proxy */\n'
                       '#include "fart/radio.h"\n'
                       'static const char *m = "LinHT handheld";\n'
                       'int f(void) { return fart_radio_alsa_open(0) '
                       '!= 0; }\n', 0),
        "src/a/inc.c": ('#include "../../platform/linht/ctl/x.h"\n', 1),
        "src/a/lib.c": ('#include <liblinht-ctrl.h>\n', 2),
        "src/a/ident.c": ('static int linht_pa_on;\n', 1),
        "src/a/part.h": ('/* GRF5604 bias */\n', 1),
        "src/a/CMakeLists.txt": ('# alsa backend, as on LinHT\n'
                                 'target_sources(x PRIVATE alsa.c)\n'
                                 'set(D "LinHT ALSA")\n'
                                 'target_sources(x PRIVATE linht_hwd.c)\n'
                                 'target_link_libraries(x linht_charger)\n',
                                 3),
        "include/fart/x.h": ('#include "field_ui.h"\n', 1),
    }
    with tempfile.TemporaryDirectory() as root:
        for rel, (content, _) in cases.items():
            p = os.path.join(root, rel)
            os.makedirs(os.path.dirname(p), exist_ok=True)
            with open(p, "w") as f:
                f.write(content)
        problems = check_tree(root)
    bad = 0
    for rel, (_, want) in cases.items():
        got = sum(1 for p in problems if p.startswith(rel + ":"))
        if got != want:
            print("self-test: %s: %d problems, expected %d" % (rel, got, want))
            bad += 1
    for p in problems:
        print("  " + p)
    print("self-test: %s" % ("FAIL" if bad else "ok"))
    return 1 if bad else 0


def main(argv):
    if len(argv) > 1 and argv[1] == "--self-test":
        return self_test()
    root = argv[1] if len(argv) > 1 else os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "..")
    problems = check_tree(root)
    for p in problems:
        print(p)
    if problems:
        print("core depends on a board: %d problem(s); board code belongs "
              "in platform/<board>/ (platform/README.md)" % len(problems))
        return 1
    print("core is board independent")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
