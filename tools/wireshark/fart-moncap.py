#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
fart-moncap: receive the monitor datagrams of fartd and write them to a
capture file for Wireshark, without root rights and without tshark.

  fart-moncap.py -o FILE.pcap [-p PORT]... [-t SECONDS] [--csv FILE.csv]

  -p PORT       UDP port to listen on (default 17017); give it more than
                once for several stations, one port per station
  -o FILE       pcap file (Ethernet / IPv4 / UDP). The UDP destination
                port in the file is always 17017, the port that
                tools/wireshark/fart.lua decodes; the source port is the
                port the datagram came to, so the stations stay apart
  -t SECONDS    stop after this time (default: until SIGINT or SIGTERM)
  --csv FILE    one line per record: the fields of the pseudo-header
                (include/fart/monitor.h) and the first bytes of the MPDU

Set the monitor of the station to this host, for example on a LinHT on
USB Ethernet:  monitor_udp = 127.0.0.1:17017, <pc-usb-ip>:17021

Open the file with:  wireshark -X lua_script:tools/wireshark/fart.lua FILE.pcap
"""
import argparse
import select
import signal
import socket
import struct
import sys
import time

FART_PORT = 17017
HDR = struct.Struct("<4sBBBBHHHHIIQQQffff")   # 64 bytes, little-endian
FRAME_TYPES = {0: "DATA", 1: "ACK", 2: "RTS", 3: "CTS", 4: "HELLO", 5: "BEACON",
               6: "JOIN", 7: "ACCEPT", 8: "LEAVE", 13: "REJECT"}


def parse(d):
    """The pseudo-header as a dict, or None if d is not a monitor record."""
    if len(d) < HDR.size or d[:4] != b"FART":
        return None
    (_, ver, hlen, direction, phy, flags, station, mlen, _, seq, rate, start, end, t_ns,
     rssi, snr, evm, cfo) = HDR.unpack_from(d)
    if hlen < HDR.size or len(d) < hlen + mlen:
        return None
    mpdu = d[hlen:hlen + mlen]
    return {"version": ver, "dir": "TX" if direction else "RX", "phy_id": phy,
            "flags": flags, "crc_ok": flags & 1, "station": station, "mpdu_len": mlen,
            "record_seq": seq, "sample_rate": rate, "start": start, "end": end,
            "time_ns": t_ns, "rssi_db": rssi, "snr_db": snr, "evm_db": evm, "cfo_hz": cfo,
            "mpdu": mpdu}


def csum(b):
    if len(b) % 2:
        b += b"\0"
    s = sum(struct.unpack("!%dH" % (len(b) // 2), b))
    while s >> 16:
        s = (s & 0xffff) + (s >> 16)
    return ~s & 0xffff


def packet(payload, src_ip, src_port):
    """Ethernet + IPv4 + UDP around one datagram."""
    udp = struct.pack("!HHHH", src_port, FART_PORT, 8 + len(payload), 0) + payload
    ip = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(udp), 0, 0, 64, 17, 0,
                     socket.inet_aton(src_ip), socket.inet_aton("127.0.0.1"))
    ip = ip[:10] + struct.pack("!H", csum(ip)) + ip[12:]
    return b"\0" * 6 + b"\0" * 6 + b"\x08\x00" + ip + udp


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-p", "--port", type=int, action="append")
    ap.add_argument("-o", "--out", required=True)
    ap.add_argument("-t", "--time", type=float, default=0)
    ap.add_argument("--csv")
    a = ap.parse_args()
    ports = a.port or [FART_PORT]
    socks = []
    for p in ports:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 20)
        s.bind(("0.0.0.0", p))
        socks.append(s)
    stop = []
    for sig in (signal.SIGINT, signal.SIGTERM):
        signal.signal(sig, lambda *_: stop.append(1))
    out = open(a.out, "wb")
    # pcap global header: microseconds, LINKTYPE_ETHERNET
    out.write(struct.pack("<IHHiIII", 0xa1b2c3d4, 2, 4, 0, 0, 65535, 1))
    csv = open(a.csv, "w") if a.csv else None
    if csv:
        csv.write("host_time,port,src,dir,station,phy_id,crc_ok,record_seq,sample_rate,"
                  "start,end,time_ns,rssi_db,snr_db,evm_db,cfo_hz,mpdu_len,type,mpdu_head\n")
    t_end = time.time() + a.time if a.time else None
    n = bad = 0
    while not stop and (t_end is None or time.time() < t_end):
        try:
            ready, _, _ = select.select(socks, [], [], 0.2)
        except InterruptedError:
            continue
        for s in ready:
            d, (src, _) = s.recvfrom(65535)
            now = time.time()
            port = s.getsockname()[1]
            pkt = packet(d, src, port)
            out.write(struct.pack("<IIII", int(now), int(now % 1 * 1e6), len(pkt), len(pkt)))
            out.write(pkt)
            n += 1
            r = parse(d)
            if r is None:
                bad += 1
                continue
            if csv:
                m = r["mpdu"]
                ftype = FRAME_TYPES.get(m[0] & 0x1f, str(m[0] & 0x1f)) if m else ""
                csv.write("%.6f,%d,%s,%s,0x%04x,%d,%d,%d,%d,%d,%d,%d,%.2f,%.2f,%.2f,%.1f,%d,"
                          "%s,%s\n" % (now, port, src, r["dir"], r["station"], r["phy_id"],
                                       r["crc_ok"], r["record_seq"], r["sample_rate"],
                                       r["start"], r["end"], r["time_ns"], r["rssi_db"],
                                       r["snr_db"], r["evm_db"], r["cfo_hz"], r["mpdu_len"],
                                       ftype, m[:16].hex()))
    out.close()
    if csv:
        csv.close()
    print("%d datagrams (%d not monitor records) -> %s" % (n, bad, a.out), file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
