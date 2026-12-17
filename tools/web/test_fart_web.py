# SPDX-License-Identifier: GPL-3.0-or-later
"""Host tests of fart-web: the parser of the fartd answers, the parser of
"fartctl help", the ini helpers and the files that the settings page
writes. They need no network and no fartd. Run them from tools/web/ with

    python3 -m unittest test_fart_web
"""
import importlib.util
import io
import os
import re
import socket
import tempfile
import threading
import types
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
_spec = importlib.util.spec_from_file_location("fart_web", os.path.join(HERE, "fart-web.py"))
fw = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(fw)

FARTD_INI = """[station]
callsign = N0CALL            # your callsign
[auth]
mode = verify-if-known       # off, verify-if-known, require
[radio]
backend = alsa
center_hz = 433000000
radio_rate = 125000
ctl_cmd = /opt/fart/bin/fart-rpi-ctl --freq %f --rate 125 --lna 24 --pga 24 --tx-min-hz 430000000 --tx-max-hz 440000000
[txpower]
pa_allow = no
[phy]
profile = 1
[safety]
tx_enable = no
"""

# radio.ini as the LinHT field UI writes it, with the PA lock open
LINHT_RADIO = """# Radio settings of the field UI
[radio]
center_hz = 438100000
freq_corr_hz = 0
backend = linht-hwd
[phy]
profile = 1
[txpower]
pa_allow = yes
"""


class Parse(unittest.TestCase):
    def test_sections_tables_errors(self):
        out = fw.parse("ok\nstatus.callsign=N0CALL\nstatus.cpu_temp_c=61.5\n"
                       "status.address=0x0204\nbusy.peak_dbfs=nan\n"
                       "neighbour addr=0x0001 snr_db=12.5 callsign=N1CALL\n")
        self.assertEqual(out["status"]["callsign"], "N0CALL")
        self.assertEqual(out["status"]["cpu_temp_c"], 61.5)
        self.assertEqual(out["status"]["address"], "0x0204")
        self.assertEqual(out["busy"]["peak_dbfs"], "nan")
        self.assertEqual(out["+neighbour"][0]["snr_db"], 12.5)
        self.assertEqual(fw.parse("error: usage: atten DB1 DB2\n"),
                         {"error": "usage: atten DB1 DB2"})

    def test_help(self):
        text = ("  busy                  busy channel detector\n\nShows how much.\n\n"
                "section busy\n  The busy channel detector after 'busy'.\n\n"
                "  state\n      'unknown' during the first 3 s.\n\n"
                "  share_pct  (%)\n      Blocks of the window\n      with signals.\n\n"
                "table level\n  One row per level.\n\n  dbm  (dBm)\n      Power.\n")
        h = fw.parse_help(text)
        self.assertEqual(h["busy"][""], "The busy channel detector after 'busy'.")
        self.assertEqual(h["busy"]["share_pct"], ["%", "Blocks of the window with signals."])
        self.assertEqual(h["+level"]["dbm"], ["dBm", "Power."])



class Listen(unittest.TestCase):
    def test_default_port_is_8017(self):
        """Port 80 is left to a web server with TLS and a login in front."""
        self.assertEqual(fw.parse_args([]).listen, "0.0.0.0:8017")
        self.assertEqual(fw.parse_args(["--listen", "127.0.0.1:9000"]).listen, "127.0.0.1:9000")

    def test_service_units_use_the_default(self):
        root = os.path.join(HERE, "..", "..", "platform")
        for board in ("linht", "rpi-sx1255"):
            with open(os.path.join(root, board, "systemd", "fart-web.service")) as f:
                self.assertIn("Environment=FART_WEB_LISTEN=0.0.0.0:8017\n", f.read(), board)

