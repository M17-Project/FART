#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""fart-linht-ctl against the hardware stand-in (hwstub/): the requests of
the helper protocol (platform/README.md), the transmit range with the
occupied bandwidth, the frequency change, the PA interlock, the drive
limit of the PA levels and the observed bursts ("tx observe"). The stand-in prints "hw: ..." lines to stderr for
the PA enable line, the T/R switch and the frequency.

    test_linht_ctl.py PATH/fart-linht-ctl-stub
"""
import os
import subprocess
import sys
import tempfile
import time

FAILS = []
EXE = sys.argv[1]


def check(cond, what):
    print(("ok: " if cond else "FAIL: ") + what, flush=True)
    if not cond:
        FAILS.append(what)


class Helper:
    def __init__(self, *args):
        self.p = subprocess.Popen(
            [EXE, "--charger-quiet", "off"] + list(args), stdin=subprocess.PIPE,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, bufsize=1)
        self.first = self.p.stdout.readline().strip()

    def q(self, req):
        self.p.stdin.write(req + "\n")
        self.p.stdin.flush()
        return self.p.stdout.readline().strip()

    def close(self):
        self.p.stdin.close()
        self.p.wait(5)
        return self.p.returncode, self.p.stderr.read()


def run_rc(*args):
    p = subprocess.run([EXE, "--charger-quiet", "off"] + list(args), input="",
                       capture_output=True, text=True, timeout=10)
    return p.returncode, p.stderr


BAND = ["--tx-allow", "--tx-min-hz", "430000000", "--tx-max-hz", "440000000"]

# The start: the carrier with half the bandwidth inside the range.
rc, err = run_rc("--freq", "430005000", "--tx-bw-hz", "21484", *BAND)
check(rc == 2 and "tx-bw-hz" in err, "start refused: 430.005 MHz with 21.5 kHz")
rc, _ = run_rc("--freq", "430011000", "--tx-bw-hz", "21484", *BAND)
check(rc == 0, "start: 430.011 MHz with 21.5 kHz")
rc, _ = run_rc("--freq", "439950000", "--tx-bw-hz", "110290", *BAND)
check(rc == 2, "start refused: 439.950 MHz with 110 kHz")
rc, _ = run_rc("--freq", "438100000", "--pa-allow", "--pa-max-drive", "-17.5", *BAND)
check(rc == 2, "--pa-max-drive above -18.5 refused")

h = Helper("--freq", "438100000", "--tx-bw-hz", "21484", *BAND)
check(h.first == "ready", "ready")
check(h.q("freq 435000000") == "ok hz=435000000", "freq 435.000 MHz")
check(h.q("freq 439995000").startswith("err outside"), "freq refused at the band edge")
check(h.q("freq 4x").startswith("err bad"), "bad freq refused")
check(h.q("level 0 -7.5 -9") == "ok pa=0 mix=-7.5 dac=-9", "level without the PA")
check(h.q("level 1 -11.5 -9") == "err PA not allowed", "PA level refused without --pa-allow")
check(h.q("tx") == "ok", "tx")
check(h.q("freq 436000000") == "err in transmit state", "no freq change while keyed")
check(h.q("rx") == "ok", "rx")
rc, err = h.close()
check("hw: tx_freq 435000000" in err and "hw: rx_freq 435000000" in err,
      "the SX1255 got the new frequency")
check("hw: pa on" not in err, "the PA line never went high")

# PA allowed: the drive limit, default -20.5 dB.
h = Helper("--freq", "438100000", "--pa-allow", *BAND)
check(h.q("level 1 -11.5 -9") == "ok pa=1 mix=-11.5 dac=-9", "PA level at -20.5 dB")
check(h.q("level 1 -13.5 -6") == "err PA drive above the limit", "-19.5 dB refused")
check(h.q("tx") == "ok", "tx with the PA level")
check(h.q("rx") == "ok", "rx")
rc, err = h.close()
lines = [x for x in err.splitlines() if x.startswith("hw: pa")]
check(lines == ["hw: pa on", "hw: pa off"], "PA on only while keyed (%s)" % lines)

h = Helper("--freq", "438100000", "--pa-allow", "--pa-max-drive", "-18.5", *BAND)
check(h.q("level 1 -13.5 -6") == "ok pa=1 mix=-13.5 dac=-6", "-19.5 dB with the limit raised")
check(h.q("level 1 -9.5 -9") == "ok pa=1 mix=-9.5 dac=-9", "-18.5 dB with the limit raised")
check(h.q("level 1 -7.5 -9") == "err PA drive above the limit", "-16.5 dB refused")
h.close()

# Receive only: any frequency of the chip, no transmit range.
h = Helper("--freq", "438100000")
check(h.q("freq 445000000") == "ok hz=445000000", "receive only: freq outside the band")
check(h.q("tx") == "err transmit not allowed", "receive only: tx refused")
h.close()

# The radio in use or idle ("active 0|1", from fartd): the charger state
# in the answer, in any state of the helper.
h = Helper("--freq", "438100000", *BAND)
check(h.q("charger") == "ok charger=off mode=off", "charger off")
check(h.q("active 1") == "ok charger=off mode=off", "active 1 with the charger off")
check(h.q("tx") == "ok", "tx")
check(h.q("active 0") == "ok charger=off mode=off", "active 0 in transmit state")
check(h.q("rx") == "ok", "rx")
check(h.q("active 2").startswith("err unknown"), "active 2 refused")
check(h.q("active 1 later").startswith("err unknown"), "unknown reason refused")
check(h.q("link 1") == "ok link=1", "link 1")
check(h.q("status").endswith(" link=1"), "status has the link")
check(h.q("link 0") == "ok link=0", "link 0")
check(h.q("link 2").startswith("err unknown"), "link 2 refused")
h.close()

# auto without a system bus: no daemon, the radio runs on; the state is
# kept for the lease of a later daemon.
env = dict(os.environ, DBUS_SYSTEM_BUS_ADDRESS="unix:path=/nonexistent/fart-test")
p = subprocess.Popen([EXE, "--charger-quiet", "auto", "--freq", "438100000"] + BAND,
                     stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                     stderr=subprocess.PIPE, text=True, bufsize=1, env=env)
h = Helper.__new__(Helper)
h.p = p
h.first = p.stdout.readline().strip()
check(h.first == "ready", "ready with the charger auto")
r = h.q("charger")
check(r.startswith("ok charger=") and r.endswith("mode=auto active=0 charge=0"),
      "idle at the start (%s)" % r)
r = h.q("active 1")
check(r.endswith("mode=auto active=1 charge=0"), "active 1 (%s)" % r)
r = h.q("active 0 tx")
check(r.endswith("mode=auto active=0 charge=0"), "active 0 tx (%s)" % r)
rc, err = h.close()
check(rc == 0, "exit with the charger auto")
check("radio active" in err and "radio idle" in err, "active and idle logged")

# Charger: charge of the link mode (link.conf charge = yes) wins for the
# transmitter switch; a test session (always) stays quiet. The file is
# read again at each request.
conf = tempfile.NamedTemporaryFile("w", suffix=".conf", delete=False)
conf.write("# link mode\nui_link = yes\ncharge = yes   # SET: Charger\n")
conf.close()
p = subprocess.Popen([EXE, "--charger-quiet", "auto", "--link-conf", conf.name,
                      "--freq", "438100000"] + BAND,
                     stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                     stderr=subprocess.PIPE, text=True, bufsize=1, env=env)
h = Helper.__new__(Helper)
h.p = p
h.first = p.stdout.readline().strip()
r = h.q("active 1 tx")
check(r.endswith("active=1 charge=1"), "link with charge = yes: no lease (%s)" % r)
r = h.q("active 1 always")
check(r.endswith("active=1 charge=0"), "test session: quiet all the same (%s)" % r)
with open(conf.name, "w") as f:
    f.write("charge = no\n")
r = h.q("active 1 tx")
check(r.endswith("active=1 charge=0"), "link with charge = no: lease (%s)" % r)
rc, err = h.close()
os.unlink(conf.name)
check("charge = yes: charging allowed" in err, "the charge choice logged")


# Observe state: "tx observe" is a transmit state whose receiver hears
# the burst, through the loop-back of the SX1255 with the PA off and
# through the T/R switch with the PA on, and "rx" puts the receiver back
# and answers with the PA state and the failed step.
STEP = 32000000 / 1048576.0


def step_freq(f, steps):
    reg = (f * 1048576 + 16000000) // 32000000
    return int(round((reg + steps) * STEP))


def hw_after_start(err):
    """The hw: lines after the set-up of the start ("ready")."""
    tail = err.split("fart-linht-ctl: charger quiet off", 1)[-1]
    return [x for x in tail.splitlines() if x.startswith("hw: ")]


def pga_of(v):
    return ((int(v, 16) >> 1) & 15) * 2


h = Helper("--freq", "438100000")
check(h.q("tx observe 1024") == "err transmit not allowed",
      "observe refused without --tx-allow")
h.close()

h = Helper("--freq", "438100000", "--att1", "0", "--att2", "0", *BAND)
check(h.q("observe") == "ok", "the helper takes tx observe")
for bad in ("tx observe 9000", "tx observe x", "tx observe boot",
            "tx observe 12 3", "tx observe heat"):
    check(h.q(bad) == "err bad observe request", "bad request: %s" % bad)
check(h.q("level 0 -27.5 -9") == "ok pa=0 mix=-27.5 dac=-9", "50 mW drive")
check(h.q("tx observe 1024") == "ok", "observed tx")
check(h.q("tx observe 1024") == "err in transmit state", "no observation in transmit state")
check(h.q("rx") == "ok pa=0 err=-", "rx after the observed tx")
check(h.q("tx") == "ok" and h.q("rx") == "ok", "the next tx is a plain one")
check(h.q("tx observe boot 0") == "ok" and h.q("rx") == "ok pa=0 err=-",
      "bootstrap burst with the same LO")
rc, err = h.close()
away = step_freq(438100000, 1024)
seq = hw_after_start(err)
gains = [x[10:] for x in seq if x.startswith("hw: rxfe1")]
got = [x for x in seq if not x.startswith("hw: rxfe1")]
# RX state 0x07: reference, receiver, TX synthesizer; observed TX state
# 0x0f: the receiver stays on with the driver; plain TX state 0x0d
want = ["hw: tr tx", "hw: loopback on", "hw: mode 0x0f",
        "hw: rx_freq %d" % away, "hw: att1 31.5", "hw: att2 31.5",
        "hw: mode 0x07", "hw: tr rx", "hw: loopback off",
        "hw: rx_freq 438100000", "hw: att1 0.0", "hw: att2 0.0",
        "hw: tr tx", "hw: mode 0x0d", "hw: mode 0x07", "hw: tr rx",
        "hw: tr tx", "hw: loopback on", "hw: mode 0x0f", "hw: att1 31.5", "hw: att2 31.5",
        "hw: mode 0x07", "hw: tr rx", "hw: loopback off", "hw: att1 0.0", "hw: att2 0.0"]
check(got == want, "the order of an observed tx and rx, a plain one, a bootstrap (%s)" % got)
check("hw: pa on" not in err, "no PA without a PA level")
# RX gain register: LNA 0 dB (0xd8), then PGA 30 dB at the 50 mW drive
# (0xde), and the gains of the start (LNA 24, PGA 24 dB: 0x98) again
check(gains == ["0xd8", "0xde", "0x98"] * 2, "RX gains set and restored (%s)" % gains)

# The PA levels: through the T/R switch with the PA on, the loop-back
# with the PA held off ("boot"), and the PGA from the drive.
h = Helper("--freq", "438100000", "--pa-allow", "--pa-max-drive", "-18.5", "--att1", "0",
           "--att2", "0", *BAND)
check(h.q("level 1 -27.5 -9") == "ok pa=1 mix=-27.5 dac=-9", "50 mW level")
check(h.q("tx observe boot 1024") == "ok" and h.q("rx") == "ok pa=0 err=-",
      "bootstrap burst at 50 mW: the PA stayed off")
check(h.q("tx observe 1024") == "ok" and h.q("rx") == "ok pa=1 err=-",
      "observed burst at 50 mW: the PA was on")
# The levels of platform/linht/configs/fartd.ini; 1 W (drive -23.5 dB)
# takes PGA 16 (2 dB steps, rounded down).
levels = (("100 mW", -23.5, -9, 26), ("500 mW", -17.5, -9, 20), ("1 W", -17.5, -6, 16),
          ("2 W", -11.5, -9, 14), ("3 W", -9.5, -9, 12))
for name, mix, dac, pga in levels:
    check(h.q("level 1 %.1f %d" % (mix, dac)) == "ok pa=1 mix=%.1f dac=%d" % (mix, dac), name)
    check(h.q("tx observe 1024") == "ok" and h.q("rx") == "ok pa=1 err=-",
          "observed burst at %s" % name)
rc, err = h.close()
seq = hw_after_start(err)
pgas = [pga_of(x[10:]) for x in seq if x.startswith("hw: rxfe1")][1::3]
check(pgas == [30, 30] + [x[3] for x in levels], "the PGA rule (%s)" % pgas)
pa = [x for x in seq if x.startswith("hw: pa ")]
check(pa == ["hw: pa on", "hw: pa off"] * 6, "the PA on for its bursts only (%s)" % pa)
loop = [x for x in seq if x.startswith("hw: loopback")]
check(loop == ["hw: loopback on", "hw: loopback off"], "the loop-back only with the PA off "
      "(%s)" % loop)
tx = [i for i, x in enumerate(seq) if x == "hw: tr tx"]
second = seq[tx[1]:seq.index("hw: mode 0x07", tx[1]) + 1]
check(second == ["hw: tr tx", "hw: mode 0x0f", "hw: pa on", "hw: rxfe1 0xd8",
                 "hw: rxfe1 0xde", "hw: rx_freq %d" % away, "hw: att1 31.5",
                 "hw: att2 31.5", "hw: pa off", "hw: mode 0x07"],
      "the T/R switch path: no loop-back, attenuators at 31.5 dB (%s)" % second)

# The longest transmit state also ends an observation.
h = Helper("--freq", "438100000", "--att1", "0", "--att2", "0", "--max-tx-ms", "30", *BAND)
check(h.q("tx observe 1024") == "ok", "observed tx, not ended")
time.sleep(0.3)
check(h.q("rx") == "ok pa=0 err=maxtx", "forced receive state ends the observation")
check(h.q("tx") == "ok" and h.q("rx") == "ok", "then a plain burst")
rc, err = h.close()
check("hw: loopback on" in err and "hw: rx_freq 438100000" in err.split("receive state forced")[0],
      "loop-back bit and RX LO restored before the message")

# "tx observe temp": the sensor is read during the burst, with the LNA at
# its lowest gain, and "rx" clears it before the driver goes off.
h = Helper("--freq", "438100000", "--pa-allow", *BAND)
check(h.q("tx observe temp") == "ok" and h.q("rx") == "ok pa=0 err=-", "burst with the reading")
check(h.q("tx") == "ok" and h.q("rx") == "ok", "the next burst is plain")
rc, err = h.close()
seq = [x for x in err.splitlines() if x.startswith("hw: mode") or x.startswith("hw: rxfe")
       or x.startswith("hw: tr") or x.startswith("hw: loop")]
seq = seq[seq.index("hw: tr tx"):]
want = ["hw: tr tx", "hw: mode 0x0f", "hw: rxfe1 0xd8", "hw: rxfe3 0x01",
        "hw: rxfe3 0x00", "hw: mode 0x07", "hw: tr rx", "hw: rxfe1 0x98",
        "hw: tr tx", "hw: mode 0x0d", "hw: mode 0x07", "hw: tr rx"]
check(seq == want, "tx observe temp sequence (%s)" % seq)

# A repeated "tx" does not restart the limit of --max-tx-ms.
h = Helper("--att1", "0", "--att2", "0", "--freq", "438100000", "--max-tx-ms", "400", *BAND)
check(h.q("tx") == "ok", "tx")
time.sleep(0.25)
check(h.q("tx") == "ok", "tx again in transmit state")
time.sleep(0.3)
rc, err = h.close()
check("receive state forced" in err, "the limit counts from the first tx (%s)" % err[-200:])

print("%d failures" % len(FAILS))
sys.exit(1 if FAILS else 0)
