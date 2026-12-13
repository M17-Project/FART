#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""fart-rpi-ctl against the hardware stand-in of the LinHT tests
(platform/linht/tests/hwstub/): the observed bursts ("tx observe"), which
the HAT takes through the RF loop-back of the SX1255. The stand-in prints
"hw: ..." lines to stderr for the mode, the loop-back bit, the RX gains
and the frequency.

    test_rpi_ctl.py PATH/fart-rpi-ctl-stub
"""
import subprocess
import sys
import time

FAILS = []
EXE = sys.argv[1]
BAND = ["--tx-allow", "--tx-min-hz", "430000000", "--tx-max-hz", "440000000"]
STEP = 32000000 / 1048576.0


def check(cond, what):
    print(("ok: " if cond else "FAIL: ") + what, flush=True)
    if not cond:
        FAILS.append(what)


class Helper:
    def __init__(self, *args):
        self.p = subprocess.Popen(
            [EXE] + list(args), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE, text=True, bufsize=1)
        self.first = self.p.stdout.readline().strip()

    def q(self, req):
        self.p.stdin.write(req + "\n")
        self.p.stdin.flush()
        return self.p.stdout.readline().strip()

    def close(self):
        self.p.stdin.close()
        self.p.wait(5)
        return self.p.returncode, self.p.stderr.read()


def step_freq(f, steps):
    reg = (f * 1048576 + 16000000) // 32000000
    return int(round((reg + steps) * STEP))


def hw_after_ready(err):
    """The hw: lines after the set-up of the start (the first mode 0x07)."""
    lines = [x for x in err.splitlines() if x.startswith("hw: ")]
    return lines[lines.index("hw: mode 0x07") + 1:]


h = Helper("--freq", "438100000")
check(h.first == "ready", "ready")
check(h.q("tx observe 1024") == "err transmit not allowed", "observe refused without --tx-allow")
h.close()

h = Helper("--freq", "438100000", "--lna", "24", "--pga", "24", *BAND)
check(h.q("observe") == "ok", "the helper takes tx observe")
for bad in ("tx observe 9000", "tx observe x", "tx observe boot", "tx observe heat"):
    check(h.q(bad) == "err bad observe request", "bad request: %s" % bad)
check(h.q("level 0 -27.5 -9") == "ok pa=0 mix=-27.5 dac=-9", "drive -36.5 dB")
check(h.q("tx observe 1024") == "ok", "observed tx")
check(h.q("tx observe 1024") == "err in transmit state", "no observation in transmit state")
check(h.q("rx") == "ok pa=0 err=-", "rx after the observed tx")
check(h.q("tx") == "ok" and h.q("rx") == "ok", "the next tx is a plain one")
check(h.q("tx observe boot 0") == "ok" and h.q("rx") == "ok pa=0 err=-",
      "bootstrap burst with the same LO")
check(h.q("tx observe temp") == "ok" and h.q("rx") == "ok pa=0 err=-", "die temperature")
rc, err = h.close()
away = step_freq(438100000, 1024)
seq = hw_after_ready(err)
# the loop-back before the mode write, LNA 0 dB (0xd8) and PGA 30 dB
# (0xde) after the answer, back to LNA 24 and PGA 24 dB (0x98) after it;
# the sensor (rxfe3) off before the mode write of the receive state
want = ["hw: loopback on", "hw: mode 0x0f", "hw: rxfe1 0xd8", "hw: rxfe1 0xde",
        "hw: rx_freq %d" % away,
        "hw: mode 0x07", "hw: loopback off", "hw: rxfe1 0x98", "hw: rx_freq 438100000",
        "hw: mode 0x0d", "hw: mode 0x07",
        "hw: loopback on", "hw: mode 0x0f", "hw: rxfe1 0xd8", "hw: rxfe1 0xde",
        "hw: mode 0x07", "hw: loopback off", "hw: rxfe1 0x98",
        "hw: mode 0x0f", "hw: rxfe1 0xd8", "hw: rxfe3 0x01",
        "hw: rxfe3 0x00", "hw: mode 0x07", "hw: rxfe1 0x98"]
check(seq == want, "the order of the observed bursts (%s)" % seq)

# The longest transmit state also ends an observation.
h = Helper("--freq", "438100000", "--max-tx-ms", "30", *BAND)
check(h.q("tx observe 1024") == "ok", "observed tx, not ended")
time.sleep(0.3)
check(h.q("rx") == "ok pa=0 err=maxtx", "forced receive state ends the observation")
check(h.q("tx") == "ok" and h.q("rx") == "ok", "then a plain burst")
h.close()

# A repeated "tx" does not restart the limit of --max-tx-ms.
h = Helper("--freq", "438100000", "--max-tx-ms", "400", *BAND)
check(h.q("tx") == "ok", "tx")
time.sleep(0.25)
check(h.q("tx") == "ok", "tx again in transmit state")
time.sleep(0.3)
rc, err = h.close()
check("receive state forced" in err, "the limit counts from the first tx (%s)" % err[-200:])

print("%d failures" % len(FAILS))
sys.exit(1 if FAILS else 0)
