#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
Link quality of the field UI (GOOD, POOR, BUSY) end to end on the PC:
two stations, each in its own network namespace with the real fartd and
radio0 on the virtual medium (fart-channeld, real time), and the link
logic of the UI (fart-field-linkq: the same core as fart-field-ui, its
link state, probe ping and link quality, one JSON line per poll) on
station A. The MAC keys are those of the LinHT (turnaround 3.5 ms, no
aggregation, the RX latency of the profile).

Phases, one after the other:
  idle    no traffic: the quality GOOD, the link ACTIVE
  load    a game-like flow, small UDP datagrams at --game-hz both ways
          (a client on A, its server on B answers each one): the channel
          is saturated by the packet rate. The quality BUSY, the link BUSY
          (not CONNECTING), the SNR stays above the limit
  recover the flow stops: GOOD again, the link ACTIVE
  oneway  only B sends (2 x --game-hz datagrams per second to A, nobody
          answers): BUSY from the frames A hears, then GOOD again
  weak    the medium attenuates A <-> B (fart-channeld ctl) so the SNR of
          the peer is below the limit of the profile: POOR

The time series is in OUT/linkq.jsonl, a summary in OUT/summary.json.
Needs root (namespaces, TUN): run it in the simulation container with
platform/linht/field-ui/dev/linkq-sim-docker.sh.

    linkq_sim.py --build BUILD --src SRC --out OUT [-p PROFILE] [--game-hz HZ]
"""
import argparse
import json
import os
import re
import signal
import subprocess
import sys
import threading
import time

FAILS = []
RX_LATENCY_US = {1: 10000}     # platform/linht/configs/fartd.ini, else 5120


def check(cond, what):
    print(("ok: " if cond else "FAIL: ") + what, flush=True)
    if not cond:
        FAILS.append(what)


class Sim:
    def __init__(self, a):
        self.a = a
        self.dir = os.path.abspath(a.out)
        os.makedirs(self.dir, exist_ok=True)
        self.procs = {}
        self.rate = 62500 if 1 <= a.profile <= 6 else 250000
        self.rows = []
        self.lock = threading.Lock()
        self.phase = "start"

    def path(self, *p):
        return os.path.join(self.dir, *p)

    def sh(self, cmd, check_rc=True, timeout=60):
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        with open(self.path("commands.log"), "a") as f:
            f.write("$ %s\n%s%s" % (" ".join(cmd), r.stdout, r.stderr))
        if check_rc and r.returncode:
            raise RuntimeError("%s: %s" % (" ".join(cmd), r.stderr.strip()))
        return r

    def medium(self):
        sock = self.path("m.sock")
        for f in (sock, sock + ".ctl"):
            if os.path.exists(f):
                os.unlink(f)
        self.procs["medium"] = subprocess.Popen(
            ["nice", "-n", "19", os.path.join(self.a.build, "tools/channeld/fart-channeld"),
             "-s", sock, "-r", str(self.rate), "-m", "realtime", "-n", "-70", "-i", "0",
             "-q", "-L", "A <-> B gain_db=%.1f" % self.a.gain_db],
            stderr=open(self.path("medium.log"), "a"))
        for _ in range(100):
            if os.path.exists(sock):
                break
            time.sleep(0.05)
        self.sock = sock

    def medium_ctl(self, *cmd):
        return self.sh([os.path.join(self.a.build, "tools/channeld/fart-channeld"), "ctl",
                        self.sock + ".ctl"] + list(cmd))

    def ctl_sock(self, n):
        return self.path("st%d" % n, "fartd.ctl")

    def station(self, n):
        name = "AB"[n - 1]
        d = self.path("st%d" % n)
        os.makedirs(d, exist_ok=True)
        p = self.a.profile
        with open(os.path.join(d, "fartd.ini"), "w") as f:
            f.write("""[station]
