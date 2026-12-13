#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
Link mode end to end on the PC: two stations and two laptops in network
namespaces. Station N runs the real fartd (radio0 = 10.73.0.N on the
virtual medium, fart-channeld in real time) and fart-link (networkd = no);
its laptop is a namespace behind a veth pair whose station end is called
usb0, as the USB gadget of the LinHT. Both stations have the management
address 10.17.17.17 and both laptops the stock lease 10.17.17.1, with the
route to 10.73.0.0/16 through 10.17.17.17 that the permanent networkd
drop-in gives (IPv6: the unit fd73:0:0:N::1, the laptop fd73:0:0:N::100,
route fd73::/48). On FART laptop N is 10.73.N.100 (1:1 NAT).

Checks: the routes appear when the stations hear each other, laptop A
pings laptop B at 10.73.2.100 (IPv4 and IPv6, also 1400 bytes), laptop B
sees laptop A as 10.73.1.100, a game-like UDP flow
(small datagrams both ways), iperf3 UDP, the firewall and the unreachable
rest of the link network, the routes go when a station is gone and come
back, and fart-link undoes everything at its end.

Needs root (namespaces, TUN, iptables): run it in the simulation container
with platform/linht/link/link-sim-docker.sh.

With --auto the addresses are automatic: both stations have address = auto and
[net] ipv4 = auto, and their callsigns N0EYSZ and N3CALL give the same
node address 0x775E. One of them moves by itself. Station H.L has radio0
10.73.H.L/16 and its laptop is 10.74.H.L. The run checks the laptops
across that, then "fartctl address new" on one station (its laptop gets
a new address and fart-link follows) and a restart of that station (it
keeps the new address). No IPv6 on the USB link in this run.

    link_sim.py --build BUILD --src SRC --out OUT [-p PROFILE] [--quick] [--auto]
"""
import argparse
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time

FAILS = []
NB_TIMEOUT_S = 12      # neighbour timeout of the simulated stations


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
        self.fw = shutil.which("iptables") is not None and shutil.which("ip6tables")

    def path(self, *p):
        return os.path.join(self.dir, *p)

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

    def medium(self):
        sock = self.path("m.sock")
        for f in (sock, sock + ".ctl"):
            if os.path.exists(f):
                os.unlink(f)
        self.procs["medium"] = subprocess.Popen(
            ["nice", "-n", "19", os.path.join(self.a.build, "tools/channeld/fart-channeld"),
             "-s", sock, "-r", str(self.rate), "-m", "realtime", "-n", "-70", "-i", "0", "-q",
             "-L", "A <-> B gain_db=40"],
            stderr=open(self.path("medium.log"), "a"))
        for _ in range(100):
            if os.path.exists(sock):
                break
            time.sleep(0.05)
        self.sock = sock

    def ctl_sock(self, n):
        return self.path("st%d" % n, "fartd.ctl")

    def station(self, n):
        name = "AB"[n - 1]
        d = self.path("st%d" % n)
        os.makedirs(d, exist_ok=True)
        # no node address of an earlier run
        if os.path.exists(os.path.join(d, "address")):
            os.unlink(os.path.join(d, "address"))
        auto = self.a.auto
        with open(os.path.join(d, "fartd.ini"), "w") as f:
            f.write("""[station]
name = %s
callsign = %s
address = %s
address_file = %s
log_level = info
[radio]
backend = virtual
medium = %s
[phy]
profile = %d
[mac]
cw_min = 7
neighbour_timeout_ms = %d
[net]
tun = yes
tun_name = radio0
ipv4 = %s
[control]
socket = %s
[safety]
tx_enable = yes
""" % (name, ("N0EYSZ", "N3CALL")[n - 1] if auto else "N5CALL-" + name,
       "auto" if auto else "0x%04x" % n, os.path.join(d, "address"), self.sock,
       self.a.profile, NB_TIMEOUT_S * 1000, "auto" if auto else "10.73.0.%d/24" % n,
       self.ctl_sock(n)))
        with open(os.path.join(self.a.src, "platform/linht/configs/link.conf")) as f:
            conf = f.read()
        conf += """
