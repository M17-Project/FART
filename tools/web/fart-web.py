#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
fart-web: the web UI of a FART station. Python 3 standard library only.

    fart-web [--listen ADDR:PORT] [--ctl SOCKET] [--etc DIR] [--static DIR]
             [--service UNIT] [--fartctl PATH] [--log FILE] [--allow-radio]

The same program runs on every board (the Raspberry Pi with the SX1255
HAT, the LinHT): the page finds out what the radio has from the fartd
answers (the TX power levels with their PA flags, the attenuators of the
radio section, the backend) and from /api/info, so nothing in it is
written for one board.

It serves the page (static/index.html with its files) and a small JSON
interface, which the page polls. The interface belongs to the page and
may change with any release; scripts use "fartctl --raw":

    GET  /api/state            status, transmitter, receiver, busy channel,
                               TX power, uplink, association, keys,
                               neighbours, the service and the last
                               restart of fart-web
    GET  /api/info             host name, version, network interfaces,
                               PHY profiles, what the restart does
    GET  /api/fields           the meaning of every field, from
                               "fartctl help" (empty without fartctl)
    GET  /api/spectrum?since=N the waterfall rows after row N
    GET  /api/read?cmd=WORD    the raw answer of one reading command
                               (READ_ONLY below)
    POST /api/cmd              {"cmd": "tx on"}: one control command of
                               fartd, from the list ALLOWED below
    GET  /api/config           the settings of the configuration files
    POST /api/config           change them and restart fartd under a
                               guard that puts the old files back when
                               fartd does not come back within 30 s
    GET  /api/log?n=N          the last N lines of the fartd journal
    GET  /api/file/NAME        fartd.ini, radio.ini, role.ini and the two
                               role-*.ini of the installer, as text
    GET  /api/rec              the I/Q recordings, /api/rec/NAME downloads
                               one
    POST /api/service          {"action": "restart" | "stop" | "start"}
    POST /api/ping             {"addr": "10.73.1.5", "count": 10}

The answers of fartd come from its control socket (the format of
"fartctl --raw"). The settings go to the files of the installer:
/etc/fart/radio.ini (carrier, correction, profile, receive gains, the
transmitter at the start) and /etc/fart/role.ini (role, network, the
forwarding between radio0 and the LAN), which fartd.ini includes at its
end, and the lines callsign and [auth] mode of fartd.ini itself. Keys of
radio.ini that fart-web does not set (for example [radio] backend and
[txpower] pa_allow, which the field UI of the LinHT writes) stay as they
are, so fart-web never opens the PA lock.

