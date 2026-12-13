#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""fart-link: link mode of the LinHT. The laptops on the USB links of two
or more units reach each other over FART (radio0).

  fart-link run [-c CONF]      the service (fart-link-net.service): NAT,
                               forwarding and the firewall, then keep the
                               routes to the laptops of the heard stations;
                               undo it all on SIGTERM. Only in the role
                               peer: for a client or a hotspot it changes
                               nothing and exits
  fart-link on | off           start or stop fart-link.target now
  fart-link enable | disable   enable or disable link mode at boot
  fart-link status [--json]    show the service state, routes and laptop
                               address
  fart-link plan [-c CONF]     the addresses, the networkd drop-in, the NAT
                               and firewall rules of this unit (changes
                               nothing)
  fart-link usb-setup          write the permanent networkd drop-in of the
                               USB link (the installer and "fart-mode
                               role-apply" run it)
  fart-link want-quiet         exit 0 when link.conf has charge = no
                               (ExecCondition of fart-link-quiet.service)
  fart-link charger [-c CONF]  apply charge of link.conf to the link mode
                               that runs: stop fart-link-quiet.service
                               (charge = yes) or start it (charge = no);
                               nothing without the link mode (the field
                               UI runs it after SET)

The USB link never changes: the unit keeps its management address
(10.17.x.17) and the laptop its DHCP lease (10.17.x.1). A permanent
drop-in of the USB network adds to that lease the classless routes to
the link network through the unit.

IPv6 for the laptop comes from fartd: with [lan] interface = usb0 in
fartd.ini, fartd advertises the unique local IPv6 prefix of the callsign
to the laptop, and that prefix does not move when the node address moves.
The older plan of this program, the prefix fd73:0:0:N::/64 of station N
on the USB link, is off by default (ipv6_net in link.conf). Never run
both: two routers would advertise on usb0.

Two address plans, chosen by [net] ipv4 of fartd.ini:

  ipv4 = auto (automatic) The station is the 16-bit node address H.L of
                          fartd, which fartd takes from the callsign and
                          changes by itself after a conflict. radio0 is
                          10.73.H.L/16, the laptop is 10.74.H.L. When
                          station M is heard with 10.73.h.l, fartd gets
                          "route add 10.74.h.l/32 M". This program asks
                          fartd for its address every poll and follows it.
  ipv4 = 10.73.0.N/24     Station number N of 1 to 254, set by hand.
  (manual)                The laptop is 10.73.N.100, the route of a heard
                          station M is 10.73.M.0/24.

In both the unit maps the laptop 1:1: DNAT of the FART address of the
laptop to the lease address, SNAT of the USB subnet to it. The
datagrams for the laptop of M go to node M, and fartd puts the kernel
route on radio0. fartd removes the route when M is gone; this program
removes it too.

The link mode is for the role peer. In the roles client and hotspot
fartd itself connects the laptop ([lan] and [uplink] of role-client.ini
and role-hotspot.ini): "run" then writes "LINK by role" to the status
file and exits, and the drop-in of a hotspot whose uplink is the USB link
gets a default route of the unit through the laptop.

Python 3 standard library only. See the operator's manual, chapter "Link mode with a laptop".
"""
import argparse
import fnmatch
import ipaddress
import json
import os
import re
import signal
import subprocess
import sys
import time

CONF = "/etc/fart/link.conf"
FARTCTL = "/opt/fart/bin/fartctl"
SOCKET = "/run/fart/fartd.ctl"
STATUS = "/run/fart-link/status.json"
NETWORK_DIRS = ("etc/systemd/network", "run/systemd/network",
                "usr/lib/systemd/network", "lib/systemd/network")
USB_DROPIN = "60-fart-usb.conf"
CHAIN = "FART-LINK"
NAT_CHAINS = (("PREROUTING", "FART-LINK-PRE"), ("OUTPUT", "FART-LINK-OUT"),
              ("POSTROUTING", "FART-LINK-POST"))
TARGET = "fart-link.target"
METRIC_UNREACH = 4000
# The default route of a hotspot through the laptop: after any other
# default route of the unit.
METRIC_UPLINK = 3000
# Deepest nesting of include lines, as fartd (src/daemon/config.c).
INCLUDE_DEPTH_MAX = 4
LAPTOP_HOST = 100

DEFAULTS = {
    "station": "auto",
    "fartd_ini": "/etc/fart/fartd.ini",
    "ipv4_net": "10.73",
    "laptop_net": "10.74",
    "ipv6_net": "off",
    "usb_if": "usb0",
    "radio_if": "radio0",
    "networkd": "yes",
    "laptop": "auto",
    "charge": "no",
    "ui_link": "no",
    "firewall": "yes",
    "poll_s": "2",
    "fartctl": FARTCTL,
    "socket": SOCKET,
    "status": STATUS,
}


class LinkError(Exception):
    pass


def log(msg):
    print("fart-link: " + msg, flush=True)


# ------------------------------------------------------------ configuration

def read_conf(path, strict=True):
    c = dict(DEFAULTS)
    if path and os.path.exists(path):
        with open(path) as f:
            for line in f:
                line = line.split("#", 1)[0].strip()
                if not line or "=" not in line:
                    continue
                k, v = (x.strip() for x in line.split("=", 1))
                if k not in DEFAULTS:
                    if strict:
                        raise LinkError("%s: unknown key %s" % (path, k))
                    print("fart-link: %s: unknown key %s (ignored)" % (path, k),
                          file=sys.stderr)
                    continue
                c[k] = v
    return c


def yes(v):
    if v in ("yes", "on", "1", "true"):
        return True
    if v in ("no", "off", "0", "false"):
        return False
    raise LinkError("expected yes or no, not %r" % v)


def ini_get(path, section, key):
    """The value of key in [section] of fartd.ini, or None."""
    sec = None
    try:
        with open(path) as f:
            for line in f:
                line = line.split("#", 1)[0].strip()
                m = re.match(r"\[(.*)\]$", line)
                if m:
                    sec = m.group(1).strip()
                elif sec == section and "=" in line:
                    k, v = (x.strip() for x in line.split("=", 1))
                    if k == key:
                        return v
    except OSError:
        return None
    return None


def ini_get_inc(path, section, key, root="/", depth=0):
    """The value of key in [section] as fartd reads the file: an
    "include = PATH" line loads PATH at that point ("-PATH": a missing
    file is no error), and the last value wins. root: the tree in which
    the absolute paths of the include lines are (the installer tests)."""
    val, sec = None, None
    try:
        with open(path) as f:
            lines = f.readlines()
    except OSError:
        return None
    for line in lines:
        line = line.split("#", 1)[0].strip()
        m = re.match(r"\[(.*)\]$", line)
        if m:
            sec = m.group(1).strip()
            continue
        if "=" not in line:
            continue
        k, v = (x.strip() for x in line.split("=", 1))
        if k == "include" and depth + 1 < INCLUDE_DEPTH_MAX:
            inc = v[1:] if v.startswith("-") else v
            inc = (os.path.join(root, inc.lstrip("/")) if inc.startswith("/")
                   else os.path.join(os.path.dirname(path), inc))
            got = ini_get_inc(inc, section, key, root, depth + 1)
            if got is not None:
                val = got
        elif sec == section and k == key:
            val = v
    return val


def ini_role(path, root="/"):
    """[station] role of fartd.ini with its includes (role.ini of the
    field UI): peer, client or hotspot."""
    return ini_get_inc(path, "station", "role", root) or "peer"


def ini_ipv4(path):
    """[net] ipv4 of fartd.ini, or None."""
    return ini_get(path, "net", "ipv4")


def callsign_addr(callsign):
    """The node address of a callsign, as fart_mac_addr_from_callsign()
    of src/mac/addr.c: FNV-1a (32 bits) of the upper case callsign, the
    finalizer of MurmurHash3, then 1 + (hash mod 0xFFFE)."""
    h = 2166136261
    for c in callsign.upper().encode():
        h = ((h ^ c) * 16777619) & 0xFFFFFFFF
    h ^= h >> 16
    h = (h * 0x85EBCA6B) & 0xFFFFFFFF
    h ^= h >> 13
    h = (h * 0xC2B2AE35) & 0xFFFFFFFF
    h ^= h >> 16
    return 1 + h % 0xFFFE


def ini_node(path, root="/"):
    """The node address that fartd will most likely start with, from
    fartd.ini alone (the installer, before fartd runs): the configured
    address, else the one in address_file, else the one of the callsign.
    None when it can not be known (address = auto without a callsign: a
    random address). root: the tree that holds address_file (the
    installer tests)."""
    addr = ini_get(path, "station", "address") or "auto"
    if addr != "auto":
        try:
            return int(addr, 0)
        except ValueError:
            return None
    call = ini_get(path, "station", "callsign") or ""
    f = ini_get(path, "station", "address_file")
    if f:
        try:
            with open(os.path.join(root, f.lstrip("/"))) as fh:
                kv = dict(l.strip().split("=", 1) for l in fh if "=" in l and l[0] != "#")
            if kv.get("callsign", "").upper() == call.upper():
                return int(kv["address"], 0)
        except (OSError, ValueError, KeyError):
            pass
    return callsign_addr(call) if call else None


def rfc3442(routes):
    """Classless static routes (RFC 3442, DHCP options 121 and 249)."""
    out = bytearray()
    for net, gw in routes:
        n = ipaddress.ip_network(net)
        out.append(n.prefixlen)
        out += n.network_address.packed[:(n.prefixlen + 7) // 8]
        out += ipaddress.ip_address(gw).packed
    return bytes(out)


class Plan:
    """Everything that follows from the configuration of one station and
    the management address of its USB link."""

    def __init__(self, c, mgmt=(), node=None, root="/"):
        """node: the node address of fartd now (fartctl status). Only the
        automatic plan needs it; None takes what fartd.ini says (ini_node(),
        with address_file in the tree root)."""
        self.c = c
        self.base = self.two(c, "ipv4_net")
        self.link_net = ipaddress.ip_network(self.base + ".0.0/16")
        self.link_nets = [self.link_net]
        self.radio_net = ipaddress.ip_network(self.base + ".0.0/24")
        # Two plans. Manual (the first link mode): station N of 1 to 254,
        # radio0 10.73.0.N/24 in fartd.ini, the laptop 10.73.N.100. Automatic
        # ([net] ipv4 = auto in fartd.ini): N is the 16-bit node address
        # H.L of fartd, radio0 10.73.H.L/16, the laptop 10.74.H.L.
        ip = ini_ipv4(c["fartd_ini"]) if c["station"] == "auto" else None
        self.automatic = ip == "auto"
        if self.automatic:
            self.lbase = self.two(c, "laptop_net")
            if self.lbase == self.base:
                raise LinkError("laptop_net must not be ipv4_net")
            self.radio_net = self.link_net
            self.link_nets.append(ipaddress.ip_network(self.lbase + ".0.0/16"))
            self.n = node if node is not None else ini_node(c["fartd_ini"], root)
            if self.n is None:
                raise LinkError("the node address of fartd is not known: [station] "
                                "address = auto needs a callsign in %s" % c["fartd_ini"])
        elif c["station"] == "auto":
            if not ip:
                raise LinkError("station = auto, but no [net] ipv4 in %s" % c["fartd_ini"])
            a = ipaddress.ip_interface(ip).ip
            if a not in self.radio_net:
                raise LinkError("[net] ipv4 %s of %s is not in %s: set station in "
                                "link.conf or the address in fartd.ini" %
                                (ip, c["fartd_ini"], self.radio_net))
            self.n = int(str(a).split(".")[3])
        else:
            self.n = int(c["station"], 0)
        if not 1 <= self.n <= (0xFFFE if self.automatic else 254):
            raise LinkError("station must be 1 to %s, not %d" %
                            ("0xFFFE" if self.automatic else "254", self.n))
        self.v6 = c["ipv6_net"] not in ("off", "no", "none", "")
        if self.v6:
            self.net6 = ipaddress.ip_network(c["ipv6_net"])
            if self.net6.prefixlen != 48:
                raise LinkError("ipv6_net: expected a /48")
        self.usb = c["usb_if"]
        self.radio = c["radio_if"]
        self.networkd = yes(c["networkd"])
        self.firewall = yes(c["firewall"])
        self.charge = yes(c["charge"])
        self.poll_s = float(c["poll_s"])
        self.laptop_conf = c["laptop"]
        if self.laptop_conf != "auto":
            ipaddress.ip_address(self.laptop_conf)
        # The management address of the unit on the USB link (the first
        # IPv4 address of usb0 outside the link network): the laptop has
        # its DHCP lease in that subnet.
        m = [ipaddress.ip_interface(a) for a in mgmt
             if not any(ipaddress.ip_interface(a).ip in n for n in self.link_nets)]
        self.mgmt = m[0] if m else None

    @staticmethod
    def two(c, key):
        f = c[key].split(".")
        if len(f) != 2 or not all(x.isdigit() and int(x) < 256 for x in f):
            raise LinkError("%s: expected two numbers, as 10.73" % key)
        return "%d.%d" % (int(f[0]), int(f[1]))

    def hl(self, n=None):
        """"H.L" of a node address."""
        n = self.n if n is None else n
        return "%d.%d" % (n >> 8, n & 255)

    @property
    def radio_ip(self):
        """The address of radio0 with its prefix length."""
        if self.automatic:
            return "%s.%s/16" % (self.base, self.hl())
        return "%s.0.%d/24" % (self.base, self.n)

    # addresses ----------------------------------------------------------

    def need_mgmt(self):
        if self.mgmt is None:
            raise LinkError("%s has no IPv4 address outside %s (the management address, "
                            "10.17.17.17/24 for example)" % (self.usb, self.link_net))
        return self.mgmt

    @property
    def unit_ip(self):
        return str(self.need_mgmt().ip)

    @property
    def usb_net(self):
        return str(self.need_mgmt().network)

    def laptop_net(self, n=None):
        """What fartd routes to station n for its laptop."""
        if self.automatic:
            return ipaddress.ip_network("%s.%s/32" % (self.lbase, self.hl(n)))
        return ipaddress.ip_network("%s.%d.0/24" % (self.base, self.n if n is None else n))

    @property
    def name(self):
        """The station for people: the number, or the node address."""
        return "%04X" % self.n if self.automatic else "%d" % self.n

    def laptop_net6(self, n=None):
        n = self.n if n is None else n
        return ipaddress.ip_network((int(self.net6.network_address) | (n << 64), 64))

    @property
    def laptop_ip(self):
        """The address of the laptop on the FART network."""
        if self.automatic:
            return "%s.%s" % (self.lbase, self.hl())
        return "%s.%d.%d" % (self.base, self.n, LAPTOP_HOST)

    @property
    def usb_addr6(self):
        return "%s/64" % (self.laptop_net6().network_address + 1)

    def default_laptop(self):
        """The laptop on the USB link without a lease: the configured
        address, or the first host of the subnet (the stock pool)."""
        if self.laptop_conf != "auto":
            return self.laptop_conf
        return str(next(self.need_mgmt().network.hosts()))

    def station_of(self, ipv4):
        """Station number M of a radio address 10.73.0.M (automatic plan: the
        node address H.L of 10.73.H.L), or None."""
        try:
            a = ipaddress.ip_interface(ipv4).ip
        except ValueError:
            return None
        if a not in self.radio_net:
            return None
        if self.automatic:
            m = int(a) & 0xFFFF
            return m if 1 <= m <= 0xFFFE and m != self.n else None
        m = int(str(a).split(".")[3])
        return m if 1 <= m <= 254 and m != self.n else None

    def ours(self, prefix):
        """A route of the link mode (inside the link network)."""
        try:
            p = ipaddress.ip_network(prefix)
        except ValueError:
            return False
        if p.version == 4 and self.automatic:
            return p.subnet_of(self.link_nets[1]) and p.prefixlen == 32
        if p.version == 4:
            return p.subnet_of(self.link_net) and p.prefixlen == 24
        return self.v6 and p.subnet_of(self.net6) and p.prefixlen == 64

    def wanted(self, neighbours):
        """{prefix: node address} for the neighbour rows of fartctl."""
        w = {}
        for nb in neighbours:
            m = self.station_of(str(nb.get("ipv4", "-")).split("/")[0])
            addr = nb.get("addr")
            if m is None or not addr:
                continue
            w[str(self.laptop_net(m))] = addr
            if self.v6:
                w[str(self.laptop_net6(m))] = addr
        return w

    # the permanent networkd drop-in of the USB link ---------------------

    def dhcp_routes(self):
        """Classless static routes of the stock lease: the link network
        through the unit. No default route."""
        return [(str(n), self.unit_ip) for n in self.link_nets]

    def usb_dropin(self, uplink_gw=None):
        """uplink_gw: the laptop as the default router of a hotspot whose
        uplink is the USB link."""
        b = rfc3442(self.dhcp_routes())
        esc = "".join("\\x%02x" % x for x in b)
        lines = ["# fart-link: the FART link network for the laptop on the USB link,",
                 "# station %s. Written by the FART installer (fart-link usb-setup)."
                 % self.name,
                 "# The addresses of the unit and of the laptop do not change: the",
                 "# DHCP lease of the laptop gets a route to the link network",
                 "# through the unit, and no default route."]
        if self.v6:
            lines += ["[Network]",
                      "Address=%s" % self.usb_addr6,
                      "LinkLocalAddressing=ipv6",
                      "IPv6SendRA=yes",
                      ""]
        lines += ["[DHCPServer]",
                  "EmitRouter=no",
                  "# classless static route: %s" %
                  ", ".join("%s via %s" % r for r in self.dhcp_routes()),
                  "SendOption=121:string:%s" % esc,
                  "SendOption=249:string:%s" % esc]
        if self.v6:
            lines += ["",
                      "[IPv6SendRA]",
                      # 0: not a default router; the laptop gets the
                      # route to the link network only
                      "RouterLifetimeSec=0",
                      "EmitDNS=no",
                      "EmitDomains=no",
                      "",
                      "[IPv6Prefix]",
                      "Prefix=%s" % self.laptop_net6(),
                      "",
                      "[IPv6RoutePrefix]",
                      "Route=%s" % self.net6]
        if uplink_gw:
            lines += ["",
                      "# the role hotspot with the uplink on %s: the default route of the"
                      % self.usb,
                      "# unit goes through the laptop",
                      "[Route]",
                      "Gateway=%s" % uplink_gw,
                      "Metric=%d" % METRIC_UPLINK]
        return "\n".join(lines) + "\n"

    # NAT and firewall ---------------------------------------------------

    def nat_rules(self, laptop):
        """{nat chain: [iptables arguments after -A CHAIN]} of the 1:1 NAT
        between the laptop on the USB link and its address on FART."""
        me = self.laptop_ip + "/32"
        return {
            "FART-LINK-PRE": [["-i", self.radio, "-d", me, "-j", "DNAT",
                               "--to-destination", laptop]],
            "FART-LINK-OUT": [["-d", me, "-j", "DNAT", "--to-destination", laptop]],
            "FART-LINK-POST": [["-o", self.radio, "-s", self.unit_ip + "/32", "-j", "RETURN"],
                               ["-o", self.radio, "-s", self.usb_net, "-j", "SNAT",
                                "--to-source", self.laptop_ip]],
        }

    def fw_rules(self, v6=False):
        """Rules of the FART-LINK chain (iptables arguments after -A CHAIN).
        FORWARD sees the address of the laptop on the USB link (before
        SNAT, after DNAT)."""
        u, r = self.usb, self.radio
        if v6:
            mine, net = str(self.laptop_net6()), str(self.net6)
            out = [["-i", u, "-o", r, "-s", mine, "-d", net, "-j", "ACCEPT"],
                   ["-i", r, "-o", u, "-s", net, "-d", mine, "-j", "ACCEPT"]]
        else:
            lan, out = self.usb_net, []
            for net in (str(n) for n in self.link_nets):
                out += [["-i", u, "-o", r, "-s", lan, "-d", net, "-j", "ACCEPT"],
                        ["-i", r, "-o", u, "-s", net, "-d", lan, "-m", "conntrack",
                         "--ctstate", "ESTABLISHED,RELATED,DNAT", "-j", "ACCEPT"]]
        return out + [
            ["-i", r, "-j", "DROP"],
            ["-o", r, "-j", "DROP"],
            ["-i", u, "-j", "DROP"],
            ["-o", u, "-j", "DROP"],
        ]

    def status_line(self, routes, laptops):
        """One line for the display, at most 26 characters."""
        v4 = [ipaddress.ip_network(p) for p in routes
              if ipaddress.ip_network(p).version == 4]
        if self.automatic:
            # node addresses as four hex digits: "LINK 16FD>2B6A PC"
            st = sorted({"%04X" % (int(p.network_address) & 0xFFFF) for p in v4})
        else:
            st = sorted({int(str(p.network_address).split(".")[2]) for p in v4})
        s = "LINK %s>%s" % (self.name, ",".join(str(x) for x in st) if st else "-")
        s += " PC" if laptops else " noPC"
        return s[:26]


# ------------------------------------------------------------- the USB link

def parse_network(text):
    """{section: [(key, value)]} of a systemd .network file."""
    out, sec = {}, None
    for line in text.splitlines():
        line = line.strip()
        if not line or line[0] in "#;":
            continue
        m = re.match(r"\[(.*)\]$", line)
        if m:
            sec = m.group(1).strip()
            out.setdefault(sec, [])
        elif "=" in line and sec:
            k, v = (x.strip() for x in line.split("=", 1))
            out[sec].append((k, v))
    return out


def find_network_file(usb, root="/"):
    """The .network file that systemd-networkd takes for usb: the first
    by file name whose [Match] Name= matches (a file of /etc hides one of
    the same name further down). Returns (path, parsed) or (None, None)."""
    seen = {}
    for d in NETWORK_DIRS:
        p = os.path.join(root, d)
        try:
            names = os.listdir(p)
        except OSError:
            continue
        for n in names:
            if n.endswith(".network") and n not in seen:
                seen[n] = os.path.join(p, n)
    for n in sorted(seen):
        try:
            with open(seen[n]) as f:
                parsed = parse_network(f.read())
        except OSError:
            continue
        names = " ".join(v for k, v in parsed.get("Match", []) if k == "Name").split()
        if any(fnmatch.fnmatchcase(usb, g) for g in names):
            return seen[n], parsed
    return None, None


def network_addrs(parsed):
    return [v for k, v in parsed.get("Network", []) + parsed.get("Address", [])
            if k == "Address"]


def mgmt_addrs(usb):
    r = subprocess.run(["ip", "-4", "-o", "addr", "show", "dev", usb],
                       capture_output=True, text=True)
    return re.findall(r"inet (\S+)", r.stdout)


def usb_dropin_path(netfile, root="/"):
    return os.path.join(root, "etc/systemd/network",
                        os.path.basename(netfile) + ".d", USB_DROPIN)


# ------------------------------------------------------------------ system

class System:
    """The commands that change the unit. The host tests replace it."""

    def run(self, cmd, check=True, input=None):
        r = subprocess.run(cmd, capture_output=True, text=True, input=input)
        if check and r.returncode != 0:
            raise LinkError("%s: %s" % (" ".join(cmd), (r.stderr or r.stdout).strip()))
        return r

    def read(self, path):
        with open(path) as f:
            return f.read().strip()

    def read_raw(self, path):
        try:
            with open(path) as f:
                return f.read()
        except OSError:
            return None

    def write(self, path, text):
        with open(path, "w") as f:
            f.write(text)

    def write_atomic(self, path, text):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path + ".tmp", "w") as f:
            f.write(text)
        os.replace(path + ".tmp", path)

    def exists(self, path):
        return os.path.exists(path)

    def find_network_file(self, usb):
        """The path of the .network file of usb, or None."""
        return find_network_file(usb)[0]


class Link:
    def __init__(self, plan, sysif=None):
        self.p = plan
        self.s = sysif or System()
        self.saved = {}
        self.stop = False
        self.laptop = None        # the DNAT target now

    # fartd --------------------------------------------------------------

    def ctl(self, *args):
        r = self.s.run([self.p.c["fartctl"], "-s", self.p.c["socket"], "--json"] +
                       list(args), check=False)
        if r.returncode != 0:
            return None
        try:
            return json.loads(r.stdout or "{}")
        except ValueError:
            return None

    def node(self):
        """The node address of fartd now, or None without fartd."""
        j = self.ctl("status")
        try:
            return int(str(j["status"]["address"]), 0)
        except (TypeError, KeyError, ValueError):
            return None

    def renumber(self, node):
        """fartd has a new node address (a conflict, or the operator):
        the address of the laptop on FART and the IPv6 prefix of the USB
        link follow it. The laptop keeps its address on the USB link."""
        old = self.p
        laptop = self.laptop
        # the routes to the laptops of the other stations do not depend
        # on the own address: they stay
        self.unreach(False)
        self.nat(None)
        self.p = Plan(old.c, [str(old.mgmt)] if old.mgmt else [], node=node)
        self.nat(laptop or self.laptop_addr(self.leases()))
        if self.p.firewall:
            self.fw(True)
        self.unreach(True)
        self.usb_check()
        log("station %s is now %s: laptop %s on %s is %s" %
            (old.name, self.p.name, self.laptop, self.p.usb, self.p.laptop_ip))

    def fartd_routes(self):
        j = self.ctl("route")
        if j is None:
            return None
        return {r["prefix"]: r["addr"] for r in j.get("routes", [])
                if r.get("source") == "route" and self.p.ours(r["prefix"])}

    def sync(self):
        """Make the routes of fartd match the heard stations. Returns the
        routes, or None without fartd."""
        j = self.ctl("neighbours")
        have = self.fartd_routes()
        if j is None or have is None:
            return None
        want = self.p.wanted(j.get("neighbours", []))
        for pfx in sorted(set(have) - set(want)):
            self.s.run([self.p.c["fartctl"], "-s", self.p.c["socket"], "route", "del", pfx],
                       check=False)
            log("route %s removed" % pfx)
        for pfx, addr in sorted(want.items()):
            if have.get(pfx) == addr:
                continue
            r = self.s.run([self.p.c["fartctl"], "-s", self.p.c["socket"], "route", "add",
                            pfx, addr], check=False)
            if r.returncode == 0:
                log("route %s via %s" % (pfx, addr))
            else:
                log("route %s via %s: %s" % (pfx, addr, (r.stdout + r.stderr).strip()))
        return self.fartd_routes() or {}

    # the laptop on the USB link -----------------------------------------

    def leases(self):
        """The DHCP leases of the USB link in the management subnet
        (networkd), or the hosts of that subnet that the unit sees
        (networkd = no)."""
        p = self.p
        net = p.need_mgmt().network
        out = []
        if p.networkd:
            r = self.s.run(["networkctl", "status", "--json=short", p.usb], check=False)
            try:
                j = json.loads(r.stdout or "{}")
                for le in (j.get("DHCPServer") or {}).get("Leases") or []:
                    a = le.get("Address")
                    if isinstance(a, list) and len(a) == 4:
                        out.append(".".join(str(x) for x in a))
            except (ValueError, AttributeError):
                r = self.s.run(["networkctl", "status", "-n0", "--no-pager", p.usb],
                               check=False)
                m = re.search(r"Offered DHCP leases:((?:.*\n?)*)", r.stdout)
                if m:
                    out = re.findall(r"(\d+\.\d+\.\d+\.\d+) \(to ", m.group(1))
        else:
            r = self.s.run(["ip", "-4", "neigh", "show", "dev", p.usb], check=False)
            for line in r.stdout.splitlines():
                f = line.split()
                if f and "FAILED" not in f and "INCOMPLETE" not in f:
                    out.append(f[0])
        res = []
        for a in out:
            try:
                if ipaddress.ip_address(a) in net and a != p.unit_ip and a not in res:
                    res.append(a)
            except ValueError:
                pass
        return res

    def laptop_addr(self, leases):
        if self.p.laptop_conf != "auto":
            return self.p.laptop_conf
        if self.laptop in leases:
            return self.laptop
        return leases[0] if leases else (self.laptop or self.p.default_laptop())

    # set up and tear down -----------------------------------------------

    def sysctl(self, key, val):
        path = "/proc/sys/" + key.replace(".", "/")
        if key not in self.saved:
            self.saved[key] = self.s.read(path)
        self.s.write(path, val)

    def usb_check(self):
        """The permanent drop-in of the USB link: written when it is
        missing or wrong (an older install, a new station number). The
        laptop gets the route at its next lease."""
        if not self.p.networkd:
            return
        f = self.s.find_network_file(self.p.usb)
        if not f:
            log("warning: no .network file of %s: no route for the laptop" % self.p.usb)
            return
        path = usb_dropin_path(f)
        want = self.p.usb_dropin()
        if self.s.read_raw(path) == want:
            return
        self.s.write_atomic(path, want)
        self.s.run(["networkctl", "reload"], check=False)
        log("%s written: the laptop gets the route to %s at its next lease "
            "(a USB reconnect, or within 10 minutes)" % (path, self.p.link_net))

    def unreach(self, add):
        # More specific routes win: the subnets of the heard stations on
        # radio0. The rest of the link network is unreachable, so it never
        # goes out the default route.
        op = "replace" if add else "del"
        for net in self.p.link_nets:
            self.s.run(["ip", "route", op, "unreachable", str(net),
                        "metric", str(METRIC_UNREACH)], check=add)
        if self.p.v6:
            self.s.run(["ip", "-6", "route", op, "unreachable", str(self.p.net6),
                        "metric", str(METRIC_UNREACH)], check=add)

    def fw(self, add):
        tools = [("iptables", False)] + ([("ip6tables", True)] if self.p.v6 else [])
        for tool, v6 in tools:
            while self.s.run([tool, "-D", "FORWARD", "-j", CHAIN], check=False).returncode == 0:
                pass
            self.s.run([tool, "-F", CHAIN], check=False)
            self.s.run([tool, "-X", CHAIN], check=False)
            if not add:
                continue
            self.s.run([tool, "-N", CHAIN])
            for rule in self.p.fw_rules(v6):
                self.s.run([tool, "-A", CHAIN] + rule)
            self.s.run([tool, "-I", "FORWARD", "1", "-j", CHAIN])

    def nat(self, laptop):
        """The NAT chains for this laptop address (None: remove them)."""
        t = ["iptables", "-t", "nat"]
        for hook, chain in NAT_CHAINS:
            if laptop is None:
                while self.s.run(t + ["-D", hook, "-j", chain], check=False).returncode == 0:
                    pass
                self.s.run(t + ["-F", chain], check=False)
                self.s.run(t + ["-X", chain], check=False)
            else:
                if self.s.run(t + ["-F", chain], check=False).returncode != 0:
                    self.s.run(t + ["-N", chain])
                if self.s.run(t + ["-C", hook, "-j", chain], check=False).returncode != 0:
                    self.s.run(t + ["-I", hook, "1", "-j", chain])
        if laptop is None:
            self.laptop = None
            return
        for chain, rules in self.p.nat_rules(laptop).items():
            for rule in rules:
                self.s.run(t + ["-A", chain] + rule)
        if laptop != self.laptop:
            log("laptop %s on %s is %s on %s" % (laptop, self.p.usb, self.p.laptop_ip,
                                                 self.p.radio))
        self.laptop = laptop

    def laptop_follow(self, leases):
        """A new lease address (another laptop): the DNAT follows it."""
        a = self.laptop_addr(leases)
        if a != self.laptop:
            self.nat(a)

    def up(self):
        p = self.p
        p.need_mgmt()
        self.s.run(["mkdir", "-p", os.path.dirname(p.c["status"])])
        self.usb_check()
        # NAT and the firewall first, so no datagram is forwarded without
        # them (conntrack keeps the NAT of a flow for its life).
        self.nat(self.laptop_addr(self.leases()))
        if p.firewall:
            self.fw(True)
        self.unreach(True)
        self.sysctl("net.ipv4.ip_forward", "1")
        if p.v6:
            self.sysctl("net.ipv6.conf.all.forwarding", "1")
        self.s.write(os.path.join(os.path.dirname(p.c["status"]), "saved.json"),
                     json.dumps(self.saved))
        log("up: station %s, laptop %s on %s is %s%s" %
            (p.name, self.laptop, p.usb, p.laptop_ip,
             ", IPv6 %s" % p.laptop_net6() if p.v6 else ""))

    def down(self):
        r = self.fartd_routes()
        for pfx in sorted(r or {}):
            self.s.run([self.p.c["fartctl"], "-s", self.p.c["socket"], "route", "del", pfx],
                       check=False)
        for k, v in self.saved.items():
            try:
                self.s.write("/proc/sys/" + k.replace(".", "/"), v)
            except OSError as e:
                log("%s: %s" % (k, e))
        self.unreach(False)
        if self.p.firewall:
            self.fw(False)
        self.nat(None)
        log("down")

    # status -------------------------------------------------------------

    def write_status(self, state, routes, leases=None):
        p = self.p
        leases = leases or []
        st = {
            "state": state,
            "line": p.status_line(routes or {}, leases) if state == "up" else "LINK off",
            "station": p.n,
            "station_name": p.name,
            "radio": p.radio_ip,
            "usb_if": p.usb,
            "usb_addr": str(p.mgmt) if p.mgmt else None,
            "laptop": p.laptop_ip,
            "laptop_usb": self.laptop if state == "up" else None,
            "ipv6": str(p.laptop_net6()) if p.v6 else None,
            "charge": p.charge,
            "fartd": routes is not None,
            "routes": [{"prefix": k, "addr": v} for k, v in sorted((routes or {}).items())],
            "laptops": leases,
            "time": time.time(),
        }
        self.s.write_atomic(p.c["status"], json.dumps(st) + "\n")

    def loop(self):
        while not self.stop:
            try:
                node = self.node() if self.p.automatic else None
                if node is not None and node != self.p.n:
                    self.renumber(node)
                routes = self.sync()
            except LinkError as e:
                log(str(e))
                routes = None
            leases = []
            try:
                leases = self.leases()
                self.laptop_follow(leases)
            except LinkError as e:
                log(str(e))
            self.write_status("up", routes, leases)
            t = time.time() + self.p.poll_s
            while not self.stop and time.time() < t:
                time.sleep(0.1)


# ----------------------------------------------------------------- commands

def fartd_role(c, sysif, tries=50):
    """The role of fartd (status.role), or the one of fartd.ini and its
    includes while fartd does not answer. fartd starts with us."""
    for i in range(tries):
        r = sysif.run([c["fartctl"], "-s", c["socket"], "--json", "status"], check=False)
        try:
            role = json.loads(r.stdout or "{}")["status"]["role"]
            if role:
                return role
        except (ValueError, KeyError, TypeError):
            pass
        if i + 1 < tries:
            time.sleep(0.2)
    return ini_role(c["fartd_ini"])


def run_by_role(c, role, sysif):
    """The role client or hotspot: fartd connects the laptop itself. The
    status file says so, and the network stays as it is."""
    st = {"state": "role", "line": "LINK by role", "role": role, "time": time.time()}
    sysif.write_atomic(c["status"], json.dumps(st) + "\n")
    log("role %s: fartd connects the laptop, the link mode changes nothing" % role)
    return 0


def cmd_run(a, sysif=None):
    c = read_conf(a.conf)
    sysif = sysif or System()
    role = fartd_role(c, sysif)
    if role != "peer":
        return run_by_role(c, role, sysif)
    plan = Plan(c, mgmt_addrs(c["usb_if"]))
    link = Link(plan)
    if plan.automatic:
        # the address that fartd has, not the one fartd.ini suggests
        # (after a conflict it is another one). fartd starts with us.
        for _ in range(50):
            node = link.node()
            if node is not None:
                break
            time.sleep(0.2)
        if node is not None and node != plan.n:
            link.p = plan = Plan(c, mgmt_addrs(c["usb_if"]), node=node)

    def on_signal(sig, frm):
        link.stop = True
    for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        signal.signal(sig, on_signal)
    try:
        link.up()
        link.loop()
    finally:
        link.down()
        try:
            link.write_status("off", None)
        except OSError:
            pass
    return 0


def cmd_plan(a):
    c = read_conf(a.conf)
    p = Plan(c, mgmt_addrs(c["usb_if"]) if a.mgmt is None else a.mgmt)
    lap = p.default_laptop()
    print("station %s%s" % (p.name, " (node address, from fartd.ini)" if p.automatic else ""))
    print("radio0      %s" % p.radio_ip)
    print("USB unit    %s on %s (unchanged)" % (p.need_mgmt(), p.usb))
    print("USB laptop  its DHCP lease (%s), route %s via %s" %
          (lap, ", ".join(str(n) for n in p.link_nets), p.unit_ip))
    print("FART laptop %s (1:1 NAT to the lease address)" % p.laptop_ip)
    if p.v6:
        print("IPv6        unit %s, laptop SLAAC in %s, route %s (no NAT)" %
              (p.usb_addr6, p.laptop_net6(), p.net6))
    print("charger     %s" % ("charging allowed" if p.charge
                               else "high impedance requested (quiet lease)"))
    if p.networkd:
        print("\n--- networkd drop-in (%s, permanent)" % USB_DROPIN)
        print(p.usb_dropin(), end="")
    print("\n--- iptables -t nat (laptop %s)" % lap)
    for ch, rules in p.nat_rules(lap).items():
        for r in rules:
            print("-A %s %s" % (ch, " ".join(r)))
    if p.firewall:
        print("--- iptables")
        for r in p.fw_rules():
            print("-A %s %s" % (CHAIN, " ".join(r)))
        if p.v6:
            print("--- ip6tables")
            for r in p.fw_rules(True):
                print("-A %s %s" % (CHAIN, " ".join(r)))
    return 0


def cmd_usb_setup(a):
    """The permanent drop-in of the USB link. With --root (the installer
    tests, a dry run) the files of that tree, and no reload."""
    root = a.root or "/"
    conf = a.conf or os.path.join(root, CONF.lstrip("/"))
    c = read_conf(conf, strict=False)
    c["fartd_ini"] = a.fartd_ini or os.path.join(root, c["fartd_ini"].lstrip("/"))
    if not yes(c["networkd"]):
        print("fart-link: networkd = no in %s: no drop-in" % conf)
        return 0
    netfile, parsed = find_network_file(c["usb_if"], root)
    if not netfile:
        raise LinkError("no .network file for %s in %s" %
                        (c["usb_if"], ", ".join("/" + d for d in NETWORK_DIRS)))
    path = usb_dropin_path(netfile, root)
    shown = "/" + os.path.relpath(path, root)
    old = None
    try:
        with open(path) as f:
            old = f.read()
    except OSError:
        pass
    if a.remove:
        if old is None:
            return 0
        if a.dry_run:
            print("fart-link: would remove %s" % shown)
            return 0
        os.remove(path)
        try:
            os.rmdir(os.path.dirname(path))
        except OSError:
            pass
        print("fart-link: %s removed" % shown)
        if not a.root and not a.no_reload:
            subprocess.run(["networkctl", "reload"], check=False)
        return 0
    # The address of the unit: as usb0 has it now, else the .network file.
    live = [] if a.root else mgmt_addrs(c["usb_if"])
    plan = Plan(c, live, root=root)
    if plan.mgmt is None:
        plan = Plan(c, network_addrs(parsed), root=root)
    # A hotspot whose uplink is the laptop: the unit is the DHCP server of
    # the USB link, so its default route through the laptop comes from
    # here. The other roles have none.
    gw = None
    if (ini_role(c["fartd_ini"], root) == "hotspot" and
            ini_get_inc(c["fartd_ini"], "uplink", "interface", root) == plan.usb):
        gw = plan.default_laptop()
    want = plan.usb_dropin(gw)
    what = "route %s via %s%s" % (plan.link_net, plan.unit_ip,
                                  ", default route via %s" % gw if gw else "")
    if old == want:
        print("fart-link: %s up to date (%s)" % (shown, what))
        return 0
    if a.dry_run:
        print("fart-link: would write %s (%s)" % (shown, what))
        return 0
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path + ".tmp", "w") as f:
        f.write(want)
    os.chmod(path + ".tmp", 0o644)
    os.replace(path + ".tmp", path)
    print("fart-link: %s written (%s%s); the laptop gets the route at "
          "its next lease (a USB reconnect)" %
          (shown, what, ", IPv6 %s" % plan.laptop_net6() if plan.v6 else ""))
    if not a.root and not a.no_reload:
        subprocess.run(["networkctl", "reload"], check=False)
    return 0


def systemctl(*args):
    return subprocess.run(["systemctl"] + list(args)).returncode


QUIET = "fart-link-quiet.service"


def cmd_charger(a, run=None):
    """charge of link.conf for the link mode that runs. Returns the
    systemctl call made (None: the link mode is off)."""
    run = run or subprocess.run
    act = run(["systemctl", "is-active", TARGET], capture_output=True,
              text=True).stdout.strip()
    if act != "active":
        return None
    call = ["systemctl", "stop" if yes(read_conf(a.conf)["charge"]) else "start", QUIET]
    run(call)
    return call


def cmd_status(a):
    try:
        with open(a.status) as f:
            st = json.load(f)
    except (OSError, ValueError):
        st = {"state": "off"}
    act = subprocess.run(["systemctl", "is-active", TARGET], capture_output=True,
                         text=True).stdout.strip()
    quiet = subprocess.run(["systemctl", "is-active", "fart-link-quiet.service"],
                           capture_output=True, text=True).stdout.strip()
    if act != "active" and st.get("state") == "up":
        st["state"] = "stale"
    st["target"] = act
    st["quiet_lease"] = quiet
    if a.json:
        print(json.dumps(st))
        return 0
    if st.get("state") == "role":
        print("link mode   by role (%s): fartd connects the laptop" % st.get("role"))
        return 0
    print("link mode   %s (%s)" % (st.get("state"), act))
    if st.get("state") in ("up", "stale"):
        print("station     %s, unit %s on %s" %
              (st.get("station"), st.get("usb_addr"), st.get("usb_if")))
        print("laptop      %s on %s is %s on FART" %
              (st.get("laptop_usb"), st.get("usb_if"), st.get("laptop")))
        print("charger     %s, quiet lease %s" %
              ("charging allowed" if st.get("charge") else "high impedance requested", quiet))
        print("fartd       %s" % ("yes" if st.get("fartd") else "no"))
        for r in st.get("routes", []):
            print("route       %s via %s" % (r["prefix"], r["addr"]))
        print("leases      %s" % (" ".join(st.get("laptops", [])) or "-"))
        print("line        %s" % st.get("line"))
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(prog="fart-link", description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    for name in ("run", "plan", "want-quiet", "charger"):
        s = sub.add_parser(name)
        s.add_argument("-c", "--conf", default=CONF)
        if name == "plan":
            s.add_argument("--mgmt", nargs="*", default=None,
                           help="the addresses of the USB link (default: read)")
    s = sub.add_parser("usb-setup", help="the permanent networkd drop-in of the USB link")
    s.add_argument("-c", "--conf", default=None, help="link.conf (default: in ROOT)")
    s.add_argument("--fartd-ini", default=None, help="fartd.ini (default: of link.conf)")
    s.add_argument("--root", default=None, help="a tree in place of / (no reload)")
    s.add_argument("--remove", action="store_true")
    s.add_argument("--dry-run", action="store_true")
    s.add_argument("--no-reload", action="store_true")
    s = sub.add_parser("status")
    s.add_argument("--json", action="store_true")
    s.add_argument("--status", default=STATUS)
    for name in ("on", "off", "enable", "disable"):
        sub.add_parser(name)
    a = ap.parse_args(argv)
    try:
        if a.cmd == "run":
            return cmd_run(a)
        if a.cmd == "plan":
            return cmd_plan(a)
        if a.cmd == "usb-setup":
            return cmd_usb_setup(a)
        if a.cmd == "want-quiet":
            return 0 if not yes(read_conf(a.conf)["charge"]) else 1
        if a.cmd == "charger":
            cmd_charger(a)
            return 0
        if a.cmd == "status":
            return cmd_status(a)
        if a.cmd == "on":
            return systemctl("start", TARGET)
        if a.cmd == "off":
            return systemctl("stop", TARGET)
        if a.cmd == "enable":
            return systemctl("enable", "--now", TARGET)
        if a.cmd == "disable":
            return systemctl("disable", TARGET)
    except LinkError as e:
        print("fart-link: %s" % e, file=sys.stderr)
        return 1
    return 2


if __name__ == "__main__":
    sys.exit(main())
