#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
The uplink of a hotspot, the NAT of a client and two instances of fartd
on one host, end to end with the real fartd, fart-uplink and nft:

    laptop -- usb0 [client] radio0 ~~ FART ~~ radio0 [hotspot] eth0 -- internet

Every box is a network namespace. The radio link is the virtual medium of
fart-channeld in real time, the "internet" is one host behind a veth
pair. The internet counts the IPv4 sources of what reaches it with an nft
table of its own, so a check sees which address a datagram had when it
left the hotspot.

Scenarios:

  routed    [uplink] ipv4 = routed: the client reaches the internet with
            its address from the pool, the internet reaches the client.
            IPv4 forwarding is on for radio0 and eth0 only, the global
            ip_forward stays 0, and the end of fartd puts it back.
  nat       [uplink] ipv4 = nat: the internet sees the address of the
            hotspot on eth0. One table inet fart_H with one rule, gone
            after the end of fartd.
  auto      [uplink] interface = auto takes the interface of the default
            route.
  lannat    [lan] ipv4 = nat on the client: the laptop behind it reaches
            the internet from the address that the client got from its
            hotspot.
  restart   fartd killed with SIGKILL leaves its table, fart-uplink stop
            removes it, and a new start or two more starts of fart-uplink
            never double the rule.
  dns       The client shows the DNS servers of [hotspot] dns from the
            ACCEPT (needs the DNS support of the MAC).
  two       Two instances with the same callsign on one host, as on a
            router with two radios: a backhaul peer (radio1) and a
            hotspot (radio0) whose uplink is the backhaul. A client of
            the hotspot reaches the far end of the backhaul. Both have the
            unique local address of the callsign, each its own "no route"
            route and its own subnet on its wired network, and the end of
            one leaves the other running.

Needs root (namespaces, TUN, nft): run it in the simulation container with
scripts/sim-uplink.sh.

    sim-uplink.py --build BUILD --out OUT [-p PROFILE] [SCENARIO...]
