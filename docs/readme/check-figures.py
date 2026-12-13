#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Compare the README drawings stored in the repository with a fresh build of their sources.

    check-figures.py <built dir> <committed dir>

Every readme-*.png of the built folder must exist in the committed folder with the same size and the
same pixels, and the committed folder must have no other readme-*.png. A pixel counts as different
when one of its channels differs by more than LEVELS of 255, and up to PIXELS such pixels are
allowed, so that a new version of the renderer does not fail the check, while one changed character
does. Run `make readme-figures` and commit the PNG files when it fails.
"""
import glob
import os
import sys

import numpy as np
from matplotlib import image

LEVELS = 24
PIXELS = 10


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    built_dir, repo_dir = sys.argv[1:]
    built = sorted(os.path.basename(f) for f in glob.glob(os.path.join(built_dir, "readme-*.png")))
    stored = sorted(os.path.basename(f) for f in glob.glob(os.path.join(repo_dir, "readme-*.png")))
    bad = 0
    if not built:
        sys.exit("check-figures: no readme-*.png in %s" % built_dir)
    for name in sorted(set(built) | set(stored)):
        if name not in stored:
            print("%s: missing in %s" % (name, repo_dir))
            bad += 1
            continue
        if name not in built:
            print("%s: stored in %s, but no page of readme-figures.tex makes it" % (name, repo_dir))
            bad += 1
            continue
        a = image.imread(os.path.join(built_dir, name))
        b = image.imread(os.path.join(repo_dir, name))
        if a.shape != b.shape:
            print("%s: size %s, a fresh build gives %s" % (name, b.shape[:2], a.shape[:2]))
            bad += 1
            continue
        diff = np.abs(a.astype(np.float64) - b.astype(np.float64)).reshape(a.shape[0], a.shape[1], -1)
        n = int((diff.max(axis=2) * 255.0 > LEVELS).sum())
        if n > PIXELS:
            print("%s: %d pixels differ from a fresh build" % (name, n))
            bad += 1
        else:
            print("%s: matches its source" % name)
    if bad:
        sys.exit("check-figures: the PNG files in %s are not a build of docs/readme. Run "
                 "'make readme-figures' and commit them." % repo_dir)


if __name__ == "__main__":
    main()