name = %s
callsign = N5CALL-%s
address = 0x%04x
log_level = info
[radio]
backend = virtual
medium = %s
block_len = %d
[phy]
profile = %d
[mac]
turnaround_us = 3500
agg_max_frames = 1
phy_rx_latency_us = %d
[net]
tun = yes
tun_name = radio0
ipv4 = 10.73.0.%d/24
[control]
socket = %s
[safety]
tx_enable = yes
""" % (name, name, n, self.sock, 64 if 1 <= p <= 6 else 256, p,
       RX_LATENCY_US.get(p, 5120), n, self.ctl_sock(n)))
        ns = "lq%d" % n
        subprocess.run(["ip", "netns", "del", ns], capture_output=True)
        self.sh(["ip", "netns", "add", ns])
        self.sh(["ip", "netns", "exec", ns, "ip", "link", "set", "lo", "up"])
        self.procs["fartd%d" % n] = subprocess.Popen(
            ["ip", "netns", "exec", ns, "nice", "-n", "19",
             os.path.join(self.a.build, "src/daemon/fartd"), "-c",
             os.path.join(d, "fartd.ini")],
            stderr=open(os.path.join(d, "fartd.log"), "a"))

    def fartctl(self, n, cmd):
        r = self.sh([os.path.join(self.a.build, "tools/fartctl/fartctl"), "-s",
                     self.ctl_sock(n), "--raw"] + cmd.split(), check_rc=False)
        return r.stdout

    def monitor(self):
        """fart-field-linkq on A, its lines into self.rows (with the phase)."""
        p = subprocess.Popen(
            ["ip", "netns", "exec", "lq1",
             os.path.join(self.a.build, "platform/linht/field-ui/fart-field-linkq"),
             "-s", self.ctl_sock(1), "--peer", "0x0002", "--record"],
            stdout=subprocess.PIPE, text=True)
        self.procs["linkq"] = p
        out = open(self.path("linkq.jsonl"), "w")
        rec = open(self.path("linkq-record.txt"), "w")
        rec.write("# fartd keys of station A per poll, probes; tests/test_linkq.c\n")
        state = {"phase": None}

        def reader():
            for line in p.stdout:
                try:
                    r = json.loads(line)
                except ValueError:
                    continue
                ph = self.phase
                if "rec" in r or "probe" in r:
                    if ph != state["phase"]:
                        rec.write("@phase %s\n" % ph)
                        state["phase"] = ph
                    if "rec" in r:
                        rec.write("@t %.2f\n%s" % (r["t"], r["rec"]))
                    else:
                        rec.write("@probe %d %s\n" % (1 if r["probe"] else 0,
                                                       r.get("rtt_ms") or 0))
                    rec.flush()
                    if "rec" in r:
                        continue
                with self.lock:
                    r["phase"] = ph
                    self.rows.append(r)
                out.write(json.dumps(r) + "\n")
                out.flush()
        threading.Thread(target=reader, daemon=True).start()

    def last(self):
        with self.lock:
            for r in reversed(self.rows):
                if "lq" in r:
                    return r
        return {}

    def wait(self, cond, timeout, step=0.5):
        end = time.time() + timeout
        while time.time() < end:
            if cond():
                return True
            time.sleep(step)
        return False

    def flood(self, secs, hz, size=40):
        """B alone sends size-byte datagrams at hz to A (a stream that
        nobody answers): only the peer loads the channel."""
        return subprocess.Popen(
            ["ip", "netns", "exec", "lq2", "python3", "-c", """
import socket, sys, time
secs, rate, size = float(sys.argv[1]), float(sys.argv[2]), int(sys.argv[3])
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
t0 = time.time(); n = 0
while time.time() < t0 + secs:
    try:
        s.sendto(b"x" * size, ("10.73.0.1", 27961))
    except OSError:
        pass
    n += 1
    time.sleep(max(0.0, t0 + n / rate - time.time()))
print(n)
""", str(secs), str(hz), str(size)], stdout=subprocess.PIPE, text=True)

    def game(self, secs, hz, size=40):
        """A game client on A sends size-byte datagrams at hz to its server
        on B, which answers each one. Runs in the background; returns the
        client process (its stdout: sent, answered, RTT median and max)."""
        self.procs["server"] = subprocess.Popen(
            ["ip", "netns", "exec", "lq2", "python3", "-c", """
import socket
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind(("0.0.0.0", 27960))
while True:
    d, a = s.recvfrom(2048)
    s.sendto(d, a)
"""])
        time.sleep(0.3)
        return subprocess.Popen(
            ["ip", "netns", "exec", "lq1", "python3", "-c", """
import socket, struct, sys, time
secs, rate, size = float(sys.argv[1]), float(sys.argv[2]), int(sys.argv[3])
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.setblocking(False)
sent, rtts = 0, []
t0 = time.time(); nxt = t0
while time.time() < t0 + secs + 3:
    now = time.time()
    if now >= nxt and now < t0 + secs:
        try:
            s.sendto(struct.pack("!Id", sent, now).ljust(size, b"x"), ("10.73.0.2", 27960))
        except OSError:
            pass
        sent += 1; nxt += 1.0 / rate
    try:
        d = s.recv(2048)
        rtts.append(time.time() - struct.unpack("!Id", d[:12])[1])
    except BlockingIOError:
        time.sleep(0.002)
