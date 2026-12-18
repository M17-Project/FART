#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The field UI sets up every new fartd: transmitter, HELLO and level.

It also keeps the transmitter of fartd in step with the link at every poll:
a "tx on" from somewhere else with the link off is switched off within one
poll, and a fartd that refuses gets fewer and fewer tries, not one per
poll.

The UI (fart-field-ui-rec, the UI without a display) runs against
field-ui/dev/fake-fartd.py, which emulates a restart of fartd as it goes on
a LinHT: after the restart command the old fartd goes on
answering for a few seconds while it exits, then the new one answers on the
same socket with the transmitter on ([safety] tx_enable = yes), so the UI
never sees fartd down. The UI must tell the new fartd by its status.pid,
take the restart as done only then, and set the transmitter, the HELLO
interval and the PA level of the session on it.

A new role of SET writes role.ini and runs the role command (fart-mode
role-apply on the unit), guarded in the same way: fartd must come back with
the new role, else the old role.ini comes back and the command runs again.

A change of fartd.ini (here the address) keeps the rest of the file.

usage: test_field_ui_restart.py FART_FIELD_UI_REC
"""
import concurrent.futures
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
DEV = os.path.join(HERE, "..", "field-ui", "dev")
FARTD_INI = os.path.join(HERE, "..", "configs", "fartd.ini")
# longer than the 2 s of the old guard, so that a poll of the UI falls
# into the time when only the old fartd answers
LAG_S = 3.5
SET_PA = "right,right," + "down," * 8      # SET, the row PA
SET_HOTSPOT = "right,right,down,down,enter,down,down,enter,down,enter"
PTT = "pttdown,sleep:1.7,pttup"            # link on


class Run:
    """One UI against one fake fartd in a work directory. The checks of a
    scenario go to its own list, because the scenarios run in parallel."""

    def __init__(self, ui, keys, fake_args=(), peer=None, ft_running=False,
                 role_cmd=None, role_ini=None, restart_s=30, radio_ini=None,
                 m33=False, fartd_ini=None):
        self.out = []
        self.d = tempfile.mkdtemp(prefix="fu-restart-")
        d = self.d
        self.sock = os.path.join(d, "fartd.ctl")
        self.log = os.path.join(d, "fartd.log")
        self.events = os.path.join(d, "events.jsonl")
        self.radio_ini = os.path.join(d, "radio.ini")
        self.role_ini = os.path.join(d, "role.ini")
        if role_ini is not None:
            with open(self.role_ini, "w") as f:
                f.write(role_ini)
        if radio_ini is not None:
            with open(self.radio_ini, "w") as f:
                f.write(radio_ini)
        self.fartd_ini = FARTD_INI
        if fartd_ini is not None:
            self.fartd_ini = os.path.join(d, "fartd.ini")
            with open(self.fartd_ini, "w") as f:
                f.write(fartd_ini)
        # what fart-mode needs for linht-m33: here only when m33
        m33_shm = os.path.join(d, "m33-shm")
        m33_fw = os.path.join(d, "fart-m33.elf")
        if m33:
            for p in (m33_shm, m33_fw):
                open(p, "w").close()
        self.ft_dir = os.path.join(d, "ftest")
        os.mkdir(self.ft_dir)
        with open(os.path.join(d, "ui.conf"), "w") as f:
            f.write("volume = 60\n" + ("peer = %s\n" % peer if peer else ""))
        with open(os.path.join(d, "link.conf"), "w") as f:
            f.write("ui_link = no\ncharge = yes\n")
        with open(os.path.join(d, "ft.conf"), "w") as f:
            f.write("pa_allow = no\n")
        with open(os.path.join(d, "bus.txt"), "w") as f:
            f.write("charger State s on-battery\ngnss Fix s none\n")
        if ft_running:
            self.ft_state("running")
        self.fake = subprocess.Popen(
            [sys.executable, "-I", os.path.join(DEV, "fake-fartd.py"), self.sock,
             "--restart-lag", str(LAG_S), "--radio-ini", self.radio_ini,
             "--role-ini", os.path.join(d, "role.ini"),
             "--log", self.log] + list(fake_args))
        for _ in range(100):
            if os.path.exists(self.sock):
                break
            time.sleep(0.05)
        env = dict(os.environ, FART_FIELD_UI_FAKE_BUS=os.path.join(d, "bus.txt"))
        self.ui = subprocess.Popen(
            [ui, "-s", self.sock, "--status", os.path.join(d, "status.json"),
             "--session", os.path.join(d, "no-session"), "--fallback", self.events,
             "--ping-cmd", os.path.join(DEV, "fake-ping.sh"), "--keys", keys,
             "--radio-ini", self.radio_ini, "--ui-conf", os.path.join(d, "ui.conf"),
             "--fartd-ini", self.fartd_ini, "--link-conf", os.path.join(d, "link.conf"),
             "--link-state", os.path.join(d, "link"),
             "--link-status", os.path.join(d, "link-status.json"),
             "--link-on-cmd", "true", "--link-off-cmd", "true",
             "--restart-cmd", "kill -USR1 %d" % self.fake.pid,
             "--role-ini", self.role_ini,
             "--role-cmd", role_cmd or "kill -USR1 %d" % self.fake.pid,
             "--m33-shm", m33_shm, "--m33-fw", m33_fw,
             "--restart-s", str(restart_s),
             "--keygen-cmd", "false", "--no-tone", "--no-led",
             "--ft-conf", os.path.join(d, "ft.conf"), "--ft-dir", self.ft_dir,
             "--pa-dir", os.path.join(d, "patest"),
             "--cpu-temp", "", "--proc-stat", "", "--net-dir", os.path.join(d, "net"),
             "--screenshot", os.path.join(d, "shot.json")],
            env=env, stderr=open(os.path.join(d, "ui.log"), "w"))

    def check(self, cond, what):
        self.out.append((bool(cond), what))

    def ft_state(self, state):
        with open(os.path.join(self.ft_dir, "status.json.tmp"), "w") as f:
            json.dump({"state": state, "sched": "quick"}, f)
        os.rename(os.path.join(self.ft_dir, "status.json.tmp"),
                  os.path.join(self.ft_dir, "status.json"))

    def lines(self):
        """[(pid, command)] in the order in which the fake fartd got them."""
        try:
            with open(self.log) as f:
                return [(int(p), c) for p, _, c in
                        (ln.rstrip("\n").partition(" ") for ln in f)]
        except FileNotFoundError:
            return []

    def wait_cmd(self, cmd, timeout=20):
        t = time.monotonic() + timeout
        while time.monotonic() < t:
            if any(c == cmd for _, c in self.lines()):
                return True
            time.sleep(0.05)
        return False

    def ctl(self, cmd):
        """One command to the fake fartd, as fartctl sends it."""
        with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as s:
            s.connect(self.sock)
            s.send(cmd.encode())
            return s.recv(65536).decode()

    def tx_enable(self):
        for ln in self.ctl("all").splitlines():
            if ln.startswith("status.tx_enable="):
                return ln.endswith("=1")
        return None

    def restart(self):
        """A restart of fartd that the UI did not make (systemd, by hand)."""
        self.fake.send_signal(signal.SIGUSR1)

    def finish(self):
        try:
            rc = self.ui.wait(timeout=120)
        except subprocess.TimeoutExpired:
            self.ui.kill()
            rc = -1
        self.fake.terminate()
        self.fake.wait()
        if rc != 0:
            with open(os.path.join(self.d, "ui.log")) as f:
                self.out.append((False, "ui.log: " + f.read()))
        self.check(rc == 0, "the UI ran its keys and ended (rc %d)" % rc)
        pids = []
        for p, _ in self.lines():
            if p not in pids:
                pids.append(p)
        self.pids = pids
        self.ev = []
        if os.path.exists(self.events):
            with open(self.events) as f:
                self.ev = [json.loads(ln) for ln in f if ln.strip()]
        return self

    def to(self, pid):
        return [c for p, c in self.lines() if p == pid]


def pa_unlock_race(ui):
    """The link is off, the operator unlocks the PA in SET: the UI writes
    radio.ini and restarts fartd. The old fartd answers for LAG_S, then the
    new one comes with TX on."""
    r = Run(ui, SET_PA + "enterdown,sleep:2.3,enterup,down,enter,sleep:%.1f"
            % (LAG_S + 5)).finish()
    r.check(len(r.pids) == 2, "two fartd instances answered (%s)" % r.pids)
    if len(r.pids) != 2:
        return r
    old, new = r.pids
    r.check("tx off" in r.to(old), "the old fartd got tx off at the start of the UI")
    r.check("tx off" in r.to(new), "the new fartd got tx off (the link is off)")
    r.check("tx on" not in r.to(new), "and no tx on")
    t = [e["type"] for e in r.ev]
    r.check("fartd_restart" in t and "fartd_back" in t, "the restart is done: %s" %
            [x for x in t if x.startswith("fartd")])
    n = [e for e in r.ev if e["type"] == "fartd_new"]
    r.check([e.get("pid") for e in n] == [old, new],
            "fartd_new for the old fartd at the start and the new one after it")
    if "fartd_back" in t and n:
        r.check(t.index("fartd_back") > len(t) - 1 - t[::-1].index("fartd_new"),
                "fartd_back comes after the new fartd answered, not from the old one")
    r.check(any("pa_allow = yes" in ln for ln in open(r.radio_ini)),
            "radio.ini has the PA unlocked")
    return r


def external_restart(ui):
    """The link is on and searches, a PA level is chosen; systemd restarts
    fartd. The new fartd gets the HELLO interval of the link search and the
    PA level of the session again, and keeps its transmitter on."""
    keys = (PTT + ",sleep:0.5," + "right,right," + "down," * 7 +
            "enter,down,down,enter,down,enter,sleep:%.1f" % (LAG_S + 7))
    r = Run(ui, keys, fake_args=["--pa"], peer="0x0009")
    if r.wait_cmd("txpower 2"):
        time.sleep(0.5)
        r.restart()
    else:
        r.check(False, "the UI set the PA level 2")
    r.finish()
    r.check(len(r.pids) == 2, "two fartd instances answered (%s)" % r.pids)
    if len(r.pids) != 2:
        return r
    old, new = r.pids
    r.check("hello 2000" in r.to(old), "the old fartd had the HELLO of the search")
    r.check("hello 2000" in r.to(new), "the new fartd got it again")
    r.check("txpower 2" in r.to(new), "the new fartd got the PA level of the session")
    r.check("tx off" not in r.to(new), "its transmitter stays on (the link is on)")
    return r


def after_test(ui):
    """A field test runs with its own fartd and ends; fartd.service comes
    back while the UI still sees the test, and the socket never closes. The
    UI leaves the fartd of the test alone and sets up the one after it."""
    r = Run(ui, "sleep:%.1f" % (LAG_S + 9), ft_running=True)
    time.sleep(1.5)
    r.restart()
    time.sleep(LAG_S + 2)
    n_before = len(r.lines())
    r.ft_state("stopped")
    r.finish()
    r.check(len(r.pids) == 2, "two fartd instances answered (%s)" % r.pids)
    if len(r.pids) != 2:
        return r
    old, new = r.pids
    r.check(not any(c.startswith(("tx ", "hello ")) for c in r.to(old)),
            "the UI did not touch the fartd of the test")
    early = [c for p, c in r.lines()[:n_before] if p == new]
    r.check(not any(c.startswith(("tx ", "hello ")) for c in early),
            "nor the new fartd while the test ran")
    r.check("tx off" in r.to(new), "the new fartd got tx off after the test")
    r.check("hello default" in r.to(new), "and the HELLO interval of fartd.ini")
    return r


def external_tx_on(ui):
    """The link is off and somebody sends "fartctl tx on": the UI switches
    the transmitter off again at its next poll (1 s)."""
    r = Run(ui, "sleep:10")
    t_end = time.monotonic() + 8
    while time.monotonic() < t_end and not r.wait_cmd("tx off", 0.1):
        pass
    time.sleep(1.2)                        # the UI is in its polls now
    r.ctl("tx on")
    t0 = time.monotonic()
    dt = None
    while time.monotonic() - t0 < 5:
        if r.tx_enable() is False:
            dt = time.monotonic() - t0
            break
        time.sleep(0.05)
    r.finish()
    r.check(dt is not None and dt <= 2.0,
            "tx on with the link off was switched off after %s s" %
            ("%.2f" % dt if dt is not None else "never"))
    ev = [e for e in r.ev if e["type"] == "tx_off" and e.get("why") == "enforce"]
    r.check(len(ev) == 1 and ev[0].get("ok") is True,
            "one tx_off event by the link, why enforce (%d)" % len(ev))
    return r


def refused_tx_off(ui):
    """A fartd that refuses "tx off" with the link off: the UI tries again
    after 2, 4 and 8 s, not at every poll, and logs each try."""
    r = Run(ui, "sleep:12", fake_args=["--refuse-tx-off"]).finish()
    n = r.to(r.pids[0]).count("tx off") if r.pids else 0
    ev = [e for e in r.ev if e["type"] == "tx_off" and e.get("why") == "enforce"]
    # the start of the UI (link_tx_apply), then enforce at about 1, 3, 7 s
    r.check(2 <= n <= 5, "tx off sent %d times in about 12 s" % n)
    r.check(ev and all(e.get("ok") is False for e in ev),
            "each try is an event with ok false (%d)" % len(ev))
    r.check([e.get("refused") for e in ev] == list(range(len(ev))),
            "with the count of refusals before it")
    return r


def role_change(ui):
    """SET, Role, HOTSPOT, yes: role.ini of a hotspot, then the role
    command; the restart is done when fartd reports the role."""
    r = Run(ui, SET_HOTSPOT + ",sleep:%.1f" % (LAG_S + 5)).finish()
    r.check(len(r.pids) == 2, "two fartd instances answered (%s)" % r.pids)
    text = open(r.role_ini).read() if os.path.exists(r.role_ini) else ""
    r.check("role = hotspot\n" in text and "role-hotspot.ini" in text and
            "open = no\n" in text and "interface = usb0\n" in text,
            "role.ini of a closed hotspot with the uplink on USB: %r" % text)
    t = [e["type"] for e in r.ev]
    r.check("role_set" in t and "fartd_back" in t and "settings_failed" not in t,
            "the role is set and fartd is back: %s" %
            [x for x in t if x.startswith(("role", "fartd", "settings"))])
    return r


def role_restore(ui):
    """The role command does nothing (fartd stays a peer): after the time
    limit the old role.ini comes back and the command runs again."""
    old = "[station]\nrole = peer\n"
    r = Run(ui, SET_HOTSPOT + ",sleep:9", role_cmd="true", role_ini=old,
            restart_s=3).finish()
    r.check(open(r.role_ini).read() == old, "the old role.ini is back")
    t = [e["type"] for e in r.ev]
    r.check("settings_failed" in t, "the change failed: %s" %
            [x for x in t if x.startswith(("role", "fartd", "settings"))])
    runs = [e for e in r.ev if e["type"] == "fartd_restart"]
    r.check(len(runs) == 2 and all(e.get("cmd") == "true" for e in runs),
            "the role command ran twice (%d)" % len(runs))
    return r


def client_network(ui):
    """A client, SET, Network, FART-NET: "network FART-NET" at once and in
    role.ini for the next start, no restart."""
    r = Run(ui, "right,right,down,down,down,enter,down,enter,sleep:1.5",
            role_ini="[station]\nrole = client\n").finish()
    r.check(len(r.pids) == 1, "no restart (%s)" % r.pids)
    r.check(any(c == "network FART-NET" for _, c in r.lines()),
            "fartd got network FART-NET")
    text = open(r.role_ini).read()
    r.check("role = client\n" in text and "[client]\nnetwork = FART-NET\n" in text,
            "role.ini keeps the network: %r" % text)
    return r


SET_BACKEND = "right,right," + "down," * 6 + "enter,down,enter,"


def backend_m33(ui):
    """SET, Backend, linht-m33 on profile 8: radio.ini gets the backend and
    profile 6, the highest one that linht-m33 runs, and fartd is back on
    linht-m33 with it."""
    r = Run(ui, SET_BACKEND + "sleep:%.1f" % (LAG_S + 4), m33=True,
            radio_ini="[phy]\nprofile = 8\n").finish()
    text = open(r.radio_ini).read()
    r.check("backend = linht-m33\n" in text and "profile = 6\n" in text,
            "radio.ini with linht-m33 and profile 6: %r" % text)
    r.check(len(r.pids) == 2, "two fartd instances answered (%s)" % r.pids)
    names = [e.get("type") for e in r.ev]
    r.check("backend_set" in names and "fartd_back" in names, "fartd is back: %s" % names)
    return r


def backend_no_m33(ui):
    """SET, Backend on a unit without the shared region of the M33:
    linht-m33 is refused with the reason, nothing changes."""
    r = Run(ui, SET_BACKEND + "sleep:1.5").finish()
    r.check(len(r.pids) == 1, "no restart (%s)" % r.pids)
    r.check(not os.path.exists(r.radio_ini), "no radio.ini")
    r.check("backend_set" not in [e.get("type") for e in r.ev], "no backend_set event")
    return r


def fartd_ini_whole(ui):
    """SET, Address, automatic: the address line of fartd.ini changes, the
    rest of the file stays, also behind the first 16 KB (the file of the
    LinHT has more)."""
    with open(FARTD_INI) as f:
        old = f.read().replace("\naddress = auto ", "\naddress = 0x1234 ", 1)
    r = Run(ui, "right,right,down,enter,down,enter,sleep:1.5", fartd_ini=old).finish()
    with open(r.fartd_ini) as f:
        new = f.read()
    r.check("\naddress = 0x1234 " in old and "\naddress = auto" in new,
            "the address is automatic")

    def rest(text):
        return [ln for ln in text.splitlines() if not ln.startswith("address = ")]
    r.check(rest(new) == rest(old), "the other lines are the same (%d of %d bytes left)" %
            (len(new), len(old)))
    return r


def main():
    ui = sys.argv[1]
    fails = 0
    scen = (pa_unlock_race, external_restart, after_test, external_tx_on,
            refused_tx_off, role_change, role_restore, client_network, backend_m33,
            backend_no_m33, fartd_ini_whole)
    with concurrent.futures.ThreadPoolExecutor(len(scen)) as ex:
        runs = [(f.__name__, ex.submit(f, ui)) for f in scen]
        for name, fut in runs:
            r = fut.result()
            for ok, what in r.out:
                print("%s: %s: %s" % ("ok" if ok else "FAIL", name, what))
                fails += not ok
            if all(ok for ok, _ in r.out):
                shutil.rmtree(r.d, ignore_errors=True)
            else:
                print("%s: files in %s" % (name, r.d))
    print("%s: %d failure(s)" % ("FAIL" if fails else "ok", fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
