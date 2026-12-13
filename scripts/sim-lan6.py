#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
IPv6 for the networks behind the stations, end to end on the PC:

    laptop A -- usb0 [station A] radio0 ~~ FART ~~ radio0 [station B] usb0 -- laptop B

Each station runs the real fartd in its own network namespace (radio0 on
the virtual medium, fart-channeld in real time) with [lan] interface =
usb0. Its laptop is a namespace behind a veth pair. The laptops configure
themselves from the router advertisements of the stations only (SLAAC and
the routes of RFC 4191), as a real laptop on the USB network does.

Scenarios:

  peer      No hotspot. Each station has the unique local prefix of its
            callsign. Laptop A pings laptop B, the routes come from the
            callsigns in the HELLO frames and go when the station is gone.
            No neighbour discovery on air.
  hotspot   Station B is a hotspot with an IPv6 pool, station A is a
            client: the ACCEPT carries the delegated prefix, laptop A
            gets an address in it and a default route. Then the hotspot
            gets another pool at run time (renumbering), and at the end
            the hotspot goes away and the lease runs out.
  late      The wired interface appears after the start of fartd.
  relay     A hotspot and two clients that do not hear each other: one
            client reaches the other through the hotspot.
  ndcost    Measurement: the IPv6 control traffic that goes on air with
            the filter of fartd off (the kernel talks neighbour discovery
            and MLD on radio0 as on any link) and on.

Needs root (namespaces, TUN): run it in the simulation container with
scripts/sim-lan6.sh.

    sim-lan6.py --build BUILD --out OUT [-p PROFILE] [SCENARIO...]