rtts.sort()
print(sent, len(rtts), 1e3 * rtts[len(rtts) // 2] if rtts else -1, 1e3 * rtts[-1] if rtts else -1)
""", str(secs), str(hz), str(size)], stdout=subprocess.PIPE, text=True)

    def stop(self):
        for p in self.procs.values():
            if p.poll() is None:
                p.send_signal(signal.SIGTERM)
        for p in self.procs.values():
            try:
                p.wait(timeout=10)
            except subprocess.TimeoutExpired:
                p.kill()
        for x in ("lq1", "lq2"):
            subprocess.run(["ip", "netns", "del", x], capture_output=True)

    # ------------------------------------------------------------- phases

    def rows_of(self, phase, after_s=0.0):
        with self.lock:
            rs = [r for r in self.rows if "lq" in r and r["phase"] == phase]
        if not rs:
            return []
        t0 = rs[0]["t"]
        return [r for r in rs if r["t"] - t0 >= after_s]

    def changes(self, phase):
        rs = self.rows_of(phase)
        return sum(1 for x, y in zip(rs, rs[1:]) if x["lq"] != y["lq"])

    def share(self, rs, key, val):
        return sum(1 for r in rs if r[key] == val) / len(rs) if rs else 0.0

    def summary(self, phase, after_s):
        rs = self.rows_of(phase, after_s)

        def med(k):
            v = sorted(r[k] for r in rs if r.get(k) is not None)
            return v[len(v) // 2] if v else None
        with self.lock:
            pr = [r for r in self.rows if "probe" in r and r["phase"] == phase]
        return {
            "polls": len(rs),
            "lq": {q: round(self.share(rs, "lq", q), 3) for q in ("GOOD", "POOR", "BUSY", "--")},
            "link": {s: round(self.share(rs, "link", s), 3)
                     for s in ("ACTIVE", "BUSY", "CONNECTING", "SEARCHING")},
            "changes": self.changes(phase),
            "snr_db": med("snr_db"), "use": med("use"), "own": med("own"),
            "chan": med("chan"), "acc": med("acc"), "backlog": med("backlog"),
            "queue": med("queue"), "mac_delay_ms": med("mac_delay_ms"),
            "retry": med("retry"), "rtt_exp_ms": med("rtt_exp_ms"), "t_acc_ms": med("t_acc_ms"),
            "probes": len(pr), "probes_ok": sum(1 for r in pr if r["probe"]),
            "probe_rtt_ms": sorted(r["rtt_ms"] for r in pr if r["probe"]),
        }

    def run(self):
        a = self.a
        res = {"profile": a.profile, "game_hz": a.game_hz, "gain_db": a.gain_db}
        self.medium()
        self.station(1)
        self.station(2)
        ok = self.wait(lambda: "neighbour addr=0x0002" in self.fartctl(1, "all") and
                       "neighbour addr=0x0001" in self.fartctl(2, "all"), 40)
        check(ok, "the stations hear each other")
        t = self.fartctl(1, "timing")
        res["timing"] = dict(re.findall(r"timing\.(\w+)=(\S+)", t))
        self.monitor()

        # idle
        self.phase = "idle"
        time.sleep(a.idle_s)
        s = res["idle"] = self.summary("idle", 15)
        check(s["lq"]["GOOD"] >= 0.9, "idle: GOOD %.0f %% of the polls after 15 s" %
              (100 * s["lq"]["GOOD"]))
        check(s["link"]["ACTIVE"] >= 0.9, "idle: link ACTIVE %.0f %%" % (100 * s["link"]["ACTIVE"]))
        check(s["probes_ok"] >= 1, "idle: probes answered %d of %d, RTT %s ms (expected %s ms)" %
              (s["probes_ok"], s["probes"], s["probe_rtt_ms"], s["rtt_exp_ms"]))

        # load: the game
        self.phase = "load"
        client = self.game(a.load_s, a.game_hz)
        time.sleep(a.load_s)
        out = client.communicate(timeout=30)[0].split()
        self.procs["server"].kill()
        s = res["load"] = self.summary("load", 15)
        if len(out) == 4:
            s["game"] = {"sent": int(out[0]), "answered": int(out[1]),
                         "rtt_median_ms": float(out[2]), "rtt_max_ms": float(out[3])}
        check(s["lq"]["BUSY"] >= 0.8, "load (%g Hz both ways): BUSY %.0f %% of the polls after "
              "15 s, POOR %.0f %%" % (a.game_hz, 100 * s["lq"]["BUSY"], 100 * s["lq"]["POOR"]))
        check(s["link"]["BUSY"] >= 0.8 and s["link"]["CONNECTING"] <= 0.1,
              "load: link BUSY %.0f %%, CONNECTING %.0f %%" %
              (100 * s["link"]["BUSY"], 100 * s["link"]["CONNECTING"]))
        check(s["snr_db"] is not None and s["snr_db"] > 8, "load: the SNR stays high (%s dB)" %
              s["snr_db"])
        check(s["changes"] <= 2, "load: the quality changed %d times (hysteresis)" % s["changes"])

        # recover
        self.phase = "recover"
        ok = self.wait(lambda: self.last().get("lq") == "GOOD", a.recover_s)
        check(ok, "recover: GOOD again within %d s" % a.recover_s)
        time.sleep(15)
        s = res["recover"] = self.summary("recover", 0)
        r = self.last()
        check(r.get("lq") == "GOOD", "recover: still GOOD after 15 s (%s)" % r.get("lq"))
        check(s["lq"]["POOR"] == 0, "recover: never POOR (%.0f %%)" % (100 * s["lq"]["POOR"]))

        # one way: only the peer sends (A only acknowledges): the load is
        # in the frames A hears, the echo of the probe waits at B
        if a.oneway_s > 0:
            self.phase = "oneway"
            fl = self.flood(a.oneway_s, 2 * a.game_hz)
            time.sleep(a.oneway_s)
            fl.communicate(timeout=30)
            s = res["oneway"] = self.summary("oneway", 15)
            check(s["lq"]["BUSY"] >= 0.8, "one way (B sends %g Hz to A): BUSY %.0f %% of the polls "
                  "after 15 s, POOR %.0f %%" % (2 * a.game_hz, 100 * s["lq"]["BUSY"],
                                                100 * s["lq"]["POOR"]))
            self.phase = "recover2"
            ok = self.wait(lambda: self.last().get("lq") == "GOOD", a.recover_s)
            check(ok, "after one way: GOOD again within %d s" % a.recover_s)
            res["recover2"] = self.summary("recover2", 0)

        # weak: the SNR below the limit of the profile
        self.phase = "settle"
        # the SNR of the virtual medium: about the gain + 69 dB (measured,
        # TX level 0.5, noise -70 dBFS), up to the ceiling of the
        # estimator (about 54 dB); one correction from the measured SNR
        gain = a.weak_snr_db - 69.0
        self.medium_ctl("link", "A", "<->", "B", "gain_db=%.1f" % gain)
        time.sleep(10)
        m = re.search(r"neighbour addr=0x0002 .*?snr_db=(\S+)", self.fartctl(1, "all"))
        if m and 3 < float(m.group(1)) < 40:
            gain += a.weak_snr_db - float(m.group(1))
            self.medium_ctl("link", "A", "<->", "B", "gain_db=%.1f" % gain)
        res["weak_gain_db"] = gain
        res["medium_show"] = self.medium_ctl("show").stdout
        self.phase = "weak"
        time.sleep(a.weak_s)
        s = res["weak"] = self.summary("weak", 12)
        check(s["lq"]["POOR"] >= 0.8, "weak (SNR %s dB): POOR %.0f %% of the polls after 12 s, "
              "BUSY %.0f %%" % (s["snr_db"], 100 * s["lq"]["POOR"], 100 * s["lq"]["BUSY"]))
        check(s["lq"]["BUSY"] == 0, "weak: never BUSY")
        res["fails"] = FAILS
        keys = ["t", "phase", "link", "lq", "raw", "why", "snr_db", "own", "chan", "use",
                "acc", "backlog", "queue", "mac_delay_ms", "retry", "rtt_ms", "probe_lost",
                "rtt_exp_ms", "t_acc_ms"]
        with open(self.path("linkq.csv"), "w") as f:
            f.write(",".join(keys) + "\n")
            with self.lock:
                for r in self.rows:
                    if "lq" in r:
                        f.write(",".join("" if r.get(k) is None else str(r.get(k))
                                         for k in keys) + "\n")
        with open(self.path("summary.json"), "w") as f:
            json.dump(res, f, indent=1)
        print(json.dumps(res, indent=1))


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[1])
    ap.add_argument("--build", required=True)
    ap.add_argument("--src", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("-p", "--profile", type=int, default=8)
    ap.add_argument("--game-hz", type=float, default=20.0,
                    help="datagrams per second each way (default 20, a game)")
    ap.add_argument("--gain-db", type=float, default=0.0)
    ap.add_argument("--weak-snr-db", type=float, default=5.0,
                    help="SNR of the weak phase (default 5 dB: the limit of "
                    "profile 8 is 8 dB, a shown GOOD ends below 6 dB)")
    ap.add_argument("--idle-s", type=float, default=40)
    ap.add_argument("--load-s", type=float, default=60)
    ap.add_argument("--recover-s", type=float, default=40)
    ap.add_argument("--weak-s", type=float, default=40)
    ap.add_argument("--oneway-s", type=float, default=60,
                    help="phase with only the peer sending, 0 = none")
    a = ap.parse_args()
    sim = Sim(a)
    try:
        sim.run()
    finally:
        sim.stop()
    print("FAILED: %d" % len(FAILS) if FAILS else "all ok")
    sys.exit(1 if FAILS else 0)


if __name__ == "__main__":
    main()
