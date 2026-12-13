#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
Periodic UDP flow with one-way latency, for the simulation
(scripts/sim-run.py, scenarios hc, relay and order). The sender and the
receiver run in network namespaces of the same machine, so they share the
clock and the latency of each datagram is exact.

  udp-flow.py recv --port P --secs S [--bind ADDR]   prints a JSON summary
  udp-flow.py send --dst ADDR --port P --rate PPS --size BYTES[,BYTES...] --secs S

Each datagram carries its sequence number and the send time (8 + 8 bytes)
and is padded to --size bytes of UDP payload (at least 16). A list of
sizes is used in turn, datagram by datagram, like the mix of small and
large datagrams of a game. The receiver counts as reordered every
datagram that comes after one with a higher sequence number.
"""
import argparse
import json
import socket
import struct
import sys
import time

HDR = struct.Struct("!Qd")


def family(addr):
    return socket.AF_INET6 if ":" in addr else socket.AF_INET


def send(a):
    fam = family(a.dst)
    s = socket.socket(fam, socket.SOCK_DGRAM)
    dst = a.dst.split("%")[0]
    sizes = [int(x) for x in a.size.split(",")]
    pads = [b"\x00" * max(0, n - HDR.size) for n in sizes]
    t0 = time.time()
    n = 0
    while True:
        due = t0 + n / a.rate
        now = time.time()
        if due >= t0 + a.secs:
            break
        if due > now:
            time.sleep(due - now)
        s.sendto(HDR.pack(n, time.time()) + pads[n % len(pads)], (dst, a.port))
        n += 1
    print(json.dumps({"sent": n}))


def recv(a):
    fam = family(a.bind)
    s = socket.socket(fam, socket.SOCK_DGRAM)
    s.bind((a.bind, a.port))
    s.settimeout(0.2)
    lat = []
    seqs = set()
    high = -1
    reordered = 0
    end = time.time() + a.secs
    while time.time() < end:
        try:
            data = s.recv(4096)
        except socket.timeout:
            continue
        now = time.time()
        if len(data) < HDR.size:
            continue
        seq, t = HDR.unpack_from(data)
        if seq in seqs:
            continue
        seqs.add(seq)
        if seq < high:
            reordered += 1
        high = max(high, seq)
        lat.append(1e3 * (now - t))
    lat.sort()
    r = {"received": len(lat), "reordered": reordered}
    if lat:
        r.update(mean_ms=sum(lat) / len(lat), p95_ms=lat[int(0.95 * (len(lat) - 1))],
                 max_ms=lat[-1], min_ms=lat[0], last_seq=max(seqs))
    print(json.dumps(r))


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("send")
    p.add_argument("--dst", required=True)
    p.add_argument("--port", type=int, default=6000)
    p.add_argument("--rate", type=float, required=True, help="datagrams per second")
    p.add_argument("--size", default="40",
                   help="UDP payload bytes, or a list of them separated by commas")
    p.add_argument("--secs", type=float, required=True)
    p = sub.add_parser("recv")
    p.add_argument("--bind", default="::")
    p.add_argument("--port", type=int, default=6000)
    p.add_argument("--secs", type=float, required=True)
    a = ap.parse_args()
    if a.cmd == "send":
        send(a)
    else:
        recv(a)
    return 0


if __name__ == "__main__":
    sys.exit(main())
