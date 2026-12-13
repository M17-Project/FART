#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
mock-fartd: a stand-in for the control socket of fartd, for work on the
web UI without a radio. It answers the commands that fart-web sends with
made-up values in the format of "fartctl --raw" and keeps the settings
that the page changes (tx, txpower, rxgain, atten, keys) in memory. No
radio, no network interface and no file is touched.

    python3 tools/web/mock-fartd.py /tmp/mock.ctl --board rpi --role peer
    python3 tools/web/fart-web.py --listen 127.0.0.1:8017 --ctl /tmp/mock.ctl \\
        --etc DIR --static tools/web/static

--board linht gives a PA level table with the PA lock and the two
attenuators, --busy makes the channel busy and --empty gives a station
that hears nobody.
"""
import argparse
import math
import os
import random
import socket
import threading
import time

LEVELS = {
    "rpi": [("-20dBm*", 0, -20, 1, 0, 1, -17.5), ("-10dBm*", 0, -10, 1, 0, 1, -7.5),
            ("-4dBm*", 0, -4, 1, 0, 1, -7.5), ("-1dBm*", 0, -1, 1, 0, 1, -7.5)],
    "linht": [("1mW", 0, 0, 1, 1, 0, -20), ("10mW", 0, 10, 1, 1, 0, -10),
              ("100mW", 1, 20, 0, 1, 0, -22), ("500mW", 1, 27, 0, 1, 0, -16),
              ("1W", 1, 30, 0, 0, 0, -12)],
}

NEIGHBOURS = [
    dict(addr="0x1a2b", callsign="N1CALL", ipv4="10.73.26.43/16", last_heard_s=1.4, rssi_dbfs=-38.5,
         snr_db=24.1, profile=1, cfo_hz=-112, rx_frames=812, tx_retry=3, tx_profile=1,
         rx_profile=1, auth="verified", fp="7K3M-Q9TX-B2HD-0VNC", key_state="verified",
         role="peer", ber_rx="1.20e-05"),
    dict(addr="0x3c4d", callsign="N2CALL", ipv4="10.73.60.77/16", last_heard_s=7.9, rssi_dbfs=-71.0,
         snr_db=6.3, profile=1, cfo_hz=240, rx_frames=95, tx_retry=17, tx_profile=1, rx_profile=1,
         auth="unknown-key", fp="WDED-DWGW-PJ5P-BP3W", key_state="heard", role="peer",
         ber_rx="3.10e-03"),
    dict(addr="0x5e6f", callsign="N3CALL", ipv4="10.73.94.111/16", last_heard_s=31.0,
         rssi_dbfs=-84.5, snr_db=1.2, profile=1, cfo_hz=-35, rx_frames=12, tx_retry=0,
         tx_profile=0, rx_profile=1, auth="unsigned", fp="-", key_state="-", role="peer",
         ber_rx="nan"),
]


class Mock:
    def __init__(self, a):
        self.a = a
        self.t0 = time.monotonic()
        self.tx = 0
        self.level = 1
        self.lna, self.pga = -1, -1
        self.att = [0.0, 0.0] if a.board == "linht" else [-1.0, -1.0]
        self.keys = [
            dict(callsign="N1CALL", fp="7K3M-Q9TX-B2HD-0VNC", state="verified", hotspot=0,
                 since=1796000000, present=1, id="9f1e22aa01bc77de"),
            dict(callsign="N2CALL", fp="WDED-DWGW-PJ5P-BP3W", state="heard", hotspot=0,
                 since=1796818869, present=1, id="1b48a2ffd7f3239f"),
            dict(callsign="N1WXYZ", fp="M8RT-QQ2C-9KAA-ZP31", state="denied", hotspot=0,
                 since=1795000000, present=0, id="44aa21007e0f1c33"),
        ]
        self.seq = 0
        self.rows = []
        self.lock = threading.Lock()
        threading.Thread(target=self.spectrum_loop, daemon=True).start()

    def up(self):
        return time.monotonic() - self.t0

    # -- answers ----------------------------------------------------------

    def status(self):
        a = self.a
        busy = "busy" if a.busy else ("unknown" if self.up() < 3 else "clear")
        inh = "none" if self.tx else "operator"
        lv = LEVELS[a.board][self.level]
        nb = 0 if a.empty else len(NEIGHBOURS)
        up = {"peer": "-", "hotspot": "up", "client": "waiting"}[a.role]
        return {
            "name": a.board, "callsign": "N0CALL-4", "address": "0x0204",
            "address_mode": "auto", "address_state": "ok", "network_id": "0x4d17",
            "time_s": "%.1f" % self.up(), "pid": os.getpid(), "sample_rate": 62500,
            "radio_rate": 125000, "block_len": 64, "phy_profile": 1,
            "phy_name": "gmsk-25k-r34", "tx_enable": self.tx, "tx_inhibit_reason": inh,
            "tx_leaving": 0, "radio_active": self.tx, "radio_link": 1 if nb else 0,
            "cpu_temp_c": "%.1f" % (61 + 3 * math.sin(self.up() / 20)), "tx_active": 0,
            "queue_len": 0, "neighbours": nb, "tun": "radio0", "role": a.role, "uplink": up,
            "ipv4": "10.73.2.4/16" if a.role != "client" else "10.73.0.23/24", "mtu": 1500,
            "backend": "alsa" if a.board == "rpi" else "linht-hwd", "backend_state": "-",
            "rf_center_hz": 438100000, "freq_corr_hz": -150, "lo_hz": 438100000,
            "occupied_bw_hz": 21484, "hello_interval_ms": 10000, "txpower": lv[0],
            "txpower_pa": lv[1], "txpower_dbm": lv[2], "txdc_state": "track",
            "busy_state": busy, "busy_cause": "share+carrier" if a.busy else "-",
            "busy_share_pct": 46 if a.busy else 2, "busy_carrier_db": 21.5 if a.busy else 0.8,
            "scan": 0, "rx_state": "awake", "rx_state_s": "%.1f" % self.up(),
        }

    def answer(self, cmd):
        w = cmd.split()
        if not w:
            return "error: empty command\n"
        c, args = w[0], w[1:]
        a = self.a
        if c == "status":
            return self.sec("status", self.status())
        if c == "tx":
            if args:
                self.tx = 1 if args[0] == "on" else 0
                return "ok\n"
            return self.sec("tx", dict(active=0, enable=self.tx, since_start_ms=-1,
                                       since_end_ms=-1))
        if c == "rx":
            return self.sec("rx", {"sleep": 0, "state": "awake", "state_s": "%.1f" % self.up(),
                                   "hold": "tx", "listen_s": 0.0})
        if c == "busy":
            return self.sec("busy", {
                "state": self.status()["busy_state"], "cause": "share+carrier" if a.busy else "-",
                "share_pct": 46.0 if a.busy else 2.1, "fart_pct": 12.0, "window_s": 10,
                "peak_dbfs": -41.0 if a.busy else -62.0, "floor_dbfs": -96.5,
                "carrier_db": 21.5 if a.busy else 0.8, "carrier_hz": 3200, "carrier": 1 if a.busy else 0,
                "since_s": 120, "changes": 4})
        if c == "txpower":
            if args:
                i = int(args[0]) if args[0] != "next" else (self.level + 1) % len(LEVELS[a.board])
                if not LEVELS[a.board][i][3]:
                    return "error: level %d is not allowed: PA lock\n" % i
                self.level = i
            lv = LEVELS[a.board][self.level]
            out = self.sec("txpower", dict(index=self.level, name=lv[0], pa=lv[1],
                                           count=len(LEVELS[a.board]), dbm=lv[2],
                                           pa_allow=0, pa_max_drive_db=-12, start="stored",
                                           txdc_ok=1))
            for i, l in enumerate(LEVELS[a.board]):
                out += ("level index=%d name=%s pa=%d dbm=%d allowed=%d calibrated=%d "
                        "estimated=%d drive_db=%.1f\n" %
                        (i, l[0], l[1], l[2], l[3], l[4], l[5], l[6]))
            return out
        if c == "uplink":
            if a.role == "hotspot":
                return self.sec("uplink", dict(state="up", state_s=312, interface="eth0",
                                               inner="radio0", ipv4="routed", ipv6="off",
                                               cmd_runs=0, cmd_fails=0, cmd_status="-"))
            if a.role == "client":
                return self.sec("uplink", dict(state="waiting", state_s=12, interface="radio0",
                                               inner="eth0", ipv4="nat", ipv6="off",
                                               cmd_runs=0, cmd_fails=0, cmd_status="-"))
            return "ok\nuplink.state=off\n"
        if c == "safety":
            return self.sec("safety", dict(tx_enable=self.tx, idle_inhibit=0, temp_inhibit=0,
                                           cpu_temp_c=61.0, max_cpu_temp_c=80, wd_trips=0))
        if c == "auth":
            return self.sec("auth", dict(mode="verify-if-known", sign=1, key_id="69e62debb9268d4f",
                                         known_keys=len(self.keys), fp="CCDC-8HJG-YXQD-T3RM",
                                         keys_verified=1, keys_heard=1, keys_denied=1))
        if c == "neighbours":
            out = "ok\n"
            for n in ([] if a.empty else NEIGHBOURS):
                n = dict(n)
                n["last_heard_s"] = "%.1f" % ((n["last_heard_s"] + self.up()) % 40)
                out += "neighbour " + " ".join("%s=%s" % kv for kv in n.items()) + "\n"
            return out
        if c in ("keys", "trust", "replace", "deny", "forget"):
            if c != "keys" and args:
                # replace CALLSIGN FINGERPRINT
                if c == "replace":
                    args = args[1:]
                who = args[0] if args else ""
                for k in self.keys:
                    if who in (k["callsign"], k["fp"], k["id"]):
                        if c == "forget":
                            self.keys.remove(k)
                        elif c == "replace":
                            # the old trusted key of the callsign is denied,
                            # and the new one takes its hotspot mark
                            k["hotspot"] = 0
                            for o in self.keys:
                                if (o is not k and o["callsign"] == k["callsign"]
                                        and o["state"] == "verified"):
                                    o["state"] = "denied"
                                    k["hotspot"] |= o.get("hotspot", 0)
                            k["state"] = "verified"
                        else:
                            k["state"] = "verified" if c == "trust" else "denied"
                            if c == "trust" and len(args) > 1:
                                k["hotspot"] = 1
                        break
                else:
                    if c == "trust" and who == "Z7Q2-PP4M-1KDE-88XW":
                        self.keys.append(dict(callsign="N4CALL", fp=who, state="verified",
                                              hotspot=0, since=int(time.time()), present=1,
                                              id="aa00bb11cc22dd33"))
                    else:
                        return "error: no key %s\n" % who
            out = "ok\n"
            for k in self.keys:
                out += "key " + " ".join("%s=%s" % kv for kv in k.items()) + "\n"
            if not a.empty and not any(k["callsign"] == "N4CALL" for k in self.keys):
                out += ("stranger addr=0x7a7a callsign=N4CALL why=unknown-key "
                        "fp=Z7Q2-PP4M-1KDE-88XW id=aa00bb11cc22dd33 passes=0 key_changed=0 "
                        "hotspot=0 joined=1 asked_key_age_s=4.0 age_s=2.5 rssi_dbfs=-66.0 "
                        "snr_db=9.5 frames=7\n")
            return out
        if c == "radio":
            return self.sec("radio", dict(backend=self.status()["backend"], active="tx",
                                          center_hz=438100000, freq_corr_hz=-150,
                                          att1_db=self.att[0], att2_db=self.att[1],
                                          rx_lna_db=self.lna, rx_pga_db=self.pga,
                                          pa_allow=0))
        if c == "rxgain":
            self.lna, self.pga = int(args[0]), int(args[1])
            return "ok\n"
        if c == "atten":
            if a.board != "linht":
                return "error: the RF path helper has no attenuators\n"
            self.att = [float(args[0]), float(args[1])]
            return "ok\n"
        if c == "rec":
            return self.sec("rec", dict(active=0, path="-", seconds=0.0, bytes=0,
                                        dir="/var/lib/fart/iq", budget_mb=500, used_mb=37.5,
                                        left_s=8400, files=4))
        if c == "assoc":
            if a.role == "hotspot":
                return (self.sec("assoc", dict(role="hotspot", network_name="N0CALL-NET", closed=1,
                                               open=0, uplink=1, clients=2, slots_used=2)) +
                        "client addr=0x1a2b callsign=N1CALL auth=verified key=9f1e22aa01bc77de "
                        "active=1 present=1 lease_left_s=480 ipv4=10.73.0.12/24 ipv6=-\n"
                        "client addr=0x3c4d callsign=N2CALL auth=unknown-key key=- active=1 "
                        "present=0 lease_left_s=95 ipv4=10.73.0.13/24 ipv6=-\n")
            nets = ("network addr=0x0101 callsign=N0HOST name=N0HOST-NET closed=1 uplink=1 "
                    "offer=ipv4,ipv6 auth=verified key_state=verified key_hotspot=1 "
                    "fp=AB12-CD34-EF56-GH78 rssi_dbfs=-58.0 snr_db=14.2 age_s=3.1 selected=%d "
                    "reject=none\n"
                    "network addr=0x0909 callsign=N1HOST name=N1HOST-NET closed=0 uplink=0 "
                    "offer=ipv4 auth=unknown-key key_state=heard key_hotspot=0 "
                    "fp=QQ11-WW22-EE33-RR44 rssi_dbfs=-82.0 snr_db=3.0 age_s=18.0 selected=0 "
                    "reject=none\n") % (1 if a.role == "client" else 0)
            if a.role == "client":
                return (self.sec("assoc", dict(role="client", state="associated", hotspot="0x0101",
                                               hotspot_callsign="N0HOST", hotspot_auth="verified",
                                               network_name="N0HOST-NET", network_want="any",
                                               closed=1, uplink=1, lease_s=600, lease_left_s=410,
                                               ipv4="10.73.0.23/24", gateway="10.73.0.1",
                                               reject_reason="none")) + nets)
            return "ok\nassoc.role=peer\n" + ("" if a.empty else nets)
        if c == "profiles":
            out = "ok\n"
            names = ["gmsk-25k-r34", "qpsk-25k-r34", "qam16-25k-r12", "qam16-25k-r34",
                     "qam64-25k-r34", "qam256-25k-r34", "qpsk-110k-r12", "qpsk-110k-r34",
                     "qam16-110k-r12", "qam16-110k-r34", "qam64-110k-r34", "qam64-110k-r56",
                     "qam256-110k-r34"]
            for i, n in enumerate(names, 1):
                sr = 62500 if i <= 6 else 250000
                bw = 21484 if i == 1 else 22330 if i <= 6 else 110290
                out += "profile id=%d name=%s sample_rate=%d occupied_bw_hz=%d\n" % (i, n, sr, bw)
            return out
        if c == "spectrum":
            since = int(args[0]) if args else 0
            with self.lock:
                rows = [r for r in self.rows if r[0] > since][-8:]
                out = self.sec("spectrum", dict(seq=self.seq, center_hz=438100000,
                                                bin_hz=244.1406, bins=256, row_ms=250, scan=0,
                                                epoch=1))
            for seq, mx, av, clip in rows:
                out += ("specrow seq=%d n=15 clip=%d epoch=1 center_hz=438100000 max=%s avg=%s\n"
                        % (seq, clip, mx, av))
            return out
        if c == "test":
            return self.sec("test", dict(traffic="off", dst="-", rate_pps=0, size=0, tx=0, rx=0,
                                         rx_lost=0, latency_avg_ms=0.0, rtt_avg_ms=0.0))
        if c in ("mac", "phy", "all", "net", "timing", "wake", "networks", "monitor", "route"):
            return self.sec(c, dict(note="mock-fartd has no %s counters" % c))
        return "error: unknown command '%s', try help\n" % c

    @staticmethod
    def sec(name, d):
        return "ok\n" + "".join("%s.%s=%s\n" % (name, k, v) for k, v in d.items())

    # -- spectrum ---------------------------------------------------------

    def spectrum_loop(self):
        rnd = random.Random(1)
        while True:
            t = self.up()
            mx, av = [], []
            burst = (int(t * 4) % 13) in (0, 1, 2)
            clip = 0
            for i in range(256):
                f = (i - 128) * 244.14
                p = -97 + rnd.gauss(0, 1.6)
                if burst and abs(f + 1000) < 5600:
                    p = max(p, -55 + rnd.gauss(0, 2) - 6 * (abs(f + 1000) / 5600) ** 4)
                if self.a.busy and abs(f - 18000) < 1600:
                    p = max(p, -44 + rnd.gauss(0, 0.7))
                if abs(f - 0) < 250:
                    p = max(p, -80)
                q = max(0, min(255, int((p + 127.5) * 2)))
                mx.append("%02x" % min(255, q + 6))
                av.append("%02x" % q)
            with self.lock:
                self.seq += 1
                self.rows.append((self.seq, "".join(mx), "".join(av), clip))
                self.rows = self.rows[-8:]
            time.sleep(0.25)


def main():
    ap = argparse.ArgumentParser(description="mock control socket of fartd")
    ap.add_argument("socket")
    ap.add_argument("--board", choices=("rpi", "linht"), default="rpi")
    ap.add_argument("--role", choices=("peer", "client", "hotspot"), default="peer")
    ap.add_argument("--busy", action="store_true")
    ap.add_argument("--empty", action="store_true")
    a = ap.parse_args()
    m = Mock(a)
    try:
        os.unlink(a.socket)
    except FileNotFoundError:
        pass
    s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    s.bind(a.socket)
    s.listen(16)
    print("mock-fartd: %s (%s, %s)" % (a.socket, a.board, a.role), flush=True)
    while True:
        c, _ = s.accept()
        try:
            cmd = c.recv(4096).decode()
            c.send(m.answer(cmd).encode())
        except OSError:
            pass
        finally:
            c.close()


if __name__ == "__main__":
    main()
