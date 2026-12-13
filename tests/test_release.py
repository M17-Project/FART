#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests of scripts/release.py in a throwaway git repository: the form and
the order of the release tags, the check that a tag is on master, the
release notes (hand-written and generated) and the files with SHA256SUMS."""
import hashlib
import importlib.util
import os
import shutil
import subprocess
import sys
import tempfile

# The test works in a repository of its own. Under a git hook or "git
# rebase -x" the environment names the repository of the caller
# (GIT_DIR, GIT_WORK_TREE, GIT_INDEX_FILE, ...), and "git init" and the
# commits of the test then went into that repository: no GIT_ variable
# of the caller reaches git here, neither through this file nor through
# scripts/release.py.
for k in [k for k in os.environ if k.startswith("GIT_")]:
    del os.environ[k]

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location(
    "release", os.path.join(HERE, "..", "scripts", "release.py"))
rel = importlib.util.module_from_spec(spec)
spec.loader.exec_module(rel)
fails = 0


def check(c, what):
    global fails
    if not c:
        fails += 1
        print("FAIL:", what)


def raises(f, *args):
    try:
        f(*args)
    except rel.Problem as e:
        return str(e)
    return None


for t in ("v2026.12.13", "v2026.12.13-1", "v2026.12.13-12", "v2027.01.01", "v2028.02.29"):
    check(rel.tag_key(t) is not None, "%s is a release tag" % t)
for t in ("2026.12.13", "v1.0", "v1.0.1", "v2026.12.13-0", "v2026.12.13-01", "v2026.1.13",
          "v2026.12.1", "v26.12.13", "v2026.13.01", "v2026.02.30", "v2027.02.29", "v2026.12.13-rc1",
          "v2026.12.13.1", "V2026.12.13", "v2026.12.13 "):
    check(rel.tag_key(t) is None, "%s is not a release tag" % t)
order = ["v2026.11.24", "v2026.12.12", "v2026.12.13", "v2026.12.13-1", "v2026.12.13-2",
         "v2026.12.13-10", "v2026.12.14", "v2027.01.01"]
check(sorted(reversed(order), key=rel.tag_key) == order, "order of the release tags")

base = tempfile.mkdtemp(prefix="fart-release-test-")
repo = os.path.join(base, "repo")
os.makedirs(os.path.join(repo, "docs", "releases"))
rel.TOP = repo
rel.NOTES_DIR = os.path.join(repo, "docs", "releases")


def git(*args):
    return subprocess.run(["git", "-C", repo] + list(args), check=True, capture_output=True,
                          text=True, env=dict(os.environ, GIT_AUTHOR_NAME="T", GIT_AUTHOR_EMAIL="t@t",
                                              GIT_COMMITTER_NAME="T", GIT_COMMITTER_EMAIL="t@t")
                          ).stdout.strip()


def commit(subject):
    git("commit", "-q", "--allow-empty", "-m", subject)
    return git("rev-parse", "HEAD")


git("init", "-q", "-b", "master")
commit("Initial commit")
git("tag", "v2026.11.24")
commit("Manual: describe the release")
commit("Installer: add the man command")
commit("fix a typo in the README")
commit("Manual: the man pages on the unit")
head = git("rev-parse", "HEAD")
git("update-ref", "refs/remotes/origin/master", head)
git("tag", "v2026.12.13")
git("checkout", "-q", "-b", "side")
side = commit("Field UI: an experiment")
git("tag", "v2026.12.14")

check(raises(rel.check_tag, "v2026.12.13", True) is None, "a tag on master passes")
e = raises(rel.check_tag, "v2026.12.14", True)
check(e is not None and "not on master" in e, "a tag beside master is refused: %r" % e)
e = raises(rel.check_tag, "v2026.12.1", False)
check(e is not None and "not a release tag" in e, "a tag with a one-digit day is refused: %r" % e)

check(rel.previous_tag("v2026.12.13", head) == "v2026.11.24", "previous tag")
check(rel.previous_tag("v2026.11.24", git("rev-parse", "v2026.11.24")) is None,
      "the first release has no previous tag")
git("tag", "v2026.11.24-1", head + "~2")
check(rel.previous_tag("v2026.12.13", head) == "v2026.11.24-1",
      "previous tag: a second release of the day")
git("tag", "-d", "v2026.11.24-1")
git("tag", "v1.0", head + "~1")
check(rel.previous_tag("v2026.12.13", head) == "v2026.11.24", "previous tag: a tag of another form is no release")
git("tag", "-d", "v1.0")

text = rel.notes("v2026.12.13", head, ["a.run", "b.pdf"])
check("changes since the release v2026.11.24" in text, "generated notes name the previous tag")
check("### Installer\n\n- Add the man command\n\n### Manual\n\n- Describe the release\n"
      "- The man pages on the unit\n\n### Other\n\n- Fix a typo in the README\n" in text,
      "generated notes are grouped by prefix: %r" % text)
check(text.endswith("commit %s. The checksums of the files a.run, b.pdf are in SHA256SUMS.\n"
                    % head[:7]), "notes end with the commit and the files: %r" % text)
first = rel.notes("v2026.11.24", git("rev-parse", "v2026.11.24"), ["a.run"])
check(first.startswith("This is the first release of FART."), "notes of a first release")
with open(os.path.join(rel.NOTES_DIR, "v2026.12.13.md"), "w") as f:
    f.write("Written by hand.\n\n\n")
text = rel.notes("v2026.12.13", head, ["a.run"])
check(text.startswith("Written by hand.\n\nThe release was built from the commit %s." % head[:7]),
      "a file in docs/releases replaces the generated list: %r" % text)

# The files: the artifacts of the run in subdirectories, as
# actions/download-artifact puts them.
src = os.path.join(base, "artifacts")
short = head[:7]
files = {"fart-linht-revC/fart-linht-revC-v2026.12.13-%s-aarch64.run" % short: b"run",
         "fart-rpi-sx1255/fart-rpi-sx1255-v2026.12.13-%s-aarch64.run" % short: b"rpi",
         "fart-getting-started/fart-getting-started.pdf": b"guide",
         "fart-operator-manual/fart-operator-manual.pdf": b"manual",
         "fart-operator-manual/man/man8/fartd.8": b"man",
         "fart-brand/fart-brand.pdf": b"brand",
         "fart-brand/fart-sticker.pdf": b"sticker"}
for p, data in files.items():
    os.makedirs(os.path.dirname(os.path.join(src, p)), exist_ok=True)
    with open(os.path.join(src, p), "wb") as f:
        f.write(data)
out = os.path.join(base, "out")
names = rel.assemble("v2026.12.13", head, src, out, os.path.join(base, "notes.md"))
want = ["fart-linht-revC-v2026.12.13-%s-aarch64.run" % short,
        "fart-rpi-sx1255-v2026.12.13-%s-aarch64.run" % short,
        "fart-getting-started-v2026.12.13.pdf", "fart-operator-manual-v2026.12.13.pdf", "fart-brand-v2026.12.13.pdf"]
check(names == want, "release files: %r" % names)
check(sorted(os.listdir(out)) == sorted(want + ["SHA256SUMS"]), "only these in the output")
with open(os.path.join(out, "SHA256SUMS")) as f:
    sums = f.read()
check(sums == "".join("%s  %s\n" % (hashlib.sha256(d).hexdigest(), n) for n, d in sorted(
    [(want[0], b"run"), (want[1], b"rpi"), (want[2], b"guide"), (want[3], b"manual"),
     (want[4], b"brand")])),
    "SHA256SUMS: %r" % sums)
with open(os.path.join(base, "notes.md")) as f:
    check(want[0] in f.read(), "notes list the files")

e = raises(rel.assemble, "v2026.12.14", side, src, os.path.join(base, "out2"),
           os.path.join(base, "n2.md"))
check(e is not None and "the version of the build is not v2026.12.14-" in e,
      "an installer of another version is refused: %r" % e)
os.remove(os.path.join(src, "fart-brand/fart-brand.pdf"))
e = raises(rel.assemble, "v2026.12.13", head, src, os.path.join(base, "out3"),
           os.path.join(base, "n3.md"))
check(e is not None and "fart-brand.pdf: 0 files" in e, "a missing file is refused: %r" % e)

shutil.rmtree(base)
if fails:
    print("%d failure(s)" % fails)
    sys.exit(1)
print("test_release: all passed")
