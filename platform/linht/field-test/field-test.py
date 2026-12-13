#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
fart-field-test: unattended two-unit field test of FART on two LinHT
handhelds. Python 3 standard library only. The field UI starts it as
fart-field-test@quick|full|all.service; see the operator's manual, chapter
"The field test".

    fart-field-test run --schedule quick|full|all [options]
    fart-field-test plan [--schedule quick|full|all] [--pa yes|no]
    fart-field-test pa-allow yes|no          (edits the config file)
    fart-field-test safe-exit                (ExecStopPost of the unit)
    fart-field-test status

Each unit runs the same program. The runner owns fartd for the test: it
starts its own fartd with an ini made from /etc/fart/fartd.ini for each
step (profile, TX level), on the control socket of the idle station, so
the UI and the field logger keep working.

1. Wait: fartd on profile 1, MAC HELLO every wait_hello_s, the TX level
   in turn through all allowed levels (bench, then the PA levels with the
   interlock). The RX starts at full sensitivity and reduces its gain
   only for frames or energy that are too strong (ScanState). A
   neighbour with an IPv4 address gets a "hello" over UDP (radio0, port
   17030). With CALLER and LISTENER selected, the caller leads the run as A
   and the listener receives until it hears the caller. Without those
   roles, the unit that has waited longer is the leader A, and the node
   address decides a tie. Every message
   has its TX level and the TX level changes of its sender of the last
   30 s: once a later message covers the start of its frame (no MAC
   repeat), the receiver knows the level the frame left at, turns the
   RSSI into the path estimate x of that direction (the samples must
   agree), and reports the SNR it hears each level at (hs).
2. A sends the plan (run id, schedule, PA permission of both), B accepts.
   From now on each unit sends its control traffic at one level: the
   lowest the peer reports hearing with ctl_margin_db of margin, the
   strongest allowed one when in doubt, one level up after ctl_raise_s
   without an answer. B measures its clock offset to A (NTP-like, lowest
   round trip; without an answer from the clock of A in its messages). A makes
   the level plan from x of both directions: levels too strong for the
   receiver even at the largest gain reduction, or too weak to link, are
   skipped; each other step runs with the RX gain reduction that puts the
   bursts at rx_target_dbfs (corrected in the link check of the step).
3. Steps: each profile at each level, grouped by level, with the most
   robust profile first. A sends "next"
   (step, start time), both restart fartd, find each other ("shello"),
   A sends "go", both run the same timeline of tests: noise, ping, PER
   (broadcast), goodput. B sends its summary; A merges the verdict.
4. A unit that loses the peer goes back to profile 1 at the control level;
   the checkpoint continues there. No answer in lost_s: "peer lost".
5. After a complete run with roles, the caller ends its session and the
   listener returns to listening for the next caller. Without roles both
   units end. The summary stays on the screen.

PA interlock: a PA step runs only when /etc/fart/field-test.conf has
pa_allow = yes, the operator confirmed the antenna in the UI (file
RUN/antenna, written just before the start), and the peer reports the
same. Only the ini of such a step allows the PA (pa_allow, CAL yes on the
PA levels, --pa-allow of the helper). PA levels above pa_max_drive (default -20.5 dB of drive) are left out
of the run; the limit is never above -18.5 dB.

Frequency and backend: the carrier, the correction and the radio backend
of fartd.ini, or of the file that its "include" line loads
(/etc/fart/radio.ini, SET of the field UI). Only these three values are
taken from that file; the runner sets the profile and the levels itself.
The backend linht-m33 runs the radio at 125 kS/s only: the plan skips
the profiles 7 to 13 when either unit uses it. The whole signal of each profile
must be inside band_min_hz ... band_max_hz (the helper gets this range).

