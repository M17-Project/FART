#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Search a sync word for the FART burst PHY (src/phy/cgmsk.c).

The receiver uses the sync word twice:
  - the detector correlates the products y[n] conj(y[n - T]) of the matched
    filter output with the sign pattern of the word;
  - the verify step correlates the samples with the waveform of lead + sync.
A good word has low side lobes in both, also while the burst is only partly
in the window (burst start) and when data follows.

The script draws random balanced words, improves the best ones by single
bit flips, and prints the best word with its side lobes. The model is the
modulator of cgmsk.c (GMSK, BT 0.5, pulse of 3 symbols, k samples per
symbol, ramp of 2 symbols).

  sync_search.py [--len 48] [--k 3] [--tries 20000] [--seed 1]
"""
import argparse
import math

import numpy as np

GL, RAMP, LEAD = 3, 2, (1, -1)


def q_table(k, bt, fine=32):
    n = GL * k * fine + 1
    c = 2 * math.pi * bt / math.sqrt(math.log(2))
    t = (np.arange(1, n) - 0.5) / (fine * k) - GL / 2
    qf = np.vectorize(lambda x: 0.5 * math.erfc(x / math.sqrt(2)))
    g = qf(c * (t - 0.5)) - qf(c * (t + 0.5))
    acc = np.concatenate(([0.0], np.cumsum(g)))
    return 0.5 * acc / acc[-1], fine


def q_at(tab, fine, t):
    x = np.clip(t, 0, None) * fine
    i = np.minimum(x.astype(int), len(tab) - 2)
    fr = np.clip(x - i, 0, 1)
    return np.where(x >= len(tab) - 1, 0.5, tab[i] * (1 - fr) + tab[i + 1] * fr)


def c0(tab, fine, k, t):
    lk = GL * k
    v = np.ones_like(t, dtype=float)
    for i in range(GL):
        u = t + i * k
        v *= np.where(u <= lk, np.sin(math.pi * q_at(tab, fine, u)),
                      np.cos(math.pi * q_at(tab, fine, u - lk)))
    return np.where((t <= 0) | (t >= lk + k), 0.0, v)


def modulate(tab, fine, k, alpha, ramp_down=False):
    s = len(alpha)
    t = np.arange(s * k, dtype=float)
    ph = np.zeros(s * k)
    for m, a in enumerate(alpha):
        ph += a * q_at(tab, fine, t - m * k)
    w = np.where(t < RAMP * k, np.sin(0.5 * math.pi * t / (RAMP * k)) ** 2, 1.0)
    return w * np.exp(1j * math.pi * ph)


def side_lobes(tab, fine, k, mf, word, rng, ndata=4):
    n = len(word)
    pat = np.array(word, dtype=float)
    worst_det, worst_coh = 0.0, 0.0
    for _ in range(ndata):
        data = rng.choice([-1, 1], size=n + 8)
        alpha = np.concatenate((LEAD, word, data))
        x = np.concatenate((np.zeros((n + 4) * k), modulate(tab, fine, k, alpha)))
        y = np.convolve(x, mf[::-1])[: len(x)]
        d = y[k:] * np.conj(y[:-k])
        # detector output for every sample: sum of n products, symbol spaced
        c = np.zeros(len(d), dtype=complex)
        for i in range(n):
            sh = (n - 1 - i) * k
            c[sh:] += pat[i] * d[: len(d) - sh]
        a = np.abs(c)
        pk = int(np.argmax(a))
        lo = a.copy()
        lo[max(0, pk - k + 1): pk + k] = 0
        worst_det = max(worst_det, lo.max() / a[pk])
        # coherent correlation with the waveform of lead + sync
        ref = modulate(tab, fine, k, np.concatenate((LEAD, word, [1, 1, 1])))
        ref = ref[: (len(LEAD) + n) * k]
        cc = np.abs(np.correlate(x, ref, mode="valid")) / np.sum(np.abs(ref) ** 2)
        pk = int(np.argmax(cc))
        cc[max(0, pk - k + 1): pk + k] = 0
        worst_coh = max(worst_coh, cc.max())
    return worst_det, worst_coh


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--len", type=int, default=48)
    ap.add_argument("--k", type=int, default=3)
    ap.add_argument("--bt", type=float, default=0.5)
    ap.add_argument("--tries", type=int, default=20000)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--word", help="only score this sync word (a string of 0s and 1s)")
    a = ap.parse_args()
    rng = np.random.default_rng(a.seed)
    tab, fine = q_table(a.k, a.bt)
    j = np.arange((a.k + 1) // 2, (7 * a.k) // 2 + 1, dtype=float)
    mf = c0(tab, fine, a.k, j)
    mf /= np.sqrt(np.sum(mf ** 2))

    def score(w):
        r = np.random.default_rng(12345)  # same data for every word
        det, coh = side_lobes(tab, fine, a.k, mf, w, r)
        return max(det, coh), det, coh

    if a.word:
        w = np.array([1 if ch == "1" else -1 for ch in a.word])
        print("%s det %.3f coh %.3f" % (a.word, *score(w)[1:]))
        return
    best = None
    for _ in range(a.tries):
        w = rng.permutation(np.repeat([1, -1], a.len // 2))
        s = score(w)
        if best is None or s[0] < best[0][0]:
            best = (s, w)
    s, w = best
    improved = True
    while improved:
        improved = False
        for i in range(a.len):
            w2 = w.copy()
            w2[i] = -w2[i]
            if abs(int(w2.sum())) > 2:
                continue
            s2 = score(w2)
            if s2[0] < s[0]:
                s, w, improved = s2, w2, True
    word = "".join("1" if v > 0 else "0" for v in w)
    print("%s det %.3f coh %.3f sum %d" % (word, s[1], s[2], int(w.sum())))


if __name__ == "__main__":
    main()