# simulation
station = %s
fartd_ini = %s
ipv6_net = %s
networkd = no
firewall = %s
poll_s = 1
fartctl = %s
socket = %s
status = %s
""" % ("auto" if auto else "%d" % n, os.path.join(d, "fartd.ini"),
       "off" if auto else "fd73::/48",
       "yes" if self.fw else "no", os.path.join(self.a.build, "tools/fartctl/fartctl"),
       self.ctl_sock(n), os.path.join(d, "status.json"))
        with open(os.path.join(d, "link.conf"), "w") as f:
            f.write(conf)
        st, lp = "lkS%d" % n, "lkL%d" % n
        for x in (st, lp):
            subprocess.run(["ip", "netns", "del", x], capture_output=True)
            self.sh(["ip", "netns", "add", x])
            self.ns(x, "ip", "link", "set", "lo", "up")
        # the USB link: usb0 on the station, eth0 on the laptop
        self.sh(["ip", "link", "add", "usb0", "netns", st, "type", "veth",
                 "peer", "name", "eth0", "netns", lp])
        self.ns(st, "ip", "link", "set", "usb0", "up")
        # the management address; the IPv6 address of the permanent drop-in
        self.ns(st, "ip", "addr", "add", "10.17.17.17/24", "dev", "usb0")
        if not auto:
            self.ns(st, "ip", "-6", "addr", "add", "fd73:0:0:%x::1/64" % n, "dev", "usb0",
                    "nodad")
        self.ns(lp, "ip", "link", "set", "eth0", "up")
        self.ns(lp, "ip", "addr", "add", "10.17.17.1/24", "dev", "eth0")  # the stock lease
        if not auto:
            self.ns(lp, "ip", "-6", "addr", "add", "fd73:0:0:%x::100/64" % n, "dev", "eth0",
                    "nodad")
        self.start_fartd(n)

    def start_fartd(self, n):
        self.procs["fartd%d" % n] = subprocess.Popen(
            ["ip", "netns", "exec", "lkS%d" % n, "nice", "-n", "19",
             os.path.join(self.a.build, "src/daemon/fartd"),
             "-c", self.path("st%d" % n, "fartd.ini")],
            stderr=open(self.path("st%d" % n, "fartd.log"), "a"))

    def start_link(self, n):
        self.procs["link%d" % n] = subprocess.Popen(
            ["ip", "netns", "exec", "lkS%d" % n, "python3", "-u",
             os.path.join(self.a.src, "platform/linht/link/fart-link.py"), "run",
             "-c", self.path("st%d" % n, "link.conf")],
            stdout=open(self.path("st%d" % n, "link.log"), "a"), stderr=subprocess.STDOUT)

    def laptop_routes(self, n):
        lp = "lkL%d" % n
        self.ns(lp, "ip", "route", "add", "10.73.0.0/16", "via", "10.17.17.17")
        if self.a.auto:
            self.ns(lp, "ip", "route", "add", "10.74.0.0/16", "via", "10.17.17.17")
        else:
            self.ns(lp, "ip", "-6", "route", "add", "fd73::/48", "via", "fd73:0:0:%x::1" % n)

    def status(self, n):
        try:
            with open(self.path("st%d" % n, "status.json")) as f:
                return json.load(f)
        except (OSError, ValueError):
            return {}

    def wait(self, cond, timeout, step=0.5):
        end = time.time() + timeout
        while time.time() < end:
            if cond():
                return True
            time.sleep(step)
        return False

    def stop(self):
        for k, p in self.procs.items():
            if p.poll() is None:
                p.send_signal(signal.SIGTERM)
        for p in self.procs.values():
            try:
                p.wait(timeout=10)
            except subprocess.TimeoutExpired:
                p.kill()
        for x in ("lkS1", "lkS2", "lkL1", "lkL2"):
            subprocess.run(["ip", "netns", "del", x], capture_output=True)

    # ----------------------------------------------------------------- tests

    def ping(self, src, dst, count, size=56, interval=1.0, v6=False, timeout_s=10):
        r = self.ns(src, "ping", "-6" if v6 else "-4", "-c", str(count), "-s", str(size),
                    "-i", str(interval), "-W", str(timeout_s), dst, check_rc=False,
                    timeout=count * interval + timeout_s + 30)
        m = re.search(r"(\d+) received", r.stdout)
        rx = int(m.group(1)) if m else 0
        m = re.search(r"= ([\d.]+)/([\d.]+)/([\d.]+)", r.stdout)
        rtt = tuple(float(x) for x in m.groups()) if m else None
        return rx, rtt, r.stdout

    def peer_source(self, dst="10.73.2.100"):
        """The source address of a datagram from laptop A as laptop B
        sees it."""
        server = subprocess.Popen(
            ["ip", "netns", "exec", "lkL2", "python3", "-c", """
