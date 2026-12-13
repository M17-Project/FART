#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The files and the text of a FART release (CONTRIBUTING.md, "Releases").

A release is a tag vYYYY.MM.DD on master, the date of the release, and a
second release of the same day is vYYYY.MM.DD-1, then -2 and so on, for
example v2026.12.13 and v2026.12.13-1. The job release of .github/workflows/ci.yml
runs this script after the jobs that build the files.

  release.py check TAG [--on-master]
      TAG has the form of a release tag. With --on-master the commit of the
      tag must also be on origin/master.

  release.py assemble TAG --commit SHA --from DIR --out DIR --notes FILE
      Take the files of ASSETS from DIR (the artifacts of the run, searched
      in all subdirectories), copy them to the output directory under their
      release names, write SHA256SUMS there and the release notes to FILE.

The release notes are docs/releases/TAG.md when that file exists. Otherwise
they list the commit subjects since the previous release, grouped by the
prefix before the colon ("Manual: ..."). A line with the commit and the
files is added at the end in both cases.
"""
import argparse
import datetime
import glob
import hashlib
import os
import re
import shutil
import subprocess
import sys

TOP = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
NOTES_DIR = os.path.join(TOP, "docs", "releases")
# A real date with two-digit month and day, and no -0: v2026.12.13 is the
# only name of the first release of that day.
TAG_RE = re.compile(r"^v([0-9]{4})\.([0-9]{2})\.([0-9]{2})(?:-([1-9][0-9]*))?$")

# The files of a release: the name in the artifacts of the run (a glob) and
# the name in the release, with {tag} and {commit} filled in. A new document
# is one more line here.
ASSETS = [
    ("fart-linht-revC-*-aarch64.run", "fart-linht-revC-{tag}-{commit}-aarch64.run"),
    ("fart-rpi-sx1255-*-aarch64.run", "fart-rpi-sx1255-{tag}-{commit}-aarch64.run"),
    ("fart-getting-started.pdf", "fart-getting-started-{tag}.pdf"),
    ("fart-operator-manual.pdf", "fart-operator-manual-{tag}.pdf"),
    ("fart-brand.pdf", "fart-brand-{tag}.pdf"),
]


class Problem(Exception):
    pass


def tag_key(tag):
    """(YEAR, MONTH, DAY, N) of a release tag, for the order of releases, or None."""
    m = TAG_RE.match(tag)
    if not m:
        return None
    try:
        datetime.date(int(m.group(1)), int(m.group(2)), int(m.group(3)))
    except ValueError:
        return None
    return (int(m.group(1)), int(m.group(2)), int(m.group(3)), int(m.group(4) or 0))


def git(*args):
    return subprocess.run(["git", "-C", TOP] + list(args), check=True,
                          stdout=subprocess.PIPE, universal_newlines=True).stdout


def check_tag(tag, on_master):
    if tag_key(tag) is None:
        raise Problem("%s is not a release tag: vYYYY.MM.DD with a real date, or "
                      "vYYYY.MM.DD-N with N from 1 for another release of the same day" % tag)
    if on_master:
        commit = git("rev-parse", tag + "^{commit}").strip()
        r = subprocess.run(["git", "-C", TOP, "merge-base", "--is-ancestor", commit,
                            "origin/master"])
        if r.returncode != 0:
            raise Problem("the commit %s of %s is not on master: a release is tagged on master"
                          % (commit[:7], tag))


def previous_tag(tag, commit):
    """The newest release tag before TAG among the ancestors of COMMIT."""
    key = tag_key(tag)
    older = [t for t in git("tag", "--merged", commit).split()
             if t != tag and tag_key(t) is not None and tag_key(t) < key]
    return max(older, key=tag_key) if older else None


def changes(prev, commit):
    """The commit subjects of PREV..COMMIT as Markdown, grouped by prefix."""
    groups = {}
    for subject in git("log", "--no-merges", "--reverse", "--format=%s",
                       "%s..%s" % (prev, commit)).splitlines():
        m = re.match(r"^([A-Za-z][\w .+/-]{0,24}): (.+)$", subject)
        name, text = (m.group(1), m.group(2)) if m else ("Other", subject)
        groups.setdefault(name, []).append(text[0].upper() + text[1:])
    out = []
    for name in sorted(groups, key=lambda n: (n == "Other", n.lower())):
        out.append("### %s\n" % name)
        out += ["- %s" % t for t in groups[name]]
        out.append("")
    return "\n".join(out)


def notes(tag, commit, files):
    path = os.path.join(NOTES_DIR, tag + ".md")
    if os.path.isfile(path):
        with open(path, encoding="utf-8") as f:
            text = f.read().rstrip() + "\n"
    else:
        prev = previous_tag(tag, commit)
        if prev:
            text = ("These are the changes since the release %s, as the commit subjects "
                    "list them.\n\n%s" % (prev, changes(prev, commit)))
        else:
            text = "This is the first release of FART.\n"
    text += ("\nThe release was built from the commit %s. The checksums of the files %s are "
             "in SHA256SUMS.\n" % (commit[:7], ", ".join(files)))
    return text


def assemble(tag, commit, src, out, notes_path):
    check_tag(tag, False)
    short = commit[:7]
    os.makedirs(out, exist_ok=True)
    names = []
    for pattern, name in ASSETS:
        found = sorted(set(glob.glob(os.path.join(src, "**", pattern), recursive=True)))
        if len(found) != 1:
            raise Problem("%s: %d files in %s, expected one" % (pattern, len(found), src))
        name = name.format(tag=tag, commit=short)
        if "*" in pattern and os.path.basename(found[0]) != name:
            raise Problem("%s is not %s: the version of the build is not %s-%s"
                          % (os.path.basename(found[0]), name, tag, short))
        shutil.copyfile(found[0], os.path.join(out, name))
        names.append(name)
    with open(os.path.join(out, "SHA256SUMS"), "w") as f:
        for name in sorted(names):
            with open(os.path.join(out, name), "rb") as fh:
                f.write("%s  %s\n" % (hashlib.sha256(fh.read()).hexdigest(), name))
    with open(notes_path, "w", encoding="utf-8") as f:
        f.write(notes(tag, commit, names))
    return names


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("check")
    c.add_argument("tag")
    c.add_argument("--on-master", action="store_true")
    a = sub.add_parser("assemble")
    a.add_argument("tag")
    a.add_argument("--commit", required=True)
    a.add_argument("--from", dest="src", required=True)
    a.add_argument("--out", required=True)
    a.add_argument("--notes", required=True)
    args = ap.parse_args()
    try:
        if args.cmd == "check":
            check_tag(args.tag, args.on_master)
            print("release.py: %s is a release tag" % args.tag)
        else:
            for name in assemble(args.tag, args.commit, args.src, args.out, args.notes):
                print("release.py: %s" % name)
    except (Problem, subprocess.CalledProcessError) as e:
        print("release.py: %s" % e, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
