#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Search a sync word for the linear burst PHY (src/phy/lphy.c).

The sync word is sent as pi/2-BPSK: symbol n is b[n] j^n, b[n] = +-1.
The receiver uses the word twice:
  - the detector correlates the products y[n] conj(y[n - 2]) of the
    matched filter output with their known signs p[n] = -b[n] b[n - 2];
  - the verify step and the equaliser training correlate with the symbols.
A good word has low side lobes of the aperiodic autocorrelation of p (the
detector) and of the symbols (timing, channel estimate).

The script draws random words, improves each by single bit flips, and
prints the best word with its side lobes.

  lphy_sync_search.py [--len 64] [--tries 3000] [--seed 1]
"""
import argparse

import numpy as np


def lobes(b):
    n = len(b)
    p = -b[2:] * b[:-2]
    s = b * (1j ** (np.arange(n) % 4))
    rp = np.correlate(p, p, "full")
    rs = np.correlate(s, s, "full")
    rp[len(p) - 1] = 0
    rs[n - 1] = 0
    return np.max(np.abs(rp)) / len(p), np.max(np.abs(rs)) / n


def cost(b):
    d, c = lobes(b)
    return max(d, c) + 0.1 * (d + c)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--len", type=int, default=64)
    ap.add_argument("--tries", type=int, default=3000)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    rng = np.random.default_rng(a.seed)
    best, best_c = None, 1e9
    for _ in range(a.tries):
        b = rng.choice([-1.0, 1.0], a.len)
        c = cost(b)
        improved = True
        while improved:
            improved = False
            for i in rng.permutation(a.len):
                b[i] = -b[i]
                c2 = cost(b)
                if c2 < c - 1e-12:
                    c = c2
                    improved = True
                else:
                    b[i] = -b[i]
        if c < best_c:
            best, best_c = b.copy(), c
    d, c = lobes(best)
    word = "".join("1" if x > 0 else "0" for x in best)
    print(word)
    print("detector side lobe %.3f (%.1f dB), symbol side lobe %.3f (%.1f dB)"
          % (d, 20 * np.log10(d), c, 20 * np.log10(c)))


if __name__ == "__main__":
    main()