import socket
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind(("0.0.0.0", 27961))
s.settimeout(20)
d, a = s.recvfrom(2048)
print(a[0], flush=True)
"""], stdout=subprocess.PIPE, text=True)
        time.sleep(0.5)
        for _ in range(5):
            self.ns("lkL1", "python3", "-c", """
import socket
import sys
socket.socket(socket.AF_INET, socket.SOCK_DGRAM).sendto(b"who", (sys.argv[1], 27961))
""", dst, check_rc=False)
            try:
                return server.communicate(timeout=3)[0].strip()
            except subprocess.TimeoutExpired:
                pass
        server.kill()
        return server.communicate()[0].strip() or None

    def udp_game(self, secs, rate_hz=20, size=40):
        """Laptop A sends size-byte datagrams at rate_hz to laptop B, which
        answers each one (a client and its game server). Returns sent,
        answered, RTT median and max in ms."""
        server = subprocess.Popen(
            ["ip", "netns", "exec", "lkL2", "python3", "-c", """
import socket
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind(("0.0.0.0", 27960))
while True:
    d, a = s.recvfrom(2048)
    s.sendto(d, a)
"""])
        time.sleep(0.5)
        client = subprocess.run(
            ["ip", "netns", "exec", "lkL1", "python3", "-c", """
import socket, struct, sys, time
secs, rate, size = float(sys.argv[1]), float(sys.argv[2]), int(sys.argv[3])
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.setblocking(False)
sent, rtts = 0, []
t0 = time.time(); nxt = t0
while time.time() < t0 + secs + 3:
    now = time.time()
    if now >= nxt and now < t0 + secs:
        s.sendto(struct.pack("!Id", sent, now).ljust(size, b"x"), ("10.73.2.100", 27960))
        sent += 1; nxt += 1.0 / rate
    try:
        d = s.recv(2048)
        rtts.append(time.time() - struct.unpack("!Id", d[:12])[1])
    except BlockingIOError:
        time.sleep(0.002)
