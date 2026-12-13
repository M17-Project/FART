#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The role.ini that fart-web writes (Settings, Role), loaded by the
configuration parser of fartd after fartd.ini, as on a unit.

On a LinHT the web UI and the field UI (SET, Role) set the same roles, so
fartd must read the same settings from both files. A role that forwards
nothing has no LAN and no uplink interface in fartd, on a LinHT and on a
Raspberry Pi, and no file names an interface "none".

    test_role_ini.py PATH/role_ini_settings
"""
import importlib.util
import os
import subprocess
import sys
import tempfile
import unittest

SRC = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
LINHT = os.path.join(SRC, "platform/linht/configs")
RPI = os.path.join(SRC, "platform/rpi-sx1255/configs")
_spec = importlib.util.spec_from_file_location("fart_web", os.path.join(SRC, "tools/web/fart-web.py"))
fw = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(fw)

HELPER = None


def web_text(etc, role, forward_if="none", forward_mode="routed"):
    return fw.role_ini_text(etc, {
        "role": role, "network_name": "N0CALL", "open": False, "beacon_mode": "silent",
        "network": "any", "forward_if": forward_if, "forward_mode": forward_mode})


def settings(etc, role_text):
    """(settings of fartd, "") for fartd.ini of etc and then this
    role.ini, or (None, the error of fartd)"""
    with tempfile.TemporaryDirectory() as d:
        p = os.path.join(d, "role.ini")
        with open(p, "w") as f:
            f.write(role_text)
        r = subprocess.run([HELPER, "load", os.path.join(etc, "fartd.ini"), p],
                           capture_output=True, text=True, timeout=30)
    if r.returncode != 0:
        return None, r.stderr.strip()
    return dict(line.split("=", 1) for line in r.stdout.splitlines()), ""


class RoleIni(unittest.TestCase):
    def load(self, etc, text):
        s, err = settings(etc, text)
        self.assertIsNotNone(s, "fartd refuses the file: %s\n%s" % (err, text))
        return s

    def test_same_as_field_ui(self):
        """LinHT: every role and uplink of SET, Role gives the same
        settings from the file of the web UI"""
        cases = (("peer", 0, "none", "routed"), ("client", 0, "usb0", "routed"),
                 ("hotspot", 0, "none", "routed"), ("hotspot", 1, "usb0", "routed"),
                 ("hotspot", 2, "usb0", "nat"))
        for role, up, fwd_if, fwd_mode in cases:
            with self.subTest(role=role, uplink=up):
                r = subprocess.run([HELPER, "field", LINHT, role, str(up)],
                                   capture_output=True, text=True, timeout=30)
                if r.returncode == 77:
                    self.skipTest("a build without the field UI")
                self.assertEqual(r.returncode, 0)
                field = self.load(LINHT, r.stdout)
                web = self.load(LINHT, web_text(LINHT, role, fwd_if, fwd_mode))
                self.assertEqual(web, field)

    def test_client_without_forwarding(self):
        """a client that forwards nothing has no LAN interface, although
        role-client.ini of a LinHT names usb0 with NAT"""
        for etc in (LINHT, RPI):
            with self.subTest(etc=os.path.relpath(etc, SRC)):
                s = self.load(etc, web_text(etc, "client"))
                self.assertEqual((s["role"], s["lan_if"], s["lan_ipv4"], s["uplink_if"]),
                                 (self.load(LINHT, web_text(LINHT, "client", "usb0"))["role"],
                                  "", "off", ""))

    def test_client_with_forwarding(self):
        for etc, name in ((LINHT, "usb0"), (RPI, "eth0")):
            with self.subTest(etc=os.path.relpath(etc, SRC)):
                s = self.load(etc, web_text(etc, "client", name))
                self.assertEqual((s["lan_if"], s["lan_ipv4"], s["uplink_if"]), (name, "nat", ""))

    def test_installer_client_file(self):
        """a role.ini without [lan] lines, as the field UI writes it for a
        client: the LAN of the installer file"""
        text = "[station]\nrole = client\ninclude = %s/role-client.ini\n[client]\nnetwork = any\n"
        self.assertEqual(self.load(LINHT, text % LINHT)["lan_if"], "usb0")
        self.assertEqual(self.load(RPI, text % RPI)["lan_if"], "")

    def test_peer_and_hotspot(self):
        for etc, name in ((LINHT, "usb0"), (RPI, "eth0")):
            with self.subTest(etc=os.path.relpath(etc, SRC)):
                s = self.load(etc, web_text(etc, "peer"))
                self.assertEqual((s["lan_ipv4"], s["uplink_if"]), ("off", ""))
                self.assertNotEqual(s["lan_if"], "none")
                s = self.load(etc, web_text(etc, "hotspot"))
                self.assertEqual((s["uplink_if"], s["uplink_auto"]), ("", "0"))
                self.assertNotEqual(s["lan_if"], "none")
                for mode in ("routed", "nat"):
                    s = self.load(etc, web_text(etc, "hotspot", name, mode))
                    self.assertEqual((s["uplink_if"], s["uplink_ipv4"]), (name, mode))
                    self.assertNotEqual(s["lan_if"], "none")


if __name__ == "__main__":
    HELPER = sys.argv.pop(1)
    unittest.main()
