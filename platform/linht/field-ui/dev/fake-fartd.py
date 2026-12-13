#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Fake fartd control socket for UI development on a PC.

It answers the commands that fart-field-ui uses (all, tx, traffic,
txpower, profile, atten, radio) in the line format of src/daemon/ctl.c. The station setup
(frequency, profile, addresses, callsigns) is the one of the LinHT field
test. The counters, levels and signal values are synthetic and only fill
the screens: they are not measurements.

With --overtemp it acts like a fartd that inhibits the transmitter for
over-temperature: status.tx_enable=0 and status.tx_inhibit_reason=temp,
and "tx on" does not lift it.

With --pa the level with the PA is allowed (pa_allow = yes).

With --addr-conflict it has the fixed node address 0x0042 that another
station (N3CALL) uses too, until an "address" command changes it.

Signed links: the policy verify-if-known with an own key. N5CALL-B signs
with a verified key, the station 0x31c7 does not sign, N1CALL-1 signs with
a key that was heard and not confirmed (and asked for our key), N3CALL is
refused: its key is denied. "keys", "trust", "replace", "deny" and "forget"
change the states as fartd does. The fingerprints are made up.

With --busy the MAC is saturated by a game-like flow: 10 DATA frames per
second sent and 10 heard, 6 MSDUs per second acknowledged after 1.5 s in
the MAC (the link quality of the UI says BUSY). The SNR stays good.

The waterfall: "spectrum [SINCE]" gives a row every 250 ms of a seeded
synthetic spectrum (noise, a steady carrier 8 kHz above the carrier of the
settings, bursts of a signal 15 kHz below it and a wide signal 60 kHz above
it, all at fixed radio frequencies, so they move on the screen when the
waterfall tunes). "scan HZ" and "scan off" tune it (refused while the
transmitter is on, as fartd), "rec", "rec start [LABEL]" and "rec stop"
answer as the recording of fartd with a budget of 200 MB, 12 MB used.
"busy" is clear (2 %), and with --qrm busy with 45 % of 10 s.

With --rx-sleep it has the RX sleep of [radio] rx_sleep = yes: the
receiver sleeps 2 s after the last hold (transmitter on, "rx listen S",
a scan, a recording, a spectrum read in the last 3 s) and wakes at once
for one; "busy" is unknown while it sleeps and for 3 s after a wake.
Without it the receiver is always awake (status.rx_state=awake).

