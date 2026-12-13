#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Make the screenshots of the web UI for the getting started guide.

fart-web runs against tools/web/mock-fartd.py, which answers like fartd
with made-up values (the invented callsigns N1CALL to N3CALL), and a
headless Chromium of Playwright takes the pictures in the light theme.
The PNG files are stored in docs/getting-started/images/, because the
LaTeX image of CI has no browser; run this script again after a change
of the page and commit the new files:

    uv run --with playwright python3 docs/getting-started/web-screens.py

Playwright needs its Chromium once (uv run --with playwright playwright
install chromium), or CHROMIUM=PATH names a Chromium that is already
installed. Nothing outside a temporary directory is written except
the PNG files, and no radio is touched.
"""
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time

from playwright.sync_api import sync_playwright

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))
OUT = os.path.join(ROOT, "docs", "getting-started", "images")
WEB = os.path.join(ROOT, "tools", "web")
WIDTH = 1100

# name, page, height of the picture in CSS pixels (from the top of the page)
SHOTS = [
    ("web-status", "status", 900),
    ("web-stations", "stations", 640),
    ("web-settings", "settings", 1050),
]


# fart-web as on an installed Pi: the host name of a fresh Raspberry Pi OS and
# an active fartd service, in place of the host and the systemd of this PC
SERVE = """
import importlib.util, socket, sys
spec = importlib.util.spec_from_file_location("fart_web", sys.argv[1])
fw = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fw)
socket.gethostname = lambda: "raspberrypi"
fw.Station.service_state = lambda self: "active"
sys.argv = sys.argv[1:]
fw.main()
"""


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def wait_for(path_or_port, timeout=10.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if isinstance(path_or_port, str):
            if os.path.exists(path_or_port):
                return
        else:
            with socket.socket() as s:
                if s.connect_ex(("127.0.0.1", path_or_port)) == 0:
                    return
        time.sleep(0.1)
    sys.exit("web-screens: %s did not come up" % path_or_port)


def main():
    os.makedirs(OUT, exist_ok=True)
    work = tempfile.mkdtemp(prefix="fart-web-screens-")
    procs = []
    try:
        etc = os.path.join(work, "etc")
        shutil.copytree(os.path.join(ROOT, "platform", "rpi-sx1255", "configs"), etc)
        sock = os.path.join(work, "mock.ctl")
        port = free_port()
        procs.append(subprocess.Popen([sys.executable, os.path.join(WEB, "mock-fartd.py"), sock,
                                       "--board", "rpi", "--role", "peer"]))
        wait_for(sock)
        procs.append(subprocess.Popen([sys.executable, "-c", SERVE, os.path.join(WEB, "fart-web.py"),
                                       "--listen", "127.0.0.1:%d" % port, "--ctl", sock,
                                       "--etc", etc, "--static", os.path.join(WEB, "static"),
                                       "--fartd", os.path.join(work, "no-fartd"),
                                       "--log", os.path.join(work, "fartd.log")]))
        wait_for(port)
        with sync_playwright() as p:
            browser = p.chromium.launch(executable_path=os.environ.get("CHROMIUM") or None)
            page = browser.new_page(viewport={"width": WIDTH, "height": 900},
                                    device_scale_factor=2)
            page.add_init_script("localStorage.setItem('fart-theme', 'light')")
            # the mock switches the transmitter on, so that the pictures show a working station
            page.goto("http://127.0.0.1:%d/#status" % port)
            page.wait_for_timeout(1500)
            page.evaluate("fetch('/api/cmd', {method: 'POST', headers: {'X-FART': '1', "
                          "'Content-Type': 'application/json'}, body: JSON.stringify({cmd: 'tx on'})})")
            for name, where, height in SHOTS:
                page.goto("http://127.0.0.1:%d/#%s" % (port, where))
                page.set_viewport_size({"width": WIDTH, "height": height})
                page.wait_for_timeout(5000)
                path = os.path.join(OUT, name + ".png")
                page.screenshot(path=path, clip={"x": 0, "y": 0, "width": WIDTH, "height": height})
                print("web-screens: %s" % os.path.relpath(path, ROOT))
            browser.close()
    finally:
        for pr in procs:
            pr.terminate()
            pr.wait(timeout=5)
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    main()