class Allowed(unittest.TestCase):
    def ok(self, cmd):
        w, _, a = cmd.partition(" ")
        return w in fw.ALLOWED and re.fullmatch(fw.ALLOWED[w], a) is not None

    def test_whitelist(self):
        for c in ("tx on", "trust WDED-DWGW-PJ5P-BP3W hotspot", "deny N1CALL",
                  "replace N1CALL WDED-DWGW-PJ5P-BP3W",
                  "replace N0CALL/P WDED-DWGW-PJ5P-BP3W",
                  "atten 2.5 2.5", "rxgain 24 24", "rec start test_1", "status"):
            self.assertTrue(self.ok(c), c)
        for c in ("quit", "iqtap /tmp/x 0", "burstlog /etc/passwd", "tx on; quit",
                  "rec start ../x", "atten 1.3 2", "trust a b", "replace a b c",
                  "replace WDED-DWGW-PJ5P-BP3W",
                  "replace N1CALL WDED-DWGW-PJ5P-BP3W hotspot"):
            self.assertFalse(self.ok(c), c)
        self.assertNotIn("quit", fw.READ_ONLY)
        # the detail behind the TX DC mark of the status page
        self.assertIn("txobs", fw.READ_ONLY)
        self.assertTrue(self.ok("txobs"))
        self.assertTrue(set(fw.READ_ONLY) <= set(fw.ALLOWED) | {"monitor", "dpd", "iqtap", "burstlog"})


class Ini(unittest.TestCase):
    def test_set_keeps_comment(self):
        t = fw.ini_set(FARTD_INI, "station", "callsign", "N0CALL-4")
        self.assertIn("callsign = N0CALL-4", t)
        self.assertIn("# your callsign", t)
        self.assertEqual(fw.ini_get(t, "station", "callsign"), "N0CALL-4")
        self.assertIsNone(fw.ini_set(FARTD_INI, "station", "nokey", "x"))

    def test_put_del(self):
        t = fw.ini_put("[a]\nx = 1\n", "a", "y", "2")
        self.assertEqual(fw.ini_get(t, "a", "y"), "2")
        t = fw.ini_put(t, "b", "z", "3")
        self.assertEqual(fw.ini_get(t, "b", "z"), "3")
        self.assertIsNone(fw.ini_get(fw.ini_del(t, "a", "x"), "a", "x"))

    def test_ctl_cmd(self):
        c = fw.ctl_cmd_with("h --freq %f --rate 125 --lna 24 --pga 24", 250000, 30, 10)
        self.assertEqual(c, "h --freq %f --rate 250 --lna 30 --pga 10")
        self.assertEqual(fw.ctl_opts(c)["lna"], 30)


def settings(**kw):
    n = dict(center_hz=437000000, freq_corr_hz=-150, profile=1, lna=24, pga=24,
             tx_at_start=False)
    n.update(kw)
    return n


class RadioIni(unittest.TestCase):
    def test_keeps_pa_lock_and_backend(self):
        t = fw.radio_ini_text(LINHT_RADIO, FARTD_INI, settings())
        self.assertEqual(fw.ini_get(t, "txpower", "pa_allow"), "yes")
        self.assertEqual(fw.ini_get(t, "radio", "backend"), "linht-hwd")
        self.assertEqual(fw.ini_get(t, "radio", "center_hz"), "437000000")
        self.assertEqual(fw.ini_get(t, "safety", "tx_enable"), "no")

    def test_rate_keys_only_when_needed(self):
        t = fw.radio_ini_text("", FARTD_INI, settings())
        self.assertIsNone(fw.ini_get(t, "radio", "ctl_cmd"))
        t = fw.radio_ini_text("", FARTD_INI, settings(profile=8))
        self.assertEqual(fw.ini_get(t, "radio", "radio_rate"), "250000")
        self.assertEqual(fw.ini_get(t, "radio", "block_len"), "256")
        self.assertIn("--rate 250", fw.ini_get(t, "radio", "ctl_cmd"))
        t = fw.radio_ini_text("", FARTD_INI, settings(profile=14))
        self.assertEqual(fw.ini_get(t, "radio", "radio_rate"), "500000")
        self.assertEqual(fw.ini_get(t, "radio", "block_len"), "256")
        self.assertIn("--rate 500", fw.ini_get(t, "radio", "ctl_cmd"))
        t = fw.radio_ini_text("", FARTD_INI, settings(lna=36))
        self.assertIsNone(fw.ini_get(t, "radio", "radio_rate"))
        self.assertIn("--lna 36", fw.ini_get(t, "radio", "ctl_cmd"))
        # back to the values of fartd.ini: the rate keys go away
        t = fw.radio_ini_text(t, FARTD_INI, settings())
        self.assertIsNone(fw.ini_get(t, "radio", "ctl_cmd"))

    def test_profile_choice(self):
        # fixed: [mac] rate = fixed, even when fartd.ini has a rate selection
        t = fw.radio_ini_text("", FARTD_INI, settings(profile=7, profile_mode="fixed"))
        self.assertEqual(fw.ini_get(t, "mac", "rate"), "fixed")
        # adaptive without the auto mode of fartd: the rate selection of the MAC
        t = fw.radio_ini_text("", FARTD_INI, settings(profile=7, profile_mode="adaptive"))
        self.assertEqual(fw.ini_get(t, "mac", "rate"), "snr-v")
        self.assertEqual(fw.ini_get(t, "phy", "profile"), "7")
        self.assertEqual(fw.ini_get(t, "radio", "radio_rate"), "250000")


