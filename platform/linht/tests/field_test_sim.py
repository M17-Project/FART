#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
Two-unit field test (platform/linht/field-test/field-test.py) end to end on the PC:
two runners, each in its own network namespace with the real fartd and a
radio0 TUN interface, on the virtual medium (fart-channeld, real time,
62.5 kS/s, so profiles 1 to 6). Needs root (namespaces, TUN): run it
in the simulation container with platform/linht/field-test/field-test-sim-docker.sh.

Scenarios (all by default):
  run       A starts, B starts 20 s later; the quick schedule on profiles
            1, 2, 3 and 4, PA not allowed: 4 bench steps ok, 16 PA steps skipped;
            both end
  cut       a second run; B is killed (SIGKILL) in step 2; A falls back to
            profile 1, ends the run with "peer lost" and waits again
  pa        a caller and a listener,
            both units with pa_allow = yes and the antenna file: the PA
            steps run (virtual radio, no PA) and their ini allow the PA;
            then the same with no antenna file on B: skipped
  stop      SIGTERM of A while it waits: state stopped
  multi     one listener, three caller runs (30 cm, street, field)
  twins     a caller and a listener, both with the host name linht: the
            run is complete
  samecall  the same with one callsign on both units and two node
            addresses: the run is complete, two run directories, the
            analysis merges both
  range     the RX gain plan at three distances, PA allowed on both,
            profile 1 only: "30 cm" (the PA levels with the RX gain
            reduced up to 100 dB), "street" (bench too weak, the PA levels
            run with the RX gain reduced for -25 dBFS), "field" (bench and
            b+9 too weak)
  nopa      the field path (bench and b+9 too weak), a caller with the PA
            and a listener without it (no antenna file): the listener
            hears the caller, logs answer_no_pa, is not heard and goes
            silent again with the count in its status; the caller shows
            no reply over its levels (as seen indoors)
  qrm       a steady foreign FM signal in the receiver of the caller
            (as seen in the field): the caller never transmits over it, its
            status shows the busy channel and an I/Q snapshot is in its
            iq/ directory; when the signal goes, the listener hears it

The units run with the front end model of the virtual radio ([radio]
sim_frontend): the TX level scales the signal (-63 dBm bench, 30 dBm =
full scale), the RX attenuators and gains scale it at the receiver, and
a sample above full scale is overload (no signal). The link gain of the
medium is the path: x (the bench level at full gain, dBFS) = gain - 93
(measured: the bench level is 93 dB below the full scale level of 30 dBm,
and the RSSI of fartd is that of a full scale signal).
By default x = -48 dBFS (as measured between two units indoors), so
the PA levels overload a receiver at full gain, as there.

    field_test_sim.py --build BUILD --src SRC --out OUT [scenario...]
"""
import argparse
import glob
import json
import os
import signal
import subprocess
import sys
import time

FAILS = []
LEVEL_SHORT = {"bench": "bench", "bench9": "b+9", "pa_50mw": "50mW", "pa_100mw": "100mW",
               "pa_500mw": "500mW", "pa_1w": "1W", "pa_2w": "2W"}


def check(cond, what):
    print(("ok: " if cond else "FAIL: ") + what, flush=True)
    if not cond:
        FAILS.append(what)


class Sim:
    def __init__(self, a):
        self.a = a
        self.dir = a.out
        os.makedirs(self.dir, exist_ok=True)
        self.medium = None
        self.procs = {}
        self.calls = {}

    def path(self, *p):
        return os.path.join(self.dir, *p)

    def start_medium(self, x=-48.0):
        """The medium with the path x (dBFS of the bench level at full
        gain): link gain x + 93 dB (bench -63 dBm against 30 dBm full
        scale)."""
        if self.medium:
            self.medium.kill()
            self.medium.wait()
        sock = self.path("m.sock")
        for f in (sock, sock + ".ctl"):
            if os.path.exists(f):
                os.unlink(f)
        self.medium = subprocess.Popen(
            ["nice", "-n", "19", os.path.join(self.a.build, "tools/channeld/fart-channeld"),
             "-s", sock, "-r", "62500", "-m", "realtime", "-n", "-70", "-i", "0", "-q",
             "-L", "A <-> B gain_db=%.1f" % (x + 93.0)],
            stderr=open(self.path("medium.log"), "a"))
        for _ in range(100):
            if os.path.exists(sock):
                break
            time.sleep(0.05)
        self.sock = sock

    def unit(self, name, addr, conf_extra="", callsign=None):
        d = self.path(name)
        self.calls[name] = callsign or "N5CALL-" + name
        os.makedirs(os.path.join(d, "run"), exist_ok=True)
        os.makedirs(os.path.join(d, "state"), exist_ok=True)
        with open(os.path.join(d, "fartd.ini"), "w") as f:
            f.write("""[station]
