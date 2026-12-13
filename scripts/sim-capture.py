#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
Capture in the network: fart-channeld in free-run mode and N fartd
without TUN (the traffic generator of fartd makes the load, fartctl reads
the counters), with the receiver capture of [phy] capture_db off and on,
and RTS/CTS off and on. No root rights, no Docker.

Topologies (link levels as Es/N0 at the receiver, so the result does not
depend on the noise floor; a link below --cut dB has no path):

  hidden3   A -> B at --esn0 dB, C -> B at --esn0 + SIR dB, A and C do
            not hear each other. Both send to B. --sir takes a list.
  pairs     two links side by side, A -> B and C -> D at --esn0 dB; B
            hears C and D hears A SIR dB weaker than its own sender; A
            and C do not hear each other, B and D do.
  star      station 0 (the sink) in the middle, the others at random
            places in a disc of radius 1 (seed --layout-seed); Es/N0 =
            --esn0 - 10 n log10(d) with n = --ple, distance d relative to
            the radius. All send to the sink; pairs that are far apart
            are hidden from each other.
  mesh      the same places (station 0 in the middle too), every station
            sends to its nearest neighbour.

Each row of the CSV is one run: goodput at the receivers, latency of the
traffic generator, failed attempts, MSDUs given up and the bursts that
the receivers gave up for a stronger one (phy.captured).

  scripts/sim-capture.py --build build --profile 8 --topology hidden3 \\
      --sir 0,3,6,9,12 --out hidden3.csv