class Station(unittest.TestCase):
    def setUp(self):
        self.d = tempfile.TemporaryDirectory()
        e = self.d.name
        for name, text in (("fartd.ini", FARTD_INI),
                           ("role-client.ini", "[lan]\ninterface = usb0\nipv4 = nat\n"),
                           ("role-hotspot.ini", "[uplink]\ninterface = none\nipv4 = routed\n")):
            with open(os.path.join(e, name), "w") as f:
                f.write(text)
        a = types.SimpleNamespace(ctl=os.path.join(e, "none.ctl"), etc=e, service="fartd.service",
                                  fartctl="", fartd="", log=None)
        self.st = fw.Station(a)
        fw.lan_interfaces = lambda: [{"name": "eth0", "state": "up", "ipv4": []},
                                     {"name": "usb0", "state": "up", "ipv4": []}]

    def tearDown(self):
        self.d.cleanup()

    def test_client_default_interface_from_installer_file(self):
        with open(self.st.path("role.ini"), "w") as f:
            f.write("[station]\nrole = client\ninclude = x/role-client.ini\n[client]\nnetwork = any\n")
        c = self.st.config()
        self.assertEqual(c["role"], "client")
        self.assertEqual(c["forward_if"], "usb0")

    def test_check_and_files(self):
        n, err = self.st.check({"callsign": "n0call-4", "role": "hotspot", "network_name": "NET-1",
                                "forward_if": "eth0", "forward_mode": "routed", "open": True})
        self.assertEqual(err, [])
        files = self.st.new_files(n)
        self.assertEqual(fw.ini_get(files["fartd.ini"], "station", "callsign"), "N0CALL-4")
        r = files["role.ini"]
        self.assertEqual(fw.ini_get(r, "station", "role"), "hotspot")
        self.assertEqual(fw.ini_get(r, "uplink", "interface"), "eth0")
        self.assertEqual(fw.ini_get(r, "uplink", "ipv4"), "routed")
        self.assertEqual(fw.ini_get(r, "hotspot", "open"), "yes")
        _, err = self.st.check({"callsign": "nope", "forward_if": "wlan9", "profile": 20})
        self.assertEqual(len(err), 3)

    def test_adaptive_start_profile(self):
        c = self.st.config()
        for k in ("profile_class", "profile_classes", "class_auto"):
            self.assertNotIn(k, c)
        # profile 1 is in no rate group
        n, err = self.st.check({"profile": 1, "profile_mode": "adaptive"})
        self.assertTrue(any(e.startswith("profile:") for e in err))
        # the start profile stays as given, [mac] rate selects in its group
        n, err = self.st.check({"profile": 8, "profile_mode": "adaptive"})
        self.assertEqual(err, [])
        r = self.st.new_files(n)["radio.ini"]
        self.assertEqual(fw.ini_get(r, "phy", "profile"), "8")
        self.assertEqual(fw.ini_get(r, "mac", "rate"), "snr-v")
        # the profile of a fixed choice stays
        n, err = self.st.check({"profile": 9, "profile_mode": "fixed"})
        r = self.st.new_files(n)["radio.ini"]
        self.assertEqual(fw.ini_get(r, "phy", "profile"), "9")
        self.assertEqual(fw.ini_get(r, "mac", "rate"), "fixed")

    def test_config_of_adaptive_files(self):
        with open(self.st.path("radio.ini"), "w") as f:
            f.write("[phy]\nprofile = 8\n[mac]\nrate = snr-v\n")
        c = self.st.config()
        self.assertEqual((c["profile_mode"], c["profile"]), ("adaptive", 8))

    def test_peer_forwards_nothing(self):
        n, err = self.st.check({"role": "peer", "forward_if": "eth0"})
        self.assertEqual((err, n["forward_if"]), ([], "none"))
        self.assertNotIn("[uplink]", self.st.new_files(n)["role.ini"])

    def test_radio_interface_from_fartd_ini(self):
        self.assertEqual(self.st.radio_if(), "radio0")
        with open(self.st.path("fartd.ini"), "a") as f:
            f.write("[net]\ntun_name = radio7\n")
        self.assertEqual(self.st.radio_if(), "radio7")