"""
import argparse
import csv
import hashlib
import ipaddress
import json
import os
import re
import signal
import subprocess
import sys
import time

FAILS = []
ROWS = []
CALLS = {1: "N5CALL-1", 2: "N1CALL-1", 3: "N2CALL-1"}
CALLSIGN_LATE = CALLS[1]
POOL1 = "2001:db8:73::/48"       # documentation prefix (RFC 3849) as the
POOL2 = "2001:db8:7400::/56"     # delegated prefix of an upstream network
LEASE_S = 30


def check(cond, what):
    print(("ok: " if cond else "FAIL: ") + what, flush=True)
    if not cond:
        FAILS.append(what)


def row(scenario, metric, value, unit="", note=""):
    ROWS.append({"scenario": scenario, "metric": metric, "value": value, "unit": unit,
                 "note": note})
    print("   %s: %s = %s %s %s" % (scenario, metric, value, unit, note), flush=True)


def ula(callsign):
    """The /48 of a callsign, as fartd computes it (fart/net.h)."""
    h = hashlib.sha256(b"FART-ULA-1:" + callsign.upper().encode()).digest()
    return ipaddress.IPv6Network((int.from_bytes(b"\xfd" + h[:5] + bytes(10), "big"), 48))


def subnet(net48, n):
    return list(net48.subnets(new_prefix=64))[n]


class Sim:
    def __init__(self, a):
        self.a = a
        self.dir = os.path.abspath(a.out)
        os.makedirs(self.dir, exist_ok=True)
        self.procs = {}
        self.rate = 62500 if a.profile <= 6 else 250000
        self.scen = ""

    def path(self, *p):
        d = os.path.join(self.dir, self.scen)
        os.makedirs(d, exist_ok=True)
        return os.path.join(d, *p)

    def sh(self, cmd, check_rc=True, timeout=120):
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        with open(self.path("commands.log"), "a") as f:
            f.write("$ %s\n%s%s" % (" ".join(cmd), r.stdout, r.stderr))
        if check_rc and r.returncode:
            raise RuntimeError("%s: %s" % (" ".join(cmd), r.stderr.strip() or r.stdout.strip()))
        return r

    def ns(self, name, *cmd, **kw):
        return self.sh(["ip", "netns", "exec", name] + list(cmd), **kw)

    # ---------------------------------------------------------------- set up

    def medium(self, links=("A <-> B gain_db=40",)):
        self.sock = self.path("m.sock")
        for f in (self.sock, self.sock + ".ctl"):
            if os.path.exists(f):
                os.unlink(f)
        self.procs["medium"] = subprocess.Popen(
            ["nice", "-n", "19", os.path.join(self.a.build, "tools/channeld/fart-channeld"),
             "-s", self.sock, "-r", str(self.rate), "-m", "realtime", "-n", "-70", "-i", "0",
             "-q"] + [x for l in links for x in ("-L", l)],
            stderr=open(self.path("medium.log"), "a"))
        for _ in range(100):
            if os.path.exists(self.sock):
                break
            time.sleep(0.05)

    def ctl_sock(self, n):
        return self.path("fartd%d.ctl" % n)

    def ctl(self, n, *cmd):
        r = self.sh([os.path.join(self.a.build, "tools/fartctl/fartctl"), "-s",
                     self.ctl_sock(n), "--json"] + list(cmd), check_rc=False, timeout=10)
        try:
            return json.loads(r.stdout)
        except ValueError:
            return {}

    def ctl_text(self, n, *cmd):
        return self.sh([os.path.join(self.a.build, "tools/fartctl/fartctl"), "-s",
                        self.ctl_sock(n), "--raw"] + list(cmd), check_rc=False,
                       timeout=10).stdout

    def netns(self, n, lan=True):
        st, lp = "v6S%d" % n, "v6L%d" % n
        for x in (st, lp):
            subprocess.run(["ip", "netns", "del", x], capture_output=True)
            self.sh(["ip", "netns", "add", x])
            self.ns(x, "ip", "link", "set", "lo", "up")
        if lan:
            self.usb(n)

    def usb(self, n):
        """The USB network: usb0 on the station, eth0 on the laptop. The
        laptop is a plain host: it takes router advertisements with their
        route options, nothing is configured by hand."""
        st, lp = "v6S%d" % n, "v6L%d" % n
        self.sh(["ip", "link", "add", "usb0", "netns", st, "type", "veth",
                 "peer", "name", "eth0", "netns", lp])
        self.ns(lp, "sysctl", "-qw", "net.ipv6.conf.eth0.accept_ra=1",
                "net.ipv6.conf.eth0.accept_ra_rt_info_max_plen=64",
                "net.ipv6.conf.eth0.accept_ra_rt_info_min_plen=0",
                "net.ipv6.conf.eth0.use_tempaddr=0")
        self.ns(st, "ip", "link", "set", "usb0", "up")
        self.ns(lp, "ip", "link", "set", "eth0", "up")

    def station(self, n, extra="", lan=True, net="", role="peer"):
        name = "ABC"[n - 1]
        ini = self.path("fartd%d.ini" % n)
        with open(ini, "w") as f:
            f.write("""[station]