"""
import argparse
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
CALL = "N0CALL"                 # the same callsign for the two instances
INET = "198.51.100.1"           # documentation prefix (RFC 5737)
UPLINK = "198.51.100.2"
POOL_NET = "10.73.0.0/24"
SCENARIOS = ("routed", "nat", "auto", "lannat", "restart", "dns", "two")


def check(cond, what):
    print(("ok: " if cond else "FAIL: ") + what, flush=True)
    if not cond:
        FAILS.append(what)


def ula(callsign):
    """The /48 of a callsign, as fartd computes it (fart/net.h)."""
    h = hashlib.sha256(b"FART-ULA-1:" + callsign.upper().encode()).digest()
    return ipaddress.IPv6Network((int.from_bytes(b"\xfd" + h[:5] + bytes(10), "big"), 48))


class Sim:
    def __init__(self, a):
        self.a = a
        self.dir = os.path.abspath(a.out)
        os.makedirs(self.dir, exist_ok=True)
        self.procs = {}
        self.rate = 62500 if a.profile <= 6 else 250000
        self.scen = ""
        self.nss = set()
        self.socks = {}

    def path(self, *p):
        d = os.path.join(self.dir, self.scen)
        os.makedirs(d, exist_ok=True)
        return os.path.join(d, *p)

    def sh(self, cmd, check_rc=True, timeout=120, env=None):
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout, env=env)
        with open(self.path("commands.log"), "a") as f:
            f.write("$ %s\n%s%s" % (" ".join(cmd), r.stdout, r.stderr))
        if check_rc and r.returncode:
            raise RuntimeError("%s: %s" % (" ".join(cmd), r.stderr.strip() or r.stdout.strip()))
        return r

    def ns(self, name, *cmd, **kw):
        return self.sh(["ip", "netns", "exec", name] + list(cmd), **kw)

    def sysctl(self, ns, key):
        return self.ns(ns, "sysctl", "-n", key, check_rc=False).stdout.strip()

    # ---------------------------------------------------------------- set up

    def medium(self, name, a, b):
        sock = self.path("%s.sock" % name)
        for f in (sock, sock + ".ctl"):
            if os.path.exists(f):
                os.unlink(f)
        self.procs["medium-" + name] = subprocess.Popen(
            ["nice", "-n", "19", os.path.join(self.a.build, "tools/channeld/fart-channeld"),
             "-s", sock, "-r", str(self.rate), "-m", "realtime", "-n", "-70", "-i", "0",
             "-q", "-L", "%s <-> %s gain_db=40" % (a, b)],
            stderr=open(self.path("medium-%s.log" % name), "a"))
        for _ in range(100):
            if os.path.exists(sock):
                break
            time.sleep(0.05)
        self.socks[name] = sock

    def netns(self, *names):
        for x in names:
            subprocess.run(["ip", "netns", "del", x], capture_output=True)
            self.sh(["ip", "netns", "add", x])
            self.ns(x, "ip", "link", "set", "lo", "up")
            # a new namespace copies the IPv4 settings of the host, which
            # in a container forwards: start from a host that does not
            self.ns(x, "sysctl", "-qw", "net.ipv4.ip_forward=0",
                    "net.ipv4.conf.default.forwarding=0")
            self.nss.add(x)

    def veth(self, ns1, if1, addr1, ns2, if2, addr2):
        self.sh(["ip", "link", "add", if1, "netns", ns1, "type", "veth", "peer", "name", if2,
                 "netns", ns2])
        for ns, ifn, addr in ((ns1, if1, addr1), (ns2, if2, addr2)):
            if addr:
                self.ns(ns, "ip", "addr", "add", addr, "dev", ifn)
            self.ns(ns, "ip", "link", "set", ifn, "up")

    def internet(self, hotspot_ns="ulH", route_pool=True):
        """The internet host behind eth0 of the hotspot, with counters of
        the sources that reach it."""
        self.netns("ulI")
        self.veth(hotspot_ns, "eth0", UPLINK + "/24", "ulI", "eth0", INET + "/24")
        if route_pool:
            self.ns("ulI", "ip", "route", "add", POOL_NET, "via", UPLINK)
        rules = """table ip seen {
    chain input {
        type filter hook input priority filter; policy accept;
        ip saddr %s counter comment "pool"
        ip saddr %s counter comment "uplink"
        ip saddr 192.168.7.0/24 counter comment "laptop"
    }
}
""" % (POOL_NET, UPLINK)
        with open(self.path("seen.nft"), "w") as f:
            f.write(rules)
        self.ns("ulI", "nft", "-f", self.path("seen.nft"))

    def seen(self):
        """Packets from the pool, the uplink address of the hotspot and the
        laptop network that reached the internet host."""
        out = self.ns("ulI", "nft", "list", "table", "ip", "seen").stdout
        res = {}
        for m in re.finditer(r"packets (\d+) bytes \d+ comment \"(\w+)\"", out):
            res[m.group(2)] = int(m.group(1))
        return res

    def ctl_sock(self, name):
        return self.path("fartd-%s.ctl" % name)

    def ctl(self, name, *cmd):
        r = self.sh([os.path.join(self.a.build, "tools/fartctl/fartctl"), "-s",
                     self.ctl_sock(name), "--json"] + list(cmd), check_rc=False, timeout=10)
        try:
            return json.loads(r.stdout)
        except ValueError:
            return {}

    def station(self, ns, name, medium, role, net, extra="", tun="radio0", callsign=None):
        ini = self.path("fartd-%s.ini" % name)
        with open(ini, "w") as f:
            f.write("""[station]
