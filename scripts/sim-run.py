#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
FART software simulation with real I/Q and real IP traffic.

Runs inside the simulation container (scripts/sim-docker.sh starts it):
fart-channeld in real-time mode and N fartd, each in its own network
namespace with radio0 = 10.73.0.K/24. Then ping, iperf3 and the traffic
generator of fartd measure the network, and fart-phytest and fart-macsim
give the estimates for the same parameters.

Every number in the output comes from a command that this script runs.
The commands are in commands.log, the raw output next to it.

Needs root in the container (CAP_NET_ADMIN, CAP_SYS_ADMIN, /dev/net/tun).
"""
import argparse
import csv
import json
import math
import os
import re
import shlex
import shutil
import subprocess
import sys
import time

NAMES = "ABCD"
SUBNET = "10.73.0."
PREFIX6 = "fd00:73::"     # radio prefix (/64) of the IPv6 scenarios
CW_MIN = 31  # FART_MAC_DEF_CW_MIN
# Es/N0 of the weak link of the scenario "noisy", at the mean level of the
# burst: on the steep part of the PER curve of the receiver, 0.5 dB below
# the grid point of 1 % PER with the default code of the profile
# (fart-phytest per, make phy-tables: build/tables/phy/per_pN.csv).
WEAK_ESN0_DB = {1: 3.5, 2: 4.5, 3: 8.0, 4: 11.0, 7: 2.5, 8: 4.5, 9: 8.0, 10: 11.0, 11: 16.5}
SCENARIOS = ["estimate", "clean", "contention", "noisy", "hidden", "outage", "capture",
             "hotspot", "silent", "auth", "turnaround", "ipv6", "hcmix", "order"]
# MAC timing of the LinHT handheld with the alsa backend, as measured and
# as set in platform/linht/configs/fartd.ini (the operator's manual, chapter
# "The LinHT hardware", section "Timing"): block
# 1.024 ms, turnaround 3.5 ms, contention window 7, and the receiver
# latency of the profile: 10 blocks on the GMSK profile 1 (the receiver
# needs up to 17 ms for a frame of 1500 bytes), 5 blocks on the linear profiles 2 to 13
# (they answer after 4 to 5 ms).
HW_BLOCK_MS = 1.024
HW_TURNAROUND_US = 3500
HW_CW_MIN = 7


def hw_rx_latency_blocks(profile):
    """Receiver latency of the LinHT timing in blocks, [profile N]
    phy_rx_latency_us of platform/linht/configs/fartd.ini."""
    return 10 if profile == 1 else 5
# Scenario "aggregation": (name, MPDUs per aggregate, airtime limit in ms,
# LinHT timing). 250 ms is the compiled-in airtime limit; 800 ms holds 16
# MPDUs of 1500 bytes on profile 10.
AGG_CASES = [("off", 1, 250, False), ("16 / 250 ms", 16, 250, False),
             ("16 / 800 ms", 16, 800, False),
             ("off, LinHT timing", 1, 250, True),
             ("16 / 800 ms, LinHT timing", 16, 800, True)]
# Scenario "hc": typical periodic flows for header compression (voice
# and games), as real UDP datagrams: (name, datagrams per second,
# UDP payload bytes, both ways). The voice payload is the codec
# frame plus a 12-byte RTP header.
HC_FLOWS = {
    1: [("PTT voice 16 B per 40 ms, one way", 25, 16 + 12, False)],
    2: [("PTT voice 16 B per 40 ms, one way", 25, 16 + 12, False),
        ("game 40 B at 10 Hz, both ways", 10, 40, True)],
    4: [("voice 20 B per 20 ms, one way", 50, 20 + 12, False),
        ("game 40 B at 10 Hz, both ways", 10, 40, True)],
    11: [("voice 20 B per 20 ms, one way", 50, 20 + 12, False),
         ("game 40 B at 30 Hz, both ways", 30, 40, True)],
}
# Scenario "relay": (name, COPE, MPDUs per aggregate or None for the
# value of the profile). The baseline without relay is run first.
RELAY_CASES = [("relay", False, None), ("relay+COPE", True, None),
               ("relay, no aggregation", False, 1),
               ("relay+COPE, no aggregation", True, 1)]
# RTS threshold of the scenario "relay": the two clients are hidden from
# each other, so their long frames go with RTS/CTS; the short packets of
# the game flow do not.
RELAY_RTS = 200
# Game-like flow of the scenario "relay": UDP payload bytes, datagrams per
# second in each direction (25 kHz, 110 kHz profile).
RELAY_GAME = (40, 2, 10)
# Scenario "order": a game-like UDP flow with datagrams of mixed sizes
# (UDP payload bytes, used in turn), like the snapshots, the gamestate
# fragments and the commands of Quake III, at ORDER_RATE datagrams per
# second in each direction (25 kHz, 110 kHz profile). The heavy list at
# ORDER_HEAVY_RATE from A takes more than half of the airtime, and a best
# effort flow of ORDER_BACKGROUND from A at the same time waits behind it,
# so the traffic classes of A must demote the heavy flow.
ORDER_SIZES = (60, 1200, 60, 300, 60, 800, 120, 1200, 60, 400)
ORDER_RATE = (20, 40)
ORDER_HEAVY = (60, 1200, 1200, 300, 1200)
ORDER_HEAVY_RATE = 60
ORDER_BACKGROUND = (1200,)
# Not in the default list: they take 15 to 40 minutes.
OPTIONAL_SCENARIOS = ["aggregation", "hc", "harq", "relay", "access", "starve"]
# Scenario "harq": the weak link A <-> C at these Es/N0 offsets (dB) from
# WEAK_ESN0_DB, and a walk away from +6 to -4 dB in steps of 1 dB. The
# modes: no combining, Chase combining with the default MAC, the same
# without aggregation (as measured over a cable),
# incremental redundancy, and a mixed network in which C does not combine
# (traffic both ways). Each mode gives the options of all stations and
# those of single stations.
HARQ_LEVELS_DB = (0.5, -1.0, -2.5)
HARQ_MODES = [("off", ["-o", "phy.harq=no"], {}),
              ("chase", ["-o", "phy.harq=yes"], {}),
              ("chase-noagg", ["-o", "phy.harq=yes", "-o", "mac.agg_max_frames=1"], {}),
              ("ir", ["-o", "phy.harq_ir=yes"], {}),
              ("mixed", ["-o", "phy.harq=yes"], {"C": ["-o", "phy.harq=no"]})]
# Checks of the scenario "harq" at the lowest level, on the number of
# MSDUs delivered in the run (about 15 of 1500 bytes in 60 s on profile 1,
# so the counts carry a counting noise of a few MSDUs): Chase combining
# with the default MAC delivers no fewer than the run without aggregation
# within HARQ_SIGMA standard deviations of the difference, and more than
# the run without combining by at least as much; A sends a BLOCK_ACK_REQ
# to C only after it gave up an MSDU (rule 3 and the expired head of a
# window). In the mixed network A recovers frames of C and C, which does
# not combine, sends no more requests than it gave up MSDUs, and A to C
# delivers what the run without combining delivers. At the highest level
# both directions deliver.
HARQ_SIGMA = 2.0


class StepError(Exception):
    pass


class Sim:
    def __init__(self, args):
        self.a = args
        self.n = args.stations
        self.names = NAMES[: self.n]
        self.out = os.path.abspath(args.out)
        self.bin_channeld = os.path.join(args.build, "tools/channeld/fart-channeld")
        self.bin_fartd = os.path.join(args.build, "src/daemon/fartd")
        self.bin_fartctl = os.path.join(args.build, "tools/fartctl/fartctl")
        self.bin_macsim = os.path.join(args.build, "tools/sim/fart-macsim")
        self.bin_phytest = os.path.join(args.build, "tools/phytest/fart-phytest")
        self.bin_keygen = os.path.join(args.build, "tools/keygen/fart-keygen")
        self.ip_map = {}
        self.run_dir = "/run/fart-sim"
        self.sock = os.path.join(self.run_dir, "m.sock")
        self.procs = {}
        self.rows = []
        self.failed = []
        self.scen = "setup"
        self.cmdlog = open(os.path.join(self.out, "commands.log"), "a")
        self.profile = self.read_profile()
        slow = self.profile["net1500_bps"] < 25000
        k = 0.5 if args.quick else 1.0
        self.t_tcp = int((90 if slow else 40) * k)
        self.t_udp = int((60 if slow else 30) * k)
        self.t_raw = int((60 if slow else 30) * k)
        self.mtu = 1500
        self.rtt_cache = {}
        self.cw_min = CW_MIN
        self.macsim_opts = []   # MAC timing options of fart-macsim, after --phy
        self.suffix = ""        # added to the test name of each row
        self.sub = ""           # subdirectory of the output files of a scenario
        self.t_start = None     # wall clock when all stations knew each other
        self.mt_start = None

    # ------------------------------------------------------------ helpers

    def log(self, msg):
        print("[%s] %s" % (time.strftime("%H:%M:%S"), msg), flush=True)

    def logcmd(self, cmd):
        self.cmdlog.write("[%s] %s\n" % (self.scen, " ".join(shlex.quote(c) for c in cmd)))
        self.cmdlog.flush()

    def path(self, name):
        d = os.path.join(self.out, self.scen, self.sub)
        os.makedirs(d, exist_ok=True)
        return os.path.join(d, name)

    def run(self, cmd, timeout=60, save=None, check=True):
        """Run a command, return stdout. Raises StepError with the reason."""
        self.logcmd(cmd)
        try:
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        except subprocess.TimeoutExpired:
            raise StepError("timeout after %d s: %s" % (timeout, " ".join(cmd)))
        if save:
            with open(self.path(save), "w") as f:
                f.write(r.stdout)
                if r.stderr:
                    f.write("\n--- stderr ---\n" + r.stderr)
        if check and r.returncode != 0:
            raise StepError("exit %d: %s: %s" % (r.returncode, " ".join(cmd),
                                                 (r.stderr or r.stdout).strip()[-300:]))
        return r.stdout

    def row(self, test, metric, value, unit="", note=""):
        test += self.suffix
        self.rows.append({"profile": self.profile["name"], "scenario": self.scen,
                          "test": test, "metric": metric, "value": value,
                          "unit": unit, "note": note})
        if isinstance(value, float):
            value = "%.3f" % value
        self.log("  %-28s %-22s %s %s %s" % (test, metric, value, unit, note))

    def ns(self, name):
        return ["ip", "netns", "exec", "fart" + name]

    def ip(self, name):
        # In the hotspot scenario the clients get their address from the
        # hotspot: ip_map has what fartctl reports.
        return self.ip_map.get(name, SUBNET + str(NAMES.index(name) + 1))

    def ip6(self, name, ll=False):
        """IPv6 address of a station: the interface identifier is
        ::ff:fe00:NNNN with the node address (fart/net.h)."""
        n = NAMES.index(name) + 1
        if ll:
            return "fe80::ff:fe00:%x%%radio0" % n
        return "%sff:fe00:%x" % (PREFIX6, n)

    def addr(self, name):
        return "0x%04x" % (NAMES.index(name) + 1)

    def ctl(self, name, *cmd):
        out = self.run([self.bin_fartctl, "-s", "%s/%s.ctl" % (self.run_dir, name),
                        "--json"] + list(cmd), timeout=10)
        return json.loads(out) if out.strip() else {}

    def chan_ctl(self, *cmd):
        return self.run([self.bin_channeld, "ctl", self.sock + ".ctl"] + list(cmd),
                        timeout=10)

    def read_profile(self):
        out = subprocess.run([self.bin_phytest, "profiles", "--csv"],
                             capture_output=True, text=True, check=True).stdout
        with open(os.path.join(self.out, "phy-profiles.csv"), "w") as f:
            f.write(out)
        for r in csv.DictReader(out.splitlines()):
            if int(r["id"]) == self.a.profile:
                for k in r:
                    if k not in ("name", "crc", "fec0", "fec1"):
                        r[k] = float(r[k])
                return r
        sys.exit("unknown PHY profile %d" % self.a.profile)

    # --------------------------------------------------- network up / down

    def start(self, medium, fartd_opts=(), channeld_opts=(), station_opts=None,
              discover=True):
        """Start the medium and the stations; wait until all know all
        (discover=False: do not wait)."""
        self.stop()
        self.t_start = self.mt_start = None
        os.makedirs(self.run_dir, exist_ok=True)
        rate = str(int(self.profile["fs"]))
        cmd = ["nice", "-n", "19", self.bin_channeld, "-c",
               os.path.join(self.a.src, "configs", medium), "-s", self.sock,
               "-r", rate, "-m", "realtime", "-i", "0"] + list(channeld_opts)
        self.logcmd(cmd)
        self.procs["medium"] = subprocess.Popen(
            cmd, stderr=open(self.path("medium.log"), "w"))
        self.wait_for(lambda: os.path.exists(self.sock + ".ctl"), 5,
                      "fart-channeld did not create its sockets")
        for name in self.names:
            ns = "fart" + name
            subprocess.run(["ip", "netns", "del", ns], capture_output=True)
            self.run(["ip", "netns", "add", ns])
            self.run(self.ns(name) + ["ip", "link", "set", "lo", "up"])
            self.spawn_fartd(name, (station_opts or {}).get(name, ()), common=fartd_opts)
        self.wait_for(lambda: all(os.path.exists("%s/%s.ctl" % (self.run_dir, n))
                                  for n in self.names), 10,
                      "a fartd did not start (see fartd-*.log)")

        def discovered():
            if not discover:
                return True
            for name in self.names:
                if self.procs[name].poll() is not None:
                    raise StepError("fartd %s exited (see fartd-%s.log)" % (name, name))
                st = self.ctl(name, "status")["status"]
                if st["neighbours"] < self.expected_neighbours(medium, name):
                    return False
            return True
        self.wait_for(discovered, 30, "the stations did not discover each other")
        self.run(self.ns("A") + ["ip", "-br", "addr", "show", "dev", "radio0"],
                 save="ip-addr-A.txt")
        self.run(self.ns("A") + ["ip", "-d", "link", "show", "dev", "radio0"],
                 save="ip-link-A.txt")
        self.run(self.ns("A") + ["tc", "qdisc", "show", "dev", "radio0"],
                 save="qdisc-A.txt")
        self.t_start = time.time()
        self.mt_start = self.ctl("A", "status")["status"]["medium_time_s"]

    def spawn_fartd(self, name, opts, log=None, common=()):
        """Start the fartd of one station in its namespace: the options of
        all stations (common), then those of this station (opts). log: the
        name of its log file (default fartd-NAME.log)."""
        cmd = self.ns(name) + [
            "nice", "-n", "19", self.bin_fartd, "-c",
            os.path.join(self.a.src, "configs", "node-%s.ini" % name.lower()),
            "-s", self.sock, "-p", str(self.a.profile),
            "-C", "%s/%s.ctl" % (self.run_dir, name),
            # the station key that fartd makes at its start, next to the
            # control socket (the working directory may be read-only)
            "-o", "auth.key=%s/%s.key" % (self.run_dir, name),
            "-o", "auth.known_keys=%s/%s.known_keys" % (self.run_dir, name)] + \
            list(common) + \
            (["-o", "profile %d.agg_max_frames=1" % self.a.profile]
             if self.a.no_aggregation else []) + \
            (["-o", "radio.backend=%s" % self.a.backend,
              "-o", "radio.fe_cmd=%s" % (os.path.join(self.a.build, "tools", "fe", "fart-fe") +
                                         (" --event-lag %d" % self.a.fe_event_lag
                                          if self.a.fe_event_lag else ""))]
             if self.a.backend != "virtual" else []) + list(opts)
        self.logcmd(cmd)
        self.procs[name] = subprocess.Popen(
            cmd, stderr=open(self.path(log or "fartd-%s.log" % name), "w"))

    def expected_neighbours(self, medium, name):
        if medium == "medium-hidden.ini" and name in "AC":
            return self.n - 2
        if medium == "medium-relay.ini" and name in "BC":
            return self.n - 2
        return self.n - 1

    def wait_for(self, cond, timeout, what):
        end = time.time() + timeout
        while time.time() < end:
            try:
                if cond():
                    return
            except (StepError, KeyError, ValueError):
                if any(p.poll() is not None for p in self.procs.values()):
                    raise
            time.sleep(0.2)
        raise StepError(what)

    def snapshot(self):
        """Save the counters of all stations and of the medium; check that
        the simulation kept real time."""
        if "medium" not in self.procs:
            return
        for name in self.names:
            try:
                self.run([self.bin_fartctl, "-s", "%s/%s.ctl" % (self.run_dir, name),
                          "--raw", "all"], save="fartctl-%s.txt" % name, timeout=10)
            except StepError as e:
                self.log("  fartctl %s: %s" % (name, e))
        try:
            stats = self.run([self.bin_channeld, "ctl", self.sock + ".ctl", "stats"],
                             save="medium-stats.txt", timeout=10)
            m = re.search(r"lag last ([\d.]+) ms, max ([\d.]+) ms, late blocks (\d+), "
                          r"resyncs (\d+)", stats)
            if self.t_start is None:
                # The stations never discovered each other, so there is no
                # start of the measurement: a row that says so.
                self.row("real time", "medium time / wall time", "--", "",
                         "stations not up")
            else:
                mt = self.ctl("A", "status")["status"]["medium_time_s"]
                wall = time.time() - self.t_start
                if wall > 5:
                    self.row("real time", "medium time / wall time",
                             (mt - self.mt_start) / wall, "")
            if m:
                self.row("real time", "max lag of the medium", float(m.group(2)), "ms")
                self.row("real time", "clock resyncs", int(m.group(4)), "",
                         "must be 0" if int(m.group(4)) else "")
                # A resync means that the host did not keep real time, so
                # the results of the scenario do not show the MAC.
                if int(m.group(4)):
                    self.failed.append("%s: %s clock resyncs of the medium, the host did not "
                                       "keep real time" % (self.scen, m.group(4)))
        except (StepError, KeyError) as e:
            self.log("  medium stats: %s" % e)

    def stop(self):
        if not self.procs:
            return
        self.snapshot()
        for name in self.names:
            p = self.procs.get(name)
            if p and p.poll() is None:
                p.terminate()
        for name in self.names:
            p = self.procs.get(name)
            if p:
                try:
                    p.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    p.kill()
        p = self.procs.get("medium")
        if p:
            p.terminate()
            try:
                p.wait(timeout=5)
            except subprocess.TimeoutExpired:
                p.kill()
        for name in self.names:
            subprocess.run(["ip", "netns", "del", "fart" + name], capture_output=True)
        subprocess.run(["pkill", "-x", "iperf3"], capture_output=True)
        self.procs = {}

    # --------------------------------------------------------------- tests

    def rtt_estimate_ms(self, size):
        """Mean RTT of an echo with `size` bytes of ICMP payload on an idle
        channel, from the MAC timing of the profile."""
        key = (size, self.cw_min, tuple(self.macsim_opts))
        if key not in self.rtt_cache:
            ts = self.timing(size + 28)
            ceil_b = lambda x: math.ceil(x / ts["block"] - 1e-9) * ts["block"]
            self.rtt_cache[key] = (0.5 * ts["block"] + 2 * ceil_b(ts["data"]) +
                                   ceil_b(ts["ack"] + ts["difs"]) +
                                   self.cw_min / 2.0 * ts["slot"])
        return self.rtt_cache[key]

    def link_estimate(self):
        """Goodput in bit/s of one saturated link without contention, from
        the MAC timing of the profile on the block grid: the MAC (the
        traffic generator of fartd), TCP and UDP."""
        ceil_b = lambda x, b: math.ceil(x / b - 1e-9) * b
        t = self.timing(self.mtu)
        cycle = (ceil_b(t["data"], t["block"]) + ceil_b(t["ack"] + t["difs"], t["block"]) +
                 self.cw_min / 2.0 * t["slot"])
        # TCP: per two segments one TCP ACK (40 B + 12 B options) comes back.
        ta = self.timing(52)
        cycle_ack = (ceil_b(ta["data"], ta["block"]) + ceil_b(ta["ack"] + ta["difs"], ta["block"]) +
                     self.cw_min / 2.0 * ta["slot"])
        return {"mac": 1e3 * 8.0 * self.mtu / cycle,
                "tcp": 1e3 * 2 * 8.0 * (self.mtu - 52) / (2 * cycle + cycle_ack),
                "udp": 1e3 * 8.0 * (self.mtu - 28) / cycle}

    @staticmethod
    def at_least(test, value, low, unit_scale=1e3, unit="kbit/s"):
        """A lower bound of a result: StepError below it."""
        if value is None or value < low:
            raise StepError("%s: %.1f %s, at least %.1f %s expected" %
                            (test, (value or 0.0) / unit_scale, unit, low / unit_scale, unit))
        return value

    def ping(self, src, dst, count=20, interval=None, size=56, label=None, to=None,
             max_lost=None, max_rtt_avg=None):
        """to: the destination address (default: the IPv4 address of dst).
        max_lost (echoes) and max_rtt_avg (ms): bounds of the result, the
        step fails beyond them."""
        test = label or "ping %s->%s %d B" % (src, dst, size)
        if interval is None:
            # One echo at a time on air: wait at least 3 x the expected RTT.
            interval = max(0.5, math.ceil(3 * self.rtt_estimate_ms(size) / 100.0) / 10.0)
        out = self.run(self.ns(src) + ["ping", "-n", "-c", str(count), "-i", str(interval),
                                       "-s", str(size), "-W", "5", to or self.ip(dst)],
                       timeout=int(count * (interval + 5) + 20),
                       save="ping-%s-%s-%d%s.txt" % (src, dst, size,
                                                    "-v6" if to and ":" in to else ""),
                       check=False)
        m = re.search(r"(\d+) packets transmitted, (\d+) received", out)
        if not m:
            raise StepError("%s: no ping summary" % test)
        sent, rcvd = int(m.group(1)), int(m.group(2))
        self.row(test, "loss", 100.0 * (sent - rcvd) / sent, "%", "%d/%d" % (rcvd, sent))
        m = re.search(r"= ([\d.]+)/([\d.]+)/([\d.]+)/([\d.]+) ms", out)
        if m:
            self.row(test, "rtt min", float(m.group(1)), "ms")
            self.row(test, "rtt avg", float(m.group(2)), "ms")
            self.row(test, "rtt max", float(m.group(3)), "ms")
        if max_lost is not None and sent - rcvd > max_lost:
            raise StepError("%s: %d of %d echoes lost, at most %d allowed" %
                            (test, sent - rcvd, sent, max_lost))
        if max_rtt_avg is not None and m and float(m.group(2)) > max_rtt_avg:
            raise StepError("%s: mean RTT %.1f ms, at most %.1f ms allowed" %
                            (test, float(m.group(2)), max_rtt_avg))
        return out

    def iperf_start(self, src, dst, secs, port=5201, udp_bps=None, udp_len=None, to=None):
        """to: the destination address (default: the IPv4 address of dst)."""
        v6 = bool(to and ":" in to)
        tag = "%s-%s-%s" % ("udp" if udp_bps else "tcp", src, dst)
        if udp_len:
            tag += "-%d" % udp_len
        if v6:
            tag += "-v6"
        cmd = self.ns(dst) + ["iperf3", "-s", "-1", "-J", "-p", str(port)]
        self.logcmd(cmd)
        server = subprocess.Popen(cmd, stdout=open(self.path("iperf3-server-%s.json" % tag), "w"),
                                  stderr=subprocess.DEVNULL)
        time.sleep(0.5)
        cmd = self.ns(src) + ["iperf3", "-c", to or self.ip(dst), "-p", str(port),
                              "-t", str(secs), "-i", "1", "-J", "--connect-timeout", "20000"]
        hdr = 20 if v6 else 0  # the IPv6 header is 20 bytes longer
        if udp_bps:
            cmd += ["-u", "-b", str(int(udp_bps)), "-l", str(udp_len or self.mtu - 28 - hdr)]
        else:
            # One segment per read: else the receiver counts the data only
            # when a 128 KiB block is full, which takes many seconds here.
            cmd += ["-l", str(self.mtu - 52 - hdr)]
            # Socket buffers of about 3 s of airtime. With the default
            # (autotuned) buffers the sender holds minutes of data at the
            # end of the test, and iperf3 can not close the test.
            cmd += ["-w", str(int(min(64000, max(6000, 3 * self.profile["net1500_bps"] / 8))))]
        self.logcmd(cmd)
        client = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        return (tag, server, client, secs)

    @staticmethod
    def parse_json(text):
        """iperf3 can print a warning line before its JSON document."""
        i = text.find("{")
        if i < 0:
            raise ValueError("no JSON")
        return json.JSONDecoder().raw_decode(text[i:])[0]

    def iperf_finish(self, job):
        """Wait for the test. Returns (client JSON, server JSON). The
        goodput is always taken from the server: it is the receiver."""
        tag, server, client, secs = job
        try:
            out, err = client.communicate(timeout=secs + 180)
        except subprocess.TimeoutExpired:
            client.kill()
            server.kill()
            raise StepError("iperf3 %s: no result %d s after the end of the test" % (tag, 180))
        finally:
            if server.poll() is None:
                try:
                    server.wait(timeout=60)
                except subprocess.TimeoutExpired:
                    server.kill()
        with open(self.path("iperf3-%s.json" % tag), "w") as f:
            f.write(out)
        try:
            cj = self.parse_json(out)
        except ValueError:
            cj = {"error": "no JSON output: %s" % (err or out)[-200:]}
        try:
            with open(self.path("iperf3-server-%s.json" % tag)) as f:
                sj = self.parse_json(f.read())
        except (OSError, ValueError):
            raise StepError("iperf3 %s: no result from the server; client: %s" %
                            (tag, cj.get("error", "ok")))
        # iperf3 sometimes can not close a test over its control connection
        # (a starved flow). The 1 s intervals of the receiver are then still
        # valid, if they cover the test.
        if len(sj.get("intervals", [])) < 0.9 * secs:
            raise StepError("iperf3 %s: the server saw only %d s of the %d s test; server: %s; "
                            "client: %s" % (tag, len(sj.get("intervals", [])), secs,
                                            sj.get("error", "ok"), cj.get("error", "ok")))
        return cj, sj

    @staticmethod
    def server_series(sj):
        """(start time, bits per second) of each 1 s interval at the receiver."""
        return [(i["sum"]["start"], i["sum"]["bits_per_second"]) for i in sj["intervals"]]

    def iperf_tcp_rows(self, test, job):
        cj, sj = job
        note = ("iperf3 client: " + cj["error"].strip()[:60]) if "error" in cj else ""
        if "sum_received" in sj.get("end", {}):
            bps = sj["end"]["sum_received"]["bits_per_second"]
        else:
            iv = sj["intervals"]
            bps = 8.0 * sum(i["sum"]["bytes"] for i in iv) / (iv[-1]["sum"]["end"] -
                                                              iv[0]["sum"]["start"])
            note = "from the 1 s intervals of the receiver; iperf3 server: " + \
                   sj.get("error", "no summary").strip()[:50]
        self.row(test, "TCP goodput", bps / 1e3, "kbit/s", note)
        end = cj.get("end", {})
        if "sum_sent" in end:
            self.row(test, "TCP retransmits", end["sum_sent"].get("retransmits", 0), "segments")
        st = (end.get("streams") or [{}])[0].get("sender", {})
        if "mean_rtt" in st:
            self.row(test, "TCP mean RTT", st["mean_rtt"] / 1e3, "ms")
        return bps

    def tcp(self, src, dst, secs=None, to=None):
        test = "iperf3 TCP %s->%s%s" % (src, dst, " IPv6" if to else "")
        return self.iperf_tcp_rows(test, self.iperf_finish(
            self.iperf_start(src, dst, secs or self.t_tcp, to=to)))

    def udp(self, src, dst, secs=None, size=None, to=None):
        """size: UDP payload in bytes (default: the largest for the MTU)."""
        test = "iperf3 UDP %s->%s%s" % (src, dst, " IPv6" if to else "")
        if size:
            test += " %d B" % size
        offered = 1.1 * self.profile["net1500_bps"]
        cj, sj = self.iperf_finish(self.iperf_start(src, dst, secs or self.t_udp,
                                                    udp_bps=offered, udp_len=size, to=to))
        if "end" not in sj or not (sj["end"].get("sum_received") or sj["end"].get("sum")):
            raise StepError("iperf3 UDP: no summary from the server: %s" % sj.get("error", "?"))
        s = sj["end"].get("sum_received") or sj["end"]["sum"]
        self.row(test, "UDP offered", offered / 1e3, "kbit/s")
        self.row(test, "UDP goodput", s["bits_per_second"] / 1e3, "kbit/s")
        self.row(test, "UDP jitter", s.get("jitter_ms", float("nan")), "ms")
        self.row(test, "UDP loss", s.get("lost_percent", float("nan")), "%",
                 "queue overflow at the sender included")
        return s["bits_per_second"]

    def tcp_pairs(self, pairs, label, starved_ok=False):
        """TCP on several pairs at the same time. starved_ok: a connection
        that can not even be opened is a result (goodput 0), not an error
        of the test; this happens with hidden terminals."""
        jobs = [self.iperf_start(s, d, self.t_tcp, port=5201 + i)
                for i, (s, d) in enumerate(pairs)]
        total = 0.0
        err = None
        for (s, d), job in zip(pairs, jobs):
            try:
                total += self.iperf_tcp_rows("%s %s->%s" % (label, s, d), self.iperf_finish(job))
            except StepError as e:
                if starved_ok and "unable to connect" in str(e):
                    self.row("%s %s->%s" % (label, s, d), "TCP goodput", 0.0, "kbit/s",
                             "iperf3 could not open the connection in 20 s")
                else:
                    err = e
        if err:
            raise err
        self.row(label, "TCP goodput, sum", total / 1e3, "kbit/s")

    def raw(self, pairs, label, secs=None, size=None):
        """Saturated traffic generator of fartd (no IP, no TCP): MAC goodput."""
        secs = secs or self.t_raw
        size = size or self.mtu
        srcs = sorted(set(s for s, _ in pairs))
        dsts = sorted(set(d for _, d in pairs))

        def snap():
            rx = {d: self.ctl(d, "test")["test"]["rx_bytes"] for d in dsts}
            mac = {s: self.ctl(s, "mac")["mac"] for s in srcs}
            t = self.ctl(dsts[0], "status")["status"]["time_s"]
            return rx, mac, t
        for s, d in pairs:
            self.ctl(s, "traffic", "%s,0,%d" % (self.addr(d), size))
        try:
            time.sleep(max(3.0, secs * 0.1))  # warm-up
            rx0, mac0, t0 = snap()
            time.sleep(secs)
            rx1, mac1, t1 = snap()
        finally:
            for s in srcs:
                self.ctl(s, "traffic", "off")
        time.sleep(2.0)
        dt = t1 - t0
        total = sum(rx1[d] - rx0[d] for d in dsts) * 8.0 / dt
        self.row(label, "MAC goodput", total / 1e3, "kbit/s",
                 "%d B MSDU, %.0f s" % (size, dt))
        data = sum(mac1[s]["tx_data"] - mac0[s]["tx_data"] for s in srcs)
        rts = sum(mac1[s]["tx_rts"] - mac0[s]["tx_rts"] for s in srcs)
        to = sum(mac1[s]["ack_timeout"] - mac0[s]["ack_timeout"] +
                 mac1[s]["cts_timeout"] - mac0[s]["cts_timeout"] for s in srcs)
        att = rts if rts else data
        if att:
            self.row(label, "failed attempts", min(100.0, 100.0 * to / att), "%",
                     "%d of %d" % (to, att))
        fail = sum(mac1[s]["tx_fail"] - mac0[s]["tx_fail"] for s in srcs)
        self.row(label, "MSDUs given up", fail, "")
        return total

    def step(self, what, fn, *args, **kw):
        """Run one test step. A failure is reported and does not stop the
        other steps."""
        try:
            return fn(*args, **kw)
        except StepError as e:
            self.failed.append("%s / %s: %s" % (self.scen, what, e))
            self.log("ERROR in %s: %s" % (what, e))
            self.row(what, "FAILED", str(e)[:200])
        except (KeyError, IndexError, ValueError) as e:
            self.failed.append("%s / %s: cannot parse the result: %r" % (self.scen, what, e))
            self.log("ERROR in %s: cannot parse the result: %r" % (what, e))
            self.row(what, "FAILED", "cannot parse the result: %r" % (e,))
        return None

    def scenario(self, name, fn):
        self.scen = name
        self.log("=== scenario %s (profile %d %s)" % (name, self.a.profile, self.profile["name"]))
        try:
            fn()
        except StepError as e:
            self.failed.append("%s: %s" % (name, e))
            self.log("ERROR in scenario %s: %s" % (name, e))
            self.row("scenario", "FAILED", str(e)[:200])
        finally:
            self.stop()

    # ----------------------------------------------------------- estimates

    def macsim(self, label, opts, msdu=None):
        csvp = self.path("macsim-%s.csv" % label.replace(" ", "-").replace(",", ""))
        out = self.run([self.bin_macsim, "--phy", str(self.a.profile)] + self.macsim_opts +
                       ["--msdu", str(msdu or self.mtu), "--duration", "900", "--seed", "1",
                        "--csv", csvp] + opts, timeout=300,
                       save="macsim-%s.txt" % label.replace(" ", "-").replace(",", ""))
        with open(csvp) as f:
            r = list(csv.DictReader(f))[0]
        return out, r

    def timing(self, msdu):
        """DATA and ACK airtime and the MAC timing from the header that
        fart-macsim prints (the same functions as in fartd)."""
        out = self.run([self.bin_macsim, "--phy", str(self.a.profile)] + self.macsim_opts +
                       ["--msdu", str(msdu), "-n", "2", "--duration", "1", "--warmup", "0"],
                       timeout=60)
        g = lambda pat: float(re.search(pat, out).group(1))
        return {"block": g(r"block ([\d.]+) ms"), "slot": g(r"slot ([\d.]+) ms"),
                "difs": g(r"DIFS ([\d.]+) ms"), "data": g(r"MSDU\) ([\d.]+) ms"),
                "ack": g(r"ACK ([\d.]+) ms")}

    def sc_estimate(self):
        p = self.profile
        self.row("PHY", "raw bit rate", p["rawbps"] / 1e3, "kbit/s", "fart-phytest profiles")
        self.row("PHY", "net rate, 1500 B frames", p["net1500_bps"] / 1e3, "kbit/s",
                 "airtime only, fart-phytest profiles")
        self.row("PHY", "airtime 1500 B", p["airtime1500_ms"], "ms", "fart-phytest profiles")

        # One saturated sender, no contention: closed form on the block grid.
        est = self.link_estimate()
        self.row("estimate single link", "MAC goodput", est["mac"] / 1e3, "kbit/s",
                 "8 L / (ceil(A_data) + ceil(A_ack + DIFS) + CWmin/2 slot)")
        self.row("estimate single link", "TCP goodput", est["tcp"] / 1e3, "kbit/s",
                 "2 segments + 1 TCP ACK per cycle, no collisions")
        self.row("estimate single link", "UDP goodput", est["udp"] / 1e3, "kbit/s",
                 "MAC goodput x (MTU - 28) / MTU")
        for size in (56, 512, 1400):
            self.row("estimate ping %d B" % size, "rtt avg", self.rtt_estimate_ms(size), "ms",
                     "T_B/2 + 2 ceil(A_data) + ceil(A_ack + DIFS) + CWmin/2 slot")

        # Frame-level simulation with the exact airtime of the PHY.
        _, r = self.macsim("single", ["-n", "2", "--traffic", "sink"])
        self.row("macsim single link", "MAC goodput", float(r["goodput_bps"]) / 1e3, "kbit/s",
                 "fart-macsim -n 2 --traffic sink")
        _, r = self.macsim("ring", ["-n", str(self.n)])
        self.row("macsim ring, %d stations" % self.n, "MAC goodput",
                 float(r["goodput_bps"]) / 1e3, "kbit/s", "fart-macsim -n %d" % self.n)
        self.row("macsim ring, %d stations" % self.n, "failed attempts",
                 100.0 * float(r["p_col"]), "%")
        self.row("model ring, %d stations" % self.n, "MAC goodput",
                 float(r["model_bps"]) / 1e3, "kbit/s", "Bianchi fixed point in fart-macsim")
        self.row("model ring, %d stations" % self.n, "failed attempts",
                 100.0 * float(r["model_p"]), "%")
        for rts in (0, 256):
            _, r = self.macsim("hidden rts %d" % rts, ["-n", "3", "--traffic", "sink",
                                                        "--hidden", "--rts", str(rts)])
            lab = "macsim hidden, RTS %s" % ("on" if rts else "off")
            self.row(lab, "MAC goodput", float(r["goodput_bps"]) / 1e3, "kbit/s",
                     "fart-macsim -n 3 --traffic sink --hidden --rts %d" % rts)
            self.row(lab, "failed attempts", 100.0 * float(r["p_col"]), "%")

    # ----------------------------------------------------------- scenarios

    def sc_clean(self):
        # The clean channel is the one scenario with bounds on every result,
        # so that a regression of the MAC or of the data path fails CI: no
        # echo may be lost, the mean RTT may be at most twice the estimate
        # of rtt_estimate_ms, and the goodput must reach a share of the
        # closed form of link_estimate. On profile 1 the simulation measures
        # 0.75 to 1.0 of the RTT estimate and 0.9 to 0.97 of the goodput
        # estimates, so the bounds leave room for a slower host and still
        # catch a link that lost half of its goodput.
        est = self.link_estimate()
        self.start("medium-clean.ini")
        pairs = [(a, b) for i, a in enumerate(self.names) for b in self.names[i + 1:]]
        for a, b in pairs:
            self.step("ping %s->%s" % (a, b), self.ping, a, b, max_lost=0,
                      max_rtt_avg=2 * self.rtt_estimate_ms(56))
        for size in (512, 1400):
            self.step("ping %d" % size, self.ping, "A", "B", size=size, max_lost=0,
                      max_rtt_avg=2 * self.rtt_estimate_ms(size))
        self.step("raw A->B", lambda: self.at_least(
            "fartd traffic A->B", self.raw([("A", "B")], "fartd traffic A->B"), 0.8 * est["mac"]))
        self.step("tcp A->B", lambda: self.at_least(
            "iperf3 TCP A->B", self.tcp("A", "B"), 0.5 * est["tcp"]))
        self.step("udp A->B", lambda: self.at_least(
            "iperf3 UDP A->B", self.udp("A", "B"), 0.8 * est["udp"]))

    def sc_contention(self):
        self.start("medium-clean.ini")
        ring = [(a, self.names[(i + 1) % self.n]) for i, a in enumerate(self.names)]
        self.step("raw ring", self.raw, ring, "fartd traffic ring, %d stations" % self.n)
        two = [("A", "B"), ("C", "D")] if self.n >= 4 else [("A", "B"), ("C", "B")]
        self.step("raw two pairs", self.raw, two, "fartd traffic two pairs")
        self.step("tcp two pairs", self.tcp_pairs, two, "iperf3 TCP two pairs")

    def sc_noisy(self):
        self.start("medium-noisy.ini")
        for a, b in (("A", "B"), ("A", "C"), ("B", "C")):
            self.step("ping %s->%s" % (a, b), self.ping, a, b, count=20)
        self.step("raw A->B", self.raw, [("A", "B")], "fartd traffic A->B (25 dB)")
        self.step("raw A->C", self.raw, [("A", "C")], "fartd traffic A->C (15 dB)")
        self.step("tcp A->B", self.tcp, "A", "B")
        self.step("tcp A->C", self.tcp, "A", "C")
        self.step("neighbours", lambda: self.run(
            [self.bin_fartctl, "-s", "%s/A.ctl" % self.run_dir, "neighbours"],
            save="neighbours-A.txt"))

        # Weak link: A <-> C at the Es/N0 where the PHY starts to lose
        # frames (fart-phytest per). Long frames suffer more than short ones.
        with open(os.path.join(self.a.src, "configs", "medium-noisy.ini")) as f:
            noise = float(re.search(r"^noise_dbfs\s*=\s*(-?[\d.]+)", f.read(), re.M).group(1))
        k = self.profile["fs"] / self.profile["symrate"]
        weak = WEAK_ESN0_DB[self.a.profile]
        # The mean level of a linear burst is below full scale (fart-phytest papr).
        out = subprocess.run([self.bin_phytest, "papr", "--profile", str(self.a.profile)],
                             capture_output=True, text=True, check=True).stdout
        mean_dbfs = float(next(csv.DictReader(out.splitlines()))["mean_dbfs"])
        gain = noise + weak - 10.0 * math.log10(k) - mean_dbfs
        self.step("weak link", self.chan_ctl, "link", "A <-> C", "gain_db=%.1f" % gain)
        self.row("weak link A<->C", "link gain", gain, "dB",
                 "Es/N0 = %.1f dB at noise %.0f dBFS" % (weak, noise))
        self.step("ping A->C weak", self.ping, "A", "C", count=20,
                  label="ping A->C weak 56 B")
        self.step("raw A->C weak 1500", self.raw, [("A", "C")], "fartd traffic A->C weak, 1500 B")
        self.step("raw A->C weak 300", self.raw, [("A", "C")], "fartd traffic A->C weak, 300 B",
                  size=300)

    def sc_hidden(self):
        base = self.scen
        for rts in (0, 256):
            self.scen = "%s-rts-%s" % (base, "on" if rts else "off")
            self.log("--- RTS/CTS %s" % ("on (threshold 256 B)" if rts else "off"))
            try:
                self.start("medium-hidden.ini", ["-o", "mac.rts_threshold=%d" % rts])
                self.step("ping A->B", self.ping, "A", "B")
                self.step("raw A,C->B", self.raw, [("A", "B"), ("C", "B")],
                          "fartd traffic A,C->B")
                self.step("tcp A,C->B", self.tcp_pairs, [("A", "B"), ("C", "B")],
                          "iperf3 TCP A,C->B", starved_ok=True)
            finally:
                self.stop()
        self.scen = base

    def sc_outage(self):
        self.start("medium-clean.ini")
        cut_s = 5.0

        def ping_outage():
            n, interval, at = 60, 0.5, 10.0
            cmd = self.ns("A") + ["ping", "-n", "-D", "-c", str(n), "-i", str(interval),
                                  "-W", "5", self.ip("B")]
            self.logcmd(cmd)
            p = subprocess.Popen(cmd, stdout=subprocess.PIPE, text=True)
            t0 = time.time()
            time.sleep(at)
            self.chan_ctl("link", "A <-> B", "gain_db=none", "for_ms=%d" % (cut_s * 1000))
            t_cut = time.time()
            out = p.communicate(timeout=n * interval + 60)[0]
            with open(self.path("ping-outage.txt"), "w") as f:
                f.write("# link A <-> B cut %.2f s after the start, for %.1f s\n" %
                        (t_cut - t0, cut_s))
                f.write(out)
            rep = [(float(m.group(1)), int(m.group(2)), float(m.group(3))) for m in
                   re.finditer(r"\[([\d.]+)\].*icmp_seq=(\d+).*time=([\d.]+) ms", out)]
            if not rep:
                raise StepError("ping printed no reply")
            m = re.search(r"(\d+) packets transmitted, (\d+) received", out)
            sent, rcvd = int(m.group(1)), int(m.group(2))
            self.row("ping A->B with a %.0f s cut" % cut_s, "loss", 100.0 * (sent - rcvd) / sent,
                     "%", "%d/%d" % (rcvd, sent))
            before = [r for r in rep if r[0] < t_cut]
            after = [r for r in rep if r[0] > t_cut]
            if not before or not after:
                raise StepError("no ping reply before or after the cut")
            self.row("ping A->B with a %.0f s cut" % cut_s, "silence",
                     after[0][0] - before[-1][0], "s", "last reply before -> first reply after")
            self.row("ping A->B with a %.0f s cut" % cut_s, "recovery after the cut ends",
                     after[0][0] - (t_cut + cut_s), "s")
            self.row("ping A->B with a %.0f s cut" % cut_s, "rtt max", max(r[2] for r in rep),
                     "ms", "datagrams that waited in the queue")
            with open(self.path("ping-outage.csv"), "w") as f:
                f.write("t_s,icmp_seq,rtt_ms\n")
                for t, seq, rtt in rep:
                    f.write("%.3f,%d,%.1f\n" % (t - t0, seq, rtt))
                f.write("# cut_start_s=%.3f cut_end_s=%.3f\n" % (t_cut - t0, t_cut - t0 + cut_s))

        def tcp_outage():
            secs = max(self.t_tcp, 40)
            at = secs * 0.4
            job = self.iperf_start("A", "B", secs)
            time.sleep(at + 0.5)
            self.chan_ctl("link", "A <-> B", "gain_db=none", "for_ms=%d" % (cut_s * 1000))
            res = self.iperf_finish(job)
            test = "iperf3 TCP A->B with a %.0f s cut" % cut_s
            self.iperf_tcp_rows(test, res)
            series = self.server_series(res[1])
            with open(self.path("tcp-outage.csv"), "w") as f:
                f.write("t_s,kbit_s\n")
                for t, b in series:
                    f.write("%.1f,%.2f\n" % (t, b / 1e3))
                f.write("# cut_start_s=%.1f cut_end_s=%.1f (receiver intervals)\n" %
                        (at, at + cut_s))
            zero = [t for t, b in series if b == 0 and t >= at - 1]
            back = [t for t, b in series if b > 0 and t >= at + cut_s]
            self.row(test, "seconds without data", len(zero), "s")
            if back:
                self.row(test, "recovery after the cut ends", back[0] - (at + cut_s), "s",
                         "first 1 s interval with data at the receiver")
            else:
                self.row(test, "recovery after the cut ends", float("nan"), "s",
                         "no data after the cut")

        self.step("ping with outage", ping_outage)
        time.sleep(5)
        self.step("tcp with outage", tcp_outage)

    def sc_harq(self):
        """HARQ: no combining, chase combining (default MAC and without
        aggregation), incremental redundancy and a mixed network on the weak
        link A <-> C, at fixed levels and on a walk away. Rows: MAC goodput
        and failed attempts (raw), the BLOCK_ACK_REQ frames of A, the
        counters of the combining and the CPU time of fartd C per received
        burst. Checks at the lowest level: see HARQ_NOAGG_SHARE."""
        with open(os.path.join(self.a.src, "configs", "medium-noisy.ini")) as f:
            noise = float(re.search(r"^noise_dbfs\s*=\s*(-?[\d.]+)", f.read(), re.M).group(1))
        k = self.profile["fs"] / self.profile["symrate"]
        out = subprocess.run([self.bin_phytest, "papr", "--profile", str(self.a.profile)],
                             capture_output=True, text=True, check=True).stdout
        mean_dbfs = float(next(csv.DictReader(out.splitlines()))["mean_dbfs"])
        weak = WEAK_ESN0_DB[self.a.profile]

        def gain(esn0):
            return noise + esn0 - 10.0 * math.log10(k) - mean_dbfs

        def cpu_s(name):
            with open("/proc/%d/stat" % self.procs[name].pid) as f:
                v = f.read().rsplit(")", 1)[1].split()
            return (int(v[11]) + int(v[12])) / os.sysconf("SC_CLK_TCK")

        def measure(label, mode, secs=None, src="A", dst="C"):
            phy0 = self.ctl(dst, "phy")["phy"]
            mac0 = self.ctl(src, "mac")["mac"]
            c0 = cpu_s(dst)
            g = self.raw([(src, dst)], label, secs=secs)
            c1 = cpu_s(dst)
            phy1 = self.ctl(dst, "phy")["phy"]
            mac1 = self.ctl(src, "mac")["mac"]
            bar = mac1["tx_bar"] - mac0["tx_bar"]
            gone = sum(mac1[k] - mac0[k] for k in ("tx_fail", "msdu_expired"))
            self.row(label, "BLOCK_ACK_REQ of %s" % src, bar, "", "%d MSDUs given up" % gone)
            n = g * (secs or self.t_raw) / (8.0 * self.mtu)
            results[(mode, src, dst, round(es - weak, 1))] = (n, bar, phy1["harq_recovered"] -
                                                              phy0["harq_recovered"], gone)
            bursts = (phy1["crc_ok"] + phy1["crc_fail"]) - (phy0["crc_ok"] + phy0["crc_fail"])
            if bursts:
                self.row(label, "fartd %s CPU per burst" % dst, 1e3 * (c1 - c0) / bursts, "ms",
                         "%d bursts" % bursts)
            if phy1["harq"]:
                for key in ("harq_stored", "harq_combined", "harq_recovered",
                            "harq_not_kept", "harq_freed", "harq_mismatch"):
                    self.row(label, key, phy1[key] - phy0[key], "")
                self.row(label, "harq memory", phy1["harq_mem_bytes"] / 1024.0, "KiB")
            return g

        base = self.scen
        results = {}
        es = weak
        for mode, opts, station_opts in HARQ_MODES:
            self.scen = "%s-%s" % (base, mode)
            self.log("--- HARQ %s" % mode)
            try:
                # The links of medium-noisy.ini at -20 dB are too weak for
                # the 110 kHz profiles to discover: B <-> C as strong as
                # A <-> B, A <-> C at the first level, then discovery.
                self.start("medium-noisy.ini", opts, station_opts=station_opts,
                           discover=False)
                self.chan_ctl("link", "B <-> C", "gain_db=-10")
                self.chan_ctl("link", "A <-> C", "gain_db=%.1f" % gain(weak + HARQ_LEVELS_DB[0]))
                self.wait_for(lambda: all(self.ctl(n, "status")["status"]["neighbours"] >= 2
                                          for n in self.names), 30,
                              "the stations did not discover each other")
                for d in HARQ_LEVELS_DB:
                    es = weak + d
                    self.step("weak link", self.chan_ctl, "link", "A <-> C",
                              "gain_db=%.1f" % gain(es))
                    self.step("raw %+.1f" % d, measure,
                              "harq %s, A->C at Es/N0 %.1f dB" % (mode, es), mode)
                    if mode == "mixed":
                        self.step("raw %+.1f C->A" % d, measure,
                                  "harq %s, C->A at Es/N0 %.1f dB" % (mode, es), mode,
                                  src="C", dst="A")

                def walk():
                    phy0 = self.ctl("C", "phy")["phy"]
                    rx0 = self.ctl("C", "test")["test"]["rx_bytes"]
                    t0 = self.ctl("C", "status")["status"]["time_s"]
                    self.ctl("A", "traffic", "%s,0,%d" % (self.addr("C"), self.mtu))
                    try:
                        for d in range(6, -5, -1):
                            self.chan_ctl("link", "A <-> C", "gain_db=%.1f" % gain(weak + d))
                            time.sleep(4.0)
                    finally:
                        self.ctl("A", "traffic", "off")
                    rx1 = self.ctl("C", "test")["test"]["rx_bytes"]
                    t1 = self.ctl("C", "status")["status"]["time_s"]
                    phy1 = self.ctl("C", "phy")["phy"]
                    label = "harq %s, A->C walk away, Es/N0 %.1f to %.1f dB" % (
                        mode, weak + 6, weak - 4)
                    self.row(label, "MAC goodput", (rx1 - rx0) * 8.0 / (t1 - t0) / 1e3,
                             "kbit/s", "%.0f s" % (t1 - t0))
                    if mode != "off":
                        self.row(label, "harq_recovered",
                                 phy1["harq_recovered"] - phy0["harq_recovered"], "")
                self.step("walk away", walk)
            finally:
                self.stop()
        self.scen = base
        self.step("harq checks", self.harq_checks, results, HARQ_LEVELS_DB[-1],
                  HARQ_LEVELS_DB[0])

    def harq_checks(self, results, d, d2):
        """The checks of the scenario harq at the offset d (dB) from the weak
        level and at the highest level d2, from the results of sc_harq: MSDUs
        delivered, BLOCK_ACK_REQ, frames recovered, MSDUs given up (see
        HARQ_SIGMA)."""
        def get(mode, src="A", dst="C", at=d):
            r = results.get((mode, src, dst, round(at, 1)))
            if r is None:
                raise StepError("no result of %s %s->%s at %+.1f dB" % (mode, src, dst, at))
            return r

        def noise(a, b):
            return HARQ_SIGMA * math.sqrt(max(a + b, 1.0))
        off, chase, noagg = get("off"), get("chase"), get("chase-noagg")
        mixed_ac, mixed_ca = get("mixed"), get("mixed", "C", "A")
        bad = []
        if chase[2] <= 0:
            bad.append("chase: no frame recovered by combining")
        if chase[1] > chase[3]:
            bad.append("chase: A sent %d BLOCK_ACK_REQ after %d MSDUs given up"
                       % (chase[1], chase[3]))
        if chase[0] < noagg[0] - noise(chase[0], noagg[0]):
            bad.append("chase: %.1f MSDUs, fewer than the %.1f without aggregation"
                       % (chase[0], noagg[0]))
        if chase[0] - off[0] < noise(chase[0], off[0]):
            bad.append("chase: %.1f MSDUs, not more than the %.1f without combining"
                       % (chase[0], off[0]))
        if mixed_ca[2] <= 0 or mixed_ca[1] > mixed_ca[3]:
            bad.append("mixed: A recovered %d frames of C, C sent %d BLOCK_ACK_REQ "
                       "after %d MSDUs given up" % (mixed_ca[2], mixed_ca[1], mixed_ca[3]))
        if mixed_ac[0] < off[0] - noise(mixed_ac[0], off[0]):
            bad.append("mixed: A->C %.1f MSDUs, fewer than the %.1f without combining"
                       % (mixed_ac[0], off[0]))
        if get("mixed", at=d2)[0] <= 0 or get("mixed", "C", "A", at=d2)[0] <= 0:
            bad.append("mixed: a direction without MSDUs at %+.1f dB" % d2)
        for k, v in (("chase", chase), ("without aggregation", noagg), ("off", off),
                     ("mixed A->C", mixed_ac), ("mixed C->A", mixed_ca)):
            self.row("harq checks at %+.1f dB" % d, "MSDUs %s" % k, v[0], "")
        if bad:
            raise StepError("; ".join(bad))

    def sc_capture(self):
        """Wireshark capture of a real I/Q run: station A sends a copy of
        every MPDU to UDP port 17017 on its loopback interface, tshark
        records it and the dissector tools/wireshark/fart.lua decodes it."""
        lua = os.path.join(self.a.src, "tools/wireshark/fart.lua")
        if not os.path.exists(lua):
            raise StepError("tools/wireshark/fart.lua is missing")
        self.start("medium-clean.ini", station_opts={"A": ["-m", "127.0.0.1:17017"]})
        cap = "/tmp/fart-capture.pcapng"
        cmd = self.ns("A") + ["tshark", "-q", "-i", "lo", "-f", "udp port 17017", "-w", cap]
        self.logcmd(cmd)
        log = open(self.path("tshark-capture.log"), "w")
        ts = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT)
        try:
            self.wait_for(lambda: "Capturing on" in open(self.path("tshark-capture.log")).read(),
                          20, "tshark did not start (see tshark-capture.log)")
            self.step("ping A->B", self.ping, "A", "B", count=5)
            self.step("ping A->B 1400", self.ping, "A", "B", count=3, size=1400)
            self.step("raw C->A", self.raw, [("C", "A")], "fartd traffic C->A", secs=10, size=300)
            time.sleep(11)  # one HELLO interval
        finally:
            ts.send_signal(2)
            try:
                ts.wait(timeout=10)
            except subprocess.TimeoutExpired:
                ts.kill()
        if not os.path.exists(cap):
            raise StepError("tshark wrote no capture (see tshark-capture.log)")
        os.chmod(cap, 0o644)
        out = self.path("fartd-A.pcapng")
        with open(cap, "rb") as fi, open(out, "wb") as fo:
            fo.write(fi.read())
        st = self.ctl("A", "monitor")["monitor"]
        self.row("monitor", "records sent by fartd A", st["sent"], "")
        self.row("monitor", "records dropped by fartd A", st["dropped"], "")

        # Wireshark does not run Lua plugins as root: decode as user nobody.
        def dec(*args, save=None):
            return self.run(["env", "HOME=/tmp", "setpriv", "--reuid=65534", "--regid=65534",
                             "--clear-groups", "tshark", "-X", "lua_script:" + lua, "-2",
                             "-r", cap] + list(args), timeout=120, save=save)
        text = dec(save="fartd-A.txt")
        dec("-V", save="fartd-A-verbose.txt")
        if "Lua Error" in text or "Lua: Error" in text:
            raise StepError("the dissector reports a Lua error (see fartd-A.txt)")
        # With aggregation (the default) the stations answer the aggregates
        # of the raw traffic with BLOCK_ACK, and a single MPDU with ACK or,
        # inside a block ack session, also with BLOCK_ACK. Without it there
        # is no BLOCK_ACK. So: ACKs of either kind, BLOCK_ACK when
        # aggregation is on, and none when it is off.
        must = ["FART records", "DATA", "ACK or BLOCK_ACK", "HELLO", "ICMP inside DATA"]
        if not self.a.no_aggregation:
            must.append("BLOCK_ACK")
        for label, flt in (("FART records", "fart"), ("DATA", "fart.type == 0"),
                           ("ACK", "fart.type == 1"), ("BLOCK_ACK", "fart.type == 9"),
                           ("ACK or BLOCK_ACK", "fart.type == 1 || fart.type == 9"),
                           ("HELLO", "fart.type == 4"),
                           ("ICMP inside DATA", "fart.type == 0 && icmp"),
                           ("bad CRC", "fart.crc_ok == 0"),
                           ("not decoded", "udp.port == 17017 && !fart")):
            n = len([l for l in dec("-Y", flt, "-T", "fields", "-e", "frame.number").split()
                     if l.isdigit()])
            self.row("capture", label, n, "frames")
            if (label in must and n == 0) or (label == "not decoded" and n) \
                    or (label == "BLOCK_ACK" and self.a.no_aggregation and n):
                raise StepError("capture: %d frames match '%s'" % (n, flt))

    def hotspot_keys(self):
        """A key and a callsign for each station, because a callsign has
        one verified key. A has the hotspot mark in the known-keys file.
        Returns a function: station -> fartd options."""
        os.makedirs(self.run_dir, exist_ok=True)
        kdir = os.path.join(self.run_dir, "keys")
        os.makedirs(kdir, exist_ok=True)
        known = os.path.join(kdir, "known_keys")
        lines = []
        for name in self.names:
            key = os.path.join(kdir, name + ".key")
            for f in (key, key + ".pub"):
                if os.path.exists(f):
                    os.unlink(f)
            pub = self.run([self.bin_keygen, "-c", "N0CALL-" + name, "-o", key]).strip()
            lines.append(pub + (" hotspot" if name == "A" else ""))
        with open(known, "w") as f:
            f.write("# hotspot scenario: A is the hotspot\n" + "\n".join(lines) + "\n")
        with open(self.path("known_keys"), "w") as f:
            f.write("\n".join(lines) + "\n")
        return lambda n: ["-o", "callsign=N0CALL-" + n,
                          "-o", "auth.mode=require", "-o", "auth.known_keys=" + known,
                          "-o", "auth.key=" + os.path.join(kdir, n + ".key")]

    def sc_silent(self):
        """Silent hotspot. A is a hotspot in the beacon mode silent, the
        other stations are clients that start with the transmitter off.
        A must send nothing for 20 s. Then the clients switch on one after
        the other, probe, join and ping. After their LEAVE, A must be
        silent again."""
        auth = self.hotspot_keys()
        clients = [n for n in self.names if n != "A"]
        opts = {"A": auth("A") + ["-o", "role=hotspot", "-o", "beacon_mode=silent",
                                  "-o", "network_name=SIM-SILENT",
                                  "-o", "ipv4_pool=10.73.0.10-10.73.0.50",
                                  "-o", "lease_time_s=120"]}
        for n in clients:
            opts[n] = auth(n) + ["-o", "role=client", "-o", "net.ipv4=none",
                                 "-o", "request=ipv4", "-o", "tx_enable=0"]
        self.ip_map = {}
        self.start("medium-clean.ini", station_opts=opts, discover=False)
        try:
            self.t_start = time.time()
            time.sleep(20)
            st = self.ctl("A", "all")
            self.row("idle hotspot, 20 s", "frames sent", st["mac"]["tx_mpdu"], "",
                     "must be 0")
            if st["mac"]["tx_mpdu"] != 0 or st["status"]["hotspot"] != "silent":
                raise StepError("the hotspot was not silent: %d frames, state %s" %
                                (st["mac"]["tx_mpdu"], st["status"]["hotspot"]))
            for n in clients:
                t0 = time.time()
                self.ctl(n, "tx", "on")
                self.wait_for(lambda: self.ctl(n, "assoc")["assoc"]["state"] == "associated",
                              30, "client %s did not join the silent hotspot" % n)
                self.row("join " + n, "time from tx on to ACCEPT", time.time() - t0, "s",
                         "wall clock, real-time medium")
                a = self.ctl(n, "assoc")["assoc"]
                self.ip_map[n] = a["ipv4"].split("/")[0]
            w = self.ctl("A", "wake")["wake"]
            self.row("hotspot", "state with clients", w["state"], "")
            self.row("hotspot", "clients present", w["clients_present"], "")
            self.row("hotspot", "probes heard", w["probes_rx"], "")
            self.row("hotspot", "answer BEACON frames", w["tx_beacon_reply"], "")
            if w["state"] != "awake" or w["clients_present"] != len(clients):
                raise StepError("hotspot not awake with all clients: %r" % w)
            b, c = clients[0], clients[1]
            self.step("ping client->hotspot", self.ping, b, "A", count=10)
            self.step("ping hotspot->client", self.ping, "A", c, count=10)
            self.step("ping client->client", self.ping, b, c, count=10)
            for n in clients:
                # One after the other: two stations that start a frame in
                # the same block on an idle medium both send at once, and
                # two LEAVE frames that collide are not repeated. The
                # hotspot then waits for the presence timeout.
                self.ctl(n, "quit")
                time.sleep(1.0)
            self.wait_for(lambda: self.ctl("A", "status")["status"]["hotspot"] == "silent",
                          10, "the hotspot did not go silent after the LEAVE")
            n0 = self.ctl("A", "mac")["mac"]["tx_mpdu"]
            time.sleep(15)
            n1 = self.ctl("A", "mac")["mac"]["tx_mpdu"]
            self.row("hotspot after the LEAVE, 15 s", "frames sent", n1 - n0, "",
                     "must be 0")
            if n1 != n0:
                raise StepError("the hotspot sent %d frames after the LEAVE" % (n1 - n0))
        finally:
            self.stop()
            self.ip_map = {}

    def hotspot_opts(self):
        """The closed network of the scenario hotspot: A the hotspot, the
        other stations its clients. Returns the clients and the fartd
        options of each station."""
        auth = self.hotspot_keys()
        clients = [n for n in self.names if n != "A"]
        opts = {"A": auth("A") + ["-o", "role=hotspot", "-o", "network_name=SIM-HOTSPOT",
                                  "-o", "ipv4_pool=10.73.0.10-10.73.0.50",
                                  "-o", "ipv6_pool=fd00:73::/48",
                                  "-o", "dtn_ipn=7300-7399", "-o", "lease_time_s=60"]}
        for n in clients:
            opts[n] = auth(n) + ["-o", "role=client", "-o", "net.ipv4=none",
                                 "-o", "request=ipv4,ipv6,ipn",
                                 "-o", "route=10.99.0.0/24", "-o", "route=fd00:99::/64"]
        return clients, opts

    def sc_hotspot(self):
        """Closed network: station A is the hotspot, the other stations are
        clients without an address of their own. All control frames are
        signed (Ed25519); the hotspot serves only the keys of its
        known-keys file. The clients get IPv4 address, gateway, IPv6
        prefix and DTN node number in the ACCEPT frame and put the IPv4
        address on radio0 themselves. Then they ping each other."""
        clients, opts = self.hotspot_opts()
        self.ip_map = {}
        t0 = time.time()
        self.start("medium-clean.ini", station_opts=opts)
        try:
            def associated():
                return all(self.ctl(n, "assoc")["assoc"]["state"] == "associated"
                           for n in clients)
            self.wait_for(associated, 40, "not all clients got an ACCEPT (see fartd-*.log)")
            self.row("association", "all clients associated after", time.time() - t0, "s",
                     "from the start of the medium, incl. discovery")
            for n in clients:
                a = self.ctl(n, "assoc")["assoc"]
                self.ip_map[n] = a["ipv4"].split("/")[0]
                self.row("association " + n, "IPv4 from the hotspot", a["ipv4"], "",
                         "gateway %s, %s, %s" % (a["gateway"], a["ipv6"], a["dtn_ipn"]))
                if a["hotspot_auth"] != "verified":
                    raise StepError("client %s did not verify the hotspot" % n)
                out = self.run(self.ns(n) + ["ip", "-4", "-br", "addr", "show", "dev", "radio0"],
                               save="ip-addr-%s.txt" % n)
                if a["ipv4"] not in out:
                    raise StepError("radio0 of %s does not have %s: %s" % (n, a["ipv4"], out))
                out = self.run(self.ns(n) + ["ip", "-4", "route", "show"],
                               save="ip-route-%s.txt" % n)
                if "10.99.0.0/24 via 10.73.0.1" not in out:
                    raise StepError("client %s has no route via the gateway: %s" % (n, out))
                # IPv6: the radio prefix is the sub-prefix 0 of the pool
                # of the hotspot, the routes go through its link-local
                # address
                self.check_ip6_addrs(n, [self.ip6(n, True).split("%")[0], self.ip6(n)])
                out = self.run(self.ns(n) + ["ip", "-6", "route", "show"],
                               save="ip6-route-%s.txt" % n)
                if "fd00:99::/64 via fe80::ff:fe00:1" not in out:
                    raise StepError("client %s has no IPv6 route via the hotspot: %s" %
                                    (n, out))
            if len(set(self.ip_map.values())) != len(clients):
                raise StepError("two clients got the same address: %r" % self.ip_map)
            hs = self.ctl("A", "assoc")
            self.row("hotspot", "clients", hs["assoc"]["clients"], "")
            self.check_ip6_addrs("A", [self.ip6("A", True).split("%")[0], self.ip6("A")])
            time.sleep(12)  # one HELLO interval: the clients learn each other's address
            b, c = clients[0], clients[1]
            self.step("ping client->client", self.ping, b, c, count=10)
            self.step("ping client->client back", self.ping, c, b, count=10)
            self.step("ping client->hotspot", self.ping, b, "A", count=10)
            self.step("ping hotspot->client", self.ping, "A", c, count=10)
            self.step("ping6 client->client", self.ping, b, c, count=10,
                      label="ping6 client->client", to=self.ip6(c))
            self.step("ping6 client->hotspot", self.ping, b, "A", count=10,
                      label="ping6 client->hotspot", to=self.ip6("A"))
            self.step("ping6 hotspot->client", self.ping, "A", c, count=10,
                      label="ping6 hotspot->client", to=self.ip6(c))
            self.step("tcp IPv6 client->client", self.tcp, b, c, to=self.ip6(c))
            for n in self.names:
                au = self.ctl(n, "auth")["auth"]
                self.row("signatures " + n, "verified", au["auth_ok"], "frames")
                self.row("signatures " + n, "bad", au["auth_bad_sig"], "frames")
                if au["auth_bad_sig"]:
                    raise StepError("station %s saw a bad signature" % n)
            # The lease is 60 s: after 35 s every client has renewed it.
            time.sleep(max(0, 45 - (time.time() - self.t_start)))
            for n in clients:
                st = self.ctl(n, "all")
                self.row("lease " + n, "JOIN frames sent", st["mac"]["tx_join"], "")
                if st["mac"]["tx_join"] < 2 or st["assoc"]["state"] != "associated" or \
                        st["assoc"]["ipv4"].split("/")[0] != self.ip_map[n]:
                    raise StepError("client %s did not renew its lease" % n)
            self.step("ping after the renewal", self.ping, b, c, count=5)
        finally:
            self.stop()
            self.ip_map = {}

    # ------------------------------------------------- signed links (auth)

    def auth_dir(self, tag):
        """An empty directory for the keys, known-keys files and replay
        state files of one part of the scenario auth."""
        d = os.path.join(self.run_dir, "auth-" + tag)
        shutil.rmtree(d, ignore_errors=True)
        os.makedirs(d)
        return d

    def keygen(self, d, name, call):
        """A new key pair NAME.key in d. Returns the public line
        "CALLSIGN PUBKEY"."""
        return self.run([self.bin_keygen, "-c", call, "-o",
                         os.path.join(d, name + ".key")]).strip()

    @staticmethod
    def auth_opts(d, call, mode, key=None, files=None):
        """fartd options of a station with its own callsign, key,
        known-keys file and replay state file (files: the name of the two
        files, default the key name)."""
        files = files or key
        o = ["-g", call, "-o", "auth.mode=" + mode,
             "-o", "auth.known_keys=%s/%s.known_keys" % (d, files),
             "-o", "auth.state_file=%s/%s.state" % (d, files)]
        if key:
            o += ["-o", "auth.key=%s/%s.key" % (d, key)]
        else:
            o += ["-o", "auth.sign=no"]
        return o

    def save_auth_files(self, d):
        """Copy the public lines, known-keys and replay state files (no
        secret key) next to the logs."""
        for f in sorted(os.listdir(d)):
            if f.endswith((".pub", ".known_keys", ".state")):
                shutil.copy(os.path.join(d, f), self.path(f))

    def keys(self, name, tag=None):
        """Keys and strangers of a station (fartctl keys). tag: also save
        the table as keys-NAME-TAG.txt."""
        if tag:
            self.run([self.bin_fartctl, "-s", "%s/%s.ctl" % (self.run_dir, name),
                      "--raw", "keys"], save="keys-%s-%s.txt" % (name, tag), timeout=10)
        k = self.ctl(name, "keys")
        return k.get("keys", []), k.get("strangers", [])

    def stranger(self, name, callsign, addr=None):
        """The stranger row of a station for a callsign (and node address),
        or None."""
        for s in self.keys(name)[1]:
            if s["callsign"] == callsign and (addr is None or s["addr"] == addr):
                return s
        return None

    def neighbour(self, name, addr):
        """The neighbour row of a station for a node address, or None. From
        the raw output: fartctl --json keeps only the first 16 columns of a
        row, and the signature columns are at the end."""
        out = self.run([self.bin_fartctl, "-s", "%s/%s.ctl" % (self.run_dir, name),
                        "--raw", "neighbours"], timeout=10)
        for line in out.splitlines():
            if line.startswith("neighbour "):
                nb = dict(w.split("=", 1) for w in line.split()[1:] if "=" in w)
                if nb.get("addr") == addr:
                    return nb
        return None

    def verified_neighbour(self, name, addr, fp):
        nb = self.neighbour(name, addr)
        return bool(nb and nb["auth"] == "verified" and nb["key_state"] == "verified"
                    and nb["fp"] == fp)

    @staticmethod
    def expect(cond, what):
        if not cond:
            raise StepError(what)

    def ping_fails(self, src, dst, label):
        """Three echoes that must all be lost."""
        out = self.ping(src, dst, count=3, interval=1, label=label)
        m = re.search(r"(\d+) received", out)
        self.expect(m and int(m.group(1)) == 0,
                    "%s: %s echoes came back" % (label, m.group(1) if m else "?"))

    def ping_works(self, src, dst, label, count=5):
        out = self.ping(src, dst, count=count, label=label)
        m = re.search(r"(\d+) received", out)
        self.expect(m and int(m.group(1)) == count,
                    "%s: %s of %d echoes came back" % (label, m.group(1) if m else "?",
                                                       count))

    def first_ping(self, src, dst, limit, tag):
        """Echoes every 0.5 s until the first answer. Returns the time to
        it in seconds (wall clock)."""
        t0 = time.time()
        out = self.run(self.ns(src) + ["ping", "-n", "-c", "1", "-i", "0.5", "-W", "1",
                                       "-w", str(limit), self.ip(dst)],
                       timeout=limit + 10, save="ping-first-%s-%s-%s.txt" % (src, dst, tag),
                       check=False)
        dt = time.time() - t0
        self.expect(re.search(r" 1 received", out),
                    "no echo %s -> %s came back within %d s" % (src, dst, limit))
        return dt

    def restart(self, name, opts, log):
        """fartctl quit, wait for the end of the process, start the station
        again with opts."""
        self.ctl(name, "quit")
        try:
            self.procs[name].wait(timeout=15)
        except subprocess.TimeoutExpired:
            raise StepError("fartd %s did not stop after quit" % name)
        ctl = "%s/%s.ctl" % (self.run_dir, name)
        if os.path.exists(ctl):
            os.unlink(ctl)
        self.spawn_fartd(name, opts, log=log)
        self.wait_for(lambda: os.path.exists(ctl), 10,
                      "fartd %s did not start again (see %s)" % (name, log))

    def sc_auth(self):
        """Signed links between stations that each have their own callsign,
        key, known-keys file and replay state file. Peer-to-peer first:
        stations A and B start in require mode without each other's public
        keys. C signs with an unverified key, and D sends unsigned frames.
        Both start with the transmitter off, so that the key exchange of A
        and B is measured alone. Then a closed hotspot with one verified
        client and one client that the operator verifies during the
        test."""
        self.auth_p2p()
        self.auth_hotspot()

    def auth_p2p(self):
        self.sub = "p2p"
        d = self.auth_dir("p2p")
        call = {n: "TEST" + n for n in self.names}
        pub = {n: self.keygen(d, n, call[n]) for n in "ABC"}
        pub["E"] = self.keygen(d, "E", "TESTB")   # the impostor of B
        opts = {"A": self.auth_opts(d, call["A"], "require", "A"),
                "B": self.auth_opts(d, call["B"], "require", "B"),
                "C": self.auth_opts(d, call["C"], "verify-if-known", "C") +
                ["-o", "tx_enable=0"]}
        if "D" in self.names:
            opts["D"] = self.auth_opts(d, call["D"], "off", files="D") + \
                ["-o", "tx_enable=0"]
        fp = {}
        t0 = time.time()
        self.start("medium-clean.ini", station_opts=opts, discover=False)
        self.t_start = t0
        self.mt_start = self.ctl("A", "status")["status"]["medium_time_s"]
        try:
            for n in self.names:
                fp[n] = self.ctl(n, "auth")["auth"]["fp"]
            self.step("a. unknown peer keys", self.auth_unknown, d, t0, call, pub, fp)
            self.step("b. both trust", self.auth_trust, call, fp)
            self.step("c. strangers", self.auth_strangers, call, pub, fp)
            self.step("e. impersonation", self.auth_impostor, d, call, pub, fp)
            self.step("g. restart", self.auth_restart, d, opts, fp)
            self.step("d. deny", self.auth_deny, call, fp)
        finally:
            for n in self.names:
                self.step("keys table " + n, self.keys, n, "end")
            self.stop()
            self.save_auth_files(d)
            self.sub = ""

    def auth_unknown(self, d, t0, call, pub, fp):
        """a. Policy require, no station has the key of another: both stations
        request the public key of the other (KEY_REQUEST, PUBKEY) and record
        it as heard while the link stays closed."""
        t = "a. unknown peer keys"
        heard = {}
        end = time.time() + 60
        while time.time() < end and len(heard) < 2:
            for n in "AB":
                if n not in heard and self.ctl(n, "auth")["auth"]["keys_heard"] >= 1:
                    heard[n] = time.time() - t0
            time.sleep(0.2)
        for n, o in (("A", "B"), ("B", "A")):
            self.expect(n in heard, "%s did not hear the key of %s in 60 s" % (n, o))
            self.row(t, "key of %s heard at %s" % (o, n), heard[n], "s",
                     "from the start of fartd, wall clock")
        au = {n: self.ctl(n, "auth")["auth"] for n in "AB"}
        req = sum(au[n]["key_req_tx"] for n in "AB")
        show = sum(au[n]["pubkey_tx"] for n in "AB")
        self.row(t, "KEY_REQUEST key ids sent", req, "", "A and B together")
        self.row(t, "PUBKEY sent", show, "frames", "A and B together")
        # One stranger each: every KEY_REQUEST has one key id (10 bytes),
        # a PUBKEY TLV is 34 bytes. Both ride in HELLO frames that are
        # sent anyway.
        self.row(t, "bytes of the exchange", 10 * req + 34 * show, "bytes",
                 "KEY_REQUEST 10 B, PUBKEY 34 B, in HELLO frames")
        for n, o in (("A", "B"), ("B", "A")):
            keys, strangers = self.keys(n, "a")
            st = self.ctl(n, "status")["status"]
            self.row(t, "neighbours at " + n, st["neighbours"], "", "must be 0")
            self.expect(st["neighbours"] == 0, "%s has a neighbour" % n)
            k = [k for k in keys if k["callsign"] == call[o]]
            self.expect(k and k[0]["state"] == "heard" and k[0]["fp"] == fp[o],
                        "%s does not list the key of %s as heard: %r" % (n, o, keys))
            s = [s for s in strangers if s["callsign"] == call[o]]
            self.expect(s, "%s does not list %s as a stranger" % (n, o))
            self.row(t, "stranger %s at %s" % (o, n), s[0]["why"], "", "fp " + s[0]["fp"])
            self.expect(s[0]["why"] == "unknown-key" and s[0]["fp"] == fp[o],
                        "stranger row of %s at %s: %r" % (o, n, s[0]))
            with open(os.path.join(d, n + ".known_keys")) as f:
                line = "%s heard since=" % pub[o]
                self.expect(any(l.startswith(line) for l in f),
                            "the known-keys file of %s has no heard line of %s" % (n, o))
        self.ping_fails("A", "B", t + ", ping A->B")
        self.ping_fails("B", "A", t + ", ping B->A")

    def auth_trust(self, call, fp):
        """b. The operators compare fingerprints and run fartctl trust."""
        t = "b. both trust"
        self.ctl("A", "trust", fp["B"])
        self.ctl("B", "trust", fp["A"])
        dt = self.first_ping("A", "B", 40, "trust")
        self.row(t, "second trust to first echo", dt, "s", "ping every 0.5 s, wall clock")
        for n, o in (("A", "B"), ("B", "A")):
            self.expect(self.verified_neighbour(n, self.addr(o), fp[o]),
                        "%s does not list %s as a verified neighbour" % (n, o))
            self.keys(n, "b")
        self.row(t, "neighbours", "verified", "", "A and B, fp matches")
        self.ping_works("A", "B", t + ", ping A->B")
        self.ping_works("B", "A", t + ", ping B->A")

    def auth_strangers(self, call, pub, fp):
        """c. C signs with an unverified key, D does not sign. Both
        switch their transmitters on now."""
        t = "c. strangers"
        others = [n for n in "CD" if n in self.names]
        for n in others:
            self.ctl(n, "tx", "on")
        t0 = time.time()

        def listed():
            for n in "AB":
                c = self.stranger(n, call["C"])
                if not c or c["fp"] != fp["C"]:
                    return False
                if "D" in others and not self.stranger(n, call["D"]):
                    return False
            return True
        self.wait_for(listed, 60, "A and B do not list C (with its key) and D as strangers")
        self.row(t, "C and D listed at A and B", time.time() - t0, "s",
                 "from tx on, C with its key heard")
        for n in "AB":
            keys, _ = self.keys(n, "c")
            c = self.stranger(n, call["C"])
            self.row(t, "stranger C at " + n, c["why"], "", "fp " + c["fp"])
            self.expect(c["why"] == "unknown-key", "C at %s: why=%s" % (n, c["why"]))
            k = [k for k in keys if k["callsign"] == call["C"]]
            self.expect(k and k[0]["state"] == "heard",
                        "%s does not list the key of C as heard" % n)
            if "D" in others:
                s = self.stranger(n, call["D"])
                self.row(t, "stranger D at " + n, s["why"], "")
                self.expect(s["why"] == "unsigned", "D at %s: why=%s" % (n, s["why"]))
            self.expect(self.neighbour(n, self.addr("C")) is None,
                        "%s has C as a neighbour" % n)
        self.ping_fails("C", "A", t + ", ping C->A")
        self.ping_fails("A", "C", t + ", ping A->C")
        if "D" in others:
            self.ping_fails("D", "A", t + ", ping D->A")
        self.ping_works("A", "B", t + ", ping A->B", count=3)

    def auth_impostor(self, d, call, pub, fp):
        """e. Station C starts again with the callsign of B and a key of its
        own (E). A must keep it out and say that the key of the callsign
        changed, and B must keep its link."""
        t = "e. impersonation"
        self.restart("C", self.auth_opts(d, "TESTB", "verify-if-known", "E") +
                     ["-o", "tx_enable=1"], "fartd-C-impostor.log")
        fp_e = self.ctl("C", "auth")["auth"]["fp"]
        t0 = time.time()
        # B itself is a neighbour of A, so a stranger with the callsign of
        # B is the impostor. (The key id is not compared: fartctl --json
        # turns a key id of digits only into a number.)
        flagged = lambda: (self.stranger("A", call["B"], self.addr("C")) or
                           {}).get("key_changed") == 1
        self.wait_for(flagged, 60, "A does not list the impostor with key_changed=1")
        self.row(t, "impostor listed at A", time.time() - t0, "s",
                 "key_changed=1, from its start")
        keys, strangers = self.keys("A", "e")
        s = self.stranger("A", call["B"], self.addr("C"))
        self.row(t, "impostor at A", s["why"], "",
                 "key_changed=%d fp %s (its key %s)" % (s["key_changed"], s["fp"], fp_e))
        k = [k for k in keys if k["callsign"] == call["B"] and k["state"] == "verified"]
        self.expect(len(k) == 1 and k[0]["fp"] == fp["B"],
                    "the verified key of TESTB at A changed: %r" % k)
        self.expect(self.neighbour("A", self.addr("C")) is None,
                    "A has the impostor as a neighbour")
        self.expect(self.verified_neighbour("A", self.addr("B"), fp["B"]),
                    "A lost B as a verified neighbour")
        self.ping_works("A", "B", t + ", ping A->B")
        self.ping_works("B", "A", t + ", ping B->A")
        self.ping_fails("C", "A", t + ", ping impostor->A")

    def auth_restart(self, d, opts, fp):
        """g. B stops (fartctl quit) and starts again with the same replay
        state file. The link must come back, and A must not count its
        frames as replays."""
        t = "g. restart"
        r0 = self.ctl("A", "auth")["auth"]["auth_replay"]
        self.restart("B", opts["B"], "fartd-B-restart.log")
        t0 = time.time()
        with open(os.path.join(d, "B.state")) as f:
            self.expect(any(l.startswith("self ") for l in f), "B wrote no replay state")
        self.wait_for(lambda: self.verified_neighbour("A", self.addr("B"), fp["B"]), 60,
                      "A did not take B back after its restart")
        self.row(t, "B verified again at A", time.time() - t0, "s", "from the restart of B")
        dt = self.first_ping("A", "B", 40, "restart")
        self.row(t, "restart to first echo", time.time() - t0, "s",
                 "ping every 0.5 s, wall clock (%.1f s after the neighbour)" % dt)
        with open(self.path("fartd-B-restart.log")) as f:
            self.expect("replay state: own counter above" in f.read(),
                        "B did not load its replay state")
        r1 = self.ctl("A", "auth")["auth"]["auth_replay"]
        self.row(t, "auth_replay at A", r1 - r0, "frames", "must be 0")
        self.expect(r1 == r0, "A counted %d replays of B" % (r1 - r0))
        self.ping_works("B", "A", t + ", ping B->A")
        # A start with a clock one day behind needs a tool such as
        # faketime, which the image does not have.
        self.row(t, "clock one day behind", "--", "", "not run: no faketime in the image")

    def auth_deny(self, call, fp):
        """d. The operator of A denies the key of B: the link ends at once."""
        t = "d. deny"
        self.ctl("A", "deny", fp["B"])
        # The MAC keeps the entry of B and marks it not verified at once
        # (fart_mac_auth_drop_key): with require no DATA passes.
        nb = self.neighbour("A", self.addr("B"))
        self.row(t, "B at A right after deny", nb["auth"] if nb else "gone", "",
                 "must not be verified")
        self.expect(not nb or nb["auth"] != "verified",
                    "B is still a verified neighbour of A after deny")
        self.ping_fails("A", "B", t + ", ping A->B")
        self.ping_fails("B", "A", t + ", ping B->A")
        # The impostor of e. is a stranger with the same callsign: the
        # address tells them apart.
        self.wait_for(lambda: (self.stranger("A", call["B"], self.addr("B")) or {}).get(
            "why") == "denied", 30, "A does not list B as a denied stranger")
        keys, _ = self.keys("A", "d")
        k = [k for k in keys if k["fp"] == fp["B"]]
        self.expect(k and k[0]["state"] == "denied", "the key of B at A is not denied")
        self.row(t, "stranger B at A", "denied", "", "key state denied")

    def auth_hotspot(self):
        """f. Closed hotspot A (require) with the verified client B. Client
        C has the key of the hotspot, the hotspot does not have its key: C
        gets REJECT unknown-key and shows its key with the next JOIN. The
        operator of A confirms it, and C is in at its next JOIN."""
        self.sub = "hotspot"
        names, self.names = self.names, "ABC"
        t = "f. closed hotspot"
        d = self.auth_dir("hotspot")
        call = {n: "TEST" + n for n in self.names}
        pub = {n: self.keygen(d, n, call[n]) for n in self.names}
        with open(os.path.join(d, "A.known_keys"), "w") as f:
            f.write(pub["B"] + "\n")
        for n in "BC":
            with open(os.path.join(d, n + ".known_keys"), "w") as f:
                f.write(pub["A"] + " hotspot\n")
        opts = {"A": self.auth_opts(d, call["A"], "require", "A") +
                ["-o", "role=hotspot", "-o", "network_name=SIM-AUTH",
                 "-o", "ipv4_pool=10.73.0.10-10.73.0.50", "-o", "lease_time_s=300"]}
        for n in "BC":
            opts[n] = self.auth_opts(d, call[n], "require", n) + \
                ["-o", "role=client", "-o", "net.ipv4=none", "-o", "request=ipv4"]
        self.ip_map = {}
        t0 = time.time()
        self.start("medium-clean.ini", station_opts=opts, discover=False)
        self.t_start = t0
        self.mt_start = self.ctl("A", "status")["status"]["medium_time_s"]
        try:
            assoc = lambda n: self.ctl(n, "assoc")["assoc"]
            self.wait_for(lambda: assoc("B")["state"] == "associated", 40,
                          "the verified client B did not join")
            self.row(t, "B associated", time.time() - t0, "s", "from the start")
            self.wait_for(lambda: assoc("C")["state"] == "rejected", 40,
                          "client C was not rejected")
            a = assoc("C")
            self.row(t, "C rejected", a["reject_reason"], "",
                     "%.1f s from the start" % (time.time() - t0))
            self.expect(a["reject_reason"] == "unknown-key",
                        "C: reject reason %s" % a["reject_reason"])

            def key_heard():
                s = self.stranger("A", call["C"])
                return s and s["fp"] != "-" and s["joined"] == 1
            # C shows its key in its next HELLO or JOIN, the JOIN comes
            # 30 s after the REJECT.
            self.wait_for(key_heard, 50, "the hotspot did not hear the key of C")
            s = self.stranger("A", call["C"])
            self.keys("A", "f-before")
            self.row(t, "stranger C at the hotspot", s["why"], "",
                     "fp %s joined=%d" % (s["fp"], s["joined"]))
            self.expect(s["why"] == "unknown-key", "C at A: why=%s" % s["why"])
            a = assoc("C")
            self.expect(a["state"] != "associated" and a["ipv4"] == "-",
                        "C is associated before trust: %r" % a)
            self.ctl("A", "trust", s["fp"])
            t1 = time.time()
            self.wait_for(lambda: assoc("C")["state"] == "associated", 70,
                          "C did not join after trust")
            self.row(t, "trust to C associated", time.time() - t1, "s",
                     "the client repeats its JOIN every 30 s")
            self.keys("A", "f-after")
            for n in "BC":
                self.ip_map[n] = assoc(n)["ipv4"].split("/")[0]
            self.ping_works("C", "A", t + ", ping C->A")
            self.ping_works("B", "A", t + ", ping B->A")
            au = self.ctl("A", "auth")["auth"]
            self.row(t, "bad signatures at the hotspot", au["auth_bad_sig"], "", "must be 0")
            self.expect(au["auth_bad_sig"] == 0, "the hotspot saw bad signatures")
        finally:
            for n in self.names:
                self.step("keys table " + n, self.keys, n, "end")
            self.stop()
            self.save_auth_files(d)
            self.names = names
            self.sub = ""
            self.ip_map = {}

    def check_ip6_addrs(self, name, want):
        """radio0 of a station has the addresses in want (and no other
        link-local address)."""
        out = self.run(self.ns(name) + ["ip", "-6", "-br", "addr", "show", "dev", "radio0"],
                       save="ip6-addr-%s.txt" % name)
        for a in want:
            if a not in out:
                raise StepError("radio0 of %s does not have %s: %s" % (name, a, out.strip()))
        if len(re.findall(r"fe80:", out)) != 1:
            raise StepError("radio0 of %s has another link-local address: %s" %
                            (name, out.strip()))

    def ip6_counters(self, label):
        for n in self.names:
            net = self.ctl(n, "net")["net"]
            self.row(label + " " + n, "IPv6 datagrams in / out",
                     "%d / %d" % (net["tun_rx_v6"], net["tun_tx_v6"]), "")
            self.row(label + " " + n, "ND and MLD not sent", net["drop_nd"], "")
            self.row(label + " " + n, "other multicast not sent", net["drop_multicast"], "")

    def sc_ipv6(self):
        """IPv6 on radio0, peer to peer: link-local addresses from the
        node addresses, the radio prefix of the configuration, ping6,
        multicast to all nodes, iperf3 TCP and UDP over IPv6, and IPv4
        and IPv6 at the same time."""
        self.start("medium-clean.ini", ["-o", "net.ipv6=%s/64" % PREFIX6])
        for n in self.names:
            self.step("addresses " + n, self.check_ip6_addrs, n,
                      [self.ip6(n, True).split("%")[0], self.ip6(n)])
        self.step("ping6 A->B link-local", self.ping, "A", "B", count=10,
                  label="ping6 A->B link-local", to=self.ip6("B", True))
        self.step("ping6 A->B", self.ping, "A", "B", count=10, label="ping6 A->B",
                  to=self.ip6("B"))
        self.step("ping6 B->C", self.ping, "B", "C", count=10, label="ping6 B->C",
                  to=self.ip6("C"))

        def all_nodes():
            out = self.run(self.ns("A") + ["ping", "-n", "-c", "3", "-i", "3", "-W", "5",
                                           "ff02::1%radio0"],
                           save="ping-all-nodes.txt", check=False, timeout=60)
            replies = len(re.findall(r"bytes from fe80::ff:fe00:", out))
            self.row("ping6 ff02::1 from A", "answers", replies, "",
                     "3 requests, %d other stations" % (self.n - 1))
            if replies < 3 * (self.n - 1):
                raise StepError("ping6 ff02::1: %d answers, expected %d" %
                                (replies, 3 * (self.n - 1)))
        self.step("ping6 all nodes", all_nodes)
        self.step("tcp A->B IPv6", self.tcp, "A", "B", to=self.ip6("B"))
        self.step("udp A->B IPv6", self.udp, "A", "B", to=self.ip6("B"))

        def dual():
            jobs = [self.iperf_start("A", "B", self.t_tcp, port=5201),
                    self.iperf_start("C", "B", self.t_tcp, port=5202, to=self.ip6("B"))]
            total = 0.0
            for lab, job in zip(("IPv4 A->B", "IPv6 C->B"), jobs):
                total += self.iperf_tcp_rows("iperf3 TCP %s, both at once" % lab,
                                             self.iperf_finish(job))
            self.row("iperf3 TCP IPv4 and IPv6 at once", "TCP goodput, sum", total / 1e3,
                     "kbit/s")
        self.step("tcp IPv4 and IPv6 at once", dual)
        self.step("counters", self.ip6_counters, "IPv6 counters")

    def flow(self, label, rate, size, both, secs, v6):
        """Periodic UDP datagrams A->B (and B->A) with scripts/udp-flow.py:
        one-way latency at the receiver, delivery, and the airtime of all
        stations during the flow."""
        tool = os.path.join(self.a.src, "scripts", "udp-flow.py")
        pairs = [("A", "B")] + ([("B", "A")] if both else [])
        mac0 = {n: self.ctl(n, "mac")["mac"] for n in self.names}
        t0 = self.ctl("A", "status")["status"]["time_s"]
        recv, send = [], []
        for i, (src, dst) in enumerate(pairs):
            port = 6000 + i
            cmd = self.ns(dst) + ["python3", tool, "recv", "--port", str(port),
                                  "--secs", str(secs + 15)]
            self.logcmd(cmd)
            recv.append(subprocess.Popen(cmd, stdout=subprocess.PIPE, text=True))
        time.sleep(0.5)
        for i, (src, dst) in enumerate(pairs):
            to = self.ip6(dst) if v6 else self.ip(dst)
            cmd = self.ns(src) + ["python3", tool, "send", "--dst", to, "--port",
                                  str(6000 + i), "--rate", str(rate), "--size", str(size),
                                  "--secs", str(secs)]
            self.logcmd(cmd)
            send.append(subprocess.Popen(cmd, stdout=subprocess.PIPE, text=True))
        sent = sum(json.loads(p.communicate(timeout=secs + 30)[0])["sent"] for p in send)
        t1 = self.ctl("A", "status")["status"]["time_s"]
        mac1 = {n: self.ctl(n, "mac")["mac"] for n in self.names}
        res = [json.loads(p.communicate(timeout=60)[0]) for p in recv]
        got = sum(r["received"] for r in res)
        lat = [r for r in res if r["received"]]
        air = sum(mac1[n]["airtime_tx_s"] - mac0[n]["airtime_tx_s"] for n in self.names)
        msdus = sum(mac1[n]["msdu_sent"] - mac0[n]["msdu_sent"] for n in ("A", "B"))
        mbytes = sum(mac1[n]["msdu_bytes_sent"] - mac0[n]["msdu_bytes_sent"]
                     for n in ("A", "B"))
        self.row(label, "MSDU bytes, mean", mbytes / msdus if msdus else float("nan"), "B",
                 "at the MAC of the senders")
        self.row(label, "channel busy", 100.0 * air / (t1 - t0), "%",
                 "airtime of all bursts of all stations / medium time")
        self.row(label, "delivered", 100.0 * got / sent if sent else 0.0, "%",
                 "%d of %d" % (got, sent))
        if lat:
            w = [r["received"] for r in lat]
            mean = sum(r["mean_ms"] * k for r, k in zip(lat, w)) / sum(w)
            self.row(label, "latency mean", mean, "ms", "one way, at the receiver")
            self.row(label, "latency p95", max(r["p95_ms"] for r in lat), "ms",
                     "the larger of the directions")

    def order_flow(self, label, pairs, rate, sizes, secs, v6, port):
        """UDP flows of mixed datagram sizes (udp-flow.py) between the
        pairs at once, to the ports from port up. A pair (src, dst, sizes)
        has its own sizes. Fails if a receiver got a
        datagram after a later one of its flow. Returns the flows demoted
        per station.

        On profile 1 the overloaded flow waits up to the MSDU lifetime of
        30 s, longer than the receivers run after the senders. Each test
        waits until the queues of the test before are empty, and uses its
        own ports, so that a late datagram of the test before is never
        counted as one of its flow."""
        tool = os.path.join(self.a.src, "scripts", "udp-flow.py")
        size = ",".join(str(s) for s in sizes)
        self.drain("AB")
        q0 = {n: self.ctl(n, "net")["net"] for n in ("A", "B")}
        recv, send = [], []
        for i, (src, dst) in enumerate(p[:2] for p in pairs):
            cmd = self.ns(dst) + ["python3", tool, "recv", "--port", str(port + i),
                                  "--secs", str(secs + 15)]
            self.logcmd(cmd)
            recv.append(subprocess.Popen(cmd, stdout=subprocess.PIPE, text=True))
        time.sleep(0.5)
        for i, pair in enumerate(pairs):
            src, dst = pair[:2]
            to = self.ip6(dst) if v6 else self.ip(dst)
            sz = ",".join(str(s) for s in pair[2]) if len(pair) > 2 else size
            cmd = self.ns(src) + ["python3", tool, "send", "--dst", to, "--port",
                                  str(port + i), "--rate", str(rate), "--size", sz,
                                  "--secs", str(secs)]
            self.logcmd(cmd)
            send.append(subprocess.Popen(cmd, stdout=subprocess.PIPE, text=True))
        sent = [json.loads(p.communicate(timeout=secs + 30)[0])["sent"] for p in send]
        res = [json.loads(p.communicate(timeout=60)[0]) for p in recv]
        q1 = {n: self.ctl(n, "net")["net"] for n in ("A", "B")}
        with open(self.path("%s.json" % re.sub(r"[^\w]+", "-", label)), "w") as f:
            json.dump(res, f)
        bad = []
        for i, (pair, r, n) in enumerate(zip(pairs, res, sent)):
            src, dst = pair[:2]
            what = "%s %s->%s" % (label, src, dst)
            if len(pair) > 2:
                what += " port %d" % (port + i)
            self.row(what, "delivered", 100.0 * r["received"] / n if n else 0.0, "%",
                     "%d of %d" % (r["received"], n))
            self.row(what, "reordered", r["reordered"], "",
                     "datagrams after a later one of the flow")
            if r["reordered"]:
                bad.append("%s: %d reordered" % (what, r["reordered"]))
            if not r["received"]:
                bad.append("%s: nothing delivered" % what)
        dem = {n: q1[n]["qos_flows_demoted"] - q0[n]["qos_flows_demoted"] for n in q0}
        for n in dem:
            self.row(label, "flows demoted at " + n, dem[n], "")
        if bad:
            raise StepError(", ".join(bad))
        return dem

    def sc_order(self):
        """Datagrams of one flow stay in order: a game-like flow of mixed
        sizes both ways over IPv4 and IPv6 with FART-HC, then a heavier one
        from A, next to a best effort flow that waits behind it, that the
        traffic classes must demote as a whole."""
        self.start("medium-clean.ini", ["-o", "net.ipv6=%s/64" % PREFIX6, "-o", "net.hc=on"])
        rate = ORDER_RATE[self.profile["net1500_bps"] >= 90000]
        secs = 20 if self.a.quick else 40
        both = [("A", "B"), ("B", "A")]
        for v6 in (False, True):
            tag = "IPv6" if v6 else "IPv4"
            self.step("game " + tag, self.order_flow, "order game %d pps %s" % (rate, tag),
                      both, rate, ORDER_SIZES, secs, v6, 6110 if v6 else 6100)

        def demotion():
            d = self.order_flow("order heavy %d pps" % ORDER_HEAVY_RATE,
                                [("A", "B"), ("A", "B", ORDER_BACKGROUND)],
                                ORDER_HEAVY_RATE, ORDER_HEAVY, secs, False, 6120)
            if d["A"] < 1:
                raise StepError("the traffic classes of A demoted no flow")
        self.step("demotion", demotion)

    def relay_start(self, relay, cope, agg):
        """Scenario relay: A is an open hotspot, B and C its clients, B and
        C do not hear each other (configs/medium-relay.ini). Each client
        gets a host route to the other one (it never hears its HELLO)."""
        common = ["-o", "mac.rts_threshold=%d" % RELAY_RTS]
        chan = []
        if self.a.seed != 1:
            # another run of the same case: other noise, other backoff
            chan = ["-S", str(self.a.seed)]
        if relay:
            common += ["-o", "mac.relay=auto", "-o", "mac.cope=%s" % ("yes" if cope else "no")]
        if agg:
            common += ["-o", "profile %d.agg_max_frames=%d" % (self.a.profile, agg)]
        # Each station its own callsign: an open hotspot binds the client
        # slot (and the IPv4 address) to the callsign.
        common_n = lambda n: common + ["-o", "callsign=N0CALL-%s" % n] + \
            (["-o", "seed=%d" % (100 * self.a.seed + NAMES.index(n))]
             if self.a.seed != 1 else [])
        opts = {"A": common_n("A") + ["-o", "role=hotspot", "-o", "open=yes",
                               "-o", "network_name=SIM-RELAY",
                               "-o", "ipv4_pool=10.73.0.10-10.73.0.50"]}
        for n in "BC":
            opts[n] = common_n(n) + ["-o", "role=client", "-o", "net.ipv4=none",
                                     "-o", "request=ipv4"]
        self.ip_map = {}
        self.start("medium-relay.ini", channeld_opts=chan, station_opts=opts)

        def associated():
            return all(self.ctl(n, "assoc")["assoc"]["state"] == "associated" for n in "BC")
        self.wait_for(associated, 40, "not all clients got an ACCEPT (see fartd-*.log)")
        for n in "BC":
            self.ip_map[n] = self.ctl(n, "assoc")["assoc"]["ipv4"].split("/")[0]
        if self.ip_map["B"] == self.ip_map["C"]:
            raise StepError("both clients got %s" % self.ip_map["B"])
        for n, o in (("B", "C"), ("C", "B")):
            self.run([self.bin_fartctl, "-s", "%s/%s.ctl" % (self.run_dir, n), "route", "add",
                      self.ip(o) + "/32", self.addr(o)], timeout=10)
        time.sleep(3)  # the HELLO of each client (its capabilities) reaches A

    def relay_counters(self):
        mac = self.ctl("A", "mac")["mac"]
        return {k: mac[k] for k in ("relay_fwd", "cope_tx", "cope_tx_native", "tx_data",
                                    "cope_ack_split", "airtime_tx_s")}

    def drain(self, names, limit=180):
        """Wait until the queues of the stations have drained after the
        test before (on the 25 kHz profile a saturated test leaves tens of
        seconds of frames)."""
        end = time.time() + limit
        quiet = 0
        while time.time() < end and quiet < 3:
            busy = sum(self.ctl(n, "status")["status"]["queue_len"] for n in names)
            quiet = quiet + 1 if busy == 0 else 0
            time.sleep(1)

    def relay_step(self, label, fn, *args):
        """Run one test and add the counters of the hotspot for it."""
        self.drain("ABC")
        c0 = self.relay_counters()
        self.step(label, fn, *args)
        c1 = self.relay_counters()
        d = {k: c1[k] - c0[k] for k in c0}
        self.row(label, "hotspot: relayed MSDUs", d["relay_fwd"], "")
        self.row(label, "hotspot: CODED bursts", d["cope_tx"], "",
                 "%d MSDUs in them, %d with one ACK only" % (d["cope_tx_native"],
                                                            d["cope_ack_split"]))
        if d["relay_fwd"]:
            self.row(label, "hotspot: MSDUs sent coded", 100.0 * d["cope_tx_native"] /
                     d["relay_fwd"], "%")
        self.row(label, "hotspot: airtime", d["airtime_tx_s"], "s")

    def relay_udp(self, label):
        """Saturated UDP both ways with udp-flow.py: iperf3 can not open
        its control connection for the second direction through a relay
        that the first one fills."""
        size = self.mtu - 28
        offered = 1.1 * self.profile["net1500_bps"]
        res = self.relay_flow(label, offered / (8.0 * size), size, self.t_udp, rows=False)
        total = 0.0
        for (s, d), r in zip((("B", "C"), ("C", "B")), res):
            bps = 8.0 * size * r["received"] / self.t_udp
            self.row("%s %s->%s" % (label, s, d), "UDP goodput", bps / 1e3, "kbit/s",
                     "offered %.1f kbit/s, %d datagrams of %d B" % (offered / 1e3,
                                                                  r["received"], size))
            total += bps
        self.row(label, "UDP goodput, sum", total / 1e3, "kbit/s")

    def relay_tcp(self, label):
        """TCP both ways; the second connection starts 5 s after the
        first, when the first one has its control connection."""
        jobs = []
        for i, (s, d) in enumerate((("B", "C"), ("C", "B"))):
            jobs.append(self.iperf_start(s, d, self.t_tcp, port=5211 + i))
            time.sleep(5)
        total = 0.0
        for (s, d), job in zip((("B", "C"), ("C", "B")), jobs):
            total += self.iperf_tcp_rows("%s %s->%s" % (label, s, d), self.iperf_finish(job))
        self.row(label, "TCP goodput, sum", total / 1e3, "kbit/s")

    def relay_flow(self, label, rate, size, secs, rows=True):
        """Periodic UDP datagrams both ways between B and C (udp-flow.py)."""
        tool = os.path.join(self.a.src, "scripts", "udp-flow.py")
        pairs = (("B", "C"), ("C", "B"))
        recv, send = [], []
        for i, (src, dst) in enumerate(pairs):
            cmd = self.ns(dst) + ["python3", tool, "recv", "--port", str(6000 + i),
                                  "--secs", str(secs + 15)]
            self.logcmd(cmd)
            recv.append(subprocess.Popen(cmd, stdout=subprocess.PIPE, text=True))
        time.sleep(0.5)
        for i, (src, dst) in enumerate(pairs):
            cmd = self.ns(src) + ["python3", tool, "send", "--dst", self.ip(dst), "--port",
                                  str(6000 + i), "--rate", str(rate), "--size", str(size),
                                  "--secs", str(secs)]
            self.logcmd(cmd)
            send.append(subprocess.Popen(cmd, stdout=subprocess.PIPE, text=True))
        sent = sum(json.loads(p.communicate(timeout=secs + 30)[0])["sent"] for p in send)
        res = [json.loads(p.communicate(timeout=60)[0]) for p in recv]
        with open(self.path("udp-flow-%d.json" % size), "w") as f:
            json.dump(res, f)
        if not rows:
            return res
        got = sum(r["received"] for r in res)
        self.row(label, "delivered", 100.0 * got / sent if sent else 0.0, "%",
                 "%d of %d" % (got, sent))
        lat = [r for r in res if r["received"]]
        if lat:
            w = [r["received"] for r in lat]
            self.row(label, "latency mean", sum(r["mean_ms"] * k for r, k in zip(lat, w)) /
                     sum(w), "ms", "one way, at the receiver")
            self.row(label, "latency p95", max(r["p95_ms"] for r in lat), "ms",
                     "the larger of the directions")

    def sc_relay(self):
        """Relay through the hotspot and COPE: two clients that do not hear
        each other, without relay (today), with relay, with relay and COPE,
        each with the aggregation of the profile and without it. Ping,
        UDP both ways (saturated), TCP both ways, a game-like flow of
        small datagrams both ways. The counters of the hotspot say how
        many relayed MSDUs went coded."""
        size, slow_hz, fast_hz = RELAY_GAME
        hz = slow_hz if self.profile["net1500_bps"] < 25000 else fast_hz
        slug = lambda n: re.sub(r"[^a-z0-9]+", "-", n.lower()).strip("-")
        try:
            self.scen = "relay/no-relay"
            self.relay_start(False, False, None)
            self.step("ping B->C", self.ping, "B", "C", count=5)
            self.stop()
            for name, cope, agg in RELAY_CASES:
                self.scen = "relay/" + slug(name)
                self.relay_start(True, cope, agg)
                self.relay_step("ping B->C", self.ping, "B", "C", 20)
                self.relay_step("UDP both ways", self.relay_udp, "UDP both ways")
                self.relay_step("TCP both ways", self.relay_tcp, "TCP both ways")
                self.relay_step("game %d B %d Hz both ways" % (size, hz), self.relay_flow,
                                "game %d B %d Hz both ways" % (size, hz), hz, size,
                                self.t_raw)
                self.stop()
        finally:
            self.stop()
            self.scen = "relay"
            self.ip_map = {}

    def sc_hcmix(self):
        """A mixed network: A and B compress (hc on), C does not announce
        FART-HC (hc off). A sends compressed to B, plain to C, and plain
        to the broadcast address, because not every neighbour takes it."""
        opts = {"C": ["-o", "net.hc=off"]}
        self.start("medium-clean.ini", ["-o", "net.ipv6=%s/64" % PREFIX6, "-o", "net.hc=on"],
                   station_opts=opts)
        time.sleep(11)  # one HELLO interval (fart/iphc.h, ipv4_elide)

        def net(n):
            return self.ctl(n, "net")["net"]

        def check(what, before, after, key, want_more):
            d = after[key] - before[key]
            self.row("hcmix " + what, key, d, "")
            if (d > 0) != want_more:
                raise StepError("%s: %s changed by %d" % (what, key, d))

        for v6 in (False, True):
            tag = "IPv6" if v6 else "IPv4"
            b0, c0, a0 = net("B"), net("C"), net("A")
            self.step("ping A->B " + tag, self.ping, "A", "B", count=5,
                      label="ping A->B (hc on both) " + tag, to=self.ip6("B") if v6 else None)
            self.step("ping A->C " + tag, self.ping, "A", "C", count=5,
                      label="ping A->C (hc off at C) " + tag, to=self.ip6("C") if v6 else None)
            b1, c1, a1 = net("B"), net("C"), net("A")
            self.step("B rebuilt " + tag, check, "B, " + tag, b0, b1, "hc_rx", True)
            self.step("C plain " + tag, check, "C, " + tag, c0, c1, "hc_rx", False)
            self.step("C answered " + tag, check, "C, " + tag, c0, c1, "tun_tx_pkts", True)
            self.step("A no errors " + tag, check, "A, " + tag, a0, a1, "hc_err", False)

        def bcast():
            a0, b0 = net("A"), net("B")
            out = self.run(self.ns("A") + ["ping", "-n", "-c", "3", "-i", "2", "-W", "5",
                                           "ff02::1%radio0"],
                           save="ping-all-nodes.txt", check=False, timeout=60)
            a1, b1 = net("A"), net("B")
            self.row("hcmix ping6 ff02::1", "answers",
                     len(re.findall(r"bytes from fe80::ff:fe00:", out)), "")
            if not re.search(r"bytes from fe80::ff:fe00:3", out):
                raise StepError("C did not answer the broadcast")
            # B answers A compressed, but the requests of A go plain
            check("A broadcast", a0, a1, "hc_rx", True)
            check("B broadcast", b0, b1, "hc_rx", False)
        self.step("broadcast", bcast)

    def sc_hc(self):
        """FART-HC on and off, on the profile of the run, with the MAC
        timing of the LinHT handheld:
        ping over IPv4 and IPv6, and the periodic UDP flows of HC_FLOWS.
        Each row says hc off or hc on and the IP version."""
        block = int(round(HW_BLOCK_MS * 1e-3 * self.profile["fs"]))
        rx_lat_us = int(round(hw_rx_latency_blocks(self.a.profile) * block * 1e6 /
                              self.profile["fs"]))
        agg_ms = 250 if self.a.profile in (1, 2) else 800
        self.cw_min = HW_CW_MIN
        flows = HC_FLOWS.get(self.a.profile, HC_FLOWS[4])
        secs = 30 if self.a.quick else 60
        base = self.scen
        try:
            for hc in ("off", "on"):
                self.scen = "%s-%s" % (base, hc)
                opts = ["-o", "mac.turnaround_us=%d" % HW_TURNAROUND_US,
                        "-o", "mac.phy_rx_latency_us=%d" % rx_lat_us,
                        "-o", "mac.cw_min=%d" % HW_CW_MIN,
                        "-o", "profile %d.agg_max_airtime_ms=%d" % (self.a.profile, agg_ms),
                        "-o", "net.ipv6=%s/64" % PREFIX6, "-o", "net.hc=%s" % hc]
                try:
                    self.start("medium-clean.ini", opts, channeld_opts=["-b", str(block)])
                    # one HELLO interval: then a station leaves its own
                    # IPv4 address out (fart/iphc.h, ipv4_elide)
                    time.sleep(11)
                    for v6 in (False, True):
                        tag = "hc %s, %s" % (hc, "IPv6" if v6 else "IPv4")
                        m0 = self.ctl("A", "mac")["mac"]
                        self.step("ping " + tag, self.ping, "A", "B", count=40,
                                  label="ping A->B 56 B, " + tag,
                                  to=self.ip6("B") if v6 else None)
                        m1 = self.ctl("A", "mac")["mac"]
                        n = m1["msdu_sent"] - m0["msdu_sent"]
                        if n:
                            self.row("ping A->B 56 B, " + tag, "MSDU bytes, mean",
                                     (m1["msdu_bytes_sent"] - m0["msdu_bytes_sent"]) / n, "B",
                                     "at the MAC of A")
                        for name, rate, size, both in flows:
                            self.step(name + ", " + tag, self.flow, name + ", " + tag,
                                      rate, size, both, secs, v6)
                    net = {n: self.ctl(n, "net")["net"] for n in ("A", "B")}
                    for n in ("A", "B"):
                        self.row("FART-HC " + n, "sent compressed / plain",
                                 "%d / %d" % (net[n]["hc_tx"], net[n]["hc_tx_plain"]), "")
                        self.row("FART-HC " + n, "header bytes saved", net[n]["hc_tx_saved"], "B")
                        self.row("FART-HC " + n, "received / bad / not rebuilt",
                                 "%d / %d / %d" % (net[n]["hc_rx"], net[n]["hc_bad"],
                                                   net[n]["hc_err"]), "")
                        if net[n]["hc_bad"] or net[n]["hc_err"]:
                            raise StepError("station %s: %d bad, %d not rebuilt" %
                                            (n, net[n]["hc_bad"], net[n]["hc_err"]))
                    if hc == "on" and not (net["A"]["hc_tx"] and net["B"]["hc_rx"]):
                        raise StepError("hc on, but nothing was compressed")
                finally:
                    self.stop()
        finally:
            self.scen = base
            self.cw_min = CW_MIN

    def sc_turnaround(self):
        """One link with the MAC timing of the LinHT handheld: the block of
        the alsa backend, the measured turnaround and receiver latency, and
        the contention window of the units. The medium itself has no
        turnaround; the stations only wait as the units do. The rows have
        the same tests as the hardware campaign."""
        block = int(round(HW_BLOCK_MS * 1e-3 * self.profile["fs"]))
        self.cw_min = HW_CW_MIN
        rx_blocks = hw_rx_latency_blocks(self.a.profile)
        self.macsim_opts = ["--block", str(block), "--turnaround", str(HW_TURNAROUND_US),
                            "--rx-latency", str(rx_blocks),
                            "--cwmin", str(HW_CW_MIN)]
        rx_lat_us = int(round(rx_blocks * block * 1e6 / self.profile["fs"]))
        try:
            ceil_b = lambda x, b: math.ceil(x / b - 1e-9) * b
            t = self.timing(self.mtu)
            self.row("MAC timing", "block", t["block"], "ms")
            self.row("MAC timing", "slot", t["slot"], "ms")
            self.row("MAC timing", "DIFS", t["difs"], "ms")
            for size in (56, 512, 1400):
                self.row("estimate ping %d B" % size, "rtt avg", self.rtt_estimate_ms(size),
                         "ms", "T_B/2 + 2 ceil(A_data) + ceil(A_ack + DIFS) + CWmin/2 slot")
            for msdu in (1500, 100):
                t = self.timing(msdu)
                cycle = (ceil_b(t["data"], t["block"]) + ceil_b(t["ack"] + t["difs"], t["block"])
                         + self.cw_min / 2.0 * t["slot"])
                self.row("estimate single link, %d B" % msdu, "MAC goodput",
                         8.0 * msdu / cycle, "kbit/s",
                         "8 L / (ceil(A_data) + ceil(A_ack + DIFS) + CWmin/2 slot)")
                _, r = self.macsim("single %d" % msdu, ["-n", "2", "--traffic", "sink"],
                                   msdu=msdu)
                self.row("macsim single link, %d B" % msdu, "MAC goodput",
                         float(r["goodput_bps"]) / 1e3, "kbit/s",
                         "fart-macsim -n 2 --traffic sink " + " ".join(self.macsim_opts))
            for size in (100, 500, 1400):
                t = self.timing(size + 28)
                cycle = (ceil_b(t["data"], t["block"]) + ceil_b(t["ack"] + t["difs"], t["block"])
                         + self.cw_min / 2.0 * t["slot"])
                self.row("estimate single link", "UDP goodput, %d B" % size,
                         8.0 * size / cycle, "kbit/s", "datagram payload per MAC cycle")
            self.start("medium-clean.ini",
                       ["-o", "mac.turnaround_us=%d" % HW_TURNAROUND_US,
                        "-o", "mac.phy_rx_latency_us=%d" % rx_lat_us,
                        "-o", "mac.cw_min=%d" % HW_CW_MIN],
                       channeld_opts=["-b", str(block)])
            for size in (56, 512, 1400):
                self.step("ping %d" % size, self.ping, "A", "B", size=size)
                self.step("ping back %d" % size, self.ping, "B", "A", size=size)
            self.step("raw A->B 1500", self.raw, [("A", "B")], "fartd traffic A->B, 1500 B")
            self.step("raw A->B 100", self.raw, [("A", "B")], "fartd traffic A->B, 100 B",
                      size=100)
            for size in (100, 500, 1400):
                self.step("udp A->B %d" % size, self.udp, "A", "B", size=size)
            self.step("tcp A->B", self.tcp, "A", "B")
            self.step("tcp B->A", self.tcp, "B", "A")
        finally:
            self.stop()
            self.cw_min = CW_MIN
            self.macsim_opts = []

    def sc_aggregation(self):
        """One link A -> B with and without frame aggregation: ping, the
        traffic generator, iperf3 UDP and TCP, and the estimate of
        fart-macsim for the same parameters. The cases are in AGG_CASES."""
        prof = self.a.profile
        try:
            for name, frames, air_ms, hw in AGG_CASES:
                self.suffix = ", aggregation " + name
                fartd = ["-o", "mac.cw_min=%d" % HW_CW_MIN,
                         "-o", "profile %d.agg_max_frames=%d" % (prof, frames),
                         "-o", "profile %d.agg_max_airtime_ms=%d" % (prof, air_ms)]
                chan = []
                self.cw_min = HW_CW_MIN
                self.macsim_opts = ["--cwmin", str(HW_CW_MIN), "--agg", str(frames),
                                    "--agg-airtime", str(air_ms)]
                if hw:
                    block = int(round(HW_BLOCK_MS * 1e-3 * self.profile["fs"]))
                    rx_blocks = hw_rx_latency_blocks(prof)
                    rx_lat_us = int(round(rx_blocks * block * 1e6 / self.profile["fs"]))
                    self.macsim_opts = ["--block", str(block),
                                        "--turnaround", str(HW_TURNAROUND_US),
                                        "--rx-latency", str(rx_blocks)] + \
                        self.macsim_opts
                    fartd += ["-o", "mac.turnaround_us=%d" % HW_TURNAROUND_US,
                              "-o", "mac.phy_rx_latency_us=%d" % rx_lat_us]
                    chan = ["-b", str(block)]
                tag = "%d-%d%s" % (frames, air_ms, "-hw" if hw else "")
                _, r = self.macsim("agg " + tag, ["-n", "2", "--traffic", "sink"])
                self.row("macsim single link", "MAC goodput",
                         float(r["goodput_bps"]) / 1e3, "kbit/s",
                         "fart-macsim -n 2 --traffic sink " + " ".join(self.macsim_opts))
                self.row("macsim single link", "model", float(r["model_bps"]) / 1e3,
                         "kbit/s", "analytic model in fart-macsim")
                self.row("macsim single link", "MPDUs per aggregate",
                         float(r["agg_mean"]), "")
                self.start("medium-clean.ini", fartd, channeld_opts=chan)
                for size in (56, 1400):
                    self.step("ping %d" % size, self.ping, "A", "B", size=size)
                m0 = self.ctl("A", "mac")["mac"]
                self.step("raw A->B", self.raw, [("A", "B")], "fartd traffic A->B")
                m1 = self.ctl("A", "mac")["mac"]
                d = lambda k: m1.get(k, 0) - m0.get(k, 0)
                if d("tx_agg"):
                    self.row("fartd traffic A->B", "MPDUs per aggregate",
                             d("tx_agg_mpdu") / float(d("tx_agg")), "",
                             "%d aggregates" % d("tx_agg"))
                    self.row("fartd traffic A->B", "repeated MPDUs",
                             100.0 * d("tx_retry") / d("tx_agg_mpdu"), "%",
                             "%d of %d" % (d("tx_retry"), d("tx_agg_mpdu")))
                    self.row("fartd traffic A->B", "BLOCK_ACK timeouts", d("ba_timeout"), "")
                self.step("udp A->B", self.udp, "A", "B")
                self.step("tcp A->B", self.tcp, "A", "B")
                self.stop()
        finally:
            self.stop()
            self.suffix = ""
            self.cw_min = CW_MIN
            self.macsim_opts = []

    def sc_access(self):
        """Channel access, random backoff against ordered slots, with the
        MAC timing of the LinHT: ping, a game-like flow both ways, the
        traffic generator both ways and on a ring of all stations, and
        the access counters of all stations."""
        prof = self.a.profile
        block = int(round(HW_BLOCK_MS * 1e-3 * self.profile["fs"]))
        rx_blocks = hw_rx_latency_blocks(prof)
        rx_lat_us = int(round(rx_blocks * block * 1e6 / self.profile["fs"]))
        keys = ("tx_retry", "ack_timeout", "ba_timeout", "tx_fail", "access_n",
                "access_turn", "access_backoff", "access_xifs", "access_wait_s")
        try:
            for mode in ("random", "order"):
                self.suffix = ", access " + mode
                fartd = ["-o", "mac.access=%s" % mode,
                         "-o", "mac.turnaround_us=%d" % HW_TURNAROUND_US,
                         "-o", "mac.phy_rx_latency_us=%d" % rx_lat_us]
                self.start("medium-clean.ini", fartd, channeld_opts=["-b", str(block)])
                m0 = {n: self.ctl(n, "mac")["mac"] for n in self.names}
                self.step("ping", self.ping, "A", "B", count=30)
                rate = 5 if prof <= 6 else 25
                self.step("game", self.flow, "game %d/s both ways, 100 B" % rate,
                          rate, 100, True, 30, False)
                self.step("raw both ways", self.raw, [("A", "B"), ("B", "A")],
                          "fartd traffic A<->B")
                ring = [(a, self.names[(i + 1) % self.n])
                        for i, a in enumerate(self.names)]
                self.step("raw ring", self.raw, ring,
                          "fartd traffic ring, %d stations" % self.n)
                rest = [(a, "A") for a in self.names[2:]]
                for s_, d_ in rest:
                    self.ctl(s_, "traffic", "%s,0,%d" % (self.addr(d_), self.mtu))
                try:
                    self.step("game under load", self.flow,
                              "game %d/s both ways under load" % rate,
                              rate, 100, True, 30, False)
                finally:
                    for s_, _ in rest:
                        self.ctl(s_, "traffic", "off")
                m1 = {n: self.ctl(n, "mac")["mac"] for n in self.names}
                for k in keys:
                    self.row("counters of all stations", k,
                             sum(m1[n].get(k, 0) - m0[n].get(k, 0) for n in self.names),
                             "s" if k.endswith("_s") else "")
                self.stop()
        finally:
            self.stop()
            self.suffix = ""

    def sc_starve(self):
        """Two and three saturated TCP flows with the MAC timing of the
        LinHT, where one station sends and receives at once (a case seen
        on the bench: B->C next to A->B). Variants of the MAC
        settings in FART_STARVE_VARIANTS (label:opt+opt;...), default the
        ordered access with and without RDG and QoS, and the random
        access. Then the same with A as the hotspot of the clients B and
        C and the default settings (FART_STARVE_HOTSPOT_SETS): the hotspot
        in the middle, and a client in the middle. Rows: goodput of each
        flow and the MAC counters."""
        prof = self.a.profile
        block = int(round(HW_BLOCK_MS * 1e-3 * self.profile["fs"]))
        rx_lat_us = int(round(hw_rx_latency_blocks(prof) * block * 1e6 / self.profile["fs"]))
        keys = ("tx_retry", "ba_timeout", "msdu_dropped", "qos_aqm_drop", "access_n",
                "rdg_tx", "airtime_tx_s")
        spec = os.environ.get("FART_STARVE_VARIANTS",
                              "default:;rdg-off:mac.rdg=no;qos-off:mac.qos=no;"
                              "random:mac.access=random")
        sets = os.environ.get("FART_STARVE_SETS", "B>C,A>B;A>B,C>A;A>B,B>C,C>A")
        hotspot_sets = os.environ.get("FART_STARVE_HOTSPOT_SETS", "B>A,A>C;B>C,C>A")
        timing = ["-o", "mac.turnaround_us=%d" % HW_TURNAROUND_US,
                  "-o", "mac.phy_rx_latency_us=%d" % rx_lat_us]

        def flows(sets):
            for s in filter(None, sets.split(";")):
                pairs = [tuple(p.split(">")) for p in s.split(",")]
                m0 = {n: self.ctl(n, "mac")["mac"] for n in self.names}
                self.step("tcp " + s, self.tcp_pairs, pairs, "tcp " + s, True)
                m1 = {n: self.ctl(n, "mac")["mac"] for n in self.names}
                for n in self.names:
                    for k in keys:
                        self.row("tcp %s counters %s" % (s, n), k,
                                 m1[n].get(k, 0) - m0[n].get(k, 0),
                                 "s" if k.endswith("_s") else "")
        try:
            for v in spec.split(";"):
                label, _, opts = v.partition(":")
                self.suffix = ", " + label
                fartd = list(timing)
                for o in filter(None, opts.split("+")):
                    fartd += ["-o", o]
                self.start("medium-clean.ini", fartd, channeld_opts=["-b", str(block)])
                flows(sets)
                self.stop()
            if hotspot_sets:
                self.suffix = ", hotspot"
                clients, opts = self.hotspot_opts()
                self.start("medium-clean.ini", timing, channeld_opts=["-b", str(block)],
                           station_opts=opts)
                self.wait_for(lambda: all(self.ctl(n, "assoc")["assoc"]["state"] ==
                                          "associated" for n in clients),
                              40, "not all clients got an ACCEPT (see fartd-*.log)")
                self.ip_map = {n: self.ctl(n, "assoc")["assoc"]["ipv4"].split("/")[0]
                               for n in clients}
                time.sleep(12)  # one HELLO interval: the clients learn each other's address
                flows(hotspot_sets)
        finally:
            self.stop()
            self.ip_map = {}
            self.suffix = ""

    # --------------------------------------------------------------- output

    def write_summary(self):
        # Keep the rows of scenarios that this run did not repeat.
        old = os.path.join(self.out, "summary.csv")
        if os.path.exists(old):
            done = set(self.a.scenarios)
            with open(old) as f:
                keep = [r for r in csv.DictReader(f)
                        if r["scenario"].split("-rts-")[0] not in done and
                        r.get("profile") == self.profile["name"]]
            for r in keep:
                try:
                    r["value"] = float(r["value"]) if "." in r["value"] else int(r["value"])
                except ValueError:
                    pass
            order = {s: i for i, s in enumerate(SCENARIOS)}
            self.rows = sorted(keep + self.rows,
                               key=lambda r: order.get(r["scenario"].split("-rts-")[0], 99))
        with open(os.path.join(self.out, "summary.csv"), "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=["profile", "scenario", "test", "metric",
                                              "value", "unit", "note"])
            w.writeheader()
            for r in self.rows:
                r = dict(r)
                if isinstance(r["value"], float):
                    r["value"] = "%.3f" % r["value"]
                w.writerow(r)
        with open(os.path.join(self.out, "summary.md"), "w") as f:
            p = self.profile
            f.write("# FART simulation results\n\n")
            f.write("PHY profile %d (%s), %d S/s, %d stations, MTU %d, %s.\n\n" %
                    (self.a.profile, p["name"], p["fs"], self.n, self.mtu,
                     time.strftime("%Y-%m-%d %H:%M")))
            f.write("Made by `scripts/sim-docker.sh`; commands in `commands.log`, raw "
                    "output in the scenario directories.\n")
            scen = None
            for r in self.rows:
                if r["scenario"] != scen:
                    scen = r["scenario"]
                    f.write("\n## %s\n\n| test | metric | value | unit | note |\n"
                            "|---|---|---:|---|---|\n" % scen)
                v = r["value"]
                if isinstance(v, float):
                    v = "%.2f" % v
                f.write("| %s | %s | %s | %s | %s |\n" %
                        (r["test"], r["metric"], v, r["unit"], r["note"]))
            if self.failed:
                f.write("\n## Failed steps\n\n")
                for x in self.failed:
                    f.write("- %s\n" % x)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--build", required=True, help="build directory with the binaries")
    ap.add_argument("--src", required=True, help="source tree (for configs/)")
    ap.add_argument("--out", required=True, help="results directory")
    ap.add_argument("--stations", type=int, default=4, choices=(3, 4))
    ap.add_argument("--profile", type=int, default=1,
                    help="PHY profile 1 to 13 (default 1)")
    ap.add_argument("--quick", action="store_true", help="half the test times")
    ap.add_argument("--seed", type=int, default=1,
                    help="scenario relay: seed of the medium and of the stations (default 1: "
                         "the seeds of the configuration files)")
    ap.add_argument("--no-aggregation", action="store_true",
                    help="every station sends one MPDU per channel access (frame "
                         "aggregation off), as in the numbers of README.md")
    ap.add_argument("--backend", default="virtual", choices=("virtual", "virtual-split"),
                    help="radio backend of every station: virtual-split runs the front end "
                         "of each station in a fart-fe process (default virtual)")
    ap.add_argument("--fe-event-lag", type=int, default=0,
                    help="virtual-split: fart-fe sends the events of each block this many blocks "
                         "late, as the M33 of the LinHT whose receiver runs behind its intake")
    ap.add_argument("scenarios", nargs="*", default=SCENARIOS,
                    help="default: " + " ".join(SCENARIOS) + "; on request: " +
                    " ".join(OPTIONAL_SCENARIOS))
    args = ap.parse_args()
    for s in args.scenarios:
        if s not in SCENARIOS + OPTIONAL_SCENARIOS:
            ap.error("unknown scenario '%s'" % s)
    os.makedirs(args.out, exist_ok=True)
    sim = Sim(args)
    try:
        for s in args.scenarios:
            sim.scenario(s, getattr(sim, "sc_" + s))
    except KeyboardInterrupt:
        sim.failed.append("interrupted")
    finally:
        sim.stop()
        sim.write_summary()
    if sim.failed:
        print("\nFAILED steps:", file=sys.stderr)
        for x in sim.failed:
            print("  " + x, file=sys.stderr)
        return 1
    print("\nall steps ok; results in %s" % args.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