name = %s
callsign = %s
address = 0x%04x
seed = %d
role = %s
log_level = info
[radio]
backend = virtual
medium = %s
[phy]
profile = %d
[mac]
cw_min = 7
neighbour_timeout_ms = 12000
hello_interval_ms = 3000
[net]
tun = yes
tun_name = radio0
%s
[control]
socket = %s
[safety]
tx_enable = yes
%s
%s
""" % (name, CALLS[n], n, 100 + n, role, self.sock, self.a.profile,
       net or "ipv4 = 10.73.0.%d/24" % n, self.ctl_sock(n),
       "[lan]\ninterface = usb0\nra_interval_s = 10" if lan else "", extra))
        self.procs["fartd%d" % n] = subprocess.Popen(
            ["ip", "netns", "exec", "v6S%d" % n, "nice", "-n", "19",
             os.path.join(self.a.build, "src/daemon/fartd"), "-c", ini],
            stderr=open(self.path("fartd%d.log" % n), "a"))

    def stop_proc(self, key, sig=signal.SIGTERM):
        p = self.procs.pop(key, None)
        if p and p.poll() is None:
            p.send_signal(sig)
            try:
                p.wait(timeout=10)
            except subprocess.TimeoutExpired:
                p.kill()

    def stop(self):
        for k in list(self.procs):
            if k != "medium":
                self.stop_proc(k)
        self.stop_proc("medium")
        for n in (1, 2, 3):
            for x in ("v6S%d" % n, "v6L%d" % n):
                subprocess.run(["ip", "netns", "del", x], capture_output=True)

    def wait(self, cond, timeout, step=0.5):
        end = time.time() + timeout
        while time.time() < end:
            if cond():
                return True
            time.sleep(step)
        return False

    # ------------------------------------------------------------- helpers

    def addrs(self, ns, dev):
        """[(address, flags)] of the global addresses of dev."""
        out = self.ns(ns, "ip", "-6", "-o", "addr", "show", "dev", dev, "scope",
                      "global").stdout
        res = []
        for line in out.splitlines():
            m = re.search(r"inet6 (\S+)/\d+ (.*)", line)
            if m:
                res.append((ipaddress.IPv6Address(m.group(1)), m.group(2)))
        return res

    def laptop_addr(self, n, net, usable=True):
        """The address of laptop n in net: ready (not tentative) and, with
        usable, not deprecated."""
        for a, flags in self.addrs("v6L%d" % n, "eth0"):
            if a in net and "tentative" not in flags and \
               (not usable or "deprecated" not in flags):
                return str(a)
        return None

    def deprecated(self, n, net):
        return any(a in net and "deprecated" in flags
                   for a, flags in self.addrs("v6L%d" % n, "eth0"))

    def routes(self, ns):
        return self.ns(ns, "ip", "-6", "route", "show").stdout

    def ping(self, src, dst, count=5, size=56, interval=1.0, timeout_s=10, source=None):
        cmd = ["ping", "-6", "-c", str(count), "-s", str(size), "-i", str(interval), "-W",
               str(timeout_s)] + (["-I", source] if source else []) + [dst]
        r = self.ns(src, *cmd, check_rc=False, timeout=count * interval + timeout_s + 30)
        m = re.search(r"(\d+) received", r.stdout)
        rx = int(m.group(1)) if m else 0
        m = re.search(r"= ([\d.]+)/([\d.]+)/([\d.]+)", r.stdout)
        rtt = float(m.group(2)) if m else None
        return rx, rtt, r.stdout + r.stderr

    def counters(self, n):
        mac = self.ctl(n, "mac").get("mac", {})
        net = self.ctl(n, "net").get("net", {})
        return {"airtime_s": float(mac.get("airtime_tx_s", 0)),
                "tx_data": int(mac.get("tx_data", 0)),
                "tx_hello": int(mac.get("tx_hello", 0)),
                "drop_nd": int(net.get("drop_nd", 0)),
                "nd_passed": int(net.get("nd_passed", 0)),
                "tun_rx_v6": int(net.get("tun_rx_v6", 0))}

    # ----------------------------------------------------------- scenarios

    def sc_peer(self):
        u = {n: ula(CALLS[n]) for n in (1, 2)}
        lan = {n: subnet(u[n], 1) for n in (1, 2)}
        self.medium()
        for n in (1, 2):
            self.netns(n)
            self.station(n)
        t0 = time.time()
        ok = self.wait(lambda: all(self.laptop_addr(n, lan[n]) for n in (1, 2)), 30)
        check(ok, "both laptops have an address in the prefix of the callsign of their "
              "station, from the router advertisement (%.1f s)" % (time.time() - t0))
        la = {n: self.laptop_addr(n, lan[n]) for n in (1, 2)}
        print("   laptop A %s, laptop B %s" % (la[1], la[2]))
        r = self.routes("v6L1")
        check(re.search(r"^fc00::/7 via fe80::\S+ dev eth0", r, re.M) is not None,
              "laptop A has the route fc00::/7 through its station (route information option)")
        check(not re.search(r"^default", r, re.M),
              "laptop A has no default route through the station")
        net = self.ctl(1, "net").get("net", {})
        check(net.get("ula") == str(u[1]), "station A: prefix of %s is %s (%s)" %
              (CALLS[1], u[1], net.get("ula")))
        ok = self.wait(lambda: str(u[2]) in self.ctl_text(1, "route") and
                       str(u[1]) in self.ctl_text(2, "route"), 20)
        check(ok, "each station routes the prefix of the callsign of the other one "
              "(from its HELLO)")
        check("%s dev radio0" % u[2] in self.routes("v6S1"),
              "station A: kernel route %s on radio0" % u[2])
        own = [str(a) for a, _ in self.addrs("v6S1", "radio0")]
        check(str(u[1][1]) in own, "station A has %s on radio0" % u[1][1])

        n = 10
        rx, rtt, out = self.ping("v6L1", la[2], n)
        check(rx >= n - 1, "laptop A pings laptop B: %d of %d, RTT %s ms" % (rx, n, rtt))
        row("peer", "ping laptop A to laptop B, mean RTT", rtt, "ms", "%d of %d" % (rx, n))
        rx, rtt, _ = self.ping("v6L2", la[1], 5)
        check(rx >= 4, "laptop B pings laptop A: %d of 5, RTT %s ms" % (rx, rtt))
        rx, rtt, _ = self.ping("v6L1", str(u[2][1]), 5)
        check(rx >= 4, "laptop A pings station B at %s: %d of 5" % (u[2][1], rx))
        rx, rtt, _ = self.ping("v6S1", str(u[2][1]), 5)
        check(rx >= 4, "station A pings station B at %s: %d of 5, RTT %s ms" %
              (u[2][1], rx, rtt))
        row("peer", "ping station A to station B (callsign addresses), mean RTT", rtt, "ms")
        rx, rtt, _ = self.ping("v6S1", "fe80::ff:fe00:2%radio0", 5)
        check(rx >= 4, "station A pings the link-local address of station B: %d of 5, "
              "RTT %s ms" % (rx, rtt))
        row("peer", "ping station A to station B (link-local), mean RTT", rtt, "ms")
        rx, rtt, _ = self.ping("v6L1", la[2], 4, size=1400, interval=3)
        check(rx >= 3, "1400-byte ping laptop to laptop: %d of 4" % rx)

        # what has no station gets an answer at once, nothing goes on air
        c0 = self.counters(1)
        rx, _, out = self.ping("v6L1", str(subnet(u[1], 7)[5]), 2, timeout_s=2)
        check(rx == 0 and ("unreachable" in out.lower() or "no route" in out.lower()),
              "an unused subnet of the own prefix: unreachable")
        rx, _, out = self.ping("v6L1", "fd00:dead:beef::1", 2, timeout_s=2)
        check(rx == 0 and ("unreachable" in out.lower() or "no route" in out.lower()),
              "the prefix of a callsign that is not heard: unreachable")
        c1 = self.counters(1)
        check(c1["tx_data"] == c0["tx_data"], "nothing of that went on air")

        # quiet link: no IPv6 control traffic at all
        c0 = {n: self.counters(n) for n in (1, 2)}
        time.sleep(20)
        c1 = {n: self.counters(n) for n in (1, 2)}
        d = sum(c1[n]["tx_data"] - c0[n]["tx_data"] for n in (1, 2))
        check(d == 0, "20 s without user traffic: %d DATA frames on air (router "
              "advertisements stay on the wired side)" % d)
        ra = self.ctl(1, "net").get("lan", {})
        check(int(ra.get("ra_tx", 0)) >= 3, "station A sent %s router advertisements to "
              "usb0" % ra.get("ra_tx"))
        row("peer", "DATA frames on air in 20 s idle", d, "", "both stations")
        row("peer", "ND/MLD datagrams of the kernel on radio0 (dropped)",
            sum(c1[n]["drop_nd"] for n in (1, 2)), "", "both stations, since start")

        # station B leaves: its prefix goes from station A
        self.stop_proc("fartd2")
        ok = self.wait(lambda: str(u[2]) not in self.ctl_text(1, "route"), 20)
        check(ok, "station B left: station A forgot %s" % u[2])
        rx, _, out = self.ping("v6L1", la[2], 2, timeout_s=2)
        check(rx == 0 and ("unreachable" in out.lower() or "no route" in out.lower()),
              "laptop A gets unreachable for laptop B")
        # station A stops: its last advertisement takes the route back
        self.stop_proc("fartd1")
        ok = self.wait(lambda: "fc00::/7" not in self.routes("v6L1"), 10)
        check(ok, "station A stopped: laptop A lost the route fc00::/7")
        check(self.deprecated(1, lan[1]), "and its address is deprecated")
        check(self.ns("v6S1", "cat", "/proc/sys/net/ipv6/conf/all/forwarding").stdout.strip()
              == "0", "forwarding is back to off")
        check("unreachable" not in self.routes("v6S1"), "no reject route left behind")

    def sc_hotspot(self):
        u = {n: ula(CALLS[n]) for n in (1, 2)}
        pool1, pool2 = ipaddress.IPv6Network(POOL1), ipaddress.IPv6Network(POOL2)
        d1 = list(pool1.subnets(new_prefix=64))[1]       # slot 0
        d2 = list(pool2.subnets(new_prefix=64))[1]
        self.medium()
        self.netns(1)
        self.netns(2)
        # station B: the hotspot; station A: a client with a laptop
        self.station(2, net="ipv4 = 10.73.0.1/24", role="hotspot", extra="""[hotspot]