A restart of fartd (SIGUSR1, as "systemctl restart --no-block
fartd.service"): the old instance goes on answering for --restart-lag
seconds (3 by default), as the old fartd does on a LinHT while it
exits, and then a new instance answers on the same socket, which
never closes: another status.pid, the station time from 0, the
transmitter of fartd.ini (on, as [safety] tx_enable = yes), the HELLO
interval of fartd.ini and the TX level of the level file (the one set
last). With --radio-ini FILE every start takes pa_allow, [radio] backend
and [phy] profile from that file, as fartd takes its include.

The radio backend is linht-hwd, or the one of --backend B. On linht-m33 it
reports status.radio_rate_fixed=125000, status.backend_state=live and
refuses "profile N" for a 110 kHz profile, as fartd does. --log FILE writes each command with the pid of
the instance that answered it. With --refuse-tx-off it answers "tx off"
with an error and leaves the transmitter on.

Roles: --role peer|client|hotspot sets the role, and --role-ini FILE makes
every start (also after SIGUSR1) take the role, [hotspot] network_name,
open and beacon_mode, [client] network and [uplink] from that file, as
fartd takes its include. It answers status.role, status.uplink, the
sections assoc, uplink and wake, the tables client and network, the
columns role and partner of the neighbours, and the commands "networks"
and "network [NAME | any]".
  A client hears two networks: FART-NET of N0HOST (closed, with an uplink,
  its key verified with the hotspot mark) and the weaker OPEN-NET (open,
  unsigned). With the transmitter on it scans for 3 s, joins for 1 s and is
  then associated with the network it wants (the best one for any);
  "network NAME" scans again for that one. --reject REASON leaves it
  refused (for example unknown-key).
  A hotspot is READY until 5 s after the transmitter went on, then the
  client 0x5a1e is present (lease 600 s, address .12). A second client is
  not present, and N1CALL-1 wants to join with its key heard: "trust" makes
  it a client. --uplink up|failed|waiting sets the state of the uplink
  (default: up with an interface in role.ini, else off).
  A peer hears a hotspot and a client among its neighbours, neither of them
  a partner.

usage: fake-fartd.py SOCKET_PATH [--overtemp] [--pa] [--addr-conflict] [--busy] [--qrm]
                     [--rx-sleep] [--restart-lag S] [--radio-ini FILE] [--log FILE]
                     [--refuse-tx-off] [--role ROLE] [--role-ini FILE]
                     [--reject REASON] [--uplink STATE] [--backend B]
"""
import os
import random
import signal
import socket
import sys
import threading
import time

START = time.monotonic()
restart_at = None          # the new instance answers from this time on
opts = {"lag": 3.0, "radio_ini": None, "log": None, "refuse_tx_off": False,
        "backend": "linht-hwd",
        "role": "peer", "role_ini": None, "reject": None, "uplink": None}
state = {
    "tx": 1,
    "traffic": None,       # (dst, size, start time)
    "bytes": 182_400,
    "dlv": 152,
    "retry": 9,
    "fail": 1,
    "bursts": 310,
    "tx_mpdu": 498,
    "rx_mpdu": 655,
    "air": 41.20,
    "txp": 0,
    "overtemp": False,
    "center": 438100000,
    "corr": 0,
    "hello": 10000,
    "pa_allow": False,
    "addr": 0x2b40,
    "addr_mode": "auto",
    "addr_conflict": False,
    "addr_moved": 0,
    "auth_mode": "verify-if-known",
    "pid": os.getpid(),
    "profile": 1,
    "att": (0.0, 0.0),
    "scan": None,          # the frequency of "scan HZ", None = home
    "epoch": 1,
    "rec": None,           # (label, start time) of the recording
    "qrm": False,
    "rx_sleep": False,
    "rx": "awake",
    "rx_t": START,         # the last change of rx
    "free_t": None,        # no hold since
    "listen": 0.0,         # "rx listen" until
    "spec_t": -1e9,        # the last spectrum read
    "tx_t": START,         # the transmitter went on (role scenarios)
    "role": "peer",
    "net_name": "",
    "open": False,
    "beacon": "silent",
    "network": "any",      # [client] network, "fartctl network"
    "uplink_if": "none",
    "uplink_ipv4": "routed",
}

# The networks that a client hears (BEACONs): address, callsign, name,
# closed, uplink, offer, auth, key state, hotspot mark, fingerprint, RSSI,
# SNR. The client prefers the verified hotspot key.
NETWORKS = [
    (0x7d01, "N0HOST", "FART-NET", 1, 1, "ipv4,ipv6", "verified", "verified", 1,
     "M2XQ-7HTD-3KZP-W9RC", -61.0, 19.5),
    (0x6c22, "N0CALL-7", "OPEN-NET", 0, 0, "ipv4", "unsigned", "-", 0, "-",
     -84.0, 8.5),
]
# The second client of a hotspot: has a lease, not heard lately.
AWAY = (0x4c04, "N0CALL-4", 300.0, ".14")

# Synthetic TX power levels; the level with the PA is refused, as fartd
# does while the PA is not allowed.
LEVELS = [("-63dBm*", 0), ("-55dBm*", 0), ("100mW", 1)]
LEVEL_DBM = [-63, -55, 20]

PROFILES = [("gmsk-25k-r34", 62500, 21484), ("qpsk-25k-r34", 62500, 22330),
            ("qam16-25k-r12", 62500, 22330), ("qam16-25k-r34", 62500, 22330),
            ("qam64-25k-r34", 62500, 22330), ("qam256-25k-r34", 62500, 22330),
            ("qpsk-110k-r12", 250000, 110290), ("qpsk-110k-r34", 250000, 110290),
            ("qam16-110k-r12", 250000, 110290), ("qam16-110k-r34", 250000, 110290),
            ("qam64-110k-r34", 250000, 110290), ("qam64-110k-r56", 250000, 110290),
            ("qam256-110k-r34", 250000, 110290)]

NEIGHBOURS = [
    "neighbour addr=0x5a1e callsign=N5CALL-B ipv4=10.73.0.2/24 "
    "last_heard_s={a:.2f} rssi_dbfs=-58.4 snr_db=21.3 max_mpdu=255 caps=0x1 "
    "cfo_hz=-412 rx_frames=640 tx_retry=9",
    "neighbour addr=0x31c7 callsign=- ipv4=- last_heard_s=84.10 "
    "rssi_dbfs=-91.2 snr_db=3.1 max_mpdu=255 caps=0x1 cfo_hz=1250 "
    "rx_frames=15 tx_retry=0",
    "neighbour addr=0x0e3a callsign=N1CALL-1 ipv4=10.73.14.58/16 "
    "last_heard_s=4.20 rssi_dbfs=-77.5 snr_db=11.4 max_mpdu=255 caps=0x1 "
    "cfo_hz=230 rx_frames=48 tx_retry=1",
]
OWN_CALL = "N5CALL-C"
OWN_FP = "H4WZ-2E9R-KC7N-5PQA"
# The keys of the known-keys file: address, callsign, fingerprint, key id,
# state; and the auth keys of the neighbour rows (address -> key).
KEYS = {
    0x5a1e: ["N5CALL-B", "7K3M-Q9TX-B2HD-0VNC", "5a1e00112233aabb", "verified"],
    0x0e3a: ["N1CALL-1", "6FQT-W2MB-9XJR-D4KE", "0e3a44556677ccdd", "heard"],
    0x0b17: ["N3CALL", "S8GN-3VKA-YT5C-Z1WP", "0b1788990011eeff", "denied"],
}


def nb_auth(addr):
    """The auth keys, the role and the partner of a neighbour row
    (src/daemon/ctl.c)."""
    k = KEYS.get(addr)
    r = " role=%s partner=%d" % nb_role(addr)
    if addr == 0x7d01:
        n = NETWORKS[0]
        return (" auth=verified key=7d01aa55aa55aa55 fp=%s key_state=verified auth_req=1 "
                "asked_key_age_s=-1.0" % n[9]) + r
    if not k:
        return (" auth=unsigned key=- fp=- key_state=- auth_req=0 "
                "asked_key_age_s=-1.0") + r
    return (" auth=%s key=%s fp=%s key_state=%s auth_req=0 asked_key_age_s=%s"
            % ("verified" if k[3] == "verified" else "unknown-key",
               k[2], k[1], k[3], "12.0" if addr == 0x0e3a else "-1.0")) + r


def reply_keys():
    out = ["ok"]
    for addr, (call, fp, kid, st) in KEYS.items():
        out.append("key callsign=%s fp=%s state=%s hotspot=0 since=1763800000 "
                   "present=1 id=%s pub=%s" % (call, fp, st, kid, kid * 4))
    for addr, (call, fp, kid, st) in KEYS.items():
        if st == "verified":
            continue
        refused = st == "denied"
        # a closed hotspot refuses the unknown key: it wants to join
        joined = state["role"] == "hotspot" and addr == 0x0e3a
        refused = refused or joined
        out.append("stranger addr=0x%04x callsign=%s why=%s fp=%s id=%s passes=%d "
                   "key_changed=0 hotspot=0 joined=%d asked_key_age_s=%s age_s=%s "
                   "rssi_dbfs=%s snr_db=%s frames=%d" %
                   (addr, call, "denied" if st == "denied" else "unknown-key", fp, kid,
                    0 if refused else 1, joined, "-1.0" if refused else "12.0",
                    "6.5" if refused else "4.2", "-83.0" if refused else "-77.5",
                    "8.0" if refused else "11.4", 7 if refused else 48))
    return "\n".join(out) + "\n"


def key_cmd(w):
    """trust WHO [hotspot], replace CALLSIGN WHO, deny WHO, forget WHO: WHO
    is a fingerprint, a key id or a callsign. replace keeps the roles of the
    old key, so it takes no hotspot word."""
    if w[0] == "replace":
        if len(w) != 3:
            return "error: replace CALLSIGN FINGERPRINT\n"
        w = [w[0]] + w[2:]
    for addr, k in KEYS.items():
        if w[1] in (k[0], k[1], k[2]):
            k[3] = {"trust": "verified", "replace": "verified", "deny": "denied",
                    "forget": "heard"}[w[0]]
            return reply_keys()
    return "error: no key %s\n" % w[1]


def radio_ini_get(section, key):
    """[section] key of the radio.ini that this start reads, else None."""
    sec, val = "", None
    try:
        with open(opts["radio_ini"]) as f:
            for line in f:
                line = line.split("#")[0].strip()
                if line.startswith("["):
                    sec = line.strip("[]")
                elif "=" in line and sec == section:
                    k, _, v = line.partition("=")
                    if k.strip() == key:
                        val = v.strip()
    except (OSError, TypeError):
        pass
    return val


def radio_backend():
    """The backend and the profile of this start: radio.ini, else
    --backend and the profile so far."""
    p = radio_ini_get("phy", "profile")
    state["backend"] = radio_ini_get("radio", "backend") or opts["backend"]
    if p:
        state["profile"] = int(p)


def m33():
    return state["backend"] == "linht-m33"


def radio_pa_allow():
    """pa_allow of the radio.ini that this start reads, else unchanged."""
    try:
        with open(opts["radio_ini"]) as f:
            for line in f:
                k, _, v = line.partition("=")
                if k.strip() == "pa_allow":
                    return v.split("#")[0].strip() == "yes"
    except (OSError, TypeError):
        pass
    return state["pa_allow"]


def on_restart(signum, frame):
    global restart_at
    restart_at = time.monotonic() + opts["lag"]


def role_ini():
    """The role and its keys from --role-ini, as fartd reads its include."""
    sec, kv = "", {}
    try:
        with open(opts["role_ini"]) as f:
            for line in f:
                line = line.split("#")[0].strip()
                if line.startswith("["):
                    sec = line.strip("[]")
                elif "=" in line:
                    k, _, v = line.partition("=")
                    kv[sec + "." + k.strip()] = v.strip()
    except (OSError, TypeError):
        return
    state.update(role=kv.get("station.role", opts["role"]),
                 net_name=kv.get("hotspot.network_name", ""),
                 open=kv.get("hotspot.open", "no") == "yes",
                 beacon=kv.get("hotspot.beacon_mode", "silent"),
                 network=kv.get("client.network", "any"),
                 uplink_if=kv.get("uplink.interface", "none"),
                 uplink_ipv4=kv.get("uplink.ipv4", "routed"))


def new_instance():
    """The fartd that systemd started after the old one exited."""
    global START, restart_at
    restart_at = None
    START = time.monotonic()
    state.update(pid=state["pid"] + 1, tx=1, hello=10000, traffic=None,
                 pa_allow=radio_pa_allow(), tx_t=time.monotonic())
    radio_backend()
    role_ini()


def tx_on_s():
    """Seconds since the transmitter went on, -1 while it is off."""
    return time.monotonic() - state["tx_t"] if state["tx"] else -1.0


def client_target():
    """The network that the client joins: the one it wants, the verified
    hotspot key first for any."""
    for n in NETWORKS:
        if state["network"] in ("any", n[2]):
            return n
    return None


def assoc_state():
    """off, scan, joining, associated or rejected of the client."""
    t = tx_on_s()
    if t < 0:
        return "off"
    if t < 3 or client_target() is None:
        return "scan"
    if opts["reject"]:
        return "rejected"
    return "joining" if t < 4 else "associated"


def hotspot_clients():
    """The client slots: (addr, callsign, active, present, lease, octet)."""
    t = tx_on_s()
    out = []
    if t >= 5:
        k = KEYS[0x5a1e]
        out.append((0x5a1e, k[0], 1, 1, max(0.0, 600 - (t - 5)), ".12"))
    out.append((AWAY[0], AWAY[1], 1, 0, AWAY[2], AWAY[3]))
    if KEYS[0x0e3a][3] == "verified":
        out.append((0x0e3a, KEYS[0x0e3a][0], 1, 1, 590.0, ".13"))
    return out


def uplink_state():
    if state["role"] != "hotspot":
        return "-"
    if opts["uplink"]:
        return opts["uplink"]
    return "off" if state["uplink_if"] == "none" else "up"


def net_rows():
    want = client_target() if state["role"] == "client" else None
    out = []
    for (addr, call, name, closed, up, offer, auth, ks, hs, fp, rssi, snr) in NETWORKS:
        rej = opts["reject"] if want and want[0] == addr and opts["reject"] else "none"
        out.append("network addr=0x%04x callsign=%s name=%s closed=%d uplink=%d "
                   "offer=%s auth=%s key_state=%s key_hotspot=%d fp=%s rssi_dbfs=%.1f "
                   "snr_db=%.1f age_s=%.1f selected=%d reject=%s"
                   % (addr, call, name, closed, up, offer, auth, ks, hs, fp, rssi, snr,
                      2.0 + (time.monotonic() % 3), bool(want and want[0] == addr), rej))
    return out


def role_lines():
    """status.role, the assoc, uplink and wake sections and their tables."""
    role = state["role"]
    up = uplink_state()
    lines = ["status.role=%s" % role, "status.uplink=%s" % up,
             "assoc.role=%s" % role]
    if role == "client":
        st = assoc_state()
        n = client_target()
        on = st == "associated"
        lines += ["assoc.state=%s" % st,
                  "assoc.hotspot=0x%04x" % (n[0] if n and st in ("joining", "associated") else 0),
                  "assoc.hotspot_callsign=%s" % (n[1] if n and st != "scan" and st != "off" else "-"),
                  "assoc.network_name=%s" % (n[2] if n and on else "-"),
                  "assoc.network_want=%s" % state["network"],
                  "assoc.closed=%d" % (n[3] if n else 0),
                  "assoc.reject_reason=%s" % (opts["reject"] if st == "rejected" else "none"),
                  "assoc.lease_left_s=%.1f" % (412.0 if on else 0.0),
                  "assoc.ipv4=%s" % ("10.73.0.12/24" if on else "-"),
                  "assoc.gateway=%s" % ("10.73.0.1" if on else "-"),
                  "assoc.dns=%s" % ("44.1.1.1" if on else "-"),
                  "assoc.uplink=%d" % (n[4] if n and on else 0)]
        lines += net_rows()
    elif role == "hotspot":
        cl = hotspot_clients()
        present = sum(c[3] for c in cl)
        lines += ["assoc.network_name=%s" % (state["net_name"] or OWN_CALL),
                  "assoc.closed=%d" % (not state["open"]),
                  "assoc.open=%d" % state["open"],
                  "assoc.clients=%d" % len(cl),
                  "assoc.uplink=%d" % (up == "up"), "assoc.dns=-"]
        for (addr, call, act, pres, lease, octet) in cl:
            k = KEYS.get(addr)
            lines.append("client addr=0x%04x callsign=%s auth=%s key=%s active=%d "
                         "present=%d lease_left_s=%.1f ipv4=10.73.0%s/24"
                         % (addr, call, "verified" if k else "unknown-key",
                            k[2] if k else "-", act, pres, lease, octet))
        lines += ["wake.mode=%s" % state["beacon"],
                  "wake.state=%s" % ("awake" if present else "silent"),
                  "wake.clients_present=%d" % present]
        lines += ["uplink.interface=%s" % (state["uplink_if"] if state["uplink_if"] != "none"
                                           else "-"),
                  "uplink.state=%s" % up,
                  "uplink.ipv4=%s" % (state["uplink_ipv4"] if state["uplink_if"] != "none"
                                      else "off")]
    return lines


# The roles of the neighbour rows: address -> (role, partner) for each role
# of this station. A hotspot and a client of another network are heard too.
def nb_role(addr):
    role = state["role"]
    if role == "client":
        on = assoc_state() == "associated"
        on = on and client_target()[0] == 0x7d01
        return {0x7d01: ("hotspot", on), 0x0e3a: ("client", on)}.get(addr, ("peer", 0))
    if role == "hotspot":
        if addr == 0x5a1e:
            return ("client", tx_on_s() >= 5)
        return {0x7d01: ("hotspot", 0)}.get(addr, ("peer", 0))
    return {0x7d01: ("hotspot", 0), 0x4c03: ("client", 0)}.get(addr, ("peer", 1))


EXTRA_NB = [
    "neighbour addr=0x7d01 callsign=N0HOST ipv4=10.73.0.1/24 last_heard_s=2.40 "
    "rssi_dbfs=-61.0 snr_db=19.5 max_mpdu=255 caps=0x1 cfo_hz=-180 rx_frames=88 "
    "tx_retry=0",
    "neighbour addr=0x4c03 callsign=N0CALL-3 ipv4=- last_heard_s=21.00 "
    "rssi_dbfs=-88.0 snr_db=6.0 max_mpdu=255 caps=0x1 cfo_hz=320 rx_frames=9 "
    "tx_retry=0",
]


def nb_rows():
    """The neighbours heard in this role."""
    rows = list(NEIGHBOURS)
    if state["role"] in ("client", "peer"):
        rows.append(EXTRA_NB[0])
    if state["role"] == "peer":
        rows.append(EXTRA_NB[1])
    if state["role"] == "hotspot":
        rows.append(EXTRA_NB[0])
        if tx_on_s() < 5:
            rows = [r for r in rows if "0x5a1e" not in r]
    return rows


def advance():
    now = time.monotonic()
    t = state["traffic"]
    if t:
        dt = now - t[2]
        # Synthetic saturated flow: about 7 kbit/s with a slow wobble.
        rate = 30000 + 4000 * ((int(dt) % 7) - 3)
        add = int(rate / 8 * 0.5)
        state["bytes"] += add
        state["dlv"] += max(1, add // t[1])
        state["retry"] += int(dt) % 3 == 0
        state["bursts"] += 6
        state["tx_mpdu"] += 6
        state["air"] += 0.45
    return now


def inhibit_reason():
    # The operator inhibit comes first, as in fartd.
    if not state["tx"]:
        return "operator"
    return "temp" if state["overtemp"] else "none"


def load_lines(up):
    """The load keys and the timing of profile 1 (synthetic)."""
    k = 10 if state["busy"] else 0
    dlv = int(6 * up) if state["busy"] else 0
    return [
        "mac.tx_data=%d" % int(k * up),
        "mac.rx_data=%d" % int(k * up),
        "mac.msdu_delay_s=%.3f" % (1.5 * dlv),
        "phy.blocks=%d" % int(976 * up),
        "phy.blocks_cca_busy=%d" % int((300 if state["busy"] else 5) * up),
        "timing.difs_us=20480", "timing.slot_us=5120", "timing.sifs_us=4096",
        "timing.ack_air_us=8000", "timing.rx_latency_us=10000",
        "timing.data_air_ping_us=25000", "timing.access_wait_us=18944",
    ] + (["mac.msdu_delivered=%d" % (state["dlv"] + dlv)] if state["busy"] else [])


def refused_nb(n):
    """A denied key is not a neighbour (it is a stranger only), nor a
    station that a closed hotspot refused."""
    addr = int(n.split()[1][5:], 16)
    k = KEYS.get(addr)
    if state["role"] == "hotspot" and addr == 0x0e3a and k[3] != "verified":
        return True
    return bool(k) and k[3] == "denied"


def reply_all():
    now = advance()
    up = now - START
    lines = [
        "ok",
        "status.name=fart0",
        "status.callsign=%s" % OWN_CALL,
        "status.address=0x%04x" % state["addr"],
        "status.address_mode=%s" % state["addr_mode"],
        "status.address_state=%s" % ("conflict" if state["addr_conflict"] else "ok"),
        "status.address_conflict_with=%s" % ("N3CALL" if state["addr_conflict"] else "-"),
        "status.address_moved=%d" % state["addr_moved"],
        "status.time_s=%.3f" % up,
        "status.pid=%d" % state["pid"],
        "status.phy_profile=%d" % state["profile"],
        "status.phy_name=%s" % PROFILES[state["profile"] - 1][0],
        "status.backend=%s" % state["backend"],
        "status.backend_state=%s" % ("live" if m33() else "-"),
        "status.radio_rate_fixed=%d" % (125000 if m33() else 0),
        "status.rf_center_hz=%d" % state["center"],
        "status.freq_corr_hz=%d" % state["corr"],
        "status.occupied_bw_hz=%d" % PROFILES[state["profile"] - 1][2],
        "status.busy_state=%s" % busy_state(),
        "status.rx_state=%s" % rx_now(),
        "status.rx_state_s=%.1f" % (time.monotonic() - state["rx_t"]),
        "status.busy_cause=%s" % ("share" if state["qrm"] else "-"),
        "status.busy_share_pct=%d" % (45 if state["qrm"] else 2),
        "status.busy_carrier_db=%.1f" % (6.0 if state["qrm"] else 4.0),
        "status.scan=%d" % (state["scan"] is not None),
        "status.hello_interval_ms=%d" % state["hello"],
        "status.txpower=%s" % LEVELS[state["txp"]][0],
        "status.txpower_pa=%d" % LEVELS[state["txp"]][1],
        "status.txpower_dbm=%d" % LEVEL_DBM[state["txp"]],
        "status.tx_enable=%d" % (state["tx"] and not state["overtemp"]),
        "status.tx_inhibit_reason=%s" % inhibit_reason(),
        "status.tx_active=0",
        "status.queue_len=%d" % (2 if state["traffic"] or state["busy"] else 0),
        "status.neighbours=%d" % len([n for n in nb_rows() if not refused_nb(n)]),
        "status.ipv4=10.73.%d.%d/16" % (state["addr"] >> 8, state["addr"] & 255),
        "status.max_msdu=1200",
        "status.traffic=%s" % ("on" if state["traffic"] else "off"),
    ]
    lines += [n.format(a=1.0 + (up % 3)) + nb_auth(int(n.split()[1][5:], 16))
              for n in nb_rows() if not refused_nb(n)]
    lines += [
        "mac.msdu_delivered=%d" % state["dlv"],
        "mac.msdu_dropped=2",
        "mac.msdu_bytes_delivered=%d" % state["bytes"],
        "mac.tx_mpdu=%d" % state["tx_mpdu"],
        "mac.rx_mpdu=%d" % state["rx_mpdu"],
        "mac.tx_retry=%d" % state["retry"],
        "mac.tx_fail=%d" % state["fail"],
        "mac.rx_dup=3",
        "mac.queue_full=0",
        "mac.cca_busy=57",
        "mac.airtime_tx_s=%.3f" % state["air"],
        "mac.tx_duty=%.4f" % (state["air"] / max(up + 3600, 1)),
        "phy.crc_ok=%d" % (state["rx_mpdu"] + 12),
        "phy.crc_fail=12",
        "phy.header_errors=4",
        "phy.bursts_tx=%d" % state["bursts"],
        "phy.raw_bit_rate=62500.0",
        "test.traffic=%s" % ("on" if state["traffic"] else "off"),
        "test.tx=0",
        "test.tx_refused=0",
        "status.txdc_state=track",
        "auth.mode=%s" % state["auth_mode"],
        "auth.sign=1",
        "auth.fp=%s" % OWN_FP,
    ]
    lines += load_lines(up)
    lines += role_lines()
    return "\n".join(lines) + "\n"


ROW_S = 0.25
# signals at fixed radio frequencies (offset from the home carrier, Hz):
# (offset, width, level dBFS, rows on in each 12, or 12 = steady)
SIGNALS = [(8000, 300, -62, 12), (-15000, 5000, -52, 4), (60000, 30000, -70, 12)]


def spec_center():
    return state["scan"] if state["scan"] is not None else state["center"]


def spec_row(seq):
    """One row of the synthetic spectrum: max and mean, coded."""
    fs = PROFILES[state["profile"] - 1][1]
    bin_hz = fs / 256.0
    rnd = random.Random(seq * 7919 + state["profile"])
    center = spec_center()
    mx, av = [], []
    for b in range(256):
        f = center + (b - 128) * bin_hz - 438100000
        mean = -104.0 + rnd.gauss(0, 0.7)
        top = mean + 6.0 + abs(rnd.gauss(0, 1.5))
        for off, width, level, on in SIGNALS:
            if abs(f - off) <= max(width / 2, bin_hz / 2) and (seq % 12) < on:
                top = max(top, level + rnd.gauss(0, 1.0))
                mean = max(mean, level - (4 if on < 12 else 1))
        mx.append(max(0, min(255, int(round((top + 127.5) * 2)))))
        av.append(max(0, min(255, int(round((mean + 127.5) * 2)))))
    return "".join("%02x" % v for v in mx), "".join("%02x" % v for v in av)


def reply_spectrum(since):
    fs = PROFILES[state["profile"] - 1][1]
    seq = int((time.monotonic() - START) / ROW_S)
    out = ["ok", "spectrum.seq=%d" % seq, "spectrum.center_hz=%d" % spec_center(),
           "spectrum.bin_hz=%g" % (fs / 256.0), "spectrum.bins=256",
           "spectrum.row_ms=250", "spectrum.scan=%d" % (state["scan"] is not None),
           "spectrum.epoch=%d" % state["epoch"]]
    for k in range(max(since + 1, seq - 7, 1), seq + 1):
        mx, av = spec_row(k)
        out.append("specrow seq=%d n=61 clip=0 epoch=%d center_hz=%d max=%s avg=%s"
                   % (k, state["epoch"], spec_center(), mx, av))
    return "\n".join(out) + "\n"


def reply_rec():
    fs = PROFILES[state["profile"] - 1][1]
    r = state["rec"]
    sec = time.monotonic() - r[1] if r else 0.0
    used = 12.0 + sec * fs * 4 / 1e6
    return ("ok\nrec.active=%d\nrec.path=%s\nrec.seconds=%.1f\nrec.bytes=%d\n"
            "rec.dir=/var/lib/fart-field/iq\nrec.budget_mb=200\nrec.used_mb=%.1f\n"
            "rec.left_s=%.0f\nrec.files=%d\n"
            % (r is not None,
               "/var/lib/fart-field/iq/20261126T201500Z-%d-%s.sigmf-data"
               % (spec_center(), r[0]) if r else "-",
               sec, sec * fs * 4, used, (200 - used) * 1e6 / (fs * 4),
               3 + (r is not None)))


def rx_now():
    """The RX sleep (--rx-sleep): wake at once for a hold, sleep 2 s after
    the last one."""
    if not state["rx_sleep"]:
        return "awake"
    now = time.monotonic()
    hold = (state["tx"] or now < state["listen"] or state["scan"] is not None
            or state["rec"] is not None or now - state["spec_t"] < 3.0)
    if hold:
        state["free_t"] = None
        if state["rx"] == "asleep":
            state["rx"], state["rx_t"] = "awake", now
    elif state["rx"] == "awake":
        if state["free_t"] is None:
            state["free_t"] = now
        elif now - state["free_t"] >= 2.0:
            state["rx"], state["rx_t"] = "asleep", now
    return state["rx"]


def busy_state():
    """unknown while asleep and for 3 s after a wake, else clear or busy."""
    if state["rx_sleep"] and (rx_now() == "asleep" or
                              time.monotonic() - state["rx_t"] < 3.0):
        return "unknown"
    return "busy" if state["qrm"] else "clear"


def reply_rx():
    now = time.monotonic()
    return ("ok\nrx.sleep=%d\nrx.state=%s\nrx.state_s=%.1f\nrx.listen_s=%.1f\n"
            % (state["rx_sleep"], rx_now(), now - state["rx_t"],
               max(0.0, state["listen"] - now)))


def handle(cmd):
    if restart_at is not None and time.monotonic() >= restart_at:
        new_instance()
    if opts["log"]:
        with open(opts["log"], "a") as f:
            f.write("%d %s\n" % (state["pid"], cmd.strip()))
    w = cmd.split()
    if not w:
        return "ok\n"
    rx_now()
    if w[0] == "rx" and len(w) == 1:
        return reply_rx()
    if w[0] == "rx" and len(w) == 3 and w[1] == "listen":
        state["listen"] = time.monotonic() + float(w[2])
        return reply_rx()
    if w[0] == "all" or w[0] == "status":
        return reply_all()
    if w[0] == "keys" and len(w) == 1:
        return reply_keys()
    if w[0] in ("trust", "replace", "deny", "forget") and len(w) >= 2:
        return key_cmd(w)
    if w[0] == "tx" and w[1:] == ["off"] and opts["refuse_tx_off"]:
        return "error: tx off refused (fake)\n"
    if w[0] == "tx" and len(w) == 2 and w[1] in ("on", "off"):
        if w[1] == "on" and not state["tx"]:
            state["tx_t"] = time.monotonic()
        state["tx"] = 1 if w[1] == "on" else 0
        return "ok\n"
    if w[0] == "networks" and len(w) == 1:
        return "\n".join(["ok"] + net_rows()) + "\n"
    if w[0] == "network" and len(w) <= 2:
        if state["role"] != "client":
            return "error: network: not a client\n"
        if len(w) == 2:
            old = client_target()
            state["network"] = cmd.split(None, 1)[1].strip()
            if client_target() != old:
                # another network: the client ends its association and scans
                state["tx_t"] = time.monotonic()
        return "\n".join(["ok"] + [ln for ln in role_lines()
                                   if ln.startswith(("assoc.", "network "))]) + "\n"
    if w[0] == "traffic" and len(w) == 2:
        if w[1] == "off":
            state["traffic"] = None
        else:
            f = w[1].split(",")
            state["traffic"] = (int(f[0], 0), int(f[2]), time.monotonic())
        return "ok\n"
    if w[0] == "txpower":
        if len(w) == 2:
            i = (state["txp"] + 1) % len(LEVELS) if w[1] == "next" else int(w[1])
            if not 0 <= i < len(LEVELS):
                return "error: no such level\n"
            if LEVELS[i][1] and not state["pa_allow"]:
                return "error: PA not allowed\n"
            state["txp"] = i
        out = ["ok", "txpower.index=%d" % state["txp"],
               "txpower.name=%s" % LEVELS[state["txp"]][0],
               "txpower.pa=%d" % LEVELS[state["txp"]][1],
               "txpower.count=%d" % len(LEVELS),
               "txpower.pa_allow=%d" % state["pa_allow"],
               "txpower.txdc_ok=1",
               "txpower.pa_max_drive_db=-20.5"]
        out += ["level index=%d name=%s pa=%d dbm=0 allowed=%d drive_db=%.1f" %
                (k, n, p, (not p) or state["pa_allow"], -22.5 if p else -16.5)
                for k, (n, p) in enumerate(LEVELS)]
        return "\n".join(out) + "\n"
    if w[0] == "address":
        if len(w) == 2:
            if w[1] == "auto":
                state["addr"], state["addr_mode"] = 0x2b40, "auto"
            elif w[1] == "new":
                state["addr"], state["addr_mode"] = random.randint(1, 0xFFFE), "auto"
            else:
                n = int(w[1], 0)
                if n == 0x5a1e:
                    return "error: 0x5a1e is the address of N5CALL-B\n"
                state["addr"], state["addr_mode"] = n, "fixed"
            state["addr_conflict"] = False
            state["addr_moved"] += 1
        return ("ok\nstatus.address=0x%04x\nstatus.address_mode=%s\n" %
                (state["addr"], state["addr_mode"]))
    if w[0] == "tx" and len(w) == 1:
        return "ok\ntx.active=0\ntx.enable=1\ntx.since_start_ms=900\ntx.since_end_ms=860\n"
    if w[0] == "freq":
        if len(w) == 3 and w[1] == "corr":
            state["corr"] = int(float(w[2]))
        elif len(w) >= 2:
            f = float(w[1])
            if not 430e6 <= f <= 440e6:
                return "error: radio control: err outside the transmit range\n"
            state["center"] = int(f)
            if len(w) == 3:
                state["corr"] = int(float(w[2]))
        return "ok\nfreq.center_hz=%d\nfreq.corr_hz=%d\n" % (state["center"], state["corr"])
    if w[0] == "hello":
        if len(w) == 2:
            state["hello"] = 10000 if w[1] == "default" else int(w[1])
        return "ok\nhello.interval_ms=%d\nhello.config_ms=10000\n" % state["hello"]
    if w[0] == "radio" and len(w) == 1:
        return ("ok\nradio.backend=%s\nradio.att1_db=%.1f\nradio.att2_db=%.1f\n"
                "radio.rx_lna_db=-1\nradio.rx_pga_db=-1\nradio.pa_allow=%d\n"
                % ((state["backend"],) + state["att"] + (state["pa_allow"],)))
    if w[0] == "profiles":
        return "ok\n" + "".join(
            "profile id=%d name=%s sample_rate=%d occupied_bw_hz=%d\n" %
            (i + 1, n, fs, bw) for i, (n, fs, bw) in enumerate(PROFILES))
    if w[0] == "profile" and len(w) == 2:
        p = int(w[1])
        if not 1 <= p <= len(PROFILES):
            return "error: no such profile\n"
        if m33() and 125000 % PROFILES[p - 1][1]:
            return "error: linht-m33 runs the profiles of 62.5 kS/s only\n"
        state["profile"] = p
        state["epoch"] += 1
        return "ok\nprofile.id=%d\n" % p
    if w[0] == "spectrum" and len(w) <= 2:
        state["spec_t"] = time.monotonic()
        rx_now()
        return reply_spectrum(int(w[1]) if len(w) == 2 else 0)
    if w[0] == "scan" and len(w) <= 2:
        if len(w) == 2 and w[1] == "off":
            if state["scan"] is not None:
                state["epoch"] += 1
            state["scan"] = None
        elif len(w) == 2:
            f = float(w[1])
            if state["tx"]:
                return "error: the transmitter is on: scan only with tx off\n"
            if not 430e6 <= f <= 440e6:
                return "error: radio control: err outside the transmit range\n"
            state["scan"] = int(f)
            state["epoch"] += 1
        return ("ok\nscan.active=%d\nscan.center_hz=%d\nscan.home_hz=%d\n"
                "scan.timeout_s=%d\n" % (state["scan"] is not None, spec_center(),
                                          state["center"],
                                          10 if state["scan"] is not None else 0))
    if w[0] == "busy" and len(w) == 1:
        q = state["qrm"]
        b = busy_state()
        q = b == "busy"
        return ("ok\nbusy.state=%s\nbusy.cause=%s\nbusy.share_pct=%d\n"
                "busy.fart_pct=1\nbusy.window_s=10\nbusy.peak_dbfs=%.1f\n"
                "busy.floor_dbfs=-72.0\nbusy.carrier_db=%.1f\nbusy.carrier_hz=-3200\n"
                "busy.since_s=12\nbusy.changes=1\nbusy.snapshot=0\nbusy.snapshots=0\n"
                "busy.snapshot_path=-\n"
                % (b, "share" if q else "-", 45 if q else 2,
                   -48.0 if q else -70.0, 6.0 if q else 4.0))
    if w[0] == "rec" and len(w) <= 3:
        if len(w) >= 2 and w[1] == "start":
            state["rec"] = (w[2] if len(w) == 3 else "rec", time.monotonic())
        elif len(w) == 2 and w[1] == "stop":
            state["rec"] = None
        elif len(w) != 1:
            return "error: usage: rec; rec start [LABEL]; rec stop\n"
        return reply_rec()
    if w[0] == "atten" and len(w) == 3:
        a = (float(w[1]), float(w[2]))
        if not all(0 <= x <= 31.5 for x in a):
            return "error: 0 to 31.5 dB\n"
        state["att"] = a
        state["epoch"] += 1
        return "ok\n"
    return "error: unknown command '%s', try help\n" % w[0]


def main():
    path = sys.argv[1]
    state["overtemp"] = "--overtemp" in sys.argv[2:]
    state["pa_allow"] = "--pa" in sys.argv[2:]
    if "--addr-conflict" in sys.argv[2:]:
        state.update(addr=0x0042, addr_mode="fixed", addr_conflict=True)
    state["busy"] = "--busy" in sys.argv[2:]
    state["qrm"] = "--qrm" in sys.argv[2:]
    state["rx_sleep"] = "--rx-sleep" in sys.argv[2:]
    for i, a in enumerate(sys.argv[2:-1], 2):
        if a == "--restart-lag":
            opts["lag"] = float(sys.argv[i + 1])
        elif a == "--radio-ini":
            opts["radio_ini"] = sys.argv[i + 1]
        elif a == "--log":
            opts["log"] = sys.argv[i + 1]
        elif a == "--role":
            opts["role"] = sys.argv[i + 1]
        elif a == "--role-ini":
            opts["role_ini"] = sys.argv[i + 1]
        elif a == "--reject":
            opts["reject"] = sys.argv[i + 1]
        elif a == "--uplink":
            opts["uplink"] = sys.argv[i + 1]
        elif a == "--backend":
            opts["backend"] = sys.argv[i + 1]
    opts["refuse_tx_off"] = "--refuse-tx-off" in sys.argv[2:]
    state["pa_allow"] = radio_pa_allow()
    radio_backend()
    state["role"] = opts["role"]
    role_ini()
    signal.signal(signal.SIGUSR1, on_restart)
    try:
        os.unlink(path)
    except FileNotFoundError:
        pass
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    srv.bind(path)
    srv.listen(4)
    lock = threading.Lock()

    def serve(c):
        with c:
            while True:
                d = c.recv(512)
                if not d:
                    break
                with lock:
                    out = handle(d.decode())
                c.send(out.encode())

    # several clients at once, as fartd: the UI keeps its connection open
    # while fartctl or a test sends a command
    while True:
        c, _ = srv.accept()
        threading.Thread(target=serve, args=(c,), daemon=True).start()


if __name__ == "__main__":
    main()
