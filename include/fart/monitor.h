/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * MAC monitor: UDP export of every MPDU for Wireshark.
 *
 * The TUN interface radio0 carries IP datagrams only, so a capture on
 * radio0 shows no MAC frames. The monitor sends a copy of each MPDU that
 * the station transmits or receives (also frames with a bad CRC) to a
 * UDP port. Wireshark captures the datagrams on the interface that
 * carries them (`lo`, or the USB Ethernet link of a handheld) and the
 * dissector tools/wireshark/fart.lua decodes them.
 *
 * One record = one UDP datagram:
 *
 *   FART pseudo-header (FART_MON_HDR_LEN bytes) + MPDU (exactly the
 *   bytes of the PHY payload, as on air)
 *
 * Pseudo-header, version 1, all fields little-endian:
 *
 *   off len field
 *    0   4  magic        "FART" (0x46 0x41 0x52 0x54)
 *    4   1  version      FART_MON_VERSION (1)
 *    5   1  hdr_len      length of this header in bytes (64). A reader
 *                        skips hdr_len bytes to find the MPDU, so later
 *                        versions can append fields.
 *    6   1  direction    0 = RX, 1 = TX
 *    7   1  phy_id       PHY profile id (fart_phy_rx_meta.phy_id),
 *                        0 = not known
 *    8   2  flags        FART_MON_F_*
 *   10   2  station      node address of the station that made the
 *                        record (receiver for RX, sender for TX)
 *   12   2  mpdu_len     length of the MPDU that follows
 *   14   1  auth         RX: what the signature check of the station
 *                        said about the frame (enum fart_mac_rx_auth in
 *                        fart/mac.h): 0 not checked, 1 verified,
 *                        2 unknown key, 3 key heard and not verified,
 *                        4 bad signature, 5 denied key, 6 replay,
 *                        7 clock, 8 not signed. TX: 0
 *   15   1  reserved     0
 *   16   4  record_seq   counter of the records of this monitor, from 0.
 *                        A gap shows a lost datagram.
 *   20   4  sample_rate  samples per second of the sample index
 *   24   8  start        sample index of the first sample of the burst
 *   32   8  end          sample index just after the last sample
 *   40   8  time_ns      sender clock, ns since 1970-01-01 UTC (wall
 *                        clock); with FART_MON_F_SIM: simulated time
 *                        from the start of the simulation
 *   48   4  rssi_db      float32, dBFS            (NaN = not measured)
 *   52   4  snr_db       float32, dB              (NaN = not measured)
 *   56   4  evm_db       float32, dB              (NaN = not measured)
 *   60   4  cfo_hz       float32, Hz              (NaN = not measured)
 *
 * The capture timestamp of the datagram is the wall clock of the
 * capturing host. The sample index is the exact radio time.
 *
 * The monitor is best effort: the socket is non-blocking, a datagram
 * that does not fit in the socket buffer is dropped and counted. It
 * never blocks or slows the radio loop. Only fart_monitor_open_udp()
 * can block (name resolution); call it at start.
 */
#ifndef FART_MONITOR_H
#define FART_MONITOR_H

#include <stddef.h>
#include <stdint.h>

#include "fart/iq.h"

/* Default UDP port of the monitor and of the Wireshark dissector. It is
 * not in the IANA list of well-known services in /etc/services and it is
 * not the GSMTAP port (4729). */
#define FART_MON_DEFAULT_PORT 17017u

#define FART_MON_MAGIC     "FART"
#define FART_MON_VERSION   1u
#define FART_MON_HDR_LEN   64u
/* Largest MPDU in one record. */
#define FART_MON_MPDU_MAX  4096u

enum fart_monitor_dir {
    FART_MON_RX = 0,
    FART_MON_TX = 1,
};

/* Flags in the pseudo-header. A measurement without its VALID bit is
 * NaN in the record. */
#define FART_MON_F_CRC_OK     0x0001u /* RX: payload CRC good; TX: always */
#define FART_MON_F_RSSI_VALID 0x0002u
#define FART_MON_F_SNR_VALID  0x0004u
#define FART_MON_F_EVM_VALID  0x0008u
#define FART_MON_F_CFO_VALID  0x0010u
#define FART_MON_F_START_EST  0x0020u /* RX: start is an estimate          */
#define FART_MON_F_SIM        0x0040u /* frame-level simulator: no samples,
                                         no measurements, simulated time.
                                         The bytes of a bad-CRC frame are
                                         the bytes that were sent, because
                                         the simulator has no bit errors. */

/* What the PHY knows about one burst. Fields that are NaN are sent as
 * NaN and their VALID flag is cleared, whatever `flags` says. */
struct fart_monitor_meta {
    uint16_t flags;          /* FART_MON_F_CRC_OK, _START_EST, _SIM      */
    uint16_t station;        /* own node address                         */
    uint8_t  phy_id;
    uint32_t sample_rate;
    fart_sample_t start, end;
    uint64_t time_ns;        /* 0 = take the wall clock now              */
    float    rssi_db, snr_db, evm_db, cfo_hz;
    uint8_t  auth;           /* RX: enum fart_mac_rx_auth                */
};

typedef struct fart_monitor fart_monitor_t;

struct fart_monitor_stats {
    uint64_t sent;           /* datagrams handed to the kernel           */
    uint64_t dropped;        /* socket buffer full or send error         */
    uint64_t too_long;       /* MPDU longer than FART_MON_MPDU_MAX       */
};

/* Encode one record (pseudo-header + MPDU) into buf. Pure function.
 * Returns the record length, or 0 if `cap` is too small or the MPDU is
 * longer than FART_MON_MPDU_MAX. */
size_t fart_monitor_encode(uint8_t *buf, size_t cap, enum fart_monitor_dir dir,
                           const struct fart_monitor_meta *meta,
                           uint32_t record_seq, const uint8_t *mpdu,
                           size_t len);

/* Parse "host:port", "[ipv6]:port", "host" or ":port". A missing host is
 * 127.0.0.1, a missing port is FART_MON_DEFAULT_PORT. Returns 0, or -1
 * for a bad string or a host longer than host_cap - 1. */
int fart_monitor_parse_addr(const char *s, char *host, size_t host_cap,
                            uint16_t *port);

/* Open a UDP monitor to host:port (name or numeric address, IPv4 or
 * IPv6). Returns NULL and sets errno on error. */
fart_monitor_t *fart_monitor_open_udp(const char *host, uint16_t port);

/* Send one record. Never blocks. Returns 0, or -1 if the record was
 * dropped (counted in the stats). No listener on the far end is not an
 * error: UDP has no connection. */
int fart_monitor_frame(fart_monitor_t *mon, enum fart_monitor_dir dir,
                       const struct fart_monitor_meta *meta,
                       const uint8_t *mpdu, size_t len);

void fart_monitor_get_stats(const fart_monitor_t *mon,
                            struct fart_monitor_stats *st);

/* Close the socket and free the monitor. NULL is allowed. */
void fart_monitor_close(fart_monitor_t *mon);

#endif /* FART_MONITOR_H */