network_name = SIM-V6
ipv4_pool = 10.73.0.10-10.73.0.50
ipv6_pool = %s
lease_time_s = %d
beacon_interval_ms = 2000
""" % (POOL1, LEASE_S))
        self.station(1, net="ipv4 = none", role="client", extra="""[client]
request = ipv4,ipv6
route = ::/0
""")
        t0 = time.time()
        ok = self.wait(lambda: self.ctl(1, "assoc").get("assoc", {}).get("state") ==
                       "associated", 40)
        check(ok, "station A is associated (%.1f s)" % (time.time() - t0))
        a = self.ctl(1, "assoc").get("assoc", {})
        check(a.get("ipv6") == str(d1), "the ACCEPT carries the prefix %s (%s)" %
              (d1, a.get("ipv6")))
        ok = self.wait(lambda: self.laptop_addr(1, d1) is not None, 20)
        check(ok, "laptop A has an address in the delegated prefix %s (%.1f s after the "
              "start)" % (d1, time.time() - t0))
        row("hotspot", "start to laptop address in the delegated prefix", time.time() - t0, "s")
        la1 = self.laptop_addr(1, d1)
        r = self.routes("v6L1")
        check(re.search(r"^default via fe80::\S+ dev eth0 .*pref low", r, re.M) is not None,
              "laptop A has a default route of low preference through station A")
        # both prefixes can come in one advertisement: the duplicate address
        # detection of the laptop ends at its own time for each address
        ok = self.wait(lambda: self.laptop_addr(1, subnet(u[1], 1)) is not None, 10)
        check(ok, "laptop A also has its address in the prefix of the callsign")
        lb = None
        self.wait(lambda: self.laptop_addr(2, subnet(u[2], 1)) is not None, 20)
        lb = self.laptop_addr(2, subnet(u[2], 1))
        check(lb is not None, "laptop B (behind the hotspot) has %s" % lb)
        r = self.routes("v6L2")
        check(re.search(r"^%s via fe80::\S+ dev eth0" % re.escape(str(pool1)), r, re.M)
              is not None, "laptop B has the route to the pool %s through the hotspot" % pool1)
        r = self.routes("v6S2")
        check("%s dev radio0" % pool1 in r, "hotspot: kernel route of the pool on radio0")
        net2 = self.ctl_text(2, "net")
        check("prefix=%s addr=0x0001" % d1 in net2, "hotspot: %s goes to node 0x0001" % d1)

        n = 10
        rx, rtt, _ = self.ping("v6L2", la1, n)
        check(rx >= n - 1, "laptop B pings laptop A at its delegated address %s: %d of %d, "
              "RTT %s ms" % (la1, rx, n, rtt))
        row("hotspot", "ping laptop B to laptop A (delegated prefix), mean RTT", rtt, "ms",
            "%d of %d" % (rx, n))
        rx, rtt, _ = self.ping("v6L1", lb, 5)
        check(rx >= 4, "laptop A pings laptop B: %d of 5" % rx)
        rx, rtt, _ = self.ping("v6L1", str(pool1[0x00fffe000002]), 5, source=la1)
        check(rx >= 4, "laptop A pings the hotspot on the radio prefix %s from its delegated "
              "address (default route): %d of 5" % (pool1[0x00fffe000002], rx))
        rx, _, out = self.ping("v6L2", str(list(pool1.subnets(new_prefix=64))[9][1]), 2,
                               timeout_s=2)
        check(rx == 0, "a prefix of the pool that no client has: no answer")

        # the IPv6 part of the control traffic
        c = {k: self.counters(k) for k in (1, 2)}
        mac1 = self.ctl(1, "mac").get("mac", {})
        row("hotspot", "JOIN frames of the client so far", mac1.get("tx_join", "?"))
        row("hotspot", "ND/MLD datagrams of the kernel on radio0 (dropped)",
            sum(c[k]["drop_nd"] for k in (1, 2)), "", "both stations")

        # renumbering: the upstream network gave the hotspot another prefix
        t1 = time.time()
        out = self.ctl_text(2, "pool6", POOL2)
        check("error" not in out and str(d2) in out,
              "hotspot: pool6 %s, the client slot now has %s" % (POOL2, d2))
        ok = self.wait(lambda: self.laptop_addr(1, d2) is not None, 30)
        check(ok, "renumbering: laptop A has an address in %s after %.1f s" %
              (d2, time.time() - t1))
        row("hotspot", "renumbering: pool change to new laptop address", time.time() - t1, "s")
        check(self.deprecated(1, d1), "the address in the old prefix %s is deprecated" % d1)
        check(self.laptop_addr(1, d1) is None, "and no longer used for new connections")
        la2 = self.laptop_addr(1, d2)
        ok = self.wait(lambda: str(pool2) in self.routes("v6L2") and
                       str(pool1) not in self.routes("v6L2"), 15)
        check(ok, "laptop B: route to the new pool, the old one is withdrawn")
        rx, rtt, _ = self.ping("v6L2", la2, 5)
        check(rx >= 4, "laptop B pings laptop A at its new address %s: %d of 5" % (la2, rx))
        a = self.ctl(1, "assoc").get("assoc", {})
        check(a.get("ipv4") == "10.73.0.10/24", "the IPv4 address of the client did not "
              "change (%s)" % a.get("ipv4"))
        check("%s dev lo" % d1 not in self.routes("v6S1") and
              "unreachable %s" % d1 not in self.routes("v6S1"),
              "station A: the reject route of the old prefix is gone")

        # the hotspot dies without a LEAVE: the lease runs out
        t2 = time.time()
        self.stop_proc("fartd2", signal.SIGKILL)
        ok = self.wait(lambda: self.ctl(1, "assoc").get("assoc", {}).get("state") !=
                       "associated", LEASE_S + 15)
        check(ok, "hotspot gone: the association of station A ended after %.0f s (lease "
              "%d s)" % (time.time() - t2, LEASE_S))
        ok = self.wait(lambda: self.deprecated(1, d2) and
                       not re.search(r"^default", self.routes("v6L1"), re.M), 10)
        check(ok, "laptop A: the delegated address is deprecated and the default route "
              "is gone")
        check(self.laptop_addr(1, subnet(u[1], 1)) is not None,
              "laptop A keeps its address in the prefix of the callsign")
        row("hotspot", "hotspot lost to deprecated prefix on the laptop", time.time() - t2, "s",
            "lease %d s" % LEASE_S)

    def sc_relay(self):
        """Two clients that do not hear each other reach each other through
        the hotspot, by the addresses of their callsigns."""
        u = {n: ula(CALLS[n]) for n in (1, 2, 3)}
        self.medium(("A <-> B gain_db=40", "C <-> B gain_db=40", "A <-> C gain_db=none"))
        for n in (1, 2, 3):
            self.netns(n, lan=False)
        # the hotspot routes between its clients: forwarding is the
        # business of the operator when the hotspot has no wired network
        self.ns("v6S2", "sysctl", "-qw", "net.ipv6.conf.all.forwarding=1")
        self.station(2, net="ipv4 = 10.73.0.1/24", role="hotspot", lan=False,
                     extra="""[hotspot]
