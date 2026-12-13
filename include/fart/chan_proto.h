/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Wire protocol between a station (fartd) and the virtual RF medium
 * (fart-channeld). This protocol is a test tool only. It never goes on air.
 *
 * Transport: Unix domain socket, SOCK_SEQPACKET, filesystem path (not the
 * abstract namespace, because abstract sockets belong to a network
 * namespace and the stations run in different namespaces).
 * One message = one datagram. All fields are little-endian.
 *
 * Time model: lockstep. The medium is the clock master. The medium moves
 * in blocks of block_len samples (from WELCOME). Block k covers the
 * medium sample indices [k * block_len, (k + 1) * block_len).
 *
 *   medium  -> station : RX_BLOCK(k)   samples that arrive in block k
 *   station -> medium  : TX_BLOCK(k)   samples the station sends in block k
 *
 * The medium sends RX_BLOCK(k) to all stations, then waits for TX_BLOCK(k)
 * from every station. It then mixes all TX_BLOCK(k) through the channel
 * model into RX_BLOCK(k+1). So the air adds one block of latency.
 * A station that transmitted in block k receives zeros in RX_BLOCK(k+1)
 * (half-duplex: the T/R switch is on TX). The RX_BLOCK carries the flag
 * FART_CHAN_F_RX_BLANKED in that case, and count = 0 (no samples follow;
 * the receiver treats the block as block_len zeros).
 *
 * TX_BLOCK(k) carries the same sample_index as RX_BLOCK(k). A station
 * sends exactly one TX_BLOCK for each RX_BLOCK, and only after it got
 * that RX_BLOCK.
 *
 * Equivalent causal view of the same numbers: the samples of TX_BLOCK(k)
 * are on air in the interval of RX_BLOCK(k+1), i.e. from sample index
 * (k+1) * block_len, right after the end of RX_BLOCK(k). Propagation is
 * zero (plus an optional link delay); the one block is the transmit
 * latency of the station. For the MAC, a burst keyed in the answer to
 * RX_BLOCK(k) starts on air at "now" = end of RX_BLOCK(k) (fart/mac.h).
 *
 * Join: the station connects and sends HELLO. The medium answers with
 * WELCOME. start_index is the sample_index of the first RX_BLOCK that the
 * station will get. A station can join or leave at any block; the others
 * do not stop. A station that closes the socket or sends BYE is removed.
 *
 * Pacing: in real-time mode the medium sends one block every
 * block_len / sample_rate seconds. In free-run mode it goes as fast as
 * the slowest station answers. The stations do not know the mode; they
 * only follow sample_index.
 *
 * The medium never tells a station about collisions, other stations or
 * the "truth". The station decides only from its RX samples.
 */
#ifndef FART_CHAN_PROTO_H
#define FART_CHAN_PROTO_H

#include <stdint.h>

#define FART_CHAN_MAGIC   0x54524146u /* "FART" */
#define FART_CHAN_VERSION 1u

/* Largest block_len the medium accepts. 16384 CF32 samples = 128 KiB,
 * which fits in the default Unix socket send buffer of Linux. */
#define FART_CHAN_MAX_BLOCK_LEN 16384u

enum fart_chan_msg_type {
    FART_CHAN_HELLO    = 1, /* station -> medium, first message           */
    FART_CHAN_WELCOME  = 2, /* medium -> station, answer to HELLO          */
    FART_CHAN_RX_BLOCK = 3, /* medium -> station                           */
    FART_CHAN_TX_BLOCK = 4, /* station -> medium                           */
    FART_CHAN_BYE      = 5, /* both directions, clean close                */
};

/* Flags in fart_chan_hdr.flags */
#define FART_CHAN_F_TX_ACTIVE  0x0001u /* TX_BLOCK: transmitter on, samples follow */
#define FART_CHAN_F_RX_BLANKED 0x0002u /* RX_BLOCK: station was in TX, RX is muted */

/*
 * BYE reason, in fart_chan_hdr.flags of a BYE message (count = 0, no
 * payload). A medium can send BYE instead of WELCOME to refuse a HELLO.
 */
enum fart_chan_bye_reason {
    FART_CHAN_BYE_NORMAL    = 0, /* clean close                              */
    FART_CHAN_BYE_FULL      = 1, /* medium has no free station slot          */
    FART_CHAN_BYE_NAME      = 2, /* station name empty, invalid or in use    */
    FART_CHAN_BYE_PROTOCOL  = 3, /* bad message, bad sample_index, bad size  */
    FART_CHAN_BYE_TIMEOUT   = 4, /* station did not answer in time           */
    FART_CHAN_BYE_SHUTDOWN  = 5, /* medium stops                             */
};

struct fart_chan_hdr {
    uint32_t magic;        /* FART_CHAN_MAGIC                          */
    uint16_t version;      /* FART_CHAN_VERSION                        */
    uint16_t type;         /* enum fart_chan_msg_type                  */
    uint32_t flags;
    uint32_t count;        /* number of complex samples after header   */
    uint64_t sample_index; /* index of the first sample in this block  */
} __attribute__((packed));

/* HELLO payload (after header, count = 0). */
struct fart_chan_hello {
    char name[32];         /* station name from its config, NUL padded */
} __attribute__((packed));

/* WELCOME payload (after header, count = 0). */
struct fart_chan_welcome {
    uint32_t station_id;   /* index the medium uses in its link matrix  */
    uint32_t sample_rate;  /* complex samples per second                */
    uint32_t block_len;    /* samples per RX/TX block                   */
    uint32_t reserved;
    uint64_t start_index;  /* sample_index of the first RX_BLOCK        */
} __attribute__((packed));

/*
 * RX_BLOCK / TX_BLOCK payload: `count` complex samples, interleaved
 * float32 I, float32 Q. A TX_BLOCK without FART_CHAN_F_TX_ACTIVE has
 * count = 0 (receiver only). A TX_BLOCK with FART_CHAN_F_TX_ACTIVE has
 * count = block_len. An RX_BLOCK has count = block_len, or count = 0
 * with FART_CHAN_F_RX_BLANKED.
 *
 * Full scale is |x| = 1.0 (0 dBFS). The medium does not clip.
 */

#endif /* FART_CHAN_PROTO_H */