name = %s
callsign = %s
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
tun_name = %s
netfilter_cmd = %s
%s
[auth]
sign = no
mode = off
[control]
socket = %s
[safety]
tx_enable = yes
%s
""" % (name, callsign or CALL, 100 + len(self.procs), role, self.socks[medium],
       self.a.profile, tun, os.path.join(self.a.src, "tools/uplink/fart-uplink"), net,
       self.ctl_sock(name), extra))
        self.start(ns, name)

    def start(self, ns, name):
        self.procs[name] = (ns, subprocess.Popen(
            ["ip", "netns", "exec", ns, "nice", "-n", "19",
             os.path.join(self.a.build, "src/daemon/fartd"), "-c",
             self.path("fartd-%s.ini" % name)],
            stderr=open(self.path("fartd-%s.log" % name), "a")))

    def stop_proc(self, key, sig=signal.SIGTERM):
        item = self.procs.pop(key, None)
        if not item:
            return
        p = item[1] if isinstance(item, tuple) else item
        if p.poll() is None:
            p.send_signal(sig)
            try:
                p.wait(timeout=15)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait()

    def stop(self):
        for k in list(self.procs):
            if not k.startswith("medium"):
                self.stop_proc(k)
        for k in list(self.procs):
            self.stop_proc(k)
        for x in self.nss:
            subprocess.run(["ip", "netns", "del", x], capture_output=True)
        self.nss = set()

    def wait(self, cond, timeout, step=0.5):
        end = time.time() + timeout
        while time.time() < end:
            if cond():
                return True
            time.sleep(step)
        return False

    def ping(self, src, dst, count=5, timeout_s=8):
        r = self.ns(src, "ping", "-c", str(count), "-i", "1", "-W", str(timeout_s), dst,
                    check_rc=False, timeout=count + timeout_s + 30)
        m = re.search(r"(\d+) received", r.stdout)
        return int(m.group(1)) if m else 0

    def nft_rules(self, ns, table):
        r = self.ns(ns, "nft", "list", "table", "inet", table, check_rc=False)
        return None if r.returncode else r.stdout.count("masquerade")

    def reject_metrics(self, ns, net):
        """Metrics of the routes of net on the loopback (the "no route"
        routes of fartd)."""
        out = self.ns(ns, "ip", "-6", "route", "show", "table", "all").stdout
        return re.findall(r"^(?:\S+ )?%s dev lo .*?metric (\d+)" % re.escape(str(net)),
                          out, re.M)

    def uplink(self, name):
        return self.ctl(name, "uplink").get("uplink", {})

    def hotspot(self, uplink, extra=""):
        self.station("ulH", "H", "m", "hotspot", "ipv4 = 10.73.0.1/24", """[hotspot]
network_name = SIM-UPLINK
open = yes
ipv4_pool = 10.73.0.10-10.73.0.50
beacon_interval_ms = 2000
%s
[uplink]
ipv6 = off
%s
""" % (extra, uplink))

    def client(self, extra=""):
        # its own callsign: with the one of the hotspot it reports an
        # address conflict and moves its node address
        self.station("ulC", "C", "m", "client", "ipv4 = none", """[client]
