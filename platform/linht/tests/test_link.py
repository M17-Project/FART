#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Host tests of platform/linht/link/fart-link.py without root and without
fartd: addresses, the DHCP routes, the networkd drop-in, the firewall,
the route sync against a fake fartctl, and that the tear down undoes the
set up. The run with the real fartd in network namespaces is
platform/linht/link/link-sim-docker.sh."""
import importlib.util
import json
import os
import sys
import subprocess
import tempfile
import types

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location(
    "fl", os.path.join(HERE, "..", "link", "fart-link.py"))
fl = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fl)
fails = 0


def check(c, what):
    global fails
    if not c:
        fails += 1
        print("FAIL:", what)


tmp = tempfile.mkdtemp()
ini = os.path.join(tmp, "fartd.ini")
with open(ini, "w") as f:
    f.write("[station]\naddress = 0x0002\n[net]\ntun = yes\n"
            "ipv4 = 10.73.0.2/24   # radio\n")
conf_path = os.path.join(tmp, "link.conf")
with open(os.path.join(HERE, "..", "configs", "link.conf")) as f:
    text = f.read()
with open(conf_path, "w") as f:
    f.write(text.replace("fartd_ini = /etc/fart/fartd.ini", "fartd_ini = " + ini))

c = fl.read_conf(conf_path)
check(c["charge"] == "no" and c["networkd"] == "yes" and c["firewall"] == "yes" and
      c["laptop"] == "auto", "installed link.conf: charge = no, networkd and the firewall on")
check(c["ipv6_net"] == "off" and not fl.Plan(c, mgmt=["10.17.17.17/24"]).v6 and
      "IPv6" not in fl.Plan(c, mgmt=["10.17.17.17/24"]).usb_dropin(),
      "installed link.conf: no IPv6 plan of the link mode (fartd [lan] does it)")
# the older IPv6 plan of the link mode, for the checks below
c["ipv6_net"] = "fd73::/48"
p = fl.Plan(c, mgmt=["10.73.2.1/24", "10.17.17.17/24"])
check(p.n == 2, "station from [net] ipv4 of fartd.ini")
check(p.laptop_ip == "10.73.2.100", "FART address of the laptop")
check(p.unit_ip == "10.17.17.17" and p.usb_net == "10.17.17.0/24",
      "management address, not an address of the link network")
check(p.default_laptop() == "10.17.17.1", "laptop without a lease: the stock pool")
check(str(p.laptop_net6()) == "fd73:0:0:2::/64" and p.usb_addr6 == "fd73:0:0:2::1/64",
      "IPv6 subnet of the station")
check(fl.Plan(dict(c, station="12")).laptop_net6().compressed == "fd73:0:0:c::/64",
      "IPv6 subnet id in hex")
try:
    fl.Plan(c, mgmt=["10.73.2.1/24"]).unit_ip
    check(False, "no management address must be an error")
except fl.LinkError:
    pass
for bad in ("0", "255"):
    try:
        fl.Plan(dict(c, station=bad))
        check(False, "station %s must be refused" % bad)
    except fl.LinkError:
        pass
try:
    with open(ini, "w") as f:
        f.write("[net]\nipv4 = 192.168.1.5/24\n")
    fl.Plan(c)
    check(False, "a radio address outside 10.73.0.0/24 must be refused")
except fl.LinkError:
    pass
with open(ini, "w") as f:
    f.write("[net]\nipv4 = 10.73.0.2/24\n")
try:
    with open(os.path.join(tmp, "bad.conf"), "w") as f:
        f.write("chrage = no\n")
    fl.read_conf(os.path.join(tmp, "bad.conf"))
    check(False, "an unknown key must be refused")
except fl.LinkError:
    pass

# Classless static routes (RFC 3442): width, significant octets, router.
b = fl.rfc3442([("10.73.0.0/16", "10.17.18.17"), ("10.17.17.17/32", "10.73.2.1"),
                ("0.0.0.0/0", "10.73.2.1")])
check(b == bytes([16, 10, 73, 10, 17, 18, 17, 32, 10, 17, 17, 17, 10, 73, 2, 1,
                  0, 10, 73, 2, 1]), "RFC 3442 encoding")
check(p.dhcp_routes() == [("10.73.0.0/16", "10.17.17.17")],
      "the lease gets the link network through the unit, nothing else")
d = p.usb_dropin()
check("[DHCPServer]" in d and "EmitRouter=no" in d and "Pool" not in d and
      "ServerAddress" not in d and "Address=10." not in d,
      "drop-in: no new IPv4 address, pool or router")
check("SendOption=121:string:\\x10\\x0a\\x49\\x0a\\x11\\x11\\x11\n" in d,
      "option 121: 10.73.0.0/16 via 10.17.17.17")
check("SendOption=249:string:\\x10\\x0a\\x49\\x0a\\x11\\x11\\x11\n" in d,
      "option 249 for Windows")
check("Address=fd73:0:0:2::1/64" in d and "RouterLifetimeSec=0" in d and
      "Prefix=fd73:0:0:2::/64" in d and "Route=fd73::/48" in d,
      "router advertisement: prefix and route, no default")
p18 = fl.Plan(dict(c, station="1"), mgmt=["10.17.18.17/24"])
check("SendOption=121:string:\\x10\\x0a\\x49\\x0a\\x11\\x12\\x11\n" in p18.usb_dropin(),
      "Rev C with 10.17.18.17: the route through 10.17.18.17")
d6 = fl.Plan(dict(c, ipv6_net="off"), mgmt=["10.17.17.17/24"]).usb_dropin()
check("IPv6" not in d6 and "[Network]" not in d6 and "SendOption=121" in d6,
      "ipv6 off: the route only")

nr = p.nat_rules("10.17.17.1")
check(nr["FART-LINK-PRE"] == [["-i", "radio0", "-d", "10.73.2.100/32", "-j", "DNAT",
                               "--to-destination", "10.17.17.1"]], "DNAT from radio0")
check(nr["FART-LINK-OUT"][0][-1] == "10.17.17.1", "DNAT of the own traffic of the unit")
check(nr["FART-LINK-POST"] == [["-o", "radio0", "-s", "10.17.17.17/32", "-j", "RETURN"],
                                ["-o", "radio0", "-s", "10.17.17.0/24", "-j", "SNAT",
                                 "--to-source", "10.73.2.100"]],
      "SNAT of the USB subnet, not of the unit")
r4 = p.fw_rules()
check(r4[0] == ["-i", "usb0", "-o", "radio0", "-s", "10.17.17.0/24", "-d", "10.73.0.0/16",
                "-j", "ACCEPT"], "firewall: the laptop to the radio")
check(r4[1][:7] == ["-i", "radio0", "-o", "usb0", "-s", "10.73.0.0/16", "-d"] and
      "ESTABLISHED,RELATED,DNAT" in r4[1] and r4[1][-1] == "ACCEPT",
      "firewall: radio to the laptop, only NAT and replies")
check(all(r[-1] == "DROP" for r in r4[2:]), "firewall: the rest of radio0 and usb0 dropped")
check(p.fw_rules(True)[0][5] == "fd73:0:0:2::/64", "IPv6 firewall")

# The .network file of usb0 and the drop-in path.
nroot = os.path.join(tmp, "nroot")
os.makedirs(os.path.join(nroot, "etc/systemd/network"))
os.makedirs(os.path.join(nroot, "usr/lib/systemd/network"))
with open(os.path.join(nroot, "etc/systemd/network/20-usb0.network"), "w") as f:
    f.write("[Match]\nName=usb0\n\n[Network]\nAddress=10.17.18.17/24\nDHCPServer=on\n"
            "[DHCPServer]\nEmitRouter=no\nPoolSize=1\n")
with open(os.path.join(nroot, "etc/systemd/network/10-eth.network"), "w") as f:
    f.write("[Match]\nName=eth*\n")
with open(os.path.join(nroot, "usr/lib/systemd/network/05-usb.network"), "w") as f:
    f.write("[Match]\nName=usb1\n")
nf, parsed = fl.find_network_file("usb0", nroot)
check(nf and nf.endswith("etc/systemd/network/20-usb0.network") and
      fl.network_addrs(parsed) == ["10.17.18.17/24"], "the .network file of usb0: %s" % nf)
check(fl.usb_dropin_path(nf, nroot) == os.path.join(
    nroot, "etc/systemd/network/20-usb0.network.d/60-fart-usb.conf"), "drop-in path")
# usb-setup into a tree, as the installer runs it
os.makedirs(os.path.join(nroot, "etc/fart"))
with open(os.path.join(nroot, "etc/fart/fartd.ini"), "w") as f:
    f.write("[net]\nipv4 = 10.73.0.1/24\n")
with open(os.path.join(nroot, "etc/fart/link.conf"), "w") as f:
    f.write(text)
dp = os.path.join(nroot, "etc/systemd/network/20-usb0.network.d/60-fart-usb.conf")
check(fl.main(["usb-setup", "--root", nroot, "--dry-run"]) == 0 and not os.path.exists(dp),
      "usb-setup --dry-run writes nothing")
check(fl.main(["usb-setup", "--root", nroot]) == 0 and os.path.exists(dp), "usb-setup writes")
with open(dp) as f:
    dt = f.read()
check("\\x10\\x0a\\x49\\x0a\\x11\\x12\\x11" in dt and "station 1." in dt and
      "IPv6" not in dt, "usb-setup: route via the address of the file, station 1, no IPv6")
with open(os.path.join(nroot, "etc/systemd/network/20-usb0.network")) as f:
    check("Address=10.17.18.17/24" in f.read(), "the .network file is not changed")
check(fl.main(["usb-setup", "--root", nroot, "--remove"]) == 0 and not os.path.exists(dp),
      "usb-setup --remove")

nbs = [{"addr": "0x0001", "ipv4": "10.73.0.1/24"},
       {"addr": "0x0003", "ipv4": "10.73.0.3/24"},
       {"addr": "0x0009", "ipv4": "-"},
       {"addr": "0x0004", "ipv4": "192.168.1.4/24"},
       {"addr": "0x0005", "ipv4": "10.73.0.2/24"}]     # our own number
w = p.wanted(nbs)
check(w == {"10.73.1.0/24": "0x0001", "fd73:0:0:1::/64": "0x0001",
            "10.73.3.0/24": "0x0003", "fd73:0:0:3::/64": "0x0003"},
      "routes for the heard stations only")
check(p.ours("10.73.5.0/24") and not p.ours("10.1.0.0/24") and
      not p.ours("10.73.0.0/16") and p.ours("fd73:0:0:9::/64") and
      not p.ours("2001:db8::/64"), "own routes")
check(p.status_line(w, ["10.73.2.100"]) == "LINK 2>1,3 PC", "status line")
check(p.status_line({}, []) == "LINK 2>- noPC", "status line without routes")


class FakeSys:
    """Records the commands; a small fartd with a route table, iptables
    chains and the lease of networkd."""

    def __init__(self):
        self.cmds = []
        self.files = {"/proc/sys/net/ipv4/ip_forward": "0",
                      "/proc/sys/net/ipv6/conf/all/forwarding": "0"}
        self.routes = {"10.73.9.0/24": "0x0009", "10.1.0.0/24": "0x0007"}
        self.nbs = nbs
        self.fartd = True
        self.chains = {}
        self.lease = [10, 17, 17, 1]
        self.netfile = "/etc/systemd/network/20-usb0.network"

    def run(self, cmd, check=True, input=None):
        self.cmds.append(cmd)
        out, rc = "", 0
        if cmd[0].endswith("fartctl"):
            if not self.fartd:
                rc = 1
            elif cmd[-1] == "neighbours":
                out = json.dumps({"neighbours": self.nbs})
            elif cmd[-1] == "route":
                out = json.dumps({"routes": [{"prefix": k, "addr": v, "source": "route"}
                                             for k, v in self.routes.items()]})
            elif cmd[3:5] == ["route", "add"]:
                self.routes[cmd[5]] = cmd[6]
            elif cmd[3:5] == ["route", "del"]:
                rc = 0 if self.routes.pop(cmd[5], None) else 1
        elif cmd[:3] == ["networkctl", "status", "--json=short"]:
            out = json.dumps({"DHCPServer": {"Leases": [{"Address": self.lease}]
                                             if self.lease else []}})
        elif cmd[:3] == ["ip", "-4", "neigh"]:
            out = ("10.17.17.1 lladdr 02:00:00:00:00:02 STALE\n")
        elif cmd[0] in ("iptables", "ip6tables"):
            t = cmd[0] + ("/nat" if cmd[1:3] == ["-t", "nat"] else "")
            args = cmd[3:] if cmd[1:3] == ["-t", "nat"] else cmd[1:]
            ch = self.chains.setdefault(t, {"FORWARD": [], "PREROUTING": [], "OUTPUT": [],
                                            "POSTROUTING": []})
            op, name = args[0], args[1]
            if op == "-N":
                rc = 1 if name in ch else 0
                ch.setdefault(name, [])
            elif op == "-X":
                rc = 0 if ch.pop(name, None) is not None else 1
            elif op == "-F":
                rc = 0 if name in ch else 1
                if name in ch:
                    ch[name] = []
            elif op == "-A":
                ch[name].append(args[2:])
            elif op == "-I":
                ch[name].insert(int(args[2]) - 1, args[3:])
            elif op in ("-D", "-C"):
                rule = args[2:]
                rc = 0 if rule in ch.get(name, []) else 1
                if op == "-D" and rc == 0:
                    ch[name].remove(rule)
        return types.SimpleNamespace(returncode=rc, stdout=out, stderr="")

    def read(self, path):
        return self.files[path]

    def read_raw(self, path):
        return self.files.get(path)

    def write(self, path, text):
        self.files[path] = text

    def write_atomic(self, path, text):
        if path.startswith("/etc/"):
            self.files[path] = text
            return
        with open(path, "w") as f:
            f.write(text)

    def exists(self, path):
        return path in self.files

    def find_network_file(self, usb):
        return self.netfile


# The real System on a tree: the path of the .network file, not a tuple.
_real = fl.find_network_file
fl.find_network_file = lambda usb, root="/": _real(usb, nroot)
check(fl.System().find_network_file("usb0") ==
      os.path.join(nroot, "etc/systemd/network/20-usb0.network"),
      "System.find_network_file gives the path")
fl.find_network_file = _real


fs = FakeSys()
c2 = dict(c, status=os.path.join(tmp, "status.json"))
with open(ini, "w") as f:
    f.write("[net]\nipv4 = 10.73.0.2/24\n")
link = fl.Link(fl.Plan(c2, mgmt=["10.17.17.17/24"]), fs)
link.up()
check(fs.files["/proc/sys/net/ipv4/ip_forward"] == "1" and
      fs.files["/proc/sys/net/ipv6/conf/all/forwarding"] == "1", "forwarding on")
drop = "/etc/systemd/network/20-usb0.network.d/60-fart-usb.conf"
check(drop in fs.files and "\\x0a\\x11\\x11\\x11" in fs.files[drop],
      "a missing permanent drop-in is written")
check(["networkctl", "reload"] in fs.cmds, "networkd reloaded for it")
check(not any(x[:2] == ["ip", "addr"] or x[:3] == ["ip", "-6", "addr"] for x in fs.cmds),
      "no address on the USB link changes")
nat = fs.chains["iptables/nat"]
check(nat["PREROUTING"][0] == ["-j", "FART-LINK-PRE"] and
      nat["POSTROUTING"][0] == ["-j", "FART-LINK-POST"] and
      nat["OUTPUT"][0] == ["-j", "FART-LINK-OUT"], "NAT chains hooked")
check(nat["FART-LINK-PRE"][0][-1] == "10.17.17.1" and
      nat["FART-LINK-POST"][1][-1] == "10.73.2.100", "1:1 NAT to the lease 10.17.17.1")
check(fs.chains["iptables"]["FORWARD"][0] == ["-j", "FART-LINK"] and
      fs.chains["ip6tables"]["FORWARD"][0] == ["-j", "FART-LINK"], "firewall chains hooked")
i_nat = max(i for i, x in enumerate(fs.cmds) if x[:3] == ["iptables", "-t", "nat"])
check(i_nat < fs.cmds.index(["iptables", "-I", "FORWARD", "1", "-j", "FART-LINK"]),
      "NAT before the firewall and the forwarding")
check(["ip", "route", "replace", "unreachable", "10.73.0.0/16", "metric", "4000"] in fs.cmds,
      "the rest of the link network is unreachable")
routes = link.sync()
check(routes == w, "sync: routes of the heard stations, a foreign one stays out")
check("10.1.0.0/24" in fs.routes, "sync does not touch routes outside the link network")
check("10.73.9.0/24" not in fs.routes, "sync removes the route of a station that is gone")
fs.cmds = []
check(link.sync() == w and not any(x[3:5] == ["route", "add"] for x in fs.cmds
                                   if x[0].endswith("fartctl")),
      "a second sync changes nothing")
le = link.leases()
check(le == ["10.17.17.1"], "the lease of the laptop")
link.write_status("up", routes, le)
with open(c2["status"]) as f:
    raw = f.read()
    st = json.loads(raw)
check(st["line"] == "LINK 2>1,3 PC" and st["laptops"] == ["10.17.17.1"] and
      st["laptop"] == "10.73.2.100" and st["laptop_usb"] == "10.17.17.1" and
      len(st["routes"]) == 4, "status file")
check(raw.index('"line"') < 40, "line near the start (the UI reads 2 kB)")
fs.lease = None
link.laptop_follow(link.leases())
check(nat["FART-LINK-PRE"][0][-1] == "10.17.17.1", "lease gone: the NAT stays")
link.write_status("up", routes, link.leases())
with open(c2["status"]) as f:
    check(json.load(f)["line"] == "LINK 2>1,3 noPC", "no lease: noPC")
fs.lease = [10, 17, 17, 5]
link.laptop_follow(link.leases())
check(nat["FART-LINK-PRE"] == [["-i", "radio0", "-d", "10.73.2.100/32", "-j", "DNAT",
                                "--to-destination", "10.17.17.5"]] and
      len(nat["FART-LINK-POST"]) == 2 and nat["PREROUTING"].count(["-j", "FART-LINK-PRE"]) == 1,
      "a new lease: the DNAT follows, once")
fs.lease = [10, 73, 2, 104]
check(link.leases() == [], "a lease outside the management subnet is not the laptop")
fs.fartd = False
check(link.sync() is None, "no fartd: no routes, no error")
fs.fartd = True
fs.cmds = []
link.down()
check(fs.files["/proc/sys/net/ipv4/ip_forward"] == "0" and
      fs.files["/proc/sys/net/ipv6/conf/all/forwarding"] == "0", "forwarding restored")
check(drop in fs.files, "the permanent drop-in stays")
check(["iptables", "-X", "FART-LINK"] in fs.cmds, "chain removed")
check(all(not v for k, v in nat.items()) and not [k for k in nat if k.startswith("FART")],
      "NAT chains removed: %r" % nat)
check(set(fs.routes) == {"10.1.0.0/24"}, "own routes removed at the end")
check(["ip", "route", "del", "unreachable", "10.73.0.0/16", "metric", "4000"] in fs.cmds,
      "unreachable route removed")
check(not any(x[:2] == ["networkctl", "reload"] for x in fs.cmds), "no networkd reload at the stop")
# a second start with the drop-in in place: networkd is not touched
fs2 = FakeSys()
fs2.files[drop] = fs.files[drop]
l2 = fl.Link(fl.Plan(c2, mgmt=["10.17.17.17/24"]), fs2)
l2.up()
check(["networkctl", "reload"] not in fs2.cmds, "drop-in up to date: no reload")
l2.down()

# want-quiet: the ExecCondition of fart-link-quiet.service
check(fl.main(["want-quiet", "-c", conf_path]) == 0, "charge = no: quiet lease wanted")
with open(os.path.join(tmp, "charge.conf"), "w") as f:
    f.write("charge = yes\n")
check(fl.main(["want-quiet", "-c", os.path.join(tmp, "charge.conf")]) == 1,
      "charge = yes: no lease")

# charger: SET changed Charger while the link mode runs
class FakeRun:
    def __init__(self, active):
        self.active, self.calls = active, []

    def __call__(self, cmd, **kw):
        self.calls.append(cmd)
        return types.SimpleNamespace(stdout=self.active + "\n", returncode=0)

ns = types.SimpleNamespace
r = FakeRun("active")
check(fl.cmd_charger(ns(conf=os.path.join(tmp, "charge.conf")), r) ==
      ["systemctl", "stop", "fart-link-quiet.service"], "charge = yes: quiet unit stopped")
r = FakeRun("active")
check(fl.cmd_charger(ns(conf=conf_path), r) ==
      ["systemctl", "start", "fart-link-quiet.service"], "charge = no: quiet unit started")
r = FakeRun("inactive")
check(fl.cmd_charger(ns(conf=conf_path), r) is None and len(r.calls) == 1,
      "link mode off: nothing")

# The units of the link mode
SD = os.path.join(HERE, "..", "systemd")
with open(os.path.join(SD, "fart-link.target")) as f:
    t = f.read()
check("fart-link-net.service" in t and "fart-link-quiet.service" in t and
      "fartd.service" in t and "linht-gnssd.service" in t,
      "target wants fartd, net, quiet and the GNSS time")
with open(os.path.join(SD, "fart-link-quiet.service")) as f:
    q = f.read()
check("ExecCondition=/usr/bin/python3 /opt/fart/bin/fart-link want-quiet" in q and
      "\nExecStart=linht-chargerd quiet 0\n" in q, "quiet lease through the chargerd client")
# the client of the image (/usr/bin) or of the installer (/usr/local/bin)
check("ConditionPathExists=|/usr/bin/linht-chargerd\n" in q and
      "ConditionPathExists=|/usr/local/bin/linht-chargerd\n" in q and
      "/usr/local/bin/linht-chargerd quiet" not in q, "quiet unit: either chargerd")
with open(os.path.join(HERE, "..", "scripts", "fart-mode")) as f:
    m = f.read()
check("fart-link.py" in m and "link.conf" in m, "fart-mode installs the link mode")

# fart-mode merge-levels: the levels of the template replace an older
# table of an installed fartd.ini, nothing else changes, a backup stays.
import subprocess
import tempfile
with tempfile.TemporaryDirectory() as d:
    ini = os.path.join(d, "fartd.ini")
    old = ("[station]\ncallsign = N5CALL-C\n[radio]\ntx_dc = 0.04:0.09\n"
           "[txpower]\n"
           "levels = est:0:-7.5:-9:no, 20:1:-37.5:-9:no   # old\n"
           "index = 0\npa_allow = no\n[net]\nipv4 = 10.73.0.1/24\n")
    with open(ini, "w") as f:
        f.write(old)
    tpl = os.path.join(HERE, "..", "configs", "fartd.ini")
    fm = os.path.join(HERE, "..", "scripts", "fart-mode")
    r = subprocess.run(["sh", fm, "merge-levels", ini, tpl], capture_output=True, text=True)
    check(r.returncode == 0, "merge-levels runs: %s" % r.stderr)
    with open(ini) as f:
        new = f.read()
    with open(tpl) as f:
        want = [l for l in f.read().splitlines() if l.startswith("levels =")][0]
    check(want in new.splitlines(), "the levels of the template")
    check("# before fart-mode install: levels = est:0:-7.5:-9:no, 20:1:-37.5:-9:no" in new,
          "the old line as a comment")
    check("pa_max_drive_db = -20.5" in new, "the drive limit added")
    for keep in ("callsign = N5CALL-C", "tx_dc = 0.04:0.09", "index = 0", "pa_allow = no",
                 "ipv4 = 10.73.0.1/24"):
        check(keep in new, "kept: " + keep)
    check(len([x for x in os.listdir(d) if x.startswith("fartd.ini.bak-levels-")]) == 1,
          "a backup")
    # a second run changes nothing
    subprocess.run(["sh", fm, "merge-levels", ini, tpl], capture_output=True)
    with open(ini) as f:
        check(f.read() == new, "merge-levels is idempotent")

# -------------------------------------------------------- automatic plan
# [net] ipv4 = auto in fartd.ini: the station is the 16-bit node address
# H.L of fartd, radio0 10.73.H.L/16, the laptop 10.74.H.L.
check(fl.callsign_addr("N5CALL") == 0xEC14 and fl.callsign_addr("n5call") == 0xEC14 and
      fl.callsign_addr("N1CALL") == 0x2B6A and fl.callsign_addr("A") == 0x18E7 and
      fl.callsign_addr("N0EYSZ") == fl.callsign_addr("N3CALL") == 0x775E,
      "the address of a callsign, as src/mac/addr.c")
wini = os.path.join(tmp, "automatic.ini")
afile = os.path.join(tmp, "address")
with open(wini, "w") as f:
    f.write("[station]\ncallsign = N5CALL   # mine\naddress = auto\n"
            "address_file = %s\n[net]\nipv4 = auto\n" % afile)
check(fl.ini_node(wini) == 0xEC14, "node address from the callsign of fartd.ini")
with open(afile, "w") as f:
    f.write("# node address\naddress=0x1234\ncallsign=N5CALL\n")
check(fl.ini_node(wini) == 0x1234, "node address from address_file")
with open(afile, "w") as f:
    f.write("address=0x1234\ncallsign=N1CALL\n")
check(fl.ini_node(wini) == 0xEC14, "the address_file of another callsign does not count")
os.unlink(afile)
cw = dict(c, fartd_ini=wini, status=os.path.join(tmp, "wstatus.json"))
pw = fl.Plan(cw, mgmt=["10.17.17.17/24"])
check(pw.automatic and pw.n == 0xEC14 and pw.name == "EC14", "automatic plan from ipv4 = auto")
check(pw.radio_ip == "10.73.236.20/16" and pw.laptop_ip == "10.74.236.20",
      "radio0 10.73.H.L/16, the laptop 10.74.H.L")
check(str(pw.laptop_net(0x2B6A)) == "10.74.43.106/32" and
      str(pw.laptop_net6()) == "fd73:0:0:ec14::/64", "what fartd routes to a station")
check(pw.dhcp_routes() == [("10.73.0.0/16", "10.17.17.17"), ("10.74.0.0/16", "10.17.17.17")],
      "the laptop gets the routes to both networks")
check("\\x10\\x0a\\x49\\x0a\\x11\\x11\\x11\\x10\\x0a\\x4a\\x0a\\x11\\x11\\x11" in pw.usb_dropin() and
      "station EC14" in pw.usb_dropin(), "both routes in the drop-in")
check(fl.Plan(cw, mgmt=["10.74.1.1/16", "10.17.17.17/24"]).unit_ip == "10.17.17.17",
      "an address of the laptop network is not the management address")
check(fl.Plan(cw, mgmt=["10.17.17.17/24"], node=0x0042).laptop_ip == "10.74.0.66",
      "the node address of fartd wins over fartd.ini")
for bad in (0, 0xFFFF):
    try:
        fl.Plan(cw, node=bad)
        check(False, "node address %#x must be refused" % bad)
    except fl.LinkError:
        pass
try:
    fl.Plan(dict(cw, laptop_net="10.73"))
    check(False, "laptop_net = ipv4_net must be refused")
except fl.LinkError:
    pass
check(fl.Plan(dict(cw, station="7")).laptop_ip == "10.73.7.100" and
      not fl.Plan(dict(cw, station="7")).automatic, "a station number in link.conf: the manual plan")
wnbs = [{"addr": "0x2B6A", "ipv4": "10.73.43.106/16"},
        {"addr": "0x0003", "ipv4": "10.73.0.3/16"},
        {"addr": "0x0009", "ipv4": "-"},
        {"addr": "0x0004", "ipv4": "192.168.1.4/24"},
        {"addr": "0x0005", "ipv4": "10.73.236.20/16"}]    # our own address
ww = pw.wanted(wnbs)
check(ww == {"10.74.43.106/32": "0x2B6A", "fd73:0:0:2b6a::/64": "0x2B6A",
             "10.74.0.3/32": "0x0003", "fd73:0:0:3::/64": "0x0003"},
      "automatic: host routes to the laptops of the heard stations")
check(pw.ours("10.74.0.3/32") and not pw.ours("10.74.0.0/24") and
      not pw.ours("10.73.0.3/32") and pw.ours("fd73:0:0:9::/64"), "automatic: own routes")
check(pw.status_line(ww, ["10.17.17.1"]) == "LINK EC14>0003,2B6A PC" and
      len(pw.status_line(ww, [])) <= 26, "automatic: status line with node addresses")
nr = pw.nat_rules("10.17.17.1")
check(nr["FART-LINK-PRE"][0][:4] == ["-i", "radio0", "-d", "10.74.236.20/32"] and
      nr["FART-LINK-POST"][1][-1] == "10.74.236.20", "automatic: 1:1 NAT of 10.74.H.L")
fr = pw.fw_rules()
check(["-i", "usb0", "-o", "radio0", "-s", "10.17.17.0/24", "-d", "10.74.0.0/16",
       "-j", "ACCEPT"] in fr and
      ["-i", "usb0", "-o", "radio0", "-s", "10.17.17.0/24", "-d", "10.73.0.0/16",
       "-j", "ACCEPT"] in fr and fr[-4:] == pw.fw_rules(True)[-4:],
      "automatic: the firewall lets both networks through, and nothing else")


class AutomaticSys(FakeSys):
    """fartd with a node address that can change."""

    def __init__(self):
        super().__init__()
        self.routes = {}
        self.nbs = wnbs
        self.node = 0xEC14

    def run(self, cmd, check=True, input=None):
        if cmd[0].endswith("fartctl") and cmd[-1] == "status":
            self.cmds.append(cmd)
            if not self.fartd:
                return types.SimpleNamespace(returncode=1, stdout="", stderr="")
            return types.SimpleNamespace(returncode=0, stderr="", stdout=json.dumps(
                {"status": {"address": "0x%04x" % self.node}}))
        return super().run(cmd, check, input)


ws = AutomaticSys()
wl = fl.Link(fl.Plan(cw, mgmt=["10.17.17.17/24"]), ws)
check(wl.node() == 0xEC14, "the node address of fartd")
wl.up()
wnat = ws.chains["iptables/nat"]
check(wnat["FART-LINK-POST"][1][-1] == "10.74.236.20", "automatic: NAT up")
for net in ("10.73.0.0/16", "10.74.0.0/16"):
    check(["ip", "route", "replace", "unreachable", net, "metric", "4000"] in ws.cmds,
          "automatic: the rest of %s is unreachable" % net)
check(wl.sync() == ww, "automatic: sync")
# fartd moves to another node address (a conflict): the laptop address,
# the routes and the drop-in follow
ws.node = 0x0042
wl.stop = False


def one_round(link):
    """One pass of the loop."""
    import threading
    t = threading.Timer(0.3, lambda: setattr(link, "stop", True))
    t.start()
    link.loop()
    t.join()


one_round(wl)
check(wl.p.n == 0x42 and wl.p.laptop_ip == "10.74.0.66", "renumber: the plan follows fartd")
check(wnat["FART-LINK-PRE"] == [["-i", "radio0", "-d", "10.74.0.66/32", "-j", "DNAT",
                                 "--to-destination", "10.17.17.1"]] and
      wnat["FART-LINK-POST"][1][-1] == "10.74.0.66" and len(wnat["FART-LINK-POST"]) == 2 and
      wnat["PREROUTING"].count(["-j", "FART-LINK-PRE"]) == 1,
      "renumber: the NAT has the new address only")
check("fd73:0:0:42::/64" in ws.files[drop] and "station 0042" in ws.files[drop],
      "renumber: the drop-in has the new IPv6 prefix")
check(ws.chains["iptables"]["FORWARD"].count(["-j", "FART-LINK"]) == 1,
      "renumber: the firewall chain is hooked once")
with open(cw["status"]) as f:
    st = json.load(f)
check(st["station"] == 0x42 and st["station_name"] == "0042" and
      st["laptop"] == "10.74.0.66" and st["radio"] == "10.73.0.66/16" and
      st["line"].startswith("LINK 0042>"), "renumber: the status file")
# (the neighbour with our old radio address is a station like any other now)
check(ws.routes == dict(ww, **{"10.74.236.20/32": "0x0005",
                               "fd73:0:0:ec14::/64": "0x0005"}) and
      not any(x[3:5] == ["route", "del"] for x in ws.cmds if x[0].endswith("fartctl")),
      "renumber: the routes to the others stay")
# fartd does not answer for a moment: nothing changes
ws.fartd = False
one_round(wl)
check(wl.p.n == 0x42 and wnat["FART-LINK-POST"][1][-1] == "10.74.0.66",
      "no fartd: the plan stays")
ws.fartd = True
wl.down()
check(not any(k.startswith("FART-LINK") for k in wnat) and not ws.routes,
      "automatic: down undoes it")

# ------------------------------------------------------------------ roles
# role.ini of the field UI (SET, Role), included at the end of fartd.ini,
# includes role-client.ini or role-hotspot.ini; its lines after the
# include win. fart-link reads them as fartd does.
rroot = os.path.join(tmp, "rroot")
os.makedirs(os.path.join(rroot, "etc/systemd/network"))
os.makedirs(os.path.join(rroot, "etc/fart"))
with open(os.path.join(rroot, "etc/systemd/network/20-usb0.network"), "w") as f:
    f.write("[Match]\nName=usb0\n\n[Network]\nAddress=10.17.18.17/24\nDHCPServer=on\n")
with open(os.path.join(rroot, "etc/fart/link.conf"), "w") as f:
    f.write(text)
CONFIGS = os.path.join(HERE, "..", "configs")
for name in ("fartd.ini", "role-client.ini", "role-hotspot.ini"):
    with open(os.path.join(CONFIGS, name)) as f:
        t = f.read()
    if name == "fartd.ini":
        t = t.replace("callsign = N0CALL ", "callsign = N0TST ")
    with open(os.path.join(rroot, "etc/fart", name), "w") as f:
        f.write(t)
rini = os.path.join(rroot, "etc/fart/fartd.ini")
role_ini = os.path.join(rroot, "etc/fart/role.ini")
rdrop = os.path.join(rroot, "etc/systemd/network/20-usb0.network.d/60-fart-usb.conf")


def set_role(t):
    if t is None:
        if os.path.exists(role_ini):
            os.remove(role_ini)
        return
    with open(role_ini, "w") as f:
        f.write(t)


HOTSPOT = ("[station]\nrole = hotspot\ninclude = /etc/fart/role-hotspot.ini\n[hotspot]\n"
           "network_name = N0TST\nopen = no\nbeacon_mode = silent\n[uplink]\n")
CLIENT = "[station]\nrole = client\ninclude = /etc/fart/role-client.ini\n[client]\nnetwork = any\n"
set_role(None)
check(fl.ini_role(rini, rroot) == "peer", "no role.ini: the role peer")
set_role("[station]\nrole = peer\n")
check(fl.ini_role(rini, rroot) == "peer" and fl.ini_ipv4(rini) == "auto",
      "role.ini of a peer: the role peer, [net] ipv4 of fartd.ini")
set_role(CLIENT)
check(fl.ini_role(rini, rroot) == "client" and
      fl.ini_get_inc(rini, "lan", "ipv4", rroot) == "nat" and
      fl.ini_get_inc(rini, "net", "ipv4", rroot) == "none",
      "role.ini of a client: role-client.ini included")
set_role(HOTSPOT + "interface = none\n")
check(fl.ini_role(rini, rroot) == "hotspot" and
      fl.ini_get_inc(rini, "uplink", "interface", rroot) == "none" and
      fl.ini_get_inc(rini, "hotspot", "ipv4_pool", rroot) == "10.73.0.10-10.73.0.99",
      "role.ini of a hotspot: its uplink line after the include wins")
set_role("[station]\nrole = hotspot\ninclude = -/etc/fart/role-hotspot.ini\n")
check(fl.ini_get_inc(rini, "uplink", "interface", rroot) == "usb0",
      "a role.ini without an uplink line: the uplink of role-hotspot.ini")
set_role("include = -/etc/fart/missing.ini\n[station]\nrole = client\n")
check(fl.ini_role(rini, rroot) == "client", "an optional include that is missing")


def drop_text():
    try:
        with open(rdrop) as f:
            return f.read()
    except OSError:
        return None


# usb-setup by role: only a hotspot with its uplink on usb0 gets the
# default route through the laptop (the first host of the USB subnet)
for t, want in ((HOTSPOT + "interface = usb0\nipv4 = routed\n", True),
                (HOTSPOT + "interface = usb0\nipv4 = nat\n", True),
                (HOTSPOT + "interface = none\n", False),
                (CLIENT, False), ("[station]\nrole = peer\n", False), (None, False)):
    set_role(t)
    check(fl.main(["usb-setup", "--root", rroot]) == 0, "usb-setup by role")
    d = drop_text() or ""
    got = "[Route]\nGateway=10.17.18.1\nMetric=3000\n" in d
    check(got == want and "SendOption=121:string:" in d,
          "usb-setup, role.ini %r: default route through the laptop %s" % (t, want))
p_dyn = fl.Plan(dict(c, laptop="10.17.18.5"), mgmt=["10.17.18.17/24"])
check("Gateway=10.17.18.5" in p_dyn.usb_dropin(p_dyn.default_laptop()),
      "the laptop of link.conf is the gateway")

# run: the link mode is for the role peer. A client or a hotspot leaves
# the network to fartd and says so in the status file.


class RoleSys(FakeSys):
    def __init__(self, role):
        super().__init__()
        self.role = role

    def run(self, cmd, check=True, input=None):
        if cmd[0].endswith("fartctl") and cmd[-1] == "status":
            self.cmds.append(cmd)
            if self.role is None:
                return types.SimpleNamespace(returncode=1, stdout="", stderr="")
            return types.SimpleNamespace(returncode=0, stderr="", stdout=json.dumps(
                {"status": {"address": "0x0002", "role": self.role}}))
        return super().run(cmd, check, input)

    def write_atomic(self, path, text):
        self.files[path] = text


rconf = os.path.join(tmp, "role-link.conf")
with open(rconf, "w") as f:
    f.write(text.replace("fartd_ini = /etc/fart/fartd.ini", "fartd_ini = " + rini) +
            "status = %s\n" % os.path.join(tmp, "role-status.json"))
rc_ = fl.read_conf(rconf)
for role in ("client", "hotspot"):
    rs = RoleSys(role)
    check(fl.cmd_run(types.SimpleNamespace(conf=rconf), rs) == 0, "run as " + role)
    st = json.loads(rs.files[rc_["status"]])
    check(st["state"] == "role" and st["line"] == "LINK by role" and st["role"] == role,
          "run as %s: the status file says LINK by role: %r" % (role, st))
    check(not any(x[0] in ("ip", "iptables", "ip6tables", "networkctl") for x in rs.cmds) and
          not any(k.startswith("/proc/") and v != "0" for k, v in rs.files.items()),
          "run as %s: the network is not touched: %r" % (role, rs.cmds))
check(fl.fartd_role(rc_, RoleSys("peer"), tries=1) == "peer", "fartd says peer")
# (fartd.ini of the unit names /etc/fart/role.ini: one that names the tree)
with open(os.path.join(tmp, "role-fartd.ini"), "w") as f:
    f.write("[station]\nname = linht\ninclude = -%s\n" % role_ini)
set_role("[station]\nrole = client\n")
check(fl.fartd_role(dict(rc_, fartd_ini=os.path.join(tmp, "role-fartd.ini")),
                    RoleSys(None), tries=2) == "client",
      "no fartd: the role of fartd.ini and role.ini")

# fart-mode role-apply, as the field UI runs it after a new role.ini:
# the drop-in, networkd and a restart of fartd that does not wait
stub = os.path.join(tmp, "stub")
os.makedirs(stub)
calls = os.path.join(tmp, "calls")
for prog, body in (("id", "echo 0"), ("python3", "echo \"python3 $*\" >> %s" % calls),
                   ("networkctl", "echo \"networkctl $*\" >> %s" % calls),
                   ("systemctl", "echo \"systemctl $*\" >> %s" % calls)):
    with open(os.path.join(stub, prog), "w") as f:
        f.write("#!/bin/sh\n%s\n" % body)
    os.chmod(os.path.join(stub, prog), 0o755)
r = subprocess.run(["sh", os.path.join(HERE, "..", "scripts", "fart-mode"), "role-apply"],
                   env=dict(os.environ, PATH=stub + ":/usr/bin:/bin"),
                   capture_output=True, text=True)
with open(calls) as f:
    cl = f.read().splitlines()
check(r.returncode == 0 and cl == [
    "python3 -I /opt/fart/bin/fart-link usb-setup --no-reload",
    "networkctl reload",
    "systemctl reset-failed fartd.service",
    "systemctl restart --no-block fartd.service"], "role-apply: %r %s" % (cl, r.stderr))
with open(os.path.join(HERE, "..", "scripts", "fart-mode")) as f:
    m = f.read()
check("tools/uplink/fart-uplink" in m and "role-hotspot.ini" in m,
      "fart-mode install brings fart-uplink and the role files")
with open(os.path.join(SD, "fartd.service")) as f:
    u = f.read()
check("Environment=FART_NAME=linht" in u and
      "ExecStopPost=-/opt/fart/bin/fart-uplink stop" in u and
      "Environment=PATH=/opt/fart/bin:" in u,
      "fartd.service: fart-uplink in the PATH, its table removed after fartd")
with open(os.path.join(SD, "fart-field-ui.service")) as f:
    check("-/etc/systemd/network" in f.read(), "the UI may write the USB drop-in (role-apply)")

print("link: %s" % ("ok" if not fails else "%d failures" % fails))
sys.exit(1 if fails else 0)