class RadioSide(unittest.TestCase):
    """The connections over the radio interface are dropped. The loopback
    stands in for the radio interface here: the kernel routes 127.0.0.1
    through lo."""

    def test_route_of_the_loopback(self):
        dev = fw.route_oif("127.0.0.1", "127.0.0.1")
        if dev is None:
            self.skipTest("no rtnetlink here")
        self.assertEqual(dev, "lo")

    def test_over_radio(self):
        if fw.route_oif("127.0.0.1", "127.0.0.1") is None:
            self.skipTest("no rtnetlink here")
        self.assertTrue(fw.over_radio("127.0.0.1", "127.0.0.1", "lo"))
        # another interface, or no radio interface on this host
        self.assertFalse(fw.over_radio("127.0.0.1", "127.0.0.1", "radio-none"))
        self.assertFalse(fw.over_radio("127.0.0.1", "127.0.0.1", "../x"))

    def serve(self, radio, allow=False):
        srv = fw.Server(("127.0.0.1", 0), fw.Handler)
        srv.radio_if = lambda: radio
        srv.allow_radio = allow
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        self.addCleanup(srv.server_close)
        self.addCleanup(srv.shutdown)
        return srv.server_address[1]

    def get(self, port):
        with socket.create_connection(("127.0.0.1", port), timeout=5) as s:
            s.sendall(b"GET /nothing.txt HTTP/1.0\r\n\r\n")
            out = b""
            while True:
                b = s.recv(4096)
                if not b:
                    return out
                out += b

    def test_server_drops_radio(self):
        if fw.route_oif("127.0.0.1", "127.0.0.1") is None:
            self.skipTest("no rtnetlink here")
        fw.Handler.static = HERE
        self.assertEqual(self.get(self.serve("lo")), b"")
        self.assertTrue(self.get(self.serve("lo", allow=True)).startswith(b"HTTP/1.0 404"))
        self.assertTrue(self.get(self.serve("radio-none")).startswith(b"HTTP/1.0 404"))


class Body(unittest.TestCase):
    def handler(self, length):
        h = fw.Handler.__new__(fw.Handler)
        h.headers = {"Content-Length": length}
        h.rfile = io.BytesIO(b'{"a": 1}')
        return h

    def test_content_length(self):
        self.assertEqual(self.handler("8").body(), {"a": 1})
        for bad in ("-1", "65537"):
            with self.assertRaises(ValueError):
                self.handler(bad).body()


if __name__ == "__main__":
    unittest.main()
