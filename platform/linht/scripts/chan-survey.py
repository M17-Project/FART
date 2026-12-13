#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Channel occupancy from an I/Q capture (complex float32, fartctl iqtap).

Use it before the first transmission on a frequency: capture a few minutes
and look at the power in each channel of the raster.

    fartctl iqtap /tmp/cap.cf32 360000000 cf32    # 180 s at 250 kS/s
    chan-survey.py /tmp/cap.cf32 --rate 250000 --center 438100000 \
        --lo 438025000 --hi 438175000 --raster 25000

For each channel the script prints the mean power, the highest power of
one time slice (default 100 ms) and the share of slices that are more than
6 dB above the median of the channel (activity). Power is in dBFS (full
scale = 1.0); the tool does not know the gain of the receiver.
"""
import argparse
import json
import sys

import numpy as np


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("file")
    ap.add_argument("--rate", type=float, required=True, help="sample rate, S/s")
    ap.add_argument("--center", type=float, required=True, help="carrier, Hz")
    ap.add_argument("--lo", type=float, help="lower edge of the span, Hz")
    ap.add_argument("--hi", type=float, help="upper edge of the span, Hz")
    ap.add_argument("--raster", type=float, default=25000.0, help="channel width, Hz")
    ap.add_argument("--nfft", type=int, default=4096)
    ap.add_argument("--slice", type=float, default=0.1, help="time slice, s")
    ap.add_argument("--dc-guard", type=float, default=500.0,
                    help="ignore +- this many Hz around the carrier (DC, own LO)")
    ap.add_argument("--json", help="write the result to this file")
    a = ap.parse_args()

    lo = a.lo if a.lo else a.center - a.rate / 2
    hi = a.hi if a.hi else a.center + a.rate / 2
    nfft = a.nfft
    win = np.hanning(nfft).astype(np.float32)
    wpow = float(np.sum(win ** 2))
    freqs = a.center + np.fft.fftshift(np.fft.fftfreq(nfft, 1.0 / a.rate))
    guard = np.abs(freqs - a.center) <= a.dc_guard
    per_slice = max(1, int(a.slice * a.rate / nfft))

    edges = np.arange(lo, hi - 1.0, a.raster)
    masks = [(freqs >= e) & (freqs < e + a.raster) & ~guard for e in edges]
    slices = [[] for _ in edges]
    psd_sum = np.zeros(nfft)
    psd_max = np.zeros(nfft)
    nseg = 0
    peak = 0.0

    with open(a.file, "rb") as f:
        while True:
            raw = np.fromfile(f, dtype=np.complex64, count=nfft * per_slice)
            if raw.size < nfft * per_slice:
                break
            peak = max(peak, float(np.max(np.abs(raw))))
            x = raw.reshape(per_slice, nfft) * win
            # power per bin, so that the sum over bins is the power in dBFS
            p = np.abs(np.fft.fftshift(np.fft.fft(x, axis=1), axes=1)) ** 2
            p = p.mean(axis=0) / (wpow * nfft)
            psd_sum += p
            psd_max = np.maximum(psd_max, p)
            nseg += 1
            for i, m in enumerate(masks):
                slices[i].append(float(p[m].sum()))
    if nseg == 0:
        sys.exit("capture too short")

    def db(v):
        return 10.0 * np.log10(max(v, 1e-20))

    bin_hz = a.rate / nfft
    psd = psd_sum / nseg
    inspan = (freqs >= lo) & (freqs < hi) & ~guard
    floor_bin = float(np.median(psd[inspan]))
    out = {
        "file": a.file, "rate": a.rate, "center_hz": a.center,
        "span_hz": [lo, hi], "seconds": nseg * per_slice * nfft / a.rate,
        "slice_s": per_slice * nfft / a.rate, "peak_dbfs": db(peak ** 2),
        "noise_floor_dbfs_per_hz": db(floor_bin / bin_hz),
        "channels": [],
    }
    print("capture %.1f s, %d slices of %.0f ms, peak sample %.1f dBFS" %
          (out["seconds"], nseg, 1e3 * out["slice_s"], out["peak_dbfs"]))
    print("noise floor (median bin of the span): %.1f dBFS/Hz" %
          out["noise_floor_dbfs_per_hz"])
    print("%-22s %10s %10s %10s %9s" % ("channel (Hz)", "mean dBFS",
                                        "median", "max slice", "active %"))
    for i, e in enumerate(edges):
        s = np.array(slices[i])
        med = float(np.median(s))
        act = 100.0 * float(np.mean(s > 4.0 * med))
        ch = {"lo_hz": float(e), "hi_hz": float(e + a.raster),
              "mean_dbfs": db(s.mean()), "median_dbfs": db(med),
              "max_slice_dbfs": db(s.max()), "active_pct": act}
        out["channels"].append(ch)
        print("%10.0f-%-10.0f %10.1f %10.1f %10.1f %9.2f" %
              (e, e + a.raster, ch["mean_dbfs"], ch["median_dbfs"],
               ch["max_slice_dbfs"], act))
    # strongest narrow lines: bins far above the floor in the mean spectrum
    strong = np.where(inspan & (psd > 10.0 * floor_bin))[0]
    out["lines"] = [{"hz": float(freqs[k]), "dbfs": db(float(psd[k]))}
                    for k in strong[np.argsort(psd[strong])[::-1][:10]]]
    for ln in out["lines"]:
        print("line %.0f Hz: %.1f dBFS in %.0f Hz" % (ln["hz"], ln["dbfs"], bin_hz))
    if not out["lines"]:
        print("no spectral line more than 10 dB above the floor")
    if a.json:
        with open(a.json, "w") as jf:
            json.dump(out, jf, indent=1)


if __name__ == "__main__":
    main()
