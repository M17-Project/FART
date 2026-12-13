#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
lo-cal: find the TX DC correction that cancels the LO leakage of a zero-IF
transmitter (SX1255), with a second station as the measuring receiver. No
lab equipment.

How it works. The transmitter sends s(t) + c: its bursts and a constant c,
the LO leakage referred to its modulator output. The receiver of the burst
profiles fits each burst to the samples and gets c as a complex number in
the units of the transmitter (fart_phy_rx_meta.carrier_*, "fartctl
carrier"). The channel, the distance and the gains of the receiver drop
out, because carrier and burst take the same path. The transmitter then
adds -c to its samples ("fartctl txdc I Q", [radio] tx_dc).

  one step:    dc <- dc - gain * c_measured          (--gain, default 1)
  repeat until |c| < --target, or --iterations steps.

If the first step makes the carrier stronger, the I/Q sense between the
two units is not what the script expects: it tries the conjugate, and
then falls back to a search that uses only the level of the carrier
(--search: pattern search over I and Q, step halved when no neighbour is
better). The search needs no phase at all.

Both stations must run fartd on the same channel and profile. The
receiver needs "[phy] carrier_cancel = yes". The script starts the test
traffic of the transmitter (fartctl traffic) and stops it at the end.

  lo-cal.py --tx-ctl SOCK --rx-ctl SOCK [options]       local sockets
                                                        (simulation)
  lo-cal.py --tx SSH --rx SSH --i-have-a-licence-and-a-load-or-antenna
                                                        two units over ssh

  --fartctl PATH      fartctl binary (default: fartctl; on the units
                      /usr/local/bin/fartctl)
  --levels LIST       TX power levels to calibrate, highest drive first,
                      e.g. 3,2,1,0 (default: the current level only)
  --predict           start each level from the result of the level before
                      it, scaled by the change of the analogue TX gain
                      (mixer + DAC, from "fartctl radio"): the leakage at
                      the antenna does not change with the gain, so the
                      correction grows as the gain goes down
  --frames N          frames per measurement (default 10)
  --size B --rate PPS test frames (default 120 bytes, 4 per second)
  --target LEVEL      stop below this carrier level, full scale of the
                      modulator (default 0.005: -46 dB below a GMSK burst)
  --iterations N      steps per level (default 8)
  --gain G            step gain (default 1.0)
  --search            use the level-only search from the start
  --timeout S         wait for the frames of one measurement (default 30)
  -o FILE             CSV log of all measurements

Output: one line per level, and the line for fartd.ini:

  [radio]
  tx_dc = I:Q, I:Q, ...

The units transmit: you need a licence, a free frequency and an antenna
or a load on the connector. Keep the receiver out of compression (RX
attenuators): a clipped receiver makes its own carrier.
"""
import argparse
import math
import subprocess
import sys
import time


class Station:
    """fartctl of one station: a local control socket, or over ssh."""

    def __init__(self, fartctl, ctl=None, ssh=None):
        self.fartctl, self.ctl, self.ssh = fartctl, ctl, ssh

    def cmd(self, *words):
        argv = [self.fartctl]
        if self.ctl:
            argv += ["-s", self.ctl]
        argv += ["--raw"] + [str(w) for w in words]
        if self.ssh:
            argv = ["ssh", "-o", "BatchMode=yes", self.ssh] + argv
        r = subprocess.run(argv, capture_output=True, text=True, timeout=20)
        if r.returncode != 0 or r.stdout.startswith("error"):
            raise RuntimeError("%s: %s" % (" ".join(str(w) for w in words),
                                           (r.stdout + r.stderr).strip()))
        return r.stdout

    def values(self, *words):
        out = {}
        for line in self.cmd(*words).splitlines():
            if "=" in line and " " not in line.split("=", 1)[0]:
                k, v = line.split("=", 1)
                out[k] = v
        return out

    def carrier(self, addr):
        """(frames, complex mean) of the transmitter addr, or (0, None)."""
        for line in self.cmd("carrier").splitlines():
            f = dict(t.split("=", 1) for t in line.split()[1:] if "=" in t)
            if line.startswith("carrier ") and int(f["addr"], 16) == addr:
                n = int(f["frames"])
                if n == 0:
                    return 0, None
                return n, complex(float(f["i"]), float(f["q"]))
        return 0, None


class Cal:
    def __init__(self, tx, rx, a, log):
        self.tx, self.rx, self.a, self.log = tx, rx, a, log
        self.addr = int(tx.values("status")["status.address"], 16)
        self.level = 0
        self.count = 0

    def get_dc(self):
        v = self.tx.values("txdc")
        return complex(float(v["txdc.i"]), float(v["txdc.q"]))

    def set_dc(self, dc):
        if abs(dc.real) > 1.0 or abs(dc.imag) > 1.0:
            raise RuntimeError("correction %.4f %+.4fj is out of range: "
                               "the measurement is wrong" % (dc.real, dc.imag))
        self.tx.cmd("txdc", "%.6f" % dc.real, "%.6f" % dc.imag)

    def measure(self):
        """Mean carrier of the transmitter over --frames new frames."""
        # frames that are on the air now still have the old correction
        time.sleep(1.5 / self.a.rate + 0.2)
        self.rx.cmd("carrier", "reset")
        t0 = time.time()
        while True:
            n, c = self.rx.carrier(self.addr)
            if n >= self.a.frames:
                break
            if time.time() - t0 > self.a.timeout:
                raise RuntimeError(
                    "only %d frames of 0x%04x in %d s: no link, or the "
                    "carrier is too strong for the receiver (start at a "
                    "level with more drive)" % (n, self.addr, self.a.timeout))
            time.sleep(0.25)
        self.count += 1
        dc = self.get_dc()
        if self.log:
            self.log.write("%d,%d,%d,%.6f,%.6f,%.6f,%.6f,%.6f\n" % (
                self.level, self.count, n, dc.real, dc.imag, c.real, c.imag,
                abs(c)))
            self.log.flush()
        print("  level %d  dc %+.5f %+.5fj  carrier %+.5f %+.5fj  |c| %.5f "
              "(%.1f dB)" % (self.level, dc.real, dc.imag, c.real, c.imag,
                             abs(c), 20 * math.log10(max(abs(c), 1e-9))))
        return c

    def coherent(self):
        """dc <- dc - gain c. Returns (dc, |c|), or None if the carrier does
        not go down (wrong I/Q sense: the caller searches)."""
        a = self.a
        c = self.measure()
        conj = False
        for it in range(a.iterations):
            if abs(c) < a.target:
                break
            dc = self.get_dc()
            step = c.conjugate() if conj else c
            self.set_dc(dc - a.gain * step)
            c2 = self.measure()
            if abs(c2) > 0.7 * abs(c) and abs(c) > 4 * a.target:
                # no real gain: undo the step
                self.set_dc(dc)
                if conj:
                    return None
                print("  the carrier did not go down: trying the other I/Q "
                      "sense")
                conj = True
                continue
            c = c2
        return self.get_dc(), abs(c)

    def search(self):
        """Pattern search on the carrier level only."""
        a = self.a
        dc = self.get_dc()
        best = abs(self.measure())
        step = min(max(best / 2, 4 * a.target), 0.25)
        n = 0
        while best >= a.target and step > a.target / 4 and n < 10 * a.iterations:
            moved = False
            for d in (step, -step, 1j * step, -1j * step):
                t = dc + d
                if abs(t.real) > 1.0 or abs(t.imag) > 1.0:
                    continue
                self.set_dc(t)
                v = abs(self.measure())
                n += 1
                if v < best:
                    best, dc, moved = v, dc + d, True
                    break
            if not moved:
                step /= 2
        self.set_dc(dc)
        return dc, best

    def gain_db(self):
        v = self.tx.values("radio")
        try:
            return float(v["radio.tx_mixer_db"]) + float(v["radio.tx_dac_db"])
        except KeyError:
            return None

    def run(self):
        a = self.a
        res = {}
        levels = a.levels
        if levels is None:
            levels = [int(self.tx.values("txpower")["txpower.index"])]
        prev = None  # (dc, gain_db) of the level before
        for lv in levels:
            if a.levels is not None:
                self.tx.cmd("txpower", lv)
            self.level = lv
            g = self.gain_db()
            if a.predict and prev and g is not None and prev[1] is not None:
                start = prev[0] * 10 ** ((prev[1] - g) / 20)
                if abs(start.real) <= 1.0 and abs(start.imag) <= 1.0:
                    print("level %d: start from level %d, scaled by %+.1f dB"
                          % (lv, prev[2], prev[1] - g))
                    self.set_dc(start)
            print("level %d:" % lv)
            r = None if a.search else self.coherent()
            if r is None:
                print("  level-only search")
                r = self.search()
            res[lv] = r
            prev = (r[0], g, lv)
        return res


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n\n")[0],
                                formatter_class=argparse.RawTextHelpFormatter)
    p.add_argument("--tx-ctl")
    p.add_argument("--rx-ctl")
    p.add_argument("--tx")
    p.add_argument("--rx")
    p.add_argument("--i-have-a-licence-and-a-load-or-antenna",
                   dest="licence", action="store_true")
    p.add_argument("--fartctl", default="fartctl")
    p.add_argument("--levels")
    p.add_argument("--predict", action="store_true")
    p.add_argument("--frames", type=int, default=10)
    p.add_argument("--size", type=int, default=120)
    p.add_argument("--rate", type=float, default=4.0)
    p.add_argument("--target", type=float, default=0.005)
    p.add_argument("--iterations", type=int, default=8)
    p.add_argument("--gain", type=float, default=1.0)
    p.add_argument("--search", action="store_true")
    p.add_argument("--timeout", type=float, default=30.0)
    p.add_argument("-o", "--out")
    a = p.parse_args()

    if bool(a.tx_ctl) == bool(a.tx) or bool(a.rx_ctl) == bool(a.rx):
        p.error("give --tx-ctl and --rx-ctl, or --tx and --rx")
    if (a.tx or a.rx) and not a.licence:
        p.error("real units transmit: --i-have-a-licence-and-a-load-or-"
                "antenna")
    a.levels = [int(x) for x in a.levels.split(",")] if a.levels else None

    tx = Station(a.fartctl, ctl=a.tx_ctl, ssh=a.tx)
    rx = Station(a.fartctl, ctl=a.rx_ctl, ssh=a.rx)
    if rx.values("phy").get("phy.carrier_cancel") != "1":
        sys.exit("the receiver does not measure the carrier: set "
                 "[phy] carrier_cancel = yes in its fartd.ini")
    rx_addr = int(rx.values("status")["status.address"], 16)
    log = None
    if a.out:
        log = open(a.out, "w")
        log.write("level,measurement,frames,dc_i,dc_q,carrier_i,carrier_q,"
                  "carrier_abs\n")
    cal = Cal(tx, rx, a, log)
    tx.cmd("traffic", "0x%04x,%g,%d" % (rx_addr, a.rate, a.size))
    try:
        res = cal.run()
    finally:
        try:
            tx.cmd("traffic", "off")
        except Exception as e:  # the result matters more
            print("warning: traffic off: %s" % e, file=sys.stderr)
    top = max(res)
    line = []
    ok = True
    for lv in range(top + 1):
        if lv in res:
            dc, c = res[lv]
            line.append("%.5f:%.5f" % (dc.real, dc.imag))
            print("level %d: tx_dc %+.5f %+.5f, carrier left %.5f (%.1f dB "
                  "full scale)%s" % (lv, dc.real, dc.imag, c,
                                     20 * math.log10(max(c, 1e-9)),
                                     "" if c < a.target else "  ABOVE TARGET"))
            ok = ok and c < a.target
        else:
            line.append("0:0")
    print("\n[radio]\ntx_dc = %s" % ", ".join(line))
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    try:
        main()
    except (RuntimeError, subprocess.TimeoutExpired) as e:
        sys.exit("lo-cal: %s" % e)
