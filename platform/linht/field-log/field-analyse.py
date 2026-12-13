#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
field-analyse: combine the field logs of two or more LinHT units and plot
the link measurements against distance. The script uses only the Python 3
standard library and writes the SVG figures itself, so matplotlib is not
needed.

    field-analyse.py SESSION_DIR [SESSION_DIR...] -o OUT_DIR
        [--fixed CALLSIGN=LAT,LON] [--profile 1 --tx-dbm 20]

SESSION_DIR is one /var/lib/fart-field/<UTC>-<CALL>/ directory copied from
a unit (meta.json, samples.jsonl, frames.jsonl, events.jsonl).

The steps:
  1. Clock: the LinHT has no RTC sync in the field. For each session the
     offset GNSS UTC - system time is the median over all samples with GNSS
     time; all times of the session are corrected by it.
  2. Distance: for each sample of unit X and each neighbour Y in it, the
     GNSS position of Y nearest in time (within --max-skew s) gives the
     great-circle (haversine) distance. --fixed gives a position to a unit
     without a fix (for example a base on a table indoors).
  3. For each sample and each directed link from Y to X: the RSSI, SNR and
     CFO of the neighbour table, the frame count (n) and the CRC errors of
     the monitor records from Y together with their SNR, EVM and CFO, and
     from the counter deltas of X the test MSDUs received and lost (loss),
     the goodput, the echo RTT and the MAC retries.
  4. Output in OUT_DIR: link.csv (one row per sample and link),
     events.csv (all events with the distance at that time), summary.md
     (table by distance bin) and SVG plots against distance. With
     --profile and --tx-dbm the link budget prediction of link_budget.py
     is drawn over the SNR plot.
