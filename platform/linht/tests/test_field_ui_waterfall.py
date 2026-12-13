#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The waterfall and the channel busy question of the field UI, end to end.

The UI (fart-field-ui-rec, the UI without a display) runs a key script
against field-ui/dev/fake-fartd.py, and the test checks the commands that
fartd got and radio.ini: the waterfall tunes the receiver only with "scan",
the setting changes only after "yes" on leaving (by the path of the Freq
row of SET), "no" sends the receiver home, the recording stops on leaving,
and every way to switch the link on reads "busy" first, so that a busy
channel asks before the transmitter goes on. A receiver that sleeps (the
RX sleep of fartd) is woken with "rx listen" first, and the link waits
for the first verdict of the busy detector after the wake.

usage: test_field_ui_waterfall.py FART_FIELD_UI_REC
"""
import concurrent.futures
import os
import shutil
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_field_ui_restart import PTT, Run  # noqa: E402

WF = "left,down,down,enter,sleep:2"        # TEST, the row Waterfall
HOME, UP = "438100000", "438125000"         # the carrier of the fake fartd


def cmds(r):
    return [c for _, c in r.lines()]


def radio_ini(r):
    try:
        with open(r.radio_ini) as f:
            return f.read()
    except FileNotFoundError:
        return ""


def use_yes(ui):
    """Tuned 25 kHz up, then "yes" on leaving: the setting takes it."""
    r = Run(ui, WF + ",up,sleep:1,esc,down,enter,sleep:2").finish()
    c = cmds(r)
    r.check(sum(x.startswith("spectrum") for x in c) >= 4,
            "the spectrum was polled (%d)" % sum(x.startswith("spectrum") for x in c))
    r.check("scan " + UP in c, "UP tuned the receiver 25 kHz up")
    r.check("scan off" in c, "leaving sent the receiver home")
    f = [i for i, x in enumerate(c) if x.startswith("freq ")]
    r.check(len(f) == 1 and c[f[0]] == "freq %s 0" % UP,
            "one freq command with the new carrier (%s)" % [c[i] for i in f])
    if f and "scan off" in c:
        r.check(c.index("scan off") < f[0], "scan off before freq")
    r.check(UP in radio_ini(r), "radio.ini has the new carrier")
    return r


def use_no(ui):
    """Tuned, then "no": the receiver home, the setting unchanged."""
    r = Run(ui, WF + ",up,sleep:1,esc,enter,sleep:2").finish()
    c = cmds(r)
    r.check("scan " + UP in c and "scan off" in c, "tuned and home again")
    r.check(not any(x.startswith("freq ") for x in c), "no freq command")
    r.check(UP not in radio_ini(r), "radio.ini unchanged")
    return r


def rec_and_leave(ui):
    """The side menu of the waterfall starts a recording; ESC (not tuned)
    stops it and sends the receiver home."""
    r = Run(ui, WF + ",sidedown,5,sideup,sleep:1.5,esc,sleep:1").finish()
    c = cmds(r)
    r.check("rec start waterfall" in c, "key 5 started the recording")
    r.check("rec stop" in c and "scan off" in c and
            c.index("rec stop") > c.index("rec start waterfall"),
            "leaving stopped it and sent the receiver home")
    r.check(not any(x.startswith("scan 4") for x in c), "no tuning")
    return r


def busy_cancel(ui):
    """A busy channel: the PTT asks, cancel keeps the link off."""
    r = Run(ui, PTT + ",sleep:1,enter,sleep:1.5", fake_args=["--qrm"],
            peer="0x5a1e").finish()
    c = cmds(r)
    r.check("busy" in c, "the PTT read busy")
    r.check("tx on" not in c, "no tx on")
    t = [e["type"] for e in r.ev]
    r.check("link_busy_question" in t and "link_on" not in t,
            "the question is logged and the link stays off")
    return r


def busy_anyway(ui):
    """A busy channel: "link on anyway" switches the link on."""
    r = Run(ui, PTT + ",sleep:1,up,enter,sleep:2", fake_args=["--qrm"],
            peer="0x5a1e").finish()
    c = cmds(r)
    r.check("busy" in c and "tx on" in c and c.index("busy") < c.index("tx on"),
            "busy first, then tx on")
    t = [e["type"] for e in r.ev]
    r.check("link_on_busy" in t and "link_on" in t, "link_on_busy and link_on")
    r.check(any(e["type"] == "channel_busy" and e.get("state") == "busy"
                for e in r.ev), "the busy state is in the log")
    return r


def clear_ptt(ui):
    """A clear channel: the PTT switches the link on without a question."""
    r = Run(ui, PTT + ",sleep:1.5", peer="0x5a1e").finish()
    c = cmds(r)
    r.check("busy" in c and "tx on" in c, "busy read, then tx on")
    r.check("link_busy_question" not in [e["type"] for e in r.ev], "no question")
    return r


def ev_types(r):
    return [e["type"] for e in r.ev]


def asleep_clear(ui):
    """The receiver sleeps: the PTT wakes it, the link waits for the
    verdict (about 3 s), then goes on without a question."""
    r = Run(ui, "sleep:3," + PTT + ",sleep:5", fake_args=["--rx-sleep"],
            peer="0x5a1e").finish()
    c = cmds(r)
    r.check(any(x.startswith("rx listen") for x in c), "the PTT sent rx listen")
    if any(x.startswith("rx listen") for x in c) and "tx on" in c:
        i = [k for k, x in enumerate(c) if x.startswith("rx listen")][0]
        r.check(c[i:].count("busy") >= 8, "busy polled while listening (%d)" %
                c[i:].count("busy"))
        r.check(i < c.index("tx on"), "rx listen before tx on")
    r.check("tx on" in c, "tx on after the verdict")
    t = ev_types(r)
    r.check("link_listen" in t and "link_listen_end" in t and "link_on" in t,
            "link_listen, link_listen_end, link_on (%s)" % t[-6:])
    end = [e for e in r.ev if e["type"] == "link_listen_end"]
    if end:
        r.check(end[0].get("busy") == "clear", "verdict clear (%s)" % end[0].get("busy"))
        r.check(2.5 <= end[0].get("waited_s", 0) <= 4.5,
                "waited about 3 s (%s)" % end[0].get("waited_s"))
    r.check("link_busy_question" not in t, "no question")
    return r


def asleep_busy(ui):
    """The receiver sleeps over a busy channel: after the wake the
    question comes, and cancel keeps the link off."""
    r = Run(ui, "sleep:3," + PTT + ",sleep:5,enter,sleep:1", fake_args=["--rx-sleep", "--qrm"],
            peer="0x5a1e").finish()
    c = cmds(r)
    r.check(any(x.startswith("rx listen") for x in c), "the PTT sent rx listen")
    r.check("tx on" not in c, "no tx on")
    t = ev_types(r)
    r.check("link_listen_end" in t and "link_busy_question" in t and "link_on" not in t,
            "the question after listening, the link stays off (%s)" % t[-6:])
    return r


def listen_cancel(ui):
    """The PTT again while listening: no link."""
    r = Run(ui, "sleep:3," + PTT + ",sleep:0.3," + PTT + ",sleep:5",
            fake_args=["--rx-sleep"], peer="0x5a1e").finish()
    c = cmds(r)
    t = ev_types(r)
    r.check("link_listen_cancel" in t, "link_listen_cancel")
    r.check("tx on" not in c and "link_on" not in t, "no tx on, no link")
    return r


def main():
    ui = sys.argv[1]
    fails = 0
    scen = (use_yes, use_no, rec_and_leave, busy_cancel, busy_anyway, clear_ptt,
            asleep_clear, asleep_busy, listen_cancel)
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