"""
import argparse
import csv
import math
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
import time


def run_cmd(cmd):
    return subprocess.run(cmd, capture_output=True, text=True).stdout


class Net:
    def __init__(self, a, d):
        self.a = a
        self.dir = d
        self.b = a.build
        self.chan = os.path.join(self.b, "tools/channeld/fart-channeld")
        self.fartd = os.path.join(self.b, "src/daemon/fartd")
        self.fartctl = os.path.join(self.b, "tools/fartctl/fartctl")
        self.phytest = os.path.join(self.b, "tools/phytest/fart-phytest")
        prof = run_cmd([self.phytest, "profiles", "--csv"])
        for r in csv.DictReader(prof.splitlines()):
            if int(r["id"]) == a.profile:
                self.fs = float(r["fs"])
                self.k = float(r["fs"]) / float(r["symrate"])
        papr = run_cmd([self.phytest, "papr", "--profile", str(a.profile)])
        self.mean_dbfs = float(next(csv.DictReader(papr.splitlines()))["mean_dbfs"])
        self.procs = []

    def gain_db(self, esn0):
        """Link gain for an Es/N0 at the mean level of the burst."""
        return self.a.noise + esn0 - 10 * math.log10(self.k) - self.mean_dbfs

    def val(self, name, key):
        out = run_cmd([self.fartctl, "-s", os.path.join(self.dir, name + ".ctl"),
                       "--raw", "all"])
        m = re.search("^" + re.escape(key) + "=(.*)$", out, re.M)
        return m.group(1) if m else None

    def counters(self, name):
        out = run_cmd([self.fartctl, "-s", os.path.join(self.dir, name + ".ctl"),
                       "--raw", "all"])
        d = {}
        for line in out.splitlines():
            if "=" in line:
                k, v = line.split("=", 1)
                d[k] = v
        return d

    def start(self, names, addr, links, traffic, opts):
        sock = os.path.join(self.dir, "m.sock")
        ini = os.path.join(self.dir, "medium.ini")
        with open(ini, "w") as f:
            f.write("[medium]\nsample_rate = %d\nmode = freerun\nseed = %d\n"
                    "noise_dbfs = %.1f\n" % (self.fs, self.a.seed, self.a.noise))
            for (s, t), g in sorted(links.items()):
                f.write("\n[link %s -> %s]\ngain_db = %s\n" %
                        (s, t, "none" if g is None else "%.2f" % g))
        block = int(round(self.a.block_ms * 1e-3 * self.fs))
        cmd = ["nice", "-n", "19", self.chan, "-c", ini, "-s", sock, "-r",
               str(int(self.fs)), "-b", str(block), "-m", "freerun", "-w",
               str(len(names)), "-S", str(self.a.seed), "-i", "0", "-q"]
        self.procs.append(subprocess.Popen(
            cmd, stderr=open(os.path.join(self.dir, "medium.log"), "w")))
        for _ in range(200):
            if os.path.exists(sock):
                break
            time.sleep(0.05)
        rx_lat_us = int(round(self.a.rx_latency_blocks * block * 1e6 / self.fs))
        for i, n in enumerate(names):
            cmd = ["nice", "-n", "19", self.fartd, "-n", n, "-g", "N0CALL",
                   "-a", str(addr[n]), "-s", sock, "-p", str(self.a.profile),
                   "--no-tun", "-i", "10.73.0.%d/24" % addr[n],
                   "-C", os.path.join(self.dir, n + ".ctl"),
                   "-S", str(self.a.seed * 100 + i + 1),
                   "-x", str(self.a.warmup + self.a.secs + 60),
                   "-o", "hello_interval_ms=5000",
                   "-o", "mac.turnaround_us=%d" % self.a.turnaround_us,
                   "-o", "mac.phy_rx_latency_us=%d" % rx_lat_us,
                   "-o", "mac.cw_min=%d" % self.a.cw_min, "-q"] + opts
            if n in traffic:
                cmd += ["-T", traffic[n]]
            self.procs.append(subprocess.Popen(
                cmd, stderr=open(os.path.join(self.dir, n + ".log"), "w")))

    def wait_time(self, name, t, limit):
        end = time.time() + limit
        while time.time() < end:
            v = self.val(name, "status.time_s")
            if v is not None and float(v) >= t:
                return True
            if any(p.poll() is not None for p in self.procs):
                return False
            time.sleep(0.2)
        return False

    def stop(self):
        for p in self.procs:
            if p.poll() is None:
                p.terminate()
        for p in self.procs:
            try:
                p.wait(timeout=10)
            except subprocess.TimeoutExpired:
                p.kill()
        self.procs = []


def topology(a, net, sir):
    """names, addresses, link gains, receiver of each sender."""
    links = {}
    if a.topology == "hidden3":
        names = ["A", "B", "C"]
        es = {("A", "B"): a.esn0, ("C", "B"): a.esn0 + sir}
        for (s, t), e in list(es.items()):
            links[(s, t)] = links[(t, s)] = net.gain_db(e)
        links[("A", "C")] = links[("C", "A")] = None
        dst = {"A": "B", "C": "B"}
        return names, links, dst, {}
    if a.topology == "pairs":
        # two links side by side: A -> B and C -> D at --esn0; each
        # receiver hears the other sender SIR dB weaker; A and C do not
        # hear each other, B and D do
        names = ["A", "B", "C", "D"]
        es = {("A", "B"): a.esn0, ("C", "D"): a.esn0, ("B", "D"): a.esn0,
              ("C", "B"): a.esn0 - sir, ("A", "D"): a.esn0 - sir}
        for (s, t), e in es.items():
            links[(s, t)] = links[(t, s)] = None if e < a.cut else net.gain_db(e)
        links[("A", "C")] = links[("C", "A")] = None
        dst = {"A": "B", "C": "D"}
        return names, links, dst, {}
    rnd = random.Random(a.layout_seed)
    names = ["S%d" % i for i in range(a.stations)]
    pos = {names[0]: (0.0, 0.0)}
    for n in names[1:]:
        r = math.sqrt(rnd.uniform(a.rmin ** 2, 1.0))
        th = rnd.uniform(0, 2 * math.pi)
        pos[n] = (r * math.cos(th), r * math.sin(th))
    esn0 = {}
    for s in names:
        for t in names:
            if s == t:
                continue
            d = math.dist(pos[s], pos[t])
            e = a.esn0 - 10 * a.ple * math.log10(max(d, 1e-3))
            esn0[(s, t)] = e
            links[(s, t)] = None if e < a.cut else net.gain_db(e)
    if a.topology == "mesh":
        # peers: every station sends to its nearest neighbour (a peer
        # network with many short contacts at once)
        dst = {}
        for s in names:
            dst[s] = min((t for t in names if t != s),
                         key=lambda t: math.dist(pos[s], pos[t]))
    else:
        dst = {n: names[0] for n in names[1:]}
    return names, links, dst, {"pos": pos, "esn0": esn0}


def one_run(a, sir, capture, rts):
    # the socket paths must fit in sun_path (108 bytes)
    d = tempfile.mkdtemp(prefix="fcap-", dir=a.tmp or os.environ.get("XDG_RUNTIME_DIR"))
    net = Net(a, d)
    names, links, dst, info = topology(a, net, sir)
    addr = {n: i + 1 for i, n in enumerate(names)}
    traffic = {s: "%d,%g,%d" % (addr[t], a.rate, a.size) for s, t in dst.items()}
    opts = ["-o", "mac.rts_threshold=%d" % rts,
            "-o", "phy.capture_db=%g" % capture]
    if a.agg is not None:
        opts += ["-o", "profile %d.agg_max_frames=%d" % (a.profile, a.agg)]
    row = None
    try:
        net.start(names, addr, links, traffic, opts)
        rx = sorted(set(dst.values()))
        if not net.wait_time(rx[0], a.warmup, 600):
            raise RuntimeError("stations did not reach t = %g s" % a.warmup)
        c0 = {n: net.counters(n) for n in names}
        if not net.wait_time(rx[0], a.warmup + a.secs, 3600):
            raise RuntimeError("stations did not reach t = %g s" % (a.warmup + a.secs))
        c1 = {n: net.counters(n) for n in names}
        if a.raw:
            os.makedirs(a.raw, exist_ok=True)
            tag = "%s_p%d_sir%g_rts%d_cap%g_s%d" % (a.topology, a.profile, sir, rts,
                                                    capture, a.seed)
            for n in names:
                with open(os.path.join(a.raw, "%s_%s.txt" % (tag, n)), "w") as f:
                    for k in sorted(c1[n]):
                        f.write("%s=%s\n" % (k, c1[n][k]))
        g = lambda c, n, k: float(c[n].get(k, 0) or 0)
        dt = g(c1, rx[0], "status.time_s") - g(c0, rx[0], "status.time_s")
        rxb = sum(g(c1, n, "test.rx_bytes") - g(c0, n, "test.rx_bytes") for n in rx)
        nrx = sum(g(c1, n, "test.rx") - g(c0, n, "test.rx") for n in rx)
        lat = sum(g(c1, n, "test.latency_avg_ms") * g(c1, n, "test.rx") -
                  g(c0, n, "test.latency_avg_ms") * g(c0, n, "test.rx") for n in rx)
        snd = list(dst)
        dd = lambda k: sum(g(c1, n, k) - g(c0, n, k) for n in snd)
        # channel accesses: an RTS, or a data burst (one MPDU or an
        # aggregate); a failed one ends without its CTS, ACK or BLOCK_ACK
        data, rtsn = dd("mac.tx_data"), dd("mac.tx_rts")
        to = dd("mac.ack_timeout") + dd("mac.cts_timeout") + dd("mac.ba_timeout")
        # data bursts after a CTS: rts - cts_timeout, so the accesses are
        # data + cts_timeout
        att = data + dd("mac.cts_timeout")
        cap = sum(g(c1, n, "phy.captured") - g(c0, n, "phy.captured") for n in names)
        crcf = sum(g(c1, n, "phy.crc_fail") - g(c0, n, "phy.crc_fail") for n in names)
        offered = sum(g(c1, n, "test.tx") - g(c0, n, "test.tx") for n in snd)
        hidden = sum(1 for i, s in enumerate(snd) for t in snd[i + 1:]
                     if links.get((s, t)) is None)
        # goodput of each sender (MSDUs acknowledged): the worst one and
        # the fairness index of Jain
        per = [8 * (g(c1, s, "mac.msdu_bytes_delivered") -
                    g(c0, s, "mac.msdu_bytes_delivered")) / dt / 1e3 for s in snd]
        jain = sum(per) ** 2 / (len(per) * sum(x * x for x in per)) if any(per) else 0
        row = {
            "topology": a.topology, "profile": a.profile, "stations": len(names),
            "sir_db": sir if a.topology in ("hidden3", "pairs") else "",
            "capture_db": capture, "rts": rts, "rate_pps": a.rate, "size": a.size,
            "agg": a.agg if a.agg is not None else "default",
            "seed": a.seed, "layout_seed": a.layout_seed if a.topology in ("star", "mesh") else "",
            "hidden_pairs": hidden, "secs": round(dt, 1),
            "goodput_kbps": round(8 * rxb / dt / 1e3, 2) if dt > 0 else 0,
            "delivered": int(nrx), "offered": int(offered),
            "latency_ms": round(lat / nrx, 1) if nrx else "",
            "attempts": int(att), "failed_pct": round(100 * to / att, 1) if att else "",
            "given_up": int(dd("mac.tx_fail")), "captured": int(cap),
            "worst_kbps": round(min(per), 2), "jain": round(jain, 3),
            "crc_fail": int(crcf),
        }
        if a.topology in ("star", "mesh") and a.dump_layout:
            with open(a.dump_layout, "w") as f:
                w = csv.writer(f)
                w.writerow(["station", "x", "y", "esn0_to_sink_db", "hidden_from"])
                for n in names:
                    x, y = info["pos"][n]
                    hid = [m for m in names[1:] if m != n and links[(m, n)] is None]
                    w.writerow([n, "%.3f" % x, "%.3f" % y,
                                "" if n == names[0] else "%.1f" % info["esn0"][(n, names[0])],
                                " ".join(hid)])
    finally:
        net.stop()
        if a.keep:
            print("  kept", d, file=sys.stderr)
        else:
            shutil.rmtree(d, ignore_errors=True)
    return row


def check(a):
    a.topology, a.profile, a.esn0, a.secs, a.warmup, a.seed = "pairs", 8, 15.0, 30, 5, 1
    a.rx_latency_blocks = 5
    off = one_run(a, 9.0, 0.0, 0)
    on = one_run(a, 9.0, 3.0, 0)
    fails = 0
    for r in (off, on):
        print("capture %g: %.1f kbit/s, failed %s %%, captured %d" %
              (r["capture_db"], r["goodput_kbps"], r["failed_pct"], r["captured"]))
    if off["captured"] != 0:
        print("FAIL: capture off, but %d bursts captured" % off["captured"])
        fails += 1
    if on["captured"] < 20:
        print("FAIL: capture on, only %d bursts captured" % on["captured"])
        fails += 1
    if on["goodput_kbps"] < 1.15 * off["goodput_kbps"]:
        print("FAIL: capture on, goodput %.1f kbit/s is not 15 %% above %.1f" %
              (on["goodput_kbps"], off["goodput_kbps"]))
        fails += 1
    if not fails:
        print("capture check: ok")
    return 1 if fails else 0


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--build", default="build")
    p.add_argument("--profile", type=int, default=8)
    p.add_argument("--topology", choices=["hidden3", "pairs", "star", "mesh"], default="hidden3")
    p.add_argument("--sir", default="6", help="hidden3: list of SIR of C over A, dB")
    p.add_argument("--stations", type=int, default=8, help="star: stations with the sink")
    p.add_argument("--layout-seed", type=int, default=1)
    p.add_argument("--rmin", type=float, default=0.2, help="star: nearest distance")
    p.add_argument("--ple", type=float, default=4.0, help="star: path loss exponent")
    p.add_argument("--esn0", type=float, default=12.0,
                   help="Es/N0 of A -> B (hidden3), at the edge of the disc (star)")
    p.add_argument("--cut", type=float, default=0.0, help="no path below this Es/N0")
    p.add_argument("--noise", type=float, default=-60.0)
    p.add_argument("--capture", default="0,3", help="list of capture_db values")
    p.add_argument("--rts", default="0,256", help="list of rts_threshold values")
    p.add_argument("--rate", type=float, default=0, help="pps per sender, 0 = saturated")
    p.add_argument("--size", type=int, default=1500)
    p.add_argument("--agg", type=int, default=None, help="agg_max_frames (default: profile)")
    p.add_argument("--secs", type=float, default=60)
    p.add_argument("--warmup", type=float, default=10)
    p.add_argument("--seeds", default="1")
    # MAC timing of the LinHT units (platform/linht/configs/fartd.ini)
    p.add_argument("--block-ms", type=float, default=1.024)
    p.add_argument("--turnaround-us", type=int, default=3500)
    p.add_argument("--rx-latency-blocks", type=int, default=None)
    p.add_argument("--cw-min", type=int, default=7)
    p.add_argument("--tmp", default=None)
    p.add_argument("--keep", action="store_true")
    p.add_argument("--raw", default=None, help="directory for the counters of each run")
    p.add_argument("--dump-layout", default=None)
    p.add_argument("--out", default="-")
    p.add_argument("--check", action="store_true",
                   help="test (ctest daemon_e2e_capture): two links side by side, "
                        "profile 8, capture off and on; exit 1 on a failure")
    a = p.parse_args()
    if a.rx_latency_blocks is None:
        # receiver latency of the LinHT units: 10 blocks on profile 1, 5 on
        # the linear profiles (platform/linht/configs/fartd.ini)
        a.rx_latency_blocks = 10 if a.profile == 1 else 5
    if a.check:
        return check(a)
    sirs = [float(x) for x in a.sir.split(",")]
    caps = [float(x) for x in a.capture.split(",")]
    rtss = [int(x) for x in a.rts.split(",")]
    seeds = [int(x) for x in a.seeds.split(",")]
    out = sys.stdout if a.out == "-" else open(a.out, "a")
    w = None
    for seed in seeds:
        a.seed = seed
        for sir in (sirs if a.topology in ("hidden3", "pairs") else [0.0]):
            for rts in rtss:
                for cap in caps:
                    t0 = time.time()
                    try:
                        row = one_run(a, sir, cap, rts)
                    except RuntimeError as e:
                        print("run failed: %s" % e, file=sys.stderr)
                        continue
                    if w is None:
                        w = csv.DictWriter(out, fieldnames=list(row))
                        if out is sys.stdout or out.tell() == 0:
                            w.writeheader()
                    w.writerow(row)
                    out.flush()
                    print("seed %d sir %g rts %d capture %g: %.1f kbit/s, latency %s ms, "
                          "failed %s %%, captured %d (%.0f s)" %
                          (seed, sir, rts, cap, row["goodput_kbps"], row["latency_ms"],
                           row["failed_pct"], row["captured"], time.time() - t0),
                          file=sys.stderr)


if __name__ == "__main__":
    sys.exit(main())
