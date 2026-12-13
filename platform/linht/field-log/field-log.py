#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
field-log: FART field test logger for the LinHT. Python 3 standard library
only. It runs next to fartd as fart-field-log.service (fart-field.target).

    field-log.py run [options]        the logger (the service runs this)
    field-log.py event TYPE [K=V...]  append one event to the current session
    field-log.py status               print /run/fart-field/status.json

Every period (default 5 s) the logger takes one sample:
  - fartd state over the control socket ("all": status, neighbours, MAC,
    PHY, test counters, the busy channel detector), the same data as
    "fartctl --json all";
  - the GNSS from the GNSS daemon linht-gnssd (fix, position, time,
    satellites, C/N0, health), D-Bus org.m17project.linht.Gnss1;
  - the battery from the charger daemon linht-chargerd (VBAT, IBAT, charge
    state, die temperature, state of charge, run time, learned capacity),
    D-Bus org.m17project.linht.Charger1;
  - the CPU temperature from the kernel thermal zone "cpu-thermal";
  - per-frame RX/TX records from the fartd monitor (UDP, optional).

Files, one directory per run (session):

  /var/lib/fart-field/<YYYYmmddTHHMMSSZ>-<CALLSIGN>/
      meta.json      session information, written once (tmp + rename)
      samples.jsonl  one JSON object per period, written by this logger
      frames.jsonl   one JSON object per monitor record (if the monitor is on)
      events.jsonl   events of other programs (the field UI, field-log event);
                     the logger creates it and never rewrites it
  /var/lib/fart-field/current -> the active session (symlink, atomic rename)
  /run/fart-field/status.json  current logger status for the field UI (tmp + rename)

status.json, one object, a missing value is null:

  {"time": "...", "session": "<dir>", "cpu_temp_c": 48.2,
   "battery": {"vbat_v": .., "ibat_a": .., "soc_pct": .., "charging": "...",
               "tdie_c": .., "state": "..."},
   "gnss": {"fix": bool, "lat": .., "lon": .., "alt_m": .., "sats": ..,
            "utc": "..."},
   "fartd": {"up": bool}}

Each "sample" line of samples.jsonl has the same "cpu_temp_c" at the top
level and the full charger reading in "battery" (with "tdie_c").

Power loss: every line goes to the file in one write() on an O_APPEND fd,
and the logger calls fsync() on samples.jsonl, frames.jsonl and
events.jsonl after each sample. A power cut loses at most the last period,
and at most the last line is cut; field-analyse.py skips a cut line.

D-Bus: the logger reads the properties of both daemons with "busctl
--system --json=short call ... GetAll" (standard library only, --busctl).
It never opens the receiver tty (/dev/ttyLP2 belongs to linht-gnssd) nor
the charger or its I2C bus. Without a daemon its reading is null and its
state is "no daemon". Raw NMEA, when wanted, comes from the socket of
linht-gnssd (/run/linht-gnssd/nmea.sock); "--gnss PATH" reads NMEA from a
file or that pty instead of D-Bus (replay, tests).