rtts.sort()
print(sent, len(rtts), 1e3 * rtts[len(rtts) // 2] if rtts else -1, 1e3 * rtts[-1] if rtts else -1)
""", str(secs), str(rate_hz), str(size)], capture_output=True, text=True, timeout=secs + 30)
        server.kill()
        server.wait()
        f = client.stdout.split()
        return int(f[0]), int(f[1]), float(f[2]), float(f[3])

    # ------------------------------------------------- automatic addresses

    def fartctl(self, n, *args):
        return self.sh([os.path.join(self.a.build, "tools/fartctl/fartctl"), "-s",
                        self.ctl_sock(n), "--raw"] + list(args), check_rc=False).stdout

    def node(self, n):
        """The node address of station n, or None."""
        m = re.search(r"^(?:status\.)?address=(0x[0-9a-f]+)$", self.fartctl(n, "status"),
                      re.M)
        return int(m.group(1), 16) if m else None

    @staticmethod
    def hl(node):
        return "%d.%d" % (node >> 8, node & 255)

    def run_auto(self):
        a = self.a
        dup = 0x775E
        self.medium()
        self.station(1)
        self.station(2)
        self.laptop_routes(1)
        self.laptop_routes(2)
        t0 = time.time()
        self.start_link(1)
        self.start_link(2)

        def two_addresses():
            n1, n2 = self.node(1), self.node(2)
            return n1 and n2 and n1 != n2
        ok = self.wait(two_addresses, 30)
        n = {1: self.node(1), 2: self.node(2)}
        check(ok, "N0EYSZ and N3CALL (both 0x%04X by their callsign) have two addresses "
              "after %.1f s: 0x%04X and 0x%04X" % (dup, time.time() - t0, n[1] or 0, n[2] or 0))
        check((n[1] == dup) != (n[2] == dup), "one of them kept 0x%04X" % dup)
        mover = 1 if n[1] != dup else 2
        check("address_moved=1" in self.fartctl(mover, "status") and
              "address_moved=0" in self.fartctl(3 - mover, "status"),
              "station %d moved once, station %d never" % (mover, 3 - mover))
        with open(self.path("st%d" % mover, "address")) as f:
            check("address=0x%04x" % n[mover] in f.read(),
                  "station %d stored its new address" % mover)

        def routes_up(nodes):
            def f():
                for k in (1, 2):
                    st = self.status(k)
                    want = ["10.74.%s/32" % self.hl(nodes[3 - k])]
                    if st.get("station") != nodes[k] or \
                            [r["prefix"] for r in st.get("routes", [])] != want:
                        return False
                return True
            return f
        ok = self.wait(routes_up(n), 40)
        check(ok, "fart-link follows the addresses of fartd, and each station has the "
              "route to the laptop of the other (%.1f s)" % (time.time() - t0))
        lap = {k: "10.74." + self.hl(n[k]) for k in (1, 2)}
        s1 = self.status(1)
        check(s1.get("laptop") == lap[1] and s1.get("radio") == "10.73.%s/16" % self.hl(n[1]),
              "station 1: radio0 %s, laptop %s" % (s1.get("radio"), s1.get("laptop")))
        r = self.ns("lkS1", "ip", "-4", "-o", "addr", "show", "dev", "radio0").stdout
        check("10.73.%s/16" % self.hl(n[1]) in r, "radio0 of station 1 has 10.73.%s/16" %
              self.hl(n[1]))
        r = self.ns("lkS1", "ip", "route", "show", lap[2]).stdout
        check("dev radio0" in r, "kernel route %s on radio0" % lap[2])
        if self.fw:
            r = self.ns("lkS1", "iptables", "-t", "nat", "-S", "FART-LINK-PRE",
                        check_rc=False).stdout
            check("--to-destination 10.17.17.1" in r and lap[1] + "/32" in r,
                  "DNAT of %s to the laptop 10.17.17.1" % lap[1])

        cnt = 10 if a.quick else 20
        rx, rtt, _ = self.ping("lkL1", lap[2], cnt)
        check(rx >= cnt - 1, "laptop A pings laptop B at %s: %d of %d, RTT %s ms" %
              (lap[2], rx, cnt, rtt))
        rx, rtt, _ = self.ping("lkL2", lap[1], 5)
        check(rx >= 4, "laptop B pings laptop A at %s: %d of 5, RTT %s ms" % (lap[1], rx, rtt))
        src = self.peer_source(lap[2])
        check(src == lap[1], "laptop B sees laptop A as %s: %s" % (lap[1], src))
        rx, _, _ = self.ping("lkL1", "10.73." + self.hl(n[2]), 3)
        check(rx >= 2, "laptop A pings the radio address of station 2: %d of 3" % rx)
        rx, rtt, _ = self.ping("lkL1", lap[2], 3, size=1400, interval=2)
        check(rx >= 2, "1400-byte ping: %d of 3, RTT %s ms" % (rx, rtt))
        rx, _, out = self.ping("lkL1", "10.74.5.100", 2, timeout_s=2)
        check(rx == 0 and ("Unreachable" in out or "unreachable" in out),
              "the laptop of a station that is not heard: unreachable at once")

        # The operator of station 2 takes a new random address (the SET
        # row of the field UI does this): its laptop moves with it.
        old = dict(n)
        t = time.time()
        out = self.fartctl(2, "address", "new")
        n[2] = self.node(2)
        check(n[2] and n[2] != old[2] and "address_mode=auto" in out,
              "fartctl address new on station 2: 0x%04X -> 0x%04X" % (old[2], n[2] or 0))
        ok = self.wait(routes_up(n), 30)
        check(ok, "fart-link follows on both stations after %.1f s" % (time.time() - t))
        lap[2] = "10.74." + self.hl(n[2])
        time.sleep(1)
        rx, rtt, _ = self.ping("lkL1", lap[2], 5)
        check(rx >= 4, "laptop A pings laptop B at its new address %s: %d of 5" % (lap[2], rx))
        rx, rtt, _ = self.ping("lkL2", lap[1], 5)
        check(rx >= 4, "laptop B (new address) pings laptop A: %d of 5" % rx)
        src = self.peer_source(lap[2])
        check(src == lap[1], "laptop B still sees laptop A as %s: %s" % (lap[1], src))
        rx, _, _ = self.ping("lkL1", "10.74." + self.hl(old[2]), 2, timeout_s=2)
        check(rx == 0, "the old address of laptop B does not answer")
        if self.fw:
            r = self.ns("lkS2", "iptables", "-t", "nat", "-S", check_rc=False).stdout
            check(lap[2] + "/32" in r and "10.74.%s/32" % self.hl(old[2]) not in r,
                  "station 2: the NAT has the new address only")

        # Station 2 starts again: it comes back with the address it had.
        self.procs["fartd2"].kill()
        self.procs["fartd2"].wait()
        t = time.time()
        ok = self.wait(lambda: not self.status(1).get("routes"), NB_TIMEOUT_S + 20)
        check(ok, "station 2 gone: route removed after %.0f s" % (time.time() - t))
        self.start_fartd(2)
        t = time.time()
        ok = self.wait(routes_up(n), 40)
        check(ok and self.node(2) == n[2], "station 2 back with 0x%04X: routes again after "
              "%.0f s" % (n[2], time.time() - t))
        check("address_source=stored" in self.fartctl(2, "status"),
              "station 2 took the address from its address_file")
        check(self.node(1) == old[1], "station 1 never moved")
        time.sleep(2)
        rx, rtt, _ = self.ping("lkL1", lap[2], 5)
        check(rx >= 4, "ping again after the return: %d of 5" % rx)

        p = self.procs["link1"]
        p.send_signal(signal.SIGTERM)
        p.wait(timeout=30)
        if self.fw:
            r = self.ns("lkS1", "iptables", "-t", "nat", "-S", check_rc=False).stdout
            check("FART-LINK" not in r, "fart-link stop: NAT chains gone")
        r = self.ns("lkS1", "ip", "route").stdout
        check("10.74." not in r and "unreachable" not in r, "fart-link stop: routes gone")
        check(self.status(1).get("state") == "off", "status file says off")

    def run(self):
        a = self.a
        if a.auto:
            return self.run_auto()
        self.medium()
        self.station(1)
        self.station(2)
        self.laptop_routes(1)
        self.laptop_routes(2)
        fwd0 = self.ns("lkS1", "cat", "/proc/sys/net/ipv4/ip_forward").stdout.strip()
        t0 = time.time()
        self.start_link(1)
        self.start_link(2)

        def routes_up():
            return all(len(self.status(n).get("routes", [])) == 2 for n in (1, 2))
        ok = self.wait(routes_up, 40)
        check(ok, "routes to the laptop subnet of the other station on both (%.1f s)" %
              (time.time() - t0))
        s1 = self.status(1)
        check(sorted(r["prefix"] for r in s1.get("routes", [])) ==
              ["10.73.2.0/24", "fd73:0:0:2::/64"], "station 1 routes 10.73.2.0/24 and "
              "fd73:0:0:2::/64 to 0x0002")
        r = self.ns("lkS1", "ip", "route", "show", "10.73.2.0/24")
        check("dev radio0" in r.stdout, "kernel route 10.73.2.0/24 on radio0")
        r = self.ns("lkS1", "ip", "-o", "addr", "show", "dev", "usb0")
        check("10.73." not in r.stdout and "10.17.17.17/24" in r.stdout,
              "usb0 keeps its management address and gets no address of the link network")
        r = self.ns("lkS1", "iptables", "-t", "nat", "-S", "FART-LINK-PRE", check_rc=False)
        check("--to-destination 10.17.17.1" in r.stdout and "10.73.1.100/32" in r.stdout,
              "DNAT of 10.73.1.100 to the laptop 10.17.17.1")
        check(self.ns("lkS1", "cat", "/proc/sys/net/ipv4/ip_forward").stdout.strip() == "1",
              "forwarding on")
        if not self.fw:
            print("note: no iptables in the image, firewall not tested")

        n = 10 if a.quick else 20
        rx, rtt, out = self.ping("lkL1", "10.73.2.100", n)
        check(rx >= n - 1, "laptop A pings laptop B: %d of %d, RTT %s ms" % (rx, n, rtt))
        rx, rtt, _ = self.ping("lkL2", "10.73.1.100", 5)
        check(rx >= 4, "laptop B pings laptop A: %d of 5, RTT %s ms" % (rx, rtt))
        src = self.peer_source()
        check(src == "10.73.1.100", "laptop B sees laptop A as 10.73.1.100: %s" % src)
        rx, rtt, _ = self.ping("lkL1", "fd73:0:0:2::100", 5, v6=True)
        check(rx >= 4, "IPv6: laptop A pings laptop B: %d of 5, RTT %s ms" % (rx, rtt))
        rx, rtt, _ = self.ping("lkL1", "10.73.0.2", 3)
        check(rx >= 2, "laptop A pings the radio address of station 2: %d of 3" % rx)
        rx, rtt, _ = self.ping("lkL1", "10.73.2.100", 5, size=1400, interval=2)
        check(rx >= 4, "1400-byte ping: %d of 5, RTT %s ms" % (rx, rtt))
        rx, rtt, out = self.ping("lkL1", "10.73.2.100", 3, size=1472, interval=2)
        check(rx >= 2, "1472-byte ping (1500-byte datagram, no fragments): %d of 3" % rx)

        # A game client sends a small datagram per tick and the server
        # answers it. The rate is what the profile can carry both ways
        # with one MPDU per access (profile 1: about 7 frames per second,
        # from the ping RTT of 140 ms per exchange).
        secs = 20 if a.quick else 60
        hz = a.game_hz or (3 if a.profile == 1 else 8 if a.profile <= 6 else 30)
        sent, ans, med, mx = self.udp_game(secs, rate_hz=hz)
        check(ans >= 0.95 * sent, "game-like UDP, 40 B at %g Hz both ways for %d s: %d of %d "
              "answered, RTT median %.0f ms, max %.0f ms" % (hz, secs, ans, sent, med, mx))
        srv = subprocess.Popen(["ip", "netns", "exec", "lkL2", "iperf3", "-s", "-1"],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(1)
        bps = 8000 if a.profile <= 1 else 40000
        r = self.ns("lkL1", "iperf3", "-c", "10.73.2.100", "-u", "-b", str(bps), "-l", "200",
                    "-t", "15", "-J", check_rc=False, timeout=90)
        srv.wait(timeout=30)
        try:
            j = json.loads(r.stdout)["end"]["sum"]
            check(j["lost_percent"] < 5, "iperf3 UDP %d bit/s, 200 B: %.1f %% lost, "
                  "%.0f bit/s received" % (bps, j["lost_percent"], j["bits_per_second"] *
                                           (1 - j["lost_percent"] / 100)))
        except (ValueError, KeyError) as e:
            check(False, "iperf3 UDP: %s %s" % (e, r.stdout[-200:]))
        c = self.sh([os.path.join(a.build, "tools/fartctl/fartctl"), "-s", self.ctl_sock(1),
                     "--raw", "net"]).stdout
        hc = dict(l.split("=", 1) for l in c.splitlines() if l.startswith("net."))
        print("station 1: hc=%s hc_tx=%s hc_tx_plain=%s hc_tx_saved=%s drop_no_route=%s" %
              (hc.get("net.hc"), hc.get("net.hc_tx"), hc.get("net.hc_tx_plain"),
               hc.get("net.hc_tx_saved"), hc.get("net.drop_no_route")))

        # the rest of the link network is unreachable, other networks are
        # not forwarded
        rx, _, out = self.ping("lkL1", "10.73.5.100", 2, timeout_s=2)
        check(rx == 0 and ("Unreachable" in out or "unreachable" in out),
              "a station that is not heard: unreachable at once")
        if self.fw:
            self.ns("lkL1", "ip", "route", "add", "192.0.2.0/24", "via", "10.17.17.17")
            self.ns("lkS1", "ip", "route", "add", "192.0.2.0/24", "dev", "radio0")
            rx, _, _ = self.ping("lkL1", "192.0.2.1", 2, timeout_s=2)
            fw = self.ns("lkS1", "iptables", "-v", "-n", "-L", "FART-LINK").stdout
            drops = sum(int(l.split()[0]) for l in fw.splitlines()[2:]
                        if "DROP" in l and l.split()[0].isdigit())
            check(rx == 0 and drops >= 2, "firewall: no forwarding outside the link network "
                  "(%d dropped)" % drops)
            self.ns("lkS1", "ip", "route", "del", "192.0.2.0/24", "dev", "radio0")

        # station 2 goes away: the routes go; it comes back: they return
        self.procs["fartd2"].kill()
        self.procs["fartd2"].wait()
        t = time.time()
        ok = self.wait(lambda: not self.status(1).get("routes"), NB_TIMEOUT_S + 20)
        check(ok, "station 2 gone: routes removed after %.0f s" % (time.time() - t))
        r = self.ns("lkS1", "ip", "route", "show", "10.73.2.0/24")
        check("radio0" not in r.stdout, "kernel route gone")
        self.start_fartd(2)
        t = time.time()
        ok = self.wait(lambda: len(self.status(1).get("routes", [])) == 2 and
                       len(self.status(2).get("routes", [])) == 2, 40)
        check(ok, "station 2 back: routes again after %.0f s" % (time.time() - t))
        time.sleep(2)
        rx, rtt, _ = self.ping("lkL1", "10.73.2.100", 5)
        check(rx >= 4, "ping again after the return: %d of 5" % rx)

        # the end of fart-link undoes it all
        p = self.procs["link1"]
        p.send_signal(signal.SIGTERM)
        p.wait(timeout=30)
        check(self.ns("lkS1", "cat", "/proc/sys/net/ipv4/ip_forward").stdout.strip() == fwd0,
              "fart-link stop: forwarding back to %s" % fwd0)
        r = self.ns("lkS1", "ip", "-o", "addr", "show", "dev", "usb0").stdout
        check("10.17.17.17" in r, "fart-link stop: management address kept")
        if self.fw:
            r = self.ns("lkS1", "iptables", "-t", "nat", "-S", check_rc=False).stdout
            check("FART-LINK" not in r, "fart-link stop: NAT chains gone")
        rx, _, out = self.ping("lkL1", "10.73.2.100", 2, timeout_s=2)
        check(rx == 0, "fart-link stop: laptop A no longer reaches laptop B")
        r = self.ns("lkS1", "ip", "route").stdout
        check("10.73.2.0/24" not in r and "unreachable" not in r,
              "fart-link stop: routes gone")
        if self.fw:
            r = self.ns("lkS1", "iptables", "-S", check_rc=False).stdout
            check("FART-LINK" not in r, "fart-link stop: firewall chain gone")
        check(self.status(1).get("state") == "off", "status file says off")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--src", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("-p", "--profile", type=int, default=1)
    ap.add_argument("--quick", action="store_true")
    ap.add_argument("--auto", action="store_true",
                    help="automatic node addresses, two callsigns with one address")
    ap.add_argument("--game-hz", type=float, default=0,
                    help="datagrams per second of the game flow (default: by profile)")
    a = ap.parse_args()
    sim = Sim(a)
    try:
        sim.run()
    except Exception as e:  # report and clean up
        check(False, "exception: %s" % e)
    finally:
        sim.stop()
    print("link sim%s, profile %d: %s" % (" (automatic addresses)" if a.auto else "",
                                           a.profile, "ok" if not FAILS else
                                         "%d failed" % len(FAILS)))
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