request = ipv4
route = default
%s""" % extra, callsign="N1CALL")

    def associated(self, name="C", timeout=45):
        ok = self.wait(lambda: self.ctl(name, "assoc").get("assoc", {}).get("state") ==
                       "associated" and self.ctl(name, "status").get("status", {})
                       .get("ipv4", "0.0.0.0/0") != "0.0.0.0/0", timeout)
        check(ok, "client %s is associated and has an IPv4 address" % name)
        return ok

    def basic(self, uplink, internet_route=True):
        self.netns("ulH", "ulC")
        self.medium("m", "H", "C")
        self.internet(route_pool=internet_route)
        self.hotspot(uplink)
        self.client()
        ok = self.wait(lambda: self.uplink("H").get("state") == "up", 20)
        check(ok, "hotspot: uplink up (%s)" % self.uplink("H"))
        return self.associated()

    # ----------------------------------------------------------- scenarios

    def sc_routed(self):
        self.basic("interface = eth0\nipv4 = routed")
        r = self.ns("ulC", "ip", "-4", "route", "show", "default").stdout
        check(re.search(r"^default via 10\.73\.0\.1 dev radio0 .*metric 2048\b", r, re.M)
              is not None, "client: the default route through the hotspot has the "
              "metric 2048 of [client] route_metric (%s)" % r.strip())
        u = self.uplink("H")
        check(u.get("interface") == "eth0" and u.get("ipv4") == "routed" and
              u.get("cmd_runs") == 0, "routed: no netfilter program (%s)" % u)
        check(self.ctl("H", "status").get("status", {}).get("uplink") == "up",
              "status.uplink = up")
        check(self.sysctl("ulH", "net.ipv4.ip_forward") == "0",
              "the global ip_forward stays 0")
        check(self.sysctl("ulH", "net.ipv4.conf.radio0.forwarding") == "1" and
              self.sysctl("ulH", "net.ipv4.conf.eth0.forwarding") == "1",
              "forwarding is on for radio0 and eth0")
        check(self.sysctl("ulH", "net.ipv4.conf.lo.forwarding") == "0",
              "forwarding stays off on the other interfaces")
        rx = self.ping("ulC", INET)
        check(rx >= 4, "client pings the internet: %d of 5 (per-interface forwarding, "
              "ip_forward 0)" % rx)
        s = self.seen()
        check(s.get("pool", 0) >= 4 and s.get("uplink", 0) == 0,
              "the internet sees the pool address of the client (%s)" % s)
        cl = self.ctl("C", "status").get("status", {}).get("ipv4", "").split("/")[0]
        rx = self.ping("ulI", cl)
        check(rx >= 4, "the internet pings the client at %s: %d of 5 (no filter)" % (cl, rx))
        self.stop_proc("H")
        check(self.sysctl("ulH", "net.ipv4.conf.eth0.forwarding") == "0",
              "the end of fartd puts eth0 forwarding back to 0")

    def sc_nat(self):
        self.basic("interface = eth0\nipv4 = nat", internet_route=False)
        check(self.nft_rules("ulH", "fart_H") == 1, "one table inet fart_H with one rule")
        check(self.sysctl("ulH", "net.ipv4.ip_forward") == "0",
              "the global ip_forward stays 0")
        rx = self.ping("ulC", INET)
        check(rx >= 4, "client pings the internet through the NAT: %d of 5" % rx)
        s = self.seen()
        check(s.get("uplink", 0) >= 4 and s.get("pool", 0) == 0,
              "the internet sees the address of the hotspot on eth0 (%s)" % s)
        u = self.uplink("H")
        check(u.get("cmd_runs") == 1 and u.get("cmd_status") == 0,
              "fart-uplink start ran once with status 0 (%s)" % u)
        self.stop_proc("H")
        check(self.nft_rules("ulH", "fart_H") is None, "the end of fartd removes the table")

    def sc_auto(self):
        self.netns("ulH", "ulC")
        self.medium("m", "H", "C")
        self.internet()
        self.ns("ulH", "ip", "route", "add", "default", "via", INET)
        self.hotspot("interface = auto\nipv4 = routed")
        ok = self.wait(lambda: self.uplink("H").get("state") == "up", 20)
        check(ok and self.uplink("H").get("interface") == "eth0",
              "interface = auto takes eth0 of the default route (%s)" % self.uplink("H"))

    def sc_lannat(self):
        self.netns("ulH", "ulC", "ulL")
        self.medium("m", "H", "C")
        self.internet()
        self.veth("ulC", "usb0", "192.168.7.1/24", "ulL", "eth0", "192.168.7.2/24")
        self.ns("ulL", "ip", "route", "add", "default", "via", "192.168.7.1")
        self.hotspot("interface = eth0\nipv4 = routed")
        self.client("[lan]\ninterface = usb0\nipv4 = nat\n")
        if not self.associated():
            return
        ok = self.wait(lambda: self.uplink("C").get("state") == "up", 15)
        u = self.uplink("C")
        check(ok and u.get("interface") == "radio0" and u.get("inner") == "usb0" and
              u.get("ipv4") == "nat", "client: NAT up from usb0 to radio0 (%s)" % u)
        check(self.nft_rules("ulC", "fart_C") == 1, "client: table inet fart_C, one rule")
        rx = self.ping("ulL", INET)
        check(rx >= 4, "the laptop behind the client pings the internet: %d of 5" % rx)
        s = self.seen()
        check(s.get("pool", 0) >= 4 and s.get("laptop", 0) == 0,
              "the internet sees the pool address of the client, not the laptop (%s)" % s)

    def sc_restart(self):
        self.basic("interface = eth0\nipv4 = nat", internet_route=False)
        self.stop_proc("H", signal.SIGKILL)
        check(self.nft_rules("ulH", "fart_H") == 1, "SIGKILL leaves the table")
        env = dict(os.environ, FART_NAME="H")
        script = os.path.join(self.a.src, "tools/uplink/fart-uplink")
        r = self.sh(["ip", "netns", "exec", "ulH", script, "stop"], check_rc=False, env=env)
        check(r.returncode == 0 and self.nft_rules("ulH", "fart_H") is None,
              "fart-uplink stop (ExecStopPost of the unit) removes it")
        r = self.sh(["ip", "netns", "exec", "ulH", script, "stop"], check_rc=False, env=env)
        check(r.returncode == 0, "a second stop without a table is no error")
        self.start("ulH", "H")
        ok = self.wait(lambda: self.uplink("H").get("state") == "up", 20)
        check(ok and self.nft_rules("ulH", "fart_H") == 1, "a new start: one rule")
        env.update(FART_ROLE="hotspot", FART_IN_IF="radio0", FART_OUT_IF="eth0",
                   FART_IPV4="nat", FART_NET4="10.73.0.0/24")
        for _ in range(2):
            self.sh(["ip", "netns", "exec", "ulH", script, "start"], env=env)
        check(self.nft_rules("ulH", "fart_H") == 1, "two more starts: still one rule")
        ok = self.wait(lambda: self.ping("ulC", INET, count=1, timeout_s=3) == 1, 60, 0)
        rx = self.ping("ulC", INET)
        check(ok and rx >= 4, "the client reaches the internet after the restart: %d of 5"
              % rx)
        self.stop_proc("H")
        check(self.nft_rules("ulH", "fart_H") is None, "SIGTERM removes the table")

    def sc_dns(self):
        self.netns("ulH", "ulC")
        self.medium("m", "H", "C")
        self.internet()
        self.hotspot("interface = eth0\nipv4 = routed", extra="dns = 198.51.100.53")
        if self.ctl("H", "status") == {}:
            check(False, "dns: the hotspot does not start ([hotspot] dns missing?)")
            return
        if not self.associated():
            return
        a = self.ctl("C", "assoc").get("assoc", {})
        check(a.get("dns") == "198.51.100.53", "the client shows the DNS server of the "
              "hotspot (%s)" % a.get("dns"))

    def sc_two(self):
        u48 = ula(CALL)
        self.netns("ulR", "ulF", "ulC")
        self.medium("bh", "bh", "far")
        self.medium("m", "ap", "C")
        # IPv6 forwarding of the host is set by the router (sysctl.d), so the
        # end of one instance cannot switch it off for the other
        self.ns("ulR", "sysctl", "-qw", "net.ipv6.conf.all.forwarding=1")
        for lan in ("lan0", "lan1"):
            self.ns("ulR", "ip", "link", "add", lan, "type", "dummy")
            self.ns("ulR", "ip", "link", "set", lan, "up")
        self.station("ulR", "bh", "bh", "peer", "ipv4 = 10.200.0.1/30", tun="radio1",
                     extra="[lan]\ninterface = lan1\n")
        self.station("ulR", "ap", "m", "hotspot", "ipv4 = 10.73.1.1/24", tun="radio0",
                     extra="""[hotspot]
