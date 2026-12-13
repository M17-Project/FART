#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
field-test-analyse: merge the logs of both units of a two-unit field test
(fart-field-test, the operator's manual, chapter "The field test") by run id and make
a summary table. Runs on the PC, Python 3 standard library (matplotlib
only for the optional plots).

    field-test-analyse.py [-o OUTDIR] [--plots] DIR [DIR...]

DIR: a copy of /var/lib/fart-ftest of a unit (or any directory that holds
run directories <run id>-<unit>/ at any depth, <unit> the callsign and the
node address, N5CALL-C-0x1a2b). For
each run id found:

  OUTDIR/<run id>/summary.md    one row per step, both units merged
  OUTDIR/<run id>/summary.csv   the same, machine readable
  OUTDIR/<run id>/plots.png     SNR, PER, goodput, battery power per step
                                (--plots, needs matplotlib)

Copy the data from the units first, for example:

    rsync -a root@10.17.18.17:/var/lib/fart-ftest/ data/revc/
    rsync -a root@10.17.17.17:/var/lib/fart-ftest/ data/revb/
    field-test-analyse.py -o report data/revc data/revb
"""
import argparse
import csv
import json
import math
import os
import re
import sys

RUN_RE = re.compile(r"^(\d{8}T\d{6}Z)-(.+)$")


def read_jsonl(path):
    out = []
    try:
        with open(path) as f:
            for line in f:
                try:
                    out.append(json.loads(line))
                except ValueError:
                    pass            # a line cut by a power loss
    except OSError:
        pass
    return out


def read_json(path):
    try:
        with open(path) as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


def find_runs(dirs):
    runs = {}
    for d in dirs:
        for root, subdirs, files in os.walk(d):
            m = RUN_RE.match(os.path.basename(root))
            if m and ("meta.json" in files or "steps.jsonl" in files):
                runs.setdefault(m.group(1), {})[m.group(2)] = root
                subdirs[:] = []
    return runs


def load_unit(path):
    meta = read_json(os.path.join(path, "meta.json")) or {}
    steps = {}
    for r in read_jsonl(os.path.join(path, "steps.jsonl")):
        steps[r.get("k")] = r
    iq = 0
    for root, _, files in os.walk(os.path.join(path, "iq")):
        for f in files:
            if not f.endswith(".json"):
                iq += os.path.getsize(os.path.join(root, f))
    return {"path": path, "meta": meta, "steps": steps,
            "summary": read_json(os.path.join(path, "summary.json")) or {},
            "events": read_jsonl(os.path.join(path, "events.jsonl")), "iq_bytes": iq}


def g(d, *keys):
    for k in keys:
        if not isinstance(d, dict):
            return None
        d = d.get(k)
    return d


def fmt(v, nd=1):
    if v is None or (isinstance(v, float) and not math.isfinite(v)):
        return ""
    if isinstance(v, float):
        return "%.*f" % (nd, v)
    return str(v)


COLS = [
    ("k", "step"), ("step", "step name"), ("verdict", "verdict"), ("why", "reason"),
    ("be_a", "backend A"), ("be_b", "backend B"),
    ("snr_b", "SNR at B dB"), ("snr_a", "SNR at A dB"),
    ("rssi_b", "RSSI at B dBFS"), ("rssi_a", "RSSI at A dBFS"),
    ("evm_b", "EVM at B dB"), ("evm_a", "EVM at A dB"),
    ("cfo_b", "CFO at B Hz"),
    ("per_ab", "PER A>B %"), ("per_ba", "PER B>A %"),
    ("ping_ab", "ping56 A>B ms"), ("loss_ab", "ping56 loss A>B %"),
    ("ping_ba", "ping56 B>A ms"), ("loss_ba", "ping56 loss B>A %"),
    ("ping1400_ab", "ping1400 A>B ms"),
    ("gp_ab", "goodput A>B kbit/s"), ("gp_ba", "goodput B>A kbit/s"),
    ("gpa_ab", "goodput agg A>B kbit/s"), ("gpa_ba", "goodput agg B>A kbit/s"),
    ("retry_ab", "retries A>B"), ("nf_a", "noise A dBFS"), ("nf_b", "noise B dBFS"),
    ("rx_a", "RX reduction A dB"), ("rx_b", "RX reduction B dB"),
    ("nfin_a", "noise at input A dBFS"), ("nfin_b", "noise at input B dBFS"),
    ("p_a", "battery P A W"), ("p_b", "battery P B W"),
    ("sag_a", "sag A V"), ("sag_b", "sag B V"), ("v_a", "VBAT min A V"),
    ("v_b", "VBAT min B V"), ("gnss", "GNSS"),
]


def merge(run_id, units):
    by_role = {}
    for host, u in units.items():
        role = u["meta"].get("role") or "?"
        by_role[role] = dict(u, host=host)
    a, b = by_role.get("A"), by_role.get("B")
    lead = a or b
    results = {r["k"]: r for r in (g(lead, "summary", "results") or [])}
    ks = sorted(set(results) | set(a["steps"] if a else []) | set(b["steps"] if b else []),
                key=lambda x: (x is None, x))
    # the radio backend of each unit: its own meta, else what the other
    # unit recorded of it
    bes = {}
    for role, u in (("A", a), ("B", b)):
        for x in (u, a, b):
            if x and not bes.get(role):
                m = x["meta"]
                bes[role] = m.get("backend") if x is u else (m.get("backends") or {}).get(role)
    rows = []
    for k in ks:
        if k is None:
            continue
        sa = a["steps"].get(k, {}) if a else {}
        sb = b["steps"].get(k, {}) if b else {}
        ta, tb = sa.get("tests", {}), sb.get("tests", {})
        res = results.get(k, {})
        gn = sa.get("gnss") or sb.get("gnss")
        row = {
            "k": k + 1, "step": res.get("step") or sa.get("step") or sb.get("step"),
            "verdict": res.get("v"), "why": res.get("why"),
            "be_a": bes.get("A"), "be_b": bes.get("B"),
            "snr_b": g(tb, "per256 AB", "snr_mean"), "snr_a": g(ta, "per256 BA", "snr_mean"),
            "rssi_b": g(tb, "per256 AB", "rssi_mean"), "rssi_a": g(ta, "per256 BA", "rssi_mean"),
            "evm_b": g(tb, "per256 AB", "evm_mean"), "evm_a": g(ta, "per256 BA", "evm_mean"),
            "cfo_b": g(tb, "per256 AB", "cfo_mean"),
            "per_ab": g(tb, "per256 AB", "per"), "per_ba": g(ta, "per256 BA", "per"),
            "ping_ab": g(ta, "ping56 AB", "rtt"), "loss_ab": g(ta, "ping56 AB", "loss"),
            "ping_ba": g(tb, "ping56 BA", "rtt"), "loss_ba": g(tb, "ping56 BA", "loss"),
            "ping1400_ab": g(ta, "ping1400 AB", "rtt"),
            "gp_ab": g(ta, "gp1500 AB", "kbps"), "gp_ba": g(tb, "gp1500 BA", "kbps"),
            "gpa_ab": g(ta, "gp1500a AB", "kbps"), "gpa_ba": g(tb, "gp1500a BA", "kbps"),
            "retry_ab": g(ta, "gp1500 AB", "tx_retry"),
            "nf_a": g(ta, "noise", "nf"), "nf_b": g(tb, "noise", "nf"),
            "rx_a": g(sa, "rx", "r"), "rx_b": g(sb, "rx", "r"),
            "nfin_a": g(ta, "noise", "nf_input"), "nfin_b": g(tb, "noise", "nf_input"),
            "p_a": g(sa, "battery", "p_mean"), "p_b": g(sb, "battery", "p_mean"),
            "sag_a": g(sa, "battery", "sag_max"), "sag_b": g(sb, "battery", "sag_max"),
            "v_a": g(sa, "battery", "v_min"), "v_b": g(sb, "battery", "v_min"),
            "gnss": "%.5f %.5f" % (gn["lat"], gn["lon"]) if gn and gn.get("lat") is not None
                    else "",
        }
        rows.append(row)
    return a, b, rows


def write_report(out, run_id, units, a, b, rows, plots):
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, "summary.csv"), "w", newline="") as f:
        w = csv.writer(f)
        w.writerow([c[1] for c in COLS])
        for r in rows:
            w.writerow([fmt(r[c[0]], 2) for c in COLS])
    n = {"ok": 0, "fail": 0, "skip": 0}
    for r in rows:
        if r["verdict"] in n:
            n[r["verdict"]] += 1
    lines = ["# Field test %s" % run_id, ""]
    for role, u in (("A", a), ("B", b)):
        if not u:
            lines.append("- %s: no data" % role)
            continue
        m = u["meta"]
        lines.append("- %s: %s (host %s), %s, schedule %s, backend %s, PA %s%s, git %s, I/Q %.0f MB, "
                     "outcome %s" % (
            role, u["host"], m.get("host"), u["path"], m.get("schedule"),
            m.get("backend") or "?",
            "allowed" if m.get("pa_both") else "not allowed",
            "" if m.get("pa_both") else " (%s)" % m.get("pa_why"), m.get("gitrev") or "?",
            u["iq_bytes"] / 1e6, g(u, "summary", "outcome")))
        if m.get("gnss"):
            gn = m["gnss"]
            lines.append("  GNSS at the start: %s %s, %s m, %s satellites, %s" % (
                gn.get("lat"), gn.get("lon"), gn.get("alt_m"), gn.get("sats"), gn.get("utc")))
        if m.get("rtc_ok") is False:
            lines.append("  warning: the clock of this unit was not set (year below 2026)")
    lines += ["", "Steps: %d ok, %d failed, %d skipped." % (n["ok"], n["fail"], n["skip"]), ""]
    show = [c for c in COLS if any(r[c[0]] not in (None, "") for r in rows)]
    lines.append("| " + " | ".join(c[1] for c in show) + " |")
    lines.append("|" + "---|" * len(show))
    for r in rows:
        lines.append("| " + " | ".join(fmt(r[c[0]]) for c in show) + " |")
    lines += ["", "SNR, RSSI, EVM and CFO: mean over the frames of the PER test (256 B "
              "broadcast) at the receiving unit. PER: frames lost of those planned. Goodput: "
              "acknowledged MSDU bytes at the sender, 1500 B, aggregation off (agg: 16 "
              "frames). Battery: linht-chargerd at 1 Hz over the step; sag: idle VBAT before "
              "a PA step minus the lowest VBAT in it."]
    with open(os.path.join(out, "summary.md"), "w") as f:
        f.write("\n".join(lines) + "\n")
    if plots:
        try:
            import matplotlib
            matplotlib.use("Agg")
            import matplotlib.pyplot as plt
        except Exception:           # noqa: BLE001 - missing or broken
            sys.stderr.write("no matplotlib: no plots\n")
            return
        x = list(range(len(rows)))
        names = [r["step"] or "" for r in rows]
        fig, ax = plt.subplots(4, 1, figsize=(10, 10), sharex=True)
        for key, lab in (("snr_b", "SNR at B"), ("snr_a", "SNR at A")):
            ax[0].plot(x, [r[key] if r[key] is not None else float("nan") for r in rows],
                       "o-", label=lab)
        ax[0].set_ylabel("SNR dB")
        for key, lab in (("per_ab", "A>B"), ("per_ba", "B>A")):
            ax[1].plot(x, [r[key] if r[key] is not None else float("nan") for r in rows],
                       "o-", label=lab)
        ax[1].set_ylabel("PER %")
        for key, lab in (("gp_ab", "A>B"), ("gp_ba", "B>A"), ("gpa_ab", "A>B agg")):
            ax[2].plot(x, [r[key] if r[key] is not None else float("nan") for r in rows],
                       "o-", label=lab)
        ax[2].set_ylabel("goodput kbit/s")
        ax[2].set_yscale("log")
        for key, lab in (("p_a", "A"), ("p_b", "B")):
            ax[3].plot(x, [r[key] if r[key] is not None else float("nan") for r in rows],
                       "o-", label=lab)
        ax[3].set_ylabel("battery W (- discharge)")
        for a_ in ax:
            a_.grid(True, alpha=0.3)
            a_.legend(fontsize=8)
        ax[3].set_xticks(x)
        ax[3].set_xticklabels(names, rotation=60, fontsize=8)
        fig.suptitle("FART field test %s" % run_id)
        fig.tight_layout()
        fig.savefig(os.path.join(out, "plots.png"), dpi=110)


def main(argv=None):
    ap = argparse.ArgumentParser(description="merge and summarise field test runs")
    ap.add_argument("dirs", nargs="+")
    ap.add_argument("-o", "--out", default="field-test-report")
    ap.add_argument("--run", help="only this run id")
    ap.add_argument("--plots", action="store_true")
    args = ap.parse_args(argv)
    runs = find_runs(args.dirs)
    if not runs:
        sys.stderr.write("no run directories found\n")
        return 1
    for run_id in sorted(runs):
        if args.run and run_id != args.run:
            continue
        units = {h: load_unit(p) for h, p in runs[run_id].items()}
        a, b, rows = merge(run_id, units)
        out = os.path.join(args.out, run_id)
        write_report(out, run_id, units, a, b, rows, args.plots)
        ok = sum(1 for r in rows if r["verdict"] == "ok")
        print("%s: units %s, %d steps, %d ok -> %s" % (run_id, ", ".join(sorted(units)),
                                                       len(rows), ok, out))
    return 0


if __name__ == "__main__":
    sys.exit(main())