fart-web runs as root (it writes /etc/fart and restarts fartd), and it
has no login: anyone who reaches its port controls the transmitter. The
radio side is closed: fart-web drops every connection whose answers the
kernel would send through the radio interface ([net] tun_name of
fartd.ini, radio0 by default), so the stations of the radio network
cannot use the page, and only --allow-radio opens it to them. Keep it in
a trusted network, or let it listen on 127.0.0.1 only and put a web
server with TLS and a login in front of it (tools/web/README.md). It
listens on port 8017 by default, and a station that wants the page on
port 80 runs such a web server there. A POST
needs the header X-FART: 1, which a page of another site cannot send
without the consent of fart-web, so such a page cannot use the transmitter
through the operator's browser.
"""
import argparse
import json
import math
import os
import re
import shlex
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

REPLY_MAX = 65536
HERE = os.path.dirname(os.path.abspath(__file__))

# Who: a callsign, a key ID (16 hex digits) or a fingerprint (four groups
# of four, 19 characters).
WHO = r"[0-9A-Za-z/-]{1,24}"

# The first words of the control commands that the page may send, with a
# check of the arguments. Commands that write files at a path that the
# caller gives (iqtap, burstlog) or stop the station (quit) are not here.
ALLOWED = {
    "tx": r"(on|off)?",
    "txpower": r"(\d+|next)?",
    "freq": r"(\d{9}( -?\d{1,6})?|corr -?\d{1,6})?",
    "profile": r"(\d{1,2})?",
    "rxgain": r"\d{1,2} \d{1,2}",
    "atten": r"\d{1,2}(\.[05])? \d{1,2}(\.[05])?",
    "rx": r"(listen \d{1,2})?",
    "scan": r"(\d{9}|off)?",
    "trust": WHO + r"( hotspot)?",
    "replace": r"[0-9A-Za-z/.-]{1,16} " + WHO,
    "deny": WHO,
    "forget": WHO,
    "keys": r"(reload)?",
    "rec": r"(start( [0-9A-Za-z_-]{1,32})?|stop)?",
    "hello": r"(\d{3,6}|default)?",
    "traffic": r"(0x[0-9a-fA-F]{1,4},\d{1,4},\d{1,4}(,\d{1,6})?(,echo)?|off)",
    "network": r"([0-9A-Za-z_.-]{1,32}|any)?",
    "wake": r"",
    "txdc": r"",
    "txobs": r"",
    "carrier": r"(reset)?",
    "status": r"", "neighbours": r"", "mac": r"", "phy": r"",
    "timing": r"", "net": r"", "uplink": r"", "assoc": r"",
    "networks": r"", "auth": r"", "safety": r"", "radio": r"",
    "test": r"", "busy": r"", "profiles": r"", "address": r"",
    "route": r"", "all": r"", "agg": r"",
}

# Commands that only read: the raw command box of the page (GET
# /api/read) takes one of these words without arguments.
READ_ONLY = (
    "status", "neighbours", "mac", "phy", "timing", "net", "uplink", "assoc",
    "networks", "network", "auth", "keys", "wake", "monitor", "safety",
    "radio", "test", "all", "txpower", "tx", "busy", "rx", "rec", "scan",
    "profiles", "profile", "route", "address", "hello", "agg", "carrier",
    "txdc", "txobs", "dpd", "iqtap", "burstlog",
)

# The commands behind /api/state, one control socket query each.
STATE_CMDS = ("status", "tx", "rx", "busy", "txpower", "uplink", "safety",
              "auth", "neighbours", "keys", "radio", "rec", "assoc", "mac")

# The commands whose fields "fartctl help" describes for the tooltips.
HELP_CMDS = ("all", "txpower", "keys", "tx", "spectrum", "profiles")

FILES = ("fartd.ini", "radio.ini", "role.ini", "role-hotspot.ini", "role-client.ini")
FONT_FILES = ("LinHTField6x12.ttf", "font6x12-OFL.txt")
FONT_DIRS = (os.path.join(HERE, "..", "..", "docs", "style", "fonts", "linht"),)
CALLSIGN = re.compile(r"^[A-Z0-9]{1,3}[0-9][A-Z0-9]{0,4}(-[0-9]{1,2})?$")
NET_NAME = re.compile(r"^[0-9A-Za-z_.-]{1,32}$")
IFNAME = re.compile(r"^[0-9A-Za-z_.-]{1,15}$")
AUTH_MODES = ("off", "verify-if-known", "require")
BEACONS = ("silent", "silent-id", "periodic")
ROLES = ("peer", "client", "hotspot")
# the backends with an SX1255, whose stream rate follows the profile
SX1255_BACKENDS = ("alsa", "linht-hwd", "linht-m33")
GUARD_S = 30


# -- the control socket of fartd --------------------------------------------

def ctl_query(path, cmd, timeout=3.0):
    """The raw answer of fartd to one command; raises OSError."""
    s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    try:
        s.settimeout(timeout)
        s.connect(path)
        s.send(cmd.encode())
        return s.recv(REPLY_MAX).decode("utf-8", "replace")
    finally:
        s.close()


def num(v):
    """A decimal number when the text is one, else the text: node
    addresses (0x...) and long texts (keys, spectrum rows in hex) stay
    text."""
    if len(v) > 15:
        return v
    try:
        if re.fullmatch(r"-?\d+", v):
            return int(v)
        f = float(v)
        # nan and inf stay text: JSON has no such numbers
        return f if math.isfinite(f) else v
    except ValueError:
        return v


def parse(raw):
    """The answer as {"SECTION": {key: value}, "+TABLE": [{key: value}]},
    from "section.key=value" lines and "table key=value ..." rows as
    fartctl reads them. An answer "error: ..." gives {"error": ...}."""
    out = {}
    for line in raw.splitlines():
        if not line or line == "ok":
            continue
        if line.startswith("error:") or line.startswith("err "):
            out["error"] = line.partition(" ")[2].strip()
            continue
        head, _, rest = line.partition(" ")
        if "=" in head and "." in head.split("=", 1)[0]:
            k, _, v = line.partition("=")
            sec, _, key = k.partition(".")
            out.setdefault(sec, {})[key] = num(v)
        elif rest:
            row = {}
            for kv in rest.split(" "):
                k, eq, v = kv.partition("=")
                if eq:
                    row[k] = num(v)
            out.setdefault("+" + head, []).append(row)
    return out


def parse_help(text):
    """The field descriptions of "fartctl help" as {"section": {"": doc,
    key: [unit, doc]}, "+table": {...}}."""
    out, cur, key, buf, prev_blank = {}, None, None, [], False

    def flush():
        if cur is not None and buf:
            d = " ".join(buf)
            if key is None:
                cur[""] = (cur.get("", "") + " " + d).strip()
            else:
                cur[key][1] = d
        buf.clear()

    for line in text.splitlines():
        m = re.fullmatch(r"(section|table) (\w+)", line)
        if m:
            flush()
            name = ("+" if m.group(1) == "table" else "") + m.group(2)
            cur = out.setdefault(name, {})
            key, prev_blank = None, False
            continue
        if cur is None:
            continue
        if not line.strip():
            prev_blank = True
            continue
        m = re.fullmatch(r"  (\w+)(?:  \((.+)\))?", line)
        if prev_blank and m:
            flush()
            key = m.group(1)
            cur[key] = [m.group(2) or "", ""]
        elif line.startswith("  ") and not line.startswith("   ") and key is not None and prev_blank:
            # a line at the indent of the section text after a key: the
            # help of another command follows, which has no fields here
            flush()
            cur, key = None, None
        else:
            buf.append(line.strip())
        prev_blank = False
    flush()
    return out


# -- configuration files ----------------------------------------------------

def ini_get(text, section, key):
    """The last value of KEY in SECTION of an ini text, without its comment."""
    sec, val = "", None
    for line in text.splitlines():
        line = re.split(r"(^|\s)[#;]", line, maxsplit=1)[0].strip()
        m = re.fullmatch(r"\[([^]]+)\]", line)
        if m:
            sec = m.group(1).strip()
            continue
        if sec == section and "=" in line:
            k, _, v = line.partition("=")
            if k.strip() == key:
                val = v.strip()
    return val


def ini_set(text, section, key, value):
    """Replace the value of the first KEY line in SECTION and keep its
    comment. None when the line is missing."""
    lines = text.split("\n")
    sec = ""
    for i, line in enumerate(lines):
        m = re.match(r"\s*\[([^]]+)\]", line)
        if m:
            sec = m.group(1).strip()
            continue
        m = re.match(r"(\s*" + re.escape(key) + r"\s*=\s*)(.*?)(\s+[#;].*)?$", line)
        if sec == section and m:
            old = m.group(2)
            rest = m.group(3) or ""
            if rest:
                # keep the comment in its column when the value fits
                pad = len(old) - len(value) + len(rest) - len(rest.lstrip())
                rest = " " * max(1, pad) + rest.lstrip()
            lines[i] = m.group(1) + value + rest
            return "\n".join(lines)
    return None


def ini_put(text, section, key, value):
    """ini_set, or a new KEY line at the end of SECTION (a new section at
    the end of the text when it is missing)."""
    t = ini_set(text, section, key, value)
    if t is not None:
        return t
    lines = text.rstrip("\n").split("\n") if text.strip() else []
    sec, last = "", None
    for i, line in enumerate(lines):
        m = re.match(r"\s*\[([^]]+)\]", line)
        if m:
            sec = m.group(1).strip()
        if sec == section and line.strip() and not line.lstrip().startswith(("#", ";")):
            last = i
    if last is None:
        lines += ["[%s]" % section, "%s = %s" % (key, value)]
    else:
        lines.insert(last + 1, "%s = %s" % (key, value))
    return "\n".join(lines) + "\n"


def ini_del(text, section, key):
    """The text without the KEY lines of SECTION."""
    out, sec = [], ""
    for line in text.split("\n"):
        m = re.match(r"\s*\[([^]]+)\]", line)
        if m:
            sec = m.group(1).strip()
        elif sec == section and re.match(r"\s*" + re.escape(key) + r"\s*=", line):
            continue
        out.append(line)
    return "\n".join(out)


def read(path):
    try:
        with open(path, encoding="utf-8") as f:
            return f.read()
    except FileNotFoundError:
        return ""


def write_atomic(path, text, mode=0o644):
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        f.write(text)
        f.flush()
        os.fsync(f.fileno())
    os.chmod(tmp, mode)
    os.replace(tmp, path)


# The rate groups of the profiles: the rate selection of the MAC ([mac]
# rate) works inside the group of the start profile ([phy] profile), so the
# adaptive choice needs a start profile of one of them.
RATE_GROUPS = ((2, 6), (7, 13))


def rate_group_of(profile):
    """The rate group (first, last) that holds the profile, or None."""
    for lo, hi in RATE_GROUPS:
        if lo <= profile <= hi:
            return (lo, hi)
    return None


def rate_of_profile(p):
    """SX1255 stream rate and block length for a profile: 125 kS/s for
    the 25 kHz profiles 1 to 6, 250 kS/s for the 110 kHz profiles 7 to 13
    and 500 kS/s for the 350 kHz profiles 14 and 15."""
    return (125000, 64) if p <= 6 else (250000, 256) if p <= 13 else (500000, 256)


def ctl_cmd_with(base, rate=None, lna=None, pga=None):
    """ctl_cmd of fartd.ini with --rate (in kS/s), --lna and --pga
    replaced where they are given and present."""
    words = shlex.split(base)
    new = {"--rate": None if rate is None else str(rate // 1000),
           "--lna": None if lna is None else str(lna),
           "--pga": None if pga is None else str(pga)}
    out = []
    for i, w in enumerate(words):
        if i > 0 and words[i - 1] in new and new[words[i - 1]] is not None:
            out.append(new[words[i - 1]])
        else:
            out.append(w)
    return " ".join(shlex.quote(w) if re.search(r"[\s'\"]", w) else w for w in out)


def ctl_opts(cmd):
    """The numeric options of ctl_cmd: {"lna": 24, "pga": 24, "tx-min-hz": ...}."""
    words = shlex.split(cmd or "")
    g = {}
    for i, w in enumerate(words[:-1]):
        if w.startswith("--") and re.fullmatch(r"-?\d+(\.\d+)?", words[i + 1]):
            g[w[2:]] = float(words[i + 1]) if "." in words[i + 1] else int(words[i + 1])
    return g


def lan_interfaces():
    """The network interfaces of this host that may carry the forwarding,
    with their IPv4 addresses."""
    out = []
    try:
        names = sorted(os.listdir("/sys/class/net"))
    except OSError:
        return out
    addrs = {}
    try:
        r = subprocess.run(["ip", "-o", "-4", "addr", "show"], capture_output=True,
                           text=True, timeout=3)
        for line in r.stdout.splitlines():
            w = line.split()
            if len(w) > 3:
                addrs.setdefault(w[1], []).append(w[3])
    except (OSError, subprocess.TimeoutExpired):
        pass
    for n in names:
        # radio0 is the FART interface, and the links of containers and
        # virtual machines are no LAN
        if (n == "lo" or n.startswith(("radio", "veth", "docker", "virbr", "br-"))
                or not IFNAME.match(n)):
            continue
        up = read("/sys/class/net/%s/operstate" % n).strip()
        out.append({"name": n, "state": up or "unknown", "ipv4": addrs.get(n, [])})
    return out


def radio_ini_text(old, fartd, n, profiles=None):
    """The new radio.ini: the keys of the old file that fart-web does not
    set stay, and the radio keys of the stream rate (radio_rate,
    block_len, ctl_cmd) are there only when the profile or the gains
    differ from fartd.ini."""
    head = ("# Radio settings of the web UI (fart-web) or of the field UI.\n"
            "# /etc/fart/fartd.ini loads this file with \"include\" at its end:\n"
            "# the values here replace the ones of fartd.ini. Delete the file\n"
            "# to go back to fartd.ini.\n")
    body = "\n".join(line for line in old.split("\n") if not line.startswith("#"))
    t = head + body.strip("\n") + "\n" if body.strip() else head
    t = ini_put(t, "radio", "center_hz", str(n["center_hz"]))
    t = ini_put(t, "radio", "freq_corr_hz", str(n["freq_corr_hz"]))
    for k in ("radio_rate", "block_len", "ctl_cmd"):
        t = ini_del(t, "radio", k)
    backend = ini_get(old, "radio", "backend") or ini_get(fartd, "radio", "backend") or ""
    base = ini_get(fartd, "radio", "ctl_cmd") or ""
    opts = ctl_opts(base)
    rate_cfg = int(float(ini_get(fartd, "radio", "radio_rate") or 125000))
    rate, block = rate_of_profile(n["profile"])
    if profiles:
        sr = profiles.get(n["profile"])
        if sr:
            rate, block = (250000, 256) if sr > 125000 else (125000, 64)
    other_rate = backend in SX1255_BACKENDS and rate != rate_cfg
    gains = ("lna" in opts and "pga" in opts and
             (opts["lna"] != n["lna"] or opts["pga"] != n["pga"]))
    if other_rate or gains:
        if other_rate:
            t = ini_put(t, "radio", "radio_rate", str(rate))
            t = ini_put(t, "radio", "block_len", str(block))
        if base:
            t = ini_put(t, "radio", "ctl_cmd", ctl_cmd_with(
                base, rate if other_rate and "rate" in opts else None,
                n["lna"] if "lna" in opts else None, n["pga"] if "pga" in opts else None))
    t = ini_put(t, "phy", "profile", str(n["profile"]))
    if n.get("profile_mode") == "adaptive":
        t = ini_put(t, "mac", "rate", n.get("rate_adaptive") or "snr-v")
    else:
        t = ini_put(t, "mac", "rate", "fixed")
    t = ini_put(t, "safety", "tx_enable", "yes" if n["tx_at_start"] else "no")
    return t


def role_ini_text(etc, n):
    """The new role.ini, as the field UI of the LinHT writes it."""
    t = "# Written by fart-web (Settings, Role). The web UI and the field UI replace this file.\n"
    t += "[station]\nrole = %s\n" % n["role"]
    if n["role"] == "hotspot":
        t += ("include = %s/role-hotspot.ini\n[hotspot]\nnetwork_name = %s\n"
              "open = %s\nbeacon_mode = %s\n[uplink]\n" %
              (etc, n["network_name"], "yes" if n["open"] else "no", n["beacon_mode"]))
        if n["forward_if"] == "none":
            t += "interface = none\n"
        else:
            t += "interface = %s\nipv4 = %s\n" % (n["forward_if"], n["forward_mode"])
    elif n["role"] == "client":
        # both lines always: ipv4 = off replaces the NAT of the
        # role-client.ini of the LinHT, and fartd refuses NAT without an
        # interface
        t += ("include = %s/role-client.ini\n[client]\nnetwork = %s\n[lan]\n"
              "interface = %s\nipv4 = %s\n" %
              (etc, n["network"], n["forward_if"],
               "off" if n["forward_if"] == "none" else "nat"))
    return t


class Station:
    def __init__(self, args):
        self.ctl = args.ctl
        self.etc = args.etc
        self.service = args.service
        self.fartctl = args.fartctl
        self.fartd = args.fartd
        self.log_file = args.log
        # the files of /etc/fart: a save holds it from its check to the
        # start of the restart, the guard while it puts the old files back
        self.lock = threading.RLock()
        self.restart = {"state": "none"}
        self._svc = ("", 0.0)
        self._fields = None
        self._profiles = None

    def path(self, name):
        return os.path.join(self.etc, name)

    def radio_if(self):
        """The radio interface of fartd: [net] tun_name of fartd.ini."""
        return ini_get(read(self.path("fartd.ini")), "net", "tun_name") or "radio0"

    def query(self, cmd):
        return parse(ctl_query(self.ctl, cmd))

    def service_state(self):
        """systemctl is-active of fartd, at most once in 3 s."""
        v, t = self._svc
        if time.monotonic() - t > 3:
            try:
                v = subprocess.run(["systemctl", "is-active", self.service],
                                   capture_output=True, text=True, timeout=3).stdout.strip()
            except (OSError, subprocess.TimeoutExpired):
                v = "unknown"
            self._svc = (v, time.monotonic())
        return v

    def state(self):
        st: dict = {"time": time.time()}
        try:
            for c in STATE_CMDS:
                st.update(self.query(c))
            st.pop("error", None)
            st["running"] = True
        except OSError as e:
            st["running"] = False
            st["error"] = "fartd: %s" % (e.strerror or e)
        st["service"] = self.service_state()
        st["restart"] = self.restart
        return st

    def profiles(self):
        """{id: sample rate} of the profiles of fartd, kept once known."""
        if self._profiles is None:
            try:
                rows = self.query("profiles").get("+profile", [])
                if rows:
                    self._profiles = rows
            except OSError:
                pass
        return self._profiles or []

    def info(self):
        ver = read("/opt/fart/VERSION").strip()
        m = re.search(r"^version=(\S+)", ver, re.M)
        if m:
            ver = m.group(1)
        return {
            "host": socket.gethostname(),
            "version": ver,
            "interfaces": lan_interfaces(),
            "profiles": self.profiles(),
            "etc": self.etc,
            "service": self.service,
            "role_apply": os.access(self.fart_mode(), os.X_OK),
            "fields": bool(self.fartctl),
            "log": self.log_file or "journal",
        }

    def fields(self):
        if self._fields is None:
            out = {}
            if self.fartctl:
                for c in HELP_CMDS:
                    try:
                        r = subprocess.run([self.fartctl, "help", c], capture_output=True,
                                           text=True, timeout=5)
                    except (OSError, subprocess.TimeoutExpired):
                        break
                    for k, v in parse_help(r.stdout).items():
                        out.setdefault(k, {}).update(v)
            self._fields = out
        return self._fields

    # -- settings ---------------------------------------------------------

    def config(self):
        f = read(self.path("fartd.ini"))
        r = read(self.path("radio.ini"))
        role = read(self.path("role.ini"))

        def get(sec, key, default=None):
            v = ini_get(r, sec, key)
            if v is None:
                v = ini_get(f, sec, key)
            return v if v is not None else default

        role_name = ini_get(role, "station", "role") or ini_get(f, "station", "role") or "peer"

        def role_get(sec, key, default=None):
            """role.ini, else the role file of the installer that it
            includes, which holds the defaults of the role"""
            v = ini_get(role, sec, key)
            if v is None and role_name in ("hotspot", "client"):
                v = ini_get(read(self.path("role-%s.ini" % role_name)), sec, key)
            return v if v is not None else default

        opts = ctl_opts(get("radio", "ctl_cmd", ""))
        if role_name == "hotspot":
            fwd_if = role_get("uplink", "interface", "none")
        else:
            fwd_if = role_get("lan", "interface", "none") if role_name == "client" else "none"
        # the IPv4 mode of a hotspot uplink, also as the default for a
        # station that becomes a hotspot
        fwd_mode = (ini_get(role, "uplink", "ipv4") or
                    ini_get(read(self.path("role-hotspot.ini")), "uplink", "ipv4") or "routed")
        callsign = ini_get(f, "station", "callsign") or "N0CALL"
        # the profile choice: a fixed profile, or the rate selection of
        # the MAC inside the rate group of the start profile
        prof = (get("phy", "profile", "1") or "1").strip()
        rate = get("mac", "rate", "fixed")
        profile = int(prof) if prof.isdigit() and int(prof) > 0 else 1
        profile_mode = "fixed" if rate == "fixed" else "adaptive"
        names = [i["name"] for i in lan_interfaces()]
        return {
            "callsign": callsign,
            "auth_mode": ini_get(f, "auth", "mode") or "verify-if-known",
            "center_hz": int(float(get("radio", "center_hz", "433000000"))),
            "freq_corr_hz": int(float(get("radio", "freq_corr_hz", "0"))),
            "profile": profile,
            "profile_mode": profile_mode,
            "rate": rate,
            "lna": opts.get("lna", 24), "pga": opts.get("pga", 24),
            "gains": "lna" in opts and "pga" in opts,
            "tx_at_start": get("safety", "tx_enable", "no") == "yes",
            "tx_min_hz": opts.get("tx-min-hz"), "tx_max_hz": opts.get("tx-max-hz"),
            "backend": get("radio", "backend", ""),
            "pa_allow": get("txpower", "pa_allow", "no") == "yes",
            "role": role_name,
            "network_name": role_get("hotspot", "network_name") or callsign,
            "open": role_get("hotspot", "open") == "yes",
            "beacon_mode": role_get("hotspot", "beacon_mode") or "silent",
            "network": role_get("client", "network") or "any",
            "forward_if": fwd_if,
            "forward_mode": fwd_mode if fwd_mode in ("routed", "nat") else "routed",
            "interfaces": names,
        }

    def check(self, c):
        """The checked new settings and the list of errors."""
        old = self.config()
        n = dict(old)
        n.update({k: v for k, v in c.items() if k in old and k not in
                  ("interfaces", "gains", "tx_min_hz", "tx_max_hz", "backend", "pa_allow",
                   "rate")})
        err = []
        n["callsign"] = str(n["callsign"]).upper()
        if not CALLSIGN.match(n["callsign"]):
            err.append("callsign: letters and digits with one digit inside, "
                       "an SSID -0 to -99 may follow")
        if n["auth_mode"] not in AUTH_MODES:
            err.append("auth_mode: one of " + ", ".join(AUTH_MODES))
        try:
            for k in ("center_hz", "freq_corr_hz", "profile", "lna", "pga"):
                n[k] = int(n[k])
        except (TypeError, ValueError):
            err.append("a numeric field holds something that is not a number")
            return n, err
        for k in ("open", "tx_at_start"):
            n[k] = n[k] is True
        if n["profile_mode"] not in ("fixed", "adaptive"):
            err.append("profile_mode: fixed or adaptive")
        if n["profile_mode"] == "adaptive" and not rate_group_of(n["profile"]):
            err.append("profile: the adaptive choice starts on a profile of a rate group, " +
                       " or ".join("%d to %d" % g for g in RATE_GROUPS))
        n["rate_adaptive"] = old["rate"] if old["rate"] != "fixed" else "snr-v"
        if not 400000000 <= n["center_hz"] <= 510000000:
            err.append("center_hz: 400 to 510 MHz")
        if abs(n["freq_corr_hz"]) > 100000:
            err.append("freq_corr_hz: -100000 to 100000")
        if not 1 <= n["profile"] <= 15:
            err.append("profile: 1 to 15")
        if not 0 <= n["lna"] <= 48 or not 0 <= n["pga"] <= 30:
            err.append("gains: LNA 0 to 48 dB, PGA 0 to 30 dB")
        if n["role"] not in ROLES:
            err.append("role: one of " + ", ".join(ROLES))
        if not NET_NAME.match(str(n["network_name"])):
            err.append("network_name: 1 to 32 of A-Z a-z 0-9 _ . -")
        if n["network"] != "any" and not NET_NAME.match(str(n["network"])):
            err.append("network: any or a network name")
        if n["beacon_mode"] not in BEACONS:
            err.append("beacon_mode: one of " + ", ".join(BEACONS))
        ifs = old["interfaces"] + ([old["forward_if"]] if old["forward_if"] != "none" else [])
        if n["forward_if"] != "none" and n["forward_if"] not in ifs:
            err.append("forward_if: none or one of " + ", ".join(old["interfaces"]))
        if n["forward_mode"] not in ("routed", "nat"):
            err.append("forward_mode: routed or nat")
        if n["role"] == "peer":
            n["forward_if"] = "none"
        return n, err

    def new_files(self, n):
        """{name: text} of the three files for the settings N."""
        f = read(self.path("fartd.ini"))
        for sec, key, val in (("station", "callsign", n["callsign"]),
                              ("auth", "mode", n["auth_mode"])):
            t = ini_set(f, sec, key, val)
            if t is None:
                raise ValueError("fartd.ini has no line %s in [%s]" % (key, sec))
            f = t
        rates = {p.get("id"): p.get("sample_rate") for p in self.profiles()}
        radio = radio_ini_text(read(self.path("radio.ini")), f, n, rates)
        return {"fartd.ini": f, "radio.ini": radio, "role.ini": role_ini_text(self.etc, n)}

    def set_config(self, c):
        """Check and write the settings, then restart fartd under the
        guard. Returns (http status, answer)."""
        with self.lock:
            if self.restart.get("state") == "waiting":
                return 409, {"error": "a restart of fartd is still in progress"}
            n, err = self.check(c)
            if err:
                return 400, {"error": "; ".join(err)}
            try:
                files = self.new_files(n)
            except ValueError as e:
                return 400, {"error": str(e)}
            old = {k: read(self.path(k)) if os.path.exists(self.path(k)) else None
                   for k in files}
            for k, v in files.items():
                write_atomic(self.path(k), v)
            chk = self.check_config()
            if chk:
                self.put_back(old)
                return 400, {"error": "fartd refuses the new files, the old ones are back: " +
                             chk}
            role_changed = n["role"] != self.config_role(old.get("role.ini") or "")
            return self.restart_guarded(old, n["role"], role_changed)

    def config_role(self, text):
        return ini_get(text, "station", "role") or "peer"

    def put_back(self, old):
        with self.lock:
            for k, v in old.items():
                if v is None:
                    try:
                        os.unlink(self.path(k))
                    except FileNotFoundError:
                        pass
                else:
                    write_atomic(self.path(k), v)

    def check_config(self):
        """fartd --check-config of the new files: the error text, or ""."""
        if not self.fartd or not os.access(self.fartd, os.X_OK):
            return ""
        try:
            r = subprocess.run([self.fartd, "-c", self.path("fartd.ini"), "--check-config"],
                               capture_output=True, text=True, timeout=10)
        except (OSError, subprocess.TimeoutExpired) as e:
            return str(e)
        return "" if r.returncode == 0 else (r.stderr or r.stdout).strip()

    def fart_mode(self):
        return os.path.join(os.path.dirname(self.fartd or "/opt/fart/bin/fartd"), "fart-mode")

    def pid(self):
        try:
            return self.query("status").get("status", {}).get("pid")
        except OSError:
            return None

    def restart_guarded(self, old, role, role_changed):
        """Restart fartd and watch it for GUARD_S seconds in a thread:
        when it does not come back with a new process and the new role,
        the old files come back and fartd restarts again."""
        pid = self.pid()
        if role_changed and os.access(self.fart_mode(), os.X_OK):
            ok, e = self.run([self.fart_mode(), "role-apply"])
        else:
            ok, e = self.service_action("restart")
        if not ok:
            self.restart = {"state": "manual", "time": time.time(),
                            "error": e or "the restart did not start"}
            return 200, {"ok": True, "restart": self.restart,
                         "note": "files written, but fartd was not restarted: " + (e or "")}
        self.restart = {"state": "waiting", "time": time.time(), "role": role}
        threading.Thread(target=self.guard, args=(old, pid, role), daemon=True).start()
        return 200, {"ok": True, "restart": self.restart}

    def guard(self, old, pid, role):
        t0 = time.monotonic()
        while time.monotonic() - t0 < GUARD_S:
            time.sleep(1)
            try:
                s = self.query("status").get("status", {})
            except OSError:
                continue
            if s.get("pid") != pid and s.get("role") == role:
                self.restart = {"state": "done", "time": time.time(),
                                "after_s": round(time.monotonic() - t0)}
                return
        self.put_back(old)
        ok, e = self.service_action("restart")
        self.restart = {"state": "restored", "time": time.time(),
                        "error": self.last_error() or e or "fartd did not come back"}

    def last_error(self):
        lines = [x for x in self.log(80).splitlines() if re.search(r"error|fatal|cannot", x, re.I)]
        return lines[-1][-200:] if lines else ""

    def run(self, argv):
        try:
            r = subprocess.run(argv, capture_output=True, text=True, timeout=20)
        except (OSError, subprocess.TimeoutExpired) as e:
            return False, str(e)
        return r.returncode == 0, (r.stderr or r.stdout).strip()

    def service_action(self, action):
        return self.run(["systemctl", action, "--no-block", self.service])

    def log(self, n):
        if self.log_file:
            try:
                with open(self.log_file, "rb") as fh:
                    fh.seek(0, 2)
                    fh.seek(max(0, fh.tell() - 400 * n))
                    return "\n".join(fh.read().decode("utf-8", "replace").splitlines()[-n:])
            except OSError as e:
                return "cannot read %s: %s" % (self.log_file, e.strerror)
        try:
            r = subprocess.run(["journalctl", "-u", self.service, "-n", str(n),
                                "-o", "short-iso", "--no-pager"],
                               capture_output=True, text=True, timeout=10)
            return r.stdout or r.stderr
        except (OSError, subprocess.TimeoutExpired) as e:
            return "no journal: %s" % e


# -- HTTP ---------------------------------------------------------------------

TYPES = {".html": "text/html; charset=utf-8", ".js": "text/javascript",
         ".css": "text/css", ".ttf": "font/ttf", ".svg": "image/svg+xml",
         ".png": "image/png", ".txt": "text/plain; charset=utf-8"}


class Handler(BaseHTTPRequestHandler):
    server_version = "fart-web"
    st = None
    static = None

    def log_message(self, fmt, *a):
        if self.command == "POST":
            sys.stderr.write("fart-web: %s %s\n" % (self.address_string(), fmt % a))

    def send(self, code, body, ctype="application/json", cache=False):
        if not isinstance(body, (bytes, bytearray)):
            body = json.dumps(body).encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "max-age=3600" if cache else "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Referrer-Policy", "no-referrer")
        self.send_header("Content-Security-Policy",
                         "default-src 'self'; style-src 'self' 'unsafe-inline'; "
                         "frame-ancestors 'none'")
        self.end_headers()
        self.wfile.write(body)

    def body(self):
        n = int(self.headers.get("Content-Length") or 0)
        if n < 0 or n > 65536:
            raise ValueError("Content-Length: 0 to 65536")
        b = json.loads(self.rfile.read(n) or b"{}")
        if not isinstance(b, dict):
            raise ValueError("expected a JSON object")
        return b

    def do_GET(self):
        u = urllib.parse.urlsplit(self.path)
        q = urllib.parse.parse_qs(u.query)
        p = u.path
        try:
            if p == "/api/state":
                return self.send(200, self.st.state())
            if p == "/api/info":
                return self.send(200, self.st.info())
            if p == "/api/fields":
                return self.send(200, self.st.fields())
            if p == "/api/spectrum":
                since = int(q.get("since", ["0"])[0])
                raw = ctl_query(self.st.ctl, "spectrum %d" % since if since else "spectrum")
                out = parse(raw)
                out["rows"] = out.pop("+specrow", [])
                return self.send(200, out)
            if p == "/api/read":
                word = q.get("cmd", [""])[0].strip()
                if word not in READ_ONLY:
                    return self.send(400, {"error": "not a reading command: %s" % word[:40]})
                return self.send(200, ctl_query(self.st.ctl, word).encode(), TYPES[".txt"])
            if p == "/api/config":
                return self.send(200, self.st.config())
            if p == "/api/log":
                n = max(10, min(2000, int(q.get("n", ["200"])[0])))
                return self.send(200, self.st.log(n).encode(), TYPES[".txt"])
            if p.startswith("/api/file/"):
                name = p[len("/api/file/"):]
                if name not in FILES:
                    return self.send(404, {"error": "no such file"})
                return self.send(200, read(self.st.path(name)).encode(), TYPES[".txt"])
            if p == "/api/rec":
                return self.send(200, self.recordings())
            if p.startswith("/api/rec/"):
                return self.download(p[len("/api/rec/"):])
            return self.file(p)
        except (OSError, ValueError) as e:
            return self.send(503, {"error": str(e)})

    def do_POST(self):
        if self.headers.get("X-FART") != "1":
            return self.send(403, {"error": "the header X-FART: 1 is missing"})
        p = urllib.parse.urlsplit(self.path).path
        try:
            b = self.body()
            if p == "/api/cmd":
                cmd = " ".join(str(b.get("cmd", "")).split())
                word, _, args = cmd.partition(" ")
                rule = ALLOWED.get(word)
                if rule is None or not re.fullmatch(rule, args):
                    return self.send(400, {"error": "command not allowed: %s" % cmd[:60]})
                raw = ctl_query(self.st.ctl, cmd, timeout=10.0)
                out = parse(raw)
                out["raw"] = raw
                return self.send(200 if "error" not in out else 400, out)
            if p == "/api/config":
                code, out = self.st.set_config(b)
                return self.send(code, out)
            if p == "/api/service":
                a = b.get("action")
                if a not in ("restart", "stop", "start"):
                    return self.send(400, {"error": "action: restart, stop or start"})
                ok, e = self.st.service_action(a)
                return self.send(200 if ok else 500, {"ok": ok, "error": e})
            if p == "/api/ping":
                addr = str(b.get("addr", ""))
                count = max(1, min(100, int(b.get("count", 10))))
                if not re.fullmatch(r"[0-9.]{7,15}|[0-9a-fA-F:]{2,39}", addr):
                    return self.send(400, {"error": "addr: an IP address"})
                r = subprocess.run(["ping", "-c", str(count), "-i", "0.5", "-W", "3",
                                    "-I", "radio0", addr], capture_output=True, text=True,
                                   timeout=count * 4 + 10)
                return self.send(200, {"ok": r.returncode == 0, "text": r.stdout + r.stderr})
            return self.send(404, {"error": "no such call"})
        except (OSError, ValueError, subprocess.TimeoutExpired) as e:
            return self.send(503, {"error": str(e)})

    def file(self, p):
        if p == "/":
            p = "/index.html"
        name = os.path.normpath(urllib.parse.unquote(p)).lstrip("/")
        ext = os.path.splitext(name)[1]
        if name.startswith("..") or ext not in TYPES:
            return self.send(404, {"error": "not found"})
        path = os.path.join(self.static, name)
        if not os.path.isfile(path) and name in FONT_FILES:
            # the font of the LinHT display, from the source tree when
            # the installer has not copied it next to the page
            for d in FONT_DIRS:
                if os.path.isfile(os.path.join(d, name)):
                    path = os.path.join(d, name)
                    break
        if not os.path.isfile(path):
            return self.send(404, {"error": "not found"})
        with open(path, "rb") as f:
            return self.send(200, f.read(), TYPES[ext], cache=ext in (".ttf", ".svg", ".png"))

    def rec_dir(self):
        try:
            d = self.st.query("rec").get("rec", {}).get("dir")
            if d and d != "-":
                return d
        except OSError:
            pass
        return ini_get(read(self.st.path("fartd.ini")), "rec", "dir")

    def recordings(self):
        out = []
        d = self.rec_dir()
        if d and os.path.isdir(d):
            for n in sorted(os.listdir(d)):
                fp = os.path.join(d, n)
                if os.path.isfile(fp):
                    out.append({"name": n, "bytes": os.path.getsize(fp),
                                "time": os.path.getmtime(fp)})
        return {"dir": d, "files": out}

    def download(self, name):
        name = urllib.parse.unquote(name)
        d = self.rec_dir()
        if not re.fullmatch(r"[0-9A-Za-z_.-]{1,128}", name) or name.startswith(".") or not d:
            return self.send(404, {"error": "not found"})
        path = os.path.join(d, name)
        if not os.path.isfile(path):
            return self.send(404, {"error": "not found"})
        size = os.path.getsize(path)
        self.send_response(200)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Content-Length", str(size))
        self.send_header("Content-Disposition", 'attachment; filename="%s"' % name)
        self.end_headers()
        with open(path, "rb") as f:
            while True:
                b = f.read(1 << 16)
                if not b:
                    break
                self.wfile.write(b)


def find_fartctl():
    for p in (os.path.join(HERE, "fartctl"), shutil.which("fartctl"),
              os.path.join(HERE, "..", "..", "build", "tools", "fartctl", "fartctl")):
        if p and os.access(p, os.X_OK) and os.path.isfile(p):
            return os.path.abspath(p)
    return ""


DEFAULT_LISTEN = "0.0.0.0:8017"

# How long a verdict on one pair of addresses holds (Server below).
RADIO_CHECK_S = 10.0


def route_oif(peer, local):
    """The interface through which the kernel sends datagrams from the
    local address LOCAL to PEER, as "ip route get PEER from LOCAL" shows
    it, asked over rtnetlink. None when the kernel has no route or the
    question fails."""
    if peer.startswith("::ffff:") and "." in peer:
        peer = peer[7:]
    if local.startswith("::ffff:") and "." in local:
        local = local[7:]
    fam = socket.AF_INET6 if ":" in peer else socket.AF_INET
    try:
        dst = socket.inet_pton(fam, peer.split("%")[0])
        src = socket.inet_pton(fam, local.split("%")[0])
    except OSError:
        return None
    # nlmsghdr, rtmsg, RTA_DST (1), RTA_SRC (2); RTM_GETROUTE = 26,
    # NLM_F_REQUEST = 1
    attrs = (struct.pack("=HH", 4 + len(dst), 1) + dst +
             struct.pack("=HH", 4 + len(src), 2) + src)
    rtm = struct.pack("=BBBBBBBBI", fam, 8 * len(dst), 8 * len(src), 0, 0, 0, 0, 0, 0)
    msg = struct.pack("=IHHII", 16 + len(rtm) + len(attrs), 26, 1, 1, 0) + rtm + attrs
    try:
        with socket.socket(socket.AF_NETLINK, socket.SOCK_DGRAM, 0) as s:
            s.settimeout(1.0)
            s.sendto(msg, (0, 0))
            data = s.recv(8192)
    except OSError:
        return None
    off = 0
    while off + 16 <= len(data):
        ln, typ = struct.unpack_from("=IH", data, off)
        if ln < 16:
            break
        if typ == 24:  # RTM_NEWROUTE: the attributes after the rtmsg
            a = off + 16 + 12
            while a + 4 <= off + ln:
                alen, atyp = struct.unpack_from("=HH", data, a)
                if alen < 4:
                    break
                if atyp == 4 and alen >= 8:  # RTA_OIF
                    try:
                        return socket.if_indextoname(struct.unpack_from("=I", data, a + 4)[0])
                    except OSError:
                        return None
                a += (alen + 3) & ~3
        off += (ln + 3) & ~3
    return None


def over_radio(peer, local, radio):
    """True when a connection from PEER to the local address LOCAL runs
    over the radio interface RADIO: the kernel sends the answers through
    it. That covers a station of the radio network that sends to an
    address of the LAN side of this host, too. When RADIO exists and the
    route cannot be found, the answer is True as well."""
    if not IFNAME.match(radio or "") or not os.path.exists("/sys/class/net/" + radio):
        return False
    dev = route_oif(peer, local)
    return dev is None or dev == radio


class Server(ThreadingHTTPServer):
    """The HTTP server that drops the connections over the radio
    interface before it reads a byte of them. Checking the interface of
    the route back to the client works for every listen address and for
    addresses that come and go with the association, which binding to
    the LAN addresses would not."""
    daemon_threads = True
    allow_radio = False
    radio_if = staticmethod(lambda: "radio0")

    def __init__(self, *a, **kw):
        super().__init__(*a, **kw)
        self.verdicts = {}

    def verify_request(self, request, client_address):
        if self.allow_radio:
            return True
        try:
            local = request.getsockname()[0]
        except OSError:
            return False
        key = (client_address[0], local)
        now = time.monotonic()
        v = self.verdicts.get(key)
        if v is None or now - v[1] > RADIO_CHECK_S:
            radio = self.radio_if()
            ok = not over_radio(key[0], local, radio)
            if not ok and (v is None or v[0]):
                sys.stderr.write("fart-web: %s over %s refused (--allow-radio opens the "
                                 "radio side)\n" % (key[0], radio))
            if len(self.verdicts) > 256:
                self.verdicts.clear()
            v = self.verdicts[key] = (ok, now)
        return v[0]


def parse_args(argv=None):
    ap = argparse.ArgumentParser(description="FART web UI")
    ap.add_argument("--listen", default=DEFAULT_LISTEN,
                    help="ADDR:PORT, default %s" % DEFAULT_LISTEN)
    ap.add_argument("--ctl", default="/run/fart/fartd.ctl", help="control socket of fartd")
    ap.add_argument("--etc", default="/etc/fart", help="directory of the configuration")
    ap.add_argument("--static", default=os.path.join(HERE, "..", "share", "web"),
                    help="directory of index.html")
    ap.add_argument("--service", default="fartd.service", help="systemd unit of fartd")
    ap.add_argument("--fartctl", default=None,
                    help="fartctl for the field descriptions (default: next to "
                         "fart-web, then PATH, then the build of the source tree)")
    ap.add_argument("--fartd", default="/opt/fart/bin/fartd",
                    help="fartd for --check-config before a restart (skipped when missing)")
    ap.add_argument("--log", default=None,
                    help="log file of fartd to show instead of its journal")
    ap.add_argument("--allow-radio", action="store_true",
                    help="also answer the clients whose connection runs over the radio "
                         "interface ([net] tun_name), which anybody on the radio network "
                         "can then use to control this station")
    return ap.parse_args(argv)


def main():
    a = parse_args()
    if a.fartctl is None:
        a.fartctl = find_fartctl()
    host, _, port = a.listen.rpartition(":")
    st = Station(a)
    Handler.st = st
    Handler.static = os.path.abspath(a.static)
    srv = Server((host.strip("[]") or "0.0.0.0", int(port)), Handler)
    srv.allow_radio = a.allow_radio
    srv.radio_if = st.radio_if
    print("fart-web: http://%s:%s/ (fartd %s, static %s, fartctl %s, radio side %s)" %
          (host or "0.0.0.0", port, a.ctl, Handler.static, a.fartctl or "none",
           "open" if a.allow_radio else "closed"), flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