name = %s
callsign = %s
address = 0x%04x
log_level = info
[radio]
backend = virtual
medium = %s
tx_level = 0.5
sim_frontend = yes
sim_tx_ref_dbm = 30
[txpower]
levels = est:0:-7.5:-9:no
pa_off_loss_db = 53
pa_allow = no
[phy]
profile = 1
[mac]
cw_min = 7
[net]
tun = yes
tun_name = radio0
ipv4 = 10.73.0.%d/24
[monitor]
monitor_udp = 127.0.0.1:17017
[safety]
tx_enable = no
""" % (name, self.calls[name], addr, self.sock, addr))
        with open(os.path.join(self.a.src, "platform/linht/configs/field-test.conf")) as f:
            conf = f.read()
        conf += ("\nwait_hello_s = 3\nlink_timeout_s = 16\nlost_s = 40\n" +
                 conf_extra)
        with open(os.path.join(d, "field-test.conf"), "w") as f:
            f.write(conf)
        # the volume of the field UI: 0, no sound in the simulation
        with open(os.path.join(d, "ui.conf"), "w") as f:
            f.write("volume = 0\n")
        # a charged battery: without a reading the runner allows no PA step
        chg = os.path.join(d, "linht-chargerd")
        with open(chg, "w") as f:
            f.write("#!/bin/sh\necho '{\"BatteryVoltage\": 8.1, \"StateOfChargePercent\": 90, "
                    "\"UsbPresent\": false, \"State\": \"discharging\"}'\n")
        os.chmod(chg, 0o755)
        ns = "ft" + name
        subprocess.run(["ip", "netns", "del", ns], capture_output=True)
        subprocess.run(["ip", "netns", "add", ns], check=True)
        subprocess.run(["ip", "netns", "exec", ns, "ip", "link", "set", "lo", "up"], check=True)
        return d

    def run_unit(self, name, sched="quick", antenna=False, profiles="1,2,3,4", role="none",
                 host=None):
        d = self.path(name)
        try:
            os.unlink(os.path.join(d, "run", "status.json"))   # no old state
        except OSError:
            pass
        if antenna:
            with open(os.path.join(d, "run", "antenna"), "w") as f:
                f.write("antenna=yes time=%d\n" % time.time())
        cmd = ["ip", "netns", "exec", "ft" + name, sys.executable, "-u",
               os.path.join(self.a.src, "platform/linht/field-test/field-test.py"),
               "--conf", os.path.join(d, "field-test.conf"), "--run", os.path.join(d, "run"),
               "run", "--schedule", sched, "--base-ini", os.path.join(d, "fartd.ini"),
               "--state", os.path.join(d, "state"),
               "--fartd", os.path.join(self.a.build, "src/daemon/fartd"),
               "--ctl", os.path.join(d, "fartd.ctl"), "--chargerd", os.path.join(d, "linht-chargerd"),
               "--logger-status", "/nonexistent", "--gitrev", "/nonexistent",
               "--host", host or "sim" + name, "--profiles", profiles, "--role", role,
               "--ui-conf", os.path.join(d, "ui.conf")]
        # in its own directory, as WorkingDirectory= of the unit: fartd
        # makes its station key there (/src of the container is read-only)
        self.procs[name] = subprocess.Popen(cmd, stdout=open(os.path.join(d, "runner.log"), "a"),
                                            stderr=subprocess.STDOUT, cwd=d)

    def status(self, name):
        try:
            with open(self.path(name, "run", "status.json")) as f:
                return json.load(f)
        except (OSError, ValueError):
            return {}

    def wait(self, cond, timeout, what):
        t0 = time.time()
        while time.time() - t0 < timeout:
            if cond():
                return True
            time.sleep(1)
        check(False, "%s within %d s" % (what, timeout))
        return False

    def runs(self, name):
        # <run id>-<callsign>-<node address>
        return sorted(glob.glob(self.path(name, "state", "2*-%s-0x*" % self.calls[name])))

    def stop(self, name, sig=signal.SIGTERM):
        p = self.procs.get(name)
        if p and p.poll() is None:
            p.send_signal(sig)
            try:
                p.wait(40)
            except subprocess.TimeoutExpired:
                p.kill()

    def cleanup(self):
        for n in list(self.procs):
            self.stop(n, signal.SIGKILL)
        subprocess.run(["pkill", "-x", "fartd"], capture_output=True)
        if self.medium:
            self.medium.kill()
        for n in ("A", "B"):
            subprocess.run(["ip", "netns", "del", "ft" + n], capture_output=True)


def events(path):
    return [json.loads(x) for x in open(os.path.join(path, "events.jsonl"))]


def session(s, name):
    f = sorted(glob.glob(s.path(name, "state", "session-*-%s.jsonl" % s.calls[name])))[-1]
    return [json.loads(x) for x in open(f)]


def listener_silent(s, name, what):
    """The LISTENER sent nothing before it heard a caller: its search
    fartd starts with the transmitter off, and the first "caller_heard"
    comes before any message it sent."""
    ini = s.path(name, "run", "fartd-wait.ini")
    check(os.path.exists(ini) and "tx_enable = no" in open(ini).read(),
          "%s: the listener's search fartd starts with the transmitter off" % what)
    ev = session(s, name)
    heard = [e for e in ev if e["type"] == "caller_heard"]
    check(bool(heard), "%s: the listener heard the caller" % what)


def summary(path):
    with open(os.path.join(path, "summary.json")) as f:
        return json.load(f)


def scen_run(s):
    # The roles: unit A is the LISTENER (started first, silent), unit B the
    # CALLER (it leads the run: run role A); the listener listens again.
    s.unit("A", 1)
    s.unit("B", 2)
    s.run_unit("A", role="listener")
    s.wait(lambda: s.status("A").get("state") == "listening", 30, "A listens")
    time.sleep(20)
    check(s.status("A").get("state") == "listening", "A still listens, nothing heard")
    s.run_unit("B", role="caller")
    s.wait(lambda: s.status("A").get("state") == "running", 90, "A and B associate")
    check(s.status("A").get("role") == "B", "the listener follows (run role B)")
    check(s.status("B").get("role") == "A", "the caller leads (run role A)")
    s.wait(lambda: s.status("B").get("state") == "done", 900, "B completes the run")
    s.wait(lambda: s.status("A").get("state") == "listening" and
           s.status("A").get("runs_ok") == 1, 90, "the listener listens again after the run")
    check(s.procs["B"].wait(30) == 0, "the caller exits 0")
    listener_silent(s, "A", "run")
    s.stop("A")
    check(s.procs["A"].wait(30) == 0, "the listener exits 0 when stopped")
    # ra: the leader (the caller, unit B), rb: the follower (the listener)
    rb, ra = s.runs("A"), s.runs("B")
    check(len(ra) == 1 and len(rb) == 1, "one run directory per unit")
    if not ra or not rb:
        return
    check(os.path.basename(ra[0]).split("-")[0] == os.path.basename(rb[0]).split("-")[0],
          "the same run id on both units")
    sa, sb = summary(ra[0]), summary(rb[0])
    v = [r["v"] for r in sa["results"]]
    print("A results:", [(r["step"], r["v"], r["why"]) for r in sa["results"]])
    off = [r for r in sa["results"] if r["step"].split()[1] in ("bench", "b+9")]
    pa = [r for r in sa["results"] if r not in off]
    check(len(v) == 28, "28 steps (4 profiles, 7 levels)")
    check(sum(r["v"] == "ok" for r in off) >= 4 and not any(r["v"] == "fail" for r in off),
          "the PA-off steps in the plan ok: %s" % [(r["step"], r["v"], r["why"]) for r in off])
    check(all(r["v"] == "ok" or r["why"] == "not in the time budget" for r in off),
          "the other PA-off steps: not in the time budget")
    check(all(r["v"] == "skip" and "PA not allowed" in r["why"] for r in pa),
          "the PA steps skipped: PA not allowed")
    meta = json.load(open(os.path.join(rb[0], "meta.json")))
    check(meta.get("ft_role") == "listener" and meta.get("run_no") == 1,
          "meta of the listener: role and run number")
    ev = [json.loads(x) for x in open(os.path.join(rb[0], "events.jsonl"))]
    sess = sorted(glob.glob(s.path("B", "state", "session-*-%s.jsonl" % s.calls["B"])))[-1]
    t0 = [json.loads(x) for x in open(sess)][0]["time"]      # start of B
    t1 = [e for e in ev if e["type"] == "run_end"][-1]["time"]
    import datetime as _dt
    dur = (_dt.datetime.fromisoformat(t1[:19]) - _dt.datetime.fromisoformat(t0[:19])).seconds
    check(dur <= 300, "quick within 5 min from the start of B: %d s" % dur)
    check([r["v"] for r in sb["results"]] == v, "B has the same verdicts")
    for d in (ra[0], rb[0]):
        check('"msg_too_long"' not in open(os.path.join(d, "events.jsonl")).read(),
              "%s: every control message fits one MPDU" % os.path.basename(d))
    check([r["why"] for r in sb["results"]] == [r["why"] for r in sa["results"]],
          "B has the final reasons (with its own last summary)")
    for d in (ra[0], rb[0]):
        inis = glob.glob(os.path.join(d, "fartd-*.ini"))
        check(inis and not any("pa_allow = yes" in open(i).read() for i in inis),
              "%s: no ini allows the PA" % os.path.basename(d))
        check(len(glob.glob(os.path.join(d, "iq", "*.sc16"))) >= 4,
              "%s: I/Q captures" % os.path.basename(d))
    steps = [json.loads(x) for x in open(os.path.join(ra[0], "steps.jsonl"))]
    t = steps[0]["tests"]
    check(t["gp1500 AB"].get("kbps", 0) > 5, "profile 1 goodput A>B %.1f kbit/s" %
          t["gp1500 AB"].get("kbps", 0))
    check(t["per256 AB"].get("role") == "sender" and t["per256 BA"].get("rx", 0) >= 8,
          "profile 1 PER B>A: %s frames" % t["per256 BA"].get("rx"))
    # The medium loses nothing: every PER receiver counts every frame, also
    # the first ones (the first frames came before the counter read when
    # the clocks were 0.1 s apart).
    per = [(x["step"], n, r.get("planned"), r.get("rx"))
           for d in (ra[0], rb[0])
           for x in (json.loads(y) for y in open(os.path.join(d, "steps.jsonl")))
           for n, r in (x.get("tests") or {}).items()
           if n.startswith("per") and r.get("role") == "receiver"]
    check(per and all(pl == rx for _, _, pl, rx in per),
          "PER counts every frame: %s" % [x for x in per if x[2] != x[3]])
    r = subprocess.run([sys.executable, os.path.join(s.a.src, "platform/linht/field-test/field-test-analyse.py"),
                        "-o", s.path("report"), s.path("A", "state"), s.path("B", "state")],
                       capture_output=True, text=True)
    print(r.stdout + r.stderr)
    check(r.returncode == 0 and glob.glob(s.path("report", "*", "summary.md")),
          "the analysis merges both units")


def scen_cut(s):
    if "A" not in s.procs or s.procs["A"].poll() is not None:
        s.unit("A", 1)
        s.unit("B", 2)
        s.run_unit("A", role="listener")
        s.wait(lambda: s.status("A").get("state") == "listening", 30, "A listens")
    s.run_unit("B", role="caller")
    s.wait(lambda: s.status("B").get("state") == "running" and
           s.status("B").get("step", 0) >= 2, 300, "B in step 2")
    s.stop("B", signal.SIGKILL)
    subprocess.run(["ip", "netns", "exec", "ftB", "pkill", "-KILL", "-x", "fartd"],
                   capture_output=True)
    t0 = time.time()
    s.wait(lambda: s.status("A").get("last_outcome") == "peer lost", 200,
           "A ends the run with peer lost")
    print("A noticed the loss after %.0f s" % (time.time() - t0))
    s.wait(lambda: s.status("A").get("state") == "listening", 60,
           "the listener listens again after the loss")
    s.wait(lambda: s.status("A").get("state") == "listening" and
           "tx_enable = no" in open(s.path("A", "run", "fartd-wait.ini")).read(), 30,
           "the listener is silent again after the loss")
    ev = open(s.runs("A")[-1] + "/events.jsonl").read()
    check('"type":"fallback"' in ev, "A fell back to the control channel")


def scen_pa(s):
    # A caller (A) and a listener (B): the caller always leads, so the
    # clipped hellos of the PA levels can no longer make both units send a
    # plan (the old leader election, skipped until the roles).
    s.stop("A")
    for allow_b, want in ((True, "ran"), (False, "skipped")):
        s.unit("A", 1, "pa_allow = yes\n")
        s.unit("B", 2, "pa_allow = yes\n")
        s.run_unit("A", antenna=True, profiles="1,2", role="caller")
        s.wait(lambda: s.status("A").get("state") == "calling", 30, "A calls")
        s.run_unit("B", antenna=allow_b, profiles="1,2", role="listener")
        s.wait(lambda: s.status("A").get("state") in ("done", "failed", "stopped"), 1200,
               "the caller completes the PA run (%s)" % want)
        s.stop("B")
        ra = s.runs("A")[-1]
        sa = summary(ra)
        pa = [r for r in sa["results"] if r["step"].split()[1] not in ("bench", "b+9")]
        print("PA results:", [(r["step"], r["v"], r["why"], r.get("rx")) for r in pa])
        inis = {os.path.basename(p): open(p).read() for p in glob.glob(ra + "/fartd-*.ini")}
        pa_inis = [k for k, v in inis.items() if "pa_allow = yes" in v]
        if allow_b:
            check(sum(r["v"] == "ok" for r in pa) >= 3 and not any(r["v"] == "fail" for r in pa),
                  "PA steps run when both allow")
            check(any("--pa-allow" in v or "pa_allow = yes" in v for v in inis.values()),
                  "the PA step ini allows the PA")
            # the RX gain of the PA steps: reduced, the bursts near -25 dBFS
            steps = [json.loads(x) for x in open(os.path.join(ra, "steps.jsonl"))]
            for st in [x for x in steps if "rx" in x and x["level"].startswith("pa")]:
                rssi = (st.get("tests", {}).get("per256 BA") or {}).get("rssi_mean")
                check(st["rx"]["r"] > 30 and rssi is not None and -35 < rssi < -15,
                      "%s: RX -%.0f dB, PER frames at %s dBFS" % (st["step"], st["rx"]["r"],
                                                                  rssi))
        else:
            check(all(r["v"] == "skip" for r in pa), "PA steps skipped without B's antenna")
            check(all("other unit" in r["why"] for r in pa),
                  "reason names the peer")
            # A allowed the PA while waiting (its own interlock); after the
            # association no ini of the run does.
            check(not [k for k in pa_inis if not k.startswith("fartd-wait")],
                  "no ini of the run allows the PA")
        for k, v in inis.items():
            for line in v.splitlines():
                if line.startswith("levels"):
                    check(":1:-7.5" not in line and ":1:-9.5" not in line,
                          "%s: no PA level above -20.5 dB" % k)


def scen_range(s):
    s.stop("A")
    for name, x, want in (
            # 30 cm: x about -20 dBFS (with no path loss at all x would be
            # about -17.5 dBFS: the bench level of -63 dBm against full scale
            # at about -45.5 dBm); the PA levels need up to 100 dB less gain
            ("30 cm", -20.0, {"2W": "ok"}),
            ("street", -75.0, {"bench": "too weak", "50mW": "ok", "100mW": "ok", "1W": "ok",
                               "2W": "ok"}),
            ("field", -150.0, {"bench": "too weak", "b+9": "too weak", "1W": "ok",
                               "2W": "ok"})):
        print("-- %s: x %.0f dBFS" % (name, x), flush=True)
        s.start_medium(x)
        s.unit("A", 1, "pa_allow = yes\n")
        s.unit("B", 2, "pa_allow = yes\n")
        t0 = time.time()
        s.run_unit("B", antenna=True, profiles="1", role="listener")
        s.wait(lambda: s.status("B").get("state") == "listening", 30, "B listens")
        time.sleep(5)
        s.run_unit("A", antenna=True, profiles="1", role="caller")
        s.wait(lambda: s.status("B").get("state") == "running", 300,
               "%s: the units find each other" % name)
        print("%s: associated after %.0f s" % (name, time.time() - t0))
        s.wait(lambda: s.status("A").get("state") in ("done", "failed", "stopped"), 900,
               "%s: the caller completes the run" % name)
        s.stop("B")
        ra = s.runs("A")[-1]
        sa = summary(ra)
        res = {r["step"].split()[1]: r for r in sa["results"]}
        print("%s results:" % name, [(r["step"], r["v"], r["why"], r.get("rx"))
                                     for r in sa["results"]])
        print("%s plan: %s" % (name, json.dumps((sa.get("plan") or {}).get("levels"))))
        # A level that the plan expects below the SNR limit of profile 1
        # still runs within weak_margin_db (the estimate has an error of a
        # few dB on the units): it may fail with low SNR, that is the
        # result of the measurement there (field: 50 mW at about 0 dB SNR).
        # It may also end with no goodput: the 1500 byte frames are lost
        # near the limit while the short PER frames come through (in the
        # field at 100 mW and 8 dB SNR, the 4 frames of B and their
        # repeats lost).
        plan = sa.get("plan") or {}
        # the backend of each unit, in the summary, the meta and the plan
        meta = json.load(open(os.path.join(ra, "meta.json")))
        check(sa.get("backends") == {"A": "virtual", "B": "virtual"} and
              meta.get("backend") == "virtual" and
              plan.get("backend") == {"A": "virtual", "B": "virtual"},
              "%s: the backends recorded: %s, %s" % (name, sa.get("backends"), plan.get("backend")))
        # The path estimates of the plan are those of the medium (once
        # B took the frame of a message that left at 2 W for one at bench9,
        # reported +23.5 dBFS, and the plan skipped every PA level).
        xs = [plan.get("x_a"), plan.get("x_b")]
        check(any(v is not None for v in xs) and
              all(v is None or abs(v - x) < 6.0 for v in xs),
              "%s: path estimates of the plan %s, medium %.0f dBFS" % (name, xs, x))
        lim = 7.0                   # PROFILES[1] of field-test.py
        nf = [v for v in (plan.get("nf_a"), plan.get("nf_b")) if v is not None]

        def marginal(r):
            lv = {v: k for k, v in LEVEL_SHORT.items()}.get(r["step"].split()[1])
            rec = (plan.get("levels") or {}).get(lv) or {}
            es = [rec[k] for k in ("e_a", "e_b") if rec.get(k) is not None]
            return bool(nf and es and min(es) - max(nf) < lim)
        fails = [r for r in sa["results"] if r["v"] == "fail"]
        check(all(marginal(r) and ("low SNR" in r["why"] or r["why"] == "no goodput")
                  for r in fails),
              "%s: no step fails, but low SNR below the limit: %s" %
              (name, [(r["step"], r["why"]) for r in fails]))
        check(sum(r["v"] == "ok" for r in sa["results"]) >= 3, "%s: at least 3 steps" % name)
        for lv, w in want.items():
            r = res.get(lv, {})
            if w == "ok":
                check(r.get("v") == "ok", "%s: %s ok (%s)" % (name, lv, r.get("why")))
            else:
                check(r.get("v") == "skip" and r.get("why", "").startswith(w),
                      "%s: %s skipped %s (%s %s)" % (name, lv, w, r.get("v"), r.get("why")))
        for line in open(os.path.join(ra, "steps.jsonl")):
            st = json.loads(line)
            if "rx_plan" not in st:
                continue
            rssi = (st.get("tests", {}).get("per256 BA") or {}).get("rssi_mean")
            print("  %s: RX -%.1f dB plan %s, PER frames at A %s dBFS, check %s" %
                  (st["step"], st["rx"]["r"], st["rx_plan"].get("r"), rssi,
                   st.get("rx_check", {}).get("probe")))
            if rssi is not None and st["rx"]["r"] > 0:
                check(-35 < rssi < -12, "%s %s: the bursts near the target (%.1f dBFS)" %
                      (name, st["step"], rssi))
    s.start_medium()


def scen_nopa(s):
    s.stop("A")
    s.start_medium(-150.0)
    s.unit("A", 1, "pa_allow = yes\n")
    s.unit("B", 2, "pa_allow = yes\nanswer_s = 30\n")
    s.run_unit("B", antenna=False, profiles="1", role="listener")
    s.wait(lambda: s.status("B").get("state") == "listening", 30, "nopa: B listens")
    st = s.status("B")
    check(st.get("pa_local") is False and st.get("pa_conf") is True,
          "nopa: the listener runs without the PA (no antenna answer)")
    s.run_unit("A", antenna=True, profiles="1", role="caller")
    s.wait(lambda: s.status("B").get("heard_n", 0) >= 1, 180,
           "nopa: the listener heard the caller, answered and went silent again")
    sb, sa = s.status("B"), s.status("A")
    print("nopa: listener %s, caller %s" % (
        {k: sb.get(k) for k in ("state", "heard_n", "heard_snr", "heard_call", "txl")},
        {k: sa.get(k) for k in ("state", "call_s", "call_lv", "call_heard", "txl")}))
    ev = session(s, "B")
    nopa = [e for e in ev if e["type"] == "answer_no_pa"]
    check(bool(nopa) and nopa[0].get("callsign") == s.calls["A"] and
          nopa[0].get("why") == "antenna not confirmed" and
          all(lv.startswith("bench") for lv in nopa[0].get("levels", ["x"])),
          "nopa: answer_no_pa with the caller and only levels without the PA: %s" % nopa[:1])
    check(isinstance(sb.get("heard_snr"), (int, float)) and sb.get("heard_call") == s.calls["A"],
          "nopa: the SNR of the caller in the listener's status")
    check(not any(e["type"] == "associated" for e in ev), "nopa: no run")
    check(sa.get("state") == "calling" and sa.get("call_heard") is False and
          sa.get("call_s", 0) >= 30 and (sa.get("call_lv") or "").endswith("W"),
          "nopa: the caller calls up to a PA level and has no reply")
    s.stop("A")
    s.stop("B")
    s.start_medium()


def scen_stop(s):
    # the listener of "cut" may still listen: one runner per unit
    s.stop("A")
    s.unit("A", 1)
    s.run_unit("A", role="listener")
    s.wait(lambda: s.status("A").get("state") == "listening", 30, "A listens")
    s.stop("A")
    st = s.status("A")
    check(st.get("state") == "stopped" and "operator" in st.get("reason", ""),
          "SIGTERM: stopped by the operator")


def scen_multi(s):
    """One LISTENER (B), left alone; three CALLER runs of A at different
    distances, one after the other: 30 cm (strong: the PA levels
    overload B at full gain), street, field. B listens again after each
    run, each run has its own directory on both units."""
    s.stop("A")
    s.stop("B")
    s.start_medium(-20.0)
    s.unit("A", 1, "pa_allow = yes\n")
    s.unit("B", 2, "pa_allow = yes\n")
    old_a, old_b = set(s.runs("A")), set(s.runs("B"))      # of earlier scenarios
    s.run_unit("B", antenna=True, profiles="1", role="listener")
    s.wait(lambda: s.status("B").get("state") == "listening", 30, "B listens")
    for i, (name, x) in enumerate((("30 cm", -20.0), ("street", -75.0), ("field", -115.0))):
        subprocess.run([os.path.join(s.a.build, "tools/channeld/fart-channeld"), "ctl",
                        s.sock + ".ctl", "link", "A", "<->", "B", "gain_db=%.1f" % (x + 93.0)],
                       capture_output=True)
        t0 = time.time()
        s.run_unit("A", antenna=True, profiles="1", role="caller")
        s.wait(lambda: s.status("A").get("state") in ("done", "failed", "stopped"), 900,
               "multi %s: the caller ends its run" % name)
        print("multi %s: caller %s after %.0f s: %s" % (
            name, s.status("A").get("state"), time.time() - t0, s.status("A").get("reason")))
        check(s.status("A").get("state") == "done", "multi %s: the run is complete" % name)
        s.procs["A"].wait(30)
        s.wait(lambda: s.status("B").get("state") == "listening" and
               s.status("B").get("runs_ok", 0) + s.status("B").get("runs_failed", 0) == i + 1,
               90, "multi %s: the listener listens again" % name)
    rb = [d for d in s.runs("B") if d not in old_b]
    ra = [d for d in s.runs("A") if d not in old_a]
    check(len(rb) == 3 and len(ra) == 3, "multi: three run directories on each unit")
    nos = [json.load(open(os.path.join(d, "meta.json"))).get("run_no") for d in rb]
    check(nos == [1, 2, 3], "multi: run numbers of the listener %s" % nos)
    sess = session(s, "B")
    check(sum(e["type"] == "run_end" for e in sess) == 3 and
          sum(e["type"] == "caller_heard" for e in sess) >= 3,
          "multi: one session log of the listener ties the three runs")
    ovl = [e for e in sess if e["type"] in ("rx_overload", "rx_energy")]
    print("multi: %d overload events at the listener" % len(ovl))
    s.stop("B")
    s.start_medium()


def pair(s, tag, call_a=None, call_b=None):
    """A caller A and a listener B, both with the host name of the image,
    linht, on profile 1. Returns the run directories of A and B."""
    s.stop("A")
    s.stop("B")
    s.unit("A", 1, callsign=call_a)
    s.unit("B", 2, callsign=call_b)
    old = set(s.runs("A")) | set(s.runs("B"))
    s.run_unit("B", profiles="1", role="listener", host="linht")
    s.wait(lambda: s.status("B").get("state") == "listening", 30, "%s: B listens" % tag)
    s.run_unit("A", profiles="1", role="caller", host="linht")
    s.wait(lambda: s.status("A").get("state") in ("done", "failed", "stopped") or
           s.status("A").get("state") == "calling" and s.status("A").get("wait_s", 0) > 150,
           600, "%s: the caller ends its run" % tag)
    print("%s: caller %s (%s), listener %s" % (
        tag, s.status("A").get("state"), s.status("A").get("reason"), s.status("B").get("state")))
    ra = [d for d in s.runs("A") if d not in old]
    rb = [d for d in s.runs("B") if d not in old]
    check(s.status("A").get("state") == "done" and len(ra) == 1,
          "%s: the run is complete: %s" % (tag, [os.path.basename(x) for x in ra]))
    ev = session(s, "B")
    check(any(e["type"] == "caller_heard" for e in ev) and
          not any(e["type"] == "listen_silent" for e in ev),
          "%s: the listener heard the caller and got its messages" % tag)
    s.stop("A")
    s.stop("B")
    return ra, rb


def scen_twins(s):
    """Two units with the host name of the image: each unit must take the
    messages of the other by callsign and node address, not drop them as
    its own because of the same host name."""
    ra, rb = pair(s, "twins")
    check(ra and rb and ra[0].endswith("-N5CALL-A-0x0001") and rb[0].endswith("-N5CALL-B-0x0002"),
          "twins: the run directories have the callsign and the address")
    m = json.load(open(os.path.join(ra[0], "meta.json"))) if ra else {}
    check(m.get("host") == "linht" and m.get("unit") == "N5CALL-A-0x0001",
          "twins: the host name is in the meta as information")


def scen_samecall(s):
    """One callsign on both units, two node addresses: the node address
    tells them apart, in the messages and in the run directories."""
    ra, rb = pair(s, "samecall", "N5CALL", "N5CALL")
    check(ra and rb and os.path.basename(ra[0])[:16] == os.path.basename(rb[0])[:16] and
          ra[0].endswith("-N5CALL-0x0001") and rb[0].endswith("-N5CALL-0x0002"),
          "samecall: one run id, two run directories: %s %s" % (ra, rb))
    out = s.path("report-samecall")
    r = subprocess.run([sys.executable,
                        os.path.join(s.a.src, "platform/linht/field-test/field-test-analyse.py"),
                        "-o", out, s.path("A", "state"), s.path("B", "state")],
                       capture_output=True, text=True)
    md = os.path.join(out, os.path.basename(ra[0])[:16] if ra else "-", "summary.md")
    txt = open(md).read() if os.path.exists(md) else ""
    check(r.returncode == 0 and "- A: N5CALL-0x0001" in txt and "- B: N5CALL-0x0002" in txt,
          "samecall: the analysis merges both units: %s" % r.stdout[-300:])


def scen_qrm(s):
    s.stop("A")
    s.stop("B")
    s.unit("A", 1)
    s.unit("B", 2)
    chctl = [os.path.join(s.a.build, "tools/channeld/fart-channeld"), "ctl", s.sock + ".ctl"]
    subprocess.run(chctl + ["station", "A", "qrm_kind=fm", "qrm_dbfs=-40",
                            "qrm_offset_hz=3000"], capture_output=True)
    s.run_unit("B", profiles="1", role="listener")
    s.wait(lambda: s.status("B").get("state") == "listening", 30, "qrm: B listens")
    s.run_unit("A", profiles="1", role="caller")
    s.wait(lambda: s.status("A").get("busy") == "busy", 60, "qrm: the caller shows QRM")
    st = s.status("A")
    print("qrm: caller %s, busy %s %s %s %%, snapshots %s" % (
        st.get("state"), st.get("busy"), st.get("busy_cause"), st.get("busy_pct"),
        st.get("iq_snaps")))
    time.sleep(40)
    ev = session(s, "B")
    check(not any(e["type"] == "caller_heard" for e in ev),
          "qrm: the caller did not transmit over the FM signal")
    check(s.status("A").get("busy") == "busy" and "carrier" in s.status("A").get("busy_cause", ""),
          "qrm: the caller still shows the signal: %s" % s.status("A").get("busy_cause"))
    snaps = glob.glob(s.path("A", "state", "iq", "*.sigmf-data")) + \
        glob.glob(s.path("A", "state", "*", "iq", "*.sigmf-data"))
    check(len(snaps) >= 1 and s.status("A").get("iq_snaps", 0) >= 1,
          "qrm: an I/Q snapshot of the signal: %s" % snaps)
    check(any(e["type"] == "channel_busy" and e.get("state") == "busy" for e in session(s, "A")),
          "qrm: the busy channel is in the session log of the caller")
    subprocess.run(chctl + ["station", "A", "qrm_dbfs=none"], capture_output=True)
    s.wait(lambda: any(e["type"] == "caller_heard" for e in session(s, "B")), 120,
           "qrm: without the signal the listener hears the caller")
    s.stop("A")
    s.stop("B")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--src", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("scen", nargs="*", default=["run", "cut", "pa", "range", "nopa", "stop", "multi",
                                                "twins", "samecall", "qrm"])
    a = ap.parse_args()
    s = Sim(a)
    s.start_medium()
    try:
        for sc in a.scen:
            print("== %s" % sc, flush=True)
            globals()["scen_" + sc](s)
    finally:
        s.cleanup()
    print("%d failures" % len(FAILS))
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