"""
import argparse
import csv
import importlib.util
import json
import math
import os
import statistics
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
EARTH_R_M = 6371008.8   # mean Earth radius (IUGG)


def haversine_m(lat1, lon1, lat2, lon2):
    """Great-circle distance in metres on a sphere of radius EARTH_R_M."""
    p1, p2 = math.radians(lat1), math.radians(lat2)
    dp, dl = p2 - p1, math.radians(lon2 - lon1)
    a = math.sin(dp / 2) ** 2 + math.cos(p1) * math.cos(p2) * math.sin(dl / 2) ** 2
    return 2 * EARTH_R_M * math.asin(min(1.0, math.sqrt(a)))


def read_jsonl(path):
    """Read a JSON-lines file. A line cut by a power loss (normally the
    last one) is skipped and counted."""
    out, bad = [], 0
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            for ln in f:
                ln = ln.strip()
                if not ln:
                    continue
                try:
                    out.append(json.loads(ln))
                except ValueError:
                    bad += 1
    except FileNotFoundError:
        pass
    return out, bad


def parse_iso(s):
    import datetime
    if not s:
        return None
    try:
        return datetime.datetime.fromisoformat(s.replace("Z", "+00:00")).timestamp()
    except ValueError:
        return None


class Session:
    def __init__(self, path):
        self.path = os.path.realpath(path)    # "current" is a symlink
        try:
            with open(os.path.join(path, "meta.json")) as f:
                self.meta = json.load(f)
        except (OSError, ValueError):
            self.meta = {}
        self.samples, self.bad = read_jsonl(os.path.join(path, "samples.jsonl"))
        self.samples = [s for s in self.samples if s.get("type") == "sample"]
        self.events, b2 = read_jsonl(os.path.join(path, "events.jsonl"))
        self.frames, b3 = read_jsonl(os.path.join(path, "frames.jsonl"))
        self.bad += b2 + b3
        self.callsign = (self.meta.get("callsign") or
                         os.path.basename(self.path).split("-", 1)[-1])
        offs = [s["gnss"]["utc_ts"] - s["t"] for s in self.samples
                if (s.get("gnss") or {}).get("utc_ts") and s["gnss"]["utc_ts"] > 1.5e9]
        self.offset = statistics.median(offs) if offs else 0.0
        self.has_gnss_time = bool(offs)
        self.fixes = [(s["t"] + self.offset, s["gnss"]["lat"], s["gnss"]["lon"])
                      for s in self.samples
                      if (s.get("gnss") or {}).get("fix") and s["gnss"].get("lat") is not None]
        self.fixed = None

    def position(self, t, max_skew):
        if self.fixed:
            return self.fixed
        best = None
        for ft, la, lo in self.fixes:
            dt = abs(ft - t)
            if dt <= max_skew and (best is None or dt < best[0]):
                best = (dt, la, lo)
        return (best[1], best[2]) if best else None

    def address(self):
        for s in self.samples:
            a = ((s.get("fartd") or {}).get("status") or {}).get("address")
            if a:
                return str(a).lower()
        return None


def delta(cur, prev, *keys):
    """Counter difference, None if missing or reset (fartd restarted)."""
    try:
        c, p = cur, prev
        for k in keys:
            c, p = c[k], p[k]
        d = c - p
        return d if d >= 0 else None
    except (KeyError, TypeError):
        return None


def link_rows(sessions, max_skew):
    by_call = {s.callsign.upper(): s for s in sessions}
    rows = []
    for x in sessions:
        prev = None
        for s in x.samples:
            t = s["t"] + x.offset
            fd = s.get("fartd") or {}
            dt = (s["t"] - prev["t"]) if prev else None
            pfd = (prev.get("fartd") or {}) if prev else {}
            test_rx = delta(fd, pfd, "test", "rx")
            test_lost = delta(fd, pfd, "test", "rx_lost")
            rx_bytes = delta(fd, pfd, "test", "rx_bytes")
            echo_n = delta(fd, pfd, "test", "echo_rx")
            rtt = None
            if echo_n:
                try:
                    rtt = ((fd["test"]["rtt_avg_ms"] * fd["test"]["echo_rx"] -
                            pfd["test"]["rtt_avg_ms"] * pfd["test"]["echo_rx"]) / echo_n)
                except (KeyError, TypeError):
                    rtt = None
            sent = delta(fd, pfd, "mac", "msdu_sent")
            retry = delta(fd, pfd, "mac", "tx_retry")
            px = x.position(t, max_skew)
            for nb in fd.get("neighbours") or []:
                call = str(nb.get("callsign") or "-").upper()
                y = by_call.get(call)
                py = y.position(t, max_skew) if y else None
                dist = haversine_m(px[0], px[1], py[0], py[1]) if px and py else None
                addr = str(nb.get("addr", "")).lower()
                mon = (s.get("rx") or {}).get(addr, {})
                pnb = None
                for q in pfd.get("neighbours") or []:
                    if str(q.get("addr", "")).lower() == addr:
                        pnb = q
                nb_rx = delta(nb, pnb, "rx_frames") if pnb else None
                nb_retry = delta(nb, pnb, "tx_retry") if pnb else None
                rows.append({
                    "utc_ts": round(t, 3), "rx": x.callsign, "tx": call,
                    "distance_m": round(dist, 1) if dist is not None else None,
                    "rssi": nb.get("rssi_db", nb.get("rssi_dbfs")),
                    "snr_db": nb.get("snr_db"), "cfo_hz": nb.get("cfo_hz"),
                    "last_heard_s": nb.get("last_heard_s"),
                    "mon_n": mon.get("n"), "mon_crc_bad": mon.get("crc_bad"),
                    "mon_snr_db": mon.get("snr_mean"), "mon_evm_db": mon.get("evm_mean"),
                    "mon_cfo_hz": mon.get("cfo_mean"), "mon_rssi": mon.get("rssi_mean"),
                    "nb_rx_frames": nb_rx, "nb_tx_retry": nb_retry,
                    "test_rx": test_rx, "test_lost": test_lost,
                    "loss": (test_lost / (test_rx + test_lost))
                    if test_rx is not None and test_lost is not None and test_rx + test_lost
                    else None,
                    "goodput_bps": (8 * rx_bytes / dt) if rx_bytes is not None and dt else None,
                    "rtt_ms": round(rtt, 1) if rtt is not None else None,
                    "retry_per_msdu": (retry / sent) if sent and retry is not None else None,
                    "vbat_v": (s.get("battery") or {}).get("vbat_v"),
                })
            prev = s
    rows.sort(key=lambda r: r["utc_ts"])
    return rows


def event_rows(sessions, max_skew):
    out = []
    others = {s.callsign: s for s in sessions}
    for x in sessions:
        for e in x.events:
            t = parse_iso(e.get("time"))
            if t is None:
                continue
            t += x.offset
            px = x.position(t, max_skew)
            dists = {}
            for c, y in others.items():
                if y is x:
                    continue
                py = y.position(t, max_skew)
                if px and py:
                    dists[c] = round(haversine_m(px[0], px[1], py[0], py[1]), 1)
            r = {"utc_ts": round(t, 3), "unit": x.callsign, "src": e.get("src"),
                 "type": e.get("type"), "distances_m": json.dumps(dists),
                 "data": json.dumps({k: v for k, v in e.items()
                                     if k not in ("time", "src", "type")})}
            out.append(r)
    out.sort(key=lambda r: r["utc_ts"])
    return out


# --------------------------------------------------------------- SVG


def svg_plot(path, title, xlabel, ylabel, series, lines=(), logx=True):
    """series: [(label, [(x, y)...])], lines: [(label, [(x, y)...])]."""
    W, H, L, R, T, B = 720, 440, 70, 20, 40, 50
    pts = [p for _, s in list(series) + list(lines) for p in s
           if p[0] is not None and p[1] is not None and (not logx or p[0] > 0)]
    with open(path, "w") as f:
        f.write('<svg xmlns="http://www.w3.org/2000/svg" width="%d" height="%d" '
                'font-family="sans-serif" font-size="12">\n' % (W, H))
        f.write('<rect width="100%" height="100%" fill="white"/>\n')
        f.write('<text x="%d" y="22" font-size="14">%s</text>\n' % (L, title))
        if not pts:
            f.write('<text x="%d" y="%d">no data</text></svg>\n' % (L, H // 2))
            return
        fx = (lambda v: math.log10(v)) if logx else (lambda v: v)
        xs = [fx(p[0]) for p in pts]
        ys = [p[1] for p in pts]
        x0, x1 = min(xs), max(xs)
        y0, y1 = min(ys), max(ys)
        if x1 - x0 < 1e-9:
            x0, x1 = x0 - 0.5, x1 + 0.5
        if y1 - y0 < 1e-9:
            y0, y1 = y0 - 1, y1 + 1
        pad = 0.05 * (y1 - y0)
        y0, y1 = y0 - pad, y1 + pad

        def X(v):
            return L + (fx(v) - x0) / (x1 - x0) * (W - L - R)

        def Y(v):
            return H - B - (v - y0) / (y1 - y0) * (H - T - B)
        f.write('<rect x="%d" y="%d" width="%d" height="%d" fill="none" stroke="#888"/>\n'
                % (L, T, W - L - R, H - T - B))
        if logx:
            ticks = [10 ** k * m for k in range(int(math.floor(x0)), int(math.ceil(x1)) + 1)
                     for m in (1, 2, 5) if x0 <= math.log10(10 ** k * m) <= x1]
        else:
            ticks = [x0 + i * (x1 - x0) / 5 for i in range(6)]
        for tv in ticks:
            f.write('<line x1="%.1f" y1="%d" x2="%.1f" y2="%d" stroke="#ddd"/>'
                    '<text x="%.1f" y="%d" text-anchor="middle">%s</text>\n' % (
                        X(tv), T, X(tv), H - B, X(tv), H - B + 16,
                        ("%g" % tv) if tv < 1000 else "%g k" % (tv / 1000)))
        for i in range(6):
            yv = y0 + i * (y1 - y0) / 5
            f.write('<line x1="%d" y1="%.1f" x2="%d" y2="%.1f" stroke="#ddd"/>'
                    '<text x="%d" y="%.1f" text-anchor="end">%.3g</text>\n' % (
                        L, Y(yv), W - R, Y(yv), L - 6, Y(yv) + 4, yv))
        f.write('<text x="%d" y="%d" text-anchor="middle">%s</text>\n' % (
            (L + W - R) // 2, H - 12, xlabel))
        f.write('<text x="16" y="%d" transform="rotate(-90 16 %d)" text-anchor="middle">'
                '%s</text>\n' % (H // 2, H // 2, ylabel))
        colours = ["#1f77b4", "#d62728", "#2ca02c", "#9467bd", "#ff7f0e", "#17becf"]
        k = 0
        for label, s in series:
            c = colours[k % len(colours)]
            for xv, yv in s:
                if xv is None or yv is None or (logx and xv <= 0):
                    continue
                f.write('<circle cx="%.1f" cy="%.1f" r="2.5" fill="%s" fill-opacity="0.6"/>\n'
                        % (X(xv), Y(yv), c))
            f.write('<text x="%d" y="%d" fill="%s">%s</text>\n' % (L + 8, T + 16 + 14 * k, c,
                                                                     label))
            k += 1
        for label, s in lines:
            c = colours[k % len(colours)]
            p = " ".join("%.1f,%.1f" % (X(xv), Y(yv)) for xv, yv in s
                         if yv is not None and y0 <= yv <= y1 and (not logx or xv > 0))
            f.write('<polyline points="%s" fill="none" stroke="%s" stroke-dasharray="5,3"/>\n'
                    % (p, c))
            f.write('<text x="%d" y="%d" fill="%s">%s (prediction)</text>\n' % (
                L + 8, T + 16 + 14 * k, c, label))
            k += 1
        f.write('</svg>\n')


# ----------------------------------------------------------- summary


def bins_log(rows, per_decade=4):
    out = {}
    for r in rows:
        d = r["distance_m"]
        if d is None or d <= 0:
            continue
        b = math.floor(math.log10(d) * per_decade)
        out.setdefault((r["tx"], r["rx"], b), []).append(r)
    return out


def med(vals):
    v = [x for x in vals if x is not None]
    return statistics.median(v) if v else None


def fmt(v, f="%.1f"):
    return "-" if v is None else f % v


def write_summary(path, rows, sessions, per_decade=4):
    with open(path, "w") as f:
        f.write("# Field test summary\n\nSessions:\n\n")
        f.write("| Unit | Directory | Samples | GNSS fixes | Clock offset (s) | Cut lines |\n")
        f.write("|---|---|---|---|---|---|\n")
        for s in sessions:
            f.write("| %s | %s | %d | %d | %s | %d |\n" % (
                s.callsign, os.path.basename(s.path), len(s.samples),
                len(s.fixes), "%.2f" % s.offset if s.has_gnss_time else "no GNSS time",
                s.bad))
        f.write("\nMedians by distance bin (%d bins per decade). Loss = lost / (received + "
                "lost) test MSDUs at the receiver.\n\n" % per_decade)
        f.write("| Link | Distance (m) | Samples | RSSI | SNR (dB) | EVM (dB) | CFO (Hz) "
                "| Loss | Goodput (bit/s) | RTT (ms) | Retries/MSDU |\n")
        f.write("|---|---|---|---|---|---|---|---|---|---|---|\n")
        for (tx, rx, b), rs in sorted(bins_log(rows, per_decade).items(),
                                      key=lambda kv: (kv[0][0], kv[0][1], kv[0][2])):
            lo, hi = 10 ** (b / per_decade), 10 ** ((b + 1) / per_decade)
            f.write("| %s -> %s | %.0f-%.0f | %d | %s | %s | %s | %s | %s | %s | %s | %s |\n" % (
                tx, rx, lo, hi, len(rs), fmt(med(r["rssi"] for r in rs)),
                fmt(med(r["snr_db"] for r in rs)), fmt(med(r["mon_evm_db"] for r in rs)),
                fmt(med(r["cfo_hz"] if r["cfo_hz"] is not None else r["mon_cfo_hz"]
                        for r in rs), "%.0f"),
                fmt(med(r["loss"] for r in rs), "%.3f"),
                fmt(med(r["goodput_bps"] for r in rs), "%.0f"),
                fmt(med(r["rtt_ms"] for r in rs), "%.0f"),
                fmt(med(r["retry_per_msdu"] for r in rs), "%.2f")))
        nodist = sum(1 for r in rows if r["distance_m"] is None)
        if nodist:
            f.write("\n%d samples have no distance (no GNSS fix at one end; use --fixed).\n"
                    % nodist)


def load_link_budget():
    spec = importlib.util.spec_from_file_location("link_budget",
                                                  os.path.join(HERE, "link_budget.py"))
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


def main(argv=None):
    ap = argparse.ArgumentParser(description="merge and analyse field-log sessions")
    ap.add_argument("sessions", nargs="+", help="session directories")
    ap.add_argument("-o", "--out", default="field-out", help="output directory")
    ap.add_argument("--fixed", action="append", default=[], metavar="CALL=LAT,LON",
                    help="position of a unit without GNSS fix")
    ap.add_argument("--max-skew", type=float, default=10.0,
                    help="largest time difference for a position match, s")
    ap.add_argument("--profile", type=int, help="PHY profile for the prediction")
    ap.add_argument("--tx-dbm", type=float, help="TX power at the antenna port, dBm")
    ap.add_argument("--att-db", type=float, default=0.0,
                    help="RX attenuator setting during the test, dB")
    args = ap.parse_args(argv)

    sessions = [Session(p) for p in args.sessions]
    for fx in args.fixed:
        call, _, ll = fx.partition("=")
        la, lo = (float(v) for v in ll.split(","))
        for s in sessions:
            if s.callsign.upper() == call.upper():
                s.fixed = (la, lo)
    os.makedirs(args.out, exist_ok=True)
    rows = link_rows(sessions, args.max_skew)
    evs = event_rows(sessions, args.max_skew)
    if rows:
        with open(os.path.join(args.out, "link.csv"), "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=list(rows[0]))
            w.writeheader()
            w.writerows(rows)
    with open(os.path.join(args.out, "events.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=["utc_ts", "unit", "src", "type", "distances_m",
                                          "data"])
        w.writeheader()
        w.writerows(evs)
    write_summary(os.path.join(args.out, "summary.md"), rows, sessions)

    links = sorted({(r["tx"], r["rx"]) for r in rows})

    def series(key):
        return [("%s -> %s" % l, [(r["distance_m"], r[key]) for r in rows
                                  if (r["tx"], r["rx"]) == l]) for l in links]
    pred = []
    if args.profile and args.tx_dbm is not None:
        lb = load_link_budget()
        prof = lb.read_profiles()
        rs = float(prof[args.profile]["symrate"])
        f_mhz = lb.PROFILE_FREQ_MHZ.get(args.profile, 435.0)
        ds = [10 ** (i / 20) for i in range(0, 101)]       # 1 m .. 100 km
        for m, (name, _) in lb.MODELS.items():
            pred.append((name, [(d, lb.predicted_esn0_db(m, d, f_mhz, args.tx_dbm, rs,
                                                          args.att_db)) for d in ds]))
        req = lb.required_esn0(args.profile)
        pred.append(("Es/N0 for PER 1 %%: %.0f dB" % req, [(1, req), (1e5, req)]))
    svg_plot(os.path.join(args.out, "snr.svg"), "SNR (Es/N0) vs distance", "distance (m)",
             "SNR (dB)", series("snr_db"), pred)
    svg_plot(os.path.join(args.out, "rssi.svg"), "RSSI vs distance", "distance (m)",
             "RSSI (dBFS)", series("rssi"))
    svg_plot(os.path.join(args.out, "loss.svg"), "Test MSDU loss vs distance",
             "distance (m)", "loss", series("loss"))
    svg_plot(os.path.join(args.out, "goodput.svg"), "Goodput vs distance", "distance (m)",
             "goodput (bit/s)", series("goodput_bps"))
    svg_plot(os.path.join(args.out, "evm.svg"), "EVM vs distance", "distance (m)",
             "EVM (dB)", series("mon_evm_db"))
    t0 = min((r["utc_ts"] for r in rows), default=0)
    svg_plot(os.path.join(args.out, "snr_time.svg"), "SNR vs time", "time from start (s)",
             "SNR (dB)", [(l, [(r["utc_ts"] - t0, r["snr_db"]) for r in rows
                               if (r["tx"], r["rx"]) == tuple(l.split(" -> "))])
                          for l in ("%s -> %s" % k for k in links)], logx=False)
    print("%d link rows, %d events -> %s" % (len(rows), len(evs), args.out))
    return 0


if __name__ == "__main__":
    sys.exit(main())