Files: STATE/<run id>-<host>/ (meta.json, events.jsonl, steps.jsonl,
battery.jsonl, frames-<step>.jsonl, fartd-<step>.ini/.log, iq/, summary.json),
STATE/session-<start>-<host>.jsonl, RUN/status.json and RUN/results.txt
for the UI. STATE = /var/lib/fart-ftest, RUN = /run/fart-ftest.
"""
import argparse
import datetime
import hashlib
import json
import math
import os
import re
import shutil
import signal
import socket
import statistics
import struct
import subprocess
import sys
import threading
import time
import traceback
import zlib

VERSION = "1"
SCHED_VERSION = 1
DEF_CONF = "/etc/fart/field-test.conf"
DEF_INI = "/etc/fart/fartd.ini"
DEF_STATE = "/var/lib/fart-ftest"
DEF_RUN = "/run/fart-ftest"
DEF_CTL = "/run/fart/fartd.ctl"
DEF_FARTD = "/opt/fart/bin/fartd"
DEF_LOGGER_STATUS = "/run/fart-field/status.json"
DEF_GITREV = "/opt/fart/share/field-test/gitrev"
DEF_UI_CONF = "/var/lib/fart-field/ui.conf"

# The speaker level of the field UI (field-ui/src/radio.h, FU_SPEAKER_*
# and FU_SOUND_PEAK; platform/linht/tests/test_field_test.py compares
# them): a fixed speaker path, the samples scaled by the volume of SET.
SPEAKER_DRIVER = 1        # 'Speaker Driver' gain step, 0 .. 3
SPEAKER_ANALOG = 127      # 'Speaker Analog', 127 = 0 dB
SOUND_PEAK = 0.6          # sample peak at volume 100 %, of full scale
UI_VOLUME_DEFAULT = 60    # the volume of the UI without ui.conf

# Profiles: name, PHY sample rate, family, airtime model from
# "fart-phytest profiles" (t256: s for 256 bytes; net1500: bit/s), and the
# SNR in dB below which a failure is reported as "low SNR" (rough: about
# 3 dB above the 1 % PER point of the profile).
PROFILES = {
    1: ("gmsk-25k-r34", 62500, "p1", 0.14006, 15442, 7),
    2: ("qpsk-25k-r34", 62500, "25k", 0.07850, 28781, 8),
    3: ("qam16-25k-r12", 62500, "25k", 0.06074, 38154, 11),
    4: ("qam16-25k-r34", 62500, "25k", 0.04312, 56518, 15),
    5: ("qam64-25k-r34", 62500, "25k", 0.03131, 83241, 21),
    6: ("qam256-25k-r34", 62500, "25k", 0.02541, 109059, 27),
    7: ("qpsk-110k-r12", 250000, "110k", 0.02370, 92704, 6),
    8: ("qpsk-110k-r34", 250000, "110k", 0.01636, 138147, 8),
    9: ("qam16-110k-r12", 250000, "110k", 0.01266, 183139, 11),
    10: ("qam16-110k-r34", 250000, "110k", 0.00898, 271272, 15),
    11: ("qam64-110k-r34", 250000, "110k", 0.00652, 399521, 21),
    12: ("qam64-110k-r56", 250000, "110k", 0.00602, 441436, 22),
    13: ("qam256-110k-r34", 250000, "110k", 0.00530, 523469, 27),
}
# Levels by their power: two without the PA (it leaks through the GRF5604
# in shutdown; there is no path around it), the others with it. The PA
# levels are calibrated: measured within 0.6 dB of the label
# at 438.1 MHz (field-test.conf).
LEVEL_SHORT = {"bench": "bench", "bench3": "b+3", "bench6": "b+6", "bench9": "b+9",
               "pa_50mw": "50mW", "pa_100mw": "100mW", "pa_500mw": "500mW", "pa_1w": "1W",
               "pa_2w": "2W", "pa_3w": "3W"}
LEVEL_NAMES = ("bench", "bench3", "bench6", "bench9", "pa_50mw", "pa_100mw", "pa_500mw",
               "pa_1w", "pa_2w", "pa_3w")
# Drive limit of the PA levels: the default of pa_max_drive, and the
# highest value it takes. Above -20.5 dB, RF from PA bursts can cause
# ghost key presses on the LinHT Rev C (the UI drops keys around the
# bursts).
PA_DRIVE_MAX = -20.5
PA_DRIVE_HARD = -18.5
# 99 % bandwidth of the profiles (fartd "profiles"), Hz: the signal must
# stay inside the band.
PROFILE_BW = {1: 21484.0, 2: 22330.0, 3: 22330.0, 4: 22330.0, 5: 22330.0,
              6: 22330.0, 7: 110290.0, 8: 110290.0, 9: 110290.0, 10: 110290.0,
              11: 110290.0, 12: 110290.0, 13: 110290.0}
BENCH_LEVEL = (0, -7.5, -9)          # pa, mixer, dac of the bench level

CONF_DEFAULTS = {
    "pa_allow": "no",
    "level_bench": "est:0:-7.5:-9",
    "level_bench3": "est:0:-7.5:-6",
    "level_bench6": "est:0:-7.5:-3",
    "level_bench9": "est:0:-7.5:0",
    "level_pa_50mw": "17.0:1:-27.5:-9",
    "level_pa_100mw": "20.0:1:-23.5:-9",
    "level_pa_500mw": "27.0:1:-17.5:-9",
    "level_pa_1w": "30.0:1:-17.5:-6",
    "level_pa_2w": "33.0:1:-11.5:-9",
    "level_pa_3w": "34.8:1:-9.5:-9",
    "levels_order": "bench, bench9, pa_50mw, pa_100mw, pa_500mw, pa_1w, pa_2w, pa_3w",
    "pa_max_drive": "-20.5",
    "band_min_hz": "430000000",
    "band_max_hz": "440000000",
    "quick_profiles": "1, 2, 4, 8, 11",
    "full_profiles": "1, 2, 3, 4, 7, 8, 9, 10, 11",
    "all_profiles": "1, 2, 3, 4, 7, 8, 9, 10, 11",
    "skip_rule": "yes",
    "wait_hello_s": "3",
    "scan_rx_db": "0, 35",
    "scan_rx_s": "15",
    "scan_hold_s": "30",
    "rx_target_dbfs": "-25",
    "rx_max_reduction_db": "100",
    "rx_strong_dbfs": "-10",
    "rx_overload_dbfs": "-3",
    "rx_energy_dbfs": "-6",
    "rx_correct_db": "8",
    "weak_margin_db": "10",
    "plan_max_levels": "0",
    "budget_quick_s": "300",
    "budget_full_s": "900",
    "budget_all_s": "0",
    "sound_card": "0",
    "sound_device": "plughw:0,0",
    "wait_max_h": "10",
    "call_tries": "3",
    "answer_tries": "3",
    "answer_s": "120",
    "rx_bad_dbfs": "-10",
    "clip_extra_db": "6",
    "link_timeout_s": "20",
    "lost_s": "180",
    "max_failed_runs": "3",
    "control_level": "auto",
    "ctl_margin_db": "12",
    "ctl_raise_s": "6",
    "iq_format": "sc16",
    "iq_budget_mb": "1000",
    "min_free_gb": "4",
    "vbat_min": "6.8",
    "soc_min": "10",
    "vbat_start_min": "7.0",
    "sag_max": "0.8",
    "port": "17030",
    "mon_port": "17018",
}


MSG_MAX = 1200      # bytes of a control message: one MPDU, no IP fragments
VD_PAGE = 8         # verdicts per message
# What the unit does, for the screen (13 characters). "checkpoint" was the
# exchange between two blocks: the start of the next block and the
# results of the last one go over the control channel (TX blinks).
DISPLAY = {"checkpoint": "syncing", "fallback": "searching", "plan": "planning",
           "restart": "starting", "link check": "finding peer", "level": "next level"}


def msg_data(kw):
    """A control message as bytes. The SNR report (hs) and the TX level
    changes (tch) are optional: they are left out, in this order, of a
    message that would not fit in one MPDU with them."""
    data = json.dumps(clean(kw), separators=(",", ":")).encode()
    for key in ("hs", "tch"):
        if len(data) <= MSG_MAX or key not in kw:
            continue
        kw = dict(kw)
        del kw[key]
        data = json.dumps(clean(kw), separators=(",", ":")).encode()
    return data


def display_test(name):
    """Words for the screen: what the unit does now."""
    if name in DISPLAY:
        return DISPLAY[name]
    for key, word in (("noise", "noise"), ("per", "loss"), ("gp", "speed"),
                      ("ping", "ping")):
        if name.startswith(key):
            d = name.split()[-1] if " " in name else ""
            return "%s %s" % (word, d[:1] + ">" + d[1:]) if len(d) == 2 else word
    return name


def vd_hash(v):
    return zlib.crc32(json.dumps(list(v), separators=(",", ":")).encode()) & 0xffffff


def vd_page(verdicts, b_has, n=VD_PAGE):
    """The next page of verdicts that B does not have yet."""
    out = {}
    for k in sorted(verdicts):
        v = list(verdicts[k])
        if b_has.get(k) != v:
            w = list(v)
            if len(w) > 1 and isinstance(w[1], str):
                w[1] = w[1][:60]
            out[str(k)] = w
            if len(out) >= n:
                break
    return out


class Stop(Exception):
    """The run ends now (operator, battery, peer)."""


# ------------------------------------------------------------ helpers


def utc_iso(t=None):
    t = time.time() if t is None else t
    return datetime.datetime.fromtimestamp(t, datetime.timezone.utc).strftime(
        "%Y-%m-%dT%H:%M:%S.%f")[:-3] + "Z"


def utc_id(t=None):
    t = time.time() if t is None else t
    return datetime.datetime.fromtimestamp(t, datetime.timezone.utc).strftime(
        "%Y%m%dT%H%M%SZ")


def clean(v):
    if isinstance(v, float) and not math.isfinite(v):
        return None
    if isinstance(v, dict):
        return {k: clean(x) for k, x in v.items()}
    if isinstance(v, (list, tuple)):
        return [clean(x) for x in v]
    return v


def write_atomic(path, text):
    tmp = "%s.tmp.%d" % (path, os.getpid())
    with open(tmp, "w") as f:
        f.write(text)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)


class JsonLog:
    """Append-only JSON lines, one write() each, fsync per line."""

    def __init__(self, path, rel=None):
        self.path = path
        self.fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_APPEND | os.O_CLOEXEC,
                          0o644)
        self.lock = threading.Lock()
        self.rel = rel             # time since t = 0 of the run (s), or None

    def write(self, obj):
        obj = dict(obj)
        if self.rel is not None:
            r = self.rel()
            if r is not None:
                obj.setdefault("t_rel", r)
        obj.setdefault("time", utc_iso())   # the local clock, only for reference
        data = (json.dumps(clean(obj), separators=(",", ":"), default=str) + "\n").encode()
        with self.lock:
            os.write(self.fd, data)
            try:
                os.fsync(self.fd)
            except OSError:
                pass

    def close(self):
        os.close(self.fd)


def read_conf(path):
    c = dict(CONF_DEFAULTS)
    try:
        with open(path) as f:
            for line in f:
                line = line.split("#", 1)[0].strip()
                if "=" in line:
                    k, v = line.split("=", 1)
                    c[k.strip()] = v.strip()
    except OSError:
        pass
    drive_limit(c)
    return c


def drive_limit(c):
    """Leave the PA levels above pa_max_drive out of levels_order (they are
    in the table, so a higher limit enables them). The names left out go
    to c["dropped_levels"]. Raises ValueError for a limit above
    PA_DRIVE_HARD."""
    lim = float(c.get("pa_max_drive", PA_DRIVE_MAX))
    if lim > PA_DRIVE_HARD + 1e-9:
        raise ValueError("pa_max_drive %.1f dB: at most %.1f dB" % (lim, PA_DRIVE_HARD))
    keep, drop = [], []
    for n in [x.strip() for x in c["levels_order"].split(",") if x.strip()]:
        try:
            lv = parse_level(c["level_" + n])
        except (KeyError, ValueError):
            keep.append(n)           # check_levels() reports it
            continue
        (drop if lv["pa"] and lv["drive"] > lim + 1e-9 else keep).append(n)
    c["levels_order"] = ", ".join(keep)
    c["dropped_levels"] = ", ".join(drop)
    return c


def base_radio(text, path):
    """The base fartd.ini with the frequency and the backend of its include
    file (SET of the field UI writes /etc/fart/radio.ini). Only center_hz,
    freq_corr_hz and backend are taken from it; the include lines are
    removed, so the ini of a step has the profile and the levels of the
    runner only. Returns (text, {"file": path or "", "center_hz": ..,
    "freq_corr_hz": .., "backend": ..})."""
    out, info = [], {"file": ""}
    secs = None
    for line in text.splitlines():
        m = re.match(r"\s*include\s*=\s*(\S+)", line.split("#", 1)[0])
        if not m:
            out.append(line)
            continue
        inc = m.group(1)
        optional = inc.startswith("-")
        inc = inc[1:] if optional else inc
        if not inc.startswith("/"):
            inc = os.path.join(os.path.dirname(path) or ".", inc)
        try:
            with open(inc) as f:
                secs = ini_sections(f.read())
        except OSError:
            if not optional:
                raise ValueError("include %s: missing" % inc)
            continue
        info["file"] = inc
        for k in ("center_hz", "freq_corr_hz"):
            v = ini_get(secs, "radio", k)
            if v is not None:
                info[k] = float(v)
        v = ini_get(secs, "radio", "backend")
        if v:
            info["backend"] = v
    base = ini_sections("\n".join(out) + "\n")
    for k in ("center_hz", "freq_corr_hz"):
        if k in info:
            ini_set(base, "radio", k, "%.0f" % info[k])
    if "backend" in info:
        ini_set(base, "radio", "backend", info["backend"])
    info.setdefault("backend", ini_get(base, "radio", "backend", "virtual"))
    info.setdefault("center_hz", float(ini_get(base, "radio", "center_hz", "438100000")))
    info.setdefault("freq_corr_hz", float(ini_get(base, "radio", "freq_corr_hz", "0") or 0))
    return ini_text(base), info


def check_band(conf, center_hz, profiles):
    """The signal of each profile inside the band. Raises ValueError."""
    lo, hi = float(conf["band_min_hz"]), float(conf["band_max_hz"])
    for p in profiles:
        bw = PROFILE_BW.get(p, 110290.0)
        if center_hz - bw / 2 < lo or center_hz + bw / 2 > hi:
            raise ValueError("%.3f MHz: profile %d (%.0f kHz) is not inside %.3f to %.3f MHz"
                             % (center_hz / 1e6, p, bw / 1e3, lo / 1e6, hi / 1e6))


def conf_bool(c, k):
    return c.get(k, "no").strip().lower() in ("yes", "true", "1", "on")


def int_list(s):
    return [int(x) for x in re.split(r"[,\s]+", s.strip()) if x]


def parse_level(text):
    """DBM:PA:MIXER:DAC -> dict, with the drive."""
    f = text.split(":")
    if len(f) != 4:
        raise ValueError("level %r: DBM:PA:MIXER_DB:DAC_DB" % text)
    lv = {"dbm": f[0], "pa": int(f[1]), "mixer": float(f[2]), "dac": int(f[3])}
    lv["drive"] = lv["mixer"] + lv["dac"]
    return lv


def check_levels(levels, tx_level, max_drive=PA_DRIVE_MAX):
    """The hard limits of the field test. Raises ValueError."""
    if abs(tx_level - 0.5) > 1e-6:
        raise ValueError("tx_level must be 0.5 (is %g)" % tx_level)
    b = levels["bench"]
    if (b["pa"], b["mixer"], b["dac"]) != BENCH_LEVEL or b["dbm"] != "est":
        raise ValueError("the bench level must be est:0:-7.5:-9")
    for name, lv in levels.items():
        if lv["pa"] not in (0, 1):
            raise ValueError("level %s: PA must be 0 or 1" % name)
        if not lv["pa"] and name != "bench" and (
                lv["dbm"] != "est" or lv["mixer"] != -7.5 or lv["dac"] not in (-6, -3, 0)):
            # PA off: the bench level, or the SX1255 at its largest mixer
            # gain with more DAC gain (there is no path around the PA: the
            # signal leaks through the GRF5604 in shutdown).
            raise ValueError("level %s: a PA-off level is est:0:-7.5:-6|-3|0" % name)
        if lv["pa"] and lv["drive"] > min(max_drive, PA_DRIVE_HARD) + 1e-9:
            raise ValueError("level %s: drive %.1f dB above %.1f dB" %
                             (name, lv["drive"], min(max_drive, PA_DRIVE_HARD)))
        if lv["pa"]:
            float(lv["dbm"])


def airtime(p, size):
    """Airtime in s of one MPDU with `size` MSDU bytes on profile p."""
    _, _, _, t256, net1500, _ = PROFILES[p]
    t1500 = 1500 * 8.0 / net1500
    t = t256 + (t1500 - t256) * (size + 13 - 256) / (1500 - 256)
    return max(t, 0.35 * t256)


def profile_rate(p):
    return PROFILES[p][1]


# The only radio rate of a backend, for the backends with a fixed one
# (fartd status.radio_rate_fixed): linht-m33 runs the SX1255 at 125 kS/s.
BACKEND_RATE = {"linht-m33": 125000}


def backend_skip(profile, backends):
    """Why a step of `profile` cannot run on the backends {"A": .., "B": ..}
    of the two units, or "" when it can."""
    for u in ("A", "B"):
        fixed = BACKEND_RATE.get(backends.get(u) or "")
        if fixed and (250000 if profile_rate(profile) == 250000 else 125000) != fixed:
            return "%s on %s: %d kS/s only" % (backends[u], u, fixed // 1000)
    return ""


# ------------------------------------------------------- RX gain, plan
#
# Levels in dB: "x" is the level of the peer at this receiver, in dBFS,
# for the peer at the bench level and this receiver at full gain (LNA
# 48 dB, PGA 24 dB, attenuators 0 dB). Every RSSI measured at another TX
# level or RX gain is brought to x:
#     x = RSSI + R - (P_level - P_bench)
# with R the gain reduction of the receiver (attenuators + LNA and PGA
# below their base gain). The expected level of a burst at level L and
# reduction R is x + (P_L - P_bench) - R. R for a step puts it at
# rx_target_dbfs.

LNA_STEPS = (48, 42, 36, 24, 12, 0)
ATT_MAX = 31.5


def level_dbm(lv, tx_level=0.5, pa_off_loss_db=0.0):
    """dBm of a level: the label, or for "est" the estimate of fartd."""
    if lv["dbm"] != "est":
        return float(lv["dbm"])
    return 5.0 + (lv["mixer"] + 7.5) + lv["dac"] + 20 * math.log10(tx_level) - \
        pa_off_loss_db


def rx_max(lna_base=48, pga_base=24, limit=None):
    hw = 2 * ATT_MAX + lna_base + pga_base
    return hw if limit is None else min(hw, limit)


def rx_setting(r, lna_base=48, pga_base=24, limit=None):
    """Gain reduction r (dB) -> attenuators, LNA, PGA. The attenuators
    come first (in front of the LNA, they also protect it), then the LNA
    in its steps, then the PGA. Returns a dict with the reduction that
    is really set ("r")."""
    r = max(0.0, min(float(r), rx_max(lna_base, pga_base, limit)))
    lna, pga = lna_base, pga_base
    need = r - 2 * ATT_MAX
    if need > 1e-9:
        cand = [st for st in LNA_STEPS if st <= lna_base] or [lna_base]
        lna = next((st for st in cand if lna_base - st >= need - 1e-9), min(cand))
        rest = need - (lna_base - lna)
        if rest > 1e-9:
            pga = max(0, pga_base - int(math.ceil(rest - 1e-9)))
    att = r - (lna_base - lna) - (pga_base - pga)
    n = max(0, min(int(4 * ATT_MAX), int(round(att * 2))))     # 0.5 dB units
    a1 = ((n + 1) // 2) / 2.0
    a2 = (n // 2) / 2.0
    return {"r": round(a1 + a2 + (lna_base - lna) + (pga_base - pga), 1),
            "att1": a1, "att2": a2, "lna": lna, "pga": pga}


def rx_reduction(att1, att2, lna, pga, lna_base=48, pga_base=24):
    return att1 + att2 + (lna_base - lna) + (pga_base - pga)


def path_x(rssi, r, delta):
    """x from an RSSI at reduction r with the peer delta dB above bench."""
    return rssi + r - delta


def want_reduction(x, delta, target=-25.0, rmax=135.0):
    """Reduction that puts a burst at level delta (dB above bench) to the
    target; 0 when it is weaker."""
    return max(0.0, min(rmax, x + delta - target))


def energy_need(dbfs, target=-25.0, clip_dbfs=-3.0, clip_extra=6.0, unknown=30.0):
    """Extra RX reduction (dB) for an overloading burst measured at dbfs
    at the reduction that was set."""
    if not isinstance(dbfs, (int, float)) or not math.isfinite(dbfs):
        return unknown
    need = dbfs - target
    if dbfs >= clip_dbfs:
        need += clip_extra
    return max(0.0, need)


class ScanState:
    """The control channel: the search (WAIT, and after the association
    when the peer is not heard) and the control traffic after it.

    TX in the search: the allowed levels in turn, low to high, `dwell_tx`
    each (one MAC HELLO each). A message of the peer names the level of
    ours that it decodes ("hear"): TX stays there. A level never changes
    within a second of a message (busy), so the frame of a message leaves
    at the level the message names (in a field run at 433 m a message
    named the level it was queued at, and the MAC repeated it at the next
    one).
    TX after the association: one level chosen by the runner
    (set_control), no cycling.

    RX: full sensitivity (reduction r = 0) at the start, the distances
    only grow. Frames of the peer above the target by more than `tol`, or
    energy near full scale without frames, raise r step by step (at most
    `step_max` dB a frame) until the frames are near the target. Weak
    frames lower r again, not sooner than `hold` s after a raise. Without
    frames for `hold` s r goes back to 0. The RSSI is measured at the r
    that was set, so no TX level of the peer is needed for it.

    Pure logic, the runner applies txl and r. rx_states and dwell_rx are
    kept for the call signature (the old search of fixed RX states)."""

    def __init__(self, levels, deltas, rx_states=(0.0,), dwell_tx=5.0,
                 dwell_rx=25.0, hold=30.0, target=-25.0, rmax=100.0, now=0.0,
                 tol=8.0, step_max=30.0, energy_step=30.0, down=False, tries=1,
                 clip_dbfs=-3.0, clip_extra=6.0):
        self.deltas = deltas
        # down: the roles (CALLER, answering LISTENER): the strongest level
        # first, `tries` HELLOs at each level, then one level down; after
        # the weakest the strongest again. The peer may be overloaded by a
        # strong level and hear a weaker one.
        self.down, self.tries = bool(down), max(1, int(tries))
        self.clip_dbfs, self.clip_extra = clip_dbfs, clip_extra
        self.rx_states = [0.0]
        self.dwell_tx, self.hold = dwell_tx, hold
        self.target, self.rmax = target, rmax
        self.tol, self.step_max, self.energy_step = tol, step_max, energy_step
        self.levels = []
        self.tx_fixed = None
        self.ctl = None
        self.tx_i = 0
        self.t_tx = now + self.dwell()
        self.t_msg = self.t_dec = self.t_hear = self.t_raise = -1e9
        self.hear = None
        self.r = 0.0
        self.txl = None
        self.set_levels(levels)

    def dwell(self):
        return self.dwell_tx * (self.tries if self.down else 1)

    def set_levels(self, levels):
        self.levels = list(levels)
        if self.tx_fixed not in self.levels:
            self.tx_fixed = None
        if self.ctl not in self.levels:
            self.ctl = None
        if self.txl not in self.levels:
            self.tx_i = len(self.levels) - 1 if self.down else 0
            self.txl = self.levels[self.tx_i]

    def restart(self, now, down=None):
        """The search from its first level again (the strongest when
        down), nothing fixed."""
        if down is not None:
            self.down = bool(down)
        self.tx_fixed = None
        self.hear = None
        self.t_msg = self.t_hear = -1e9
        self.tx_i = len(self.levels) - 1 if self.down else 0
        self.txl = self.levels[self.tx_i]
        self.t_tx = now + self.dwell()

    def hold_level(self, now, level):
        """Keep this level (a message of the peer came while we sent it)
        until the peer names the level it hears."""
        if not self.ctl and self.tx_fixed is None and level in self.levels:
            self.tx_fixed = level
            self.t_msg = now

    def set_control(self, level):
        """After the association: TX at this level only (None: search)."""
        self.ctl = level if level in self.levels else None
        if self.ctl:
            self.txl = self.ctl

    def reset_rx(self):
        """Full sensitivity again (a new control fartd)."""
        self.r = 0.0
        self.t_dec = self.t_raise = -1e9

    def peer_levels(self, levels, x=None):
        """The peer sends only these levels from now on."""
        if self.hear is not None and self.hear not in levels:
            self.hear = None

    def due(self, now):
        """A change of the TX level is due (tick without busy changes it)."""
        if self.ctl:
            return self.ctl != self.txl
        fixed = self.tx_fixed if now - self.t_msg <= self.hold else None
        if fixed:
            return fixed != self.txl
        return now >= self.t_tx and len(self.levels) > 1

    def tick(self, now, busy=False):
        """-> (txl, r) wanted now. busy: a message is still on its way out
        (fartd queue, MAC retries): keep the TX level, also a fixed one,
        because the message says the level it leaves with (txl)."""
        if self.ctl:
            self.txl = self.ctl
        else:
            if self.tx_fixed and now - self.t_msg > self.hold:
                self.tx_fixed = None
            if self.tx_fixed:
                if not busy:
                    self.txl = self.tx_fixed
            elif now >= self.t_tx and not busy:
                if len(self.levels) > 1:
                    step = -1 if self.down else 1
                    self.tx_i = (self.levels.index(self.txl) + step) % len(self.levels)
                    self.txl = self.levels[self.tx_i]
                self.t_tx = now + self.dwell()
        if self.r > 0 and now - self.t_dec > self.hold:
            self.r = 0.0                    # nothing heard: full sensitivity
        return self.txl, self.r

    def on_frame(self, now, rssi, r_frame=None):
        """A decoded frame at RSSI rssi (dBFS), received at reduction
        r_frame (None: the current one)."""
        self.t_dec = now
        if rssi is None:
            return
        rf = self.r if r_frame is None else r_frame
        if rssi > self.target + self.tol:
            want = min(self.rmax, rf + min(self.step_max, rssi - self.target))
            if want > self.r:
                self.r = want
                self.t_raise = now
        elif rssi < self.target - self.tol and self.r > 0 and \
                now - self.t_raise > self.hold:
            self.r = max(0.0, min(self.r, rf - (self.target - rssi)))

    # the name of the old interface
    on_decode = on_frame

    def on_energy(self, now, dbfs, r_frame=None):
        """Energy near full scale without a decoded frame (a burst with a
        bad CRC, or the power of the receiver): overload. The reduction
        comes from the measured level: what puts it at the target, with
        clip_extra dB more when it is clipped (at or above clip_dbfs the
        true level is higher than measured), at least energy_step when
        the level is not known."""
        rf = self.r if r_frame is None else r_frame
        want = min(self.rmax, rf + energy_need(dbfs, self.target, self.clip_dbfs,
                                               self.clip_extra, self.energy_step))
        if want > self.r:
            self.r = want
            self.t_raise = now
        self.t_dec = now

    def on_msg(self, now, txl=None, hear=None, x=None):
        """A message of the peer. txl: the TX level its frame left at, when
        known (else None, see heard_level), hear: the level of ours that it
        decodes."""
        self.t_msg = self.t_dec = now
        self.heard_level(now, txl)
        if hear in self.levels:
            self.tx_fixed = hear

    def heard_level(self, now, txl):
        """A frame of the peer decoded at its TX level txl (the runner knows
        it only after a later message of the peer, peer_level_at)."""
        if txl in self.deltas:
            self.hear = txl
            self.t_hear = now

    def heard(self, now):
        return self.hear if now - self.t_hear <= self.hold else None


def msg_frame(recs):
    """The radio frame of a control message: the last DATA frame of the
    peer with an RSSI before it arrived (recs in time order). Returns
    (record or None, trusted). A frame with the RETRY flag was sent before,
    maybe at another TX level than the "txl" in the message (simulation
    at 30 cm: a message of B said pa_2w, its first copies at 2 W
    overloaded A, the retry went out at b+9 after the next level step;
    x = -107 dBFS instead of -20 dBFS made every PA step fail). Such a frame
    gives neither a path sample nor the level that the receiver hears."""
    recs = [r for r in recs if r.get("type") == "DATA" and r.get("rssi_dbfs") is not None]
    if not recs:
        return None, True
    if recs[-1].get("retry"):
        return None, False
    return recs[-1], True


# The TX level of a frame of the peer. A message names the level at the
# moment it was sent (txl), but its frame may wait in the queue of fartd
# while the runner of the peer changes the level (simulation at 30 cm: A
# sent "plan" at bench9, switched to the control level 2 W 10 ms
# later, the frame left at 2 W, and B took x = +67 dBFS instead of -20 dBFS
# into its path estimate). So every message also lists the level changes of
# its sender of the last TCH_S seconds (tch), and the receiver decides the
# level of a frame from its start time once a later message covers it.
LABEL_GUARD_S = 0.3     # no sample from a frame this close to a level change
LABEL_KEEP_S = 20.0     # a message waits this long for a message that covers it
TCH_S = 30.0            # a message lists the level changes of this long


def peer_level_at(changes, s, label, mt, guard=LABEL_GUARD_S):
    """The TX level of a frame of the peer that started at s (the monotonic
    clock of the peer), or None. changes: the level changes of the peer
    (time, level), complete from TCH_S before the message to beyond s;
    label: the level that the message sent at mt names. None when a change
    is within guard of s (the frame may have left at either level) or the
    frame started well before the message was sent (it carried an earlier
    message)."""
    if s < mt - guard:
        return None
    near = [t for t, _ in changes if abs(t - s) < guard]
    if near:
        return None
    before = [(t, lv) for t, lv in changes if mt - TCH_S < t <= s]
    return max(before)[1] if before else label


X_TOL_DB = 10.0         # samples of x within this of each other agree


def x_consistent(vals, tol=X_TOL_DB):
    """The path estimate from the last samples of x: the median of the
    largest group of samples within tol dB of each other, when it holds
    more than half of them; else None (the samples disagree, so none is
    trusted). One sample is taken as it is."""
    vals = list(vals)
    if len(vals) <= 1:
        return vals[0] if vals else None
    best = []
    for v in vals:
        g = [w for w in vals if abs(w - v) <= tol]
        if len(g) > len(best):
            best = g
    if 2 * len(best) <= len(vals):
        return None
    return statistics.median(best)


def plan_levels(levels, deltas, x_a, x_b, nf_a, nf_b, conf, rmax=100.0):
    """The levels of the run from the measured path. x_a: x at A (B>A),
    x_b: x at B (A>B); None = not measured (the other direction is used,
    the path is reciprocal to a few dB). Returns {level: {run, why, r_a,
    r_b, e_a, e_b}} in the order of `levels`."""
    target = float(conf["rx_target_dbfs"])
    strong = float(conf["rx_strong_dbfs"])
    weak = PROFILES[1][5] - float(conf["weak_margin_db"])
    if x_a is None:
        x_a = x_b
    if x_b is None:
        x_b = x_a
    out = {}
    for lv in levels:
        d = deltas[lv]
        e = {"a": None if x_a is None else x_a + d, "b": None if x_b is None else x_b + d}
        nf = {"a": nf_a, "b": nf_b}
        rec = {"run": True, "why": ""}
        for u in ("a", "b"):
            rec["e_" + u] = None if e[u] is None else round(e[u], 1)
            rec["r_" + u] = None if e[u] is None else \
                rx_setting(want_reduction(e[u], 0.0, target, rmax), limit=rmax)["r"]
        for u in ("a", "b"):
            if e[u] is not None and e[u] - rmax > strong:
                rec.update(run=False, why="too strong for RX at this distance")
        if rec["run"]:
            for u in ("a", "b"):
                if e[u] is not None and nf[u] is not None and e[u] - nf[u] < weak:
                    rec.update(run=False, why="too weak to link")
        out[lv] = rec
    mx = int(float(conf.get("plan_max_levels", "0") or 0))
    run = [lv for lv in levels if out[lv]["run"]]
    if mx > 0 and len(run) > mx:
        keep = set(run[int(round(i * (len(run) - 1) / (mx - 1)))] for i in range(mx)) \
            if mx > 1 else {run[0]}
        for lv in run:
            if lv not in keep:
                out[lv].update(run=False, why="plan: at most %d levels" % mx)
    return out


def step_weak(profile, rec, nf_a, nf_b, conf):
    """A step of a run level that is too weak for its profile (SNR
    expected far below its limit). The reduction is 0 then."""
    lim = PROFILES[profile][5] - float(conf["weak_margin_db"])
    for e, nf in ((rec.get("e_a"), nf_a), (rec.get("e_b"), nf_b)):
        if e is not None and nf is not None and e - nf < lim:
            return True
    return False


def plan_range(plan, levels):
    run = [lv for lv in levels if plan[lv]["run"]]
    if not run:
        return "none"
    a, b = LEVEL_SHORT.get(run[0], run[0]), LEVEL_SHORT.get(run[-1], run[-1])
    return a if a == b else "%s-%s" % (a, b)


def rx_text(ra, rb):
    f = lambda r: "-" if r is None else "%.0f" % r
    return "%s/%s" % (f(ra), f(rb))


# ------------------------------------------------------------ schedule


def build_steps(conf, sched, profiles=None):
    """The list of steps: (index, profile, level) in run order."""
    order = [x.strip() for x in conf["levels_order"].split(",") if x.strip()]
    plist = profiles or int_list(conf["%s_profiles" % sched])
    steps = []
    for lv in order:
        for p in plist:
            if p not in PROFILES:
                raise ValueError("no profile %d" % p)
            steps.append({"k": len(steps), "profile": p, "level": lv,
                          "name": "P%d %s" % (p, LEVEL_SHORT.get(lv, lv))})
    return steps


def steps_hash(steps):
    s = ";".join("%d:%s" % (x["profile"], x["level"]) for x in steps)
    return hashlib.sha1(s.encode()).hexdigest()[:12]


GUARD = 0.5
# The sender of a PER test starts this long after the start of the slot,
# where the receiver reads its counters. With the clock of B
# 0.1 s off after three resyncs, the first one or two of 100 frames came
# before the counter read and counted as lost.
PER_LEAD_S = 0.5
# Resync at a checkpoint (B): an exchange is taken only below this round
# trip and not much slower than the best one of the clock sync, and it
# moves the clock by half of its offset, at most by what the crystals can
# drift since the last sync. In one run the query waited behind the ack
# and the summaries of B, and three resyncs with round trips of 0.31 to
# 0.39 s moved the clock of B by +67, +25 and +7 ms; the drift of the
# units was below 15 ppm.
RESYNC_RTT_MAX = 0.45
RESYNC_DRIFT = 50e-6
RESYNC_STEP_S = 0.002
PROBE_S = 2.0             # at each level of a block: level, RX gain, RSSI check
STEP_GAP_S = 0.5
BLOCK_S = 16.0            # per block: checkpoint, fartd start (with the TX DC
                          # bootstraps of its levels), link check, summary
END_S = 20.0              # the end of a run: last summaries, verdicts
PROFILE_PRIORITY = (1, 11, 4, 8, 2, 10, 3, 9, 7, 5, 12, 6, 13)


def timeline(p, sched):
    """The tests of a step on profile p, with their start offsets from the
    start of its tests and their slot lengths (s). The same on both units.
    Short windows (with longer ones a step took 60 s, a quick run 40 min):
    quick has no ping, PER of about 3 s (at least 10 frames), goodput 4 s;
    full adds ping 56 B, longer windows and goodput with aggregation."""
    full = sched in ("full", "all")
    tests = []

    def add(**t):
        tests.append(t)

    # Noise: both transmitters off (else 15 of 26 noise captures of a run
    # had a frame of the peer, HELLO or control traffic); 0.5 s for a frame
    # that is still in the air, then 1 s of capture.
    add(kind="noise", name="noise", slot=1.7)
    if full:
        size, n = 56, 3
        iv = round(max(0.5, 2.5 * airtime(p, size + 28)), 1)
        w = max(2.0, 4 * airtime(p, size + 28) + 1.0)
        for d in ("AB", "BA"):
            add(kind="ping", name="ping%d %s" % (size, d), src=d[0], size=size, n=n, iv=iv,
                wait=round(w, 1), slot=round(n * iv + w + 0.5, 1))
    per_s = 5.0 if full else 3.0
    for d in ("AB", "BA"):
        size = 256
        pps = round(min(0.4 / airtime(p, size), 20.0), 2)
        n = max(10, int(per_s * pps))
        add(kind="per", name="per%d %s" % (size, d), src=d[0], size=size, n=n, pps=pps,
            slot=math.ceil((n / pps + 1.8) * 10) / 10.0)
    aggs = ((1500, 1, 5.0 if full else 4.0),) + (((1500, 16, 5.0),) if full else ())
    for size, agg, gp in aggs:
        for d in ("AB", "BA"):
            add(kind="goodput", name="gp%d%s %s" % (size, "a" if agg > 1 else "", d),
                src=d[0], size=size, agg=agg, agg_ms=250 if p <= 2 else 800,
                dur=gp, slot=gp + 2.0)
    t = 0.0
    for x in tests:
        x["off"] = round(t, 1)
        t += x["slot"] + GUARD
    return tests, round(t, 1)


def resync_change(offset, measured, rtt, best_rtt, dt):
    """B: the change of the clock offset from one exchange at a
    checkpoint (measured offset, round trip rtt), with best_rtt the
    shortest round trip of the syncs so far and dt the seconds since the
    last one. Returns (change in s, None) or (None, why not)."""
    if not 0 <= rtt < RESYNC_RTT_MAX:
        return None, "round trip"
    if best_rtt is not None and rtt > 1.5 * best_rtt + 0.05:
        return None, "slower than the sync"
    lim = RESYNC_STEP_S + RESYNC_DRIFT * max(0.0, dt)
    return max(-lim, min(lim, 0.5 * (measured - offset))), None


def step_time(p, sched):
    """Length of one step inside a block: probe, tests, gap."""
    return PROBE_S + timeline(p, sched)[1] + STEP_GAP_S


def budget_s(conf, sched):
    """Time budget of a schedule in s; inf for none ("all": 0)."""
    b = float(conf.get("budget_%s_s" % sched, "300" if sched == "quick" else
                       "900" if sched == "full" else "0"))
    return b if b > 0 else float("inf")


def select_steps(steps, run_levels, sched, budget):
    """The steps of a run within `budget` seconds (blocks included).
    run_levels: the levels of the plan, low to high power. The levels that
    matter at the distance: the strongest, the weakest that links, one in
    the middle. Priority: P1 at the strongest and the weakest, the other
    profiles at the strongest (highest rate first), P1 and the others in
    the middle, the others at the weakest, P1 at the remaining levels.
    Returns (blocks [(profile, [k, ...])] in run order, time in s)."""
    if not run_levels:
        return [], 0.0
    if budget == float("inf"):
        # no limit ("all"): every step at every level of the plan
        order = {lv: i for i, lv in enumerate(run_levels)}
        blocks, t = [], 0.0
        for p in sorted({x["profile"] for x in steps}):
            ks = sorted((x for x in steps if x["profile"] == p and x["level"] in order),
                        key=lambda x: order[x["level"]])
            if ks:
                blocks.append((p, [x["k"] for x in ks]))
                t += BLOCK_S + step_time(p, sched) * len(ks)
        return blocks, round(t, 1)
    strong, weak = run_levels[-1], run_levels[0]
    mid = run_levels[len(run_levels) // 2] if len(run_levels) > 2 else None
    by = {(x["profile"], x["level"]): x["k"] for x in steps}
    profs = [p for p in PROFILE_PRIORITY if any(x["profile"] == p for x in steps)]
    others = [p for p in profs if p != 1]
    pri = [(1, strong), (1, weak)] + [(p, strong) for p in others]
    if mid:
        pri += [(1, mid)] + [(p, mid) for p in others]
    pri += [(p, weak) for p in others]
    pri += [(1, lv) for lv in run_levels]
    chosen, used, t = [], set(), 0.0
    for c in pri:
        if c in used or c not in by:
            continue
        used.add(c)
        cost = step_time(c[0], sched) + (0.0 if any(x[0] == c[0] for x in chosen) else BLOCK_S)
        if t + cost <= budget:
            chosen.append(c)
            t += cost
    order = {lv: i for i, lv in enumerate(run_levels)}
    blocks = []
    for p in sorted({c[0] for c in chosen}):
        ks = [by[c] for c in sorted((c for c in chosen if c[0] == p), key=lambda c: order[c[1]])]
        blocks.append((p, ks))
    return blocks, round(t, 1)


def estimate(steps, sched, pa_ok, n_levels=None):
    """Time and I/Q of a run that runs `steps` (PA ones only with pa_ok)
    in profile blocks; n_levels: only the lowest levels."""
    tot, iq = 0.0, 0.0
    run = [s for s in steps if pa_ok or s["level"].startswith("bench")]
    if n_levels:
        keep = []
        for s in run:
            if s["level"] not in keep:
                keep.append(s["level"])
        keep = keep[:n_levels]
        run = [s for s in run if s["level"] in keep]
    for p in {s["profile"] for s in run}:
        tot += BLOCK_S
    for s in run:
        tl, t = timeline(s["profile"], sched)
        tot += step_time(s["profile"], sched)
        rate = profile_rate(s["profile"]) * 4
        iq += rate * (0.5 + sum(x["slot"] for x in tl if x["kind"] == "per") / 2)
    return {"steps": len(run), "skipped_pa": len(steps) - len(run), "time_s": tot,
            "iq_bytes": iq}


def skip_after_fail(steps, failed):
    """Skip rule: step indices to skip after `failed` had no link."""
    p, lv = failed["profile"], failed["level"]
    fam = PROFILES[p][2]
    out = []
    for s in steps:
        if s["k"] <= failed["k"] or s["level"] != lv:
            continue
        if fam == "p1" or (PROFILES[s["profile"]][2] == fam and s["profile"] > p):
            out.append(s["k"])
    return out


# ------------------------------------------------------- verdicts


def overload(r, conf):
    """Signs of an overloaded receiver in the result of a receiving test,
    or None: frames near full scale, energy far above the target without
    frames, CRC errors at a high RSSI."""
    ovl = float(conf["rx_overload_dbfs"])
    energy = float(conf["rx_energy_dbfs"])
    if r.get("rssi_max") is not None and r["rssi_max"] > ovl:
        return "RSSI %.0f dBFS" % r["rssi_max"]
    planned = r.get("planned") or 0
    if r.get("pmax_dbfs") is not None and r["pmax_dbfs"] > energy and \
            r.get("rx", 0) < 0.5 * planned:
        return "energy %.0f dBFS, %d of %d frames" % (r["pmax_dbfs"], r.get("rx", 0), planned)
    cf = r.get("crc_fail") or 0
    if cf >= 3 and cf >= (r.get("rx") or 0) and (r.get("rssi_mean") or -999) > -15:
        return "CRC errors at RSSI %.0f dBFS" % r["rssi_mean"]
    return None


def merge_verdict(step, a, b):
    """Verdict of a step from the summaries of A and B (None = missing).
    Returns (v, why) with v in ok, fail. A failed step with signs of
    overload on a receiver is "RX overload" (not "no link"): the gain was
    wrong, not the distance."""
    v, why = merge_verdict0(step, a, b)
    if v == "fail":
        units = [u for u, x in (("A", a), ("B", b)) if x and x.get("ovl")]
        if units:
            return "fail", "RX overload " + "+".join(units)
    return v, why


def kb_short(kb):
    """Goodput in kbit/s for the verdict pair: one decimal below 10."""
    return "%.1f" % kb if kb < 10 else "%.0f" % kb


def merge_verdict0(step, a, b):
    if a is None and b is None:
        return "fail", "no data"
    sums = [x for x in (a, b) if x]
    errs = [x["err"] for x in sums if x.get("err")]
    if errs:
        return "fail", errs[0]
    if not all(x.get("link") for x in sums):
        return "fail", "no link"
    d = {}
    for direction in ("AB", "BA"):
        ok = False
        for x in sums:
            for name, r in x.get("t", {}).items():
                if name.endswith(direction) and r.get("ok"):
                    ok = True
        d[direction] = ok
    snr = [x.get("snr") for x in sums if x.get("snr") is not None]
    snr_min = min(snr) if snr else None
    low = snr_min is not None and snr_min < PROFILES[step["profile"]][5]
    if not d["AB"] and not d["BA"]:
        return "fail", "link lost" + (" low SNR" if low else "")
    if not d["AB"]:
        return "fail", "one way B>A only"
    if not d["BA"]:
        return "fail", "one way A>B only"
    pers = []
    for x in sums:
        for name, r in x.get("t", {}).items():
            if r.get("per") is not None:
                pers.append(r["per"])
    worst = max(pers) if pers else None
    gps, gpas = [], []
    for x in sums:
        for name, r in x.get("t", {}).items():
            if r.get("kbps") is None:
                continue
            if name.startswith("gp1500 "):
                gps.append(r["kbps"])
            elif name.startswith("gp1500a "):
                gpas.append(r["kbps"])
    if worst is not None and worst > 50:
        return "fail", "PER %.0f %%%s" % (worst, " low SNR" if low else "")
    if len(gps) >= 2 and min(gps) <= 0:
        return "fail", "no goodput" + (" low SNR" if low else "")
    why = []
    if snr_min is not None:
        why.append("SNR %.0f" % snr_min)
    if gps and gpas:
        # both goodput tests (full, all): "118/163k", no aggregation /
        # with aggregation, the worse direction of each
        why.append("%s/%sk" % (kb_short(min(gps)), kb_short(min(gpas))))
    elif gps:
        why.append("%.1f kb/s" % min(gps))
    if worst is not None and worst > 0:
        why.append("PER %.0f%%" % worst)
    return "ok", " ".join(why)


# ------------------------------------------------------------ fartd


def parse_ctl_reply(text):
    """fartd answer -> dict (as fartctl --json); rows -> lists."""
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


def ctl_raw(path, cmd, timeout=3.0):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET | socket.SOCK_CLOEXEC)
    s.settimeout(timeout)
    try:
        s.connect(path)
        s.send(cmd.encode())
        return s.recv(65536).decode("utf-8", "replace")
    finally:
        s.close()


def ctl(path, cmd, timeout=3.0):
    return parse_ctl_reply(ctl_raw(path, cmd, timeout))


def ini_sections(text):
    """Parse an ini text -> list of [section, [(key, value)]] in order. Inline
    comments are dropped. Keeps sections that repeat."""
    secs = [["", []]]
    for line in text.splitlines():
        s = line.strip()
        if not s or s.startswith(("#", ";")):
            continue
        if s.startswith("[") and s.endswith("]"):
            secs.append([s[1:-1].strip(), []])
            continue
        if "=" not in s:
            continue
        k, v = s.split("=", 1)
        v = re.sub(r"\s+#.*$", "", v).strip()
        secs[-1][1].append((k.strip(), v))
    return secs


def ini_set(secs, section, key, value):
    for name, kv in secs:
        if name == section:
            for i, (k, _) in enumerate(kv):
                if k == key:
                    kv[i] = (key, value)
                    return
            kv.append((key, value))
            return
    secs.append([section, [(key, value)]])


def burst_log_path(d, n, tag):
    """The burst log of the n-th fartd of a run in the run folder d. fartd
    opens [test] burst_log anew at its start, and the tags of the blocks
    repeat (control), so the number keeps the log of every block. The key
    takes at most 107 characters: a long tag is left out, and None means
    no burst log."""
    p = os.path.join(d, "burst-%03d-%s.blog" % (n, tag))
    if len(p) > 107:
        p = os.path.join(d, "burst-%03d.blog" % n)
    return p if len(p) <= 107 else None


def callsign_addr(callsign):
    """The node address that fartd takes from a callsign ([station]
    address = auto), as fart_mac_addr_from_callsign() of src/mac/addr.c."""
    h = 2166136261
    for c in callsign.upper().encode():
        h = ((h ^ c) * 16777619) & 0xFFFFFFFF
    h ^= h >> 16
    h = (h * 0x85EBCA6B) & 0xFFFFFFFF
    h ^= h >> 13
    h = (h * 0xC2B2AE35) & 0xFFFFFFFF
    h ^= h >> 16
    return 1 + h % 0xFFFE


def addr_int(a):
    """A node address of a message or of fartd ("0x1a2b", 6699) -> int, or
    None."""
    try:
        return int(str(a), 0)
    except (TypeError, ValueError):
        return None


def file_call(callsign):
    """A callsign as part of a file name (N5CALL/P -> N5CALL_P)."""
    return re.sub(r"[^A-Za-z0-9_.-]", "_", str(callsign).upper())


def unit_id(callsign, addr):
    """The identity of a unit: its callsign and its node address, as
    N5CALL-C-0x1a2b. It is in every control message (src) and in the name
    of every run directory. The node address is unique in a FART network
    by design (the hash of the callsign, conflicts resolved by the MAC),
    so two units of one callsign differ by the address. The host name is
    not an identity: every LinHT with the stock image is "linht"."""
    n = addr_int(addr)
    return "%s-0x%04x" % (file_call(callsign), n if n is not None else 0)


def ini_get(secs, section, key, default=None):
    for name, kv in secs:
        if name == section:
            for k, v in kv:
                if k == key:
                    return v
    return default


def ini_del(secs, section, key):
    for name, kv in secs:
        if name == section:
            kv[:] = [(k, v) for k, v in kv if k != key]


def ini_text(secs):
    out = []
    for name, kv in secs:
        if name:
            out.append("[%s]" % name)
        out.extend("%s = %s" % (k, v) for k, v in kv)
        out.append("")
    return "\n".join(out)


def ini_names(conf):
    """Level names of the ini table: bench first, then levels_order."""
    names = [x.strip() for x in conf["levels_order"].split(",") if x.strip()]
    if "bench" in names:
        names.remove("bench")
    return ["bench"] + names


def make_ini(base_text, conf, levels, profile, level, pa_ok, hello_ms, peer=None,
             mon_port=17018, ctl_path=DEF_CTL, start=None, rx=None, seed=None, tx_on=True):
    """The fartd ini of one step. Only a PA level with pa_ok gets the PA.
    `level` is the highest level that may be used (it decides about the
    PA), `start` the level at the start (default `level`), `rx` the RX
    setting (rx_setting(); default full gain)."""
    secs = ini_sections(base_text)
    for _, kv in secs:
        kv[:] = [(k, v) for k, v in kv if k != "include"]
    lv = levels[level]
    use_pa = bool(lv["pa"])
    if use_pa and not pa_ok:
        raise ValueError("a PA level without the interlock")
    names = ini_names(conf)
    parts = []
    for n in names:
        x = levels[n]
        cal = "yes" if (x["pa"] and use_pa) else "no"
        parts.append("%s:%d:%.1f:%d:%s" % (x["dbm"], x["pa"], x["mixer"], x["dac"], cal))
    ini_set(secs, "txpower", "levels", ", ".join(parts))
    if start is not None and levels[start]["pa"] and not use_pa:
        raise ValueError("a PA start level in an ini without the PA")
    ini_set(secs, "txpower", "index", str(names.index(start or level)))
    ini_set(secs, "txpower", "pa_allow", "yes" if use_pa else "no")
    ini_set(secs, "txpower", "pa_max_drive_db", "%.1f" % min(
        float(conf.get("pa_max_drive", PA_DRIVE_MAX)), PA_DRIVE_HARD))
    # One TX DC pair per level. The leakage of the TX LO does not scale
    # with the mixer gain (with the pair of the bench level the
    # carrier was -16 dB of the burst at the drive of pa_2w, -5 dB at
    # 100 mW, +6 dB at 10 mW), so each level needs its own pair: from
    # the online calibration of fartd; the pair of the bench level is
    # the start of each level for a radio that cannot observe.
    dc = ini_get(secs, "radio", "tx_dc")
    if dc:
        first = dc.split(",")[0].strip()
        ini_set(secs, "radio", "tx_dc", ", ".join([first] * len(names)))
    # The radio rate of the profile: the 110 kHz profiles run the SX1255 at
    # 250 kS/s, the 25 kHz ones at 125 kS/s (decimated by 2); blocks of
    # 1.024 ms. Only for the backends of the SX1255.
    is_110k = profile_rate(profile) == 250000
    cmd = ini_get(secs, "radio", "ctl_cmd")
    if ini_get(secs, "radio", "backend") in ("alsa", "linht-hwd", "linht-m33"):
        ini_set(secs, "radio", "radio_rate", "250000" if is_110k else "125000")
        ini_set(secs, "radio", "block_len", "256" if is_110k else "64")
        if cmd:
            cmd = re.sub(r"--rate\s+\d+", "--rate %d" % (250 if is_110k else 125), cmd)
    rx = rx or rx_setting(0)
    if cmd:
        # The transmit range of the helper: the band, with the bandwidth
        # of the profile inside ("%b", fartd).
        for opt, key in (("--tx-min-hz", "band_min_hz"), ("--tx-max-hz", "band_max_hz")):
            v = "%s %.0f" % (opt, float(conf.get(key, CONF_DEFAULTS[key])))
            cmd = re.sub(r"%s\s+\S+" % opt, v, cmd) if re.search(opt, cmd) else cmd + " " + v
        if "--tx-bw-hz" not in cmd:
            cmd += " --tx-bw-hz %b"
        cmd = re.sub(r"\s--pa-allow\b", "", cmd)
        cmd = re.sub(r"\s--pa-max-drive\s+\S+", "", cmd)
        if use_pa:
            cmd += " --pa-allow"
        for opt, v in (("--lna", rx["lna"]), ("--pga", rx["pga"]),
                       ("--att1", rx["att1"]), ("--att2", rx["att2"])):
            if re.search(r"%s\s+\S+" % opt, cmd):
                cmd = re.sub(r"%s\s+\S+" % opt, "%s %s" % (opt, v), cmd)
            elif opt in ("--lna", "--pga"):
                cmd += " %s %s" % (opt, v)
        ini_set(secs, "radio", "ctl_cmd", cmd)
    ini_set(secs, "radio", "att1_db", "%.1f" % rx["att1"])
    ini_set(secs, "radio", "att2_db", "%.1f" % rx["att2"])
    if float(ini_get(secs, "radio", "tx_level", "0.5")) != 0.5:
        raise ValueError("tx_level of the base ini is not 0.5")
    if seed is not None:
        # Two units with the same seed started at the same time send their
        # HELLOs in the same blocks forever (found in the simulation).
        ini_set(secs, "station", "seed", str(seed))
    ini_set(secs, "phy", "profile", str(profile))
    ini_set(secs, "mac", "hello_interval_ms", str(int(hello_ms)))
    ini_set(secs, "mac", "agg_max_frames", "1")
    # tx_on False: the silent LISTENER, the transmitter off from the
    # start of fartd (the runner turns it on with "tx on" when it hears a
    # caller)
    ini_set(secs, "safety", "tx_enable", "yes" if tx_on else "no")
    # A test session: the radio is in use for the whole run, also for the
    # silent listener (the helper keeps the charger quiet while fartd
    # runs; fartd tells it, "active 1").
    ini_set(secs, "radio", "active", "always")
    ini_set(secs, "safety", "idle_tx_timeout_s", "0")
    ini_set(secs, "control", "socket", ctl_path)
    mon = ini_get(secs, "monitor", "monitor_udp", "")
    dests = [x.strip() for x in mon.split(",") if x.strip()]
    mine = "127.0.0.1:%d" % mon_port
    if mine not in dests:
        dests.append(mine)
    ini_set(secs, "monitor", "monitor_udp", ", ".join(dests[:4]))
    ini_del(secs, "test", "iq_tap")
    ini_del(secs, "test", "traffic")
    if peer:
        ini_set(secs, "net", "peer", "%s %s" % (peer["ipv4"], peer["addr"]))
    return ini_text(secs)


class Fartd:
    def __init__(self, exe, ctl_path, extra_args=()):
        self.exe = exe
        self.ctl = ctl_path
        self.extra = list(extra_args)
        self.p = None
        self.key = None
        self.log = None

    def running(self):
        return self.p is not None and self.p.poll() is None

    def stop(self):
        if self.p is None:
            return
        if self.p.poll() is None:
            self.p.send_signal(signal.SIGTERM)
            try:
                self.p.wait(8)
            except subprocess.TimeoutExpired:
                self.p.kill()
                self.p.wait(5)
        self.p = None
        self.key = None
        if self.log:
            self.log.close()
            self.log = None

    def start(self, ini_path, log_path, key, timeout=20.0):
        self.stop()
        self.log = open(log_path, "ab")
        self.p = subprocess.Popen([self.exe, "-c", ini_path] + self.extra,
                                  stdin=subprocess.DEVNULL, stdout=self.log,
                                  stderr=subprocess.STDOUT, close_fds=True)
        t0 = time.monotonic()
        while time.monotonic() - t0 < timeout:
            if self.p.poll() is not None:
                raise RuntimeError("fartd exited (%d), see %s" % (self.p.returncode,
                                                                 log_path))
            try:
                ctl(self.ctl, "status", 1.0)
                self.key = key
                return
            except (OSError, ValueError):
                time.sleep(0.1)
        raise RuntimeError("fartd does not answer, see %s" % log_path)

    def q(self, cmd="all", timeout=3.0):
        return ctl(self.ctl, cmd, timeout)

    def cmd(self, cmd, timeout=3.0):
        """A command; returns the raw answer, raises on an error answer."""
        r = ctl_raw(self.ctl, cmd, timeout)
        if not r.startswith("ok"):
            raise ValueError(r.strip()[:160])
        return r


# --------------------------------------------------------- monitor


MON_HDR = struct.Struct("<4sBBBBHHHHIIQQQffff")
FRAME_TYPES = {0: "DATA", 1: "ACK", 2: "RTS", 3: "CTS", 4: "HELLO", 5: "BEACON",
               6: "JOIN", 7: "ACCEPT", 8: "LEAVE"}


def parse_monitor(data):
    if len(data) < MON_HDR.size:
        return None
    (magic, _ver, hlen, direction, phy, flags, _station, mlen, _r, seq, rate,
     start, end, tns, rssi, snr, evm, cfo) = MON_HDR.unpack_from(data)
    if magic != b"FART" or hlen < MON_HDR.size or len(data) < hlen:
        return None
    mpdu = data[hlen:hlen + mlen]
    rec = {"t": round(time.time(), 3), "dir": "tx" if direction else "rx", "phy": phy,
           "crc_ok": bool(flags & 1), "seq": seq, "len": mlen, "start": start,
           "dur_ms": round((end - start) * 1e3 / rate, 2) if rate else None,
           "rssi_dbfs": round(rssi, 2) if flags & 2 else None,
           "snr_db": round(snr, 2) if flags & 4 else None,
           "evm_db": round(evm, 2) if flags & 8 else None,
           "cfo_hz": round(cfo, 1) if flags & 16 else None}
    if len(mpdu) >= 10:
        vt, ff, _net, dst, src = struct.unpack_from("<BBHHH", mpdu)
        rec.update(type=FRAME_TYPES.get(vt & 31, str(vt & 31)), src=src, dst=dst,
                   retry=bool(ff & 1))
    return clean(rec)


class Monitor(threading.Thread):
    """Monitor records of fartd: per-frame RSSI, SNR, EVM, CFO."""

    def __init__(self, port):
        super().__init__(daemon=True)
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", port))
        self.sock.settimeout(0.5)
        self.lock = threading.Lock()
        self.out = None
        self.recs = []
        self.last_rx = None
        self.last_bad = None       # last burst with a bad CRC and an RSSI
        self.recent = []           # received frames with a good CRC, newest last
        self.rel = None            # time since t = 0 of the run
        self.quit = False

    def frames_from(self, src, t0, t1=None):
        """Received frames (good CRC) of station src between t0 and t1."""
        with self.lock:
            return [r for r in self.recent if r.get("src") == src and r["t"] >= t0 and
                    (t1 is None or r["t"] <= t1)]

    def set_file(self, path):
        with self.lock:
            if self.out:
                self.out.close()
            self.out = open(path, "a") if path else None
            self.recs = []

    def take(self):
        with self.lock:
            r, self.recs = self.recs, []
            return r

    def run(self):
        while not self.quit:
            try:
                data = self.sock.recv(4096)
            except socket.timeout:
                continue
            except OSError:
                return
            rec = parse_monitor(data)
            if not rec:
                continue
            if self.rel is not None:
                rec["t_rel"] = self.rel()
            with self.lock:
                if rec["dir"] == "rx" and not rec["crc_ok"] and \
                        rec.get("rssi_dbfs") is not None:
                    self.last_bad = rec
                if rec["dir"] == "rx" and rec["crc_ok"]:
                    self.last_rx = rec
                    self.recent.append(rec)
                    if len(self.recent) > 600:
                        del self.recent[:200]
                if self.out:
                    self.out.write(json.dumps(rec, separators=(",", ":")) + "\n")
                    self.out.flush()
                if len(self.recs) < 20000:
                    self.recs.append(rec)


# --------------------------------------------------------- battery


def find_command(cmd):
    """The command on PATH, else in /usr/local/bin or /usr/bin (a shell
    over ssh often has no /usr/local/bin on PATH), else as given. The
    image has linht-chargerd in /usr/bin, the installer brings it to
    /usr/local/bin when the image has none."""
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


class Battery(threading.Thread):
    """linht-chargerd status --json at 1 Hz (no I2C). Sag and low-battery
    checks; in a PA step a sag above the limit selects level 0 at once.
    Without a reading these checks cannot run, so the runner allows no PA
    step then (Runner.main, Runner.step_one)."""

    FRESH_S = 5.0              # a reading older than this does not count

    def __init__(self, cmd, conf):
        super().__init__(daemon=True)
        self.cmd = None if cmd in (None, "", "none") else find_command(cmd)
        self.vbat_min = float(conf["vbat_min"])
        self.soc_min = float(conf["soc_min"])
        self.sag_max = float(conf["sag_max"])
        self.lock = threading.Lock()
        self.last = None
        self.hist = []             # (t, vbat, pbat) of the last 30 s
        self.log = None
        self.tag = ""
        self.pa_watch = None       # (ref_vbat, ctl_path) during a PA step
        self.sag_trip = None
        self.sag_mono = None       # monotonic time of the trip (level 0 from then)
        self.low = None
        self.samples = []
        self.quit = False

    def read(self):
        if not self.cmd:
            return None
        try:
            p = subprocess.run([self.cmd, "status", "--json"], stdin=subprocess.DEVNULL,
                               stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                               timeout=3, check=False)
            d = json.loads(p.stdout.decode("utf-8", "replace") or "{}")
        except (OSError, ValueError, subprocess.SubprocessError):
            return None
        if not isinstance(d, dict) or "BatteryVoltage" not in d:
            return None
        g = lambda k: d.get(k) if isinstance(d.get(k), (int, float)) else None
        return clean({"vbat": g("BatteryVoltage"), "ibat": g("BatteryCurrent"),
                      "pbat": g("BatteryPower"), "soc": g("StateOfChargePercent"),
                      "usb": d.get("UsbPresent"), "state": d.get("State"),
                      "quiet": d.get("Quiet"), "tdie": g("DieTemperature")})

    def fresh(self):
        """The last reading if it is at most FRESH_S old, else None."""
        with self.lock:
            b = self.last
        return b if b and time.time() - b["t"] < self.FRESH_S else None

    def idle_ref(self):
        with self.lock:
            v = [x for t, x, _ in self.hist if x is not None and time.time() - t < 12]
        return statistics.median(v) if v else None

    def idle_p(self):
        """Battery power while idle (receiving), W, of the last 12 s."""
        with self.lock:
            v = [x for t, _, x in self.hist if x is not None and time.time() - t < 12]
        return round(statistics.median(v), 3) if v else None

    def mark(self):
        with self.lock:
            self.samples = []

    def take(self):
        with self.lock:
            return list(self.samples)

    def run(self):
        while not self.quit:
            t0 = time.time()
            r = self.read()
            if r is not None:
                r["t"] = round(t0, 2)
                with self.lock:
                    self.last = r
                    if not self.pa_watch:
                        self.hist.append((t0, r["vbat"], r["pbat"]))
                    self.hist = [h for h in self.hist if t0 - h[0] < 30]
                    self.samples.append(r)
                    log, tag, watch = self.log, self.tag, self.pa_watch
                if log:
                    log.write(dict(r, step=tag))
                v, soc = r.get("vbat"), r.get("soc")
                if v is not None and v < self.vbat_min and not r.get("usb"):
                    self.low = "VBAT %.2f V" % v
                if soc is not None and soc < self.soc_min and not r.get("usb"):
                    self.low = "SoC %.0f %%" % soc
                if watch and v is not None and watch[0] - v > self.sag_max:
                    try:
                        ctl_raw(watch[1], "txpower 0", 2.0)
                    except OSError:
                        pass
                    if not self.sag_trip:
                        self.sag_mono = time.monotonic()
                    self.sag_trip = "sag %.2f V" % (watch[0] - v)
            time.sleep(max(0.05, 1.0 - (time.time() - t0)))


def ui_volume(path):
    """The volume of the SET screen of the field UI, 0 .. 100 %: the key
    "volume" of ui.conf, read at every sound, so that a change in SET
    applies to the next one. Read as fu_uiconf_parse() of the UI does it
    (the last line wins, the leading integer, else 0), and without the
    file or the key it is the default of the UI."""
    volume = UI_VOLUME_DEFAULT
    try:
        with open(path) as f:
            for line in f:
                k, eq, v = line.split("#", 1)[0].partition("=")
                if eq and k.strip() == "volume":
                    m = re.match(r"\s*([+-]?\d+)", v)
                    volume = max(0, min(100, int(m.group(1)) if m else 0))
    except (OSError, UnicodeDecodeError):
        pass
    return volume


class Sound:
    """Sounds for the operator who stands away (LinHT speaker, card 0):
    a melody at the start of a run, a rising one at a complete run, a
    falling one at any other end, a short beep at each step. Fire and
    forget: one worker thread plays them in turn, the runner never waits
    (a full queue drops the sound). The level is the volume of the field
    UI (ui.conf), with the speaker path and the sample peak of the UI
    tones, so both sound the same at the same volume. At volume 0 nothing
    is queued, so neither the mixer nor sox are touched. Each sound saves
    the mixer of the card (alsactl), sets the speaker path, plays the
    tones with sox and restores the mixer. Field-test platform code, not
    fartd."""

    TUNES = {
        "start": ((659.25, 0.13), (880.0, 0.13), (659.25, 0.13), (880.0, 0.22)),
        "done": ((523.25, 0.11), (659.25, 0.11), (783.99, 0.11), (1046.5, 0.30)),
        "fail": ((783.99, 0.16), (659.25, 0.16), (523.25, 0.16), (392.0, 0.40)),
        "step": ((1318.5, 0.07),),
        # a run ended without result, the session goes on (searching)
        "problem": ((330.0, 0.15), (0, 0.10), (330.0, 0.15)),
    }

    def __init__(self, conf, run_dir, ui_conf=DEF_UI_CONF):
        self.on = shutil.which("sox") is not None
        self.card = conf.get("sound_card", "0")
        self.dev = conf.get("sound_device", "plughw:0,0")
        self.ui_conf = ui_conf
        self.state = os.path.join(run_dir, "mixer-%s.state" % self.card)
        self.q = []               # (kind, volume %)
        self.cv = threading.Condition()
        self.played = []          # (time, kind, rc, volume %) for the log
        self.only = None          # the kinds that may play (None: all)
        if self.on:
            threading.Thread(target=self.worker, daemon=True).start()

    @staticmethod
    def amplitude(volume):
        """The sample peak for a volume in %: fu_sound_amp() of the UI."""
        return SOUND_PEAK * max(0, min(100, volume)) / 100.0

    @staticmethod
    def sox_args(kind, dev, volume):
        amp = "%.4f" % Sound.amplitude(volume)
        args = ["sox", "-q", "-n", "-r", "48000", "-c", "1", "-t", "alsa", dev]
        for i, (f, d) in enumerate(Sound.TUNES[kind]):
            if i:
                args.append(":")
            if not f:                       # a pause
                args += ["synth", "%.3f" % d, "sine", "100", "vol", "0"]
                continue
            args += ["synth", "%.3f" % d, "sine", "%.2f" % f, "fade", "q", "0.005",
                     "%.3f" % d, "0.02", "vol", amp]
        return args

    def play(self, kind):
        if not self.on or kind not in self.TUNES or \
                (self.only is not None and kind not in self.only):
            return
        volume = ui_volume(self.ui_conf)
        if volume <= 0:
            return                    # volume 0: silence, sox never starts
        with self.cv:
            if len(self.q) >= 3:
                if kind == "step":
                    return            # a beep may go, a melody never
                self.q = [e for e in self.q if e[0] != "step"]
            self.q.append((kind, volume))
            self.cv.notify()

    @staticmethod
    def path_cmds():
        """amixer batch for the whole speaker path of the tlv320aic31xx,
        fu_speaker_path_cmds() of the UI: the left DAC gets the left data
        at 0 dB, the left DAC goes to the speaker output, the speaker on
        with its fixed driver step and analog level. Rev B had the DAC not
        routed to the speaker (only a short sound at the start, then
        silence)."""
        return ("sset 'DAC Left Input' 'Left Data'\n"
                "sset 'DAC' 127\n"
                "sset 'Output Left From Left DAC' on\n"
                "sset 'Speaker' on\n"
                "sset 'Speaker Driver' %d on\n"
                "sset 'Speaker Analog' %d\n" % (SPEAKER_DRIVER, SPEAKER_ANALOG))

    def flush(self, timeout=4.0):
        """At the exit: let the last sound end (bounded)."""
        t_end = time.monotonic() + timeout
        while self.on and time.monotonic() < t_end:
            with self.cv:
                if not self.q and not getattr(self, "busy", False):
                    return
            time.sleep(0.1)

    def run(self, cmd, timeout=5):
        try:
            return subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                  stderr=subprocess.DEVNULL, timeout=timeout,
                                  check=False).returncode
        except (OSError, subprocess.SubprocessError) as e:
            return str(e)[:60]

    def worker(self):
        while True:
            with self.cv:
                while not self.q:
                    self.cv.wait()
                kind, volume = self.q.pop(0)
                self.busy = True
            saved = False
            try:
                # A failed store must not restore the state of an older
                # sound: delete it first.
                try:
                    os.unlink(self.state)
                except OSError:
                    pass
                saved = (self.run(["alsactl", "store", "-f", self.state, self.card]) == 0
                         and os.path.exists(self.state))
                p = subprocess.run(["amixer", "-c", self.card, "-q", "-s"],
                                   input=self.path_cmds().encode(),
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                   timeout=5, check=False)
                rc = self.run(self.sox_args(kind, self.dev, volume), timeout=8)
                # rc of sox; a failed mixer setup is reported as 100 + its rc
                if p.returncode and not rc:
                    rc = 100 + p.returncode
                self.played.append((round(time.time(), 2), kind, rc, volume))
            except (OSError, subprocess.SubprocessError):
                pass
            finally:
                if saved:
                    self.run(["alsactl", "restore", "-f", self.state, self.card])
                with self.cv:
                    self.busy = False


def gnss_fix(path=DEF_LOGGER_STATUS):
    """GNSS of the field logger (Rev C), optional; never waits."""
    try:
        with open(path) as f:
            g = json.load(f).get("gnss") or {}
    except (OSError, ValueError):
        return None
    if not g.get("fix"):
        return None
    return {k: g.get(k) for k in ("lat", "lon", "alt_m", "sats", "utc")}


# ------------------------------------------------------------ runner


class Runner:
    def __init__(self, args):
        self.a = args
        self.conf = read_conf(args.conf)
        self.sched = args.schedule
        self.stop_reason = None
        self.state_dir = args.state
        self.run_dir = args.run
        os.makedirs(self.state_dir, exist_ok=True)
        os.makedirs(self.run_dir, exist_ok=True)
        with open(args.base_ini) as f:
            self.base_ini, self.radio = base_radio(f.read(), args.base_ini)
        self.backend = self.radio["backend"]
        secs = ini_sections(self.base_ini)
        self.callsign = ini_get(secs, "station", "callsign", "N0CALL")
        # The host name is only information (status, meta, session log):
        # the unit is its callsign and node address (unit_id, identity()).
        self.host = args.host or socket.gethostname()
        self.addr = ini_get(secs, "station", "address", "0x0000")
        ip = ini_get(secs, "net", "ipv4", "")
        self.ipv4 = ip.split("/")[0]
        # address = auto, ipv4 = auto: what fartd will most likely take.
        # identity() asks the running fartd, which may have moved.
        if self.addr == "auto":
            self.addr = "0x%04x" % callsign_addr(self.callsign)
        if self.ipv4 == "auto":
            n = int(self.addr, 0)
            self.ipv4 = "10.73.%d.%d" % (n >> 8, n & 255)
        self.tx_level = float(ini_get(secs, "radio", "tx_level", "0.5"))
        self.order = ini_names(self.conf)
        self.ini_order = list(self.order)
        self.levels = {n: parse_level(self.conf["level_" + n]) for n in self.order}
        check_levels(self.levels, self.tx_level, float(self.conf["pa_max_drive"]))
        loss = float(ini_get(secs, "txpower", "pa_off_loss_db", "0") or 0)
        self.dbm = {n: level_dbm(lv, self.tx_level, loss) for n, lv in self.levels.items()}
        self.order.sort(key=lambda n: self.dbm[n])
        self.deltas = {n: self.dbm[n] - self.dbm["bench"] for n in self.order}
        # RX gain: base gains of the helper (ctl_cmd), the limits
        cmd = ini_get(secs, "radio", "ctl_cmd", "") or ""
        m1, m2 = re.search(r"--lna\s+(\d+)", cmd), re.search(r"--pga\s+(\d+)", cmd)
        self.lna_base = int(m1.group(1)) if m1 else (24 if cmd else 48)
        self.pga_base = int(m2.group(1)) if m2 else 24
        self.rmax = rx_max(self.lna_base, self.pga_base,
                           float(self.conf["rx_max_reduction_db"]))
        self.target = float(self.conf["rx_target_dbfs"])
        self.rx = rx_setting(0, self.lna_base, self.pga_base)   # set now
        self.rx_hist = [(0.0, 0.0)]                              # (time, r)
        self.txl = "bench"                                       # TX level now
        self.xs = []               # samples of x: (time, x, rssi, level, r)
        self.peer_x = self.peer_nf = None
        self.nf0 = None            # noise floor at full gain, dBFS
        self.t_nf = 0.0
        self.scan = None           # ScanState while searching (else None)
        self.t_sent = 0.0
        self.t_due = None          # since when a TX level change waits
        self.plan = None
        self.plan_acked = False
        self.meta = None
        self.peer_start_mono = None
        self.runs_done = 0
        self.step_no = 0
        self.t_dec_seen = 0.0
        self.scan_on = False
        self.hear_snr = {}         # level of the peer -> (time, SNR) we hear it at
        self.peer_hs = {}          # the same of the peer for our levels
        self.peer_hs_t = -1e9
        self.n_label_bad = 0       # messages that gave no sample of x (level unclear)
        self.txl_changes = []      # (monotonic time, level): our TX level changes
        self.label_wait = []       # messages of the peer whose frame level is open
        self.peer_tch = {}         # peer address -> {time: level} of its TX level changes
        self.peer_cover = {}       # peer address -> the newest send time of a message
        self.peer_off = {}         # peer address -> [(our time, delay less airtime)]
        self.label_used = {}       # (time, seq) of frames that gave a sample -> time
        self.t_peer_msg = -1e9
        self.ctl_floor = 0         # control level index we had to raise to
        self.t_ctl_raise = -1e9
        self.ctl_top_logged = False
        self.t_phy = 0.0
        self.phy_btx = None
        self.n_stale = 0
        self.t_stale_log = -1e9
        self.lt_off = None         # B: clock of A from its messages (no sync)
        # The role the operator chose (UI, file RUN/role, or --role):
        # "listener", "caller", or "" (both search, the one that waited
        # longer leads: the behaviour before the roles).
        self.ft_role = args.role if args.role in ("listener", "caller") else \
            self.read_role() if args.role in (None, "") else ""
        self.listen_tx = False     # LISTENER: transmitter on (a caller heard)
        self.t_answer = -1e9
        # LISTENER: callers heard since the last run that did not lead to
        # a run, and the SNR of the last one (for the operator who comes
        # back). CALLER: start of this call, whether anything answered.
        self.heard_n = 0
        self.t_call = time.monotonic()
        self.call_heard = False
        self.run_no = 0            # runs of this session (associations)
        self.runs_ok = self.runs_failed = 0
        self.txl_hist = []         # (monotonic time, level) of the search
        self.scan = ScanState(["bench"], self.deltas, [float(x) for x in
                              re.split(r"[,\s]+", self.conf["scan_rx_db"].strip()) if x],
                              float(self.conf["wait_hello_s"]), float(self.conf["scan_rx_s"]),
                              float(self.conf["scan_hold_s"]), self.target, self.rmax,
                              time.monotonic(), down=bool(self.ft_role),
                              tries=int(float(self.conf["call_tries"])),
                              clip_dbfs=float(self.conf["rx_overload_dbfs"]),
                              clip_extra=float(self.conf["clip_extra_db"]))
        self.port = int(self.conf["port"])
        self.fartd = Fartd(args.fartd, args.ctl, args.fartd_arg or [])
        self.mon = Monitor(int(self.conf["mon_port"]))
        self.bat = Battery(args.chargerd, self.conf)
        self.sound = Sound(self.conf, args.run, args.ui_conf)
        if self.ft_role == "listener":
            # unattended: a sound at the start and at the end of each run
            # only (no step beeps, nothing while it listens)
            self.sound.only = ("start", "done", "fail")
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind((args.bind, self.port))
        self.sock.settimeout(0.2)
        self.t_start = time.time()
        # The callsign names the session: the node address is not known
        # before fartd runs (an automatic address can still move).
        self.session = JsonLog(os.path.join(self.state_dir, "session-%s-%s.jsonl" %
                                            (utc_id(self.t_start), file_call(self.callsign))))
        self.status = {"state": "starting", "sched": self.sched, "host": self.host,
                       "callsign": self.callsign, "addr": self.addr, "role": "", "run": "", "peer": "",
                       "ft_role": self.ft_role, "run_no": 0, "runs_ok": 0,
                       "runs_failed": 0,
                       "step": 0, "steps": 0, "step_name": "", "test": "", "link": "",
                       "reason": "", "warn": "", "plan": "",
                       "heard_n": 0, "heard_snr": None, "heard_call": "",
                       "call_s": 0, "call_lv": "", "call_heard": False}
        self.results = []          # [v, name, why]
        self.last_status_t = 0
        self.ev = None
        self.dir = None
        self.blog_n = 0            # fartd started in this process, for burst_log_path()
        self.peer = None
        # Leader time: the monotonic clock of A. B: its monotonic clock +
        # offset (measured at the rendezvous, measured again at each
        # checkpoint). The wall clocks of the units are never compared, an
        # NTP step or a wrong RTC cannot move the schedule. t = 0 of a run
        # (t0, leader time) is the moment of the plan of A.
        self.offset = 0.0
        self.t0 = None
        self.iq_left = int(float(self.conf["iq_budget_mb"]) * 1e6)
        self.busy_state = ""           # of the busy detector, for the log
        # PA interlock, part 1 and 2 (the peer is part 3)
        self.pa_conf = conf_bool(self.conf, "pa_allow")
        self.antenna = self.read_antenna()
        self.pa_local = self.pa_conf and self.antenna
        self.pa_why = ("" if self.pa_local else
                       "config pa_allow = no" if not self.pa_conf else
                       "antenna not confirmed")
        self.pa_both = False
        self.notify_sock = os.environ.get("NOTIFY_SOCKET")
        self.backlog = []
        self.in_sync = False
        self.resync_t1 = None
        self.resync_due = False
        self.sync_rtt = None           # B: the shortest round trip of the syncs
        self.sync_mono = None          # B: the last sync that set the clock
        self.peer_end = None

    # ---- small things

    def read_role(self):
        """The role file of the UI (RUN/role, "role=listener|caller"),
        read once at the start, accepted when at most 120 s old."""
        path = os.path.join(self.run_dir, "role")
        try:
            st = os.stat(path)
            with open(path) as f:
                txt = f.read()
            os.unlink(path)
        except OSError:
            return ""
        if time.time() - st.st_mtime > 120:
            return ""
        m = re.search(r"role=(listener|caller)\b", txt)
        return m.group(1) if m else ""

    def read_antenna(self):
        path = os.path.join(self.run_dir, "antenna")
        try:
            st = os.stat(path)
            with open(path) as f:
                txt = f.read()
            os.unlink(path)
        except OSError:
            return False
        return "antenna=yes" in txt and time.time() - st.st_mtime < 120

    def log(self, typ, **kw):
        kw["type"] = typ
        self.session.write(kw)
        if self.ev:
            self.ev.write(kw)
        sys.stderr.write("field-test: %s %s\n" % (typ, json.dumps(clean(kw), default=str)[:300]))

    def log_exception(self, where):
        """The full traceback of the exception being handled: journal
        (stderr), session log and the run log. Never raises."""
        tb = traceback.format_exc()
        try:
            sys.stderr.write("field-test: exception in %s:\n%s" % (where, tb))
            sys.stderr.flush()
        except Exception:               # noqa: BLE001
            pass
        rec = {"type": "exception", "where": where, "traceback": tb,
               "time": utc_iso()}
        for lg in (self.session, self.ev):
            try:
                if lg:
                    lg.write(rec)
            except Exception:           # noqa: BLE001
                pass

    def notify(self, msg):
        if not self.notify_sock:
            return
        try:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
            addr = self.notify_sock
            if addr.startswith("@"):
                addr = "\0" + addr[1:]
            s.sendto(msg.encode(), addr)
            s.close()
        except OSError:
            pass

    def busy_poll(self, st):
        """The busy channel detector of the fartd of the step: into the
        status file for the run screen (QRM), each change of the state
        into the session log."""
        b = {}
        if self.fartd.running():
            try:
                b = self.fartd.q("busy", 0.5).get("busy", {})
            except (OSError, ValueError):
                b = {}
        state = b.get("state", "")
        st["busy"] = state
        st["busy_pct"] = round(b["share_pct"]) if isinstance(b.get("share_pct"), (int, float)) else None
        st["busy_cause"] = b.get("cause", "")
        st["iq_snaps"] = b.get("snapshots", 0)
        if state and state != self.busy_state:
            self.busy_state = state
            self.log("channel_busy", **{k: b.get(k) for k in (
                "state", "cause", "share_pct", "fart_pct", "carrier_db", "carrier_hz",
                "peak_dbfs", "floor_dbfs", "snapshots", "snapshot_path")})

    def set_status(self, force=False, **kw):
        if "test" in kw:
            kw["test"] = display_test(kw["test"])
        self.status.update(kw)
        now = time.time()
        if not force and now - self.last_status_t < 0.5:
            return
        self.last_status_t = now
        st = dict(self.status)
        st["time"] = utc_iso(now)
        st["elapsed_s"] = round(now - self.t_start, 1)
        st["pa_conf"] = self.pa_conf
        st["antenna"] = self.antenna
        st["pa_local"] = self.pa_local
        st["pa_both"] = self.pa_both
        st["pa_why"] = self.pa_why
        st["txl"] = LEVEL_SHORT.get(self.txl, self.txl)
        st["freq_hz"] = self.radio["center_hz"]
        st["rx"] = self.rx["r"]
        st["scan"] = self.scan_on
        self.busy_poll(st)
        b = self.bat.last or {}
        st["vbat"] = b.get("vbat")
        st["pbat"] = b.get("pbat")
        st["soc"] = b.get("soc")
        r = self.mon.last_rx
        if r and time.time() - r["t"] < 30:
            st["snr"] = r.get("snr_db")
            st["rssi"] = r.get("rssi_dbfs")
        else:
            st["snr"] = st["rssi"] = None
        st["n_ok"] = sum(1 for x in self.results if x[0] == "ok")
        st["n_fail"] = sum(1 for x in self.results if x[0] == "fail")
        st["n_skip"] = sum(1 for x in self.results if x[0] == "skip")
        try:
            write_atomic(os.path.join(self.run_dir, "status.json"),
                         json.dumps(clean(st), separators=(",", ":")) + "\n")
            write_atomic(os.path.join(self.run_dir, "results.txt"),
                         "".join("%s\t%s\t%s\t%s\n" % tuple(x[:4]) for x in self.results))
        except OSError:
            pass
        self.notify("WATCHDOG=1")

    def check_stop(self):
        if self.stop_reason:
            raise Stop(self.stop_reason)
        if self.peer_end and self.peer_end.get("k") == -2:
            raise Stop("stopped on the other unit: %s" % self.peer_end.get("reason"))
        if self.bat.low:
            raise Stop("battery low: " + self.bat.low)

    def waited(self):
        return round(time.monotonic() - self.since_mono, 1)

    def lnow(self):
        """Leader time."""
        return time.monotonic() + self.offset

    def trel(self):
        """Seconds since t = 0 of the run, or None before it is known."""
        return None if self.t0 is None else round(self.lnow() - self.t0, 3)

    def wall_of(self, lt):
        """Local wall clock of leader time lt (for the monitor records)."""
        return time.time() + (lt - self.lnow())

    # ---- messages

    def send(self, typ, to=None, **kw):
        # Every message has the TX level it leaves with (txl), our RX
        # reduction (rr), the level of the peer that we decode (hear), our
        # path estimate x and noise floor at full gain (see plan_levels).
        # src: the identity of the unit, its callsign and node address,
        # never the host name, because two units may have the same host
        # name (hn, information only).
        kw.update(ft=1, type=typ, src=unit_id(self.callsign, self.addr), hn=self.host,
                  call=self.callsign, lt=self.lnow(),
                  addr=self.addr, txl=self.txl, rr=self.rx["r"],
                  hear=self.scan.heard(time.monotonic()), x=self.x_est(), nf=self.nf0,
                  mt=round(time.monotonic(), 3),
                  hs=self.hs_report(), fr=self.ft_role, tch=self.tch_report())
        self.t_sent = time.time()
        if self.dir:
            kw.setdefault("run", self.run_id)
        to = to or (self.peer and self.peer["ipv4"])
        if not to:
            return
        data = msg_data(kw)
        if len(data) > MSG_MAX:
            # Never rely on IP fragments over the radio (a plan of
            # 4 kB in three fragments never arrived): this is a bug.
            self.log("msg_too_long", msg_type=typ, size=len(data))
        try:
            self.sock.sendto(data, (to, self.port))
        except OSError:
            pass

    def recv(self, timeout=0.2):
        """One message, or None. Answers time queries itself. Messages that
        arrived while pump_until had no message handler come first."""
        self.scan_tick()
        if self.backlog:
            return self.backlog.pop(0)
        self.sock.settimeout(max(0.01, timeout))
        try:
            data, src = self.sock.recvfrom(8192)
        except (socket.timeout, BlockingIOError):
            return None
        except OSError:
            time.sleep(timeout)
            return None
        return self.parse_msg(data, src)

    def own_msg(self, m):
        """A message of this unit: the same callsign and node address,
        never the host name, which two units may share (the image names
        every unit "linht"). Our own messages come back only when we send to
        our own IPv4 address (a neighbour with our address: a conflict),
        and then they carry our identity."""
        return str(m.get("call", "")).upper() == str(self.callsign).upper() and \
            addr_int(m.get("addr")) == addr_int(self.addr)

    def parse_msg(self, data, src):
        t = time.time()
        try:
            m = json.loads(data.decode())
        except ValueError:
            return None
        if not isinstance(m, dict) or m.get("ft") != 1 or self.own_msg(m):
            return None
        m["_from"] = src[0]
        m["_t"] = t
        m["_m"] = tm = time.monotonic()
        self.on_peer_msg(m)
        if m.get("type") == "tq":
            self.send("tr", to=src[0], t1=m.get("t1"), t2=tm + self.offset,
                      t3=time.monotonic() + self.offset)
            return None
        if m.get("type") == "tr" and not self.in_sync and self.role == "B" and \
                m.get("t1") == self.resync_t1:
            # re-sync at a checkpoint: one exchange (resync_query()), taken
            # when it was fast; it has an error of up to rtt / 2
            self.resync_t1 = None
            rtt = (tm - m["t1"]) - (m["t3"] - m["t2"])
            off = ((m["t2"] - m["t1"]) + (m["t3"] - tm)) / 2.0
            dt = tm - self.sync_mono if self.sync_mono is not None else 0.0
            ch, why = resync_change(self.offset, off, rtt, self.sync_rtt, dt)
            if ch is None:
                self.log("resync_rejected", rtt_s=round(rtt, 3), measured_s=round(off, 4),
                         why=why, best_rtt_s=self.sync_rtt)
                return None
            self.log("resync", rtt_s=round(rtt, 3), measured_s=round(off, 4),
                     change_ms=round(ch * 1e3, 1),
                     wanted_ms=round(0.5 * (off - self.offset) * 1e3, 1))
            self.offset += ch
            self.sync_mono = tm
            self.sync_rtt = rtt if self.sync_rtt is None else min(self.sync_rtt, rtt)
            return None
        if m.get("type") == "end" and self.dir and m.get("run") == self.run_id:
            self.peer_end = m
        if m.get("type") == "plan" and self.dir and self.role == "B" and \
                m.get("run_id") == self.run_id and getattr(self, "accept_msg", None):
            # A repeats its plan: our accept was lost (else B waited
            # 3 min in its run while A repeated the plan).
            self.send("accept", **self.accept_msg)
        return m

    def recv_keep(self, timeout):
        """Receive into the backlog (for the next reader), keep the newest."""
        self.scan_tick()
        self.sock.settimeout(max(0.01, timeout))
        try:
            data, src = self.sock.recvfrom(8192)
        except (socket.timeout, BlockingIOError):
            return None
        except OSError:
            time.sleep(timeout)
            return None
        self.sock_data = (data, src)
        m = self.parse_msg(data, src)
        if m:
            self.backlog = (self.backlog + [m])[-40:]
        return None

    def pump_until(self, t_mono, handler=None):
        """Wait until monotonic time t_mono, passing messages to handler."""
        while True:
            self.check_stop()
            left = t_mono - time.monotonic()
            if left <= 0:
                return
            m = self.recv(min(left, 0.3)) if handler else self.recv_keep(min(left, 0.3))
            if m and handler:
                handler(m)
            self.set_status()

    def wait_leader(self, lt, handler=None):
        """Wait until leader time lt."""
        self.pump_until(time.monotonic() + (lt - self.lnow()), handler)

    # ---- fartd

    def start_fartd(self, key, profile, level, hello_ms, tag, pa_ok, start=None, r=0.0,
                    tx_on=True):
        if self.fartd.running() and self.fartd.key == key:
            return
        # Interlock: the config and the antenna (pa_local) always; the peer
        # (pa_both) for everything after the association.
        pa_ok = bool(pa_ok and self.pa_local and (self.pa_both or not self.dir))
        if self.levels[level]["pa"] and not pa_ok:
            raise RuntimeError("interlock: PA level %s refused" % level)
        rx = rx_setting(r, self.lna_base, self.pga_base, self.rmax)
        text = make_ini(self.base_ini, self.conf, self.levels, profile, level,
                        pa_ok, hello_ms, self.peer if self.dir else None,
                        int(self.conf["mon_port"]), self.a.ctl, start=start, rx=rx,
                        seed=int.from_bytes(os.urandom(6), "little"), tx_on=tx_on)
        d = self.dir or self.run_dir
        # The busy channel detector of fartd writes a snapshot of the
        # foreign signal into iq/ when the channel turns busy: the field
        # test never transmits over it, and the snapshot is the result
        # that tells at home what it was.
        cs = ini_sections(text)
        ini_set(cs, "busy", "snapshot", "yes")
        ini_set(cs, "rec", "dir", os.path.join(self.dir or self.state_dir, "iq"))
        # The burst log of every fartd of a run, with the bytes of the
        # frames: the data for the training of the receiver at home. The
        # run folder is never reused and the number is new for each fartd,
        # so no log overwrites another one, and the large file size and
        # file count keep fartd from deleting the older part of a log.
        if self.dir:
            self.blog_n += 1
            blog = burst_log_path(self.dir, self.blog_n, tag)
            if blog:
                ini_set(cs, "test", "burst_log", blog)
                ini_set(cs, "test", "burst_log_bytes", "yes")
                ini_set(cs, "test", "burst_log_max_mb", "1024")
                ini_set(cs, "test", "burst_log_files", "99")
        text = ini_text(cs)
        ini = os.path.join(d, "fartd-%s.ini" % tag)
        with open(ini, "w") as f:
            f.write(text)
        self.fartd.stop()
        self.fartd.start(ini, os.path.join(d, "fartd-%s.log" % tag), key)
        self.txl = start or level
        self.note_txl(self.txl)
        self.rx = rx
        self.rx_hist.append((time.time(), rx["r"]))
        if (rx["lna"], rx["pga"]) != (self.lna_base, self.pga_base):
            # The helper takes them from ctl_cmd; without a helper (virtual
            # radio) they go at run time.
            self.rx = dict(rx, lna=self.lna_base, pga=self.pga_base)
            self.set_rx(rx["r"], "start")
        self.log("fartd", key=key, profile=profile, level=level, start=self.txl, ini=ini,
                 rx=self.rx, tx_on=tx_on)

    # ---- RX gain and TX level at run time

    def set_rx(self, r, why=""):
        """Set the RX gain reduction r (dB) of the running fartd."""
        st = rx_setting(r, self.lna_base, self.pga_base, self.rmax)
        if st == self.rx:
            return True
        try:
            if (st["att1"], st["att2"]) != (self.rx["att1"], self.rx["att2"]):
                self.fartd.cmd("atten %.1f %.1f" % (st["att1"], st["att2"]))
            if (st["lna"], st["pga"]) != (self.rx["lna"], self.rx["pga"]):
                self.fartd.cmd("rxgain %d %d" % (st["lna"], st["pga"]))
        except (OSError, ValueError) as e:
            self.log("rx_error", want=st, error=str(e)[:120])
            return False
        self.rx = st
        self.rx_hist = (self.rx_hist + [(time.time(), st["r"])])[-200:]
        self.log("rx", r=st["r"], att1=st["att1"], att2=st["att2"], lna=st["lna"],
                 pga=st["pga"], why=why)
        return True

    def r_at(self, t):
        """RX reduction at time t, None if it changed just before."""
        r = None
        for tt, rr in self.rx_hist:
            if tt <= t:
                r = rr
        if any(t - 0.3 < tt <= t for tt, _ in self.rx_hist[1:]):
            return None
        return r

    def set_txl(self, name):
        if name == self.txl or not self.fartd.running():
            return
        try:
            self.fartd.cmd("txpower %d" % self.ini_order.index(name))
        except (OSError, ValueError) as e:
            self.log("txl_error", want=name, error=str(e)[:120])
            return
        self.txl = name
        self.txl_hist = (self.txl_hist + [(time.monotonic(), name)])[-20:]
        self.note_txl(name)

    def note_txl(self, name, t=None):
        """Our TX level changed to name at monotonic time t (now): the
        messages of the next TCH_S seconds report it (tch)."""
        t = time.monotonic() if t is None else t
        self.txl_changes = [c for c in self.txl_changes if t - c[0] < TCH_S] + [(t, name)]

    def tch_report(self):
        now = time.monotonic()
        return [[round(t, 3), lv] for t, lv in self.txl_changes if now - t < TCH_S]

    def txl_recent(self, now, window=6.0):
        """The strongest TX level of the last `window` s (the level a
        peer that answers now has heard, at most a step back)."""
        cand = [lv for t, lv in self.txl_hist if now - t <= window] + [self.txl]
        cand = [lv for lv in cand if lv in self.dbm]
        return max(cand, key=lambda lv: self.dbm[lv]) if cand else self.txl

    def add_sample(self, x, rssi, level, r, what, label=None):
        """A sample of x. label: the level that the message named when its
        frame left at another one (level)."""
        self.xs = (self.xs + [(time.time(), round(x, 1), rssi, level, r)])[-40:]
        if self.ev:
            rec = {"type": "path", "x": round(x, 1), "rssi": rssi, "level": level,
                   "r": r, "from": what}
            if label:
                rec["label"] = label
            self.ev.write(rec)

    def x_est(self):
        """Path estimate x (dBFS, peer at bench, full gain): from the last
        samples that were not near full scale, when they agree
        (x_consistent)."""
        now = time.time()
        xs = [v for v in self.xs if now - v[0] < 900]
        good = [v for v in xs if v[2] <= float(self.conf["rx_overload_dbfs"])]
        use = (good or xs)[-5:]
        x = x_consistent(v[1] for v in use)
        return None if x is None else round(x, 1)

    def label_note(self, src, m):
        """Keep the TX level changes that message m of the peer src reports
        (tch), and how far its messages cover the clock of the peer."""
        mt = m["mt"]
        ch = self.peer_tch.setdefault(src, {})
        for e in m["tch"]:
            if isinstance(e, list) and len(e) == 2 and isinstance(e[0], (int, float)) and \
                    e[1] in self.deltas:
                ch[float(e[0])] = e[1]
        for t in [t for t in ch if t < mt - 4 * TCH_S]:
            del ch[t]
        self.peer_cover[src] = max(self.peer_cover.get(src, -1e18), mt)

    def label_resolve(self):
        """Path samples from the messages that wait for their frame level.
        A message waits until the monitor has its frame (0.3 s) and a later
        message of the peer, sent after the frame started, reports the level
        changes up to then. The start of the frame in the clock of the peer:
        the end of the frame on our clock, less its airtime, less the
        smallest delay of a message less the airtime of its frame (the
        clock offset and the latency of a message that did not wait)."""
        now_t = time.time()
        keep = []
        for p in self.label_wait:
            if now_t - p["t"] > LABEL_KEEP_S:
                self.n_label_bad += 1
                continue
            if now_t < p["t"] + 0.3:
                keep.append(p)
                continue
            src = p["src"]
            rec, trusted = msg_frame(self.mon.frames_from(src, p["t"] - 1.5, p["t"] + 0.3))
            if rec is None:
                if not trusted:
                    self.n_label_bad += 1
                continue
            dur = (rec.get("dur_ms") or 0.0) / 1e3
            if "e" not in p:
                p["e"] = p["d"] - dur
                offs = [v for v in self.peer_off.get(src, []) if p["m"] - v[0] < 120.0]
                self.peer_off[src] = offs + [(p["m"], p["e"])]
            off = min(v[1] for v in self.peer_off[src])
            s = rec["t"] + (p["m"] - p["t"]) - dur - off
            if self.peer_cover.get(src, -1e18) < s + LABEL_GUARD_S:
                keep.append(p)
                continue
            key = (rec["t"], rec.get("seq"))
            lv = peer_level_at(sorted(self.peer_tch.get(src, {}).items()), s, p["txl"], p["mt"])
            if lv is None or key in self.label_used:
                self.n_label_bad += 1
                continue
            r = self.r_at(rec["t"])
            if r is None:
                continue
            self.label_used[key] = now_t
            x = path_x(rec["rssi_dbfs"], r, self.deltas[lv])
            self.add_sample(x, rec["rssi_dbfs"], lv, r, p["type"],
                            label=None if lv == p["txl"] else p["txl"])
            snr = rec.get("snr_db")
            if snr is None and self.nf0 is not None:
                snr = rec["rssi_dbfs"] + r - self.nf0
            if snr is not None:
                self.hear_snr[lv] = (time.monotonic(), round(snr, 1))
            if self.scan:
                self.scan.heard_level(time.monotonic(), lv)
        self.label_wait = keep[-40:]
        self.label_used = {k: t for k, t in self.label_used.items() if now_t - t < 60.0}

    def on_peer_msg(self, m):
        """Every message: its frame gives a sample of x (its TX level and
        our RX reduction are known) once a later message of the peer tells
        the level that frame left at (label_resolve), its x and nf are the
        peer's view, its txl and hear steer the search, its hs (the SNR
        at which it hears our levels) the control level."""
        txl = m.get("txl")
        try:
            src = int(str(m.get("addr")), 0)
        except ValueError:
            src = None
        if src is not None and isinstance(m.get("mt"), (int, float)) and \
                isinstance(m.get("tch"), list):
            self.label_note(src, m)
            if txl in self.deltas:
                self.label_wait.append({"src": src, "t": m["_t"], "m": m["_m"], "mt": m["mt"],
                                        "d": m["_m"] - m["mt"], "txl": txl,
                                        "type": m.get("type")})
        self.label_resolve()
        if isinstance(m.get("x"), (int, float)):
            self.peer_x = m["x"]
        if isinstance(m.get("nf"), (int, float)):
            self.peer_nf = m["nf"]
        if isinstance(m.get("hs"), dict):
            self.peer_hs = {k: v for k, v in m["hs"].items()
                            if k in self.levels and isinstance(v, (int, float))}
            self.peer_hs_t = time.monotonic()
        self.t_peer_msg = time.monotonic()
        if isinstance(m.get("lt"), (int, float)):
            # leader time of A in its message, less the delivery: the
            # largest value is the closest (B, when the clock sync fails)
            c = m["lt"] - m["_m"]
            self.lt_off = c if self.lt_off is None else max(self.lt_off, c)
        self.scan.on_msg(time.monotonic(), None, m.get("hear"), self.x_est())
        if self.ft_role and not self.dir and self.scan.down and \
                m.get("hear") not in self.scan.levels:
            # The peer answered while we searched downwards: it hears us,
            # at this level or the one before; keep the stronger of them
            # until it names the level it hears.
            self.scan.hold_level(time.monotonic(), self.txl_recent(time.monotonic()))
        if self.scan.ctl and self.dir:
            self.ctl_update()

    def hs_report(self):
        """The SNR at which we hear the levels of the peer (labels that
        hold, last two minutes): the peer chooses its control level by it."""
        now = time.monotonic()
        return {k: v[1] for k, v in self.hear_snr.items() if now - v[0] < 120.0}

    # ---- the control level after the association

    def ctl_need(self):
        return PROFILES[1][5] + float(self.conf["ctl_margin_db"])

    def ctl_choose(self):
        """TX level of the control traffic: the lowest allowed level that
        the peer hears with ctl_margin_db above the limit of profile 1 (a
        level above one it heard counts with 6 dB more, the PA levels are
        estimates), else the strongest. Never below a level we had to
        raise to (ctl_floor). Each direction has its own level: the path
        need not be reciprocal."""
        lv = self.scan_levels()
        need = self.ctl_need()
        hs = self.peer_hs if time.monotonic() - self.peer_hs_t < 120.0 else {}
        pick = lv[-1]
        for L in lv:
            ok = False
            for H, snr in hs.items():
                if H == L and snr >= need:
                    ok = True
                elif H in self.dbm and self.dbm[H] < self.dbm[L] and \
                        snr + self.dbm[L] - self.dbm[H] >= need + 6.0:
                    ok = True
            if ok:
                pick = L
                break
        i = max(lv.index(pick), min(self.ctl_floor, len(lv) - 1))
        return lv[i]

    def ctl_update(self, why="peer report"):
        lv = self.ctl_choose()
        if lv != self.scan.ctl:
            self.log("ctl_level", level=lv, was=self.scan.ctl, why=why,
                     hs=self.peer_hs, floor=self.ctl_floor)
            self.scan.set_control(lv)

    def ctl_raise(self, why):
        """No answer at the control level: one level up, and not below it
        for the rest of the run."""
        lv = self.scan_levels()
        cur = self.scan.ctl if self.scan.ctl in lv else lv[-1]
        i = lv.index(cur)
        self.t_ctl_raise = time.monotonic()
        if i + 1 >= len(lv):
            if not self.ctl_top_logged:
                self.log("ctl_raise", level=cur, why=why, top=True)
                self.ctl_top_logged = True
            return False
        self.ctl_floor = i + 1
        self.log("ctl_raise", level=lv[i + 1], was=cur, why=why)
        self.scan.set_control(lv[i + 1])
        return True

    def ctl_check(self, waiting_s):
        """While waiting for an answer: raise the control level when the
        peer has been silent ctl_raise_s (once per ctl_raise_s)."""
        now = time.monotonic()
        lim = float(self.conf["ctl_raise_s"])
        if self.scan_on and self.scan.ctl and waiting_s > lim and \
                now - self.t_peer_msg > lim and now - self.t_ctl_raise > lim:
            self.ctl_raise("no answer for %.0f s" % (now - self.t_peer_msg))

    def scan_tick(self):
        """The search of the control channel (ScanState), when it is on."""
        if not self.scan_on or not self.fartd.running():
            return
        now = time.monotonic()
        lr = self.mon.last_rx
        if lr and lr["t"] > self.t_dec_seen:
            self.t_dec_seen = lr["t"]
            r = self.r_at(lr["t"])
            if r is not None:
                self.scan.on_frame(now, lr.get("rssi_dbfs"), r)
        lb = self.mon.last_bad
        if lb and lb["t"] > getattr(self, "t_bad_seen", 0.0):
            self.t_bad_seen = lb["t"]
            r = self.r_at(lb["t"])
            if r is not None and lb["rssi_dbfs"] > float(self.conf["rx_bad_dbfs"]) and \
                    lb["t"] - self.t_dec_seen > 0.5:
                # a burst near full scale that does not decode: overload
                # (a weak burst with a bad CRC changes nothing)
                was = self.scan.r
                self.scan.on_energy(now, lb["rssi_dbfs"], r)
                self.log("rx_overload", rssi_dbfs=lb["rssi_dbfs"], r=r, want=self.scan.r,
                         was=was)
        busy = self.tx_busy(now)
        txl, r = self.scan.tick(now, busy=busy)
        if self.ft_role == "listener" and not self.dir and not self.listen_tx:
            txl = self.txl         # silent: no TX level changes either
        if not busy:
            # also the control level waits for the message on its way out
            # (a switch to the control level 10 ms after a "plan" once
            # sent the frame of that message at 2 W)
            self.set_txl(txl)
        if abs(r - self.rx["r"]) > 0.4:
            self.set_rx(r, "search" if not self.scan.ctl else "control")
        if time.time() - self.t_phy > 1.0:
            # Energy near full scale without frames: overload (the bursts
            # of our own TX do not count). The noise floor at full gain.
            self.t_phy = time.time()
            try:
                phy = self.fartd.q("phy", 1.0)["phy"]
            except (OSError, ValueError, KeyError):
                phy = {}
            p, btx = phy.get("power_dbfs"), phy.get("bursts_tx")
            quiet = btx is not None and btx == self.phy_btx
            self.phy_btx = btx
            if quiet and isinstance(p, (int, float)) and \
                    p > float(self.conf["rx_energy_dbfs"]) and \
                    time.time() - self.t_dec_seen > 1.0 and \
                    time.time() - self.rx_hist[-1][0] > 1.0:
                self.scan.on_energy(now, p, self.rx["r"])
                self.log("rx_energy", power_dbfs=p, r=self.rx["r"])
            nf = phy.get("noise_floor_dbfs")
            if self.rx["r"] == 0 and time.time() - self.t_nf > 5.0 and \
                    time.time() - self.rx_hist[-1][0] > 2.0:
                self.t_nf = time.time()
                # a floor near full scale is a strong frame of the peer,
                # not noise (-1.2 dBFS made every level "weak")
                if isinstance(nf, (int, float)) and -140 < nf < -40:
                    self.nf_hist = (getattr(self, "nf_hist", []) + [nf])[-5:]
                    self.nf0 = statistics.median(self.nf_hist)

    def tx_busy(self, now):
        """Keep the TX level of the search and of the control channel while
        a change is due: a message left less than 1 s ago, or fartd still
        has a message in its queue (the MAC repeats an unanswered frame for
        seconds). The message names the level it was sent with, and the
        level changes in the next messages (tch) tell the receiver the rest
        (peer_level_at). At most one dwell of the search: a peer that does
        not hear this level must not stop it."""
        if not self.scan.due(now) and self.scan.txl == self.txl:
            self.t_due = None
            return False
        if self.t_due is None:
            self.t_due = now
        if now - self.t_due >= self.scan.dwell_tx:
            return False
        if time.time() - self.t_sent < 1.0:
            return True
        try:
            return bool(self.fartd.q("status", 0.5)["status"].get("queue_len"))
        except (OSError, ValueError, KeyError, TypeError):
            return False

    def scan_levels(self):
        """TX levels of the control channel: all allowed levels (PA ones
        with the interlock: this unit while waiting, both after the
        association), low to high."""
        pa = self.pa_local and (self.pa_both or not self.dir) and \
            self.conf["control_level"] == "auto"
        off = [n for n in self.order if not self.levels[n]["pa"]]
        lv = [n for n in self.order if self.levels[n]["pa"] and pa]
        # One PA-off level is enough for the search (they span 9 dB): the
        # strongest.
        return off[-1:] + lv

    def start_control(self, tag="control"):
        """fartd on profile 1 for the control channel. Before the
        association: the search (all allowed levels in turn). After it:
        one TX level (ctl_choose), the strongest when in doubt. The RX
        always starts at full sensitivity."""
        self.cur_profile = 1            # the control channel is profile 1
        hello_ms = int(float(self.conf["wait_hello_s"]) * 1000)
        lv = self.scan_levels()
        self.scan.set_levels(lv)
        tx_on = bool(self.dir) or self.ft_role != "listener" or self.listen_tx
        if not (self.fartd.running() and
                self.fartd.key == ("scan", tuple(lv), hello_ms, tx_on)):
            # a new fartd: full sensitivity. The same fartd (the control
            # channel right after the association) keeps the RX gain that
            # decodes the peer (simulation at 30 cm: the reset
            # to full gain after the association overloaded the listener
            # with the PA levels of the caller, "peer lost"); without
            # frames for scan_hold_s it goes back to full gain anyway.
            self.scan.reset_rx()
        if self.dir:
            self.scan.set_control(self.ctl_choose())
            self.log("ctl_level", level=self.scan.ctl, why=tag, hs=self.peer_hs,
                     floor=self.ctl_floor)
        else:
            self.scan.set_control(None)
            if self.ft_role:
                # the roles: the strongest allowed level first, downwards
                self.scan.tries = int(float(self.conf["call_tries" if self.ft_role == "caller"
                                                      else "answer_tries"]))
                self.scan.restart(time.monotonic(), down=True)
        # The silent LISTENER: fartd with the transmitter off (it receives,
        # the neighbour table fills from the HELLOs of a caller).
        txl, r = self.scan.tick(time.monotonic())
        self.start_fartd(("scan", tuple(lv), hello_ms, tx_on), 1, lv[-1], hello_ms, tag,
                         len(lv) > 1 or self.levels[lv[-1]]["pa"], start=txl, r=r,
                         tx_on=tx_on)
        self.scan_on = True

    # ---- rendezvous

    def identity(self):
        """The callsign, the node address and the IPv4 address that fartd
        has now: with address = auto they are not in fartd.ini, and fartd
        can move to another address than its callsign gives (a conflict).
        Asked at the start of the wait and at every look at the neighbour
        table, so the messages always carry what fartd has."""
        try:
            st = self.fartd.q("status", 1.0).get("status", {})
        except (OSError, ValueError, AttributeError):
            return
        if not isinstance(st, dict):
            return
        old = (self.callsign, self.addr, self.ipv4)
        if st.get("callsign"):
            self.callsign = str(st["callsign"])
        if addr_int(st.get("address")) is not None:
            self.addr = "0x%04x" % addr_int(st["address"])
        ip = str(st.get("ipv4") or "").split("/")[0]
        if ip and ip != "-":
            self.ipv4 = ip
        if (self.callsign, self.addr, self.ipv4) != old:
            self.log("identity", callsign=self.callsign, addr=self.addr, ipv4=self.ipv4,
                     unit=unit_id(self.callsign, self.addr),
                     addr_state=st.get("address_state"), addr_source=st.get("address_source"))
            self.set_status(callsign=self.callsign, addr=self.addr)

    def wait_peer(self):
        """WAIT: returns when associated (self.peer, role, run id set)."""
        self.dir = None
        self.ev = None
        self.peer = None
        self.offset = 0.0
        # Nothing of the last run may leak into the next one (once
        # the meta of the failed run made set_t0 write to a run dir of None
        # at the next association: TypeError, the runner ended).
        self.meta = None
        self.t0 = None
        self.plan = None
        self.plan_acked = False
        self.accept_msg = None
        self.ctl_floor = 0
        self.ctl_top_logged = False
        self.lt_off = None
        # the end message of the last run must not end this wait (LISTENER)
        self.peer_end = None
        self.listen_tx = False
        self.txl_hist = []
        self.t_call = time.monotonic()
        self.call_heard = False
        state = {"listener": "listening", "caller": "calling"}.get(self.ft_role, "waiting")
        self.set_status(force=True, state=state, role="", run="", peer="", step=0,
                        steps=0, step_name="", test="", link="", plan="")
        if self.ft_role == "listener":
            # A fresh fartd with the transmitter off: nothing of the last
            # run (neighbour table, TX level), full RX gain.
            self.fartd.stop()
        self.start_control("wait")
        self.identity()
        self.log("wait", since=utc_iso(self.since), pa_local=self.pa_local,
                 levels=self.scan.levels, rx_states=self.scan.rx_states,
                 ft_role=self.ft_role, run_no=self.run_no + 1)
        # The LISTENER listens until it is stopped; the others give up.
        deadline = float("inf") if self.ft_role == "listener" else \
            time.monotonic() + float(self.conf["wait_max_h"]) * 3600
        cand = {}
        next_nb = 0
        plan_sent = None
        while True:
            self.check_stop()
            if time.monotonic() > deadline:
                raise Stop("no peer heard within %s h" % self.conf["wait_max_h"])
            now = time.monotonic()
            if self.ft_role == "listener" and self.listen_tx and \
                    now - max(self.t_answer, self.t_peer_msg) > float(self.conf["answer_s"]):
                self.listen_off("no answer from the caller in %s s" % self.conf["answer_s"])
                cand = {}
                plan_sent = None
            if now >= next_nb:
                next_nb = now + 2.0
                try:
                    nbs = self.fartd.q("neighbours").get("neighbours", [])
                except (OSError, ValueError):
                    nbs = []
                if not self.fartd.running():
                    raise RuntimeError("fartd exited while waiting")
                self.identity()
                if self.ft_role == "caller" and not self.call_heard and \
                        any(nb.get("ipv4") for nb in nbs):
                    self.call_heard = True
                    self.log("call_heard", after_s=round(now - self.t_call, 1),
                             nbs=[nb.get("callsign") for nb in nbs if nb.get("ipv4")])
                if self.ft_role == "listener" and not self.listen_tx:
                    # Silent: only a station that we decode now (its HELLO
                    # with an IPv4 address) turns the transmitter on.
                    fresh = [nb for nb in nbs if nb.get("ipv4") and
                             isinstance(nb.get("last_heard_s"), (int, float)) and
                             nb["last_heard_s"] < 3 * float(self.conf["wait_hello_s"]) + 2]
                    if fresh:
                        self.listen_on(fresh[0])
                    nbs = fresh if self.listen_tx else []
                for nb in nbs:
                    ip = nb.get("ipv4")
                    if ip:
                        ip = ip.split("/")[0]
                        cand[ip] = nb
                        self.send("hello", to=ip, since=self.since, waited=self.waited(), addr=self.addr,
                                  ipv4=self.ipv4, sched=self.sched, pa=self.pa_local,
                                  be=self.backend, ver=VERSION, sv=SCHED_VERSION)
                if plan_sent:
                    self.send("plan", to=plan_sent["ipv4"], **plan_sent["msg"])
            if self.ft_role == "caller":
                # how long this call goes on and over which levels, so
                # that the caller sees a listener that never answers
                lv = self.scan.levels
                self.set_status(call_s=round(now - self.t_call), call_heard=self.call_heard,
                                call_lv="-".join(dict.fromkeys(
                                    LEVEL_SHORT.get(x, x) for x in (lv[0], lv[-1]))) if lv else "")
            self.set_status(wait_s=round(time.time() - self.since))
            m = self.recv(0.3)
            if not m:
                continue
            typ = m.get("type")
            if typ == "hello" and m.get("ipv4"):
                # Who waited longer leads: compared in seconds of waiting, not
                # in clock times (the clocks of the units may differ).
                # With the roles the CALLER leads (rank 0), the LISTENER
                # follows (rank 2), a unit without a role is between.
                rank = {"caller": 0, "listener": 2}
                me = (rank.get(self.ft_role, 1), -self.waited(), int(str(self.addr), 0))
                ow = m.get("waited")
                if not isinstance(ow, (int, float)):
                    ow = time.time() - m.get("since", time.time())
                other = (rank.get(m.get("fr") or "", 1), -ow, int(str(m.get("addr", "0")), 0))
                if m.get("sv") != SCHED_VERSION:
                    self.log("version_mismatch", peer=m)
                    continue
                if me < other and not plan_sent:
                    run_id = utc_id()
                    steps = build_steps(self.conf, self.sched, self.a.profiles)
                    msg = {"run_id": run_id, "sched": self.sched, "sv": SCHED_VERSION,
                           "hash": steps_hash(steps), "pa_a": self.pa_local,
                           "pa_b": bool(m.get("pa")), "a_addr": self.addr,
                           "a_ipv4": self.ipv4, "a_call": self.callsign,
                           "a_be": self.backend,
                           "profiles": self.a.profiles,
                           "t0": round(self.lnow(), 3)}     # t = 0 of the run
                    plan_sent = {"ipv4": m["ipv4"], "msg": msg, "peer": m}
                    self.send("plan", to=m["ipv4"], **msg)
                    self.log("plan_sent", plan=msg, peer_call=m.get("call"))
                elif me > other:
                    # The peer will lead; say hello again so it sees us.
                    self.send("hello", to=m["ipv4"], since=self.since, waited=self.waited(),
                              addr=self.addr,
                              ipv4=self.ipv4, sched=self.sched, pa=self.pa_local,
                              be=self.backend, ver=VERSION, sv=SCHED_VERSION)
            elif typ == "plan" and not plan_sent:
                if m.get("sv") != SCHED_VERSION:
                    continue
                if self.ft_role == "listener" and not self.listen_tx:
                    continue            # silent: never answers a plan
                self.role = "B"
                self.peer = {"ipv4": m["a_ipv4"], "addr": m["a_addr"], "call": m.get("a_call"),
                             "backend": m.get("a_be")}
                self.pa_both = bool(m.get("pa_a")) and bool(m.get("pa_b")) and self.pa_local
                self.sched_peer = m.get("sched")
                if self.sched != m.get("sched"):
                    self.log("schedule_of_leader", mine=self.sched, leader=m.get("sched"))
                self.sched = m.get("sched")
                self.a.profiles = m.get("profiles") or None
                self.run_id = m["run_id"]
                steps = build_steps(self.conf, self.sched, self.a.profiles)
                if steps_hash(steps) != m.get("hash"):
                    self.log("plan_mismatch", hash=steps_hash(steps), leader=m.get("hash"))
                    self.peer = None
                    continue
                self.accept_msg = {"to": m["a_ipv4"], "run_id": self.run_id,
                                   "addr": self.addr, "ipv4": self.ipv4, "pa": self.pa_local,
                                   "be": self.backend}
                self.send("accept", **self.accept_msg)
                self.open_run(m)
                self.time_sync()
                # t = 0 in leader time; known here only after the sync
                if isinstance(m.get("t0"), (int, float)):
                    self.set_t0(m["t0"])
                return
            elif typ == "accept" and plan_sent and m.get("run_id") == plan_sent["msg"]["run_id"]:
                self.role = "A"
                p = plan_sent["peer"]
                # start of B in our monotonic clock (no wall clocks)
                pw = p.get("waited")
                self.peer_start_mono = p["_m"] - pw if isinstance(pw, (int, float)) else None
                self.peer = {"ipv4": p["ipv4"], "addr": p["addr"], "call": p.get("call"),
                             "backend": m.get("be") or p.get("be")}
                self.pa_both = plan_sent["msg"]["pa_a"] and bool(m.get("pa"))
                self.run_id = plan_sent["msg"]["run_id"]
                self.t0 = float(plan_sent["msg"]["t0"])     # open_run writes it
                self.open_run(plan_sent["msg"])
                return

    def listen_on(self, nb):
        """LISTENER: a caller is heard (its HELLO decoded): the transmitter
        on, the strongest allowed level first."""
        try:
            self.fartd.cmd("tx on")
        except (OSError, ValueError) as e:
            self.log("listen_error", error=str(e)[:120])
            return
        self.listen_tx = True
        self.t_answer = time.monotonic()
        k = self.fartd.key
        if isinstance(k, tuple) and len(k) == 4:
            self.fartd.key = k[:3] + (True,)   # fartd now as if started with TX
        self.scan.tries = int(float(self.conf["answer_tries"]))
        self.scan.restart(time.monotonic(), down=True)
        self.log("caller_heard", nb={k2: nb.get(k2) for k2 in (
            "addr", "callsign", "ipv4", "last_heard_s", "rssi_dbfs", "snr_db")},
            txl=self.scan.txl, rx=self.rx["r"], pa_local=self.pa_local)
        snr = nb.get("snr_db")
        snr = round(snr, 1) if isinstance(snr, (int, float)) and math.isfinite(snr) else None
        if not self.pa_local:
            # A caller heard only at its PA levels: the answer at b+9,
            # 87 dB weaker, never arrives, and neither operator sees why. The PA stays off: it needs the lock and the antenna
            # answer of this operator.
            self.log("answer_no_pa", callsign=nb.get("callsign"), snr_db=snr,
                     rssi_dbfs=nb.get("rssi_dbfs"), txl=self.scan.txl, why=self.pa_why,
                     levels=self.scan.levels)
        self.set_status(force=True, state="answering", peer=nb.get("callsign") or "",
                        heard_snr=snr, heard_call=nb.get("callsign") or "")

    def listen_off(self, why):
        """LISTENER: silent again (the caller went away or never answered)."""
        try:
            self.fartd.cmd("tx off")
        except (OSError, ValueError) as e:
            # cannot switch it off: a fresh silent fartd
            self.log("listen_error", error=str(e)[:120])
            self.fartd.stop()
            self.listen_tx = False
            self.start_control("wait")
        self.listen_tx = False
        k = self.fartd.key
        if isinstance(k, tuple) and len(k) == 4:
            self.fartd.key = k[:3] + (False,)
        self.heard_n += 1
        self.log("listen_silent", why=why, heard_n=self.heard_n, pa_local=self.pa_local)
        self.set_status(force=True, state="listening", peer="", heard_n=self.heard_n)

    def open_run(self, plan):
        if self.role == "B":
            self.t0 = None          # after the clock sync
        # One directory per run, never reused: a second run with the same
        # id (a wrong clock, two runs in one second) gets a suffix.
        base = os.path.join(self.state_dir, "%s-%s" % (self.run_id,
                                                       unit_id(self.callsign, self.addr)))
        self.dir, n = base, 1
        while os.path.exists(self.dir):
            n += 1
            self.dir = "%s.%d" % (base, n)
        os.makedirs(os.path.join(self.dir, "iq"))
        self.run_no += 1
        self.heard_n = 0
        self.status["heard_n"] = 0
        self.ev = JsonLog(os.path.join(self.dir, "events.jsonl"), self.trel)
        self.steps_log = JsonLog(os.path.join(self.dir, "steps.jsonl"), self.trel)
        self.bat.log = JsonLog(os.path.join(self.dir, "battery.jsonl"), self.trel)
        self.mon.rel = self.trel
        self.peer_end = None
        self.iq_left = int(float(self.conf["iq_budget_mb"]) * 1e6)
        self.results = []
        try:
            shutil.copy(self.a.conf, os.path.join(self.dir, "field-test.conf"))
        except OSError:
            pass
        gitrev = ""
        try:
            with open(self.a.gitrev) as f:
                gitrev = f.read().strip()
        except OSError:
            pass
        if not self.pa_both:
            why = self.pa_why or "other unit"
            self.pa_why = why
            # The peer sends the bench level only from now on.
            self.scan.peer_levels(["bench"], self.x_est())
        self.plan = None
        self.plan_acked = False
        meta = {"run_id": self.run_id, "unit": unit_id(self.callsign, self.addr),
                "host": self.host, "callsign": self.callsign,
                "role": self.role, "addr": self.addr, "ipv4": self.ipv4,
                "peer": self.peer, "backend": self.backend, "backends": self.backends(), "schedule": self.sched, "schedule_version": SCHED_VERSION,
                "profiles_override": self.a.profiles, "plan": plan,
                "pa_conf": self.pa_conf, "antenna": self.antenna, "pa_local": self.pa_local,
                "pa_both": self.pa_both, "pa_why": self.pa_why, "levels": self.levels,
                "version": VERSION, "gitrev": gitrev, "started": utc_iso(),
                "waiting_since": utc_iso(self.since), "rtc_ok": time.gmtime().tm_year >= 2026,
                "ft_role": self.ft_role, "run_no": self.run_no,
                "session": os.path.basename(self.session.path),
                "session_start": utc_iso(self.t_start),
                "session_s": round(time.monotonic() - self.since_mono, 1),
                "answer_s": None if not self.listen_tx else
                round(time.monotonic() - self.t_answer, 1),
                "assoc_txl": self.txl, "assoc_rx": self.rx["r"],
                "gnss": gnss_fix(self.a.logger_status), "conf": self.conf,
                # the carrier of the operator (fartd.ini or radio.ini of SET),
                # never one of the test's own
                "radio": self.radio}
        self.meta = meta
        if self.t0 is not None:
            self.set_t0(self.t0)
        write_atomic(os.path.join(self.dir, "meta.json"), json.dumps(clean(meta), indent=1))
        self.log("associated", run=self.run_id, role=self.role, peer=self.peer,
                 pa_both=self.pa_both, pa_why=self.pa_why, ft_role=self.ft_role,
                 run_no=self.run_no, dir=os.path.basename(self.dir), txl=self.txl,
                 rx=self.rx["r"])
        self.set_status(force=True, state="running", role=self.role, run=self.run_id,
                        peer=self.peer.get("call") or self.peer["ipv4"], run_no=self.run_no)

    def set_t0(self, t0):
        """t = 0 of the run (leader time). The time base of the logs (t_rel);
        the local clocks at t = 0 are kept for reference only, the wall
        time of t = 0 goes into notes.yaml of the report (written down by
        the operator)."""
        self.t0 = float(t0)
        if self.meta is not None and self.dir:
            self.meta["t0"] = {"leader_s": round(self.t0, 3),
                               "local_utc_at_t0": utc_iso(self.wall_of(self.t0)),
                               "clock_offset_s": round(self.offset, 4),
                               "gnss": gnss_fix(self.a.logger_status)}
            try:
                write_atomic(os.path.join(self.dir, "meta.json"),
                             json.dumps(clean(self.meta), indent=1))
            except OSError:
                pass

    def time_sync(self, n=5):
        """B: offset to the clock of A, from the exchange with the lowest RTT."""
        best = None
        got = 0
        kept, self.backlog = self.backlog, []
        self.in_sync = True
        try:
            best, got = self.time_sync_loop(n, kept)
        finally:
            self.in_sync = False
            self.backlog = kept + self.backlog
        if best:
            self.offset = best[1]
            self.sync_rtt = best[0]
            self.sync_mono = time.monotonic()
            self.log("time_sync", rtt_s=round(best[0], 3), offset_s=round(best[1], 3),
                     exchanges=got)
            if self.meta is not None:
                self.meta["clock_offset_s"] = round(best[1], 3)
        elif self.lt_off is not None:
            # In a field run at 433 m no answer came, B went on with
            # offset 0 (its clock 31 s ahead) and took every "next" of A for an old
            # repeat. The clock of A in its messages is good to the delivery
            # time (well below a second), and follow() checks it again.
            self.offset = self.lt_off
            self.log("time_sync_failed", offset_s=round(self.offset, 3), source="messages")
        else:
            self.log("time_sync_failed", offset_s=round(self.offset, 3), source="none")
        return best is not None

    def time_sync_loop(self, n, kept):
        best = None
        got = 0
        miss = 0
        for i in range(n + 7):
            if best and got >= 3 and best[0] < 3.0:
                break
            if miss >= 2 and self.scan.ctl:
                # no answer twice: our level may not reach A
                self.ctl_raise("no answer to the clock query")
                miss = 0
            t1 = time.monotonic()
            self.send("tq", t1=t1)
            t_end = time.monotonic() + 2.5
            miss += 1
            while time.monotonic() < t_end:
                self.check_stop()
                m = self.recv(0.3)
                if m and m.get("type") != "tr":
                    # the plan of A can come here and must not be lost
                    kept.append(m)
                    continue
                if m and m.get("type") == "tr" and m.get("t1") == t1:
                    got += 1
                    miss = 0
                    t4 = m["_m"]
                    rtt = (t4 - t1) - (m["t3"] - m["t2"])
                    off = ((m["t2"] - t1) + (m["t3"] - t4)) / 2.0
                    if best is None or rtt < best[0]:
                        best = (rtt, off)
                    break
        return best, got

    # ---- the run

    def run_once(self):
        steps = build_steps(self.conf, self.sched, self.a.profiles)
        self.steps = steps
        self.verdicts = {}
        self.sums = {}
        self.own_sums = {}         # this unit's summary of each step that ran
        self.step_no = 0
        self.run_t0 = time.monotonic()
        self.a_st = {}             # A: start time of the run of each step
        self.b_has = {}            # A: the verdicts B has confirmed
        self.b_sum_left = []       # A: summaries B still has pending
        self.sum_pending = {}      # B: summaries A has not confirmed
        self.pa_abort = None
        for s in steps:
            self.results.append(["..", s["name"], "", ""])
        self.set_status(force=True, steps=len(steps))
        for s in steps:
            if self.levels[s["level"]]["pa"] and not self.pa_both:
                self.set_verdict(s, "skip", "PA not allowed: " + (self.pa_why or "other unit"))
        self.start_control()
        if self.role == "A":
            self.make_plan(steps)
            return self.lead(steps)
        return self.follow(steps)

    # ---- the plan from the measured path

    def backends(self):
        """The radio backend of each unit, {"A": .., "B": ..} (None: a peer
        that did not say)."""
        peer = (self.peer or {}).get("backend")
        return {"A": self.backend if self.role == "A" else peer,
                "B": self.backend if self.role == "B" else peer}

    def make_plan(self, steps):
        """A: the levels of the run from x of both directions (ours, and
        the peer's in its messages): too strong or too weak levels and
        steps are skipped, the others run with the RX reduction for the
        target. Waits up to 10 s for the numbers of the peer."""
        t_end = time.monotonic() + 5.0
        while self.peer_x is None and time.monotonic() < t_end:
            self.check_stop()
            self.recv(0.3)
            self.set_status(test="plan")
        x_a, x_b = self.x_est(), self.peer_x
        nf_a, nf_b = self.nf0, self.peer_nf
        lv = [n for n in self.order if not self.levels[n]["pa"] or self.pa_both]
        be = self.backends()
        for s in steps:
            why = backend_skip(s["profile"], be)
            if why and s["k"] not in self.verdicts:
                self.set_verdict(s, "skip", why)
        pl = plan_levels(lv, self.deltas, x_a, x_b, nf_a, nf_b, self.conf, self.rmax)
        st = {}
        for s in steps:
            rec = pl.get(s["level"])
            if rec is None or s["k"] in self.verdicts:
                continue
            why = rec["why"] if not rec["run"] else \
                "too weak to link" if step_weak(s["profile"], rec, nf_a, nf_b, self.conf) \
                else ""
            st[s["k"]] = {"skip": why, "rx": rx_text(rec["r_a"], rec["r_b"])}
        # The time budget (a hard rule): from the start of the later unit,
        # rendezvous and plan included.
        # The budget of this run: from the start of the later unit for the
        # first run (rendezvous included), from the association for a run
        # after a failed one (it must not pay for the earlier attempts).
        now = time.monotonic()
        if self.runs_done == 0:
            elapsed = now - max(self.since_mono, self.peer_start_mono or self.since_mono)
        else:
            elapsed = now - self.run_t0
        budget = budget_s(self.conf, self.sched) - elapsed - END_S
        run_levels = [n for n in lv if pl[n]["run"]]
        cands = [x for x in steps if x["k"] in st and not st[x["k"]]["skip"]]
        blocks, t_steps = select_steps(cands, run_levels, self.sched, budget)
        chosen = {k for _, ks in blocks for k in ks}
        for x in cands:
            if x["k"] not in chosen:
                st[x["k"]]["skip"] = "not in the time budget"
        t_est = elapsed + t_steps + END_S
        plan = {"backend": be, "x_a": x_a, "x_b": x_b, "nf_a": nf_a, "nf_b": nf_b, "target": self.target,
                "rmax": self.rmax, "levels": pl, "range": plan_range(pl, lv),
                "deltas": {n: round(self.deltas[n], 1) for n in lv}, "steps": st,
                "blocks": blocks, "n": len(chosen), "budget_s": budget_s(self.conf, self.sched),
                "elapsed_s": round(elapsed, 1), "t_est_s": round(t_est, 1)}
        self.log("plan_time", budget=budget_s(self.conf, self.sched), elapsed=round(elapsed, 1),
                 steps_s=t_steps, t_est=round(t_est, 1), blocks=blocks)
        self.take_plan(plan, steps)

    def plan_compact(self):
        p = self.plan
        # small (one MPDU): the skips and the reasons come with the verdicts
        return {"range": p["range"], "x": [p["x_a"], p["x_b"]], "be": p.get("backend"), "nf": [p["nf_a"], p["nf_b"]],
                "n": p.get("n"), "t_est_s": p.get("t_est_s")}

    def take_plan(self, plan, steps):
        """Apply a plan (A: own; B: the compact one of A)."""
        if "levels" not in plan:          # compact (B)
            plan = {"range": plan.get("range"), "backend": plan.get("be"), "x_a": (plan.get("x") or [None, None])[0],
                    "x_b": (plan.get("x") or [None, None])[1],
                    "nf_a": (plan.get("nf") or [None, None])[0],
                    "nf_b": (plan.get("nf") or [None, None])[1],
                    "n": plan.get("n"), "t_est_s": plan.get("t_est_s"),
                    "steps": {int(k): {"rx": v, "skip": (plan.get("skip") or {}).get(k, "")}
                              for k, v in (plan.get("rx") or {}).items()}}
        self.plan = plan
        for k, v in plan["steps"].items():
            if k >= len(steps):
                continue
            if v["skip"] and self.role == "A":
                self.set_verdict(steps[k], "skip", v["skip"], v["rx"])
            elif self.results[k][0] == "..":
                self.results[k][3] = v["rx"]
        self.log("plan", plan=plan)
        try:
            write_atomic(os.path.join(self.dir, "plan.json"), json.dumps(clean(plan), indent=1))
            if self.meta is not None:
                self.meta["plan"] = plan
                write_atomic(os.path.join(self.dir, "meta.json"),
                             json.dumps(clean(self.meta), indent=1))
        except OSError:
            pass
        txt = plan.get("range") or ""
        if plan.get("t_est_s"):
            txt = "%s %.1fm" % (txt, plan["t_est_s"] / 60.0)
        self.set_status(force=True, plan=txt, steps=plan.get("n") or 0, step=0)

    def set_verdict(self, s, v, why, rx=None):
        if rx is None:
            rx = self.results[s["k"]][3] if len(self.results[s["k"]]) > 3 else ""
        self.verdicts[s["k"]] = (v, why, rx)
        self.results[s["k"]] = [v, s["name"], why, rx]
        self.set_status(force=True)

    def vlist(self):
        return {str(k): list(v) for k, v in self.verdicts.items()}

    def copy_verdicts(self, steps, vd):
        for k, v in (vd or {}).items():
            k = int(k)
            if k < len(steps):
                v = list(v) + [""] * (3 - len(v))
                self.verdicts[k] = tuple(v[:3])
                self.results[k] = [v[0], steps[k]["name"], v[1],
                                   v[2] or self.results[k][3]]

    def lead(self, steps):
        """A: one block after the other (a profile, its planned levels),
        each announced with "next" (block, steps, start time) until B
        answers, then the end."""
        blocks = list((self.plan or {}).get("blocks") or [])
        bi = 0
        prev = -1
        on_step = None          # the block whose fartd runs (None = control)
        while True:
            blk = None
            while bi < len(blocks):
                prof, ks = blocks[bi]
                ks = [k for k in ks if k not in self.verdicts]
                if ks:
                    blk = (bi, prof, ks)
                    break
                bi += 1
            # checkpoint: next (or end) until the follower answers. After a
            # fallback both run a fresh control fartd: B's answer gets more
            # time to leave before both restart.
            msg = {"k": blk[0] if blk else -1, "steps": blk[2] if blk else [],
                   "want": prev, "t_start": self.lnow() + 2.5}
            fall_t = time.monotonic() + (8.0 + 3 * self.slow_s() if on_step is not None
                                         else 1e9)
            end_t = time.monotonic() + 25.0     # the end: B may be gone
            if on_step is not None:
                # and the fallback first, and the search on the control
                # channel
                end_t += 8.0 + float(self.conf["scan_hold_s"])
            lost_t = None
            ack = None
            next_send = 0
            t_wait = time.monotonic()
            t_quiet_log = t_wait
            while ack is None:
                self.check_stop()
                now = time.monotonic()
                if on_step is not None and now > fall_t:
                    self.log("fallback", block=on_step)
                    self.set_status(force=True, link="search", test="fallback")
                    self.start_control("control-%d" % on_step)
                    on_step = None
                if on_step is None and lost_t is None:
                    lost_t = time.monotonic() + float(self.conf["lost_s"])
                if blk is None and now > end_t:
                    self.log("end_unacked")
                    return "peer lost"
                if lost_t and now > lost_t:
                    return "peer lost"
                if self.peer_end and self.peer_end.get("k") == -2:
                    return "peer stopped: %s" % self.peer_end.get("reason")
                if on_step is None:
                    self.ctl_check(now - t_wait)
                    if now - t_quiet_log > 30.0:
                        t_quiet_log = now
                        self.log("no_answer", k=msg["k"], waited_s=round(now - t_wait),
                                 txl=self.txl, rx=self.rx["r"])
                if now >= next_send:
                    # A fresh start time in each repeat: B may read an old
                    # repeat late and must still have time to answer.
                    # B answers with an ack, summaries and a time query:
                    # on P1 a full message takes about 1 s.
                    slow = self.slow_s()
                    msg["t_start"] = self.lnow() + (min(8.0, 2.5 + 3 * slow)
                                                    if on_step is not None else 6.0)
                    self.send("next" if blk else "end", **self.ctl_fields(msg))
                    next_send = now + max(1.5, 3 * slow)
                self.set_status(test="checkpoint")
                m = self.recv(0.3)
                self.take_ctl(steps, m)
                if m and m.get("type") in ("ack", "endack") and m.get("k") == msg["k"]:
                    ack = m
            if blk is None:
                # The final verdicts and B's last summaries until B has them
                # all and confirms (fin), at most 15 s: B lingers for them.
                msg["fin"] = 1
                t_fin = time.monotonic() + 15.0
                last = [ack]
                while time.monotonic() < t_fin:
                    done = (last[-1].get("fin") and not last[-1].get("sum_left") and
                            not vd_page(self.verdicts, self.b_has))
                    if done:
                        break
                    self.send("end", **self.ctl_fields(msg))

                    def h(m):
                        self.take_ctl(steps, m)
                        if m.get("type") == "endack":
                            last.append(m)
                    self.pump_until(time.monotonic() + 1.0, h)
                self.log("end_final", confirmed=bool(last[-1].get("fin")),
                         sums_left=last[-1].get("sum_left"),
                         verdicts_left=len(vd_page(self.verdicts, self.b_has, 999)))
                return "done"
            prev = blk[0]
            if ack.get("pa_abort"):
                self.abort_pa("B: " + ack["pa_abort"], -1)
                continue        # the block again, without its PA steps
            bi += 1
            on_step = blk[0]
            self.do_block(blk[0], blk[2], ack.get("t_start") or msg["t_start"])

    def drain(self, until):
        """Wait (bounded) until fartd has sent its queue."""
        while time.monotonic() < until:
            try:
                if not self.fartd.q("status", 1.0)["status"].get("queue_len"):
                    return True
            except (OSError, ValueError, KeyError, AttributeError):
                return False
            time.sleep(0.1)
        self.log("drain_timeout")
        return False

    def slow_s(self):
        """Airtime of a full control message on the running profile (the
        control fartd runs on P1): about 1 s on P1."""
        return airtime(getattr(self, "cur_profile", None) or 1, MSG_MAX)

    def send_stop(self, why):
        """The operator stopped (or the battery): the other unit ends too.
        A few repeats, and time for them to leave before fartd stops."""
        for _ in range(3):
            self.send("end", k=-2, reason=why)
            t_end = time.monotonic() + 1.0
            while time.monotonic() < t_end:
                try:
                    if not self.fartd.q("status", 1.0)["status"].get("queue_len"):
                        break
                except (OSError, ValueError, KeyError):
                    break
                time.sleep(0.1)
            time.sleep(0.3)

    def ctl_fields(self, msg):
        """A: a control message with the page of verdicts B still needs,
        the summaries of B that A has, and the small plan until B has it.
        Each message fits in one MPDU (MSG_MAX)."""
        m = dict(msg)
        m["vd"] = vd_page(self.verdicts, self.b_has)
        # only the summaries B still has pending (it lists them)
        m["sum_ok"] = sorted(k for k in self.b_sum_left if "B" in self.sums.get(k, {}))
        if self.plan and not self.plan_acked:
            m["plan"] = self.plan_compact()
        return m

    def take_ctl(self, steps, m):
        """A: what B confirms (verdicts, plan) and its summaries."""
        if not m:
            return
        if m.get("type") == "sum":
            self.take_sum(steps, m)
        for k, h in (m.get("vd_ok") or {}).items():
            try:
                k = int(k)
            except ValueError:
                continue
            if k in self.verdicts and vd_hash(self.verdicts[k]) == h:
                self.b_has[k] = list(self.verdicts[k])
        if m.get("plan_ok"):
            self.plan_acked = True
        if isinstance(m.get("sum_left"), list):
            self.b_sum_left = [k for k in m["sum_left"] if isinstance(k, int)]

    def abort_pa(self, why, after):
        """No more PA steps in this run (battery sag, no battery reading)."""
        if not self.pa_abort:
            self.pa_abort = why
            self.log("pa_abort", reason=why)
        for x in self.steps:
            if self.levels[x["level"]]["pa"] and x["k"] > after and \
                    (x["k"] not in self.verdicts or self.verdicts[x["k"]][0] == ".."):
                self.set_verdict(x, "skip", self.pa_abort)

    def take_sum(self, steps, m):
        """B's summaries of a block: {step: summary}."""
        sm = m.get("sum")
        if m.get("sk") is None or m["sk"] < 0 or not isinstance(sm, dict):
            return
        for k, x in sm.items():
            k = int(k)
            if not isinstance(x, dict) or k >= len(steps):
                continue
            st = x.get("st")
            if k not in self.a_st or (st is not None and abs(st - self.a_st[k]) > 0.5):
                # B ran the block alone (our checkpoint did not get its
                # answer): not the run of this step.
                self.log("sum_other_run", k=k, st=st, ours=self.a_st.get(k))
                continue
            self.sums.setdefault(k, {})["B"] = x
            self.decide(steps[k])

    def decide(self, s):
        k = s["k"]
        if k in self.verdicts and self.verdicts[k][0] == "skip":
            return
        x = self.sums.get(k, {})
        if (x.get("B") or {}).get("skip"):
            self.abort_pa("B: " + x["B"]["skip"], k - 1)
            return
        if "A" not in x:
            return
        v, why = merge_verdict(s, x.get("A"), x.get("B"))
        if "B" not in x:
            why += " (no data of B)"
        rx = rx_text((x.get("A") or {}).get("rx"), (x.get("B") or {}).get("rx"))
        if self.verdicts.get(k) == (v, why, rx):
            return
        old = self.verdicts.get(k)
        self.set_verdict(s, v, why, rx)
        if old and old[1].startswith("no link") and not why.startswith("no link"):
            # The skips of an earlier "no link" of this step go.
            tag = "after no link on %s" % s["name"]
            for j, vv in list(self.verdicts.items()):
                if vv[0] == "skip" and vv[1] == tag:
                    del self.verdicts[j]
                    self.results[j] = ["..", self.steps[j]["name"], "", vv[2]]
        self.log("verdict", step=s["name"], k=k, v=v, why=why)
        if v == "fail" and why.startswith("no link") and conf_bool(self.conf, "skip_rule"):
            for j in skip_after_fail(self.steps, s):
                if j not in self.verdicts:
                    self.set_verdict(self.steps[j], "skip", "after no link on %s" % s["name"])

    def follow(self, steps):
        on_step = None
        last_k = -1
        last_t = 0.0
        while True:
            fall_t = time.monotonic() + (12.0 if on_step is not None else 1e9)
            lost_t = time.monotonic() + float(self.conf["lost_s"]) if on_step is None else None
            got = None
            while got is None:
                self.check_stop()
                now = time.monotonic()
                if on_step is not None and now > fall_t:
                    self.log("fallback", step=on_step)
                    self.set_status(force=True, link="search", test="fallback")
                    self.start_control("control-%d" % on_step)
                    on_step = None
                    lost_t = time.monotonic() + float(self.conf["lost_s"])
                if lost_t and now > lost_t:
                    return "peer lost"
                self.set_status(test="checkpoint")
                m = self.recv(0.3)
                if self.peer_end and self.peer_end.get("k") == -2:
                    return "peer stopped: %s" % self.peer_end.get("reason")
                if not m:
                    continue
                if m.get("run") != self.run_id:
                    continue
                if m.get("type") in ("next", "end"):
                    self.check_clock(m)
                if m.get("type") == "next" and \
                        (m.get("t_start") or 0) < self.lnow() + 1.0:
                    # An old repeat (from the backlog): no time to answer
                    # before the restart, the answer would be lost. A
                    # repeats it with a fresh start time.
                    self.n_stale += 1
                    if time.monotonic() - self.t_stale_log > 10.0:
                        self.t_stale_log = time.monotonic()
                        self.log("next_late", k=m.get("k"), n=self.n_stale,
                                 late_s=round(self.lnow() - (m.get("t_start") or 0), 2))
                    continue
                if m.get("type") in ("next", "end"):
                    got = m
            reply = self.follow_reply(steps, got)
            if got["type"] == "end":
                # Keep fartd a few seconds, so that the answer leaves (and
                # answer a repeated end).
                self.send("endack", **reply)
                self.send_sums()
                t_end = time.monotonic() + 18.0
                while time.monotonic() < t_end:
                    m = self.recv(0.3)
                    if m and m.get("type") == "end" and m.get("run") == self.run_id:
                        r2 = self.follow_reply(steps, m)
                        self.send("endack", **dict(r2, fin=m.get("fin")))
                        self.send_sums()
                        if m.get("fin") and not self.sum_pending and not m.get("vd"):
                            # the answer must still leave before fartd stops
                            t_end = min(t_end, time.monotonic() + 2.5)
                    self.set_status()
                return "done"
            self.send("ack", **reply)
            self.send_sums(1 if self.slow_s() > 0.4 else 3)
            # the clocks again at each checkpoint (one exchange, when the
            # ack and the summaries have left: resync_query())
            self.resync_due = True
            k = got["k"]
            if k == last_k and self.scan_on and self.scan.ctl:
                # A repeats a block we answered: our answer did not reach it
                self.ctl_raise("A repeats block %s" % k)
            if k == last_k and got["t_start"] < last_t + 5:
                continue        # a repeat of the next we already ran
            last_k = k
            last_t = got["t_start"]
            ks = [x for x in (got.get("steps") or []) if isinstance(x, int) and x < len(steps)]
            if not ks:
                continue
            on_step = k
            self.send_ack_repeat = reply
            self.do_block(k, ks, got["t_start"])

    def resync_query(self, t_start, handler):
        """B: the clock query of a checkpoint, sent when the MAC queue of
        fartd is empty, so that it does not wait behind the ack and the
        summaries: a query that waits on the way out and an answer that
        does not makes the clock of A look later than it is. The answer
        must come back 1 s before the restart at t_start."""
        t_last = time.monotonic() + (t_start - 1.0 - self.lnow())
        while time.monotonic() < t_last:
            try:
                n = self.fartd.q("status", 1.0)["status"].get("queue_len")
            except (OSError, ValueError, KeyError, AttributeError):
                return
            if not n:
                self.resync_t1 = time.monotonic()
                self.send("tq", t1=self.resync_t1)
                return
            self.pump_until(min(t_last, time.monotonic() + 0.2), handler)
        self.log("resync_skipped", why="queue not empty")

    def check_clock(self, m):
        """B: the leader time in a message of A is a little behind ours
        (the delivery, up to the MSDU lifetime of 10 s). Far off: the
        clock sync went wrong (31 s were seen), take the
        clock of A from its messages."""
        lt = m.get("lt")
        if not isinstance(lt, (int, float)):
            return
        skew = (self.lnow() - (time.monotonic() - m["_m"])) - lt
        if -0.5 <= skew <= 12.0:    # a MAC repeat takes up to 10 s
            return
        old = self.offset
        self.offset = self.lt_off if self.lt_off is not None else lt - m["_m"]
        self.log("clock_fix", skew_s=round(skew, 2), offset_s=round(self.offset, 3),
                 was_s=round(old, 3))

    def follow_reply(self, steps, got):
        """B: take a next or end (plan, verdicts, which summaries A has)
        and make the answer."""
        if got.get("plan") and not self.plan:
            self.take_plan(got["plan"], steps)
        vd = got.get("vd") or {}
        self.copy_verdicts(steps, vd)
        for k in got.get("sum_ok") or []:
            self.sum_pending.pop(k, None)
        return {"k": got["k"], "t_start": got.get("t_start"), "pa_abort": self.pa_abort,
                "plan_ok": self.plan is not None,
                "vd_ok": {k: vd_hash(v) for k, v in vd.items()},
                "sum_left": sorted(self.sum_pending)[:20]}

    def send_sums(self, n=3):
        """B: summaries that A has not confirmed, one step per message."""
        for k in sorted(self.sum_pending)[:n]:
            self.send("sum", sk=k, sum={str(k): self.sum_pending[k]})

    # ---- one step

    def r_for(self, level):
        """RX gain reduction for the peer at `level`, and the record of it."""
        delta = self.deltas[level]
        x = self.x_est()
        src = "own"
        if x is None and self.peer_x is not None:
            x, src = self.peer_x, "peer"
        r0 = want_reduction(x, delta, self.target, self.rmax) if x is not None else 0.0
        r = rx_setting(r0, self.lna_base, self.pga_base, self.rmax)["r"]
        return r0, {"x": x, "x_from": src if x is not None else None,
                    "level_dbm": round(self.dbm[level], 1), "delta": round(delta, 1), "r": r,
                    "expected_dbfs": None if x is None else round(x + delta - r, 1),
                    "target_dbfs": self.target}

    def do_block(self, b, ks, t_start):
        """A block: one fartd for the profile, the steps (levels) one after
        the other on a fixed timeline from the GO of the link check. The TX
        level and the RX gain change at run time (txpower, atten, rxgain),
        no restart. Returns the summaries {step: summary}."""
        steps = [self.steps[k] for k in ks]
        if self.role == "A":
            for k in ks:
                self.a_st[k] = t_start
        p = steps[0]["profile"]
        tag = "b%02d-p%d" % (b, p)
        self.set_status(force=True, step_name=steps[0]["name"], test="restart", link="")
        self.log("block_start", b=b, steps=ks, t_start=t_start)

        def h(m):
            if self.role == "B" and m.get("type") == "next" and m.get("k") == b:
                self.send("ack", **self.send_ack_repeat)
        if self.role == "B" and self.resync_due:
            self.resync_due = False
            self.resync_query(t_start, h)
        self.wait_leader(t_start, h)
        # Never stop fartd with control messages still queued (once
        # B's ack stayed in the queue at P1, A fell back, 100 s lost). The
        # link check waits 20 s for the peer, a few seconds late is fine.
        self.drain(time.monotonic() + 4.0)
        self.cur_profile = p
        # The highest level of the block decides about the PA of the ini;
        # the link check runs there (a weak first level would fail the
        # whole block), then the levels follow from the weakest.
        top = max((x["level"] for x in steps), key=lambda n: self.dbm[n])
        first = steps[0]["level"]
        self.p_idle = self.bat.idle_p()
        r0, _ = self.r_for(top)
        self.scan_on = False
        sums = {}
        try:
            self.start_fartd(("block", b, t_start), p, top, 2000, tag,
                             bool(self.levels[top]["pa"]), start=top, r=r0)
        except RuntimeError as e:
            self.log("block_error", b=b, error=str(e))
            for x in steps:
                sums[x["k"]] = {"link": False, "t": {}, "err": "fartd did not start",
                                "st": t_start}
                self.steps_log.write({"k": x["k"], "step": x["name"], "error": str(e),
                                      "run": self.run_id, "role": self.role})
            return self.block_end(b, sums)
        try:
            self.mon.set_file(os.path.join(self.dir, "frames-%02d-p%d-%s.jsonl" %
                                           (steps[0]["k"], p, first)))
            t_go, chk = self.link_check(steps[0])
            t0 = t_go
            for i, x in enumerate(steps):
                if t_go is None:
                    summ = {"link": False, "t": {}, "st": t_start, "rx": self.rx["r"]}
                    if chk.get("ovl"):
                        summ["ovl"] = chk["ovl"]
                    self.steps_log.write({"k": x["k"], "step": x["name"], "profile": p,
                                          "level": x["level"], "role": self.role,
                                          "run": self.run_id, "link": False, "rx_check": chk,
                                          "rx": dict(self.rx), "summary": summ,
                                          "t_end": utc_iso()})
                    sums[x["k"]] = summ
                    continue
                sums[x["k"]] = self.step_one(x, t0, t_start, chk if i == 0 else None)
                self.own_sums[x["k"]] = sums[x["k"]]
                t0 += step_time(p, self.sched)
        finally:
            with self.bat.lock:
                self.bat.pa_watch = None
            try:
                self.fartd.cmd("traffic off")
                self.fartd.cmd("iqtap off")
                self.fartd.cmd("tx on")
            except (OSError, ValueError):
                pass
            self.mon.set_file(None)
        return self.block_end(b, sums)

    def block_end(self, b, sums):
        if self.role == "A":
            for k, x in sums.items():
                self.sums.setdefault(k, {})["A"] = x
                self.decide(self.steps[k])
        else:
            self.drain(time.monotonic() + 8.0)
            # one step per message (one MPDU each); repeated until A has them
            for k, v in sums.items():
                self.sum_pending[k] = v
                self.send("sum", sk=k, sum={str(k): v})
        return {str(k): v for k, v in sums.items()}

    def step_one(self, s, t0, t_start, chk):
        """One level of a block from leader time t0: level and RX gain,
        the probe (two shello each, RSSI check), the tests."""
        k = s["k"]
        lv = self.levels[s["level"]]
        tag = "%02d-p%d-%s" % (k, s["profile"], s["level"])
        self.step_no += 1
        self.set_status(force=True, step=self.step_no, step_name=s["name"], test="level")
        self.log("step_start", k=k, step=s["name"], t0=t0)
        rec = {"k": k, "step": s["name"], "profile": s["profile"], "level": s["level"],
               "role": self.role, "run": self.run_id, "t_start": utc_iso(),
               "t_rel_start": self.trel(),
               "gnss": gnss_fix(self.a.logger_status)}
        r0, rec["rx_plan"] = self.r_for(s["level"])
        self.wait_leader(t0)
        # the start melody when the first measurement begins, a beep at
        # every other step (the operator may be far away)
        self.sound.play("start" if self.step_no == 1 else "step")
        self.mon.set_file(os.path.join(self.dir, "frames-%s.jsonl" % tag))
        end_l = t0 + step_time(s["profile"], self.sched) - STEP_GAP_S
        if lv["pa"] and not self.pa_abort and not self.bat.fresh():
            # linht-chargerd stopped answering: no sag watch, no PA.
            if self.role == "A":
                self.abort_pa("A: no battery reading", k)
            else:
                self.pa_abort = "no battery reading"
                self.log("pa_abort", reason=self.pa_abort)
        abort = lv["pa"] and (self.pa_abort or self.bat.sag_trip)
        if abort:
            # PA steps ended (battery): this unit keeps silent for the step.
            why = self.pa_abort or ("battery " + self.bat.sag_trip)
            try:
                self.fartd.cmd("tx off")
            except (OSError, ValueError):
                pass
            self.wait_leader(end_l)
            try:
                self.fartd.cmd("tx on")
            except (OSError, ValueError):
                pass
            summ = {"link": False, "t": {}, "skip": why, "st": t_start, "rx": self.rx["r"]}
            rec.update(summary=summ, t_end=utc_iso())
            self.steps_log.write(rec)
            return summ
        self.set_txl(s["level"])
        self.set_rx(r0, "step")
        if lv["pa"]:
            ref = self.bat.idle_ref()
            if ref:
                self.bat.sag_trip = None
                with self.bat.lock:
                    self.bat.pa_watch = (ref, self.a.ctl)
            rec["vbat_idle"] = ref
        self.bat.mark()
        self.bat.tag = tag
        # Probe: two shello each, then the RSSI of the peer's frames at this
        # level corrects the RX gain once.
        peer_addr = int(str(self.peer["addr"]), 0)
        for dt in (0.2, 0.9):
            self.wait_leader(t0 + dt)
            self.send("shello", k=k, heard=True)
        self.wait_leader(t0 + PROBE_S - 0.2)
        fr = [f for f in self.mon.frames_from(peer_addr, self.wall_of(t0) + 0.3)
              if f.get("rssi_dbfs") is not None]
        probe = {"r_start": self.rx["r"], "frames": len(fr), "rssi": None, "corrections": []}
        if fr:
            rssi = statistics.median(f["rssi_dbfs"] for f in fr[-5:])
            probe["rssi"] = round(rssi, 1)
            if rssi > float(self.conf["rx_overload_dbfs"]) or \
                    abs(rssi - self.target) > float(self.conf["rx_correct_db"]):
                old = self.rx["r"]
                if self.set_rx(max(0.0, min(self.rmax, old + rssi - self.target)), "probe"):
                    probe["corrections"].append({"from": old, "to": self.rx["r"],
                                                 "rssi": probe["rssi"]})
        probe["r"] = self.rx["r"]
        rec["rx_check"] = dict(chk or {}, probe=probe)
        rec["link"] = True
        try:
            summ = self.run_tests(s, t0 + PROBE_S, rec, tag)
        finally:
            with self.bat.lock:
                self.bat.pa_watch = None
            try:
                self.fartd.cmd("traffic off")
                self.fartd.cmd("iqtap off")
            except (OSError, ValueError):
                pass
        bs = self.bat.take()
        rec["battery"] = bat_stats(bs, rec.get("vbat_idle"))
        rec["battery"].update(bat_windows(bs, getattr(self, "windows", []),
                                          getattr(self, "p_idle", None)))
        if self.bat.sag_trip and lv["pa"]:
            rec["sag_trip"] = self.bat.sag_trip
            self.txl = "bench"      # the battery watch set level 0
            self.note_txl("bench", self.bat.sag_mono)
            if self.role == "A":
                self.abort_pa("A: battery " + self.bat.sag_trip, k)
            elif not self.pa_abort:
                self.pa_abort = "battery " + self.bat.sag_trip
                self.log("pa_abort", reason=self.pa_abort)
        try:
            rec["fartd_end"] = slim_all(self.fartd.q("all"))
        except (OSError, ValueError):
            pass
        rec["t_end"] = utc_iso()
        rec["t_rel_end"] = self.trel()
        rec["rx"] = dict(self.rx, lna_base=self.lna_base, pga_base=self.pga_base)
        summ["rx"] = self.rx["r"]
        summ["st"] = t_start
        summ["bat"] = rec["battery"].get("p_mean")
        summ["bat_tx"] = rec["battery"].get("p_tx")
        rec["summary"] = summ
        self.steps_log.write(rec)
        return summ

    def link_check(self, s):
        """Two-way contact on the step profile. Returns (GO time in leader
        time or None, RX check record). The RX gain is corrected here: the
        frames of the peer (shello, HELLO) give the RSSI at the step level;
        off the target by more than rx_correct_db it is set again. No
        frame: with energy above rx_energy_dbfs the receiver is overloaded
        (30 dB less gain), else the gain is searched around the start
        value."""
        k = s["k"]
        deadline = time.monotonic() + float(self.conf["link_timeout_s"])
        heard = two_way = False
        t_go = None
        next_send = 0
        go_sends = 0
        peer_addr = int(str(self.peer["addr"]), 0)
        r0 = self.rx["r"]
        t_set = time.time()
        t_g = 0.0
        t_try = time.monotonic() + 4.0
        tries = [20.0, -15.0, 40.0, -30.0]
        pmax = None
        chk = {"r_start": r0, "corrections": [], "rssi": None, "pmax": None, "ovl": None}
        ovl_db = float(self.conf["rx_overload_dbfs"])
        energy_db = float(self.conf["rx_energy_dbfs"])
        corr_db = float(self.conf["rx_correct_db"])
        self.set_status(force=True, test="link check", link="searching")

        def change(new, why):
            new = max(0.0, min(self.rmax, new))
            if abs(new - self.rx["r"]) < 3.0 or len(chk["corrections"]) >= 5:
                return False
            old = self.rx["r"]
            if self.set_rx(new, why):
                chk["corrections"].append({"from": old, "to": self.rx["r"], "why": why,
                                           "rssi": chk["rssi"], "pmax": pmax})
                return True
            return False

        while time.monotonic() < deadline:
            self.check_stop()
            now = time.monotonic()
            if now >= next_send:
                next_send = now + (0.4 if t_go else 1.0)
                if self.role == "A" and t_go is not None:
                    self.send("go", k=k, t_go=t_go)
                    go_sends += 1
                else:
                    self.send("shello", k=k, heard=heard)
            if self.role == "A" and t_go is not None and \
                    (go_sends >= 4 or self.lnow() > t_go - 0.3):
                break
            if now >= t_g:
                t_g = now + 0.5
                fr = [f for f in self.mon.frames_from(peer_addr, t_set + 0.3)
                      if f.get("rssi_dbfs") is not None]
                if fr:
                    rssi = statistics.median(f["rssi_dbfs"] for f in fr[-5:])
                    chk["rssi"] = round(rssi, 1)
                    chk["ovl"] = None
                    if (rssi > ovl_db or abs(rssi - self.target) > corr_db) and \
                            change(self.rx["r"] + rssi - self.target, "rssi"):
                        t_set = time.time()
                    t_try = now + 4.0
                else:
                    try:
                        p = self.fartd.q("phy", 1.0)["phy"].get("power_dbfs")
                    except (OSError, ValueError, KeyError):
                        p = None
                    if isinstance(p, (int, float)):
                        pmax = p if pmax is None else max(pmax, p)
                        chk["pmax"] = round(pmax, 1)
                    if pmax is not None and pmax > energy_db:
                        chk["ovl"] = "energy %.0f dBFS, no frames" % pmax
                    if now >= t_try:
                        t_try = now + 4.0
                        if pmax is not None and pmax > energy_db:
                            done = change(self.rx["r"] + 30.0, "overload")
                        else:
                            done = False
                            while tries and not done:
                                done = change(r0 + tries.pop(0), "search")
                        if done:
                            t_set = time.time()
                            pmax = None
            m = self.recv(0.2)
            self.set_status()
            if not m or m.get("run") != self.run_id:
                continue
            typ = m.get("type")
            if typ == "shello" and m.get("k") == k:
                heard = True
                if m.get("heard"):
                    two_way = True
            if self.role == "A":
                if (two_way or (typ == "goack" and m.get("k") == k)) and t_go is None:
                    t_go = self.lnow() + 2.0
                if typ == "goack" and m.get("k") == k and t_go is not None:
                    break
            else:
                if typ == "go" and m.get("k") == k:
                    t_go = m["t_go"]
                    for _ in range(2):
                        self.send("goack", k=k)
                    break
        chk["r"] = self.rx["r"]
        if heard:
            chk["ovl"] = None
        self.log("link", k=k, heard=heard, two_way=two_way, t_go=t_go, rx=chk)
        self.set_status(force=True, link="up" if t_go else "none")
        return t_go, chk

    def run_tests(self, s, t_go, rec, tag):
        p = s["profile"]
        tests, total = timeline(p, self.sched)
        out = {}
        summ_t = {}
        snrs = []
        ovl = None
        peer_addr = int(str(self.peer["addr"]), 0)
        self.windows = []          # (wall start, wall end, tx|rx|idle)
        for t in tests:
            self.wait_leader(t_go + t["off"])
            self.set_status(force=True, test=t["name"])
            end_l = t_go + t["off"] + t["slot"]
            self.windows.append((self.wall_of(t_go + t["off"]), self.wall_of(end_l),
                                 "idle" if "src" not in t else
                                 "tx" if t["src"] == self.role else "rx"))
            try:
                r = self.one_test(s, t, end_l, peer_addr, tag)
            except (OSError, ValueError, subprocess.SubprocessError) as e:
                r = {"error": str(e)[:200]}
            r["kind"] = t["kind"]
            r["plan"] = {k: v for k, v in t.items() if k not in ("kind", "name")}
            out[t["name"]] = r
            if r.get("snr_mean") is not None:
                snrs.append(r["snr_mean"])
            o = overload(r, self.conf)
            if o:
                r["overload"] = o
                ovl = ovl or "%s: %s" % (t["name"], o)
            if t["kind"] == "per" and r.get("role") == "receiver" and \
                    r.get("frames", 0) >= 3 and r.get("rssi_max") is not None and \
                    r["rssi_max"] <= float(self.conf["rx_overload_dbfs"]):
                self.add_sample(path_x(r["rssi_mean"], self.rx["r"], self.deltas[s["level"]]),
                                r["rssi_mean"], s["level"], self.rx["r"], t["name"])
            sm = {x: r[x] for x in ("ok", "per", "kbps", "loss", "rtt", "nf") if x in r}
            if sm:
                summ_t[t["name"]] = sm
            self.wait_leader(end_l)
        rec["tests"] = out
        summ = {"link": True, "t": summ_t,
                "snr": round(statistics.median(snrs), 1) if snrs else None}
        if ovl:
            summ["ovl"] = ovl
        return summ

    def iq_start(self, tag, name, seconds, rate):
        fmt = self.conf["iq_format"]
        bps = 4 if fmt == "sc16" else 8
        want = int(seconds * rate * bps)
        free = shutil.disk_usage(self.dir).free - float(self.conf["min_free_gb"]) * 1e9
        n = int(min(want, self.iq_left, max(0, free)))
        n -= n % bps
        if n < rate * bps * 0.2:
            self.log("iq_skipped", test=name, want=want, budget_left=self.iq_left,
                     free_above_min=int(free))
            return None
        path = os.path.join(self.dir, "iq", "%s-%s.%s" % (tag, name.replace(" ", "-"), fmt))
        self.fartd.cmd("iqtap %s %d %s" % (path, n, fmt))
        self.iq_left -= n
        meta = {"format": fmt, "sample_rate": rate, "start_utc": utc_iso(),
                "start_epoch": time.time(), "max_bytes": n, "test": name, "step": tag,
                "full_scale": 32767 if fmt == "sc16" else 1.0,
                # RX gain of the capture: input level = sample level + this
                "rx_reduction_db": self.rx["r"], "rx": self.rx,
                "rx_base": {"lna": self.lna_base, "pga": self.pga_base}}
        try:
            secs = ini_sections(self.base_ini)
            meta["center_hz"] = float(ini_get(secs, "radio", "center_hz", "nan"))
        except ValueError:
            pass
        with open(path + ".json", "w") as f:
            json.dump(meta, f)
        return path

    def drain(self, until_mono):
        """Wait until the MAC queue of fartd is empty (or until_mono).
        After a goodput test the queue still holds traffic frames (1500 B
        take 0.8 s each on profile 1): a message sent then waits behind
        them, and the fartd of the next step drops it. Returns the frames
        left."""
        n = None
        while True:
            try:
                n = self.fartd.q("status", 1.0)["status"].get("queue_len")
            except (OSError, ValueError, KeyError):
                return n
            if not n or time.monotonic() >= until_mono:
                return n
            self.pump_until(min(until_mono, time.monotonic() + 0.3))

    def wait_power(self, lt):
        """Wait until leader time lt; the highest input power (dBFS) seen
        on the way (fartd phy.power_dbfs, sampled every 0.5 s)."""
        pmax = None
        while self.lnow() < lt:
            self.wait_leader(min(lt, self.lnow() + 0.5))
            try:
                p = self.fartd.q("phy", 1.0)["phy"].get("power_dbfs")
            except (OSError, ValueError, KeyError):
                continue
            if isinstance(p, (int, float)) and p > -140:
                pmax = p if pmax is None else max(pmax, p)
        return None if pmax is None else round(pmax, 1)

    def one_test(self, s, t, end_l, peer_addr, tag):
        me = self.role
        rate = profile_rate(s["profile"])
        kind = t["kind"]
        if kind == "noise":
            t_noise = end_l - t["slot"]
            try:
                self.fartd.cmd("tx off")
            except (OSError, ValueError):
                pass
            # In one run 35 of 90 captures had a HELLO of the peer at
            # 0.92 s: a HELLO held back by "tx off" leaves at "tx on", which
            # was 0.05 s after the capture. Now 0.3 s of margin.
            try:
                self.wait_leader(t_noise + 0.35)
                a = self.fartd.q("phy")
                self.iq_start(tag, "noise", 1.0, rate)
                self.wait_leader(t_noise + 1.4)
                b = self.fartd.q("phy")
                self.wait_leader(end_l - 0.05)
            finally:
                try:
                    self.fartd.cmd("tx on")
                except (OSError, ValueError):
                    pass
            pa, pb = a["phy"], b["phy"]
            blocks = pb.get("blocks", 0) - pa.get("blocks", 0)
            busy = pb.get("blocks_cca_busy", 0) - pa.get("blocks_cca_busy", 0)
            nf = pb.get("noise_floor_dbfs")
            r = self.rx["r"]
            # The noise floor is measured behind the RX gain reduction r:
            # nf + r is the floor at the input. Against the floor at full
            # gain (nf0) it shows the SNR that the reduction costs: 0 when
            # the noise comes in with the signal (antenna), up to r when it
            # is the noise of the receiver itself.
            loss = None
            if r == 0 and isinstance(nf, (int, float)) and -140 < nf < -40:
                self.nf0 = nf            # the floor at full gain, for the plan
            if isinstance(nf, (int, float)) and self.nf0 is not None:
                loss = round(max(0.0, min(r, nf + r - self.nf0)), 1)
            return {"ok": True, "nf": nf, "rx_db": r, "rx": self.rx,
                    "nf_input": round(nf + r, 1) if isinstance(nf, (int, float)) else None,
                    "nf_full_gain": self.nf0, "snr_loss_db": loss,
                    "power_dbfs": pb.get("power_dbfs"),
                    "cca_threshold_dbfs": pb.get("cca_threshold_dbfs"),
                    "cca_busy_pct": round(100.0 * busy / blocks, 2) if blocks else None}
        if kind == "ping":
            if t["src"] != me:
                return {"role": "responder"}
            cmd = ["ping", "-n", "-I", self.a.iface, "-c", str(t["n"]), "-i", str(t["iv"]),
                   "-s", str(t["size"]), "-W", str(int(math.ceil(t["wait"]))),
                   self.peer["ipv4"]]
            tmo = max(1.0, end_l - self.lnow())
            try:
                p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                   timeout=tmo, check=False)
                o = p.stdout.decode("utf-8", "replace")
            except subprocess.TimeoutExpired as e:
                o = (e.stdout or b"").decode("utf-8", "replace")
            r = {"role": "sender"}
            m = re.search(r"(\d+) packets transmitted, (\d+) received", o)
            sent = int(m.group(1)) if m else t["n"]
            got = int(m.group(2)) if m else len(re.findall(r"bytes from", o))
            r.update(sent=sent, received=got, loss=round(100.0 * (sent - got) / sent, 1)
                     if sent else None, ok=got > 0)
            m = re.search(r"= ([\d.]+)/([\d.]+)/([\d.]+)/", o)
            if m:
                r["rtt_min"], r["rtt"], r["rtt_max"] = (float(x) for x in m.groups())
            return r
        if kind == "per":
            a = self.fartd.q("all")
            self.mon.take()
            if t["src"] == me:
                # the receiver reads its counters at the start of the slot
                self.wait_leader(end_l - t["slot"] + PER_LEAD_S)
                self.fartd.cmd("traffic 0xffff,%g,%d,%d" % (t["pps"], t["size"], t["n"]))
                self.wait_leader(end_l - 0.8)
                self.fartd.cmd("traffic off")
                b = self.fartd.q("all")
                tx = b["test"]["tx"] - a["test"]["tx"]
                return {"role": "sender", "tx": tx,
                        "airtime_s": round(b["mac"]["airtime_tx_s"] -
                                           a["mac"]["airtime_tx_s"], 3)}
            # The receiver stays silent: the frames are broadcast (no ACK),
            # and its own HELLO (every 2 s) made it deaf for a frame of the
            # sender (3 % PER at SNR 30 dB, A>B).
            try:
                self.fartd.cmd("tx off")
            except (OSError, ValueError):
                pass
            try:
                self.iq_start(tag, t["name"], t["slot"] - 0.5, rate)
                pmax = self.wait_power(end_l - 0.3)
            finally:
                try:
                    self.fartd.cmd("tx on")
                except (OSError, ValueError):
                    pass
            b = self.fartd.q("all")
            try:
                self.fartd.cmd("iqtap off")
            except ValueError:
                pass
            rx = b["test"]["rx"] - a["test"]["rx"]
            recs = [x for x in self.mon.take() if x.get("dir") == "rx" and
                    x.get("src") == peer_addr and x.get("type") == "DATA" and
                    x.get("len", 0) >= t["size"] // 2]
            r = {"role": "receiver", "planned": t["n"], "rx": rx,
                 "per": round(100.0 * max(0, t["n"] - rx) / t["n"], 1),
                 "ok": rx > 0, "crc_fail": b["phy"]["crc_fail"] - a["phy"]["crc_fail"],
                 "detected": b["phy"]["detected"] - a["phy"]["detected"],
                 "header_errors": b["phy"]["header_errors"] - a["phy"]["header_errors"],
                 "pmax_dbfs": pmax, "rx_db": self.rx["r"]}
            r.update(frame_stats(recs))
            return r
        if kind == "goodput":
            self.fartd.cmd("agg %d %d" % (t["agg"], t["agg_ms"]))
            self.mon.take()
            t0 = self.lnow()
            if t["src"] == me:
                self.fartd.cmd("traffic 0x%04x,0,%d" % (peer_addr, t["size"]))
            self.wait_leader(t0 + 1.0)
            a = self.fartd.q("all")
            ta = time.monotonic()
            self.wait_leader(t0 + 1.0 + t["dur"])
            b = self.fartd.q("all")
            dt = time.monotonic() - ta
            if t["src"] == me:
                self.fartd.cmd("traffic off")
                left = self.drain(time.monotonic() + max(0.0, end_l - 0.3 - self.lnow()))
            d = lambda sec, k: (b[sec].get(k) or 0) - (a[sec].get(k) or 0)
            if t["src"] == me:
                kb = 8.0 * d("mac", "msdu_bytes_delivered") / dt / 1e3
                r = {"role": "sender", "kbps": round(kb, 2), "ok": kb > 0, "queue_left": left,
                     "msdu_delivered": d("mac", "msdu_delivered"),
                     "tx_data": d("mac", "tx_data"), "tx_retry": d("mac", "tx_retry"),
                     "ack_timeout": d("mac", "ack_timeout"), "ba_timeout": d("mac", "ba_timeout"),
                     "tx_fail": d("mac", "tx_fail"), "tx_agg": d("mac", "tx_agg"),
                     "airtime_s": round(d("mac", "airtime_tx_s"), 3)}
            else:
                kb = 8.0 * d("test", "rx_bytes") / dt / 1e3
                recs = [x for x in self.mon.take() if x.get("dir") == "rx" and
                        x.get("src") == peer_addr and x.get("type") == "DATA"]
                r = {"role": "receiver", "kbps_rx": round(kb, 2), "ok": kb > 0,
                     "rx": d("test", "rx"), "rx_lost": d("test", "rx_lost"),
                     "crc_fail": d("phy", "crc_fail")}
                r.update(frame_stats(recs))
            self.fartd.cmd("agg 1")
            return r
        return {}

    # ---- top level

    def main(self):
        self.since = time.time()
        self.since_mono = time.monotonic()
        self.mon.start()
        self.bat.start()
        warn = []
        if time.gmtime().tm_year < 2026:
            warn.append("clock not set")
        # the first reading of linht-chargerd (a call takes up to 3 s)
        t_end = time.monotonic() + 4.0
        while self.bat.cmd and not self.bat.fresh() and time.monotonic() < t_end:
            time.sleep(0.1)
        b = self.bat.fresh()
        if not b:
            # The VBAT start check, the low battery checks and the sag
            # watch of a PA step all need the readings: no PA steps.
            warn.append("no battery reading")
            if self.pa_local:
                self.pa_local = False
                self.pa_why = "no battery reading"
            self.log("no_battery", chargerd=self.bat.cmd or "none")
        if b and b.get("vbat") is not None and b["vbat"] < float(self.conf["vbat_start_min"]) \
                and not b.get("usb"):
            self.set_status(force=True, state="failed",
                            reason="battery %.2f V, start needs %s V" %
                            (b["vbat"], self.conf["vbat_start_min"]))
            self.log("end", reason=self.status["reason"])
            return 1
        try:
            check_band(self.conf, self.radio["center_hz"] + self.radio["freq_corr_hz"],
                       self.a.profiles or int_list(self.conf["%s_profiles" % self.sched]))
        except ValueError as e:
            self.set_status(force=True, state="failed", reason=str(e)[:60])
            self.log("end", reason=str(e))
            return 1
        self.set_status(force=True, warn=", ".join(warn))
        self.log("start", sched=self.sched, host=self.host, callsign=self.callsign,
                 addr=self.addr,
                 pa_conf=self.pa_conf, antenna=self.antenna, pa_local=self.pa_local,
                 warn=warn, levels=self.levels, gnss=gnss_fix(self.a.logger_status),
                 radio=self.radio, pa_max_drive=float(self.conf["pa_max_drive"]),
                 dropped_levels=self.conf.get("dropped_levels", ""))
        self.notify("READY=1")
        rc = 0
        final = None
        try:
            failed = 0
            max_failed = int(float(self.conf["max_failed_runs"]))
            while True:
                try:
                    self.wait_peer()
                    outcome = self.run_once()
                except Stop as e:
                    if self.ft_role == "listener" and self.dir and \
                            str(e).startswith("stopped on the other unit"):
                        # the caller was stopped: this run ends, the
                        # LISTENER listens again
                        outcome = "peer stopped: %s" % str(e)[len("stopped on the other "
                                                                   "unit: "):]
                        self.fartd.stop()
                        self.finish_run(outcome)
                        self.sound.play("fail")
                        self.log("listen_again", after=outcome, run_no=self.run_no)
                        continue
                    self.finish_run(str(e))
                    if self.peer and not str(e).startswith("stopped on the other unit"):
                        # the other unit ends too
                        self.send_stop(str(e))
                    raise
                except Exception as e:  # noqa: BLE001 - a failed run, logged
                    # A bug in one run must not end the session silently
                    # (once a TypeError at the second association).
                    # The traceback goes to the logs, the run counts as
                    # failed, the units search again.
                    self.log_exception("run")
                    outcome = "error: %s: %s" % (type(e).__name__, str(e)[:80])
                    self.fartd.stop()
                    if "interlock" in str(e):
                        raise
                self.finish_run(outcome)
                if self.ft_role == "listener":
                    # Unattended: after every run (complete or not) the
                    # LISTENER goes back to silent listening for the next
                    # caller, until it is stopped. A short sound per run.
                    self.sound.play("done" if outcome == "done" else "fail")
                    self.log("listen_again", after=outcome, run_no=self.run_no)
                    continue
                if self.ft_role == "caller" and self.dir:
                    # The CALLER ends after its run and shows the result;
                    # the next run is the operator's choice at the next site.
                    final = ("done", "run complete") if outcome == "done" else \
                        ("stopped", "stopped on the other unit") \
                        if outcome.startswith("peer stopped") else ("failed", outcome)
                    break
                if outcome == "done":
                    # Both units end after a complete run: the summary stays
                    # on the screen, nothing transmits (the idle fartd of
                    # fartd.ini starts after the unit). Another run is the
                    # operator's choice from the UI.
                    final = ("done", "run complete")
                    break
                if outcome.startswith("peer stopped"):
                    final = ("stopped", "stopped on the other unit")
                    break
                failed += 1
                if failed >= max_failed:
                    final = ("failed", "gave up after %d runs: %s" % (failed, outcome))
                    break
                # The session goes on: a problem sound, not the end melody.
                self.log("run_retry", failed=failed, max=max_failed, outcome=outcome)
                self.sound.play("problem")
        except Stop as e:
            final = final or ("stopped", str(e))
        except Exception as e:          # noqa: BLE001 - logged, unit restarts nothing
            final = ("failed", "%s: %s" % (type(e).__name__, e))
            rc = 1
            self.log_exception("main")
        finally:
            self.fartd.stop()
            self.mon.quit = True
            self.bat.quit = True
            # The end melody, once, at the end of the session: rising after a
            # complete run, falling for any other end.
            self.sound.play("done" if final and final[0] == "done" else "fail")
            self.sound.flush(6.0)
            self.log("sounds", played=self.sound.played)
        self.set_status(force=True, state=final[0], reason=final[1], test="", link="")
        self.log("end", state=final[0], reason=final[1])
        return rc

    def finish_run(self, outcome):
        if not self.dir:
            return
        steps = getattr(self, "steps", [])
        if len(self.results) != len(steps):
            steps = []          # the run ended before its steps were made
        own_sums = getattr(self, "own_sums", {})
        for s in steps:
            if s["k"] not in self.verdicts:
                if self.role == "A" and s["k"] not in self.sums and s["k"] in own_sums:
                    # stopped inside a block: A takes its summaries at the end of
                    # a block, so the steps that ran would lose their marks
                    self.sums.setdefault(s["k"], {})["A"] = own_sums[s["k"]]
                if self.role == "A" and s["k"] in self.sums:
                    self.decide(s)
                if s["k"] not in self.verdicts and s["k"] in own_sums:
                    # no verdict of A (on B, or B's verdict did not come):
                    # the step ran, judged from this unit's own summary
                    own = own_sums[s["k"]]
                    v, why = merge_verdict(s, own if self.role == "A" else None,
                                           own if self.role == "B" else None)
                    self.set_verdict(s, v, why if outcome == "done" else
                                     "%s (own data, %s)" % (why, outcome))
                if s["k"] not in self.verdicts:
                    self.results[s["k"]] = ["..", s["name"], outcome if outcome != "done"
                                            else "not run", self.results[s["k"]][3]]
        summ = {"run_id": self.run_id, "unit": unit_id(self.callsign, self.addr),
                "host": self.host, "role": self.role, "backend": self.backend,
                "backends": self.backends(),
                "ft_role": self.ft_role, "run_no": self.run_no,
                "session": os.path.basename(self.session.path),
                "outcome": outcome, "end": utc_iso(),
                "results": [{"k": i, "v": r[0], "step": r[1], "why": r[2], "rx": r[3]}
                            for i, r in enumerate(self.results)],
                "plan": self.plan,
                "iq_bytes": int(float(self.conf["iq_budget_mb"]) * 1e6) - self.iq_left}
        write_atomic(os.path.join(self.dir, "summary.json"), json.dumps(clean(summ), indent=1))
        self.runs_done += 1
        if outcome == "done":
            self.runs_ok += 1
        else:
            self.runs_failed += 1
        self.log("run_end", run=self.run_id, outcome=outcome, ft_role=self.ft_role,
                 run_no=self.run_no, dir=os.path.basename(self.dir))
        self.set_status(force=True, last_run=self.run_id, last_outcome=outcome,
                        state="waiting" if outcome != "done" else "done", step_name="",
                        test="", runs_ok=self.runs_ok, runs_failed=self.runs_failed)


def frame_stats(recs):
    out = {"frames": len(recs)}
    for k, n in (("snr_db", "snr"), ("rssi_dbfs", "rssi"), ("evm_db", "evm"),
                 ("cfo_hz", "cfo")):
        v = [x[k] for x in recs if x.get(k) is not None]
        if v:
            out[n + "_mean"] = round(statistics.mean(v), 2)
            out[n + "_min"] = round(min(v), 2)
            out[n + "_max"] = round(max(v), 2)
    return out


def bat_stats(bs, idle):
    v = [x["vbat"] for x in bs if x.get("vbat") is not None]
    i = [x["ibat"] for x in bs if x.get("ibat") is not None]
    p = [x["pbat"] for x in bs if x.get("pbat") is not None]
    out = {"n": len(bs)}
    if v:
        out.update(v_mean=round(statistics.mean(v), 3), v_min=round(min(v), 3))
        if idle:
            out["sag_max"] = round(idle - min(v), 3)
    # Discharge is negative: the peak is the value furthest from 0.
    if i:
        out.update(i_mean=round(statistics.mean(i), 3), i_max=round(max(i, key=abs), 3))
    if p:
        out.update(p_mean=round(statistics.mean(p), 3), p_max=round(max(p, key=abs), 3))
    if bs:
        out["soc_end"] = bs[-1].get("soc")
        out["usb"] = bs[-1].get("usb")
    return out


def bat_windows(bs, windows, p_idle):
    """Mean battery power (W, discharge negative) in this unit's TX
    windows, RX windows of the step, the idle power before the block, and
    the cost of TX above idle. 1 Hz samples: a rough number per step, good
    over many steps. On USB the battery power is the charge (no number)."""
    out = {"p_idle": p_idle}
    if bs and bs[-1].get("usb"):
        out["usb"] = True
    for kind in ("tx", "rx"):
        v = [x["pbat"] for x in bs if x.get("pbat") is not None and
             any(a <= x["t"] <= b for a, b, k in windows if k == kind)]
        out["p_" + kind] = round(statistics.mean(v), 3) if v else None
        out["n_" + kind] = len(v)
    if out["p_tx"] is not None and p_idle is not None:
        out["p_tx_extra"] = round(out["p_tx"] - p_idle, 3)
    return out


def slim_all(d):
    keep = {"status": ("profile", "phy_name", "txpower", "txpower_pa", "txpower_dbm",
                       "cpu_temp_c", "tx_enable"),
            "radio": ("xruns", "overruns", "tx_late", "tx_wd_trips", "pa_allow",
                      "tx_mixer_db", "tx_dac_db"),
            "phy": ("detected", "crc_ok", "crc_fail", "header_errors", "noise_floor_dbfs",
                    "bursts_late", "proc_avg_us", "proc_max_us"),
            "mac": ("tx_data", "tx_retry", "ack_timeout", "ba_timeout", "tx_fail",
                    "airtime_tx_s")}
    return {s: {k: (d.get(s) or {}).get(k) for k in ks} for s, ks in keep.items()}


# ------------------------------------------------------------ commands


def cmd_run(args):
    try:
        r = Runner(args)
    except Exception as e:          # noqa: BLE001 - shown on the UI
        os.makedirs(args.run, exist_ok=True)
        write_atomic(os.path.join(args.run, "status.json"), json.dumps(
            {"state": "failed", "sched": args.schedule, "time": utc_iso(),
             "reason": ("%s: %s" % (type(e).__name__, e))[:60]}) + "\n")
        sys.stderr.write("field-test: cannot start: %s\n" % e)
        return 1

    def thread_hook(a):
        # an exception in a thread (monitor, battery, sound) is logged,
        # never lost
        tb = "".join(traceback.format_exception(a.exc_type, a.exc_value, a.exc_traceback))
        sys.stderr.write("field-test: exception in thread %s:\n%s" %
                         (getattr(a.thread, "name", "?"), tb))
        try:
            r.session.write({"type": "exception", "where": "thread %s" %
                             getattr(a.thread, "name", "?"), "traceback": tb,
                             "time": utc_iso()})
        except Exception:               # noqa: BLE001
            pass
    threading.excepthook = thread_hook

    def term(sig, frm):
        r.stop_reason = "stopped by the operator" if sig == signal.SIGTERM else \
                        "stopped (signal %d)" % sig
    signal.signal(signal.SIGTERM, term)
    signal.signal(signal.SIGINT, term)
    stopfile = os.path.join(args.run, "stop")
    try:
        os.unlink(stopfile)
    except OSError:
        pass
    try:
        return r.main()
    except BaseException:
        # main() handles everything; this is for its finally part
        r.log_exception("cmd_run")
        raise


def cmd_plan(args):
    conf = read_conf(args.conf)
    out = {}
    for sched in ([args.schedule] if args.schedule else ["quick", "full", "all"]):
        steps = build_steps(conf, sched, args.profiles)
        for pa in ((args.pa == "yes",) if args.pa else (False, True)):
            e = estimate(steps, sched, pa)
            out["%s pa=%s" % (sched, "yes" if pa else "no")] = e
            print("%-5s PA %-3s: %2d steps in the schedule (+%d PA skipped), all of them would "
                  "take %.0f min, I/Q %.0f MB per unit (budget %s MB)" % (
                      sched, "yes" if pa else "no", e["steps"],
                                               e["skipped_pa"], e["time_s"] / 60,
                                               e["iq_bytes"] / 1e6, conf["iq_budget_mb"]))
        bud = budget_s(conf, sched)
        lv_all = [x.strip() for x in conf["levels_order"].split(",") if x.strip()]
        blocks, t = select_steps(steps, lv_all, sched, bud - 60.0 - END_S)
        print("%-5s budget %s: with 60 s for the rendezvous and the plan, %d steps in "
              "%d blocks, %.1f min of steps" % (
                  sched, "none" if bud == float("inf") else "%.0f min" % (bud / 60),
                  sum(len(k) for _, k in blocks), len(blocks), t / 60))
        if args.verbose:
            for p in sorted(set(s["profile"] for s in steps)):
                tl, t = timeline(p, sched)
                print("  profile %d: step %.0f s (tests %.0f s), block %.0f s: %s" %
                      (p, step_time(p, sched), t, BLOCK_S,
                       ", ".join("%s %.0f" % (x["name"], x["slot"]) for x in tl)))
    return 0


def cmd_pa_allow(args):
    path = args.conf
    with open(path) as f:
        lines = f.readlines()
    done = False
    for i, line in enumerate(lines):
        if re.match(r"\s*pa_allow\s*=", line):
            lines[i] = "pa_allow = %s\n" % args.value
            done = True
    if not done:
        lines.append("pa_allow = %s\n" % args.value)
    write_atomic(path, "".join(lines))
    print("%s: pa_allow = %s" % (path, args.value))
    return 0


def cmd_safe_exit(args):
    """ExecStopPost: drive the PA enable line low with fart-pa-safe, only
    when this unit may use the PA at all (never on the bench)."""
    conf = read_conf(args.conf)
    if not conf_bool(conf, "pa_allow"):
        print("pa_allow = no: nothing to do")
        return 0
    exe = "/opt/fart/bin/fart-pa-safe"
    if os.access(exe, os.X_OK):
        return subprocess.run([exe], check=False).returncode
    print("no %s" % exe)
    return 0


def cmd_status(args):
    try:
        with open(os.path.join(args.run, "status.json")) as f:
            print(f.read().strip())
        with open(os.path.join(args.run, "results.txt")) as f:
            print(f.read().rstrip())
    except OSError as e:
        print("no status: %s" % e)
        return 1
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(prog="fart-field-test", description=__doc__.split("\n\n")[0])
    ap.add_argument("--conf", default=DEF_CONF)
    ap.add_argument("--run", default=DEF_RUN, help="status, antenna, stop files")
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("run")
    r.add_argument("--schedule", choices=("quick", "full", "all"), default="quick")
    r.add_argument("--base-ini", default=DEF_INI)
    r.add_argument("--state", default=DEF_STATE)
    r.add_argument("--fartd", default=DEF_FARTD)
    r.add_argument("--fartd-arg", action="append", help="extra fartd argument (tests)")
    r.add_argument("--ctl", default=DEF_CTL)
    r.add_argument("--chargerd", default="linht-chargerd",
                   help="the charger daemon client, found on PATH, in /usr/local/bin or "
                        "/usr/bin; none for no battery readings, which allows no PA step")
    r.add_argument("--logger-status", default=DEF_LOGGER_STATUS)
    r.add_argument("--ui-conf", default=DEF_UI_CONF,
                   help="settings of the field UI: the volume of the sounds")
    r.add_argument("--gitrev", default=DEF_GITREV)
    r.add_argument("--iface", default="radio0")
    r.add_argument("--bind", default="0.0.0.0")
    r.add_argument("--host", help="host name in the logs, information only "
                   "(default: the host name). The unit is its callsign and node address")
    r.add_argument("--profiles", type=lambda s: int_list(s), default=None,
                   help="override the profiles of the schedule (tests)")
    r.add_argument("--role", choices=("listener", "caller", "none"), default=None,
                   help="the role (default: the file RUN/role of the UI; none: both "
                        "units search, the one that waited longer leads)")
    p = sub.add_parser("plan")
    p.add_argument("--schedule", choices=("quick", "full", "all"))
    p.add_argument("--pa", choices=("yes", "no"))
    p.add_argument("--profiles", type=lambda s: int_list(s), default=None)
    p.add_argument("-v", "--verbose", action="store_true")
    pa = sub.add_parser("pa-allow")
    pa.add_argument("value", choices=("yes", "no"))
    sub.add_parser("safe-exit")
    sub.add_parser("status")
    args = ap.parse_args(argv)
    return {"run": cmd_run, "plan": cmd_plan, "pa-allow": cmd_pa_allow,
            "safe-exit": cmd_safe_exit, "status": cmd_status}[args.cmd](args)


if __name__ == "__main__":
    sys.exit(main())