CPU temperature: see read_cpu_temp(). Read-only, from sysfs.
"""
import argparse
import calendar
import datetime
import errno
import fcntl
import json
import math
import os
import select
import shutil
import signal
import socket
import struct
import subprocess
import sys
import termios
import time

DEF_DIR = "/var/lib/fart-field"
DEF_RUN = "/run/fart-field"
DEF_CTL = "/run/fart/fartd.ctl"
DEF_GNSS = "dbus"
DEF_INI = "/etc/fart/fartd.ini"
DEF_THERMAL = "/sys/class/thermal"
FSYNC_EVERY_SAMPLE = True

# --------------------------------------------------------------- helpers


def utc_iso(t=None):
    t = time.time() if t is None else t
    return datetime.datetime.fromtimestamp(t, datetime.timezone.utc).strftime(
        "%Y-%m-%dT%H:%M:%S.%f")[:-3] + "Z"


def write_atomic(path, text):
    """Write a small file with tmp + fsync + rename."""
    tmp = "%s.tmp.%d" % (path, os.getpid())
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC | os.O_CLOEXEC, 0o644)
    try:
        os.write(fd, text.encode())
        os.fsync(fd)
    finally:
        os.close(fd)
    os.replace(tmp, path)


def append_line(fd, obj):
    """One JSON line in one write() (O_APPEND: lines of different writers
    do not mix)."""
    data = (json.dumps(obj, separators=(",", ":"), allow_nan=False,
                       default=str) + "\n").encode()
    os.write(fd, data)


def clean(v):
    """JSON has no NaN: map it to None, recursively."""
    if isinstance(v, float) and not math.isfinite(v):
        return None
    if isinstance(v, dict):
        return {k: clean(x) for k, x in v.items()}
    if isinstance(v, list):
        return [clean(x) for x in v]
    return v


# ------------------------------------------------------------------ NMEA


def nmea_checksum_ok(line):
    """True for '$...*HH' with a correct XOR checksum."""
    line = line.strip()
    if not line.startswith("$") or "*" not in line:
        return False
    body, _, cs = line[1:].rpartition("*")
    if len(cs) != 2:
        return False
    x = 0
    for ch in body.encode("ascii", "replace"):
        x ^= ch
    try:
        return x == int(cs, 16)
    except ValueError:
        return False


def nmea_coord(value, hemi):
    """'4807.038','N' -> 48.1173. None if empty or invalid."""
    if not value or hemi not in ("N", "S", "E", "W"):
        return None
    try:
        raw = float(value)
    except ValueError:
        return None
    deg = int(raw // 100)
    minutes = raw - deg * 100
    if raw < 0 or minutes >= 60:
        return None
    v = deg + minutes / 60.0
    if v > (90 if hemi in ("N", "S") else 180):
        return None
    return -v if hemi in ("S", "W") else v


def _num(s, conv=float):
    try:
        return conv(s)
    except (TypeError, ValueError):
        return None


def nmea_time(s):
    """'123519.00' -> (12, 35, 19.0) or None."""
    if not s or len(s) < 6:
        return None
    try:
        return int(s[0:2]), int(s[2:4]), float(s[4:])
    except ValueError:
        return None


def parse_nmea(line):
    """Parse one NMEA sentence. Returns a dict for GGA and RMC (any talker:
    GP, GN, GL, GA, GB, BD), None for other or invalid sentences."""
    if not nmea_checksum_ok(line):
        return None
    body = line.strip()[1:].rpartition("*")[0]
    f = body.split(",")
    if len(f[0]) != 5:
        return None
    kind = f[0][2:]
    if kind == "GGA" and len(f) >= 10:
        q = _num(f[6], int)
        lat, lon = nmea_coord(f[2], f[3]), nmea_coord(f[4], f[5])
        fix = bool(q) and lat is not None and lon is not None
        return {"type": "GGA", "time": nmea_time(f[1]), "fix": fix,
                "quality": q, "lat": lat if fix else None,
                "lon": lon if fix else None, "sats": _num(f[7], int),
                "hdop": _num(f[8]), "alt_m": _num(f[9]) if fix else None}
    if kind == "RMC" and len(f) >= 10:
        valid = f[2] == "A"
        lat, lon = nmea_coord(f[3], f[4]), nmea_coord(f[5], f[6])
        date = None
        if len(f[9]) == 6 and f[9].isdigit():
            yy = int(f[9][4:6])
            date = (yy + (2000 if yy < 80 else 1900), int(f[9][2:4]), int(f[9][0:2]))
        knots = _num(f[7])
        return {"type": "RMC", "time": nmea_time(f[1]), "date": date,
                "fix": valid and lat is not None and lon is not None,
                "lat": lat if valid else None, "lon": lon if valid else None,
                "speed_mps": knots * 0.514444 if knots is not None else None,
                "course_deg": _num(f[8])}
    return None


def rmc_utc(rmc):
    """UTC as a POSIX timestamp from an RMC dict with date and time, or None."""
    if not rmc or not rmc.get("date") or not rmc.get("time"):
        return None
    (y, mo, d), (h, mi, s) = rmc["date"], rmc["time"]
    try:
        dt = datetime.datetime(y, mo, d, h, mi, int(s), int((s % 1) * 1e6),
                               tzinfo=datetime.timezone.utc)
    except ValueError:
        return None
    return dt.timestamp()


class Gnss:
    """Passive LG77L reader. Never writes to the receiver."""

    RETRY_S = 10.0
    STALE_S = 5.0

    def __init__(self, path, baud=9600):
        self.path, self.baud = path, baud
        self.fd = None
        self.saved = None
        self.buf = b""
        self.state = "off" if path in (None, "", "none") else "closed"
        self.next_try = 0.0
        self.gga = self.rmc = None
        self.t_gga = self.t_rmc = 0.0
        self.sentences = self.bad = 0

    def try_open(self, now):
        if self.state == "off" or self.fd is not None or now < self.next_try:
            return
        self.next_try = now + self.RETRY_S
        try:
            fd = os.open(self.path, os.O_RDONLY | os.O_NOCTTY | os.O_NONBLOCK |
                         os.O_CLOEXEC)
        except OSError as e:
            self.state = "absent" if e.errno == errno.ENOENT else "error: %s" % e.strerror
            return
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            os.close(fd)
            self.state = "busy"   # gnss-status or another logger reads it
            return
        if os.isatty(fd):
            try:
                self.saved = termios.tcgetattr(fd)
                a = termios.tcgetattr(fd)
                a[0] = 0                                   # iflag: raw
                a[1] = 0                                   # oflag
                a[2] = termios.CS8 | termios.CLOCAL | termios.CREAD
                a[3] = 0                                   # lflag: no echo, no canon
                a[4] = a[5] = getattr(termios, "B%d" % self.baud)
                a[6][termios.VMIN] = a[6][termios.VTIME] = 0
                termios.tcsetattr(fd, termios.TCSANOW, a)
            except termios.error as e:
                os.close(fd)
                self.state = "error: %s" % e
                return
        self.fd = fd
        self.state = "open"

    def close(self):
        if self.fd is None:
            return
        if self.saved is not None:
            try:
                termios.tcsetattr(self.fd, termios.TCSANOW, self.saved)
            except termios.error:
                pass
        os.close(self.fd)
        self.fd = None
        self.saved = None

    def on_readable(self, now):
        try:
            data = os.read(self.fd, 4096)
        except BlockingIOError:
            return
        except OSError as e:
            self.state = "error: %s" % e.strerror
            self.close()
            return
        if not data:
            if not os.isatty(self.fd):   # replay file: end
                self.state = "eof"
                self.close()
            return
        self.feed(data, now)

    def feed(self, data, now):
        self.buf = (self.buf + data)[-8192:]
        while b"\n" in self.buf:
            raw, self.buf = self.buf.split(b"\n", 1)
            line = raw.decode("ascii", "replace").strip()
            if not line.startswith("$"):
                continue
            s = parse_nmea(line)
            if s is None:
                if not nmea_checksum_ok(line):
                    self.bad += 1
                continue
            self.sentences += 1
            if s["type"] == "GGA":
                self.gga, self.t_gga = s, now
            else:
                self.rmc, self.t_rmc = s, now

    def snapshot(self, now):
        gga = self.gga if now - self.t_gga <= self.STALE_S else None
        rmc = self.rmc if now - self.t_rmc <= self.STALE_S else None
        fix = bool((gga and gga["fix"]) or (rmc and rmc["fix"]))
        src = gga if gga and gga["fix"] else rmc if rmc and rmc["fix"] else None
        utc = rmc_utc(rmc)
        return {
            "fix": fix,
            "lat": round(src["lat"], 7) if src else None,
            "lon": round(src["lon"], 7) if src else None,
            "alt_m": gga["alt_m"] if gga and gga["fix"] else None,
            "sats": gga["sats"] if gga else None,
            "hdop": gga["hdop"] if gga else None,
            "speed_mps": rmc["speed_mps"] if rmc and rmc["fix"] else None,
            "utc": utc_iso(utc) if utc else None,
            "utc_ts": utc,
            "age_s": round(now - self.t_rmc, 2) if rmc else None,
            "state": self.state,
            "sentences": self.sentences,
            "bad_checksum": self.bad,
        }


# --------------------------------------------------------------- charger
#
# The BQ25792 charger belongs to linht-chargerd (LinHT-utils, branch
# linht-chargerd). The daemon is the only program that touches the chip;
# the logger never opens /dev/i2c-2. It reads all D-Bus properties of
# org.m17project.linht.Charger1 with busctl (bus_getall(), NaN as null).
# Without the daemon on the bus the battery reading is null and the state
# says "no daemon".

# ChargeStatus of the daemon -> the CHG_STAT names of the older logger,
# so that the field UI and old analyses read the same words.
CHARGE_TEXT = {"not-charging": "not charging", "trickle": "trickle",
               "precharge": "precharge", "fast": "fast charge",
               "taper": "taper charge", "top-off": "top-off", "done": "done"}

# Daemon property -> key of the battery reading. The older keys first.
CHARGER_KEYS = (
    ("BatteryVoltage", "vbat_v", 3), ("BatteryCurrent", "ibat_a", 3),
    ("UsbVoltage", "vbus_v", 3), ("UsbCurrent", "ibus_a", 3),
    ("SystemVoltage", "vsys_v", 3), ("DieTemperature", "tdie_c", 1),
    ("StateOfChargeSource", "soc_source", None),
    ("State", "state", None), ("ChargeStatus", "charge_status", None),
    ("Quiet", "quiet", None), ("QuietHolders", "quiet_holders", None),
    ("QuietBlockedReason", "quiet_blocked", None),
    ("BatteryPower", "pbat_w", 3), ("BatteryPowerAvg1m", "pbat_avg1m_w", 3),
    ("BatteryPowerAvg10m", "pbat_avg10m_w", 3),
    ("BatteryPowerAvg60m", "pbat_avg60m_w", 3),
    ("EnergyRemainingWh", "energy_wh", 3),
    ("RunTimeRemainingSec", "run_time_s", None),
    ("TimeToFullSec", "time_to_full_s", None),
    ("OnBatterySec", "on_battery_s", None),
    ("CapacityLearnedWh", "capacity_learned_wh", 3),
    ("CapacityReliable", "capacity_reliable", None),
    ("StateOfHealthPercent", "soh_pct", 1),
    ("EquivalentCycles", "cycles", 3), ("Faults", "faults", None),
    ("MeasurementAgeSec", "adc_age_s", 1),
)


def _cnum(v, nd):
    if isinstance(v, bool) or not isinstance(v, (int, float)):
        return v
    if isinstance(v, float) and not math.isfinite(v):
        return None
    return round(v, nd) if nd is not None else v


def charger_reading(d):
    """Battery reading of the logger from the JSON of the daemon."""
    b = {key: _cnum(d.get(prop), nd) for prop, key, nd in CHARGER_KEYS}
    state, chg = b["state"], b["charge_status"]
    if state in ("charging", "full", "full-hold"):
        charging = CHARGE_TEXT.get(chg, chg)
        if state != "charging":
            charging = "done"
    elif state:
        charging = "not charging (%s)" % state
    else:
        charging = None
    b["charging"] = charging
    b["power_good"] = d.get("UsbPresent")
    soc = _cnum(d.get("StateOfChargePercent"), 1)
    b["soc_pct"] = round(soc) if isinstance(soc, (int, float)) else None
    return b


def bus_getall(busctl, name, path, timeout=3.0):
    """All properties of one D-Bus object (interface = name) as a dict,
    through "busctl --json=short". None when the name is not on the bus
    or busctl fails. A D-Bus NaN comes as null and stays None."""
    try:
        p = subprocess.run([busctl, "--system", "--json=short", "call", name, path,
                            "org.freedesktop.DBus.Properties", "GetAll", "s", name],
                           stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                           stderr=subprocess.DEVNULL, timeout=timeout, check=False)
        if p.returncode != 0:
            return None
        d = json.loads(p.stdout.decode("utf-8", "replace") or "{}")
        props = d["data"][0]
        return {k: v.get("data") if isinstance(v, dict) else v for k, v in props.items()}
    except (OSError, ValueError, KeyError, IndexError, TypeError, AttributeError,
            subprocess.SubprocessError):
        return None


CHARGER_BUS = ("org.m17project.linht.Charger1", "/org/m17project/linht/Charger1")
GNSS_BUS = ("org.m17project.linht.Gnss1", "/org/m17project/linht/Gnss1")


class Charger:
    """Reads linht-chargerd over D-Bus (busctl). No I2C."""

    def __init__(self, busctl="busctl", timeout=3.0):
        self.cmd = None if busctl in (None, "", "none") else find_command(busctl)
        self.timeout = timeout
        self.state = "off" if busctl in (None, "", "none") else "unknown"
        self.told = None

    def _say(self, state):
        if state != self.told:
            sys.stderr.write("field-log: charger: %s\n" % state)
            self.told = state

    def sample(self, now=None):
        if self.state == "off":
            return None
        d = bus_getall(self.cmd, *CHARGER_BUS, timeout=self.timeout) if self.cmd else None
        if not d or p_failed(d):
            self.state = "no daemon"
            self._say(self.state)
            return None
        self.state = "daemon"
        self._say("daemon on D-Bus")
        return charger_reading(d)

    def close(self):
        pass


def iso_ts(s):
    """Epoch seconds of an ISO 8601 UTC time ("2026-11-20T08:15:30.000Z"),
    or None."""
    if not s:
        return None
    try:
        t = s.rstrip("Z").replace("T", " ")
        frac = 0.0
        if "." in t:
            t, f = t.split(".", 1)
            frac = float("0." + f) if f.isdigit() else 0.0
        return calendar.timegm(time.strptime(t, "%Y-%m-%d %H:%M:%S")) + frac
    except (ValueError, OverflowError):
        return None


def _rnd(v, nd):
    if isinstance(v, bool) or not isinstance(v, (int, float)):
        return None if v is None else v
    if isinstance(v, float) and not math.isfinite(v):
        return None
    return round(v, nd)


def gnss_reading(d, state):
    """The GNSS reading of a sample from the properties of linht-gnssd. The
    keys of the NMEA reader (Gnss.snapshot()) first, then the ones that
    only the daemon has (C/N0, satellites in view, health)."""
    valid = bool(d.get("Valid"))
    utc = d.get("UtcTime") if d.get("TimeValid") else None
    return {
        "fix": valid,
        "lat": _rnd(d.get("Latitude"), 7) if valid else None,
        "lon": _rnd(d.get("Longitude"), 7) if valid else None,
        "alt_m": _rnd(d.get("Altitude"), 1) if valid else None,
        "sats": d.get("SatellitesUsed"),
        "hdop": _rnd(d.get("Hdop"), 2),
        "speed_mps": _rnd(d.get("Speed"), 2) if valid else None,
        "utc": utc or None,
        "utc_ts": iso_ts(utc),
        "age_s": _rnd(d.get("DataAgeSec"), 2),
        "state": state,
        "sentences": d.get("Sentences"),
        "bad_checksum": d.get("ChecksumErrors"),
        "fix_type": d.get("Fix"),
        "health": d.get("Health"),
        "sats_view": d.get("SatellitesInView"),
        "sats_tracked": d.get("SatellitesTracked"),
        "cno_best": _rnd(d.get("CnoBest"), 1),
        "cno_mean": _rnd(d.get("CnoMean"), 1),
        "pdop": _rnd(d.get("Pdop"), 2),
    }


class GnssBus:
    """Reads linht-gnssd over D-Bus (busctl). Never opens the tty."""

    fd = None

    def __init__(self, busctl="busctl", timeout=3.0):
        self.cmd = None if busctl in (None, "", "none") else find_command(busctl)
        self.timeout = timeout
        self.state = "unknown"

    def try_open(self, now):
        pass

    def on_readable(self, now):
        pass

    def snapshot(self, now):
        d = bus_getall(self.cmd, *GNSS_BUS, timeout=self.timeout) if self.cmd else None
        if not d or "Fix" not in d:
            self.state = "no daemon"
            return gnss_reading({}, self.state)
        self.state = "daemon"
        return gnss_reading(d, self.state)

    def close(self):
        pass


def find_command(cmd):
    """The command on PATH, else in /usr/local/bin or /usr/bin (a shell
    over ssh often has no /usr/local/bin on PATH), else as given."""
    if os.sep in cmd:
        return cmd
    found = shutil.which(cmd)
    if found:
        return found
    for d in ("/usr/local/bin", "/usr/bin"):
        path = os.path.join(d, cmd)
        if os.access(path, os.X_OK):
            return path
    return cmd


def p_failed(d):
    return not isinstance(d, dict) or "error" in d or "BatteryVoltage" not in d


# ------------------------------------------------------- CPU temperature
#
# Linux thermal sysfs: <base>/thermal_zone<N>/type is the zone name and
# <base>/thermal_zone<N>/temp is the temperature in millidegrees Celsius.
# On the LinHT (i.MX93) the CPU zone has the type "cpu-thermal".


def find_cpu_zone(base=DEF_THERMAL):
    """Path of the "temp" file of the CPU thermal zone: the zone with the
    type "cpu-thermal", else thermal_zone0. None if there is no zone."""
    try:
        zones = [z for z in os.listdir(base) if z.startswith("thermal_zone")
                 and z[12:].isdigit()]
    except OSError:
        return None
    for z in sorted(zones, key=lambda z: int(z[12:])):
        try:
            with open(os.path.join(base, z, "type")) as f:
                if f.read().strip() == "cpu-thermal":
                    return os.path.join(base, z, "temp")
        except OSError:
            pass
    if "thermal_zone0" in zones:
        return os.path.join(base, "thermal_zone0", "temp")
    return None


def read_cpu_temp(base=DEF_THERMAL):
    """CPU temperature in degrees Celsius, one decimal, or None. "base" is
    the thermal sysfs directory; None, "" or "none" switches it off."""
    if base in (None, "", "none"):
        return None
    path = find_cpu_zone(base)
    if path is None:
        return None
    try:
        with open(path) as f:
            return round(int(f.read().strip()) / 1000.0, 1)
    except (OSError, ValueError):
        return None


# ------------------------------------------------------- fartd control


def parse_ctl_reply(text):
    """fartd answer -> dict like fartctl --json: sections of key=value and
    lists of rows ("neighbours", "peers")."""
    lines = text.split("\n")
    if not lines or not lines[0].startswith("ok"):
        raise ValueError(text.strip()[:200])
    out = {}

    def val(s):
        if s in ("nan", "-nan", "-"):
            return None
        if s.startswith(("0x", "0X")):
            return s
        try:
            return int(s)
        except ValueError:
            pass
        try:
            v = float(s)
            return v if math.isfinite(v) else None
        except ValueError:
            return s
    for ln in lines[1:]:
        if not ln:
            continue
        sp, eq = ln.find(" "), ln.find("=")
        if sp > 0 and (eq < 0 or sp < eq):
            row = {}
            for w in ln[sp + 1:].split(" "):
                if "=" in w:
                    k, v = w.split("=", 1)
                    row[k] = val(v)
            out.setdefault(ln[:sp] + "s", []).append(row)
            continue
        dot = ln.find(".")
        if eq < 0 or dot < 0 or dot > eq:
            continue
        out.setdefault(ln[:dot], {})[ln[dot + 1:eq]] = val(ln[eq + 1:])
    return out


def fartd_query(path, cmd="all", timeout=2.0):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET | socket.SOCK_CLOEXEC)
    s.settimeout(timeout)
    try:
        s.connect(path)
        s.send(cmd.encode())
        data = s.recv(65536)
    finally:
        s.close()
    return parse_ctl_reply(data.decode("utf-8", "replace"))


# ------------------------------------------------------ monitor records

MON_HDR = struct.Struct("<4sBBBBHHHHIIQQQffff")   # 64 bytes, fart/monitor.h
FRAME_TYPES = {0: "DATA", 1: "ACK", 2: "RTS", 3: "CTS", 4: "HELLO", 5: "BEACON",
               6: "JOIN", 7: "ACCEPT", 8: "LEAVE"}


def parse_monitor(data):
    """One monitor datagram -> dict, or None. Layout: include/fart/monitor.h."""
    if len(data) < MON_HDR.size:
        return None
    (magic, ver, hlen, direction, phy, flags, station, mlen, _r, seq, rate,
     start, end, tns, rssi, snr, evm, cfo) = MON_HDR.unpack_from(data)
    if magic != b"FART" or hlen < MON_HDR.size or len(data) < hlen:
        return None
    mpdu = data[hlen:hlen + mlen]
    rec = {"t": round(tns / 1e9, 6), "dir": "tx" if direction else "rx",
           "phy": phy, "crc_ok": bool(flags & 1), "station": station,
           "seq": seq, "len": mlen,
           "dur_s": round((end - start) / rate, 6) if rate else None,
           "rssi_dbfs": rssi if flags & 2 else None,
           "snr_db": snr if flags & 4 else None,
           "evm_db": evm if flags & 8 else None,
           "cfo_hz": cfo if flags & 16 else None}
    if len(mpdu) >= 10:
        vt, ff, _net, dst, src = struct.unpack_from("<BBHHH", mpdu)
        rec.update(type=FRAME_TYPES.get(vt & 31, str(vt & 31)), src=src, dst=dst,
                   retry=bool(ff & 1))
    return clean({k: (round(v, 2) if isinstance(v, float) and k != "t" else v)
                  for k, v in rec.items()})


# ----------------------------------------------------------- the logger


def read_callsign(ini):
    try:
        with open(ini) as f:
            sec = ""
            for ln in f:
                ln = ln.split("#", 1)[0].strip()
                if ln.startswith("["):
                    sec = ln.strip("[]").strip()
                elif sec == "station" and "=" in ln:
                    k, v = (x.strip() for x in ln.split("=", 1))
                    if k == "callsign" and v:
                        return v
    except OSError:
        pass
    return None


def safe_name(s):
    return "".join(c if c.isalnum() or c in "-_." else "_" for c in s)[:32] or "NOCALL"


class Session:
    def __init__(self, base, callsign, meta):
        os.makedirs(base, exist_ok=True)
        t = time.time()
        name = "%s-%s" % (time.strftime("%Y%m%dT%H%M%SZ", time.gmtime(t)),
                          safe_name(callsign))
        self.dir = os.path.join(base, name)
        os.makedirs(self.dir, exist_ok=False)
        flags = os.O_WRONLY | os.O_CREAT | os.O_APPEND | os.O_CLOEXEC
        self.samples = os.open(os.path.join(self.dir, "samples.jsonl"), flags, 0o644)
        self.frames = None
        self.frames_path = os.path.join(self.dir, "frames.jsonl")
        # events.jsonl: created here, appended by others, never rewritten.
        ev = os.path.join(self.dir, "events.jsonl")
        os.close(os.open(ev, flags, 0o666))
        os.chmod(ev, 0o666)          # the GUI may run as another user
        self.events_ro = os.open(ev, os.O_RDONLY | os.O_CLOEXEC)
        meta = dict(meta, session=name, start_utc=utc_iso(t), callsign=callsign)
        write_atomic(os.path.join(self.dir, "meta.json"), json.dumps(meta, indent=1) + "\n")
        link_tmp = os.path.join(base, ".current.%d" % os.getpid())
        try:
            os.unlink(link_tmp)
        except FileNotFoundError:
            pass
        os.symlink(name, link_tmp)
        os.replace(link_tmp, os.path.join(base, "current"))
        self.fsync_dir(base)
        self.fsync_dir(self.dir)

    @staticmethod
    def fsync_dir(path):
        fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)

    def frame(self, rec):
        if self.frames is None:
            self.frames = os.open(self.frames_path, os.O_WRONLY | os.O_CREAT |
                                  os.O_APPEND | os.O_CLOEXEC, 0o644)
        append_line(self.frames, rec)

    def sample(self, rec):
        append_line(self.samples, rec)
        if FSYNC_EVERY_SAMPLE:
            for fd in (self.samples, self.frames, self.events_ro):
                if fd is not None:
                    os.fsync(fd)

    def close(self):
        for fd in (self.samples, self.frames, self.events_ro):
            if fd is not None:
                os.fsync(fd)
                os.close(fd)
        self.samples = self.frames = self.events_ro = None


class Agg:
    """Per-source statistics of the monitor RX records of one period."""

    def __init__(self):
        self.d = {}

    def add(self, r):
        if r.get("dir") != "rx":
            return
        k = "0x%04x" % r["src"] if "src" in r else "?"
        a = self.d.setdefault(k, {"n": 0, "crc_bad": 0, "retry": 0, "rssi": [],
                                  "snr": [], "evm": [], "cfo": []})
        a["n"] += 1
        if not r["crc_ok"]:
            a["crc_bad"] += 1
            return
        if r.get("retry"):
            a["retry"] += 1
        for k2, f in (("rssi", "rssi_dbfs"), ("snr", "snr_db"), ("evm", "evm_db"),
                      ("cfo", "cfo_hz")):
            if r.get(f) is not None:
                a[k2].append(r[f])

    def flush(self):
        out = {}
        for k, a in self.d.items():
            o = {"n": a["n"], "crc_bad": a["crc_bad"], "retry": a["retry"]}
            for k2 in ("rssi", "snr", "evm", "cfo"):
                v = a[k2]
                o[k2 + "_mean"] = round(sum(v) / len(v), 2) if v else None
                o[k2 + "_min"] = round(min(v), 2) if v else None
            out[k] = o
        self.d = {}
        return out


STOP = False


# Keys of the charger reading that go to status.json.
STATUS_BATTERY = ("vbat_v", "ibat_a", "soc_pct", "charging", "tdie_c", "state")


def _stop(sig, frm):
    global STOP
    STOP = True


def run(args):
    callsign = args.callsign or read_callsign(args.ini)
    fartd = None
    if not callsign:
        try:
            fartd = fartd_query(args.socket, "status")
            callsign = fartd.get("status", {}).get("callsign")
        except (OSError, ValueError):
            pass
    callsign = callsign or "NOCALL"
    meta = {"tool": "field-log", "format": 1, "period_s": args.period,
            "gnss_device": args.gnss, "fartd_socket": args.socket,
            "monitor": args.monitor, "station_label": args.label,
            "fsync": "after every sample", "charger": "dbus" if args.busctl != "none"
            else "none"}
    sess = Session(args.dir, callsign, meta)
    os.makedirs(args.run_dir, exist_ok=True)
    status_path = os.path.join(args.run_dir, "status.json")
    signal.signal(signal.SIGTERM, _stop)
    signal.signal(signal.SIGINT, _stop)

    if args.gnss == "dbus":
        gnss = GnssBus("none" if args.busctl == "none" else args.busctl)
    else:
        gnss = Gnss(args.gnss)                # NMEA file or pty, or none
    bat = Charger(args.busctl)
    mon = fwd = None
    fwd_addr = None
    if args.monitor != "none":
        host, _, port = args.monitor.rpartition(":")
        try:
            mon = socket.socket(socket.AF_INET, socket.SOCK_DGRAM | socket.SOCK_CLOEXEC)
            mon.bind((host or "127.0.0.1", int(port)))
            mon.setblocking(False)
        except (OSError, ValueError) as e:
            sys.stderr.write("field-log: monitor %s: %s (continuing without)\n" %
                             (args.monitor, e))
            mon = None
        if mon and args.forward:
            h, _, p = args.forward.rpartition(":")
            fwd_addr = (h or "127.0.0.1", int(p))
            fwd = socket.socket(socket.AF_INET, socket.SOCK_DGRAM | socket.SOCK_CLOEXEC)
    agg = Agg()
    sess.sample({"type": "start", "t": round(time.time(), 3), "utc": utc_iso(),
                 "callsign": callsign})
    sys.stderr.write("field-log: session %s\n" % sess.dir)
    next_t = time.monotonic()
    n = 0
    try:
        while not STOP:
            now = time.monotonic()
            gnss.try_open(now)
            fds = [x for x in (gnss.fd, mon.fileno() if mon else None) if x is not None]
            timeout = max(0.0, next_t - now)
            try:
                r, _, _ = select.select(fds, [], [], timeout)
            except InterruptedError:
                continue
            now = time.monotonic()
            if gnss.fd is not None and gnss.fd in r:
                gnss.on_readable(now)
            if mon and mon.fileno() in r:
                for _ in range(256):
                    try:
                        data = mon.recv(8192)
                    except BlockingIOError:
                        break
                    if fwd:
                        try:
                            fwd.sendto(data, fwd_addr)
                        except OSError:
                            pass
                    rec = parse_monitor(data)
                    if rec:
                        sess.frame(rec)
                        agg.add(rec)
            if now < next_t:
                continue
            next_t += args.period
            if next_t < now:
                next_t = now + args.period
            t = time.time()
            try:
                fartd, ferr = fartd_query(args.socket, "all"), None
            except (OSError, ValueError) as e:
                fartd, ferr = None, str(e)
            g = gnss.snapshot(now)
            b = bat.sample(now)
            cpu = read_cpu_temp(args.thermal)
            rec = {"type": "sample", "n": n, "t": round(t, 3), "utc": utc_iso(t),
                   "mono": round(now, 3), "cpu_temp_c": cpu, "gnss": g, "battery": b,
                   "battery_state": bat.state, "fartd_up": fartd is not None,
                   "fartd": fartd, "fartd_error": ferr, "rx": agg.flush()}
            sess.sample(clean(rec))
            n += 1
            st = {"time": utc_iso(t), "session": sess.dir, "cpu_temp_c": cpu,
                  "battery": {k: b[k] if b else None for k in STATUS_BATTERY},
                  "gnss": {k: g[k] for k in ("fix", "lat", "lon", "alt_m", "sats", "utc")},
                  "fartd": {"up": fartd is not None}}
            if not b:
                st["battery"]["state"] = bat.state
            try:
                write_atomic(status_path, json.dumps(clean(st)) + "\n")
            except OSError as e:
                sys.stderr.write("field-log: %s: %s\n" % (status_path, e))
            if args.count and n >= args.count:
                break
    finally:
        sess.sample({"type": "stop", "t": round(time.time(), 3), "utc": utc_iso(),
                     "samples": n})
        sess.close()
        gnss.close()
        bat.close()
    return 0


def event(args):
    path = os.path.join(args.dir, "current", "events.jsonl")
    obj = {"time": utc_iso(), "src": args.src, "type": args.type}
    for kv in args.kv:
        if "=" not in kv:
            sys.stderr.write("field-log: expected KEY=VALUE, got %r\n" % kv)
            return 2
        k, v = kv.split("=", 1)
        try:
            v = json.loads(v)
        except ValueError:
            pass
        obj[k] = v
    line = (json.dumps(obj, separators=(",", ":")) + "\n").encode()
    if len(line) >= 4096:
        sys.stderr.write("field-log: event longer than 4 KiB\n")
        return 2
    fd = os.open(path, os.O_WRONLY | os.O_APPEND | os.O_CLOEXEC)   # no O_CREAT
    try:
        os.write(fd, line)
        os.fsync(fd)
    finally:
        os.close(fd)
    return 0


def status(args):
    try:
        with open(os.path.join(args.run_dir, "status.json")) as f:
            sys.stdout.write(f.read())
    except OSError as e:
        sys.stderr.write("field-log: %s\n" % e)
        return 1
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(prog="field-log", description="FART field test logger")
    ap.add_argument("--dir", default=DEF_DIR, help="session base directory (%(default)s)")
    ap.add_argument("--run-dir", default=DEF_RUN, help="status directory (%(default)s)")
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("run", help="run the logger")
    r.add_argument("--period", type=float, default=5.0, help="sample period, s")
    r.add_argument("--count", type=int, default=0, help="stop after N samples (tests)")
    r.add_argument("--socket", default=DEF_CTL, help="fartd control socket")
    r.add_argument("--ini", default=DEF_INI, help="fartd.ini, for the callsign")
    r.add_argument("--callsign", help="callsign for the session name")
    r.add_argument("--label", help="free text, stored in meta.json")
    r.add_argument("--gnss", default=DEF_GNSS,
                   help="dbus (linht-gnssd, default), none, or an NMEA file or pty")
    r.add_argument("--busctl", default="busctl",
                   help="busctl, for the properties of linht-chargerd and "
                        "linht-gnssd on the system bus; 'none' = no D-Bus")
    r.add_argument("--thermal", default=DEF_THERMAL,
                   help="thermal sysfs directory for the CPU temperature "
                        "(%(default)s); 'none'")
    r.add_argument("--monitor", default="127.0.0.1:17017",
                   help="UDP address of the fartd monitor; 'none'")
    r.add_argument("--forward", metavar="HOST:PORT",
                   help="copy monitor datagrams on (for Wireshark)")
    e = sub.add_parser("event", help="append an event to current/events.jsonl")
    e.add_argument("--src", default="cli")
    e.add_argument("type")
    e.add_argument("kv", nargs="*", metavar="KEY=VALUE")
    sub.add_parser("status", help="print status.json")
    args = ap.parse_args(argv)
    try:
        return {"run": run, "event": event, "status": status}[args.cmd](args)
    except OSError as ex:
        sys.stderr.write("field-log: %s\n" % ex)
        return 1


if __name__ == "__main__":
    sys.exit(main())
