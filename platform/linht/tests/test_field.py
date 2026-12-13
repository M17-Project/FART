#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Host tests of platform/linht/field-log: NMEA parser, haversine, monitor and control
parsers, link budget models, logger session files and the analysis.

    python3 platform/linht/tests/test_field.py
"""
import importlib.util
import json
import math
import os
import shutil
import socket
import struct
import sys
import tempfile
import threading
import unittest

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..")
FIELD = os.path.join(ROOT, "platform", "linht", "field-log")


def load(name, file):
    spec = importlib.util.spec_from_file_location(name, os.path.join(FIELD, file))
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


fl = load("field_log", "field-log.py")
fa = load("field_analyse", "field-analyse.py")
lb = load("link_budget", "link_budget.py")


def nmea(body):
    x = 0
    for c in body.encode():
        x ^= c
    return "$%s*%02X" % (body, x)


class Nmea(unittest.TestCase):
    # Classic examples with known checksums.
    GGA = "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*47"
    RMC = "$GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W*6A"

    def test_checksum(self):
        self.assertTrue(fl.nmea_checksum_ok(self.GGA))
        self.assertTrue(fl.nmea_checksum_ok(self.RMC + "\r\n"))
        self.assertFalse(fl.nmea_checksum_ok(self.GGA.replace("*47", "*48")))
        self.assertFalse(fl.nmea_checksum_ok(self.GGA.replace("545.4", "545.5")))
        self.assertFalse(fl.nmea_checksum_ok("GPGGA,1*00"))
        self.assertFalse(fl.nmea_checksum_ok("$GPGGA,1"))

    def test_gga(self):
        g = fl.parse_nmea(self.GGA)
        self.assertEqual(g["type"], "GGA")
        self.assertTrue(g["fix"])
        self.assertAlmostEqual(g["lat"], 48 + 7.038 / 60, places=9)
        self.assertAlmostEqual(g["lon"], 11 + 31.0 / 60, places=9)
        self.assertEqual(g["sats"], 8)
        self.assertAlmostEqual(g["hdop"], 0.9)
        self.assertAlmostEqual(g["alt_m"], 545.4)
        self.assertEqual(g["time"], (12, 35, 19.0))

    def test_rmc(self):
        r = fl.parse_nmea(self.RMC)
        self.assertEqual(r["type"], "RMC")
        self.assertTrue(r["fix"])
        self.assertEqual(r["date"], (1994, 3, 23))
        self.assertAlmostEqual(r["speed_mps"], 22.4 * 0.514444, places=6)
        self.assertEqual(fl.rmc_utc(r), 764426119.0)   # 1994-03-23T12:35:19Z

    def test_south_west_and_gn_talker(self):
        g = fl.parse_nmea(nmea("GNGGA,000001.00,3352.000,S,15112.000,W,1,05,1.2,10.0,M,,M,,"))
        self.assertTrue(g["fix"])
        self.assertAlmostEqual(g["lat"], -(33 + 52 / 60))
        self.assertAlmostEqual(g["lon"], -(151 + 12 / 60))

    def test_no_fix(self):
        g = fl.parse_nmea(nmea("GNGGA,000148.096,,,,,0,0,,,M,,M,,"))
        self.assertFalse(g["fix"])
        self.assertIsNone(g["lat"])
        self.assertIsNone(g["alt_m"])
        r = fl.parse_nmea(nmea("GNRMC,094500.000,V,,,,,,,171126,,,N,V"))
        self.assertFalse(r["fix"])
        self.assertEqual(r["date"], (2026, 11, 17))
        self.assertIsNotNone(fl.rmc_utc(r))      # time without a fix

    def test_bad_fields(self):
        self.assertIsNone(fl.nmea_coord("", "N"))
        self.assertIsNone(fl.nmea_coord("4860.000", "N"))   # 60 minutes
        self.assertIsNone(fl.nmea_coord("9100.000", "N"))
        self.assertIsNone(fl.nmea_coord("4807.038", "X"))
        self.assertIsNone(fl.parse_nmea(nmea("GPGSV,1,1,00")))
        self.assertIsNone(fl.parse_nmea(nmea("GPGGA,1,2")))  # too short

    def test_gnss_reader_stream(self):
        g = fl.Gnss(None)
        g.state = "open"
        data = ("junk\r\n" + self.GGA + "\r\n" + self.GGA[:-1] + "0\r\n" + self.RMC +
                "\r\n").encode()
        g.feed(data[:17], 100.0)          # split in the middle of a line
        g.feed(data[17:], 100.0)
        s = g.snapshot(101.0)
        self.assertTrue(s["fix"])
        self.assertEqual(s["sentences"], 2)
        self.assertEqual(s["bad_checksum"], 1)
        self.assertEqual(g.snapshot(200.0)["fix"], False)   # stale

    def test_gnss_busy_lock(self):
        d = tempfile.mkdtemp()
        try:
            p = os.path.join(d, "tty")
            open(p, "w").close()
            import fcntl
            holder = os.open(p, os.O_RDONLY)
            fcntl.flock(holder, fcntl.LOCK_EX)
            g = fl.Gnss(p)
            g.try_open(0.0)
            self.assertEqual(g.state, "busy")
            self.assertIsNone(g.fd)
            os.close(holder)
            g.try_open(20.0)
            self.assertEqual(g.state, "open")
            g.close()
            self.assertEqual(fl.Gnss(os.path.join(d, "nope")).state, "closed")
            g2 = fl.Gnss(os.path.join(d, "nope"))
            g2.try_open(0.0)
            self.assertEqual(g2.state, "absent")
        finally:
            shutil.rmtree(d)


class Haversine(unittest.TestCase):
    def test_known(self):
        one_deg = fa.EARTH_R_M * math.pi / 180     # 111195.08 m
        self.assertAlmostEqual(fa.haversine_m(0, 0, 1, 0), one_deg, places=3)
        self.assertAlmostEqual(fa.haversine_m(0, 0, 0, 1), one_deg, places=3)
        self.assertAlmostEqual(fa.haversine_m(50, 14, 50, 14), 0.0)
        # Longitude degree shrinks with cos(latitude).
        self.assertAlmostEqual(fa.haversine_m(60, 0, 60, 0.001),
                               one_deg * 0.001 * 0.5, delta=0.01)

    def test_symmetric_and_antipodal(self):
        a = fa.haversine_m(49.2, 16.6, 50.08, 14.42)
        self.assertAlmostEqual(a, fa.haversine_m(50.08, 14.42, 49.2, 16.6))
        self.assertTrue(180e3 < a < 190e3)        # Brno - Prague, about 185 km
        self.assertAlmostEqual(fa.haversine_m(0, 0, 0, 180), math.pi * fa.EARTH_R_M,
                               places=3)

    def test_short(self):
        # 10 m north: 10 / R rad.
        dlat = math.degrees(10.0 / fa.EARTH_R_M)
        self.assertAlmostEqual(fa.haversine_m(50, 14, 50 + dlat, 14), 10.0, places=6)


class Parsers(unittest.TestCase):
    def test_ctl_reply(self):
        r = fl.parse_ctl_reply(
            "ok\nstatus.name=C\nstatus.address=0x0001\nstatus.time_s=1.5\n"
            "phy.noise_floor_dbfs=nan\n"
            "neighbour addr=0x0002 callsign=N5CALL-B ipv4=- rssi_dbfs=-40.5 snr_db=20.1\n"
            "neighbour addr=0x0003 callsign=- ipv4=10.73.0.3/24 rssi_dbfs=nan snr_db=1\n")
        self.assertEqual(r["status"]["address"], "0x0001")
        self.assertEqual(r["status"]["time_s"], 1.5)
        self.assertIsNone(r["phy"]["noise_floor_dbfs"])
        self.assertEqual(len(r["neighbours"]), 2)
        self.assertEqual(r["neighbours"][0]["callsign"], "N5CALL-B")
        self.assertEqual(r["neighbours"][0]["rssi_dbfs"], -40.5)
        self.assertIsNone(r["neighbours"][1]["callsign"])
        with self.assertRaises(ValueError):
            fl.parse_ctl_reply("error: unknown command\n")

    def test_monitor(self):
        mpdu = struct.pack("<BBHHHH", 4, 0x10, 0x4D17, 0xFFFF, 0x0002, 0) + b"x" * 8
        hdr = struct.pack("<4sBBBBHHHHIIQQQffff", b"FART", 1, 64, 0, 2,
                          0x1 | 0x2 | 0x4 | 0x10, 1, len(mpdu), 0, 7, 125000,
                          1000, 1000 + 12500, 1_700_000_000_500_000_000,
                          -30.0, 21.5, float("nan"), -120.0)
        r = fl.parse_monitor(hdr + mpdu)
        self.assertEqual(r["type"], "HELLO")
        self.assertEqual(r["src"], 2)
        self.assertEqual(r["dir"], "rx")
        self.assertTrue(r["crc_ok"])
        self.assertAlmostEqual(r["dur_s"], 0.1)
        self.assertEqual(r["snr_db"], 21.5)
        self.assertIsNone(r["evm_db"])
        self.assertEqual(r["cfo_hz"], -120.0)
        self.assertAlmostEqual(r["t"], 1_700_000_000.5)
        self.assertIsNone(fl.parse_monitor(b"XXXX" + hdr[4:] + mpdu))
        self.assertIsNone(fl.parse_monitor(hdr[:40]))


def thermal_dir(base, zones):
    """Fake thermal sysfs: zones = {index: (type, temp text or None)}."""
    for i, (typ, temp) in zones.items():
        z = os.path.join(base, "thermal_zone%d" % i)
        os.makedirs(z)
        with open(os.path.join(z, "type"), "w") as f:
            f.write(typ + "\n")
        if temp is not None:
            with open(os.path.join(z, "temp"), "w") as f:
                f.write(temp)
    os.makedirs(os.path.join(base, "cooling_device0"), exist_ok=True)
    return base


class CpuTemp(unittest.TestCase):
    def setUp(self):
        self.d = tempfile.mkdtemp(prefix="ft")

    def tearDown(self):
        shutil.rmtree(self.d)

    def test_zone_by_type(self):
        # The CPU zone is not zone 0, and zone 10 sorts after zone 2.
        b = thermal_dir(self.d, {0: ("pmic-thermal", "30000\n"),
                                 2: ("cpu-thermal", "48250\n"),
                                 10: ("cpu-thermal", "99000\n")})
        self.assertEqual(fl.find_cpu_zone(b), os.path.join(b, "thermal_zone2", "temp"))
        self.assertEqual(fl.read_cpu_temp(b), 48.2)

    def test_fallback_zone0(self):
        b = thermal_dir(self.d, {0: ("acpitz", "42000\n"), 1: ("x86_pkg_temp", "55000\n")})
        self.assertEqual(fl.read_cpu_temp(b), 42.0)

    def test_negative_and_rounding(self):
        b = thermal_dir(self.d, {0: ("cpu-thermal", "-5449\n")})
        self.assertEqual(fl.read_cpu_temp(b), -5.4)

    def test_missing(self):
        self.assertIsNone(fl.read_cpu_temp(os.path.join(self.d, "nope")))
        self.assertIsNone(fl.read_cpu_temp("none"))
        self.assertIsNone(fl.read_cpu_temp(None))
        self.assertIsNone(fl.read_cpu_temp(self.d))                 # no zone
        b = thermal_dir(os.path.join(self.d, "a"), {0: ("cpu-thermal", None)})
        self.assertIsNone(fl.read_cpu_temp(b))                      # no temp file
        b = thermal_dir(os.path.join(self.d, "b"), {0: ("cpu-thermal", "hot\n")})
        self.assertIsNone(fl.read_cpu_temp(b))                      # not a number


# One line of "linht-chargerd status --json" from a Rev C, NaN
# is null in the JSON of the daemon.
DAEMON_JSON = {
    "State": "quiet", "ChargeStatus": "not-charging", "UsbPresent": True,
    "InputLimit": "none", "ChargingEnabled": True, "Quiet": True,
    "QuietHolders": 1, "QuietBlockedReason": "", "Pfm": False, "Faults": [],
    "CapacityReliable": False, "BatteryVoltage": 7.842, "SystemVoltage": 7.901,
    "UsbVoltage": 4.882, "BatteryCurrent": -0.161, "UsbCurrent": 0.004,
    "BatteryPower": -1.2626, "UsbPower": 0.0195, "DieTemperature": 32.5,
    "MeasurementAgeSec": 0, "BatteryPowerAvg1m": -1.25, "BatteryPowerAvg10m": None,
    "BatteryPowerAvg60m": None, "BatteryCurrentAvg1m": -0.16,
    "BatteryCurrentAvg10m": None, "BatteryCurrentAvg60m": None,
    "StateOfChargePercent": 66.26, "StateOfChargeSource": "voltage",
    "EnergyRemainingWh": 9.807, "RunTimeRemainingSec": 26800, "TimeToFullSec": -1,
    "OnBatterySec": 120, "ChargingSec": 0, "CapacityRatedWh": 14.8,
    "CapacityLearnedWh": 14.8, "StateOfHealthPercent": 100.0,
    "EquivalentCycles": 0.012,
}


GNSS_PROPS = {
    "Fix": "3D", "Valid": True, "Health": "ok", "TimeValid": True,
    "Latitude": 50.0833333, "Longitude": 14.4166667, "Altitude": 300.04,
    "Speed": 0.0, "UtcTime": "2026-11-17T09:45:00.000Z", "SatellitesUsed": 9,
    "SatellitesInView": 14, "SatellitesTracked": 11, "Hdop": 0.8, "Pdop": 1.4,
    "CnoBest": 44.5, "CnoMean": None, "DataAgeSec": 0.4, "Sentences": 120,
    "ChecksumErrors": 0, "Satellites": [["GPS", 5, 40, 120, 44.5]],
}


def busctl_json(props):
    """The output of "busctl --json=short call ... GetAll" for props."""
    def typ(v):
        return ("b" if isinstance(v, bool) else "u" if isinstance(v, int)
                else "s" if isinstance(v, str) else "a(sqnnd)" if isinstance(v, list)
                else "d")
    return json.dumps({"type": "a{sv}", "data": [
        {k: {"type": typ(v), "data": None if isinstance(v, float) and v != v else v}
         for k, v in props.items()}]})


def fake_busctl(d, name, services):
    """A stand-in for busctl: GetAll of the bus names in services (a dict
    name -> properties); any other name fails as busctl does."""
    path = os.path.join(d, name)
    args = os.path.join(d, name + ".args")
    lines = ["#!/bin/sh", "echo \"$@\" >> '%s'" % args, 'case "$4" in']
    for bus, props in services.items():
        lines += ["%s) cat <<'EOF'" % bus, busctl_json(props), "EOF", "exit 0 ;;"]
    lines += ["*) echo 'Call failed: not provided' >&2; exit 1 ;;", "esac"]
    with open(path, "w") as f:
        f.write("\n".join(lines) + "\n")
    os.chmod(path, 0o755)
    return path, args


CH = "org.m17project.linht.Charger1"
GN = "org.m17project.linht.Gnss1"


class Charger(unittest.TestCase):
    def setUp(self):
        self.d = tempfile.mkdtemp()

    def tearDown(self):
        shutil.rmtree(self.d)

    def test_reading(self):
        cmd, args = fake_busctl(self.d, "b", {CH: DAEMON_JSON})
        ch = fl.Charger(cmd)
        b = ch.sample()
        with open(args) as f:
            self.assertEqual(f.read().split(), [
                "--system", "--json=short", "call", CH, "/org/m17project/linht/Charger1",
                "org.freedesktop.DBus.Properties", "GetAll", "s", CH])
        self.assertEqual(ch.state, "daemon")
        self.assertEqual(b["vbat_v"], 7.842)
        self.assertEqual(b["ibat_a"], -0.161)
        self.assertEqual(b["vbus_v"], 4.882)
        self.assertEqual(b["tdie_c"], 32.5)
        self.assertEqual(b["soc_pct"], 66)
        self.assertEqual(b["soc_source"], "voltage")
        self.assertEqual(b["state"], "quiet")
        self.assertEqual(b["charging"], "not charging (quiet)")
        self.assertTrue(b["quiet"])
        self.assertEqual(b["quiet_holders"], 1)
        self.assertEqual(b["run_time_s"], 26800)
        self.assertIsNone(b["pbat_avg10m_w"])          # null stays null
        self.assertEqual(b["capacity_learned_wh"], 14.8)
        self.assertTrue(b["power_good"])

    def test_charge_words(self):
        # The field UI looks for "not", "done" and "full" in "charging".
        for state, chg, text in (("charging", "fast", "fast charge"),
                                 ("charging", "taper", "taper charge"),
                                 ("full", "not-charging", "done"),
                                 ("full-hold", "done", "done"),
                                 ("on-battery", "not-charging", "not charging (on-battery)"),
                                 ("charge-off", "not-charging", "not charging (charge-off)"),
                                 ("fault", "fast", "not charging (fault)")):
            b = fl.charger_reading(dict(DAEMON_JSON, State=state, ChargeStatus=chg))
            self.assertEqual(b["charging"], text)
        b = fl.charger_reading(dict(DAEMON_JSON, StateOfChargePercent=None,
                                    BatteryVoltage=float("nan")))
        self.assertIsNone(b["soc_pct"])
        self.assertIsNone(b["vbat_v"])

    def test_no_daemon(self):
        cmd, _ = fake_busctl(self.d, "b", {})          # the name is not on the bus
        ch = fl.Charger(cmd)
        self.assertIsNone(ch.sample())
        self.assertEqual(ch.state, "no daemon")
        bad = os.path.join(self.d, "bad")
        for text in ("", "not json", "[1, 2]", '{"type":"a{sv}","data":[{}]}'):
            with open(bad, "w") as f:
                f.write("#!/bin/sh\ncat <<'EOF'\n%s\nEOF\n" % text)
            os.chmod(bad, 0o755)
            self.assertIsNone(fl.Charger(bad).sample())
        ch = fl.Charger(os.path.join(self.d, "missing"))
        self.assertIsNone(ch.sample())
        self.assertEqual(ch.state, "no daemon")
        ch = fl.Charger("none")
        self.assertIsNone(ch.sample())
        self.assertEqual(ch.state, "off")

    def test_hanging_bus(self):
        path = os.path.join(self.d, "slow")
        with open(path, "w") as f:
            f.write("#!/bin/sh\nexec sleep 10\n")
        os.chmod(path, 0o755)
        ch = fl.Charger(path, timeout=0.2)
        self.assertIsNone(ch.sample())
        self.assertEqual(ch.state, "no daemon")

    def test_gnss(self):
        cmd, _ = fake_busctl(self.d, "b", {GN: GNSS_PROPS})
        g = fl.GnssBus(cmd).snapshot(0)
        self.assertTrue(g["fix"])
        self.assertEqual((g["lat"], g["lon"], g["alt_m"], g["sats"]),
                         (50.0833333, 14.4166667, 300.0, 9))
        self.assertEqual(g["utc"], "2026-11-17T09:45:00.000Z")
        self.assertEqual(g["utc_ts"], 1794908700.0)   # 2026-11-17 09:45 UTC
        self.assertEqual((g["cno_best"], g["cno_mean"], g["sats_view"], g["health"],
                          g["fix_type"], g["state"]), (44.5, None, 14, "ok", "3D", "daemon"))
        # no fix: no position, the time only while it is valid
        g = fl.gnss_reading(dict(GNSS_PROPS, Valid=False, Fix="none", TimeValid=False),
                            "daemon")
        self.assertFalse(g["fix"])
        self.assertIsNone(g["lat"])
        self.assertIsNone(g["utc_ts"])
        self.assertEqual(g["cno_best"], 44.5)
        cmd, _ = fake_busctl(self.d, "e", {})
        g = fl.GnssBus(cmd).snapshot(0)
        self.assertFalse(g["fix"])
        self.assertEqual(g["state"], "no daemon")

    def test_logger_run(self):
        # The logger with the daemons and without them: status.json and
        # samples. The receiver tty is never opened (--gnss dbus).
        ok, _ = fake_busctl(self.d, "ok", {CH: DAEMON_JSON, GN: GNSS_PROPS})
        gone, _ = fake_busctl(self.d, "gone", {})
        for cmd, state, vbat, fix in ((ok, "quiet", 7.842, True),
                                      (gone, "no daemon", None, False)):
            base, run = os.path.join(self.d, "data" + state), os.path.join(self.d, "run")
            rc = fl.main(["--dir", base, "--run-dir", run, "run", "--socket",
                          os.path.join(self.d, "nofartd"), "--ini", "/nonexistent",
                          "--busctl", cmd, "--monitor", "none",
                          "--thermal", "none", "--period", "0.01", "--callsign",
                          "N5CALL-C", "--count", "1"])
            self.assertEqual(rc, 0)
            with open(os.path.join(run, "status.json")) as f:
                st = json.load(f)
            self.assertEqual(st["battery"]["state"], state)
            self.assertEqual(st["battery"]["vbat_v"], vbat)
            self.assertEqual(st["gnss"]["fix"], fix)
            cur = os.path.realpath(os.path.join(base, "current"))
            s = jsonl(os.path.join(cur, "samples.jsonl"))[1]
            self.assertEqual(s["gnss"]["state"], "daemon" if fix else "no daemon")
            self.assertEqual(s["gnss"]["cno_best"], 44.5 if fix else None)


class LinkBudget(unittest.TestCase):
    def test_fspl(self):
        # 32.45 + 20 log10(438.1) at 1 km.
        self.assertAlmostEqual(lb.fspl_db(1000, 438.1), 32.45 + 20 * math.log10(438.1))
        self.assertAlmostEqual(lb.fspl_db(2000, 438.1) - lb.fspl_db(1000, 438.1),
                               20 * math.log10(2), places=9)

    def test_plane_earth(self):
        # Far beyond the breakpoint: 40 dB/decade.
        a, b = lb.plane_earth_db(1000, 438.1, 1.5, 1.5), lb.plane_earth_db(10000, 438.1, 1.5, 1.5)
        self.assertAlmostEqual(b - a, 40.0, places=6)
        self.assertEqual(lb.plane_earth_db(5, 438.1, 1.5, 1.5), lb.fspl_db(5, 438.1))

    def test_p1411_table9(self):
        f = 400.0
        # Median NLoS, eq. (61), suburban, at 1 km.
        self.assertAlmostEqual(lb.p1411_db(1000, f, 50), 9.5 + 45 * math.log10(f), places=6)
        # LoS correction at p = 50 is 0 (Table 9), at 10 m it is LoS.
        self.assertAlmostEqual(lb.p1411_db(10, f, 50), lb.fspl_db(10, f), places=3)
        # NLoS corrections of Table 9: +9.0 dB at 90 %, -9.0 dB at 10 %.
        self.assertAlmostEqual(lb.p1411_db(1000, f, 90) - lb.p1411_db(1000, f, 50), 8.97, places=2)
        self.assertAlmostEqual(lb.p1411_db(1000, f, 10) - lb.p1411_db(1000, f, 50), -8.97, places=2)

    def test_required_esn0_from_csv(self):
        d = tempfile.mkdtemp()
        try:
            path = os.path.join(d, "per_p1.csv")
            with open(path, "w") as f:
                f.write("# fart-phytest per: profile 1\n"
                        "esn0_db,per\n13.0,0.0500\n14.0,0.0100\n15.0,0.0000\n")
            self.assertEqual(lb.required_esn0(1, path=path), 14.0)
            self.assertEqual(lb.required_esn0(1, 0.05, path=path), 13.0)
            with self.assertRaises(ValueError):
                lb.required_esn0(1, -1.0, path=path)
        finally:
            shutil.rmtree(d)

    def test_missing_phy_tables(self):
        d = tempfile.mkdtemp()
        os.environ["FART_PHY_DATA"] = d
        try:
            with self.assertRaisesRegex(FileNotFoundError, "make phy-tables"):
                lb.required_esn0(1)
        finally:
            del os.environ["FART_PHY_DATA"]
            shutil.rmtree(d)

    def test_range_monotonic_in_power(self):
        s = lb.sensitivity_dbm(20833.3, 14, lb.system_nf_db(), 3)
        r1 = lb.max_range_m("pe", 438.1, 20, s)
        r2 = lb.max_range_m("pe", 438.1, 30, s)
        self.assertGreater(r2, r1)
        self.assertAlmostEqual(r2 / r1, 10 ** (10 / 40), delta=0.02)


def text(path):
    with open(path) as f:
        return f.read()


def jsonl(path):
    return [json.loads(x) for x in text(path).splitlines()]


def csv_rows(path):
    import csv
    with open(path, newline="") as f:
        return list(csv.DictReader(f))


def fake_fartd(path, replies):
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    srv.bind(path)
    srv.listen(4)
    srv.settimeout(5)

    def loop():
        try:
            while True:
                c, _ = srv.accept()
                cmd = c.recv(512).decode()
                c.send(replies(cmd).encode())
                c.close()
        except OSError:
            pass
    threading.Thread(target=loop, daemon=True).start()
    return srv


class LoggerSession(unittest.TestCase):
    def test_run_event_analyse(self):
        d = tempfile.mkdtemp(prefix="ff")
        try:
            gnss = os.path.join(d, "nmea.txt")
            with open(gnss, "w") as f:
                f.write(nmea("GNRMC,094500.000,A,5005.000,N,01425.000,E,0.0,0.0,171126,,,A")
                        + "\r\n")
                f.write(nmea("GNGGA,094500.000,5005.000,N,01425.000,E,1,09,0.8,300.0,M,,M,,")
                        + "\r\n")
            thermal = thermal_dir(os.path.join(d, "thermal"),
                                  {0: ("cpu-thermal", "47649\n")})
            n = {"i": 0}

            def reply(cmd):
                n["i"] += 1
                k = n["i"]
                return ("ok\nstatus.callsign=N5CALL-C\nstatus.address=0x0001\n"
                        "test.rx=%d\ntest.rx_lost=%d\ntest.rx_bytes=%d\n"
                        "neighbour addr=0x0002 callsign=N5CALL-B ipv4=- "
                        "rssi_db=-50.0 snr_db=18.5 cfo_hz=210\n" % (10 * k, k, 2560 * k))
            srv = fake_fartd(os.path.join(d, "c"), reply)
            base, run = os.path.join(d, "data"), os.path.join(d, "run")
            rc = fl.main(["--dir", base, "--run-dir", run, "run", "--socket",
                          os.path.join(d, "c"), "--ini", "/nonexistent", "--gnss", gnss,
                          "--busctl", "none", "--monitor", "none", "--period", "0.05",
                          "--thermal", thermal, "--count", "4"])
            srv.close()
            self.assertEqual(rc, 0)
            cur = os.path.realpath(os.path.join(base, "current"))
            self.assertTrue(os.path.basename(cur).endswith("-N5CALL-C"))
            with open(os.path.join(run, "status.json")) as f:
                st = json.load(f)
            for k in ("time", "session", "cpu_temp_c", "battery", "gnss", "fartd"):
                self.assertIn(k, st)
            self.assertEqual(st["cpu_temp_c"], 47.6)
            self.assertEqual(st["battery"], {"vbat_v": None, "ibat_a": None,
                                             "soc_pct": None, "charging": None,
                                             "tdie_c": None, "state": "off"})
            self.assertEqual(set(st["gnss"]), {"fix", "lat", "lon", "alt_m", "sats", "utc"})
            self.assertTrue(st["fartd"]["up"])
            self.assertTrue(st["gnss"]["fix"])
            self.assertEqual(fl.main(["--dir", base, "event", "--src", "ui", "ping_result",
                                      "rtt_ms=120.5", "peer=N5CALL-B"]), 0)
            samples = jsonl(os.path.join(cur, "samples.jsonl"))
            self.assertEqual([s["type"] for s in samples],
                             ["start", "sample", "sample", "sample", "sample", "stop"])
            for s in samples[1:5]:
                self.assertEqual(s["cpu_temp_c"], 47.6)
                self.assertIsNone(s["battery"])           # --busctl none
            ev = jsonl(os.path.join(cur, "events.jsonl"))
            self.assertEqual(ev[0]["type"], "ping_result")
            self.assertEqual(ev[0]["rtt_ms"], 120.5)

            # No thermal zone: null in the status file and in the samples.
            base2, run2 = os.path.join(d, "data2"), os.path.join(d, "run2")
            rc = fl.main(["--dir", base2, "--run-dir", run2, "run", "--socket",
                          os.path.join(d, "nofartd"), "--ini", "/nonexistent",
                          "--gnss", "none", "--busctl", "none", "--monitor", "none",
                          "--thermal", os.path.join(d, "nope"), "--period", "0.01",
                          "--callsign", "N5CALL-C", "--count", "1"])
            self.assertEqual(rc, 0)
            with open(os.path.join(run2, "status.json")) as f:
                self.assertIsNone(json.load(f)["cpu_temp_c"])
            cur2 = os.path.realpath(os.path.join(base2, "current"))
            self.assertIsNone(jsonl(os.path.join(cur2, "samples.jsonl"))[1]["cpu_temp_c"])

            # A second unit: same place + 100 m north, and a cut last line.
            other = os.path.join(d, "20261117T094500Z-N5CALL-B")
            os.makedirs(other)
            with open(os.path.join(other, "meta.json"), "w") as f:
                json.dump({"callsign": "N5CALL-B"}, f)
            dlat = math.degrees(100.0 / fa.EARTH_R_M)
            t0 = samples[1]["t"]
            with open(os.path.join(other, "samples.jsonl"), "w") as f:
                for i in range(4):
                    utc = samples[1]["gnss"]["utc_ts"] + i * 0.05
                    f.write(json.dumps({"type": "sample", "t": t0 + i * 0.05, "gnss": {
                        "fix": True, "lat": 50 + 5 / 60 + dlat, "lon": 14 + 25 / 60,
                        "utc_ts": utc}, "fartd": {}}) + "\n")
                f.write('{"type":"sample","t":')          # power loss
            out = os.path.join(d, "out")
            # the PHY tables of "make phy-tables", here two small ones
            phy = os.path.join(d, "phy")
            os.makedirs(phy)
            with open(os.path.join(phy, "profiles.csv"), "w") as f:
                f.write("id,name,symrate\n1,gmsk-25k-r34,20833.3\n")
            with open(os.path.join(phy, "per_p1.csv"), "w") as f:
                f.write("# fart-phytest per: profile 1\nesn0_db,per\n3.0,0.5\n4.0,0.0\n")
            os.environ["FART_PHY_DATA"] = phy
            try:
                self.assertEqual(fa.main([cur, other, "-o", out, "--profile", "1",
                                          "--tx-dbm", "20"]), 0)
            finally:
                del os.environ["FART_PHY_DATA"]
            rows = csv_rows(os.path.join(out, "link.csv"))
            self.assertEqual(len(rows), 4)
            self.assertAlmostEqual(float(rows[0]["distance_m"]), 100.0, delta=0.2)
            self.assertEqual(rows[0]["tx"], "N5CALL-B")
            self.assertAlmostEqual(float(rows[1]["loss"]), 1 / 11, places=6)
            self.assertIn("| N5CALL-B -> N5CALL-C | ", text(os.path.join(out, "summary.md")))
            self.assertTrue(os.path.getsize(os.path.join(out, "snr.svg")) > 500)
            evs = csv_rows(os.path.join(out, "events.csv"))
            self.assertEqual(evs[0]["type"], "ping_result")
        finally:
            shutil.rmtree(d)


if __name__ == "__main__":
    unittest.main(verbosity=1)