network_name = SIM-AP
open = yes
ipv4_pool = 10.73.1.10-10.73.1.50
beacon_interval_ms = 2000
[lan]
interface = lan0
ula_subnet = 2
[uplink]
interface = radio1
ipv4 = routed
ipv6 = off
""")
        self.station("ulF", "far", "bh", "peer", "ipv4 = 10.200.0.2/30", callsign="N1CALL")
        self.station("ulC", "C", "m", "client", "ipv4 = none",
                     "[client]\nrequest = ipv4\nroute = default\n", callsign="N2CALL")
        self.wait(lambda: all(self.ctl(n, "status") for n in ("bh", "ap")), 10)
        st = {n: self.ctl(n, "status").get("status", {}) for n in ("bh", "ap")}
        check(st["bh"].get("callsign") == st["ap"].get("callsign") == CALL and
              st["bh"].get("address") == st["ap"].get("address"),
              "both instances run with %s and the node address %s of the callsign" %
              (CALL, st["bh"].get("address")))
        self_addr = str(u48[1])
        ok = self.wait(lambda: all(self_addr in self.ns("ulR", "ip", "-6", "addr", "show",
                                                        "dev", d).stdout
                                   for d in ("radio0", "radio1")), 15)
        check(ok, "both radios have the address %s of the callsign" % self_addr)
        metrics = self.reject_metrics("ulR", u48)
        check(len(set(metrics)) == 2, "two 'no route' routes of %s with their own metrics "
              "(%s)" % (u48, metrics))
        lan = {d: list(u48.subnets(new_prefix=64))[n] for d, n in (("lan1", 1), ("lan0", 2))}
        ok = self.wait(lambda: all(str(lan[d][1]) in self.ns(
            "ulR", "ip", "-6", "addr", "show", "dev", d).stdout for d in lan), 15)
        check(ok, "the wired networks have their own subnets %s (bh) and %s (ap)" %
              (lan["lan1"], lan["lan0"]))
        # the far end routes the hotspot network to the backhaul instance
        ok = self.wait(lambda: any(str(r.get("ipv4", "")).startswith("10.200.0.1/") for r in self.ctl(
            "far", "neighbours").get("neighbours", [])), 30)
        check(ok, "the far end hears the backhaul instance")
        self.sh([os.path.join(self.a.build, "tools/fartctl/fartctl"), "-s",
                 self.ctl_sock("far"), "route", "add", "10.73.1.0/24",
                 st["bh"].get("address", "0")], check_rc=False)
        ok = self.wait(lambda: self.uplink("ap").get("state") == "up", 20)
        check(ok, "hotspot: uplink radio1 up (%s)" % self.uplink("ap"))
        if not self.associated():
            return
        rx = self.ping("ulC", "10.200.0.2", timeout_s=10)
        check(rx >= 4, "the client of the hotspot pings the far end of the backhaul: %d of 5"
              % rx)
        self.stop_proc("ap")
        check(len(self.reject_metrics("ulR", u48)) == 1,
              "after the end of the hotspot the backhaul keeps its 'no route' route")
        check(self_addr in self.ns("ulR", "ip", "-6", "addr", "show", "dev",
                                   "radio1").stdout,
              "and its address of the callsign")
        check(self.sysctl("ulR", "net.ipv4.conf.radio1.forwarding") == "0",
              "the hotspot put the forwarding of radio1 back")
        check(self.sysctl("ulR", "net.ipv6.conf.all.forwarding") == "1",
              "IPv6 forwarding of the host stays on")
        rx = self.ping("ulR", "10.200.0.2")
        check(rx >= 4, "the backhaul still reaches the far end: %d of 5" % rx)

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


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--src", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("-p", "--profile", type=int, default=1)
    ap.add_argument("scenarios", nargs="*",
                    default=[s for s in SCENARIOS if s != "dns"])
    a = ap.parse_args()
    for s in a.scenarios:
        if s not in SCENARIOS:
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