network_name = SIM-V6
ipv4_pool = 10.73.0.10-10.73.0.50
ipv6_pool = %s
beacon_interval_ms = 2000
""" % POOL1)
        for n in (1, 3):
            self.station(n, net="ipv4 = none", role="client", lan=False,
                         extra="[client]\nrequest = ipv4,ipv6\n")
        ok = self.wait(lambda: all(self.ctl(n, "assoc").get("assoc", {}).get("state") ==
                                   "associated" for n in (1, 3)), 40)
        check(ok, "both clients are associated")
        time.sleep(7)   # two HELLO intervals: who hears whom is settled
        check(str(u[3]) not in self.ctl_text(1, "route"),
              "client A does not hear client C: no route to the prefix of its callsign")
        check(str(u[1]) in self.ctl_text(2, "route") and str(u[3]) in self.ctl_text(2, "route"),
              "the hotspot routes the prefixes of both callsigns")
        check("fc00::/7 via fe80::ff:fe00:2 dev radio0" in self.routes("v6S1"),
              "client A: fc00::/7 through the hotspot")
        n = 10
        rx, rtt, _ = self.ping("v6S1", str(u[3][1]), n, interval=1.5)
        check(rx >= n - 1, "client A pings client C at %s through the hotspot: %d of %d, "
              "RTT %s ms" % (u[3][1], rx, n, rtt))
        row("relay", "ping client to hidden client through the hotspot, mean RTT", rtt, "ms",
            "%d of %d, two hops each way" % (rx, n))
        rx, rtt, _ = self.ping("v6S1", str(u[2][1]), 5)
        check(rx >= 4, "client A pings the hotspot: %d of 5, RTT %s ms" % (rx, rtt))
        row("relay", "ping client to hotspot, mean RTT", rtt, "ms")
        net2 = self.ctl(2, "net").get("net", {})
        row("relay", "ICMPv6 redirects of the hotspot kernel, dropped", net2.get("drop_nd", "?"))

    def sc_late(self):
        """The wired interface appears after the start of fartd (a USB
        network that comes up when the laptop is plugged in)."""
        lan = subnet(ula(CALLSIGN_LATE), 1)
        self.medium()
        self.netns(1, lan=False)
        self.station(1)
        time.sleep(3)
        check(self.procs["fartd1"].poll() is None, "fartd runs without its wired interface")
        check(self.ctl(1, "net").get("lan", {}).get("interface") == "-",
              "and reports no wired network")
        t0 = time.time()
        self.usb(1)
        ok = self.wait(lambda: self.laptop_addr(1, lan) is not None, 20)
        check(ok, "the interface appeared: the laptop has its address %.1f s later" %
              (time.time() - t0))
        row("late", "interface up to laptop address", time.time() - t0, "s",
            "retry every 5 s")

    def sc_ndcost(self):
        """Two stations, 60 s without user traffic after the start, with
        the filter off and on. The difference is the neighbour discovery
        and MLD traffic of the kernel."""
        secs = 60
        res = {}
        for mode in ("no", "yes"):
            self.medium()
            for n in (1, 2):
                self.netns(n, lan=False)
                self.station(n, lan=False,
                             net="ipv4 = 10.73.0.%d/24\nipv6 = fd00:73::/64\nnd_filter = %s\n"
                                 "hc = off" % (n, mode))
            time.sleep(secs)
            c = {n: self.counters(n) for n in (1, 2)}
            mac = {n: self.ctl(n, "mac").get("mac", {}) for n in (1, 2)}
            res[mode] = {
                "airtime": sum(c[n]["airtime_s"] for n in (1, 2)),
                "data": sum(c[n]["tx_data"] for n in (1, 2)),
                "hello": sum(c[n]["tx_hello"] for n in (1, 2)),
                "nd": sum(c[n]["drop_nd"] + c[n]["nd_passed"] for n in (1, 2)),
            }
            with open(self.path("counters-filter-%s.json" % mode), "w") as f:
                json.dump({"net": c, "mac": mac}, f, indent=1)
            for k in list(self.procs):
                self.stop_proc(k)
            for n in (1, 2):
                subprocess.run(["ip", "netns", "del", "v6S%d" % n], capture_output=True)
                subprocess.run(["ip", "netns", "del", "v6L%d" % n], capture_output=True)
        for mode, name in (("no", "filter off"), ("yes", "filter on")):
            r = res[mode]
            row("ndcost", "%s: ND/MLD datagrams from the kernel" % name, r["nd"], "",
                "2 stations, %d s" % secs)
            row("ndcost", "%s: DATA frames on air" % name, r["data"])
            row("ndcost", "%s: HELLO frames on air" % name, r["hello"])
            row("ndcost", "%s: transmit airtime" % name, round(r["airtime"], 3), "s")
        check(res["yes"]["data"] == 0, "filter on: no DATA frame on air in %d s" % secs)
        check(res["no"]["data"] > 0, "filter off: the kernel put %d ND/MLD frames on air" %
              res["no"]["data"])
        row("ndcost", "airtime of IPv6 control traffic, filter off",
            round(res["no"]["airtime"] - res["yes"]["airtime"], 3), "s",
            "difference of the two runs")

    def run(self, names):
        for name in names:
            self.scen = name
            print("=== scenario %s (profile %d)" % (name, self.a.profile), flush=True)
            try:
                getattr(self, "sc_" + name)()
            except Exception as e:  # keep the other scenarios
                check(False, "scenario %s: %s" % (name, e))
            finally:
                self.stop()
        self.scen = ""
        with open(os.path.join(self.dir, "summary.csv"), "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=["scenario", "metric", "value", "unit", "note"])
            w.writeheader()
            w.writerows(ROWS)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("-p", "--profile", type=int, default=1)
    ap.add_argument("scenarios", nargs="*", default=["peer", "hotspot", "late", "relay"])
    a = ap.parse_args()
    for s in a.scenarios:
        if s not in ("peer", "hotspot", "late", "relay", "ndcost"):
            ap.error("unknown scenario '%s'" % s)
    sim = Sim(a)
    signal.signal(signal.SIGTERM, lambda *_: (sim.stop(), sys.exit(1)))
    try:
        sim.run(a.scenarios)
    finally:
        sim.stop()
    print("%d checks failed" % len(FAILS) if FAILS else "all checks passed")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
