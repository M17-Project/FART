/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * FART MAC: distributed CSMA/CA with immediate ACK, stop-and-wait ARQ,
 * fragmentation, optional RTS/CTS and HELLO discovery.
 *
 * The MAC is a pure state machine. It does no I/O and reads no clock.
 * Time is the sample index that the daemon gives to fart_mac_tick(),
 * fart_mac_rx() and fart_mac_tx_done().
 *
 * ---------------------------------------------------------------------
 * Timing model
 * ---------------------------------------------------------------------
 * The MAC sees the medium once per block (tick). A burst that the MAC
 * starts in the tick at time T is on air from T. Other stations see it
 * in their next block, this is in the tick at T + T_B on the virtual
 * medium. Real hardware adds the T/R switch time and the latency of the
 * TX and RX sample pipelines; the sum is the turnaround time T_ta.
 *
 *   T_B   block length (tick period)
 *   T_ta  turnaround_us  (0 on the virtual medium)
 *   T_rx  phy_rx_latency_us: time from the burst end to fart_mac_rx(),
 *         beyond the block that holds the burst end
 *   T_cca cca_latency_us: time from the first sample of a burst at a
 *         receiver to the tick that reports the medium busy, beyond the
 *         block that holds that sample (0 for a detector that needs no
 *         full block)
 *
 *   slot  = T_B + T_ta + T_cca         rounded up to whole blocks
 *           A burst started in one slot is visible to all other
 *           stations at the start of the next slot.
 *   SIFS  = T_ta                       The sender of a frame is back in
 *           receive after this time. A response starts in the first
 *           tick at or after frame end + SIFS.
 *   G     = SIFS + T_rx + T_ta + T_B   Longest time from a frame end to
 *           the start of the response, seen at a third station.
 *   PIFS  = SIFS + T_rx + T_B          The time in which a response is
 *           decided. Reserved for the access point (priority access).
 *   DIFS  = PIFS + slot                rounded up to whole blocks
 *           One slot longer, so a response (and later the access
 *           point) is visible before new traffic may start.
 *           SIFS < PIFS < DIFS as in IEEE 802.11, with our values.
 *   ACK timeout = G + A_ack + T_rx + T_B + slot   rounded up to blocks
 *           A retransmission of at least FART_MAC_HARQ_MIN_LEN bytes
 *           to a receiver with FART_CAP_HARQ waits H =
 *           harq_rx_latency_us longer, because the receiver may combine
 *           it with an earlier copy and answer later. The
 *           BLOCK_ACK timeout of an aggregate grows by H for each such
 *           MPDU in it, up to harq_rx_combines times: the receiver decodes
 *           the MPDUs as they come and most retransmissions need no
 *           combination, so more of them do not make the answer later.
 *           The duration fields of these frames grow by the
 *           same time, so that a third station keeps the medium free
 *           for the late answer. A first transmission is not combined
 *           and keeps its timing.
 *   CTS timeout = G + A_cts + T_rx + T_B + slot   rounded up to blocks
 *   EIFS  = ACK timeout                Used after a burst with a bad
 *           CRC. The stations that heard a collision and the stations
 *           that made it then start their backoff at the same time.
 *
 * A_ack and A_cts are the airtimes of the ACK and CTS frames, from the
 * PHY. No value is a copy of an IEEE 802.11 number.
 *
 * ---------------------------------------------------------------------
 * Channel access
 * ---------------------------------------------------------------------
 * busy_until is the last time the medium was busy: a tick with carrier
 * sense, the end of a received burst, the end of our burst plus T_ta
 * (the time at which the other stations see that end in their receive
 * samples, so that all stations count DIFS and the slots from the same
 * moment on air). nav_until
 * is the virtual carrier sense from the duration fields.
 *
 *   t_free = max(max(busy_until, nav_until) + DIFS, eifs_until)
 *
 * The slots of an idle period count from t_free. There are two ways to
 * choose a slot (fart_mac_config.access).
 *
 * Random access (FART_MAC_ACCESS_RANDOM), as in IEEE 802.11. The backoff
 * counter goes down by one for each full slot after t_free. It is
 * frozen while the medium is busy. When the counter is 0 and a frame
 * waits, the MAC sends. After each own frame exchange (good or bad) the
 * MAC draws a new backoff from [0, CW]. CW doubles after each failure
 * up to cw_max and returns to cw_min after a success or a drop.
 *
 * Ordered access (FART_MAC_ACCESS_ORDER, the default). On a link of a
 * few stations the random backoff costs more time than the frames: its
 * mean is half of the window, and two stations that draw the same slot
 * lose a whole aggregate. The ordered access gives each active station
 * its own slot, so that the stations that hear each other do not
 * collide and do not wait for slots that nobody uses.
 *
 *   exchange  the frames of one access: DATA or an aggregate, RTS, CTS,
 *             BLOCK_ACK_REQ, the answers, and the aggregate of a
 *             reverse grant. Its initiator is the sender of the first
 *             frame. A station that hears only the answers takes their
 *             destination (the destination of the first BLOCK_ACK or
 *             of a DATA frame with FART_FF_RDG).
 *   last      the last frame of an exchange: an ACK or BLOCK_ACK with
 *   frame     the duration 0, a broadcast, a management frame. Nothing
 *             is due after it, so the idle time before the slots is
 *             XIFS, not DIFS:
 *               t_free = end of the last frame + XIFS
 *               XIFS = max(T_rx + T_B, T_ta + T_cca + 2 T_B)   whole blocks
 *             After T_rx + T_B every station has decoded the frame and
 *             knows that it was the last one. The aggregate of a
 *             reverse grant starts T_B after its BLOCK_ACK and is seen
 *             T_ta + T_cca + T_B later. After any other frame, a bad frame or
 *             plain carrier the rule above with DIFS and EIFS holds.
 *             The carrier sense knows the end of a burst only to a
 *             block, and it can report the block behind that end as
 *             busy too: the transmitter of the sender stays keyed for
 *             a moment and its filters ring. The PHY can hand the
 *             frame over before that. A busy tick about a block that
 *             began less than T_B after the end of the last frame
 *             therefore belongs to that frame and keeps XIFS. Else
 *             the station would count DIFS from its carrier sense and
 *             the other stations XIFS from the frame, with slots that
 *             lie between each other.
 *   active    a station is active (in the order) after an exchange
 *             that it started: for three times the interval between
 *             its last two exchanges, at least access_active_ms and at
 *             most ten times that. A round of saturated stations on a
 *             slow profile takes seconds, and a station must keep its
 *             slot over it. A station counts itself only after an
 *             exchange that ended with its last frame, because only
 *             then the others count it too. A station that heard an
 *             exchange without its last frame counts the initiator
 *             only if it does not hear the station that answers, so it
 *             may have missed that frame. Management frames do not
 *             count.
 *   slots     with N active stations a round has N + 1 slots. The
 *             active stations take N of them in the order of their
 *             node addresses, starting behind the initiator of the
 *             last exchange, which comes last: a round robin. The
 *             remaining slot is the open slot. It is the first slot
 *             after one exchange in access_open (by a hash of the
 *             sequence number in the last frame, which every station
 *             reads) and
 *             after a period that did not end with a last frame, else
 *             it is the last slot. So a new station gets in while the
 *             active ones are saturated, and the active ones lose one
 *             slot in access_open exchanges. The round repeats while
 *             the medium stays idle. A frame starts only in the first
 *             tick of its slot.
 *   own slot  the frames of an active station. A new frame has no
 *             backoff.
 *   open slot the frames of a station that is not active. On a medium
 *             that is idle already the frame goes in the next open
 *             slot. After a busy medium, and always for JOIN and LEAVE
 *             (several stations send them for one reason and no answer
 *             shows a collision), the station first lets a random
 *             number of its turns pass: 0 to 3, or 0 to 7 for a
 *             management frame. With no active station at all every
 *             slot is open and a frame on an idle medium goes out at
 *             once.
 *   failure   the station lets a random number of its turns pass, in
 *             its own slot or in the open slot: 0 or 1 after the first
 *             failure of a frame, then 0 to 3 and so on, at most 0 to 7
 *             (or the turns of 31 slots, if that is more). A frame
 *             that fails twice in the own slot, where no other station
 *             sends, has met a station that this one does not hear, or
 *             one with another view of the order. From then on its
 *             repetitions take a random backoff over all slots, as in
 *             the random access, from a window of 15 slots that
 *             doubles, and each idle period counts for one slot at
 *             least. For the activity time after such a frame one
 *             failure in the own slot is enough. Slots in an order do
 *             not help between two stations that do not hear each
 *             other.
 *   classes   with FART_MAC_F_QOS a best effort frame starts one round
 *             later than a control or interactive frame, a bulk frame
 *             two rounds later.
 *
 * Two stations with different views (one missed a frame) can take the
 * same slot. They collide once, and the repetition rules above separate
 * them. Nothing in the order is sent on air.
 *
 * ---------------------------------------------------------------------
 * Hotspot mode and signed control frames
 * ---------------------------------------------------------------------
 * A station is a peer, a client or a hotspot (fart_mac_config.role).
 * The management frames HELLO, BEACON, LEAVE, JOIN, ACCEPT and REJECT
 * can carry a signature (AUTH TLV, see mac_frame.h). The MAC builds the
 * signed bytes and calls ops->sign / ops->verify; it has no key and no
 * cryptographic code.
 *
 *   hotspot   sends BEACON in place of HELLO. The BEACON has a random
 *             challenge that changes every challenge lifetime. Answers
 *             each JOIN with ACCEPT (addresses, lease) or REJECT.
 *             In the beacon modes SILENT and SILENT_ID the periodic
 *             BEACON runs only while a client is present; a probe gets
 *             one BEACON as the answer (section "silent hotspot").
 *   client    SCAN -> (network chosen) -> JOINING -> (ACCEPT) ->
 *             ASSOCIATED, renews at half of the lease. REJECT -> REJECTED
 *             -> wait -> JOINING, or SCAN when another network is there.
 *             Lease over, hotspot restarted or gone -> SCAN. The choice
 *             is in the section "client: choice of the network".
 *             In SCAN, and while it hears nothing of its hotspot, its
 *             HELLO frames are probes (FART_CAP_SCAN) with a growing
 *             interval.
 *
 * Replay protection: each signed frame has a counter that only grows
 * for one key; the JOIN repeats the challenge of a recent BEACON; the
 * ACCEPT and the REJECT repeat the nonce of the JOIN.
 *
 * Partners (section "Roles" of mac_frame.h): DATA, CODED, RTS and
 * BLOCK_ACK_REQ are taken only from a partner (partner_of()), and an
 * MSDU for a known station that is not a partner is refused. The IP
 * adapter hears of a neighbour (ops->neighbour) only while it is a
 * partner, and gets the NULL call of a LEAVE when it stops being one.
 * Every station still keeps every neighbour, for the address conflicts,
 * the broadcast profile and the operator.
 *
 * ---------------------------------------------------------------------
 * Queues, aggregation and block acknowledgement
 * ---------------------------------------------------------------------
 * Each destination has its own queue and its own sequence numbers; the
 * queues are served in turn. A destination that does not answer costs
 * its own turns only.
 *
 * An aggregate is a row of DATA frames to one receiver, each in its own
 * burst (the PHY gives each one a CRC), with at most one block between
 * two bursts and no ACK. The last frame asks for a BLOCK_ACK. The MAC
 * aggregates towards a station that announced FART_CAP_BLOCK_ACK, and
 * only MSDUs that need no fragmentation.
 *
 *   sender    window of FART_MAC_BA_WINDOW sequence numbers from the
 *             oldest MSDU without acknowledgement. An aggregate has the
 *             MSDUs that are missing first, then new ones, in the order
 *             of the sequence numbers. The BLOCK_ACK says which MSDUs
 *             arrived; the others go again in the next aggregate.
 *             No BLOCK_ACK from a receiver with FART_CAP_HARQ: the next
 *             access sends the MPDUs of the window again, and every
 *             copy differs from the first one only in the bits of
 *             fart_mac_harq_mask(), so the receiver can combine them.
 *             No BLOCK_ACK from another receiver: the next access
 *             starts with BLOCK_ACK_REQ, its answer is used, and the
 *             aggregate follows after SIFS.
 *             A queue out of step with its receiver (before the first
 *             frame to it, after the window was given up, after a DATA
 *             frame with its own ACK was given up, after a BLOCK_ACK
 *             that names a window that is not ours) sends its first
 *             MSDU alone, as a DATA frame with its own ACK. The receiver
 *             moves its window behind that frame, and the ACK puts the
 *             queue in step. So the data itself, which a receiver with
 *             Chase combining can combine, opens the window, and no
 *             short control frame stands in its way.
 *             One MSDU of the window given up: towards a receiver with
 *             FART_CAP_HARQ the next MSDU goes alone in the same way,
 *             towards another receiver the next aggregate starts with
 *             BLOCK_ACK_REQ. With an empty queue BLOCK_ACK_REQ goes
 *             alone, because the receiver may hold later MSDUs that
 *             would wait for agg_reorder_ms.
 *   receiver  delivers in the order of the sequence numbers. An MSDU
 *             behind a missing one waits, at most agg_reorder_ms, or
 *             until the sender moves its window (BLOCK_ACK_REQ, a DATA
 *             frame with its own ACK, or a sequence number that is
 *             beyond the window). A DATA frame with its own ACK starts
 *             the window of its sender, so that an MPDU of the next
 *             aggregate that is lost is reported as missing.
 *
 * These rules work between a station with Chase combining and one
 * without it, in both directions: the order of the frames changes, the
 * frames do not, and the sender decides by FART_CAP_HARQ of the
 * receiver alone. A station without combining does nothing different.
 *
 * Duration field: each frame of an aggregate reserves the rest of the
 * aggregate and the BLOCK_ACK.
 *
 * ---------------------------------------------------------------------
 * Traffic classes (FART_MAC_F_QOS)
 * ---------------------------------------------------------------------
 * The caller gives each MSDU a class (enum fart_mac_class). The MAC does
 * not look at the content, because fartd classifies the MSDUs before it
 * passes them on (src/net/qos.c).
 *
 *   order     inside the queue of a destination the MAC puts a new MSDU
 *             behind the MSDUs of the acknowledgement window, in the
 *             order of the classes and FIFO within a class. An aggregate
 *             starts at the head of the queue, so an interactive MSDU is
 *             sent first in the next one.
 *   choice    the queue with the highest class at its head goes first;
 *             between queues of the same class the one that used the
 *             least airtime in the last seconds (airtime fairness of a
 *             hotspot with clients at different rates). Strict
 *             priority. The MAC measures the airtime share of the
 *             control and interactive classes and of all its DATA
 *             frames, and whether other traffic waits: an MSDU of a
 *             lower class longer than the CoDel target, one that was
 *             refused or dropped in the last seconds, or another
 *             station that starts exchanges (fart_mac_qos_get()). With
 *             these the caller moves whole flows between interactive
 *             and best effort: the MAC does not know the flows, and a
 *             demotion of single MSDUs would let the later MSDUs of a
 *             flow overtake the earlier ones. The MSDUs carry numbers
 *             in the order of fart_mac_send(), so that the caller
 *             knows when the last best effort MSDU of a flow has left.
 *   access    control and interactive jobs draw their backoff from at
 *             most 4 and 8 slots, bulk jobs wait two slots more
 *             (src/mac/qos.c). A job of a lower class that waits for
 *             the medium gives way to a new MSDU of a higher class.
 *   AQM       CoDel (RFC 8289) on all classes but control, per
 *             destination. Target: one exchange of the longest
 *             MPDU (DIFS, the MPDU, the response gap and the
 *             BLOCK_ACK), interval 4 x target. On a slow link the
 *             target of 5 ms of the Internet would drop every packet.
 *             No drop while at most one aggregate waits behind.
 *   full      a full queue drops the newest MSDU of a lower class for
 *             a new one of a higher class.
 *   aggregate for 250 ms after an interactive MSDU was queued (a game
 *             sends more often), the MSDUs of the lower classes fill an
 *             aggregate only up to 100 ms, so that the next interactive
 *             MSDU does not wait for a whole aggregate of bulk data.
 *             Interactive MSDUs fit up to agg_max_airtime_us, the
 *             first MSDU of a lower class up to max_burst_us, so a slow
 *             profile still carries the game and the lower classes
 *             never starve.
 *
 * ---------------------------------------------------------------------
 * Reverse direction grant (FART_MAC_F_RDG)
 * ---------------------------------------------------------------------
 * A station that answers an aggregate with BLOCK_ACK and has MSDUs for
 * the sender sends its own aggregate one block after the BLOCK_ACK,
 * without DIFS and backoff. The sender answers it with BLOCK_ACK as
 * usual. One access then carries traffic both ways: for a game or for
 * TCP and its ACKs that saves the DIFS and the backoff of every second
 * access. Conditions: the sender announced FART_CAP_RDG, our window
 * with it is in step (no BLOCK_ACK_REQ due), and our own job waits for
 * the medium or there is none. The gap of one block is shorter than
 * SIFS, so no third station can start in it.
 *
 * An aggregate that came in a grant (flag FART_FF_RDG) can be answered
 * with another grant, so two stations with traffic both ways pass the
 * medium back and forth without the idle time and the slots between
 * their accesses. This is done only while no third station is active
 * (see "Channel access") and no third station took part in an exchange
 * in the last two activity times, because that station would wait for
 * its slot. The second condition counts the answering station of every
 * exchange too. A station that receives a TCP flow sends its TCP ACKs
 * in grants and never starts an exchange, so the order does not count
 * it. With the flows A->B and B->C, A and B then chained grants inside
 * the accesses of A, and B got a sixth of the medium for its flow to C.
 * The chain ends when one side has nothing to send, or when the
 * exchange is rdg_chain_ms old at the moment a station would grant
 * again: then a station that is new gets the open slot.
 *
 * Relay and COPE
 * ---------------------------------------------------------------------
 * See relay.h for the relay header and the idea; the section "Relay and
 * COPE" near the end of this file has the state machine.
 */
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fart/mac.h"
#include "mac_frame.h"
#include "mac_qos.h"
#include "rate.h"
#include "mac_harq.h"
#include "relay.h"

#define DEF_CW_MIN            FART_MAC_DEF_CW_MIN
#define DEF_CW_MAX            FART_MAC_DEF_CW_MAX
#define DEF_RETRY_LIMIT       FART_MAC_DEF_RETRY_LIMIT
#define DEF_HELLO_MS          FART_MAC_DEF_HELLO_MS
#define DEF_QUEUE_LIMIT       FART_MAC_DEF_QUEUE_LIMIT
#define DEF_MAX_BURST_US      FART_MAC_DEF_MAX_BURST_US
#define DEF_DUTY_WINDOW_MS    10000u
#define DEF_MSDU_LIFETIME_MS  10000u
#define DEDUP_WINDOW_MS       10000u
#define LEAVE_CW              15u    /* random access: window of a LEAVE */
#define MGMT_TURNS            7u     /* ordered access, open slot: window
                                        of a management frame, in turns  */
#define OPEN_TURNS            3u     /* and of a new DATA frame          */
#define ORDER_CW_SLOTS        15u    /* ordered access: first window in
                                        slots, after two failures in the
                                        own slot                         */
#define ORDER_CW_TURNS        7u     /* ordered access: largest window in
                                        turns of the open slot ...       */
#define ORDER_NO_ANSWER       15u    /* activity times without a completed
                                        exchange after which a station
                                        counts as one that gets no answer */
#define ORDER_DROPS_MAX       5u     /* ... doubled for each frame that a
                                        station outside the order gives
                                        up in a row, up to this often   */
#define ORDER_CW_TURN_SLOTS   31u    /* ... or this many slots, if more  */
#define HELLO_FIRST_MS        1000u  /* first HELLO in [0, 1 s)          */
#define HELLO_REPLY_MIN_MS    100u   /* answer to a new neighbour ...    */
#define HELLO_REPLY_MAX_MS    1000u  /* ... in this window               */
#define HOUSEKEEP_MS          250u
/* A LEAVE has no ACK, so it goes out this often, each copy after its
 * own random backoff: one collision does not lose it. */
#define LEAVE_COPIES          3u
/* Upper bound of a LEAVE frame for fart_mac_leave_time(): header,
 * callsign, ADDR, IPV4, CAPS, PHY_LIST, HELLO_INT and the AUTH TLV come
 * to about 150 bytes. */
#define LEAVE_LEN_MAX         160u
#define JOIN_JITTER_MS        500u   /* JOIN after a BEACON: [0, 0.5 s)  */
#define NET_COLLECT_MS        1500u  /* client: BEACONs collected before
                                        it chooses a network             */
#define NET_REJECT_HOLD_S     60u    /* a network that sent REJECT is
                                        skipped this long                */
#define ADDR_NOTICE_MAX       4u     /* ADDR_CONFLICT TLVs in one HELLO  */
#define ADDR_DEFEND_MIN_MS    2000u  /* between two early HELLOs that
                                        defend the own address           */
#define JOIN_RETRY_MIN_MS     1000u  /* no answer: wait 1, 2, 4 ... s    */
#define JOIN_RETRY_MAX_MS     60000u
#define REJECT_HOLD_MIN_MS    30000u /* after REJECT: 30, 60 ... s       */
#define REJECT_HOLD_MAX_MS    600000u
/* After REJECT with the reason unknown-key: this many JOINs at
 * REJECT_HOLD_MIN_MS before the hold time starts to double. */
#define UNKNOWN_KEY_TRIES     10u
/* Public key on request: KEY_REQUESTs for a new stranger, the pause
 * before one more, and the shortest time between two PUBKEYs of ours. */
#define STRANGER_ASKS         3u
#define STRANGER_ASK_AGAIN_MS 60000u
#define KEY_SHOW_GAP_MS       5000u
/* REJECT frames cost airtime and anybody can ask for one: at most
 * REJECT_BURST at once, then one per REJECT_REFILL_MS. */
#define REJECT_BURST          4
#define REJECT_REFILL_MS      2000u
/* "dtn://" + callsign (16) + "." + domain + "/" fits FART_DTN_EID_MAX */
#define DTN_DOMAIN_MAX        39u
#define MGMT_MIN_MPDU         160u   /* room for a signed JOIN           */

#define NEIGH_MAX   64
#define TXQ_MAX     16   /* destinations with a queue of their own   */
#define AGGRX_MAX   8    /* senders with a block acknowledgement window */
#define DEDUP_MAX   32
#define REASM_SLOTS 8
#define KEYS_MAX    64   /* replay state: last counter of each key */
#define RESPQ_MAX   8    /* ACCEPT / REJECT frames that wait        */

enum mac_state {
    ST_IDLE,      /* contention: wait for the medium, count the backoff */
    ST_TX,        /* our burst is on air                                */
    ST_WAIT_CTS,
    ST_WAIT_ACK,
    ST_WAIT_BA,   /* aggregate or BLOCK_ACK_REQ sent                    */
    ST_SIFS,      /* we hold the channel; next own frame at sifs_at     */
};

enum tx_what {
    TXW_NONE,
    TXW_RTS,
    TXW_DATA,     /* unicast DATA, ACK expected                         */
    TXW_BCAST,    /* broadcast DATA or HELLO, no ACK                    */
    TXW_RESP,     /* ACK, CTS or BLOCK_ACK                              */
    TXW_AGG,      /* DATA of an aggregate                               */
    TXW_BAR,      /* BLOCK_ACK_REQ                                      */
};

struct txmsdu {
    struct txmsdu *next;
    fart_addr_t dst;
    uint8_t  pt;
    size_t   len;
    fart_sample_t enq;
    /* block acknowledgement */
    uint16_t seq;
    bool     has_seq;  /* is in the window: has a sequence number       */
    bool     sent;     /* was on air at least once                      */
    bool     pending;  /* was on air since the last BLOCK_ACK           */
    uint8_t  done;     /* 1 = acknowledged, 2 = given up                */
    uint8_t  pos;      /* place in the aggregate it was sent in last    */
    uint8_t  retries;
    uint8_t  cls;      /* traffic class (FART_MAC_F_QOS)                */
    uint64_t n;        /* number in the order of fart_mac_send()        */
    struct fart_mac_harq_tx harq; /* RV of the transmissions (mac_harq.h) */
    uint8_t  data[];
};

/* Queue of one destination. The MSDUs of the window (has_seq) are at
 * the head, in the order of their sequence numbers. */
struct txq {
    bool used;
    fart_addr_t dst;
    struct txmsdu *head, *tail;
    uint16_t seq_next;
    bool sync;         /* the receiver knows our window                 */
    bool need_bar;     /* the next aggregate starts with BLOCK_ACK_REQ:
                          a BLOCK_ACK of a receiver without combining
                          was lost                                      */
    bool hole;         /* an MSDU of the window was given up, and the
                          receiver may hold later ones                  */
    uint8_t fails;     /* accesses without an answer, in a row          */
    fart_sample_t last;
    /* traffic classes */
    struct mac_qos_codel codel[FART_MAC_CLASSES];
    struct mac_qos_share air; /* airtime of the frames sent to dst      */
};

/* Receiver side of the block acknowledgement, one per sender. */
struct aggrx {
    bool used;
    fart_addr_t src;
    uint16_t win;      /* next sequence number to deliver               */
    uint64_t map;      /* bit k: the MSDU win + k is held               */
    fart_sample_t deadline; /* the held MSDUs wait until this time      */
    fart_sample_t last;
    struct {
        uint8_t  pt;
        uint16_t len;
        uint8_t *data;
    } held[FART_MAC_BA_WINDOW]; /* index: sequence number mod window    */
};

/* An ACCEPT or REJECT that the hotspot owes to a client. */
struct resp {
    uint8_t type;      /* FART_FT_ACCEPT or FART_FT_REJECT               */
    fart_addr_t dst;
    uint8_t nonce[FART_AUTH_NONCE_LEN];
    uint8_t reason;    /* REJECT                                         */
    uint8_t slot;      /* ACCEPT: index of the client slot               */
};

struct job {
    bool active;
    bool is_hello;     /* management frame: no MSDU, no ACK              */
    bool is_leave;
    uint8_t mtype;     /* frame type of the management frame             */
    struct resp resp;  /* ACCEPT / REJECT                                */
    bool need_bo;      /* new frame: decide between send-now and backoff */
    bool retry;        /* RETRY flag of the current MPDU                 */
    struct txmsdu *msdu;
    fart_addr_t dst;
    uint16_t seq;
    uint8_t  frag;
    size_t   off;      /* offset of the current fragment in the MSDU     */
    size_t   plen;     /* payload bytes of the current fragment          */
    uint8_t  retries;
    /* rate selection (see "rate selection" below) */
    uint8_t  prof;     /* PHY profile of the frames of this exchange;
                          0 = the profile of the station               */
    uint8_t  rk;       /* its index in the ladder, if rsel             */
    bool     rsel;     /* the profile comes from the rate selection    */
    bool     xprof;    /* the exchange in work has its profile         */
    bool     picked;   /* a selection was made for this MPDU           */
    struct fart_mac_harq_tx harq; /* of the current fragment            */
    /* aggregate: the MSDUs stay in the queue `q` */
    bool agg;
    bool bar;          /* the exchange starts with BLOCK_ACK_REQ         */
    bool resync;       /* a DATA frame that puts its queue in step       */
    bool replan;       /* choose the MSDUs again before the next frame   */
    struct txq *q;
    struct txmsdu *am[FART_MAC_BA_WINDOW];
    uint8_t an, ai;    /* MPDUs of the aggregate, the one in turn        */
    uint64_t aair;     /* airtime of the aggregate with its gaps         */
    uint8_t aretx;     /* its MPDUs that a receiver may combine (sent
                          before, at least FART_MAC_HARQ_MIN_LEN bytes)  */
    size_t abytes;     /* sum of the MPDU lengths                        */
    bool rdg;          /* sent in a reverse direction grant              */
    uint8_t cls;       /* traffic class of the job (backoff)             */
    /* COPE: a CODED frame with `msdu` for `dst` and `cx` for `cdst` */
    bool coded;
    struct txmsdu *cx;
    fart_addr_t cdst;
    uint16_t cseq;
    uint8_t cgot;      /* bit k: receiver k acknowledged                 */
};

struct neigh {
    bool used;
    struct fart_mac_neighbour n;
    uint32_t hello_int_ms; /* 0 = not known */
    /* node address: the claim of the last HELLO, and the claim of the
     * HELLO with another UID before it (two stations with one address
     * send their HELLOs in turn) */
    uint8_t aflags;
    fart_sample_t aflags_t; /* when that HELLO came */
    bool prev_ok;
    uint32_t uid_prev;
    uint8_t aflags_prev;
    fart_sample_t prev_t;
    uint32_t uid_keep;     /* which of the two keeps the address: decided
                              when the second UID showed up, with the
                              claims of that moment */
    bool notice_ok;        /* notice_t is valid */
    fart_sample_t notice_t; /* last ADDR_CONFLICT report for the address */
};

/* A station that started an exchange a short time ago (access order). */
#define ACT_MAX 16
struct act {
    bool used;
    fart_addr_t addr;
    fart_sample_t t;   /* end of its last exchange                     */
    uint64_t stay;     /* it counts for the order until t + stay       */
};

/* An ADDR_CONFLICT report that waits for the next HELLO. */
struct addr_notice {
    fart_addr_t addr;
    uint32_t uid;          /* the station that keeps the address */
};

/* Result of the signature check of one management frame. */
enum auth_result {
    AR_NONE,           /* no AUTH TLV, or the policy is "off"            */
    AR_UNKNOWN,        /* signed, key not known                          */
    AR_OK,             /* good signature of a known key, callsign fits   */
    AR_BAD,            /* bad signature, wrong callsign, broken TLV      */
    AR_DENIED,         /* good signature of a denied key                 */
    AR_REPLAY,         /* counter not above the last one of this key     */
    AR_STALE,          /* counter too far from our wall clock            */
};

struct auth_res {
    enum auth_result res;
    uint8_t  key_id[FART_AUTH_KEYID_LEN];
    bool     has_id;   /* key_id is the one of a well-formed AUTH TLV    */
    size_t   sig_off;  /* offset of its signature in the MPDU            */
    uint32_t kflags;   /* FART_MAC_KEY_F_* if res is AR_OK               */
    /* The callsign that the frame claims: its CALLSIGN TLV, and without
     * one its callsign field. Upper case. */
    char     callsign[FART_MAC_CALLSIGN_MAX + 1];
    /* Good signature of a verified key that claims another callsign
     * (res is AR_BAD): the callsign of the key. */
    char     key_callsign[FART_MAC_CALLSIGN_MAX + 1];
    bool     pin;      /* the frame broke a pin (pin_check()): drop it   */
    bool     bad_callsign; /* CALLSIGN TLV outside the callsign alphabet:
                              the frame is malformed                     */
};

/* A station in the list of strangers. */
struct stranger {
    bool used;
    struct fart_mac_stranger s;
    uint8_t req_left;      /* KEY_REQUESTs we still send for its key     */
    bool req_built;        /* its key id is in the HELLO in work         */
    fart_sample_t req_at;  /* our last KEY_REQUEST for it                */
};

struct keystate {
    bool used;
    uint8_t id[FART_AUTH_KEYID_LEN];
    uint64_t counter;
    fart_sample_t seen;
};

/* Hotspot: one client slot. The slot number k fixes the addresses of
 * the client: IPv4 first + k, IPv6 sub-prefix k + 1, ipn first + k. */
struct slot {
    bool used;         /* the slot belongs to `ident`                    */
    bool active;       /* the lease runs                                 */
    uint8_t auth;      /* enum fart_mac_auth_state                       */
    uint8_t ident[FART_AUTH_KEYID_LEN]; /* key id, or a hash of the
                                           callsign of a guest           */
    char callsign[FART_MAC_CALLSIGN_MAX + 1];
    fart_addr_t addr;
    uint32_t uid;      /* UID of the JOIN that holds the slot            */
    uint16_t granted;  /* FART_REQ_* bits                                */
    fart_sample_t lease_until, last;
};

/* Client: association state. */
struct client {
    struct fart_mac_assoc a;
    uint8_t hs_key[FART_AUTH_KEYID_LEN]; /* key of the hotspot, while
                                            a.hotspot_auth is VERIFIED   */
    uint32_t epoch;
    uint8_t chal[FART_AUTH_NONCE_LEN];
    bool chal_ok;
    fart_sample_t chal_until;   /* the challenge is fresh before this    */
    uint8_t nonce[FART_AUTH_NONCE_LEN];
    bool join_due;              /* a JOIN waits for the channel          */
    bool waiting;               /* JOIN sent, no answer yet              */
    bool renew_ev;              /* LEASE_RENEW event sent                */
    fart_sample_t join_at, reply_deadline, renew_at;
    uint32_t attempts;          /* JOINs without answer / REJECTs in row */
    bool hint_ok;               /* IPv4 address we had before            */
    uint8_t hint[4], hint_prefix;
    bool ipv4_assigned;         /* m->ipv4 comes from the hotspot        */
    /* choice of the network */
    bool want_any;              /* any network, else the name `want`     */
    char want[FART_NET_NAME_MAX + 1];
    bool collecting;            /* BEACONs are collected until ...       */
    fart_sample_t collect_until;
};

/* A network heard (section "client: choice of the network"). */
struct net {
    bool used;
    struct fart_mac_network n;
    uint8_t chal[FART_AUTH_NONCE_LEN];
    fart_sample_t chal_until;   /* the challenge is fresh before this    */
    fart_sample_t reject_until; /* skipped by the choice before this     */
};

/* Silent hotspot and client probing (section "silent hotspot"). */
struct wake {
    /* hotspot */
    uint8_t state;              /* enum fart_mac_hs_state                */
    uint8_t kind;               /* reason of the BEACON job in work      */
    bool bcn_sent;              /* last_bcn is valid                     */
    fart_sample_t last_bcn;     /* start of our last BEACON              */
    fart_sample_t reply_at;     /* an answer BEACON is due; NEVER = none */
    fart_sample_t id_at;        /* next identification BEACON (SILENT_ID) */
    fart_sample_t heard[FART_MAC_CLIENTS_MAX]; /* last frame of slot k    */
    /* client */
    unsigned probe_k;           /* probes sent since probing started     */
    bool probe_built;           /* the HELLO in work carries FART_CAP_SCAN */
    fart_sample_t hs_heard;     /* last frame of our hotspot             */
    struct fart_mac_wake st;    /* state and counters for the getter     */
};

struct dedup {
    bool valid;
    fart_addr_t src;
    uint16_t seqctl;
    fart_sample_t t;
};

struct reasm {
    bool used;
    bool bcast;
    fart_addr_t src;
    uint16_t seq;
    uint8_t next;
    size_t len;
    fart_sample_t deadline;
    uint8_t *buf;
};

struct fart_mac {
    struct fart_mac_config cfg;
    struct fart_mac_ops ops;
    void *user;
    char callsign[FART_MAC_CALLSIGN_MAX + 1];

    fart_addr_t addr;
    bool auto_addr;
    /* node address claim, see the "node address" section */
    bool addr_tent;             /* the claim is tentative                */
    bool addr_tent_run;         /* the first HELLO left: the time runs   */
    fart_sample_t addr_tent_until;
    bool conf_on;               /* a conflict we can not solve           */
    fart_sample_t conf_until;
    uint32_t conf_uid;
    char conf_callsign[FART_MAC_CALLSIGN_MAX + 1];
    fart_sample_t conf_last;
    bool defend_ok;             /* defend_t is valid                     */
    fart_sample_t defend_t;     /* last early HELLO for the address      */
    struct addr_notice notice[ADDR_NOTICE_MAX];
    unsigned n_notice, notice_built;
    bool tx_enable;
    bool id_sent;               /* the first HELLO went out              */
    bool leaving;               /* fart_mac_shutdown() was called        */
    bool shut;                  /* the LEAVE frames have left: silent    */
    uint8_t leave_left;         /* LEAVE copies still to send            */
    uint8_t bye_left;           /* fart_mac_leave(): LEAVE copies still
                                   to send before the transmitter goes
                                   off; the station runs on after them   */
    size_t id_len;              /* 0, or 11: callsign in every frame */
    uint8_t id_field[FART_CALLSIGN_FIELD_LEN];
    uint32_t uid;
    uint64_t rng;

    /* timing */
    struct fart_mac_timing t;
    bool timing_ok;
    bool have_tick;
    fart_sample_t now;          /* time of the last tick */
    uint32_t max_burst, reasm_timeout, msdu_lifetime, dedup_window;
    uint32_t harq_lat;    /* harq_rx_latency_us in samples               */
    uint8_t harq_comb;    /* harq_rx_combines with its default           */
    uint32_t hello_int;

    size_t frag_payload;        /* payload bytes per fragment */
    size_t max_msdu;

    /* carrier sense */
    fart_sample_t busy_until;
    fart_sample_t last_busy;
    fart_sample_t nav_until;
    fart_sample_t own_nav;      /* end of the time that our last frame
                                   reserved; 0 once its answer came       */
    uint64_t tx_dur;            /* duration of the burst on air, samples  */
    fart_addr_t nav_a, nav_b;   /* the two stations of the exchange that
                                   set the NAV */
    fart_sample_t eifs_until;
    bool rts_chk;               /* NAV from an RTS: check that data follows */
    fart_sample_t rts_chk_at, rts_chk_ref, rts_nav_val, rts_nav_prev;

    /* backoff */
    uint16_t cw;
    bool cw_grown;              /* cw doubled: the frame in work is a
                                   repetition                            */
    uint32_t bo_slots;
    fart_sample_t bo_tfree;
    uint64_t bo_counted;

    /* end of an exchange and access order */
    bool x_end_ok;
    fart_sample_t x_end;        /* end of the last frame of an exchange   */
    fart_sample_t x_ref;        /* the medium was busy up to here when
                                   that frame came                        */
    bool tx_closes;             /* the burst on air is such a frame       */
    fart_addr_t x_init;         /* initiator of the exchange on the air   */
    fart_addr_t x_peer;         /* the station that answers it            */
    fart_sample_t x_start;      /* its first frame                        */
    uint32_t rdg_chain;         /* samples                               */
    fart_addr_t last_init;      /* initiator of the last exchange         */
    struct act act[ACT_MAX];    /* stations that started an exchange      */
    struct act self;            /* this station                           */
    struct act part[ACT_MAX];   /* stations that took part in an exchange,
                                   as initiator or as the answering one  */
    uint32_t act_win;           /* samples                               */
    unsigned ring_r, ring_my;   /* slots of a round, own slot             */
    unsigned ring_open;         /* the open slot                          */
    bool ring_member;           /* this station is in the order           */
    bool ring_alone;            /* and no other station is                */
    bool sent_member;           /* the last access was in the own slot    */
    bool bo_slots_any;          /* the backoff counts slots, not turns    */
    unsigned fails;             /* failures of the frame in work          */
    unsigned own_fails;         /* of these, in the own slot              */
    unsigned drops;             /* frames given up in a row               */
    fart_sample_t bo_period;    /* idle period that bo_slots counted      */
    bool own_bad;               /* a frame failed twice in the own slot   */
    fart_sample_t own_bad_t;    /* ... the last time                      */
    bool x_open;                /* that frame puts the open slot first    */
    bool tx_open;
    bool ring_ok;
    fart_sample_t ring_tf;      /* idle period of ring_r and ring_my      */
    bool job_wait;              /* the access wait of the job runs        */
    fart_sample_t job_ready;

    /* transmit side */
    enum mac_state state;
    enum tx_what tx_what;
    unsigned tx_rv;             /* RV of the burst in ops->transmit()    */
    fart_sample_t tx_start, tx_end;
    fart_sample_t timeout_at, sifs_at;
    fart_sample_t burst_start;
    struct job job;
    uint8_t *txbuf;             /* DATA / HELLO frame of the job */
    size_t txlen;
    /* RTS or BLOCK_ACK_REQ on air */
    uint8_t ctlbuf[FART_ACK_LEN + FART_CALLSIGN_FIELD_LEN];

    /* response (ACK / CTS / BLOCK_ACK) */
    bool resp_pending;
    uint8_t respbuf[FART_BA_LEN + FART_CALLSIGN_FIELD_LEN];
    size_t resplen;
    fart_sample_t resp_at, resp_deadline;
    enum mac_state resp_return;

    /* queues: one per destination, served in turn */
    struct txq txq[TXQ_MAX];
    size_t q_cap, q_len;        /* MSDUs in all queues, and the limit */
    unsigned rr;                /* queue that was served last */

    /* aggregation */
    unsigned agg_frames;        /* MPDUs per aggregate, 1 = off */
    uint32_t agg_air;           /* airtime limit, samples */
    uint32_t reorder;           /* samples */
    struct fart_mac_params np;  /* new parameters wait for the job end */
    bool np_set;
    struct aggrx aggrx[AGGRX_MAX];

    /* traffic classes (FART_MAC_F_QOS), see "Traffic classes" */
    struct {
        bool on;
        uint64_t target, interval;  /* CoDel, samples                  */
        uint64_t agg_cap;           /* aggregate limit, samples        */
        uint64_t hold;              /* agg_cap applies this long after
                                       an interactive MSDU, samples    */
        bool inter_any;
        fart_sample_t inter_seen;   /* last interactive MSDU queued    */
        struct mac_qos_share share; /* airtime of control+interactive  */
        struct mac_qos_share tx;    /* airtime of all DATA frames      */
        double tau;                 /* of the share, samples           */
        double share_max;
        uint64_t next;              /* number of the next MSDU         */
        bool lower_lost_any;
        fart_sample_t lower_lost;   /* last MSDU of a class below
                                       interactive that was refused or
                                       dropped for want of room        */
    } qos;
    /* reverse direction grant (FART_MAC_F_RDG) */
    bool rdg_ok;                    /* the response in work may grant  */
    fart_addr_t rdg_peer;

    /* duty cycle: credit in units of (percent x samples) */
    int64_t duty_credit, duty_cap;

    /* HELLO */
    fart_sample_t next_hello;
    bool hello_on;
    uint8_t ipv4[4], ipv4_prefix;

    fart_sample_t next_house;

    /* signed control frames */
    bool sign;                  /* we sign our management frames         */
    uint64_t auth_counter;      /* last counter we used                  */
    uint8_t *authbuf;           /* signed bytes: domain tag + MPDU       */
    struct keystate keys[KEYS_MAX];
    /* strangers, public key on request */
    struct stranger strangers[FART_MAC_STRANGERS_MAX];
    bool have_pub;              /* cfg.auth_pubkey is set                */
    bool enroll;                /* we ask strangers for their key        */
    /* Keys that were strangers when the database changed: one more
     * KEY_REQUEST makes their owners send a HELLO now, which is then
     * judged with the new database. */
    uint8_t poke[4][FART_AUTH_KEYID_LEN];
    unsigned n_poke, poke_built;
    bool key_show;              /* PUBKEY in our next HELLO, BEACON, JOIN */
    bool key_show_built;        /* it is in the frame in work            */
    bool key_shown;             /* key_shown_at is valid                 */
    fart_sample_t key_shown_at; /* when our last PUBKEY left             */
    const uint8_t *rx_pub;      /* frame in work: its PUBKEY, if it fits
                                   the signature                         */
    uint8_t heard_pub[FART_AUTH_PUBKEY_LEN]; /* ... or its heard key     */
    float rx_rssi_db, rx_snr_db;/* frame in work                         */
    bool rx_pub_ok;             /* its signature fits a shown public key */
    bool pin_alert_ok;          /* pin_alert holds a frame               */
    struct fart_mac_pin_alert pin_alert; /* the last one that broke a pin */
    uint8_t rx_auth;            /* enum fart_mac_rx_auth of the last frame */
    char net_name[FART_NET_NAME_MAX + 1];
    char dtn_domain[DTN_DOMAIN_MAX + 1];

    /* hotspot */
    uint8_t chal[FART_AUTH_NONCE_LEN], chal_prev[FART_AUTH_NONCE_LEN];
    bool chal_prev_ok;
    fart_sample_t chal_at;
    uint32_t epoch;
    bool uplink;                /* flag UPLINK of our BEACON             */
    unsigned nslots;
    struct slot slot[FART_MAC_CLIENTS_MAX];
    struct resp respq[RESPQ_MAX];
    unsigned respq_head, respq_len;
    uint32_t rej_tokens;        /* 1000 = one REJECT                     */

    /* client */
    struct client cl;
    struct net nets[FART_MAC_NETS_MAX];

    /* silent hotspot and client probing */
    struct wake w;

    struct neigh neigh[NEIGH_MAX];
    /* bit error rate of the PHY for the frame in fart_mac_rx() */
    float rx_ber_next;      /* from fart_mac_set_rx_ber() */
    bool rx_ber_set;
    float rx_ber;           /* of the frame in work; NaN = not known */
    /* PHY profile of the frame in fart_mac_rx() and of the responses */
    uint8_t rx_prof_next;   /* from fart_mac_set_rx_profile()        */
    bool rx_prof_set;
    uint8_t rx_prof;        /* of the frame in work; 0 = not known   */
    uint8_t rx_resp_prof;   /* the response to it goes on this
                               profile; 0 = on our own               */
    uint8_t resp_prof;      /* profile of the pending response       */
    bool resp_on;           /* FART_MAC_F_RESP_PROFILE, with the ops */
    struct fart_mac_timing pt; /* see peer_timing()                  */
    size_t rx_len;          /* length of the frame in work           */
    /* rate selection; NULL = every frame on our own profile */
    struct fart_rate *rate;
    uint16_t phy_mask;      /* cfg.phy_list as bits                  */
    struct dedup dedup[DEDUP_MAX];
    struct reasm reasm[REASM_SLOTS];

    /* relay and COPE */
    uint16_t relay_rid;         /* relay id of our next relayed MSDU     */
    struct fart_relay_pool rpool; /* our relayed MSDUs, for CODED frames  */
    uint8_t *rbuf;              /* relay header + MSDU, decoded MSDU     */

    struct fart_mac_stats st;
};

/* ---------------------------------------------------------------- util */

static uint64_t rng_next(fart_mac_t *m)
{
    /* xorshift64* */
    uint64_t x = m->rng;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    m->rng = x;
    return x * 0x2545F4914F6CDD1Dull;
}

/* Uniform integer in [0, n). */
static uint32_t rng_range(fart_mac_t *m, uint32_t n)
{
    if (n <= 1)
        return 0;
    return (uint32_t)(((rng_next(m) >> 32) * (uint64_t)n) >> 32);
}

static uint64_t splitmix64(uint64_t x)
{
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

static uint32_t us2s(const fart_mac_t *m, uint64_t us)
{
    return (uint32_t)fart_us_to_samples(us, m->cfg.sample_rate);
}

static uint32_t ms2s(const fart_mac_t *m, uint64_t ms)
{
    return us2s(m, ms * 1000ull);
}

static uint32_t round_up(uint32_t x, uint32_t b)
{
    return b ? ((x + b - 1) / b) * b : x;
}

static fart_sample_t max_t(fart_sample_t a, fart_sample_t b)
{
    return a > b ? a : b;
}

static size_t air(const fart_mac_t *m, size_t len)
{
    return m->ops.airtime(m->user, len);
}

/* Airtime on the PHY profile `prof`; 0 = our own profile. 0 if the
 * station cannot send that profile. */
static size_t air_p(const fart_mac_t *m, uint8_t prof, size_t len)
{
    if (prof == 0 || prof == m->cfg.phy_profile)
        return air(m, len);
    return m->resp_on ? m->ops.airtime_profile(m->user, prof, len) : 0;
}

/* Length of our ACK frames for the timing (with the BER byte or not). */
static size_t ack_len(const fart_mac_t *m)
{
    return (m->cfg.flags & FART_MAC_F_ACK_BER) ? FART_ACK_BER_LEN
                                               : FART_ACK_LEN;
}

/* Airtime of a response of `len` bytes (without the callsign field) to
 * the frame in fart_mac_rx(), on the profile it goes on. */
static size_t resp_air(const fart_mac_t *m, size_t len, uint32_t own)
{
    size_t a;

    if (!m->rx_resp_prof)
        return own;
    a = air_p(m, m->rx_resp_prof, len + m->id_len);
    return a ? a : own;
}

/* Duration field for `samples` of reserved time. */
static uint16_t dur_enc(const fart_mac_t *m, uint64_t samples)
{
    return fart_dur_encode_us(fart_samples_to_us(samples, m->cfg.sample_rate));
}

static uint64_t dur_dec(const fart_mac_t *m, uint16_t d)
{
    return fart_us_to_samples(fart_dur_decode_us(d), m->cfg.sample_rate);
}

static void event(fart_mac_t *m, int ev, fart_addr_t a)
{
    if (m->ops.event)
        m->ops.event(m->user, ev, a);
}

static void hs_init(fart_mac_t *m);
static struct neigh *neigh_get(fart_mac_t *m, fart_addr_t a);
static void agg_send(fart_mac_t *m, bool access);
static bool is_mgmt(uint8_t type);
static uint16_t cw_start(const fart_mac_t *m);
static void cw_reset(fart_mac_t *m);
static void cw_dropped(fart_mac_t *m);
static void agg_fail(fart_mac_t *m, bool ask);
static bool agg_head(fart_mac_t *m, const struct txq *q);
struct aggrx;
static void aggrx_flush(fart_mac_t *m, struct aggrx *a);
static void aggrx_forget(fart_mac_t *m, fart_addr_t src);
static void draw_backoff(fart_mac_t *m);
static void job_end(fart_mac_t *m);

/* LEAVE frames go out now, of fart_mac_shutdown() or of fart_mac_leave():
 * no other frame, no new MSDU, no change of the PHY. */
static bool leave_on(const fart_mac_t *m)
{
    return m->leaving || m->bye_left;
}
struct auth_res;
static void auth_check(fart_mac_t *m, const uint8_t *mpdu, size_t len,
                       const uint8_t *cs_field, fart_sample_t end,
                       struct auth_res *out);
static bool auth_pass(fart_mac_t *m, fart_addr_t src,
                      const struct auth_res *ar, bool hotspot_frame);
static void neighbour_lost(fart_mac_t *m, struct neigh *e);
static bool partner_of(fart_mac_t *m, fart_addr_t a, const struct neigh *e,
                       bool tx);
static void partners_eval(fart_mac_t *m);
static const struct net *net_best(fart_mac_t *m, fart_addr_t skip);
static void net_forget(fart_mac_t *m, fart_addr_t a);
static void cl_join_net(fart_mac_t *m, const struct net *x);
static bool auth_pass(fart_mac_t *m, fart_addr_t src,
                      const struct auth_res *ar, bool hotspot);
static void addr_hello_sent(fart_mac_t *m);
static void addr_step(fart_mac_t *m);
static void hello_soon(fart_mac_t *m, fart_sample_t from);
static fart_sample_t wake_hello_timeout(const fart_mac_t *m,
                                        const struct neigh *e);
static uint8_t addr_flags(const fart_mac_t *m);
/* silent hotspot and client probing */
static bool wake_quiet(const fart_mac_t *m);
static void wake_init(fart_mac_t *m);
static void cl_disassoc(fart_mac_t *m);
static void wake_first_tick(fart_mac_t *m);
static void job_requeue(fart_mac_t *m);
static void qos_link(struct txq *q, struct txmsdu *x, bool front);
static void txq_sweep(fart_mac_t *m, struct txq *q);
static void qos_timing(fart_mac_t *m);
static bool qos_aqm_drop(fart_mac_t *m, struct txq *q, struct txmsdu *x);
static void rdg_offer(fart_mac_t *m, fart_addr_t src, bool chain);
static unsigned act_others(const fart_mac_t *m, fart_addr_t a);
static void rdg_start(fart_mac_t *m);
static void qos_charge(fart_mac_t *m, struct txq *q, unsigned cls,
                       size_t air_samples);
static unsigned qos_job_class(const fart_mac_t *m);
static void rate_setup_cfg(fart_mac_t *m,
                           const struct fart_mac_rate_config *rc);
static size_t air_j(const fart_mac_t *m, size_t len);
static const struct fart_mac_timing *job_timing(fart_mac_t *m);
static void job_profile(fart_mac_t *m);
static void rate_feedback(fart_mac_t *m, int8_t snr, uint8_t ber);
static void rate_outcome(fart_mac_t *m, unsigned sent, unsigned lost,
                         bool answered);
static void rate_count_tx(fart_mac_t *m, size_t len);
static void rate_forget(fart_mac_t *m, fart_addr_t a);
static bool relay_rx(fart_mac_t *m, fart_addr_t src, const uint8_t *msdu,
                     size_t len);
static fart_addr_t relay_via(fart_mac_t *m, fart_addr_t dst);
static int  relay_send(fart_mac_t *m, fart_addr_t via, fart_addr_t dst,
                       uint8_t pt, const uint8_t *msdu, size_t len,
                       unsigned cls);
static bool cope_pair(fart_mac_t *m, struct txq *q, struct txmsdu *x);
static void cope_late(fart_mac_t *m);
static void cope_send(fart_mac_t *m);
static uint32_t cope_ack2(const fart_mac_t *m);
static bool cope_rx_ack(fart_mac_t *m, const struct fart_frame_hdr *h,
                        uint16_t sc);
static void cope_split(fart_mac_t *m);
static void cope_requeue(fart_mac_t *m);
static void rx_coded(fart_mac_t *m, const struct fart_frame_hdr *h,
                     const uint8_t *mpdu, size_t len, fart_sample_t end,
                     float snr_db);

/* Random bytes for a challenge or a nonce. */
static void rnd(fart_mac_t *m, uint8_t *buf, size_t len)
{
    if (m->ops.random) {
        m->ops.random(m->user, buf, len);
        return;
    }
    for (size_t i = 0; i < len; i++)
        buf[i] = (uint8_t)(rng_next(m) >> 56);
}

/* Wall clock in milliseconds (0 if the daemon gave none). */
static uint64_t wall_ms(const fart_mac_t *m)
{
    if (m->cfg.auth_time0_ms == 0)
        return 0;
    return m->cfg.auth_time0_ms +
           fart_samples_to_us(m->now, m->cfg.sample_rate) / 1000u;
}

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 |
           p[3];
}

/* -------------------------------------------------------------- timing */

void fart_mac_derive_timing(const struct fart_mac_config *cfg,
                            uint32_t block, size_t ack_air, size_t cts_air,
                            struct fart_mac_timing *t)
{
    uint32_t rate = cfg->sample_rate;

    memset(t, 0, sizeof(*t));
    t->block = block;
    t->turnaround = (uint32_t)fart_us_to_samples(cfg->turnaround_us, rate);
    t->rx_latency = (uint32_t)fart_us_to_samples(cfg->phy_rx_latency_us, rate);
    t->cca = (uint32_t)fart_us_to_samples(cfg->cca_latency_us, rate);
    t->slot = cfg->slot_us ? (uint32_t)fart_us_to_samples(cfg->slot_us, rate)
                           : block + t->turnaround + t->cca;
    t->slot = round_up(t->slot, block);
    t->sifs = cfg->sifs_us ? (uint32_t)fart_us_to_samples(cfg->sifs_us, rate)
                           : t->turnaround;
    t->resp_gap = t->sifs + t->rx_latency + t->turnaround + block;
    t->difs = cfg->difs_us ? (uint32_t)fart_us_to_samples(cfg->difs_us, rate)
                           : t->sifs + t->rx_latency + block + t->slot;
    t->difs = round_up(t->difs, block);
    t->pifs = t->difs > t->slot ? t->difs - t->slot : t->sifs;
    /* After the last frame of an exchange no response is due. Every
     * station has decoded that frame after T_rx + T_B, and a reverse
     * grant that follows it is on air after T_B and visible after
     * T_ta + T_B more. */
    t->xifs = t->rx_latency + block;
    if (t->xifs < t->turnaround + t->cca + 2u * block)
        t->xifs = t->turnaround + t->cca + 2u * block;
    t->xifs = round_up(t->xifs, block);
    if (t->xifs > t->difs)
        t->xifs = t->difs;
    t->ack_air = (uint32_t)ack_air;
    t->cts_air = (uint32_t)cts_air;
    t->ack_timeout = round_up(t->resp_gap + t->ack_air + t->rx_latency +
                              block + t->slot, block);
    t->cts_timeout = round_up(t->resp_gap + t->cts_air + t->rx_latency +
                              block + t->slot, block);
    t->eifs = t->ack_timeout;
}

void fart_mac_timing_block_ack(struct fart_mac_timing *t, size_t ba_air)
{
    t->ba_air = (uint32_t)ba_air;
    t->ba_timeout = round_up(t->resp_gap + t->ba_air + t->rx_latency +
                             t->block + t->slot, t->block);
    /* The next MPDU of an aggregate starts in the first tick after the
     * end of the one before. */
    t->agg_gap = t->block;
}

static void timing_init(fart_mac_t *m, uint32_t block)
{
    /* FART_MAC_F_ACK_BER: the ACK can have the bit error rate byte */
    fart_mac_derive_timing(&m->cfg, block, air(m, ack_len(m) + m->id_len),
                           air(m, FART_CTS_LEN + m->id_len), &m->t);
    fart_mac_timing_block_ack(&m->t, air(m, FART_BA_LEN + m->id_len));
    m->timing_ok = true;
    qos_timing(m);
}

static size_t max_z(size_t a, size_t b)
{
    return a > b ? a : b;
}

/*
 * Timing of an exchange with `dst`. With responses on the data profile
 * (FART_MAC_F_RESP_PROFILE) a neighbour that announced
 * FART_CAP_RESP_PROFILE answers on the profile of our frame, which is
 * our own profile: our timing holds. A neighbour without the bit (older
 * firmware, or the option off) answers on its own profile. That is the
 * profile of its last frame we heard. Its response can then take longer
 * than ours: the timeouts and the duration fields take the longer
 * airtime. EIFS stays ours.
 */
static const struct fart_mac_timing *peer_timing(fart_mac_t *m,
                                                 fart_addr_t dst)
{
    const struct neigh *e;
    size_t a_ack, a_cts, a_ba;
    uint8_t r;

    if (!m->resp_on || dst == FART_ADDR_BROADCAST)
        return &m->t;
    e = neigh_get(m, dst);
    if (!e || (e->n.caps & FART_CAP_RESP_PROFILE))
        return &m->t;
    r = e->n.phy_id;
    if (r == 0 || r == m->cfg.phy_profile)
        return &m->t;
    a_ack = air_p(m, r, ack_len(m) + m->id_len);
    a_cts = air_p(m, r, FART_CTS_LEN + m->id_len);
    a_ba = air_p(m, r, FART_BA_LEN + m->id_len);
    if (a_ack == 0 || a_cts == 0 || a_ba == 0)
        return &m->t; /* a profile we cannot send: not of our group */
    if (a_ack <= m->t.ack_air && a_cts <= m->t.cts_air &&
        a_ba <= m->t.ba_air)
        return &m->t;
    fart_mac_derive_timing(&m->cfg, m->t.block, max_z(a_ack, m->t.ack_air),
                           max_z(a_cts, m->t.cts_air), &m->pt);
    fart_mac_timing_block_ack(&m->pt, max_z(a_ba, m->t.ba_air));
    m->pt.eifs = m->t.eifs;
    return &m->pt;
}

uint32_t fart_mac_access_wait(const fart_mac_t *m)
{
    if (!m->timing_ok)
        return 0;
    if (m->cfg.access == FART_MAC_ACCESS_RANDOM)
        return m->t.difs + m->cfg.cw_min * m->t.slot / 2u;
    return m->t.xifs + m->ring_r * m->t.slot / 2u;
}

int fart_mac_get_timing(const fart_mac_t *m, struct fart_mac_timing *t)
{
    if (!m->timing_ok)
        return -1;
    *t = m->t;
    return 0;
}

/* --------------------------------------------------------------- queues */

static uint16_t seq_add(uint16_t s, unsigned n)
{
    return (uint16_t)((s + n) % FART_SEQ_MOD);
}

/* a - b, modulo the sequence space */
static unsigned seq_diff(uint16_t a, uint16_t b)
{
    return (unsigned)(a - b) & (FART_SEQ_MOD - 1u);
}

/* Queue of a destination. A new destination takes a free entry, or the
 * entry of the destination that had no MSDU for the longest time. */
static struct txq *txq_get(fart_mac_t *m, fart_addr_t dst, bool create)
{
    struct txq *spare = NULL, *old = NULL;

    for (int i = 0; i < TXQ_MAX; i++) {
        struct txq *q = &m->txq[i];
        if (q->used && q->dst == dst)
            return q;
        if (!q->used) {
            if (!spare)
                spare = q;
        } else if (!q->head && !(m->job.active && m->job.q == q) &&
                   (!old || q->last < old->last)) {
            old = q;
        }
    }
    if (!create)
        return NULL;
    if (!spare)
        spare = old;
    if (!spare)
        return NULL;
    memset(spare, 0, sizeof(*spare));
    spare->used = true;
    spare->dst = dst;
    spare->last = m->now;
    return spare;
}

/* A unicast MSDU was acknowledged: its time in the MAC (queue, access,
 * retries) goes into the load counter. */
static void msdu_delay_add(fart_mac_t *m, const struct txmsdu *x)
{
    if (m->now >= x->enq)
        m->st.msdu_delay_samples += m->now - x->enq;
}

/* Remove the MSDUs with a `done` mark from a queue. */
static void txq_sweep(fart_mac_t *m, struct txq *q)
{
    struct txmsdu **pp = &q->head, *x, *last = NULL;

    while ((x = *pp) != NULL) {
        if (!x->done) {
            last = x;
            pp = &x->next;
            continue;
        }
        *pp = x->next;
        m->q_len--;
        if (x->done == 1) {
            m->st.msdu_sent++;
            m->st.msdu_bytes_sent += x->len;
            m->st.msdu_delivered++;
            m->st.msdu_bytes_delivered += x->len;
            msdu_delay_add(m, x);
        } else {
            m->st.msdu_dropped++;
            if (x->sent)
                q->hole = true; /* the receiver may wait for it */
        }
        free(x);
    }
    q->tail = last;
}

/* A DATA frame with its own ACK to `dst` was acknowledged. The receiver
 * moved its window behind it (rx_data()) and waits for nothing older,
 * so the queue is in step. */
static void txq_acked_alone(fart_mac_t *m, fart_addr_t dst)
{
    struct txq *q = txq_get(m, dst, false);

    if (q) {
        q->sync = true;
        q->need_bar = false;
        q->hole = false;
    }
}

/* A DATA frame with its own ACK was given up, so the receiver may have
 * its window before it. A new MSDU puts its queue out of step, and the
 * next MSDU goes alone too. The oldest MSDU of the window goes alone
 * only while its queue is out of step, which stays so. */
static void txq_dropped_alone(fart_mac_t *m, const struct txmsdu *x)
{
    struct txq *q;

    if (!x || x->dst == FART_ADDR_BROADCAST || x->has_seq)
        return;
    q = txq_get(m, x->dst, false);
    if (q)
        q->sync = false;
}

/* Drop the MSDUs of all queues, but not of the queue `keep`. */
static void queues_drop(fart_mac_t *m, const struct txq *keep, bool count)
{
    for (int i = 0; i < TXQ_MAX; i++) {
        struct txq *q = &m->txq[i];
        if (q == keep)
            continue;
        while (q->head) {
            struct txmsdu *x = q->head;
            q->head = x->next;
            free(x);
            m->q_len--;
            if (count)
                m->st.msdu_dropped++;
        }
        q->tail = NULL;
    }
}

/* Parameters that depend on the PHY profile; 0 = default. */
static void params_apply(fart_mac_t *m, const struct fart_mac_params *p)
{
    struct fart_mac_config *c = &m->cfg;

    c->cw_min = p->cw_min ? p->cw_min : DEF_CW_MIN;
    c->cw_max = p->cw_max ? p->cw_max : DEF_CW_MAX;
    if (c->cw_max < c->cw_min)
        c->cw_max = c->cw_min;
    c->retry_limit = p->retry_limit ? p->retry_limit : DEF_RETRY_LIMIT;
    if (!m->cw_grown)
        m->cw = cw_start(m);
    if (m->cw > c->cw_max)
        m->cw = c->cw_max;

    size_t thr = p->frag_threshold;
    if (thr == 0 || thr > c->max_mpdu)
        thr = c->max_mpdu;
    if (thr < FART_DATA_HDR_LEN + m->id_len + 1)
        thr = FART_DATA_HDR_LEN + m->id_len + 1;
    c->frag_threshold = thr;
    m->frag_payload = thr - FART_DATA_HDR_LEN - m->id_len;
    c->rts_threshold = p->rts_threshold;

    c->agg_max_frames = p->agg_max_frames;
    m->agg_frames = p->agg_max_frames ? p->agg_max_frames : 1u;
    if (m->agg_frames > FART_MAC_BA_WINDOW)
        m->agg_frames = FART_MAC_BA_WINDOW;
    c->agg_max_airtime_us = p->agg_max_airtime_us;
    m->agg_air = us2s(m, p->agg_max_airtime_us ? p->agg_max_airtime_us
                                               : FART_MAC_DEF_AGG_AIRTIME_US);
    c->msdu_lifetime_ms = p->msdu_lifetime_ms ? p->msdu_lifetime_ms
                                              : DEF_MSDU_LIFETIME_MS;
    m->msdu_lifetime = ms2s(m, c->msdu_lifetime_ms);
    /* The sender sends the next fragment of an MSDU until the lifetime
     * of the MSDU ends, and its last copy may take one burst more. A
     * fragment that took many copies with Chase combining must not find
     * its MSDU given up. */
    m->reasm_timeout = c->reasm_timeout_ms ? ms2s(m, c->reasm_timeout_ms)
                                           : m->msdu_lifetime + m->max_burst;
    if (m->timing_ok)
        qos_timing(m);
}

int fart_mac_set_params(fart_mac_t *m, const struct fart_mac_params *p)
{
    size_t thr = p->frag_threshold;

    if (thr == 0 || thr > m->cfg.max_mpdu)
        thr = m->cfg.max_mpdu;
    if (thr < FART_DATA_HDR_LEN + m->id_len + 1 ||
        (thr - FART_DATA_HDR_LEN - m->id_len) * FART_FRAG_MAX < m->max_msdu)
        return -1;
    if (m->job.active) {
        m->np = *p;
        m->np_set = true;
    } else {
        m->np_set = false;
        params_apply(m, p);
    }
    return 0;
}

/* Redundancy version of the next transmission of a DATA MPDU (sender
 * policy in mac_harq.h). */
static unsigned harq_rv(fart_mac_t *m, struct fart_mac_harq_tx *h,
                        fart_addr_t dst)
{
    bool ir = false;
    if ((m->cfg.flags & FART_MAC_F_HARQ_IR) && dst != FART_ADDR_BROADCAST) {
        const struct neigh *e = neigh_get(m, dst);
        ir = e && (e->n.caps & FART_CAP_HARQ_IR);
    }
    return fart_mac_harq_next_rv(h, ir, m->now,
                                 ms2s(m, FART_MAC_HARQ_KEEP_MS));
}

unsigned fart_mac_tx_rv(const fart_mac_t *m)
{
    return m->tx_rv;
}

bool fart_mac_quiet(const fart_mac_t *m)
{
    return m->state == ST_IDLE && !m->resp_pending;
}

fart_sample_t fart_mac_reserved_until(const fart_mac_t *m)
{
    return max_t(m->nav_until, m->own_nav);
}

/* An MSDU that has not been on air goes back to queue `q`: its sequence
 * number goes back too, if it was the last one taken, so that the
 * receiver sees no gap in front of the next aggregate. */
static void seq_requeue(struct txq *q, uint16_t seq, bool unsent)
{
    if (unsent && seq_add(seq, 1) == q->seq_next)
        q->seq_next = seq;
}

/* The job waits for the channel (ST_IDLE): give it back. An MSDU goes to
 * the head of its queue, behind the MSDUs of the block acknowledgement
 * window, and starts again with its first fragment; a management frame
 * is made again when it is due. Nothing of it is on air or waits for an
 * answer, so no counter changes. */
static void job_requeue(fart_mac_t *m)
{
    struct job *j = &m->job;

    if (!j->active)
        return;
    if (j->agg) {
        /* the MSDUs of an aggregate stay in their queue */
    } else if (j->coded) {
        cope_requeue(m);
    } else if (j->is_hello) {
        if (j->mtype == FART_FT_ACCEPT || j->mtype == FART_FT_REJECT) {
            if (m->respq_len < RESPQ_MAX) {
                m->respq_head = (m->respq_head + RESPQ_MAX - 1u) % RESPQ_MAX;
                m->respq[m->respq_head] = j->resp;
                m->respq_len++;
            }
        } else if (j->mtype == FART_FT_JOIN) {
            m->cl.join_due = true;
            m->cl.waiting = false;
            if (m->cl.a.join_attempts)
                m->cl.a.join_attempts--;
        } else if (!j->is_leave) {
            m->next_hello = m->now;
        }
    } else if (j->msdu) {
        struct txmsdu *x = j->msdu, **pp;
        struct txq *q = txq_get(m, x->dst, true);

        if (q && !x->has_seq)
            seq_requeue(q, j->seq, j->retries == 0 && j->off == 0);
        if (!q) {
            m->st.msdu_dropped++;
        } else if (x->has_seq) {
            /* the oldest MSDU of the window: back to the head */
            x->next = q->head;
            q->head = x;
            if (!x->next)
                q->tail = x;
            m->q_len++;
            j->msdu = NULL;
        } else if (m->qos.on) {
            qos_link(q, x, true);
            m->q_len++;
            j->msdu = NULL;
        } else {
            pp = &q->head;
            while (*pp && (*pp)->has_seq)
                pp = &(*pp)->next;
            x->next = *pp;
            *pp = x;
            if (!x->next)
                q->tail = x;
            m->q_len++;
            j->msdu = NULL;
        }
    }
    job_end(m);
}

int fart_mac_set_phy(fart_mac_t *m, const struct fart_mac_phy *p)
{
    size_t cap = p->max_mpdu;
    struct fart_mac_params prm;

    if (!fart_mac_quiet(m) || leave_on(m)) {
        errno = EBUSY;
        return -1;
    }
    if (cap < FART_DATA_HDR_LEN + m->id_len + 1 ||
        (cap - FART_DATA_HDR_LEN - m->id_len) * FART_FRAG_MAX < m->max_msdu ||
        ((m->cfg.role != FART_MAC_ROLE_PEER || m->cfg.auth_sign) &&
         cap < MGMT_MIN_MPDU)) {
        errno = EINVAL;
        return -1;
    }
    if (cap > m->cfg.max_mpdu) {
        uint8_t *t = realloc(m->txbuf, cap);
        uint8_t *a;

        if (!t) {
            errno = ENOMEM;
            return -1;
        }
        m->txbuf = t;
        a = realloc(m->authbuf, FART_AUTH_TAG_LEN + cap);
        if (!a) {
            errno = ENOMEM;
            return -1;
        }
        m->authbuf = a;
    }
    job_requeue(m);
    m->cfg.max_mpdu = cap;
    m->cfg.phy_rx_latency_us = p->phy_rx_latency_us;
    m->cfg.harq_rx_latency_us = p->harq_rx_latency_us;
    m->harq_lat = us2s(m, p->harq_rx_latency_us);
    m->cfg.harq_rx_combines = p->harq_rx_combines;
    m->harq_comb = p->harq_rx_combines ? p->harq_rx_combines
                                       : FART_MAC_DEF_HARQ_RX_COMBINES;
    if (p->harq || (m->cfg.flags & FART_MAC_F_HARQ_IR))
        m->cfg.flags |= FART_MAC_F_HARQ;
    else
        m->cfg.flags &= ~FART_MAC_F_HARQ;
    if (p->phy_profile)
        m->cfg.phy_profile = p->phy_profile;
    m->resp_on = (m->cfg.flags & FART_MAC_F_RESP_PROFILE) &&
                 m->ops.airtime_profile && m->ops.transmit_profile &&
                 m->cfg.phy_profile != 0;
    if (!m->resp_on) {
        free(m->rate);
        m->rate = NULL;
    }
    if (p->block_samples)
        m->cfg.block_samples = p->block_samples;
    /* the fragment size follows the new largest MPDU */
    if (m->np_set) {
        m->np_set = false;
        prm = m->np;
    } else {
        fart_mac_get_params(m, &prm);
    }
    params_apply(m, &prm);
    if (m->cfg.block_samples)
        timing_init(m, m->cfg.block_samples);
    else if (m->timing_ok)
        timing_init(m, m->t.block);
    /* the neighbours learn the new largest MPDU from the next HELLO */
    if (m->hello_on && !wake_quiet(m))
        m->next_hello = m->now;
    draw_backoff(m);
    return 0;
}

void fart_mac_get_params(const fart_mac_t *m, struct fart_mac_params *p)
{
    p->cw_min = m->cfg.cw_min;
    p->cw_max = m->cfg.cw_max;
    p->retry_limit = m->cfg.retry_limit;
    p->frag_threshold = m->cfg.frag_threshold;
    p->rts_threshold = m->cfg.rts_threshold;
    p->agg_max_frames = (uint8_t)m->agg_frames;
    p->agg_max_airtime_us = m->cfg.agg_max_airtime_us
        ? m->cfg.agg_max_airtime_us : FART_MAC_DEF_AGG_AIRTIME_US;
    p->msdu_lifetime_ms = m->cfg.msdu_lifetime_ms;
}

/* --------------------------- what a hotspot may give (FART_MAC_POOL_*) */

static bool pool_ipv4_ok(const uint8_t a[4], uint8_t prefix)
{
    return a[0] >= 1 && a[0] != 127 && a[0] < 224 &&
           prefix >= FART_MAC_POOL_IPV4_PREFIX_MIN && prefix <= 32;
}

/* A unicast address of the subnet of `net`/prefix, and for a subnet
 * of 30 bits or less neither its network nor its broadcast address. */
static bool subnet_host(const uint8_t a[4], const uint8_t net[4],
                        uint8_t prefix)
{
    uint32_t x = be32(a);
    uint32_t mask = prefix ? 0xffffffffu << (32 - prefix) : 0;

    if (!pool_ipv4_ok(a, 32) || ((x ^ be32(net)) & mask))
        return false;
    return prefix >= 31 || ((x & ~mask) != 0 && (x | mask) != ~0u);
}

/* The gateway of an ACCEPT: inside the subnet that the ACCEPT gives,
 * and not the address of the client. */
static bool gateway_ok(const uint8_t gw[4], const uint8_t own[4],
                       uint8_t prefix)
{
    return be32(gw) != be32(own) && subnet_host(gw, own, prefix);
}

/* Not ::/8, not multicast, not link-local. */
static bool unicast6(const uint8_t p[16])
{
    return p[0] != 0x00 && p[0] != 0xff &&
           !(p[0] == 0xfe && (p[1] & 0xc0) == 0x80);
}

/* The prefix of one client, with the length of the pool around it. */
static bool pool_ipv6_ok(const uint8_t p[16], uint8_t client_len,
                         uint8_t pool_len)
{
    if (!unicast6(p))
        return false;
    return pool_len >= FART_MAC_POOL_IPV6_LEN_MIN && pool_len < client_len &&
           client_len >= FART_MAC_POOL_IPV6_CLIENT_MIN && client_len <= 128;
}

/* ------------------------------------------------------- create/destroy */

/* Checks of the hotspot and signature fields. NULL = good. */
static const char *check_hotspot(const struct fart_mac_config *cfg)
{
    const struct fart_mac_pool *p = &cfg->pool;
    bool has_cs = cfg->callsign && cfg->callsign[0];

    if (cfg->beacon_mode > FART_MAC_BEACON_SILENT_ID)
        return "unknown beacon mode";
    if (cfg->role > FART_MAC_ROLE_HOTSPOT)
        return "unknown role";
    if (cfg->auth_mode > FART_MAC_AUTH_REQUIRE)
        return "unknown authentication mode";
    if ((cfg->role != FART_MAC_ROLE_PEER || cfg->auth_sign) && !has_cs)
        return "a client, a hotspot and a station that signs need a callsign";
    if ((cfg->role != FART_MAC_ROLE_PEER || cfg->auth_sign) &&
        cfg->max_mpdu < MGMT_MIN_MPDU)
        return "max_mpdu is too small for the JOIN and signed frames";
    if (cfg->role != FART_MAC_ROLE_PEER && (cfg->flags & FART_MAC_F_NO_HELLO))
        return "the roles client and hotspot need HELLO frames";
    if (cfg->role == FART_MAC_ROLE_CLIENT && cfg->net_want &&
        strlen(cfg->net_want) > FART_NET_NAME_MAX)
        return "the wanted network name is longer than 32 characters";
    if (cfg->role == FART_MAC_ROLE_CLIENT && cfg->net_want &&
        !fart_mac_text_ok(cfg->net_want, strlen(cfg->net_want)))
        return "the wanted network name has a blank or a character "
               "outside printable ASCII";
    if (cfg->role != FART_MAC_ROLE_HOTSPOT)
        return NULL;
    if (cfg->addr == FART_ADDR_NONE || cfg->addr_auto)
        return "a hotspot needs a fixed node address";
    if (cfg->net_name) {
        size_t n = strlen(cfg->net_name);
        if (n > FART_NET_NAME_MAX)
            return "the network name is longer than 32 characters";
        if (!fart_mac_text_ok(cfg->net_name, n))
            return "the network name has a blank or a character outside "
                   "printable ASCII";
    }
    if (p->ipv4_count) {
        uint32_t last = be32(p->ipv4_first) + p->ipv4_count - 1;
        uint8_t l[4] = { (uint8_t)(last >> 24), (uint8_t)(last >> 16),
                         (uint8_t)(last >> 8), (uint8_t)last };

        if (p->ipv4_prefix < FART_MAC_POOL_IPV4_PREFIX_MIN ||
            p->ipv4_prefix > 32)
            return "IPv4 pool: prefix length 16..32";
        if (last < be32(p->ipv4_first) ||
            !pool_ipv4_ok(p->ipv4_first, p->ipv4_prefix) ||
            !pool_ipv4_ok(l, p->ipv4_prefix))
            return "IPv4 pool: unicast addresses only";
        /* what a client takes (cl_rx_accept()). An address of the
         * pool that is the gateway is given to nobody (slot_ipv4()). */
        if ((p->gateway[0] | p->gateway[1] | p->gateway[2] |
             p->gateway[3]) &&
            !subnet_host(p->gateway, p->ipv4_first, p->ipv4_prefix))
            return "IPv4 gateway: an address of the subnet of the pool";
    }
    if (p->ipv6_client_len &&
        !pool_ipv6_ok(p->ipv6_prefix, p->ipv6_client_len, p->ipv6_prefix_len))
        return "IPv6 pool: a unicast prefix of /32 or longer, and a client "
               "prefix inside it of /48 to /128";
    if (p->dtn_domain && strlen(p->dtn_domain) > DTN_DOMAIN_MAX)
        return "DTN domain is longer than 39 characters";
    if (p->dtn_domain &&
        !fart_mac_text_ok(p->dtn_domain, strlen(p->dtn_domain)))
        return "DTN domain has a blank or a character outside printable "
               "ASCII";
    if (p->dns4_n > FART_MAC_DNS4_MAX || p->dns6_n > FART_MAC_DNS6_MAX)
        return "at most 3 IPv4 and 2 IPv6 DNS servers";
    return NULL;
}

int fart_mac_config_check(const struct fart_mac_config *cfg,
                          const char **err)
{
    const char *e = NULL;
    uint8_t f[FART_CALLSIGN_FIELD_LEN];

    if (!cfg)
        e = "no configuration";
    else if (cfg->sample_rate == 0)
        e = "sample_rate is 0";
    else if (cfg->max_mpdu < FART_DATA_HDR_LEN + 1)
        e = "max_mpdu is too small for a DATA frame";
    else if (cfg->addr == FART_ADDR_BROADCAST)
        e = "the node address 0xFFFF is the broadcast address";
    else if (cfg->callsign && cfg->callsign[0]) {
        if (strlen(cfg->callsign) > FART_CALLSIGN_CHARS)
            e = "callsign is longer than 16 characters";
        else if (fart_callsign_pack(cfg->callsign, f) != 0)
            e = "callsign has a character outside A-Z, 0-9, '-', '/', '.'";
    } else if (cfg->flags & FART_MAC_F_CALLSIGN_ALL) {
        e = "FART_MAC_F_CALLSIGN_ALL needs a callsign";
    }
    if (!e && (cfg->flags & FART_MAC_F_CALLSIGN_ALL) &&
        cfg->max_mpdu < FART_DATA_HDR_LEN + FART_CALLSIGN_FIELD_LEN + 1)
        e = "max_mpdu is too small for the callsign field";
    if (!e)
        e = check_hotspot(cfg);
    if (err)
        *err = e;
    return e ? -1 : 0;
}

fart_mac_t *fart_mac_create(const struct fart_mac_config *cfg,
                            const struct fart_mac_ops *ops, void *user)
{
    if (!ops || !ops->airtime || !ops->transmit ||
        fart_mac_config_check(cfg, NULL) != 0)
        return NULL;
    /* The policy and the signer need their hooks. */
    if ((cfg->auth_sign && !ops->sign) ||
        (cfg->auth_mode != FART_MAC_AUTH_OFF && !ops->verify))
        return NULL;

    fart_mac_t *m = calloc(1, sizeof(*m));
    if (!m)
        return NULL;
    m->cfg = *cfg;
    m->ops = *ops;
    m->resp_on = (cfg->flags & FART_MAC_F_RESP_PROFILE) &&
                 ops->airtime_profile && ops->transmit_profile &&
                 cfg->phy_profile != 0;
    m->user = user;
    if (cfg->callsign && cfg->callsign[0]) {
        /* store the form that goes on air: upper case */
        uint8_t f[FART_CALLSIGN_FIELD_LEN];
        fart_callsign_pack(cfg->callsign, f);
        fart_callsign_unpack(f, m->callsign);
    }
    m->cfg.callsign = m->callsign;
    if (cfg->net_name)
        snprintf(m->net_name, sizeof(m->net_name), "%s", cfg->net_name);
    m->cfg.net_name = m->net_name;
    if (cfg->pool.dtn_domain)
        snprintf(m->dtn_domain, sizeof(m->dtn_domain), "%s",
                 cfg->pool.dtn_domain);
    m->cfg.pool.dtn_domain = m->dtn_domain;
    m->sign = cfg->auth_sign;
    for (size_t i = 0; i < FART_AUTH_PUBKEY_LEN; i++)
        m->have_pub |= cfg->auth_pubkey[i] != 0;
    m->enroll = cfg->auth_enroll && ops->verify_pub &&
                cfg->auth_mode != FART_MAC_AUTH_OFF;
    m->tx_enable = true;
    if (cfg->flags & FART_MAC_F_CALLSIGN_ALL) {
        if (fart_callsign_pack(m->callsign, m->id_field) != 0 ||
            cfg->max_mpdu < FART_DATA_HDR_LEN + FART_CALLSIGN_FIELD_LEN + 1) {
            free(m);
            return NULL;
        }
        m->id_len = FART_CALLSIGN_FIELD_LEN;
    }

    if (m->cfg.role == FART_MAC_ROLE_HOTSPOT && m->cfg.beacon_interval_ms)
        m->cfg.hello_interval_ms = m->cfg.beacon_interval_ms;
    if (m->cfg.hello_interval_ms == 0)
        m->cfg.hello_interval_ms = DEF_HELLO_MS;
    if (m->cfg.challenge_lifetime_s == 0)
        m->cfg.challenge_lifetime_s = FART_MAC_DEF_CHALLENGE_S;
    if (m->cfg.challenge_lifetime_s > 0xFFFFu)
        m->cfg.challenge_lifetime_s = 0xFFFFu;
    if (m->cfg.lease_time_s == 0)
        m->cfg.lease_time_s = FART_MAC_DEF_LEASE_S;
    if (m->cfg.join_timeout_ms == 0)
        m->cfg.join_timeout_ms = FART_MAC_DEF_JOIN_TIMEOUT_MS;
    if (m->cfg.join_request == 0)
        m->cfg.join_request = FART_REQ_IPV4;
    if (m->cfg.hello_interval_ms > FART_MAC_HELLO_MAX_MS)
        m->cfg.hello_interval_ms = FART_MAC_HELLO_MAX_MS;
    if (m->cfg.queue_limit == 0)
        m->cfg.queue_limit = DEF_QUEUE_LIMIT;
    if (m->cfg.max_burst_us == 0)
        m->cfg.max_burst_us = DEF_MAX_BURST_US;
    if (m->cfg.duty_window_ms == 0)
        m->cfg.duty_window_ms = DEF_DUTY_WINDOW_MS;
    if (m->cfg.duty_cycle_pct >= 100)
        m->cfg.duty_cycle_pct = 0;

    if (m->cfg.agg_reorder_ms == 0)
        m->cfg.agg_reorder_ms = FART_MAC_DEF_REORDER_MS;
    m->max_burst = us2s(m, m->cfg.max_burst_us);
    {
        struct fart_mac_params p = {
            .cw_min = cfg->cw_min, .cw_max = cfg->cw_max,
            .retry_limit = cfg->retry_limit,
            .frag_threshold = cfg->frag_threshold,
            .rts_threshold = cfg->rts_threshold,
            .agg_max_frames = cfg->agg_max_frames,
            .agg_max_airtime_us = cfg->agg_max_airtime_us,
            .msdu_lifetime_ms = cfg->msdu_lifetime_ms,
        };
        params_apply(m, &p);
    }
    m->max_msdu = m->frag_payload * FART_FRAG_MAX;
    if (m->max_msdu > FART_MAC_MSDU_MAX)
        m->max_msdu = FART_MAC_MSDU_MAX;

    m->rng = splitmix64(cfg->seed ^ 0xFA27FA27FA27FA27ull);
    if (m->rng == 0)
        m->rng = 1;
    do {
        m->uid = (uint32_t)(rng_next(m) >> 32);
    } while (m->uid == 0);
    m->auto_addr = cfg->addr == FART_ADDR_NONE || cfg->addr_auto;
    m->addr = cfg->addr == FART_ADDR_NONE
                  ? (fart_addr_t)(1 + rng_range(m, 0xFFFEu)) : cfg->addr;
    if (m->cfg.addr_probe_ms == 0)
        m->cfg.addr_probe_ms = FART_MAC_DEF_ADDR_PROBE_MS;
    /* An automatic address starts as a tentative claim. A station that
     * sends no HELLO can not claim: its address counts as established. */
    m->addr_tent = m->auto_addr && !(cfg->flags & FART_MAC_F_NO_HELLO);

    m->txbuf = malloc(m->cfg.max_mpdu);
    m->authbuf = malloc(FART_AUTH_TAG_LEN + m->cfg.max_mpdu);
    m->q_cap = m->cfg.queue_limit;
    fart_relay_pool_init(&m->rpool);
    if (m->cfg.flags & FART_MAC_F_RELAY)
        m->rbuf = malloc(FART_DATA_HDR_LEN + FART_RELAY_HDR_LEN +
                         FART_MAC_MSDU_MAX);
    bool ok = m->txbuf && m->authbuf &&
              (m->rbuf || !(m->cfg.flags & FART_MAC_F_RELAY));
    for (int i = 0; i < REASM_SLOTS; i++) {
        m->reasm[i].buf = malloc(FART_MAC_MSDU_MAX);
        ok = ok && m->reasm[i].buf;
    }
    if (!ok) {
        fart_mac_destroy(m);
        return NULL;
    }

    m->reorder = ms2s(m, m->cfg.agg_reorder_ms);
    m->harq_lat = us2s(m, m->cfg.harq_rx_latency_us);
    m->harq_comb = m->cfg.harq_rx_combines ? m->cfg.harq_rx_combines
                                           : FART_MAC_DEF_HARQ_RX_COMBINES;
    m->dedup_window = ms2s(m, DEDUP_WINDOW_MS);
    m->hello_int = ms2s(m, m->cfg.hello_interval_ms);
    m->hello_on = !(m->cfg.flags & FART_MAC_F_NO_HELLO);
    memcpy(m->ipv4, cfg->ipv4, 4);
    m->ipv4_prefix = cfg->ipv4_prefix;

    m->duty_cap = (int64_t)ms2s(m, m->cfg.duty_window_ms) *
                  m->cfg.duty_cycle_pct;
    m->duty_credit = m->duty_cap;

    if (m->cfg.role == FART_MAC_ROLE_CLIENT) {
        m->cl.a.state = FART_ASSOC_SCAN;
        m->cl.want_any = !cfg->net_want || !cfg->net_want[0];
        if (!m->cl.want_any)
            snprintf(m->cl.want, sizeof(m->cl.want), "%s", cfg->net_want);
    }
    m->cfg.net_want = NULL; /* not kept: m->cl.want */
    if (m->cfg.role == FART_MAC_ROLE_HOTSPOT)
        hs_init(m);
    wake_init(m);

    m->qos.on = (m->cfg.flags & FART_MAC_F_QOS) != 0;
    m->qos.tau = 2.0 * m->cfg.sample_rate; /* 2 s */
    m->qos.share_max = (m->cfg.qos_inter_share_pct
                            ? m->cfg.qos_inter_share_pct : 50u) / 100.0;
    m->qos.hold = ms2s(m, m->cfg.qos_agg_hold_ms ? m->cfg.qos_agg_hold_ms
                                                 : 250u);

    m->act_win = ms2s(m, m->cfg.access_active_ms
                             ? m->cfg.access_active_ms
                             : FART_MAC_DEF_ACCESS_ACTIVE_MS);
    m->rdg_chain = ms2s(m, m->cfg.rdg_chain_ms ? m->cfg.rdg_chain_ms
                                               : FART_MAC_DEF_RDG_CHAIN_MS);
    m->ring_r = 1;
    cw_reset(m);
    m->state = ST_IDLE;
    m->cfg.rate.table = NULL; /* the copy is in m->rate */
    rate_setup_cfg(m, &cfg->rate);
    if (m->cfg.block_samples)
        timing_init(m, m->cfg.block_samples);
    return m;
}

void fart_mac_destroy(fart_mac_t *m)
{
    if (!m)
        return;
    queues_drop(m, NULL, false);
    for (int i = 0; i < AGGRX_MAX; i++)
        for (unsigned k = 0; k < FART_MAC_BA_WINDOW; k++)
            free(m->aggrx[i].held[k].data);
    free(m->job.msdu);
    free(m->job.cx);
    fart_relay_pool_free(&m->rpool);
    free(m->rbuf);
    for (int i = 0; i < REASM_SLOTS; i++)
        free(m->reasm[i].buf);
    free(m->txbuf);
    free(m->authbuf);
    free(m->rate);
    free(m);
}

/* -------------------------------------------------------------- public */

void fart_mac_get_stats(const fart_mac_t *m, struct fart_mac_stats *s)
{
    *s = m->st;
}

size_t fart_mac_queue_len(const fart_mac_t *m)
{
    return m->q_len +
           ((m->job.active && !m->job.is_hello && !m->job.agg) ? 1 : 0) +
           (m->job.active && m->job.coded ? 1 : 0);
}

size_t fart_mac_queue_limit(const fart_mac_t *m)
{
    return m->q_cap;
}

size_t fart_mac_max_msdu(const fart_mac_t *m)
{
    return m->max_msdu;
}

fart_addr_t fart_mac_get_addr(const fart_mac_t *m)
{
    return m->addr;
}

void fart_mac_get_addr_info(const fart_mac_t *m, struct fart_mac_addr_info *out)
{
    memset(out, 0, sizeof(*out));
    out->addr = m->addr;
    out->automatic = m->auto_addr;
    out->tentative = m->addr_tent;
    out->conflict = m->conf_on;
    out->conflict_uid = m->conf_uid;
    memcpy(out->conflict_callsign, m->conf_callsign,
           sizeof(out->conflict_callsign));
    out->conflict_last = m->conf_last;
    out->conflicts = m->st.addr_conflict;
    out->moved = m->st.addr_moved;
}

int fart_mac_shutdown(fart_mac_t *m)
{
    if (m->leaving)
        return -1;
    m->leaving = true;
    m->leave_left = LEAVE_COPIES;
    m->bye_left = 0; /* the copies of shutdown take the place of these */
    /* The MSDUs of an aggregate on air stay until its burst ends. */
    queues_drop(m, m->job.active && m->job.agg ? m->job.q : NULL, true);
    if (!m->hello_on)
        m->shut = true; /* a station that never identifies (tests) */
    if (wake_quiet(m))
        m->shut = true; /* a silent hotspot leaves as it came */
    return 0;
}

bool fart_mac_idle(const fart_mac_t *m)
{
    if (m->state != ST_IDLE || m->resp_pending)
        return false;
    if (m->leaving)
        return m->shut;
    return !m->job.active && m->q_len == 0;
}

bool fart_mac_linked(const fart_mac_t *m)
{
    switch (m->cfg.role) {
    case FART_MAC_ROLE_CLIENT:
        return m->cl.a.state == FART_ASSOC_ASSOCIATED;
    case FART_MAC_ROLE_HOTSPOT:
        for (unsigned k = 0; k < m->nslots; k++)
            if (m->slot[k].used)
                return true;
        return false;
    default:
        for (int i = 0; i < NEIGH_MAX; i++)
            if (m->neigh[i].used && m->neigh[i].n.partner)
                return true;
        return false;
    }
}

void fart_mac_set_tx_enable(fart_mac_t *m, bool enable)
{
    if (!enable)
        fart_mac_leave_end(m);
    m->tx_enable = enable;
}

int fart_mac_leave(fart_mac_t *m)
{
    if (leave_on(m) || !m->tx_enable || !m->hello_on ||
        m->cfg.role != FART_MAC_ROLE_CLIENT ||
        m->cl.a.state != FART_ASSOC_ASSOCIATED)
        return -1;
    m->bye_left = LEAVE_COPIES;
    m->st.leave_start++;
    /* As at shutdown: the MSDUs of an aggregate on air stay until its
     * burst ends, the frame in service is given up in access_step(). */
    queues_drop(m, m->job.active && m->job.agg ? m->job.q : NULL, true);
    /* The association ends now and not after the last copy: a copy that
     * the hotspot heard ended the lease there already. A later JOIN
     * waits until the copies have left (job_fetch()). */
    cl_disassoc(m);
    return 0;
}

bool fart_mac_leaving(const fart_mac_t *m)
{
    return m->bye_left || (m->leaving && !m->shut);
}

void fart_mac_leave_end(fart_mac_t *m)
{
    if (!m->bye_left)
        return;
    m->bye_left = 0;
    m->st.leave_cut++;
    /* a copy that waits for the medium is not sent; one on air ends */
    if (m->job.active && m->job.is_leave && !m->leaving &&
        m->state == ST_IDLE)
        job_end(m);
}

uint32_t fart_mac_leave_time_us(const fart_mac_t *m)
{
    uint64_t slots, copy, other;

    if (!m->timing_ok)
        return 0;
    /* The largest backoff of a LEAVE: LEAVE_CW + 1 slots with random
     * access; with ordered access MGMT_TURNS + 1 turns of a round, and
     * the round itself to reach the open slot. */
    slots = m->cfg.access == FART_MAC_ACCESS_RANDOM
                ? LEAVE_CW + 1u
                : (uint64_t)(MGMT_TURNS + 2u) * m->ring_r;
    copy = m->t.difs + slots * m->t.slot + air(m, LEAVE_LEN_MAX);
    /* One exchange of another station can be on air or reserved when
     * the LEAVE starts: the longest burst, its answer, and EIFS after
     * it when this station could not decode it. */
    other = m->max_burst + m->t.resp_gap + max_z(m->t.ack_air, m->t.ba_air) +
            m->t.eifs;
    return (uint32_t)((other + LEAVE_COPIES * copy) * 1000000ull /
                      m->cfg.sample_rate);
}

int fart_mac_set_hello_interval(fart_mac_t *m, uint32_t ms)
{
    if (ms < FART_MAC_HELLO_MIN_MS || ms > FART_MAC_HELLO_MAX_MS)
        return -1;
    m->cfg.hello_interval_ms = ms;
    m->hello_int = ms2s(m, ms);
    /* The next HELLO soon: it tells the neighbours the new interval (they
     * time us out after 3.5 intervals of the last one we sent). */
    if (m->hello_on && !wake_quiet(m)) {
        fart_sample_t soon = m->now + ms2s(m, HELLO_REPLY_MIN_MS) +
                             rng_range(m, ms2s(m, HELLO_REPLY_MIN_MS));
        if (soon < m->next_hello)
            m->next_hello = soon;
    }
    return 0;
}

uint32_t fart_mac_get_hello_interval(const fart_mac_t *m)
{
    return m->cfg.hello_interval_ms;
}

void fart_mac_set_ipv4(fart_mac_t *m, const uint8_t ipv4[4], uint8_t prefix)
{
    if (ipv4)
        memcpy(m->ipv4, ipv4, 4);
    m->ipv4_prefix = ipv4 ? prefix : 0;
}

int fart_mac_set_pool6(fart_mac_t *m, const uint8_t prefix[16],
                       uint8_t prefix_len, uint8_t client_len)
{
    struct fart_mac_pool *p = &m->cfg.pool;
    uint8_t e[4];
    uint32_t old = m->epoch;

    if (m->cfg.role != FART_MAC_ROLE_HOTSPOT)
        return -1;
    if (client_len && (!prefix || !pool_ipv6_ok(prefix, client_len, prefix_len)))
        return -1;
    if (client_len) {
        memcpy(p->ipv6_prefix, prefix, 16);
        p->ipv6_prefix_len = prefix_len;
    }
    p->ipv6_client_len = client_len;
    /* A new epoch: every client drops its association and asks again
     * (the same way as after a restart of the hotspot). Its slot is
     * still there, so only the IPv6 prefix changes. */
    do {
        rnd(m, e, sizeof(e));
        m->epoch = fart_get32(e);
    } while (m->epoch == 0 || m->epoch == old);
    return 0;
}

int fart_mac_set_uplink(fart_mac_t *m, bool on)
{
    if (m->cfg.role != FART_MAC_ROLE_HOTSPOT)
        return -1;
    m->uplink = on;
    return 0;
}

size_t fart_mac_get_neighbours(const fart_mac_t *m,
                               struct fart_mac_neighbour *out, size_t cap)
{
    size_t n = 0;
    for (int i = 0; i < NEIGH_MAX; i++) {
        if (!m->neigh[i].used)
            continue;
        if (out && n < cap) {
            const struct fart_rate_link *l = m->rate
                ? fart_rate_link_get(m->rate, m->neigh[i].n.addr, 0, false)
                : NULL;

            out[n] = m->neigh[i].n;
            out[n].rate_q_db = l ? fart_rate_estimate(m->rate, l, m->now)
                                 : NAN;
        }
        n++;
    }
    return n;
}

static unsigned qos_enqueue_class(fart_mac_t *m, unsigned cls);
static bool qos_pushout(fart_mac_t *m, unsigned cls);
static void qos_lower_lost(fart_mac_t *m, unsigned cls);
static void qos_insert(fart_mac_t *m, struct txq *q, struct txmsdu *x);

/* A waiting MSDU of `dst` that the new one makes useless gets the bytes
 * of the new one and keeps its place and its age. */
static bool queue_replace(fart_mac_t *m, fart_addr_t dst, uint8_t pt,
                          const uint8_t *msdu, size_t len, unsigned cls)
{
    struct txq *q = m->ops.replaces && len ? txq_get(m, dst, false) : NULL;
    struct txmsdu *last = NULL;
    bool ok = false;

    for (struct txmsdu *x = q ? q->head : NULL; x; x = x->next) {
        bool flow = false;
        /* not one that was on air or that a job holds */
        if (x->has_seq || x->sent || x->done || m->job.msdu == x ||
            x->pt != pt)
            continue;
        bool r = m->ops.replaces(m->user, pt, msdu, len, x->data, x->len,
                                 &flow);
        if (flow) {
            last = x;
            ok = r && x->len == len && x->cls == cls;
        }
    }
    if (!ok)
        return false;
    memcpy(last->data, msdu, len);
    m->st.qos_replaced++;
    return true;
}

/* Put an MSDU of the class `cls` in the queue of `dst`. */
static int queue_msdu(fart_mac_t *m, fart_addr_t dst, uint8_t payload_type,
                      const uint8_t *msdu, size_t len, unsigned cls)
{
    if (queue_replace(m, dst, payload_type, msdu, len, cls))
        return 0;
    /* A broadcast is not acknowledged, so it also is not fragmented into
     * more pieces than one burst can hold; the normal limit applies. */
    if (m->q_len >= m->q_cap && !qos_pushout(m, cls)) {
        qos_lower_lost(m, cls);
        m->st.queue_full++;
        m->st.msdu_dropped++;
        return -1;
    }
    struct txq *q = txq_get(m, dst, true);
    struct txmsdu *x = q ? calloc(1, sizeof(*x) + len) : NULL;
    if (!x) {
        /* no memory, or too many destinations with waiting MSDUs */
        m->st.queue_full++;
        m->st.msdu_dropped++;
        return -1;
    }
    x->dst = dst;
    x->pt = payload_type;
    x->len = len;
    x->enq = m->now;
    x->cls = (uint8_t)cls;
    x->n = m->qos.next++;
    if (len)
        memcpy(x->data, msdu, len);
    if (m->qos.on) {
        qos_insert(m, q, x);
    } else {
        if (q->tail)
            q->tail->next = x;
        else
            q->head = x;
        q->tail = x;
    }
    m->q_len++;
    m->st.msdu_queued++;
    m->st.qos_queued[cls]++;
    return 0;
}

int fart_mac_send(fart_mac_t *m, fart_addr_t dst, uint8_t payload_type,
                  const uint8_t *msdu, size_t len)
{
    return fart_mac_send_class(m, dst, payload_type, msdu, len,
                               FART_MAC_CLASS_BEST_EFFORT);
}

int fart_mac_send_class(fart_mac_t *m, fart_addr_t dst, uint8_t payload_type,
                        const uint8_t *msdu, size_t len, unsigned cls)
{
    if (dst == FART_ADDR_NONE || dst == m->addr || len > m->max_msdu ||
        (len && !msdu) || leave_on(m) || payload_type == FART_PT_RELAY)
        return -1;
    if (wake_quiet(m)) {
        /* a silent hotspot has nobody to send to */
        m->w.st.silent_drop++;
        return -1;
    }
    cls = qos_enqueue_class(m, cls);
    fart_addr_t via = relay_via(m, dst);
    if (via != FART_ADDR_NONE)
        return relay_send(m, via, dst, payload_type, msdu, len, cls);
    if (dst != FART_ADDR_BROADCAST &&
        !partner_of(m, dst, neigh_get(m, dst), true)) {
        m->st.tx_not_partner++;
        return -1;
    }
    return queue_msdu(m, dst, payload_type, msdu, len, cls);
}

/* -------------------------------------------------------------- backoff */

/* The last thing on the medium was the last frame of an exchange:
 * nothing was busy after x_ref, which is the block in which that frame
 * came from the PHY or the block behind its end, whichever is later
 * (frame_tail()). */
static bool after_exchange(const fart_mac_t *m)
{
    return m->cfg.access == FART_MAC_ACCESS_ORDER && m->x_end_ok &&
           m->busy_until <= m->x_ref && m->nav_until <= m->x_ref &&
           m->own_nav <= m->x_ref;
}

static fart_sample_t t_free(const fart_mac_t *m)
{
    fart_sample_t ref = max_t(max_t(m->busy_until, m->nav_until), m->own_nav);

    if (after_exchange(m))
        return max_t(m->x_end + m->t.xifs, m->eifs_until);
    return max_t(ref + m->t.difs, m->eifs_until);
}

/* The last tick whose carrier sense can still be about a frame that
 * ended at `end`. A tick reports the block before it. The block that
 * holds the end is busy, and the block behind it can be: the
 * transmitter of the sender is keyed a little longer than its burst,
 * and the filters of both radios ring. A burst that follows the frame
 * is longer than that and is busy in a later tick as well. */
static fart_sample_t frame_tail(const fart_mac_t *m, fart_sample_t end)
{
    return end + 2u * m->t.block - 1u;
}

/* Frames after which nothing follows: the ACK or BLOCK_ACK that ends an
 * exchange, a broadcast and a management frame. A frame that still
 * reserves the medium, or that asks for a response, is not one. */
static bool frame_closes(const struct fart_frame_hdr *h)
{
    if (h->duration != 0)
        return false;
    switch (h->type) {
    case FART_FT_ACK:
    case FART_FT_BLOCK_ACK:
        return true;
    case FART_FT_DATA:
        return h->dst == FART_ADDR_BROADCAST;
    case FART_FT_RTS:
    case FART_FT_CTS:
    case FART_FT_BLOCK_ACK_REQ:
    case FART_FT_CODED:
        return false;
    default:
        return is_mgmt(h->type);
    }
}

/* ------------------------------------------------------- access order */

/* The open slot is the first one after one exchange in access_open, by
 * a hash of the sequence number in its last frame, which all stations
 * read. The hash is needed: a saturated station sends aggregates of one
 * size, so its sequence numbers go up in equal steps, and the number
 * itself would make the same choice every time. */
static bool frame_open(const fart_mac_t *m, const struct fart_frame_hdr *h,
                       const uint8_t *mpdu, size_t len)
{
    unsigned k = m->cfg.access_open ? m->cfg.access_open
                                    : FART_MAC_DEF_ACCESS_OPEN;

    if ((h->type != FART_FT_ACK && h->type != FART_FT_BLOCK_ACK) || len < 12)
        return true;
    return ((uint16_t)(fart_seqctl_seq(fart_get16(mpdu + 10)) * 40503u) >>
            8) % k == 0;
}

/* A station stays in the order for three times the interval between
 * its last two exchanges, so that it keeps its slot when a round of
 * saturated stations takes long. At least act_win, at most ten times
 * that. All stations hear the same exchanges, so they agree. */
static void act_touch(const fart_mac_t *m, struct act *x)
{
    uint64_t iv = x->used && m->now > x->t ? m->now - x->t : 0;

    x->stay = 3u * iv;
    if (x->stay < m->act_win)
        x->stay = m->act_win;
    if (x->stay > 10u * (uint64_t)m->act_win)
        x->stay = 10u * (uint64_t)m->act_win;
    x->used = true;
    x->t = m->now;
}

static bool act_fresh(const fart_mac_t *m, const struct act *x)
{
    return x->used && m->now < x->t + x->stay;
}

/* Station `a` started the exchange that is over now. `ok`: it ended
 * with its last frame. This station counts itself only then: the others
 * count it when they hear that frame, and a station that takes a slot
 * of the order that the others do not give it collides every time. */
static void act_note(fart_mac_t *m, fart_addr_t a, bool ok)
{
    struct act *e = NULL, *old = NULL;

    /* The order turns only after an exchange that ended. Two stations
     * that collide would else both take themselves for the last one,
     * get the same slot and collide again. */
    if (ok)
        m->last_init = a;
    if (a == m->addr) {
        if (ok)
            act_touch(m, &m->self);
        return;
    }
    for (int i = 0; i < ACT_MAX; i++) {
        struct act *x = &m->act[i];

        if (x->used && x->addr == a) {
            e = x;
            break;
        }
        if (!act_fresh(m, x)) {
            if (!e)
                e = x;
        } else if (!old || x->t < old->t) {
            old = x;
        }
    }
    if (!e)
        e = old;
    if (e->addr != a)
        e->used = false; /* a new station in this place: no interval */
    e->addr = a;
    act_touch(m, e);
}

/* Active stations other than `a`. */
static unsigned act_others(const fart_mac_t *m, fart_addr_t a)
{
    unsigned n = 0;

    for (int i = 0; i < ACT_MAX; i++)
        if (act_fresh(m, &m->act[i]) && m->act[i].addr != a)
            n++;
    return n;
}

/* An exchange of another station ended without its last frame. Its
 * initiator does not count itself then. This station counts it anyway
 * when it may have missed that frame only: the answering station is
 * hidden from it. When it is that station, or hears it, the answer did
 * not come, and counting the initiator would give it a slot that it
 * does not take. Its frames in the open slot then meet the own slots of
 * the others, every time: a client that the hotspot rejected, and that
 * repeats its DATA without an ACK, took the JOIN and ACCEPT frames of a
 * renewal. */
static bool act_missed_end(fart_mac_t *m)
{
    const struct neigh *e;

    if (m->x_peer == m->addr)
        return false;
    e = neigh_get(m, m->x_peer);
    return !e || m->now >= e->n.last_heard + wake_hello_timeout(m, e);
}

/* A station that took part in an exchange a short time ago, as its
 * initiator or as the answering station, counts for the reverse
 * direction grant for two activity times. */
static bool part_fresh(const fart_mac_t *m, const struct act *x)
{
    return x->used && m->now < x->t + 2u * (uint64_t)m->act_win;
}

/* Station `a` took part in an exchange that ended with its last frame.
 * This also counts a station that only answers: its own MSDUs ride in
 * grants, it never starts an exchange, and the order does not count
 * it. */
static void part_note(fart_mac_t *m, fart_addr_t a)
{
    struct act *e = NULL, *old = NULL;

    if (a == FART_ADDR_NONE || a == FART_ADDR_BROADCAST || a == m->addr)
        return;
    for (int i = 0; i < ACT_MAX; i++) {
        struct act *x = &m->part[i];

        if (x->used && x->addr == a) {
            e = x;
            break;
        }
        if (!part_fresh(m, x)) {
            if (!e)
                e = x;
        } else if (!old || x->t < old->t) {
            old = x;
        }
    }
    if (!e)
        e = old;
    e->used = true;
    e->addr = a;
    e->t = m->now;
}

/* A station other than `a` and this one took part in an exchange
 * lately. */
static bool part_others(const fart_mac_t *m, fart_addr_t a)
{
    for (int i = 0; i < ACT_MAX; i++)
        if (part_fresh(m, &m->part[i]) && m->part[i].addr != a &&
            m->part[i].addr != m->addr)
            return true;
    return false;
}

/* The exchange on the air is over: by its last frame or by the idle
 * time after it. */
static void act_commit(fart_mac_t *m, bool ok)
{
    if (m->x_init != FART_ADDR_NONE && ok) {
        part_note(m, m->x_init);
        part_note(m, m->x_peer);
    }
    if (m->x_init != FART_ADDR_NONE &&
        (ok || m->x_init == m->addr || act_missed_end(m)))
        act_note(m, m->x_init, ok);
    m->x_init = FART_ADDR_NONE;
}

/* A frame of our network, heard or sent: who started the exchange it
 * belongs to, and whether it ends it. */
static void act_frame(fart_mac_t *m, const struct fart_frame_hdr *h)
{
    bool resp = h->type == FART_FT_ACK || h->type == FART_FT_BLOCK_ACK ||
                h->type == FART_FT_CTS ||
                (h->type == FART_FT_DATA && (h->flags & FART_FF_RDG));

    if (is_mgmt(h->type)) {
        act_commit(m, false);
        return;
    }
    /* a frame of other stations: the exchange before had no last frame */
    if (m->x_init != h->src && m->x_init != h->dst)
        act_commit(m, false);
    if (m->x_init == FART_ADDR_NONE) {
        m->x_init = resp ? h->dst : h->src;
        m->x_peer = resp ? h->src : h->dst;
        /* an aggregate in a grant continues the exchange of its
         * BLOCK_ACK */
        if (!(h->type == FART_FT_DATA && (h->flags & FART_FF_RDG)))
            m->x_start = m->now;
    }
    if (m->x_init == FART_ADDR_BROADCAST)
        m->x_init = FART_ADDR_NONE;
    if (frame_closes(h))
        act_commit(m, true);
}

/* Slots of this idle period. The active stations have the slots 0 to
 * N - 1 in the order of their addresses, from the one after the
 * initiator of the last exchange, which is the last. Slot N is for all
 * other stations. The order repeats every N + 1 slots. */
static void ring_snapshot(fart_mac_t *m)
{
    bool self = act_fresh(m, &m->self);
    uint16_t me = (uint16_t)(m->addr - m->last_init);
    unsigned n = 0, before = 0;

    for (int i = 0; i < ACT_MAX; i++) {
        const struct act *x = &m->act[i];

        if (!act_fresh(m, x))
            continue;
        n++;
        if (me != 0 && (uint16_t)(x->addr - m->last_init) != 0 &&
            (uint16_t)(x->addr - m->last_init) < me)
            before++;
    }
    /* The open slot is the last one, or the first: then a station that
     * is not in the order gets in while the others are saturated. */
    bool first = !after_exchange(m) || m->x_open;

    m->ring_r = n + (self ? 1u : 0u) + 1u;
    m->ring_member = self;
    m->ring_alone = n == 0;
    m->ring_open = first ? 0 : m->ring_r - 1u;
    m->ring_my = (me == 0 ? n : before) + (first ? 1u : 0u);
}

/* Smallest window. In the ordered access the backoff counts turns, and
 * a new frame has none. */
static uint16_t cw_start(const fart_mac_t *m)
{
    return m->cfg.access == FART_MAC_ACCESS_RANDOM ? m->cfg.cw_min : 0;
}

static void cw_reset(fart_mac_t *m)
{
    m->cw_grown = false;
    m->cw = cw_start(m);
    m->bo_slots_any = false;
    m->fails = m->own_fails = 0;
    m->drops = 0;
}

/* The frame in work was given up: the window starts again. Not so, with
 * the ordered access, for a station that completed no exchange for
 * ORDER_NO_ANSWER activity times (30 s) or never. Its window stays and
 * may grow further with every frame that is given up in a row. Such a
 * station (a client that the hotspot rejected, a station out of range)
 * would else come back to the open slot every few rounds and collide
 * there with the JOIN and ACCEPT frames of the others. A station that
 * had an answer lately starts again: two stations that do not hear each
 * other both lose frames, and a window that stays would let one of them
 * take the medium. */
static void cw_dropped(fart_mac_t *m)
{
    unsigned d = m->drops;

    if (m->cfg.access != FART_MAC_ACCESS_ORDER ||
        (m->self.used && m->now < m->self.t + ORDER_NO_ANSWER * (uint64_t)m->act_win)) {
        cw_reset(m);
        return;
    }
    m->drops = d < ORDER_DROPS_MAX ? d + 1u : d;
    m->cw_grown = true;
    m->bo_slots_any = false;
    m->fails = m->own_fails = 0;
}

static void cw_grow(fart_mac_t *m)
{
    uint32_t cw, max = m->cfg.cw_max;
    bool any;

    if (!m->cw_grown)
        m->fails = m->own_fails = 0;
    m->fails++;
    if (m->sent_member)
        m->own_fails++;
    /* Ordered access. After a failure the station lets a random number
     * of its turns pass: 0 or 1, then 0 to 3 and so on. The turns are
     * those of its own slot, or of the open slot for a station that is
     * not in the order. A frame that fails twice in the own slot, where
     * no other station sends, meets a station that this one does not
     * hear, or one with another order: from then on its repetitions
     * take a random backoff over all slots, as in the random access.
     * While that goes on (it happened in the last activity time) one
     * failure in the own slot is enough. */
    any = m->cfg.access == FART_MAC_ACCESS_ORDER &&
          (m->own_fails >= 2 ||
           (m->own_fails && m->own_bad &&
            m->now < m->own_bad_t + m->act_win));
    if (any) {
        m->own_bad = true;
        m->own_bad_t = m->now;
    }
    if (any && !m->bo_slots_any)
        cw = ORDER_CW_SLOTS;
    else
        cw = 2u * (m->cw_grown ? m->cw : cw_start(m)) + 1u;
    m->bo_slots_any = any;
    if (m->cfg.access == FART_MAC_ACCESS_ORDER && !any) {
        /* A turn comes once in a round on an idle medium, but only once
         * in an exchange on a busy one, so the window stays small:
         * ORDER_CW_TURNS turns, or as many as make ORDER_CW_TURN_SLOTS
         * slots when the round is short. */
        max = ORDER_CW_TURN_SLOTS / m->ring_r;
        if (max < ORDER_CW_TURNS)
            max = ORDER_CW_TURNS;
        /* twice as many for every frame given up in a row */
        max = ((max + 1u) << m->drops) - 1u;
        if (max > m->cfg.cw_max)
            max = m->cfg.cw_max;
    }
    m->cw_grown = true;
    m->cw = (uint16_t)(cw > max ? max : cw);
}

static void draw_backoff(fart_mac_t *m)
{
    fart_sample_t tf = t_free(m);

    if (!m->cw_grown)
        m->cw = cw_start(m);
    m->bo_slots = rng_range(m, (uint32_t)m->cw + 1u);
    m->bo_tfree = tf;
    /* Slots that are already over do not count for the new backoff. */
    m->bo_counted = m->now >= tf ? (m->now - tf) / m->t.slot : 0;
}

/* ------------------------------------------------------ silent hotspot */
/*
 * A hotspot in the mode SILENT or SILENT_ID sends no periodic BEACON
 * while none of its clients is present. It answers a probe with one
 * BEACON. A client probes (HELLO with FART_CAP_SCAN) while it scans,
 * while it hears nothing of its hotspot, and when its renewal is due
 * without a fresh challenge. All the timing of both sides is here; the
 * rest of the MAC calls these functions at a few points:
 *
 *   wake_init()          fart_mac_create(), after the role setup
 *   wake_first_tick()    first tick: the first HELLO / BEACON
 *   wake_rx()            each good frame of this network
 *   wake_hello_rx()      HELLO / BEACON after its TLVs were read
 *   wake_joined()        the hotspot gave a lease
 *   wake_hs_eval()       housekeeping: clients present, sleep, wake
 *   wake_cl_eval()       each tick of a client: probe or not
 *   wake_hello_fetched() a HELLO / BEACON job starts: the next one
 *   wake_hello_tx()      the HELLO / BEACON goes on air: counters
 *   wake_quiet()         the hotspot is silent: no MSDU, no LEAVE
 */
#define NEVER               UINT64_MAX
#define PROBE_FIRST_MS      1000u  /* first probe in [0, 1 s), then 2, 4 ... */
#define PROBE_REPLY_GAP_MS  1000u  /* answer BEACONs at least 1 s apart  */
#define PROBE_K_MAX         16u

static struct slot *slot_find_addr(fart_mac_t *m, fart_addr_t addr);
static void schedule_hello(fart_mac_t *m, fart_sample_t from);

static bool wake_silent_mode(const fart_mac_t *m)
{
    return m->cfg.role == FART_MAC_ROLE_HOTSPOT &&
           m->cfg.beacon_mode != FART_MAC_BEACON_PERIODIC;
}

static bool wake_quiet(const fart_mac_t *m)
{
    return wake_silent_mode(m) && m->w.state == FART_MAC_HS_SILENT;
}

/* The HELLO interval of this station now, ms. */
static uint32_t hello_ms_now(const fart_mac_t *m)
{
    if (m->cfg.role == FART_MAC_ROLE_CLIENT &&
        m->cl.a.state == FART_ASSOC_ASSOCIATED &&
        m->cfg.assoc_hello_interval_ms)
        return m->cfg.assoc_hello_interval_ms;
    return m->cfg.hello_interval_ms;
}

/* Samples for which a station that announced the HELLO interval of `e`
 * stays a neighbour: 3.5 intervals, as in housekeeping(). */
static fart_sample_t wake_hello_timeout(const fart_mac_t *m,
                                        const struct neigh *e)
{
    uint64_t ms = m->cfg.neighbour_timeout_ms;

    if (ms == 0) {
        uint64_t iv = e && e->hello_int_ms ? e->hello_int_ms
                                           : m->cfg.hello_interval_ms;
        ms = iv * 7u / 2u;
    }
    return (fart_sample_t)(ms * m->cfg.sample_rate / 1000u);
}

static fart_sample_t wake_id_interval(const fart_mac_t *m)
{
    return (fart_sample_t)m->cfg.id_interval_s * m->cfg.sample_rate;
}

/* Hotspot: is the client of slot k present? */
static bool wake_present(fart_mac_t *m, unsigned k)
{
    const struct slot *sl = &m->slot[k];
    fart_sample_t to;

    if (!sl->used || !sl->active)
        return false;
    if (m->cfg.presence_timeout_ms)
        to = (fart_sample_t)m->cfg.presence_timeout_ms *
             m->cfg.sample_rate / 1000u;
    else
        to = wake_hello_timeout(m, neigh_get(m, sl->addr));
    return m->w.heard[k] + to >= m->now;
}

/* Hotspot, silent: the next BEACON that is due (answer, identification). */
static fart_sample_t wake_silent_next(const fart_mac_t *m)
{
    fart_sample_t t = m->w.reply_at;

    if (m->cfg.beacon_mode == FART_MAC_BEACON_SILENT_ID && m->w.id_at < t)
        t = m->w.id_at;
    return t;
}

/* Hotspot: answer with a BEACON soon. One BEACON serves all the probes
 * that came before it. */
static void wake_reply(fart_mac_t *m, fart_sample_t end)
{
    struct wake *w = &m->w;
    fart_sample_t t = end + ms2s(m, HELLO_REPLY_MIN_MS) +
                      rng_range(m, ms2s(m, HELLO_REPLY_MAX_MS -
                                           HELLO_REPLY_MIN_MS));
    fart_sample_t gap = w->last_bcn + ms2s(m, PROBE_REPLY_GAP_MS);

    if (w->bcn_sent && t < gap)
        t = gap;
    if (t < w->reply_at)
        w->reply_at = t;
    if (t < m->next_hello)
        m->next_hello = t;
}

/* Hotspot: count the clients, go to sleep or wake up. */
static void wake_hs_eval(fart_mac_t *m)
{
    struct wake *w = &m->w;
    unsigned act = 0, pres = 0;

    for (unsigned k = 0; k < m->nslots; k++) {
        if (m->slot[k].used && m->slot[k].active)
            act++;
        if (wake_present(m, k))
            pres++;
    }
    w->st.clients_active = act;
    w->st.clients_present = pres;
    if (!wake_silent_mode(m))
        return;
    uint8_t want = pres ? FART_MAC_HS_AWAKE : FART_MAC_HS_SILENT;
    if (want == w->state)
        return;
    w->state = want;
    w->st.since = m->now;
    if (want == FART_MAC_HS_AWAKE) {
        w->st.wakes++;
        /* The client has the challenge of the BEACON it answered: the
         * periodic BEACON starts one interval from now. */
        schedule_hello(m, m->now);
        if (w->reply_at < m->next_hello)
            m->next_hello = w->reply_at;
    } else {
        size_t q = m->q_len;

        w->st.sleeps++;
        m->next_hello = wake_silent_next(m);
        /* nobody to send them to */
        queues_drop(m, m->job.active && m->job.agg ? m->job.q : NULL, true);
        w->st.silent_drop += q - m->q_len;
    }
}

/* Client: probe or not. */
static void wake_cl_eval(fart_mac_t *m)
{
    struct client *c = &m->cl;
    struct wake *w = &m->w;
    bool want = false;

    switch (c->a.state) {
    case FART_ASSOC_SCAN:
        /* no probe while the answers to the last one are collected */
        want = !c->collecting;
        break;
    case FART_ASSOC_ASSOCIATED: {
        bool fresh = c->chal_ok && m->now < c->chal_until;
        fart_sample_t to = wake_hello_timeout(m, neigh_get(m, c->a.hotspot));
        /* nothing of the hotspot for 3.5 of its intervals, or the
         * renewal waits for a BEACON */
        want = m->now > w->hs_heard + to ||
               (!c->waiting && !c->join_due && m->now >= c->renew_at &&
                !fresh);
        break;
    }
    default:
        break;
    }
    if (want == w->st.probing)
        return;
    w->st.probing = want;
    if (want) {
        fart_sample_t t = m->now + rng_range(m, ms2s(m, PROBE_FIRST_MS));

        w->probe_k = 0;
        w->st.probe_interval_ms = 0;
        if (m->hello_on && t < m->next_hello)
            m->next_hello = t;
    }
}

static void wake_init(fart_mac_t *m)
{
    struct wake *w = &m->w;

    memset(w, 0, sizeof(*w));
    w->reply_at = w->id_at = NEVER;
    if (m->cfg.id_interval_s == 0 ||
        m->cfg.id_interval_s > FART_MAC_HELLO_MAX_MS / 1000u)
        m->cfg.id_interval_s = m->cfg.id_interval_s ?
                               FART_MAC_HELLO_MAX_MS / 1000u :
                               FART_MAC_DEF_ID_INTERVAL_S;
    if (m->cfg.scan_max_ms == 0)
        m->cfg.scan_max_ms = FART_MAC_DEF_SCAN_MAX_MS;
    if (m->cfg.scan_max_ms < PROBE_FIRST_MS)
        m->cfg.scan_max_ms = PROBE_FIRST_MS;
    if (m->cfg.scan_max_ms > FART_MAC_HELLO_MAX_MS)
        m->cfg.scan_max_ms = FART_MAC_HELLO_MAX_MS;
    if (m->cfg.assoc_hello_interval_ms > FART_MAC_HELLO_MAX_MS)
        m->cfg.assoc_hello_interval_ms = FART_MAC_HELLO_MAX_MS;
    if (m->cfg.assoc_hello_interval_ms &&
        m->cfg.assoc_hello_interval_ms < FART_MAC_HELLO_MIN_MS)
        m->cfg.assoc_hello_interval_ms = FART_MAC_HELLO_MIN_MS;
    w->st.mode = m->cfg.role == FART_MAC_ROLE_HOTSPOT ? m->cfg.beacon_mode
                                                       : 0;
    if (m->cfg.role == FART_MAC_ROLE_HOTSPOT)
        w->state = wake_silent_mode(m) ? FART_MAC_HS_SILENT
                                       : FART_MAC_HS_PERIODIC;
    /* a client starts in SCAN: its first HELLO is the first probe */
    w->st.probing = m->cfg.role == FART_MAC_ROLE_CLIENT;
}

/* First tick: fart_mac_tick() has drawn the first HELLO in [0, 1 s). A
 * silent hotspot sends nothing, in SILENT_ID its identification. */
static void wake_first_tick(fart_mac_t *m)
{
    if (!wake_silent_mode(m))
        return;
    m->w.st.since = m->now;
    if (m->cfg.beacon_mode == FART_MAC_BEACON_SILENT_ID)
        m->w.id_at = m->next_hello;
    m->next_hello = wake_silent_next(m);
}

/* A good frame of this network from `src`. */
static void wake_rx(fart_mac_t *m, fart_addr_t src, fart_sample_t end)
{
    struct wake *w = &m->w;

    if (m->cfg.role == FART_MAC_ROLE_CLIENT) {
        if (m->cl.a.state != FART_ASSOC_SCAN && src == m->cl.a.hotspot &&
            end > w->hs_heard)
            w->hs_heard = end;
        return;
    }
    if (m->cfg.role != FART_MAC_ROLE_HOTSPOT)
        return;
    struct slot *sl = slot_find_addr(m, src);
    if (!sl)
        return;
    unsigned k = (unsigned)(sl - m->slot);
    bool was = wake_present(m, k);
    if (end > w->heard[k])
        w->heard[k] = end;
    if (!was && wake_silent_mode(m)) {
        /* back after a pause: tell it at once that we are here */
        wake_reply(m, end);
        wake_hs_eval(m);
    }
}

/* A HELLO or BEACON that passed the policy. `is_new`: a new neighbour. */
static void wake_hello_rx(fart_mac_t *m, const struct fart_frame_hdr *h,
                          const uint8_t *tlv, size_t tlv_len, bool is_new,
                          fart_sample_t end)
{
    const uint8_t *v;
    size_t vl;
    uint32_t caps = 0;

    if (fart_mac_tlv_find(tlv, tlv_len, FART_TLV_CAPS, &v, &vl) == 0 &&
        vl >= 4)
        caps = fart_get32(v);
    if (h->type != FART_FT_HELLO)
        return; /* two hotspots do not wake each other */
    if (caps & FART_CAP_SCAN) {
        m->w.st.probes_rx++;
        wake_reply(m, end);
    } else if (is_new && (caps & FART_CAP_CLIENT)) {
        /* a new client does not know us; the HELLO of a peer does not
         * wake a hotspot */
        wake_reply(m, end);
    }
}

/* The hotspot gave the client of slot k a lease (JOIN at `end`). */
static void wake_joined(fart_mac_t *m, unsigned k, fart_sample_t end)
{
    if (k >= FART_MAC_CLIENTS_MAX)
        return;
    m->w.heard[k] = end;
    wake_hs_eval(m);
}

/* A HELLO or BEACON job starts now: when is the next one due? */
static void wake_hello_fetched(fart_mac_t *m)
{
    struct wake *w = &m->w;

    if (m->cfg.role == FART_MAC_ROLE_HOTSPOT) {
        bool periodic = !wake_silent_mode(m) ||
                        w->state == FART_MAC_HS_AWAKE;

        w->kind = m->now >= w->reply_at ? 1 : periodic ? 0 : 2;
        w->reply_at = NEVER;
        /* every BEACON identifies the hotspot */
        if (m->cfg.beacon_mode == FART_MAC_BEACON_SILENT_ID)
            w->id_at = m->now + wake_id_interval(m);
        if (periodic)
            schedule_hello(m, m->now);
        else
            m->next_hello = wake_silent_next(m);
        return;
    }
    if (m->cfg.role == FART_MAC_ROLE_CLIENT && w->st.probing) {
        uint32_t sh = w->probe_k + 1u < PROBE_K_MAX ? w->probe_k + 1u
                                                    : PROBE_K_MAX;
        uint64_t d = (uint64_t)PROBE_FIRST_MS << sh;

        if (d > m->cfg.scan_max_ms)
            d = m->cfg.scan_max_ms;
        if (w->probe_k < PROBE_K_MAX)
            w->probe_k++;
        w->st.probe_interval_ms = (uint32_t)d;
        /* d +/- 25 %, so that the probes of two clients do not lock */
        m->next_hello = m->now + ms2s(m, d * 3u / 4u) +
                        rng_range(m, ms2s(m, d / 2u) + 1u);
        return;
    }
    schedule_hello(m, m->now);
}

/* A HELLO or BEACON goes on air now. */
static void wake_hello_tx(fart_mac_t *m, uint8_t type)
{
    struct wake *w = &m->w;

    if (type == FART_FT_BEACON) {
        w->bcn_sent = true;
        w->last_bcn = m->now;
        if (w->kind == 1)
            w->st.tx_beacon_reply++;
        else if (w->kind == 2)
            w->st.tx_beacon_id++;
        else
            w->st.tx_beacon_periodic++;
    } else if (type == FART_FT_HELLO && w->probe_built) {
        w->st.probes_tx++;
    }
}

void fart_mac_get_wake(const fart_mac_t *m, struct fart_mac_wake *out)
{
    *out = m->w.st;
    out->hs_state = m->cfg.role == FART_MAC_ROLE_HOTSPOT ? m->w.state
                                                          : FART_MAC_HS_OFF;
}

const char *fart_mac_hs_state_name(int state)
{
    switch (state) {
    case FART_MAC_HS_PERIODIC: return "periodic";
    case FART_MAC_HS_SILENT:   return "silent";
    case FART_MAC_HS_AWAKE:    return "awake";
    default:                   return "off";
    }
}

const char *fart_mac_beacon_mode_name(int mode)
{
    switch (mode) {
    case FART_MAC_BEACON_SILENT:    return "silent";
    case FART_MAC_BEACON_SILENT_ID: return "silent-id";
    default:                        return "periodic";
    }
}

/* ------------------------------------------------- hotspot: client slots */

/* FART_REQ_* bits this hotspot can assign. */
static uint16_t hs_offer(const fart_mac_t *m)
{
    const struct fart_mac_pool *p = &m->cfg.pool;

    return (uint16_t)((p->ipv4_count ? FART_REQ_IPV4 : 0) |
                      (p->ipv6_client_len ? FART_REQ_IPV6 : 0) |
                      (p->ipn_count ? FART_REQ_DTN_IPN : 0) |
                      (m->dtn_domain[0] ? FART_REQ_DTN_EID : 0));
}

/* The addresses of slot k. Each returns false if the pool is off. */
static bool slot_ipv4(const fart_mac_t *m, unsigned k, uint8_t out[4])
{
    if (m->cfg.pool.ipv4_count == 0)
        return false;
    uint32_t a = be32(m->cfg.pool.ipv4_first) + k;
    out[0] = (uint8_t)(a >> 24);
    out[1] = (uint8_t)(a >> 16);
    out[2] = (uint8_t)(a >> 8);
    out[3] = (uint8_t)a;
    return true;
}

static bool slot_ipv6(const fart_mac_t *m, unsigned k, uint8_t out[16])
{
    const struct fart_mac_pool *p = &m->cfg.pool;
    uint32_t v = k + 1; /* sub-prefix 0 stays with the hotspot */

    if (p->ipv6_client_len == 0)
        return false;
    /* a pool that was made smaller at run time has no prefix for the
     * last slots */
    if (p->ipv6_client_len - p->ipv6_prefix_len < 32 &&
        (v >> (p->ipv6_client_len - p->ipv6_prefix_len)))
        return false;
    /* the pool prefix, with the bits behind it cleared */
    for (unsigned i = 0; i < 16; i++) {
        unsigned keep = p->ipv6_prefix_len > 8 * i ?
                        p->ipv6_prefix_len - 8 * i : 0;
        uint8_t mask = keep >= 8 ? 0xFF : (uint8_t)(0xFF00u >> keep);
        out[i] = p->ipv6_prefix[i] & mask;
    }
    /* v in the bits [ipv6_prefix_len, ipv6_client_len), LSB last */
    for (unsigned b = 0; b < 32 && (v >> b); b++) {
        int pos = (int)p->ipv6_client_len - 1 - (int)b;
        if (pos < (int)p->ipv6_prefix_len)
            break;
        if ((v >> b) & 1u)
            out[pos / 8] |= (uint8_t)(0x80u >> (pos % 8));
    }
    return true;
}

static bool slot_ipn(const fart_mac_t *m, unsigned k, uint64_t *n)
{
    if (m->cfg.pool.ipn_count == 0)
        return false;
    *n = m->cfg.pool.ipn_first + k;
    return true;
}

/* "dtn://<callsign>.<domain>/": lower case, '/' of a callsign as '_'.
 * A node name can not have a '/'. The '_' is no character of a
 * callsign, so two callsigns never get one name: with '-' in its place
 * the guest N0CALL-P had the name of N0CALL/P. */
static void slot_eid(const fart_mac_t *m, const struct slot *sl, char *out,
                     size_t cap)
{
    char cs[FART_MAC_CALLSIGN_MAX + 1];
    size_t i;

    for (i = 0; sl->callsign[i]; i++) {
        char ch = sl->callsign[i];
        cs[i] = ch == '/' ? '_' : (ch >= 'A' && ch <= 'Z') ? (char)(ch + 32)
                                                           : ch;
    }
    cs[i] = '\0';
    snprintf(out, cap, "dtn://%s.%s/", cs, m->dtn_domain);
}

/* A slot whose IPv4 address is the one of the hotspot or of the gateway
 * is never given to a client. */
static bool slot_usable(const fart_mac_t *m, unsigned k)
{
    uint8_t a[4];

    if (!slot_ipv4(m, k, a))
        return true;
    if (m->ipv4_prefix && memcmp(a, m->ipv4, 4) == 0)
        return false;
    return memcmp(a, m->cfg.pool.gateway, 4) != 0;
}

static struct slot *slot_find_addr(fart_mac_t *m, fart_addr_t addr)
{
    for (unsigned k = 0; k < m->nslots; k++)
        if (m->slot[k].used && m->slot[k].active && m->slot[k].addr == addr)
            return &m->slot[k];
    return NULL;
}

/* Is the slot a a better one to give away than b? A guest goes before
 * a verified client, then the one with the older JOIN. */
static bool slot_goes_first(const struct slot *a, const struct slot *b)
{
    bool va = a->auth == FART_AUTH_VERIFIED, vb = b->auth == FART_AUTH_VERIFIED;

    return va != vb ? !va : a->last < b->last;
}

/* The slot for a station: its old slot, else the slot of the IPv4
 * address it asks for, else the first free slot, else the slot of a
 * client that is gone (slot_goes_first()). When all leases run, a
 * verified station takes the slot of the guest with the oldest JOIN, so
 * guests can not keep the verified stations out. -1 = no slot. */
static int slot_get(fart_mac_t *m, const uint8_t ident[FART_AUTH_KEYID_LEN],
                    bool verified, const uint8_t *hint)
{
    int old = -1, guest = -1;

    for (unsigned k = 0; k < m->nslots; k++) {
        const struct slot *sl = &m->slot[k];
        if (sl->used && (sl->auth == FART_AUTH_VERIFIED) == verified &&
            memcmp(sl->ident, ident, FART_AUTH_KEYID_LEN) == 0)
            return (int)k;
    }
    if (hint && m->cfg.pool.ipv4_count) {
        uint32_t k = be32(hint) - be32(m->cfg.pool.ipv4_first);
        if (k < m->nslots && slot_usable(m, k) && !m->slot[k].used)
            return (int)k;
    }
    for (unsigned k = 0; k < m->nslots; k++) {
        const struct slot *sl = &m->slot[k];
        if (!slot_usable(m, k))
            continue;
        if (!sl->used)
            return (int)k;
        if (!sl->active) {
            if (old < 0 || slot_goes_first(sl, &m->slot[old]))
                old = (int)k;
        } else if (verified && sl->auth != FART_AUTH_VERIFIED &&
                   (guest < 0 || sl->last < m->slot[guest].last)) {
            guest = (int)k;
        }
    }
    if (old < 0 && guest >= 0) {
        old = guest;
        event(m, FART_MAC_EV_CLIENT_LEFT, m->slot[old].addr);
    }
    if (old >= 0)
        memset(&m->slot[old], 0, sizeof(m->slot[old]));
    return old;
}

static void hs_new_challenge(fart_mac_t *m)
{
    memcpy(m->chal_prev, m->chal, sizeof(m->chal));
    rnd(m, m->chal, sizeof(m->chal));
    m->chal_at = m->now;
}

static void hs_init(fart_mac_t *m)
{
    const struct fart_mac_pool *p = &m->cfg.pool;
    uint8_t e[4];
    uint64_t n = FART_MAC_CLIENTS_MAX;

    if (p->ipv4_count && p->ipv4_count < n)
        n = p->ipv4_count;
    if (p->ipv6_client_len) {
        unsigned bits = p->ipv6_client_len - p->ipv6_prefix_len;
        if (bits < 7 && (1u << bits) - 1u < n)
            n = (1u << bits) - 1u;
    }
    if (p->ipn_count && p->ipn_count < n)
        n = p->ipn_count;
    m->nslots = (unsigned)n;
    m->rej_tokens = REJECT_BURST * 1000u;
    rnd(m, m->chal, sizeof(m->chal));
    do {
        rnd(m, e, sizeof(e));
        m->epoch = fart_get32(e);
    } while (m->epoch == 0);
}

/* Hotspot, a few times per second: new challenge, leases, REJECT budget. */
static void hs_housekeeping(fart_mac_t *m)
{
    if (m->now - m->chal_at >=
        (fart_sample_t)m->cfg.challenge_lifetime_s * m->cfg.sample_rate) {
        hs_new_challenge(m);
        m->chal_prev_ok = true;
    }
    for (unsigned k = 0; k < m->nslots; k++) {
        struct slot *sl = &m->slot[k];
        if (sl->used && sl->active && m->now >= sl->lease_until) {
            sl->active = false;
            m->st.lease_expired++;
            event(m, FART_MAC_EV_CLIENT_LEFT, sl->addr);
        }
    }
    m->rej_tokens += 1000u * HOUSEKEEP_MS / REJECT_REFILL_MS;
    if (m->rej_tokens > REJECT_BURST * 1000u)
        m->rej_tokens = REJECT_BURST * 1000u;
}

/* ----------------------------------------------------- client: timers */

/* The association is over. The client scans again; it keeps the IPv4
 * address as a wish for the next JOIN. */
static void cl_disassoc(fart_mac_t *m)
{
    struct client *c = &m->cl;
    fart_addr_t hs = c->a.hotspot;
    bool was = c->a.state == FART_ASSOC_ASSOCIATED;
    uint8_t reason = c->a.reject_reason;

    memset(&c->a, 0, sizeof(c->a));
    c->a.state = FART_ASSOC_SCAN;
    c->a.reject_reason = reason;
    c->join_due = false;
    c->waiting = false;
    c->renew_ev = false;
    c->chal_ok = false;
    c->attempts = 0;
    c->collecting = false;
    if (c->ipv4_assigned) {
        c->ipv4_assigned = false;
        m->ipv4_prefix = 0;
    }
    partners_eval(m);
    if (was)
        event(m, FART_MAC_EV_DISASSOCIATED, hs);
}

/* No answer to a JOIN: wait 1, 2, 4 ... 60 s (+/- 50 %) and try again. */
static void cl_join_timeout(fart_mac_t *m)
{
    struct client *c = &m->cl;
    uint32_t sh = c->attempts < 6 ? c->attempts : 6;
    uint32_t d = JOIN_RETRY_MIN_MS << sh;

    if (d > JOIN_RETRY_MAX_MS)
        d = JOIN_RETRY_MAX_MS;
    c->attempts++;
    c->waiting = false;
    fart_sample_t at = m->now + ms2s(m, d / 2u) + rng_range(m, ms2s(m, d));
    if (c->a.state == FART_ASSOC_ASSOCIATED)
        c->renew_at = at;
    else
        c->join_at = at;
}

static void cl_step(fart_mac_t *m)
{
    struct client *c = &m->cl;
    bool fresh = c->chal_ok && m->now < c->chal_until;

    if (leave_on(m))
        return;
    switch (c->a.state) {
    case FART_ASSOC_JOINING:
        if (c->waiting) {
            if (m->now >= c->reply_deadline)
                cl_join_timeout(m);
        } else if (!c->join_due && m->now >= c->join_at) {
            if (fresh)
                c->join_due = true;
            else
                cl_disassoc(m); /* no BEACON any more: scan */
        }
        break;
    case FART_ASSOC_ASSOCIATED:
        if (m->now >= c->a.lease_until) {
            m->st.lease_expired++;
            cl_disassoc(m);
            break;
        }
        if (c->waiting) {
            if (m->now >= c->reply_deadline)
                cl_join_timeout(m);
        } else if (!c->join_due && m->now >= c->renew_at) {
            if (!c->renew_ev) {
                c->renew_ev = true;
                event(m, FART_MAC_EV_LEASE_RENEW, c->a.hotspot);
            }
            /* Without a fresh challenge the renewal waits for the next
             * BEACON. If none comes, the lease runs out. */
            if (fresh)
                c->join_due = true;
        }
        break;
    case FART_ASSOC_REJECTED:
        if (net_best(m, c->a.hotspot)) {
            /* another network to try while this one keeps us out */
            cl_disassoc(m);
        } else if (m->now >= c->join_at) {
            c->a.state = FART_ASSOC_JOINING;
            c->waiting = false;
        }
        break;
    case FART_ASSOC_SCAN:
        if (!c->collecting) {
            if (net_best(m, FART_ADDR_NONE)) {
                /* the answers of all hotspots in range come within
                 * HELLO_REPLY_MAX_MS of the probe */
                c->collecting = true;
                c->collect_until = m->now + ms2s(m, NET_COLLECT_MS);
            }
        } else if (m->now >= c->collect_until) {
            const struct net *x = net_best(m, FART_ADDR_NONE);

            c->collecting = false;
            if (x)
                cl_join_net(m, x);
        }
        break;
    default:
        break;
    }
}

void fart_mac_get_assoc(const fart_mac_t *m, struct fart_mac_assoc *out)
{
    *out = m->cl.a;
    out->want_any = m->cfg.role == FART_MAC_ROLE_CLIENT && m->cl.want_any;
    if (m->cfg.role == FART_MAC_ROLE_HOTSPOT)
        out->uplink = m->uplink;
    memcpy(out->want, m->cl.want, sizeof(out->want));
}

size_t fart_mac_get_clients(const fart_mac_t *m, struct fart_mac_client *out,
                            size_t cap)
{
    size_t n = 0;

    for (unsigned k = 0; k < m->nslots; k++) {
        const struct slot *sl = &m->slot[k];
        if (!sl->used)
            continue;
        if (out && n < cap) {
            struct fart_mac_client *c = &out[n];

            memset(c, 0, sizeof(*c));
            c->addr = sl->addr;
            memcpy(c->callsign, sl->callsign, sizeof(c->callsign));
            c->auth = sl->auth;
            if (sl->auth == FART_AUTH_VERIFIED)
                memcpy(c->key_id, sl->ident, sizeof(c->key_id));
            c->active = sl->active;
            c->present = wake_present((fart_mac_t *)m, k);
            c->lease_until = sl->lease_until;
            if (sl->granted & FART_REQ_IPV4) {
                c->has_ipv4 = slot_ipv4(m, k, c->ipv4);
                c->ipv4_prefix = m->cfg.pool.ipv4_prefix;
            }
            if (sl->granted & FART_REQ_IPV6) {
                c->has_ipv6 = slot_ipv6(m, k, c->ipv6);
                c->ipv6_len = m->cfg.pool.ipv6_client_len;
            }
            if (sl->granted & FART_REQ_DTN_IPN)
                c->has_ipn = slot_ipn(m, k, &c->ipn);
            if (sl->granted & FART_REQ_DTN_EID)
                slot_eid(m, sl, c->dtn_eid, sizeof(c->dtn_eid));
        }
        n++;
    }
    return n;
}

/* --------------------------------------------------------------- frames */

static void hdr_init(const fart_mac_t *m, struct fart_frame_hdr *h,
                     uint8_t type, fart_addr_t dst, uint16_t dur)
{
    h->version = FART_MAC_VERSION;
    h->type = type;
    h->flags = 0;
    h->network_id = m->cfg.network_id;
    h->dst = dst;
    h->src = m->addr;
    h->duration = dur;
}

/* Add the callsign field to a finished frame, if it is configured.
 * The buffer has room for it. Returns the new length. */
static size_t add_callsign(const fart_mac_t *m, uint8_t *buf, size_t len)
{
    if (len == 0 || m->id_len == 0)
        return len;
    memcpy(buf + len, m->id_field, m->id_len);
    buf[1] |= FART_FF_CALLSIGN;
    return len + m->id_len;
}

/* Our PUBKEY, if somebody asked for it, and the key ids of the
 * strangers whose public key we want (`request`), into a HELLO, BEACON
 * or JOIN in work. key_tlvs_sent() closes the books when it has left. */
static void key_tlvs_put(fart_mac_t *m, uint8_t *buf, size_t cap,
                         size_t *len, bool request)
{
    uint8_t ids[4 * FART_AUTH_KEYID_LEN];
    size_t n = 0;

    m->key_show_built = false;
    if (m->key_show && m->sign && m->have_pub &&
        fart_tlv_put(buf, cap, len, FART_TLV_PUBKEY, m->cfg.auth_pubkey,
                     FART_AUTH_PUBKEY_LEN) == 0)
        m->key_show_built = true;
    m->poke_built = 0;
    for (unsigned i = 0; request && i < m->n_poke; i++) {
        memcpy(ids + n * FART_AUTH_KEYID_LEN, m->poke[i], FART_AUTH_KEYID_LEN);
        n++;
        m->poke_built++;
    }
    for (unsigned i = 0; i < FART_MAC_STRANGERS_MAX; i++) {
        struct stranger *x = &m->strangers[i];

        x->req_built = false;
        if (request && x->used && x->req_left && !x->s.has_pub &&
            n < sizeof(ids) / FART_AUTH_KEYID_LEN) {
            memcpy(ids + n * FART_AUTH_KEYID_LEN, x->s.key_id,
                   FART_AUTH_KEYID_LEN);
            x->req_built = true;
            n++;
        }
    }
    if (n && fart_tlv_put(buf, cap, len, FART_TLV_KEY_REQUEST, ids,
                          n * FART_AUTH_KEYID_LEN) != 0) {
        m->poke_built = 0;
        for (unsigned i = 0; i < FART_MAC_STRANGERS_MAX; i++)
            m->strangers[i].req_built = false;
    }
}

/* The HELLO, BEACON or JOIN in work has left. */
static void key_tlvs_sent(fart_mac_t *m)
{
    if (m->key_show_built) {
        m->key_show_built = false;
        m->key_show = false;
        m->key_shown = true;
        m->key_shown_at = m->now;
        m->st.pubkey_tx++;
    }
    if (m->poke_built) {
        m->st.key_req_tx += m->poke_built;
        m->n_poke = 0;
        m->poke_built = 0;
    }
    for (unsigned i = 0; i < FART_MAC_STRANGERS_MAX; i++) {
        struct stranger *x = &m->strangers[i];

        if (!x->req_built)
            continue;
        x->req_built = false;
        if (x->req_left)
            x->req_left--;
        x->req_at = m->now;
        m->st.key_req_tx++;
    }
}

static size_t build_hello(fart_mac_t *m, uint8_t *buf, size_t cap,
                          uint8_t type)
{
    struct fart_frame_hdr h;
    uint8_t v[8];

    bool beacon = type == FART_FT_BEACON;
    bool probe = type == FART_FT_HELLO &&
                 m->cfg.role == FART_MAC_ROLE_CLIENT && m->w.st.probing;

    m->w.probe_built = probe;
    hdr_init(m, &h, type, FART_ADDR_BROADCAST, 0);
    size_t len = fart_frame_build_hello(buf, cap, &h, m->uid);
    if (len == 0)
        return 0;
    /* The order is the order of importance: a TLV that does not fit in
     * the MPDU is left out. */
    size_t cl = strlen(m->callsign);
    if (cl)
        fart_tlv_put(buf, cap, &len, FART_TLV_CALLSIGN,
                     (const uint8_t *)m->callsign, cl);
    v[0] = addr_flags(m);
    fart_tlv_put(buf, cap, &len, FART_TLV_ADDR, v, 1);
    if (beacon) {
        /* AP_INFO: see mac_frame.h */
        uint8_t ap[FART_AP_INFO_FIXED_LEN + FART_NET_NAME_MAX];
        size_t nl = strlen(m->net_name);

        ap[0] = (m->cfg.auth_mode == FART_MAC_AUTH_REQUIRE ? FART_AP_F_CLOSED
                                                           : 0) |
                (m->uplink ? FART_AP_F_UPLINK : 0);
        fart_put16(ap + 1, hs_offer(m));
        fart_put16(ap + 3, (uint16_t)m->cfg.challenge_lifetime_s);
        fart_put32(ap + 5, m->epoch);
        memcpy(ap + 9, m->chal, FART_AUTH_NONCE_LEN);
        memcpy(ap + FART_AP_INFO_FIXED_LEN, m->net_name, nl);
        fart_tlv_put(buf, cap, &len, FART_TLV_AP_INFO, ap,
                     FART_AP_INFO_FIXED_LEN + nl);
    }
    if (m->ipv4_prefix) {
        memcpy(v, m->ipv4, 4);
        v[4] = m->ipv4_prefix;
        fart_tlv_put(buf, cap, &len, FART_TLV_IPV4, v, 5);
    }
    fart_put32(v, FART_CAP_FRAG | FART_CAP_RTS_CTS |
                  ((m->cfg.flags & FART_MAC_F_NO_BLOCK_ACK)
                       ? 0 : FART_CAP_BLOCK_ACK) |
                  ((m->cfg.flags & FART_MAC_F_HARQ) ? FART_CAP_HARQ : 0) |
                  ((m->cfg.flags & FART_MAC_F_HARQ_IR) ? FART_CAP_HARQ_IR
                                                       : 0) |
                  ((m->cfg.flags & FART_MAC_F_ACK_BER) ? FART_CAP_ACK_BER : 0) |
                  ((m->cfg.flags & FART_MAC_F_HC) ? FART_CAP_HC : 0) |
                  ((m->cfg.flags & FART_MAC_F_HC_ULA) ? FART_CAP_HC_ULA : 0) |
                  ((m->cfg.flags & FART_MAC_F_RDG) ? FART_CAP_RDG : 0) |
                  (m->resp_on ? FART_CAP_RESP_PROFILE : 0) |
                  (m->rate ? FART_CAP_RATE : 0) |
                  FART_CAP_ADDR | (beacon ? FART_CAP_AP : 0) |
                  (m->cfg.auth_mode == FART_MAC_AUTH_REQUIRE
                       ? FART_CAP_AUTH_REQ : 0) |
                  (probe ? FART_CAP_SCAN : 0) |
                  (m->cfg.role == FART_MAC_ROLE_CLIENT ? FART_CAP_CLIENT : 0) |
                  ((m->cfg.flags & FART_MAC_F_RELAY) && beacon
                       ? FART_CAP_RELAY : 0) |
                  ((m->cfg.flags & FART_MAC_F_RELAY) &&
                   (m->cfg.flags & FART_MAC_F_COPE) ? FART_CAP_COPE : 0));
    fart_put16(v + 4, (uint16_t)(m->cfg.max_mpdu > 0xFFFFu ? 0xFFFFu
                                                           : m->cfg.max_mpdu));
    fart_tlv_put(buf, cap, &len, FART_TLV_CAPS, v, 6);
    if (m->cfg.phy_list_n)
        fart_tlv_put(buf, cap, &len, FART_TLV_PHY_LIST, m->cfg.phy_list,
                     m->cfg.phy_list_n);
    uint32_t hi = hello_ms_now(m) / 100u;
    fart_put16(v, (uint16_t)(hi > 0xFFFFu ? 0xFFFFu : hi));
    fart_tlv_put(buf, cap, &len, FART_TLV_HELLO_INT, v, 2);
    key_tlvs_put(m, buf, cap, &len, type != FART_FT_LEAVE);
    /* Reports of address conflicts between neighbours. They leave the
     * list when this frame has left (job_done()). */
    m->notice_built = 0;
    if (type != FART_FT_LEAVE) {
        for (unsigned i = 0; i < m->n_notice; i++) {
            fart_put16(v, m->notice[i].addr);
            fart_put32(v + 2, m->notice[i].uid);
            if (fart_tlv_put(buf, cap, &len, FART_TLV_ADDR_CONFLICT, v,
                             6) != 0)
                break;
            m->notice_built = i + 1;
        }
    }
    return len;
}

/* JOIN: the client asks the hotspot for an association. */
static size_t build_join(fart_mac_t *m, uint8_t *buf, size_t cap)
{
    struct client *c = &m->cl;
    struct fart_frame_hdr h;
    uint8_t v[8];

    rnd(m, c->nonce, sizeof(c->nonce));
    hdr_init(m, &h, FART_FT_JOIN, c->a.hotspot, 0);
    size_t len = fart_frame_build_hello(buf, cap, &h, m->uid);
    if (len == 0)
        return 0;
    int rc = fart_tlv_put(buf, cap, &len, FART_TLV_CALLSIGN,
                          (const uint8_t *)m->callsign, strlen(m->callsign));
    fart_put16(v, m->cfg.join_request);
    rc |= fart_tlv_put(buf, cap, &len, FART_TLV_REQUEST, v, 2);
    v[0] = addr_flags(m);
    rc |= fart_tlv_put(buf, cap, &len, FART_TLV_ADDR, v, 1);
    if (c->hint_ok && (m->cfg.join_request & FART_REQ_IPV4)) {
        memcpy(v, c->hint, 4);
        v[4] = c->hint_prefix;
        rc |= fart_tlv_put(buf, cap, &len, FART_TLV_IPV4, v, 5);
    }
    rc |= fart_tlv_put(buf, cap, &len, FART_TLV_CHALLENGE, c->chal,
                       sizeof(c->chal));
    rc |= fart_tlv_put(buf, cap, &len, FART_TLV_NONCE, c->nonce,
                       sizeof(c->nonce));
    if (rc == 0)
        key_tlvs_put(m, buf, cap, &len, false);
    return rc ? 0 : len;
}

/* ACCEPT or REJECT: the answer of the hotspot to a JOIN. */
static size_t build_resp(fart_mac_t *m, uint8_t *buf, size_t cap,
                         const struct resp *r)
{
    struct fart_frame_hdr h;
    uint8_t v[2 + FART_DTN_EID_MAX];

    hdr_init(m, &h, r->type, r->dst, 0);
    size_t len = fart_frame_build_hello(buf, cap, &h, m->uid);
    if (len == 0)
        return 0;
    int rc = fart_tlv_put(buf, cap, &len, FART_TLV_CALLSIGN,
                          (const uint8_t *)m->callsign, strlen(m->callsign));
    rc |= fart_tlv_put(buf, cap, &len, FART_TLV_NONCE, r->nonce,
                       sizeof(r->nonce));
    if (r->type == FART_FT_REJECT) {
        v[0] = r->reason;
        rc |= fart_tlv_put(buf, cap, &len, FART_TLV_REASON, v, 1);
        return rc ? 0 : len;
    }
    const struct slot *sl = &m->slot[r->slot];
    uint64_t ipn;

    fart_put32(v, m->cfg.lease_time_s);
    rc |= fart_tlv_put(buf, cap, &len, FART_TLV_LEASE, v, 4);
    if ((sl->granted & FART_REQ_IPV4) && slot_ipv4(m, r->slot, v)) {
        static const uint8_t none[4];
        v[4] = m->cfg.pool.ipv4_prefix;
        rc |= fart_tlv_put(buf, cap, &len, FART_TLV_IPV4, v, 5);
        if (memcmp(m->cfg.pool.gateway, none, 4) != 0)
            rc |= fart_tlv_put(buf, cap, &len, FART_TLV_GATEWAY,
                               m->cfg.pool.gateway, 4);
        if (m->cfg.pool.dns4_n)
            rc |= fart_tlv_put(buf, cap, &len, FART_TLV_DNS,
                               m->cfg.pool.dns4[0], 4u * m->cfg.pool.dns4_n);
    }
    if ((sl->granted & FART_REQ_IPV6) && slot_ipv6(m, r->slot, v)) {
        v[16] = m->cfg.pool.ipv6_client_len;
        v[17] = m->cfg.pool.ipv6_prefix_len;
        rc |= fart_tlv_put(buf, cap, &len, FART_TLV_IPV6, v, 18);
        if (m->cfg.pool.dns6_n)
            rc |= fart_tlv_put(buf, cap, &len, FART_TLV_DNS6,
                               m->cfg.pool.dns6[0], 16u * m->cfg.pool.dns6_n);
    }
    if ((sl->granted & FART_REQ_DTN_IPN) && slot_ipn(m, r->slot, &ipn)) {
        v[0] = FART_DTN_SCHEME_IPN;
        fart_put64(v + 1, ipn);
        rc |= fart_tlv_put(buf, cap, &len, FART_TLV_DTN_NODE, v, 9);
    }
    if (sl->granted & FART_REQ_DTN_EID) {
        v[0] = FART_DTN_SCHEME_DTN;
        slot_eid(m, sl, (char *)v + 1, FART_DTN_EID_MAX + 1);
        rc |= fart_tlv_put(buf, cap, &len, FART_TLV_DTN_NODE, v,
                           1 + strlen((char *)v + 1));
    }
    return rc ? 0 : len;
}

/* The counter of the next signed frame: the wall clock in milliseconds,
 * and always above the last one. */
static uint64_t auth_next_counter(fart_mac_t *m)
{
    uint64_t c = m->auth_counter + 1, t = wall_ms(m);

    if (t > c)
        c = t;
    m->auth_counter = c;
    return c;
}

/* Close a management frame: AUTH TLV, callsign field, signature.
 * Returns the MPDU length, or 0 if the frame can not be signed. */
static size_t mgmt_finish(fart_mac_t *m, uint8_t *buf, size_t len)
{
    size_t sig_off = 0;

    if (len == 0)
        return 0;
    if (m->sign) {
        sig_off = fart_auth_tlv_put(buf, m->cfg.max_mpdu - m->id_len, &len,
                                    m->cfg.auth_key_id, auth_next_counter(m));
        if (sig_off == 0) {
            m->st.sign_fail++;
            return 0;
        }
    }
    len = add_callsign(m, buf, len);
    if (m->sign) {
        size_t n = fart_auth_signed_bytes(m->authbuf, buf, len, sig_off);
        if (m->ops.sign(m->user, m->authbuf, n, buf + sig_off) != 0) {
            m->st.sign_fail++;
            return 0;
        }
    }
    return len;
}

/* Build the management frame of the job into txbuf. */
static size_t build_mgmt(fart_mac_t *m, const struct job *j)
{
    /* room for the TLVs: the AUTH TLV and the callsign field come last */
    size_t cap = m->cfg.max_mpdu - m->id_len -
                 (m->sign ? FART_AUTH_TLV_LEN : 0);
    size_t len;

    switch (j->mtype) {
    case FART_FT_JOIN:
        len = build_join(m, m->txbuf, cap);
        break;
    case FART_FT_ACCEPT:
    case FART_FT_REJECT:
        len = build_resp(m, m->txbuf, cap, &j->resp);
        break;
    default:
        len = build_hello(m, m->txbuf, cap, j->mtype);
        break;
    }
    return mgmt_finish(m, m->txbuf, len);
}

/* Equal fragments: see fart/mac.h. */
size_t fart_mac_frag_len(size_t msdu_len, size_t frag_payload, size_t off)
{
    if (off >= msdu_len || frag_payload == 0)
        return 0;
    if (msdu_len <= frag_payload)
        return msdu_len - off;
    size_t n = (msdu_len + frag_payload - 1) / frag_payload;
    size_t base = msdu_len / n, longer = msdu_len % n;
    /* the first `longer` fragments have base + 1 bytes */
    return off < longer * (base + 1) ? base + 1 : base;
}

/* Length of the MPDU that carries the fragment at offset `off`. */
static size_t frag_mpdu_len(const fart_mac_t *m, size_t msdu_len, size_t off)
{
    return FART_DATA_HDR_LEN + m->id_len +
           fart_mac_frag_len(msdu_len, m->frag_payload, off);
}

static bool harq_peer(fart_mac_t *m, fart_addr_t dst);

/* The time by which the response of `dst` to a DATA MPDU of `len` bytes
 * may be late: a retransmission to a receiver with Chase combining
 * (FART_CAP_HARQ) can be combined with an earlier copy, and the combined
 * decode delays the answer by up to harq_rx_latency_us. Any other
 * receiver answers a copy as it answers the first transmission. */
static uint64_t harq_wait(fart_mac_t *m, fart_addr_t dst, size_t len,
                          bool retry)
{
    return retry && len >= FART_MAC_HARQ_MIN_LEN && harq_peer(m, dst)
               ? m->harq_lat : 0u;
}

/* The time by which the BLOCK_ACK of the aggregate job may be late: H
 * for each MPDU that the receiver may combine, at most harq_rx_combines
 * times. */
static uint64_t agg_harq_wait(const fart_mac_t *m)
{
    unsigned n = m->job.aretx < m->harq_comb ? m->job.aretx : m->harq_comb;

    return (uint64_t)n * m->harq_lat;
}

/* Build the MPDU of the current fragment of the job into txbuf. */
static void build_job_mpdu(fart_mac_t *m)
{
    struct job *j = &m->job;

    if (j->is_hello) {
        m->txlen = build_mgmt(m, j);
        return;
    }
    const struct txmsdu *x = j->msdu;
    j->plen = fart_mac_frag_len(x->len, m->frag_payload, j->off);
    bool more = j->off + j->plen < x->len;
    bool bcast = x->dst == FART_ADDR_BROADCAST;
    uint64_t dur = 0;
    const struct fart_mac_timing *t = job_timing(m);

    if (more) {
        size_t next = air_j(m, frag_mpdu_len(m, x->len, j->off + j->plen));
        dur = bcast ? t->resp_gap + next
                    : 3ull * t->resp_gap + 2ull * t->ack_air + next;
    } else if (!bcast) {
        dur = t->resp_gap + t->ack_air;
    }
    if (!bcast)
        dur += harq_wait(m, x->dst, FART_DATA_HDR_LEN + m->id_len + j->plen,
                         j->retry);
    struct fart_frame_hdr h;
    hdr_init(m, &h, FART_FT_DATA, x->dst, dur_enc(m, dur));
    h.flags = (uint8_t)((j->retry ? FART_FF_RETRY : 0) |
                        (more ? FART_FF_MORE_FRAG : 0));
    m->txlen = fart_frame_build_data(m->txbuf, m->cfg.max_mpdu, &h,
                                     fart_seqctl(j->seq, j->frag), x->pt,
                                     x->data + j->off, j->plen);
    m->txlen = add_callsign(m, m->txbuf, m->txlen);
}

/* ------------------------------------------------------ rate selection */

/*
 * The MAC side of the rate selection (rate.c has the rules). The profile
 * of an exchange is chosen with its first frame, in job_profile(), and
 * holds for all of it: RTS, DATA and the fragments that follow in the
 * same burst, or BLOCK_ACK_REQ and the whole aggregate. It does not
 * matter what started the exchange: a channel access or the BLOCK_ACK of
 * a reverse direction grant. The responses come back on the same profile
 * (FART_MAC_F_RESP_PROFILE), so the timeouts and the duration fields
 * take the airtimes of that profile. Management frames and broadcast
 * DATA have many receivers and go on the most robust profile that all
 * of them decode. A CODED frame has two receivers and two ACKs that are
 * timed on the profile of the station, so it stays on that profile.
 */

static void rate_setup_cfg(fart_mac_t *m,
                           const struct fart_mac_rate_config *rc)
{
    free(m->rate);
    m->rate = NULL;
    m->phy_mask = 0;
    if (m->cfg.phy_list_n > FART_MAC_RATE_PROFILES)
        m->cfg.phy_list_n = FART_MAC_RATE_PROFILES;
    for (unsigned i = 0; i < m->cfg.phy_list_n; i++)
        if (m->cfg.phy_list[i] >= 1 && m->cfg.phy_list[i] <= 15)
            m->phy_mask |= (uint16_t)(1u << m->cfg.phy_list[i]);
    m->cfg.rate = *rc;
    m->cfg.rate.table = NULL;
    if (rc->mode != FART_MAC_RATE_FIXED && rc->table && m->resp_on) {
        m->rate = malloc(sizeof(*m->rate));
        if (m->rate && fart_rate_init(m->rate, rc, m->cfg.sample_rate) != 0) {
            free(m->rate);
            m->rate = NULL;
        }
    }
    if (!m->rate)
        m->cfg.rate.mode = FART_MAC_RATE_FIXED;
}

int fart_mac_set_rate(fart_mac_t *m, const struct fart_mac_rate_config *rc,
                      const uint8_t *phy_list, size_t n)
{
    if (!fart_mac_quiet(m) || leave_on(m)) {
        errno = EBUSY;
        return -1;
    }
    job_requeue(m);
    if (n > FART_MAC_RATE_PROFILES)
        n = FART_MAC_RATE_PROFILES;
    memset(m->cfg.phy_list, 0, sizeof(m->cfg.phy_list));
    if (n)
        memcpy(m->cfg.phy_list, phy_list, n);
    m->cfg.phy_list_n = (uint8_t)n;
    rate_setup_cfg(m, rc);
    for (int i = 0; i < NEIGH_MAX; i++)
        m->neigh[i].n.tx_profile = 0;
    if (m->hello_on)
        m->next_hello = m->now; /* the list and the capability bit */
    return 0;
}

static void rate_forget(fart_mac_t *m, fart_addr_t a)
{
    if (m->rate)
        fart_rate_forget(m->rate, a);
}

/* Airtime on the profile of the job. */
static size_t air_j(const fart_mac_t *m, size_t len)
{
    return air_p(m, m->job.prof, len);
}

/* Timing of the exchange of the job: with a selected profile the
 * response comes on that profile. EIFS stays ours. */
static const struct fart_mac_timing *job_timing(fart_mac_t *m)
{
    uint8_t p = m->job.prof;
    size_t a_ack, a_cts, a_ba;

    if (!m->job.active || p == 0 || p == m->cfg.phy_profile)
        return peer_timing(m, m->job.dst);
    a_ack = air_p(m, p, ack_len(m) + m->id_len);
    a_cts = air_p(m, p, FART_CTS_LEN + m->id_len);
    a_ba = air_p(m, p, FART_BA_LEN + m->id_len);
    if (a_ack == 0 || a_cts == 0 || a_ba == 0)
        return &m->t;
    fart_mac_derive_timing(&m->cfg, m->t.block, a_ack, a_cts, &m->pt);
    fart_mac_timing_block_ack(&m->pt, a_ba);
    m->pt.eifs = m->t.eifs;
    return &m->pt;
}

uint8_t fart_mac_bcast_profile(const fart_mac_t *m)
{
    const struct fart_mac_rate_table *t;
    uint16_t common = 0xFFFFu;

    if (!m->rate)
        return m->cfg.phy_profile;
    for (int i = 0; i < NEIGH_MAX; i++) {
        const struct fart_mac_neighbour *n = &m->neigh[i].n;

        if (!m->neigh[i].used)
            continue;
        /* a neighbour without a list: the profile we heard it on */
        if (n->phy_mask)
            common &= n->phy_mask;
        else if (n->phy_id >= 1 && n->phy_id <= 15)
            common &= (uint16_t)(1u << n->phy_id);
    }
    t = &m->rate->tab;
    for (unsigned k = 0; k < t->n; k++) {
        uint8_t id = t->c[k].profile;

        if ((m->cfg.rate.min_profile && id < m->cfg.rate.min_profile) ||
            (m->cfg.rate.max_profile && id > m->cfg.rate.max_profile))
            continue;
        if ((common & (1u << id)) && air_p(m, id, FART_BA_LEN) > 0)
            return id;
    }
    return m->cfg.phy_profile;
}

bool fart_mac_rate_span(const fart_mac_t *m, uint8_t *lo, uint8_t *hi)
{
    *lo = *hi = 0;
    if (!m->rate)
        return false;
    for (unsigned k = 0; k < m->rate->tab.n; k++) {
        uint8_t id = m->rate->tab.c[k].profile;

        if ((m->cfg.rate.min_profile && id < m->cfg.rate.min_profile) ||
            (m->cfg.rate.max_profile && id > m->cfg.rate.max_profile) ||
            air_p(m, id, FART_BA_LEN) == 0)
            continue;
        if (!*lo)
            *lo = id;
        *hi = id;
    }
    return *lo != 0;
}

/* Profile of a frame with many receivers, or of a management frame. */
static void rate_pick_bcast(fart_mac_t *m)
{
    uint8_t id = fart_mac_bcast_profile(m);

    m->job.rsel = false;
    m->job.prof = id == m->cfg.phy_profile ? 0 : id;
}

/*
 * Choose the profile of the exchange that starts now. `len` is the
 * length of its (first) MPDU, `nq` the number of MPDUs that wait for an
 * aggregate (1 without aggregation). The cost of an MPDU on profile k
 * is its airtime and its share of the access: DIFS, the mean backoff,
 * the gap, the response. An aggregate shares the access among the MPDUs
 * that fit into its airtime limit on that profile, so a slow profile
 * pays more of it per MPDU.
 *
 * The response comes back on the profile of the DATA frame, so the
 * selection also leaves out every profile on which this station would
 * not decode the response: the neighbour table has the SNR and the
 * profile of the last frame heard from the receiver, which give the
 * quality of the reverse link (fart_rate_resp_mask()). A receiver heard
 * much worse than it hears us thus gets the fastest profile whose
 * response still comes back, not the one the forward link would carry.
 */
static void rate_pick(fart_mac_t *m, size_t len, unsigned nq)
{
    struct job *j = &m->job;
    const struct fart_mac_rate_table *t;
    struct fart_rate_cost c;
    struct fart_rate_link *l;
    struct neigh *e;
    uint32_t mask = 0, lim, pm;
    uint64_t limit = m->agg_air < m->max_burst ? m->agg_air : m->max_burst;
    unsigned k, kf = 0;
    uint8_t id;

    if (!m->rate)
        return;
    if (m->cfg.rate.hold_retry && j->picked && !j->agg && j->retries == 1)
        return; /* the receiver may combine the two bursts */
    j->prof = 0;
    j->rsel = false;
    e = neigh_get(m, j->dst);
    if (e && e->n.phy_mask && (e->n.caps & FART_CAP_RESP_PROFILE))
        pm = e->n.phy_mask;
    else if (m->cfg.flags & FART_MAC_F_RATE_ALL)
        pm = 0xFFFFu;
    else
        return; /* it did not say what it receives: our own profile */
    t = &m->rate->tab;
    memset(&c, 0, sizeof(c));
    for (k = 0; k < t->n; k++) {
        size_t a, resp;
        uint64_t ovh, n = 1;

        id = t->c[k].profile;
        if (!(pm & (1u << id)))
            continue;
        /* the limits first: the reverse link keeps the lowest profile
         * of the mask, and that one must be allowed */
        if ((m->cfg.rate.min_profile && id < m->cfg.rate.min_profile) ||
            (m->cfg.rate.max_profile && id > m->cfg.rate.max_profile))
            continue;
        a = air_p(m, id, len);
        resp = air_p(m, id, (j->agg ? FART_BA_LEN : ack_len(m)) + m->id_len);
        if (a == 0 || resp == 0)
            continue;
        ovh = (uint64_t)m->t.difs + (uint64_t)m->t.slot * m->cfg.cw_min / 2u +
              m->t.resp_gap + resp;
        if (j->agg && nq > 1) {
            n = 1u + (limit > a ? (limit - a) / (a + m->t.agg_gap) : 0u);
            if (n > nq)
                n = nq;
        }
        c.total[k] = (uint32_t)(a + (uint64_t)m->t.agg_gap * (n - 1u) / n +
                                ovh / n);
        c.keyed[k] = (uint32_t)a;
        mask |= 1u << k;
    }
    if (!mask)
        return;
    lim = mask;
    if (e)
        lim = fart_rate_resp_mask(
            m->rate, mask,
            fart_rate_quality(m->rate,
                              (unsigned)fart_rate_index(m->rate, e->n.phy_id),
                              e->n.snr_db));
    l = fart_rate_link_get(m->rate, j->dst, m->now, true);
    if (lim != mask) {
        /* the limit binds when the forward link alone would choose a
         * faster profile: that choice on a copy of the link state */
        struct fart_rate_link fwd = *l;

        kf = fart_rate_select(m->rate, &fwd, m->now, &c, mask);
    }
    k = fart_rate_select(m->rate, l, m->now, &c, lim);
    if (k < kf)
        m->st.rate_rev_limit++;
    id = t->c[k].profile;
    m->st.rate_select++;
    if (isnan(l->pred) && m->cfg.rate.mode != FART_MAC_RATE_ARF)
        m->st.rate_stale++;
    if (l->probing) {
        m->st.rate_probe++; /* a probe is not a change of the profile */
    } else {
        if (l->has_sel && l->sel != k)
            m->st.rate_change++;
        l->has_sel = true;
        l->sel = (uint8_t)k;
    }
    if (e)
        e->n.tx_profile = id;
    j->rk = (uint8_t)k;
    j->rsel = true;
    j->picked = true;
    j->prof = id == m->cfg.phy_profile ? 0 : id;
}

/*
 * The profile of the exchange of the job. send_job_frame() calls this
 * before every frame, and the choice is made for the first frame of an
 * exchange only: every later frame keeps it, because the duration
 * fields and the timeouts of the exchange count on it. For an aggregate
 * this is before agg_plan(), whose airtime limit counts on the profile.
 */
static void job_profile(fart_mac_t *m)
{
    struct job *j = &m->job;

    if (j->xprof)
        return;
    j->xprof = true;
    if (j->coded) {
        j->prof = 0;
        j->rsel = false;
    } else if (j->dst == FART_ADDR_BROADCAST || j->is_hello) {
        rate_pick_bcast(m);
    } else if (j->agg) {
        const struct txq *q = j->q;
        unsigned nq = 0;

        for (const struct txmsdu *x = q->head; x && nq < m->agg_frames;
             x = x->next)
            nq++;
        rate_pick(m, q->head ? FART_DATA_HDR_LEN + m->id_len + q->head->len
                             : FART_BAR_LEN + m->id_len, nq ? nq : 1);
    } else {
        rate_pick(m, frag_mpdu_len(m, j->msdu->len, j->off), 1);
    }
}

/* The response to a frame of the job has the report of the receiver. */
static void rate_feedback(fart_mac_t *m, int8_t snr, uint8_t ber)
{
    struct job *j = &m->job;
    struct neigh *e;

    if (!j->active)
        return;
    e = neigh_get(m, j->dst);
    if (e && snr != FART_SNR_UNKNOWN) {
        e->n.has_snr_tx = true;
        e->n.snr_tx = fart_snr_decode(snr);
    }
    if (!m->rate || !j->rsel)
        return;
    fart_rate_report(m->rate,
                     fart_rate_link_get(m->rate, j->dst, m->now, true),
                     m->now, j->rk, snr, ber);
    m->st.rate_report++;
}

/* Profile id of the frames of the job, as an index of the counters. */
static unsigned rate_stat_id(const fart_mac_t *m)
{
    unsigned id = m->job.prof ? m->job.prof : m->cfg.phy_profile;

    return id < 16u ? id : 0u;
}

static void rate_count_tx(fart_mac_t *m, size_t len)
{
    unsigned id = rate_stat_id(m);

    m->st.rate_tx[id]++;
    m->st.rate_air[id] += air_j(m, len);
}

/* The outcome of an exchange of the job: `sent` DATA frames, `lost` of
 * them without acknowledgement, `answered` false if no response came. */
static void rate_outcome(fart_mac_t *m, unsigned sent, unsigned lost,
                         bool answered)
{
    struct job *j = &m->job;

    if (!j->active || j->is_hello)
        return;
    m->st.rate_lost[rate_stat_id(m)] += lost;
    if (!m->rate || !j->rsel)
        return;
    fart_rate_result(m->rate,
                     fart_rate_link_get(m->rate, j->dst, m->now, true),
                     m->now, j->rk, sent, lost, answered);
}

/* ---------------------------------------------------------- transmitter */

/* Start a burst on our own profile (prof 0), or a response on the
 * profile `prof` of the frame it answers. */
static int start_tx(fart_mac_t *m, const uint8_t *buf, size_t len,
                    enum tx_what what, uint8_t prof)
{
    size_t a = 0;
    int late = -1;

    if (prof && len) {
        a = air_p(m, prof, len);
        late = a ? m->ops.transmit_profile(m->user, buf, len, prof) : -1;
        if (late < 0) {
            if (what != TXW_RESP) {
                /* a frame of a selected profile: the timing of its
                 * exchange is the one of that profile, so it does not
                 * go on another one. The MAC tries again. */
                m->st.tx_error++;
                return -1;
            }
            /* the station sends the response on its own profile, as
             * without the option */
            m->st.resp_profile_fail++;
            prof = 0;
        }
    }
    if (!prof) {
        a = air(m, len);
        late = len ? m->ops.transmit(m->user, buf, len) : -1;
    }
    m->tx_rv = 0;   /* RV 0 for every frame that does not set it */

    if (late < 0) {
        m->st.tx_error++;
        return -1;
    }
    if (prof && what == TXW_RESP)
        m->st.tx_resp_profile++;
    if (what == TXW_RESP)
        m->resp_return = m->state;
    {
        struct fart_frame_hdr h;

        m->tx_closes = false;
        m->tx_dur = 0;
        if (fart_frame_parse(buf, len, &h) == 0) {
            /* The stations that hear this frame keep the medium free for
             * its duration. Its sender must count its slots from the
             * same moment when no answer comes, or its slots lie between
             * theirs. */
            if (what != TXW_RESP && m->cfg.access == FART_MAC_ACCESS_ORDER)
                m->tx_dur = dur_dec(m, h.duration);
            m->tx_closes = frame_closes(&h);
            if (m->tx_closes)
                m->tx_open = frame_open(m, &h, buf, len);
            act_frame(m, &h);
        }
    }
    m->state = ST_TX;
    m->tx_what = what;
    /* late: the radio starts the burst this many samples after the
     * block boundary; every timer that follows counts from its end. */
    m->tx_start = m->now + (fart_sample_t)late;
    m->tx_end = m->tx_start + a;
    /* tx_end counts in our TX samples, which reach the antenna a TX
     * pipeline later. The other stations see the end of the burst one
     * more RX pipeline later in their RX samples and count DIFS and the
     * backoff slots from there. Counting ours from tx_end put our slot
     * grid a turnaround ahead of theirs on air, so that our slot k met
     * their slot k - 1 as well as their slot k. */
    m->busy_until = max_t(m->busy_until, m->tx_end + m->t.turnaround);
    /* the time that this frame reserves ends for them a turnaround
     * later too */
    m->own_nav = m->tx_dur ? m->tx_end + m->t.turnaround + m->tx_dur : 0;
    m->st.tx_mpdu++;
    m->st.tx_bytes += len;
    m->st.airtime_tx_samples += a;
    if (m->cfg.duty_cycle_pct)
        m->duty_credit -= (int64_t)a * 100;
    return 0;
}

static void job_end(fart_mac_t *m)
{
    free(m->job.msdu);
    free(m->job.cx);
    memset(&m->job, 0, sizeof(m->job));
}

/* The current MPDU got no response, or the radio refused to send it. */
static void tx_failed(fart_mac_t *m)
{
    struct job *j = &m->job;

    if (j->agg) {
        /* A part of the aggregate can be on air already: ask. */
        agg_fail(m, j->an && j->ai > 0);
        return;
    }
    if (j->coded && j->cgot)
        cope_split(m);
    j->retries++;
    if (j->retries > m->cfg.retry_limit) {
        m->st.tx_fail++;
        if (!j->is_hello) {
            m->st.msdu_dropped++;
            txq_dropped_alone(m, j->msdu);
        }
        if (j->coded) {
            m->st.msdu_dropped++;
            txq_dropped_alone(m, j->cx);
        }
        job_end(m);
        cw_dropped(m);
    } else {
        m->st.tx_retry++;
        j->retry = true;
        cw_grow(m);
    }
    m->state = ST_IDLE;
    draw_backoff(m);
}

/* The exchange for the current MSDU is complete. */
static void job_done(fart_mac_t *m)
{
    struct job *j = &m->job;

    if (!j->is_hello) {
        m->st.msdu_sent++;
        m->st.msdu_bytes_sent += j->msdu->len;
        if (j->msdu->dst != FART_ADDR_BROADCAST) {
            /* the last fragment was acknowledged */
            m->st.msdu_delivered++;
            m->st.msdu_bytes_delivered += j->msdu->len;
            msdu_delay_add(m, j->msdu);
            txq_acked_alone(m, j->dst);
        }
        if (j->coded) {
            /* both receivers acknowledged the CODED frame */
            m->st.msdu_sent++;
            m->st.msdu_bytes_sent += j->cx->len;
            m->st.msdu_delivered++;
            m->st.msdu_bytes_delivered += j->cx->len;
            txq_acked_alone(m, j->cdst);
        }
    } else if (j->is_leave) {
        /* the next copy, if any, after the backoff drawn below */
        if (!m->leaving) {
            if (m->bye_left)
                m->bye_left--;
        } else {
            if (m->leave_left)
                m->leave_left--;
            if (m->leave_left == 0)
                m->shut = true;
        }
    } else if (j->mtype == FART_FT_JOIN) {
        /* the answer of the hotspot is due from now */
        m->cl.reply_deadline = m->tx_end + ms2s(m, m->cfg.join_timeout_ms);
        key_tlvs_sent(m);
    } else {
        m->id_sent = true; /* each of these frames has the callsign */
        if (j->mtype == FART_FT_HELLO || j->mtype == FART_FT_BEACON) {
            addr_hello_sent(m);
            key_tlvs_sent(m);
        }
    }
    job_end(m);
    cw_reset(m);
    m->state = ST_IDLE;
    draw_backoff(m);
}

/* Go to the next fragment. `t_end` is the end of the frame before the
 * gap (our broadcast fragment or the ACK). */
static void next_fragment(fart_mac_t *m, fart_sample_t t_end)
{
    struct job *j = &m->job;

    j->off += j->plen;
    j->frag++;
    j->retry = false;
    j->retries = 0;
    memset(&j->harq, 0, sizeof(j->harq));

    bool bcast = j->msdu->dst == FART_ADDR_BROADCAST;
    const struct fart_mac_timing *t = job_timing(m);
    size_t a = air_j(m, frag_mpdu_len(m, j->msdu->len, j->off));
    j->picked = false; /* the next fragment is a new MPDU */
    fart_sample_t end = t_end + m->t.sifs + m->t.block + a +
                        (bcast ? 0 : t->resp_gap + t->ack_air);
    if (end - m->burst_start <= m->max_burst) {
        m->state = ST_SIFS;
        m->sifs_at = t_end + m->t.sifs;
    } else {
        /* Burst limit: give the channel to the others and contend again
         * for the rest of the MSDU. */
        m->state = ST_IDLE;
        draw_backoff(m);
    }
}

static void finish_tx(fart_mac_t *m)
{
    enum tx_what w = m->tx_what;

    m->tx_what = TXW_NONE;
    if (m->tx_closes) {
        m->x_end_ok = true;
        /* The last frame of an exchange was ours: the others count XIFS
         * and their slots from its end in their RX samples, a
         * turnaround after tx_end. With tx_end alone the sender of a
         * BLOCK_ACK had its slots a turnaround ahead of the station
         * that got it, and met that station whenever it had the slot
         * behind it. */
        m->x_end = max_t(m->x_end, m->tx_end + m->t.turnaround);
        m->x_ref = max_t(m->busy_until, m->x_end);
        m->x_open = m->tx_open;
    }
    switch (w) {
    case TXW_RESP:
        m->state = m->resp_return;
        if (m->rdg_ok)
            rdg_start(m);
        break;
    case TXW_RTS:
        m->state = ST_WAIT_CTS;
        m->timeout_at = m->tx_end + job_timing(m)->cts_timeout;
        break;
    case TXW_DATA:
        m->state = ST_WAIT_ACK;
        m->timeout_at = m->tx_end + job_timing(m)->ack_timeout +
                        harq_wait(m, m->job.dst, m->txlen, m->job.retry);
        if (m->job.coded)
            m->timeout_at += cope_ack2(m); /* the second ACK */
        break;
    case TXW_AGG:
        if (m->job.ai + 1u < m->job.an) {
            /* the next MPDU follows in the next tick */
            m->job.ai++;
            m->state = ST_SIFS;
            m->sifs_at = m->tx_end;
            break;
        }
        /* fall through */
    case TXW_BAR:
        m->state = ST_WAIT_BA;
        m->timeout_at = m->tx_end + job_timing(m)->ba_timeout;
        if (w == TXW_AGG)
            m->timeout_at += agg_harq_wait(m);
        break;
    case TXW_BCAST:
        if (!m->job.is_hello && m->job.off + m->job.plen < m->job.msdu->len)
            next_fragment(m, m->tx_end);
        else
            job_done(m);
        break;
    default:
        m->state = ST_IDLE;
        break;
    }
}

void fart_mac_tx_done(fart_mac_t *m, fart_sample_t now)
{
    (void)now; /* timers use the computed end of the burst */
    if (m->state == ST_TX)
        finish_tx(m);
}

/* Send the job MPDU that is in turn (start of an access or after SIFS). */
static void send_job_frame(fart_mac_t *m, bool access)
{
    struct job *j = &m->job;
    bool bcast = j->dst == FART_ADDR_BROADCAST;
    /* A management frame to one station (JOIN, ACCEPT, REJECT) is sent
     * like a broadcast: no RTS, no ACK. The answer or a timer of the
     * association repairs a loss. */
    bool noack = bcast || j->is_hello;

    if (access) {
        cope_late(m);
        j->xprof = false; /* an access starts a new exchange */
    }
    job_profile(m);
    if (j->agg) {
        agg_send(m, access);
        return;
    }
    if (j->coded) {
        if (access)
            m->burst_start = m->now;
        cope_send(m);
        return;
    }
    build_job_mpdu(m);
    if (j->is_hello && m->txlen) {
        switch (j->mtype) {
        case FART_FT_JOIN:   m->st.tx_join++; break;
        case FART_FT_ACCEPT: m->st.tx_accept++; break;
        case FART_FT_REJECT: m->st.tx_reject++; break;
        case FART_FT_BEACON: m->st.tx_beacon++; /* fall through */
        default:             m->st.tx_hello++; break;
        }
        wake_hello_tx(m, j->mtype);
    }
    if (access) {
        m->burst_start = m->now;
        /* RTS for a long frame, and with RTS on also for the frame
         * that puts its queue in step: it replaces the BLOCK_ACK_REQ
         * whose BLOCK_ACK reserved the medium like a CTS, and it comes
         * after the exchanges of the queue failed, often because of a
         * hidden station. Without the RTS it is the longest unprotected
         * frame of the queue. */
        if (!noack && m->cfg.rts_threshold &&
            (m->txlen >= m->cfg.rts_threshold || j->resync)) {
            struct fart_frame_hdr h;
            const struct fart_mac_timing *t = job_timing(m);
            uint64_t dur = 3ull * t->resp_gap + t->cts_air +
                           air_j(m, m->txlen) + t->ack_air;
            hdr_init(m, &h, FART_FT_RTS, j->dst, dur_enc(m, dur));
            size_t n = fart_frame_build_rts(m->ctlbuf, sizeof(m->ctlbuf), &h);
            n = add_callsign(m, m->ctlbuf, n);
            if (start_tx(m, m->ctlbuf, n, TXW_RTS, j->prof) != 0)
                tx_failed(m);
            else
                m->st.tx_rts++;
            return;
        }
    }
    if (!noack)
        m->tx_rv = harq_rv(m, &j->harq, j->dst);
    if (start_tx(m, m->txbuf, m->txlen, noack ? TXW_BCAST : TXW_DATA,
                 j->prof) != 0) {
        tx_failed(m);
        return;
    }
    if (!j->is_hello)
        qos_charge(m, bcast ? NULL : txq_get(m, j->dst, false), j->cls,
                   air_j(m, m->txlen));
    if (bcast)
        m->st.tx_bcast++;
    if (noack && j->prof)
        m->st.tx_bcast_profile++;
    if (!j->is_hello)
        m->st.tx_data++;
    if (!noack)
        rate_count_tx(m, m->txlen);
}

/* ------------------------------------------------- aggregate, sender */

/* True if the MAC may aggregate towards `dst`. */
static bool agg_peer(fart_mac_t *m, fart_addr_t dst)
{
    if (m->agg_frames < 2 || dst == FART_ADDR_BROADCAST ||
        (m->cfg.flags & FART_MAC_F_NO_BLOCK_ACK))
        return false;
    if (m->cfg.flags & FART_MAC_F_AGG_ALL)
        return true;
    const struct neigh *e = neigh_get(m, dst);
    return e && (e->n.caps & FART_CAP_BLOCK_ACK);
}

/* True if the head of the queue goes in an aggregate: it is in the
 * window already, or it needs no fragmentation and the receiver knows
 * the block acknowledgement. */
static bool agg_head(fart_mac_t *m, const struct txq *q)
{
    const struct txmsdu *x = q->head;

    return x && (x->has_seq ||
                 (x->len <= m->frag_payload && agg_peer(m, q->dst)));
}

/* Choose the MSDUs of the next aggregate: from the head of the queue,
 * while the count, the window and the airtime allow. */
static void agg_plan(fart_mac_t *m)
{
    struct job *j = &m->job;
    struct txq *q = j->q;
    uint64_t limit = m->agg_air < m->max_burst ? m->agg_air : m->max_burst;
    bool peer = agg_peer(m, q->dst);
    uint16_t first = 0;
    bool dropped = false, lower = false;
    uint64_t cap = limit;

    /* Traffic classes: while interactive MSDUs come, the MSDUs of the
     * lower classes fill the aggregate only up to `cap`. The interactive
     * ones fit up to the airtime limit, and the first MSDU of a lower
     * class always fits (up to the burst limit): a slow profile still
     * carries the game, and a game does not starve the lower classes
     * (on profile 1 a TCP segment of 1500 bytes alone is longer than
     * the airtime limit). */
    if (m->qos.on && m->qos.inter_any && m->qos.agg_cap < limit &&
        m->now - m->qos.inter_seen < m->qos.hold)
        cap = m->qos.agg_cap;
    j->an = j->ai = 0;
    j->aair = 0;
    j->abytes = 0;
    j->aretx = 0;
    j->replan = false;
    for (struct txmsdu *x = q->head; x && j->an < m->agg_frames; x = x->next) {
        if (!x->has_seq && (!peer || x->len > m->frag_payload))
            break;
        if (!x->has_seq && qos_aqm_drop(m, q, x)) {
            dropped = true;
            continue;
        }
        uint16_t seq = x->has_seq ? x->seq : q->seq_next;
        if (j->an == 0)
            first = seq;
        else if (seq_diff(seq, first) >= FART_MAC_BA_WINDOW)
            break;
        size_t len = FART_DATA_HDR_LEN + m->id_len + x->len;
        uint64_t a = air_j(m, len) + (j->an ? m->t.agg_gap : 0u);
        bool low = x->cls > FART_MAC_CLASS_INTERACTIVE;
        if (j->an && j->aair + a > (!low ? limit : lower ? cap
                                                        : m->max_burst))
            break;
        lower = lower || low;
        if (!x->has_seq) {
            x->seq = seq;
            x->has_seq = true;
            q->seq_next = seq_add(seq, 1);
        }
        j->aair += a;
        j->abytes += len;
        if (harq_wait(m, q->dst, len, x->sent))
            j->aretx++;
        j->am[j->an++] = x;
    }
    if (dropped)
        txq_sweep(m, q);
}

/* The exchange of the aggregate job is over. */
static void agg_end(fart_mac_t *m)
{
    job_end(m);
    m->state = ST_IDLE;
    draw_backoff(m);
}

/* True if `dst` announced FART_CAP_HARQ: its receiver adds a failed
 * burst to the next copy of the same frame. */
static bool harq_peer(fart_mac_t *m, fart_addr_t dst)
{
    const struct neigh *e = neigh_get(m, dst);

    return e && (e->n.caps & FART_CAP_HARQ);
}

/* No answer to the aggregate, to the BLOCK_ACK_REQ or to the RTS, or
 * the radio refused a burst. `ask`: frames of the window can have
 * arrived. Towards a receiver that combines, the next access sends the
 * MPDUs of the window again (agg_plan() takes them first, with RETRY),
 * so that every copy adds to its sum, and the BLOCK_ACK of that
 * aggregate reports the window. Towards any other receiver it starts
 * with BLOCK_ACK_REQ, which fetches the bitmap, and only the missing
 * MPDUs are sent again. The choice depends on the capability of the
 * receiver alone, so a station with combining and one without work
 * together in both directions. */
static void agg_fail(fart_mac_t *m, bool ask)
{
    struct txq *q = m->job.q;

    if (ask && !harq_peer(m, q->dst))
        q->need_bar = true;
    q->fails++;
    if (q->fails > m->cfg.retry_limit) {
        /* The destination does not answer: give up the window, or the
         * first MSDU if nothing was sent yet. */
        bool any = false;

        m->st.tx_fail++;
        for (struct txmsdu *x = q->head; x; x = x->next)
            if (x->sent) {
                x->done = 2;
                any = true;
            }
        if (!any && q->head)
            q->head->done = 2;
        txq_sweep(m, q);
        q->fails = 0;
        q->sync = false;     /* the next MSDU goes alone (job_fetch()) */
        q->need_bar = false;
        q->hole = false;
        cw_dropped(m);
    } else {
        m->st.tx_retry++;
        cw_grow(m);
    }
    agg_end(m);
}

/* Send the frame of the aggregate job that is in turn. */
static void agg_send(fart_mac_t *m, bool access)
{
    struct job *j = &m->job;
    struct txq *q = j->q;
    const struct fart_mac_timing *t;
    struct fart_frame_hdr h;

    t = job_timing(m);
    if (access || j->replan)
        agg_plan(m);
    if (access)
        j->bar = q->need_bar || q->hole;
    if (j->an == 0 && !(access && j->bar)) {
        agg_end(m); /* the BLOCK_ACK took the last MSDU of the queue */
        return;
    }
    if (access) {
        m->burst_start = m->now;
        if (j->bar) {
            /* BLOCK_ACK_REQ first: it tells the receiver our window and
             * reserves the medium for the aggregate, as an RTS does. */
            uint64_t dur = 2ull * t->resp_gap + 2ull * t->ba_air + j->aair +
                           agg_harq_wait(m);
            hdr_init(m, &h, FART_FT_BLOCK_ACK_REQ, j->dst, dur_enc(m, dur));
            size_t n = fart_frame_build_bar(m->ctlbuf, sizeof(m->ctlbuf), &h,
                                            j->an ? j->am[0]->seq
                                                  : q->seq_next);
            n = add_callsign(m, m->ctlbuf, n);
            if (start_tx(m, m->ctlbuf, n, TXW_BAR, j->prof) != 0) {
                tx_failed(m);
                return;
            }
            m->st.tx_bar++;
            return;
        }
        if (m->cfg.rts_threshold && j->abytes >= m->cfg.rts_threshold) {
            uint64_t dur = 3ull * t->resp_gap + t->cts_air + j->aair +
                           t->ba_air + agg_harq_wait(m);
            hdr_init(m, &h, FART_FT_RTS, j->dst, dur_enc(m, dur));
            size_t n = fart_frame_build_rts(m->ctlbuf, sizeof(m->ctlbuf), &h);
            n = add_callsign(m, m->ctlbuf, n);
            if (start_tx(m, m->ctlbuf, n, TXW_RTS, j->prof) != 0)
                tx_failed(m);
            else
                m->st.tx_rts++;
            return;
        }
    }

    struct txmsdu *x = j->am[j->ai];
    bool last = j->ai + 1u == j->an;
    /* the rest of the aggregate and the BLOCK_ACK, which comes later by
     * the combined decodes */
    uint64_t dur = (uint64_t)t->resp_gap + t->ba_air +
                   agg_harq_wait(m);
    for (unsigned k = j->ai + 1u; k < j->an; k++)
        dur += t->agg_gap + air_j(m, FART_DATA_HDR_LEN + m->id_len +
                                     j->am[k]->len);
    hdr_init(m, &h, FART_FT_DATA, j->dst, dur_enc(m, dur));
    h.flags = (uint8_t)(FART_FF_AGG | (x->sent ? FART_FF_RETRY : 0) |
                        (last ? FART_FF_BA_REQ : 0) |
                        (j->rdg ? FART_FF_RDG : 0));
    m->txlen = fart_frame_build_data(m->txbuf, m->cfg.max_mpdu, &h,
                                     fart_seqctl(x->seq, 0), x->pt, x->data,
                                     x->len);
    m->txlen = add_callsign(m, m->txbuf, m->txlen);
    m->tx_rv = harq_rv(m, &x->harq, j->dst);
    if (start_tx(m, m->txbuf, m->txlen, TXW_AGG, j->prof) != 0) {
        tx_failed(m);
        return;
    }
    rate_count_tx(m, m->txlen);
    x->sent = x->pending = true;
    x->pos = j->ai;
    qos_charge(m, q, x->cls, air_j(m, m->txlen));
    m->st.tx_data++;
    m->st.tx_agg_mpdu++;
    if (j->ai == 0)
        m->st.tx_agg++;
}


/* ---------------------------------------------------- traffic classes */

/* CoDel and the aggregate limit from the timing of the profile. The
 * target is one exchange of the longest MPDU without backoff: DIFS, the
 * MPDU, the response gap and the BLOCK_ACK. A queue that holds one such
 * MPDU for longer than that is a standing queue. */
static void qos_timing(fart_mac_t *m)
{
    const struct fart_mac_timing *t = &m->t;
    uint64_t one = (uint64_t)t->difs + air(m, m->cfg.frag_threshold) +
                   t->resp_gap + t->ba_air;

    m->qos.target = m->cfg.qos_target_ms ? ms2s(m, m->cfg.qos_target_ms)
                                         : one;
    m->qos.interval = m->cfg.qos_interval_ms
                          ? ms2s(m, m->cfg.qos_interval_ms)
                          : 4u * m->qos.target;
    if (m->qos.interval < m->qos.target)
        m->qos.interval = m->qos.target;
    m->qos.agg_cap = ms2s(m, m->cfg.qos_agg_cap_ms ? m->cfg.qos_agg_cap_ms
                                                   : FART_MAC_DEF_QOS_AGG_CAP_MS);
}

/* The class that the queue serves next: of the head (a repetition of
 * the window) or of the first new MSDU, whichever is higher. An empty
 * queue that owes a BLOCK_ACK_REQ is best effort. */
static unsigned qos_qclass(const struct txq *q)
{
    const struct txmsdu *x = q->head;
    unsigned c;

    if (!x)
        return FART_MAC_CLASS_BEST_EFFORT;
    c = x->cls;
    while (x && x->has_seq)
        x = x->next;
    if (x && x->cls < c)
        c = x->cls;
    return c;
}

static unsigned qos_job_class(const fart_mac_t *m)
{
    const struct job *j = &m->job;

    if (j->agg && j->q)
        return qos_qclass(j->q);
    return j->msdu ? j->msdu->cls : FART_MAC_CLASS_CONTROL;
}

/* The queue to serve: the highest class first, then the least airtime
 * in the last seconds, then the turn. */
static struct txq *qos_pick(fart_mac_t *m)
{
    struct txq *best = NULL;
    unsigned bc = 0;
    double ba = 0.0;

    for (unsigned k = 1; k <= TXQ_MAX; k++) {
        struct txq *q = &m->txq[(m->rr + k) % TXQ_MAX];
        struct txmsdu *x;

        if (!q->used)
            continue;
        while ((x = q->head) != NULL &&
               m->now - x->enq > m->msdu_lifetime) {
            m->st.msdu_expired++;
            x->done = 2;
            txq_sweep(m, q);
        }
        if (!x && !(q->hole && q->sync))
            continue;
        unsigned c = qos_qclass(q);
        double a = mac_qos_share_get(&q->air, m->now, m->qos.tau);
        if (!best || c < bc || (c == bc && a < ba)) {
            best = q;
            bc = c;
            ba = a;
        }
    }
    return best;
}

/* The class an MSDU gets when it is queued. */
static unsigned qos_enqueue_class(fart_mac_t *m, unsigned cls)
{
    if (!m->qos.on)
        return FART_MAC_CLASS_BEST_EFFORT;
    cls = mac_qos_clamp(cls);
    if (cls == FART_MAC_CLASS_INTERACTIVE) {
        m->qos.inter_any = true;
        m->qos.inter_seen = m->now;
    }
    return cls;
}

static void qos_older(const struct txmsdu **o, const struct txmsdu *x)
{
    if (x && x->cls > FART_MAC_CLASS_INTERACTIVE && (!*o || x->n < (*o)->n))
        *o = x;
}

void fart_mac_qos_get(const fart_mac_t *m, struct fart_mac_qos_info *out)
{
    const struct job *j = &m->job;
    const struct txmsdu *o = NULL;
    bool others = false;

    memset(out, 0, sizeof(*out));
    if (!m->qos.on)
        return;
    out->inter_share = mac_qos_share_get(&m->qos.share, m->now, m->qos.tau);
    out->tx_share = mac_qos_share_get(&m->qos.tx, m->now, m->qos.tau);
    out->share_max = m->qos.share_max;
    /* the oldest MSDU of a lower class: in a queue, or in service alone */
    for (int i = 0; i < TXQ_MAX; i++)
        if (m->txq[i].used)
            for (const struct txmsdu *x = m->txq[i].head; x; x = x->next)
                qos_older(&o, x);
    if (j->active && !j->is_hello && !j->agg) {
        qos_older(&o, j->msdu);
        if (j->coded)
            qos_older(&o, j->cx);
    }
    for (int i = 0; i < ACT_MAX && !others; i++)
        others = act_fresh(m, &m->act[i]);
    out->contended = others || (o && m->now - o->enq > m->qos.target) ||
                     (m->qos.lower_lost_any &&
                      (double)(m->now - m->qos.lower_lost) < m->qos.tau);
    out->next = m->qos.next;
    out->lower_first = o ? o->n : m->qos.next;
}

/* Put `x` into the queue behind the window, in the order of the
 * classes: behind the MSDUs of its class, or in front of them with
 * `front` (an MSDU that was at the head before). */
static void qos_link(struct txq *q, struct txmsdu *x, bool front)
{
    struct txmsdu **pp = &q->head;

    while (*pp && ((*pp)->has_seq || (*pp)->cls < x->cls ||
                   (!front && (*pp)->cls == x->cls)))
        pp = &(*pp)->next;
    x->next = *pp;
    *pp = x;
    if (!x->next)
        q->tail = x;
}

static void qos_insert(fart_mac_t *m, struct txq *q, struct txmsdu *x)
{
    struct job *j = &m->job;

    qos_link(q, x, false);
    /* A job of a lower class that still waits for the medium gives way.
     * Its MSDUs stay in (or go back to) their queue; the backoff that
     * runs is kept, and the new job gets the window of its class. */
    if (j->active && !j->is_hello && m->state == ST_IDLE &&
        x->cls < j->cls && (j->q != q || !j->agg) &&
        ((j->agg && !j->an) || (j->msdu && !j->retries && !j->off))) {
        m->st.qos_preempt++;
        job_requeue(m);
    } else if (j->active && j->agg && j->q == q && x->cls < j->cls &&
               m->state == ST_IDLE) {
        j->cls = x->cls;
        const struct mac_qos_class *c = mac_qos_class(j->cls);
        if (m->bo_slots > c->cw_cap)
            m->bo_slots = rng_range(m, c->cw_cap + 1u);
    }
}

/* Full queue: drop the newest MSDU of the lowest class below `cls` that
 * is not in a window. */
static bool qos_pushout(fart_mac_t *m, unsigned cls)
{
    struct txq *vq = NULL;
    struct txmsdu **vpp = NULL;

    if (!m->qos.on)
        return false;
    for (int i = 0; i < TXQ_MAX; i++) {
        struct txq *q = &m->txq[i];

        if (!q->used)
            continue;
        for (struct txmsdu **pp = &q->head; *pp; pp = &(*pp)->next) {
            const struct txmsdu *x = *pp;

            if (x->has_seq || x->cls <= cls)
                continue;
            if (!vpp || x->cls > (*vpp)->cls ||
                (x->cls == (*vpp)->cls && x->enq >= (*vpp)->enq)) {
                vq = q;
                vpp = pp;
            }
        }
    }
    if (!vpp)
        return false;
    struct txmsdu *x = *vpp;
    *vpp = x->next;
    vq->tail = NULL;
    for (struct txmsdu *y = vq->head; y; y = y->next)
        vq->tail = y;
    qos_lower_lost(m, x->cls);
    free(x);
    m->q_len--;
    m->st.msdu_dropped++;
    m->st.qos_pushout++;
    return true;
}

/* CoDel for the MSDU `x` that leaves the queue `q` now. CoDel does not
 * drop when less than one MTU waits behind the packet. Here the queue
 * must hold one aggregate to fill the next access, so the limit is the
 * airtime of one aggregate (one MPDU of the largest size without
 * aggregation): MSDUs of the class behind `x` beyond that are a
 * standing queue. */
static bool qos_aqm_drop(fart_mac_t *m, struct txq *q, struct txmsdu *x)
{
    uint64_t behind = 0, lim;
    bool more = false;

    if (!m->qos.on || !mac_qos_class(x->cls)->aqm)
        return false;
    lim = m->agg_frames > 1 ? m->agg_air
                            : air(m, m->cfg.frag_threshold);
    for (const struct txmsdu *y = x->next; y && !more; y = y->next)
        if (y->cls == x->cls && !y->done) {
            behind += air(m, FART_DATA_HDR_LEN + m->id_len + y->len);
            more = behind > lim;
        }
    if (!mac_qos_codel(&q->codel[x->cls], m->now, m->now - x->enq, more,
                       m->qos.target, m->qos.interval))
        return false;
    x->done = 2;
    qos_lower_lost(m, x->cls);
    m->st.qos_aqm_drop++;
    return true;
}

/* An MSDU of the class `cls` was refused or dropped: when the class is
 * below interactive, other traffic waits (fart_mac_qos_get()). */
static void qos_lower_lost(fart_mac_t *m, unsigned cls)
{
    if (!m->qos.on || cls <= FART_MAC_CLASS_INTERACTIVE)
        return;
    m->qos.lower_lost_any = true;
    m->qos.lower_lost = m->now;
}

/* Airtime of a frame that we send: for the choice of the queue and for
 * the share of the interactive class. */
static void qos_charge(fart_mac_t *m, struct txq *q, unsigned cls,
                       size_t air_samples)
{
    if (!m->qos.on)
        return;
    if (q)
        mac_qos_share_add(&q->air, m->now, (double)air_samples, m->qos.tau);
    if (cls <= FART_MAC_CLASS_INTERACTIVE)
        mac_qos_share_add(&m->qos.share, m->now, (double)air_samples,
                          m->qos.tau);
    mac_qos_share_add(&m->qos.tx, m->now, (double)air_samples, m->qos.tau);
}

/* Backoff of a new job: the window of its class, and its extra slots. */
static void qos_backoff(fart_mac_t *m)
{
    const struct mac_qos_class *c;

    if (!m->qos.on || !m->job.active)
        return;
    c = mac_qos_class(m->job.cls);
    if (m->bo_slots > c->cw_cap)
        m->bo_slots = rng_range(m, c->cw_cap + 1u);
    m->bo_slots += c->aifs;
}

/* ------------------------------------------ reverse direction grant */

/* The BLOCK_ACK that we owe to `src` may carry our aggregate after it. */
static void rdg_offer(fart_mac_t *m, fart_addr_t src, bool chain)
{
    const struct neigh *e;

    if (!(m->cfg.flags & FART_MAC_F_RDG))
        return;
    /* The aggregate came in a grant itself. Grant back only on a link
     * of two: a third station that is active, or that took part in an
     * exchange lately, would wait for its slot. And only while the
     * exchange is short, so that a new station gets in. */
    if (chain && (m->now >= m->x_start + m->rdg_chain || act_others(m, src) ||
                  part_others(m, src)))
        return;
    e = neigh_get(m, src);
    if (!(m->cfg.flags & FART_MAC_F_AGG_ALL) &&
        !(e && (e->n.caps & FART_CAP_RDG)))
        return;
    m->rdg_ok = true;
    m->rdg_peer = src;
}

/* The BLOCK_ACK has left: our aggregate to its receiver follows in the
 * next tick, if we have one that can go now. */
static void rdg_start(fart_mac_t *m)
{
    struct job *j = &m->job;
    struct txq *q;

    m->rdg_ok = false;
    if (m->state != ST_IDLE || leave_on(m) || m->shut || !m->tx_enable ||
        (m->cfg.duty_cycle_pct && m->duty_credit < 0))
        return;
    q = txq_get(m, m->rdg_peer, false);
    if (!q || !q->head || !q->sync || q->need_bar || q->hole ||
        !agg_head(m, q))
        return;
    if (j->active) {
        if (j->is_hello || (j->agg && j->an) ||
            (!j->agg && (j->retries || j->off)))
            return;
        job_requeue(m);
    }
    memset(j, 0, sizeof(*j));
    j->active = true;
    j->agg = true;
    j->rdg = true;
    j->replan = true;
    j->q = q;
    j->dst = q->dst;
    j->cls = (uint8_t)qos_qclass(q);
    q->last = m->now;
    m->burst_start = m->now;
    m->state = ST_SIFS;
    m->sifs_at = m->tx_end;
    m->x_init = m->rdg_peer; /* still its exchange */
    m->x_peer = m->addr;
    m->st.rdg_tx++;
}

static void schedule_hello(fart_mac_t *m, fart_sample_t from)
{
    /* interval +/- 25 %, so the HELLOs of two stations do not lock */
    uint32_t iv = ms2s(m, hello_ms_now(m));
    uint32_t span = iv / 2u;
    m->next_hello = from + iv - span / 2u + rng_range(m, span + 1u);
}

/* Take the next job: a due HELLO first, then the queue. */
static void job_fetch(fart_mac_t *m)
{
    struct job *j = &m->job;

    if (m->shut)
        return;
    if (m->np_set) {
        m->np_set = false;
        params_apply(m, &m->np);
    }
    /* Identification: a HELLO when it is due, a HELLO before the first
     * DATA frame of this station, a LEAVE as the last frame. */
    bool hello = m->hello_on &&
                 (m->now >= m->next_hello || (!m->id_sent && m->q_len));
    if (!leave_on(m) && m->respq_len) {
        /* hotspot: an ACCEPT or REJECT goes before all other traffic */
        memset(j, 0, sizeof(*j));
        j->resp = m->respq[m->respq_head];
        m->respq_head = (m->respq_head + 1) % RESPQ_MAX;
        m->respq_len--;
        j->active = true;
        j->is_hello = true;
        j->mtype = j->resp.type;
        j->need_bo = true;
        j->dst = j->resp.dst;
        return;
    }
    if (!leave_on(m) && m->cl.join_due) {
        struct client *c = &m->cl;

        memset(j, 0, sizeof(*j));
        j->active = true;
        j->is_hello = true;
        j->mtype = FART_FT_JOIN;
        j->need_bo = true;
        j->dst = c->a.hotspot;
        c->join_due = false;
        c->waiting = true;
        c->a.join_attempts++;
        /* job_done() sets the exact deadline. This one is for a JOIN
         * that never leaves (channel busy, radio refuses). */
        c->reply_deadline = m->now + 4u * ms2s(m, m->cfg.join_timeout_ms);
        return;
    }
    if (leave_on(m) || hello) {
        memset(j, 0, sizeof(*j));
        j->active = true;
        j->is_hello = true;
        j->is_leave = leave_on(m);
        j->mtype = j->is_leave ? FART_FT_LEAVE :
                   m->cfg.role == FART_MAC_ROLE_HOTSPOT ? FART_FT_BEACON
                                                        : FART_FT_HELLO;
        j->need_bo = true;
        j->dst = FART_ADDR_BROADCAST;
        wake_hello_fetched(m);
        return;
    }
    /* The queues of the destinations, in turn. With traffic classes:
     * the queue that qos_pick() chooses. */
    struct txq *pick = NULL;
    if (m->qos.on && !(pick = qos_pick(m)))
        return;
    for (unsigned k = 1; k <= TXQ_MAX; k++) {
        unsigned idx = pick ? (unsigned)(pick - m->txq) : (m->rr + k) % TXQ_MAX;
        struct txq *q = &m->txq[idx];
        struct txmsdu *x;

        if (!q->used)
            continue;
        while ((x = q->head) != NULL &&
               m->now - x->enq > m->msdu_lifetime) {
            m->st.msdu_expired++;
            x->done = 2;
            txq_sweep(m, q);
        }
        if (!x && !(q->hole && q->sync))
            continue;
        m->rr = idx;
        q->last = m->now;
        memset(j, 0, sizeof(*j));
        if (x && cope_pair(m, q, x))
            return;
        j->active = true;
        j->need_bo = true;
        j->dst = q->dst;
        /* Out of step (no window with the receiver): the head goes
         * alone, with its own ACK, which starts the window of the
         * receiver behind it and puts the queue in step. An MSDU of the
         * window given up (hole): towards a receiver that combines the
         * head goes alone too, because a copy of the data adds to its
         * sum and a BLOCK_ACK_REQ does not; towards any other receiver
         * the aggregate starts with BLOCK_ACK_REQ, which moves its
         * window in the same access. The head goes alone only if its
         * fate is known: a head that was on air after the last
         * BLOCK_ACK (an MSDU expired while the aggregate went again)
         * may have arrived, and the receiver would take it alone as a
         * new one. Empty with a hole: BLOCK_ACK_REQ alone, because the
         * receiver may hold later MSDUs. */
        bool alone = x && (!q->sync ||
                           (q->hole && harq_peer(m, q->dst) &&
                            !(x->has_seq && x->pending)));
        if (!x || (!alone && agg_head(m, q))) {
            j->agg = true;
            j->q = q;
            j->cls = (uint8_t)qos_job_class(m);
            return;
        }
        if (!x->has_seq && qos_aqm_drop(m, q, x)) {
            txq_sweep(m, q);
            memset(j, 0, sizeof(*j));
            if (pick)
                return; /* choose again at the next tick */
            continue;
        }
        q->head = x->next;
        if (!q->head)
            q->tail = NULL;
        x->next = NULL;
        m->q_len--;
        j->msdu = x;
        j->cls = x->cls;
        if (x->has_seq) {
            /* the oldest MSDU of the window keeps its number, and a
             * copy that was on air before carries RETRY */
            j->seq = x->seq;
            j->retry = x->sent;
            j->harq = x->harq;
        } else {
            j->seq = q->seq_next;
            q->seq_next = seq_add(q->seq_next, 1);
        }
        /* only towards a receiver with a block acknowledgement window,
         * where a BLOCK_ACK_REQ did this job before */
        j->resync = alone && agg_peer(m, q->dst);
        if (j->resync)
            m->st.agg_resync++;
        return;
    }
}

/* Contention: count the backoff and send when it is our turn. */
static void access_step(fart_mac_t *m, bool busy)
{
    if (leave_on(m) && m->job.active && !m->job.is_leave) {
        /* shutdown or leave: the frame in service is given up */
        if (!m->job.is_hello && !m->job.agg)
            m->st.msdu_dropped++;
        if (m->job.coded)
            m->st.msdu_dropped++;
        job_end(m);
    }

    if (!m->job.active)
        job_fetch(m);

    fart_sample_t tf = t_free(m);
    bool idle = !busy && m->now >= tf;
    struct job *j = &m->job;
    /* frames that several stations send for one reason, without ACK */
    bool sync = j->active && (j->is_leave ||
                              (j->is_hello && j->mtype == FART_FT_JOIN));
    bool order, member;

    if (tf != m->bo_tfree) {
        m->bo_tfree = tf; /* a new idle period starts */
        m->bo_counted = 0;
    }
    if (idle && m->x_init != FART_ADDR_NONE) {
        act_commit(m, false); /* an exchange without its last frame */
        m->ring_ok = false;
    }
    /* a station can have left the order during a long idle period */
    if (idle && j->active && j->need_bo)
        m->ring_ok = false;
    if (!m->ring_ok || tf != m->ring_tf) {
        m->ring_ok = true;
        m->ring_tf = tf;
        ring_snapshot(m);
    }
    order = m->cfg.access == FART_MAC_ACCESS_ORDER && !m->bo_slots_any;
    /* Ordered access: a station of the order sends in its own slot,
     * every other station in the open slot. */
    member = order && m->ring_member;

    if (j->active && j->need_bo) {
        j->need_bo = false;
        m->job_wait = true;
        m->job_ready = m->now;
        if (order) {
            /* The open slot belongs to nobody, so a frame goes out in
             * it at once only on a medium that is idle already. After a
             * busy medium every station that waits would take the same
             * slot. A JOIN or a LEAVE never goes at once: the clients
             * that heard one BEACON send their JOIN for one reason, and
             * no answer shows the collision. A repetition keeps its
             * backoff. */
            if (!m->cw_grown) {
                m->bo_slots = 0;
                if (!member && (sync || !idle))
                    m->bo_slots = rng_range(m, (j->is_hello ? MGMT_TURNS
                                                            : OPEN_TURNS) + 1u);
            }
        } else if (j->is_leave) {
            /* Stations that are stopped together send their LEAVE in
             * the same block of an idle medium, and no answer shows the
             * collision. */
            if (m->bo_slots == 0)
                m->bo_slots = rng_range(m, LEAVE_CW + 1u);
        } else {
            /* A new frame goes out at once only if the medium was idle
             * for DIFS and no backoff runs. Else it gets a random
             * backoff. */
            if (!idle && m->bo_slots == 0)
                m->bo_slots = rng_range(m, (uint32_t)m->cw + 1u);
            qos_backoff(m);
        }
    }
    if (!idle)
        return;

    uint64_t avail = (m->now - tf) / m->t.slot;

    if (order) {
        /* Only the first tick of a slot: a burst that starts later is
         * not visible at the start of the next slot. A lower class
         * starts one round later. The backoff counts the turns of this
         * station that it lets pass. */
        uint64_t dt = m->now - tf;
        unsigned cls = m->qos.on && j->active ? qos_job_class(m) : 0;
        uint64_t off = member ? m->ring_my : m->ring_open;

        if (!j->active)
            return;
        if (cls > FART_MAC_CLASS_INTERACTIVE)
            off += (uint64_t)m->ring_r * (cls - FART_MAC_CLASS_INTERACTIVE);
        if (avail < off)
            return;
        if (m->ring_alone && m->bo_slots == 0) {
            /* No other station was active: every tick from the slot of
             * this station on is good, as on an idle medium with a
             * random backoff. The slots before it stay free, so that a
             * station that is not active gets in next to a saturated
             * one. */
        } else {
            if (dt % m->t.slot >= m->t.block ||
                (avail - off) % m->ring_r != 0)
                return;
            if (m->bo_slots != 0) {
                m->bo_slots--;
                m->st.backoff_slots++;
                return;
            }
        }
    } else {
        uint64_t n = avail - m->bo_counted;

        /* Next to stations with ordered slots few slots stay idle, so
         * each idle period counts for one slot at least. */
        if (m->bo_slots_any && tf != m->bo_period) {
            m->bo_period = tf;
            if (m->bo_slots != 0) {
                m->bo_slots--;
                m->st.backoff_slots++;
            }
        }
        m->bo_counted = avail;
        if (n > m->bo_slots)
            n = m->bo_slots;
        m->bo_slots -= (uint32_t)n;
        m->st.backoff_slots += n;
        if (m->bo_slots != 0 || !j->active)
            return;
    }
    if (m->cfg.duty_cycle_pct && m->duty_credit < 0) {
        m->st.duty_defer++;
        return;
    }
    m->sent_member = member;
    if (member)
        m->st.access_turn++;
    else
        m->st.access_backoff++;
    if (after_exchange(m))
        m->st.access_xifs++;
    if (m->job_wait) {
        m->job_wait = false;
        m->st.access_wait_samples += m->now - m->job_ready;
        m->st.access_n++;
    }
    if (!j->is_hello) {
        act_commit(m, false);
        m->x_init = m->addr;
        m->x_peer = j->dst;
        m->x_start = m->now;
    }
    send_job_frame(m, true);
}

/* ---------------------------------------------------------- housekeeping */

static void neighbour_lost(fart_mac_t *m, struct neigh *e)
{
    fart_addr_t a = e->n.addr;
    bool partner = e->n.partner;

    e->used = false;
    aggrx_forget(m, a);
    rate_forget(m, a);
    net_forget(m, a);
    event(m, FART_MAC_EV_NEIGHBOUR_LOST, a);
    if (partner && m->ops.neighbour)
        m->ops.neighbour(m->user, a, NULL, 0);
}

static void housekeeping(fart_mac_t *m)
{
    for (int i = 0; i < REASM_SLOTS; i++) {
        struct reasm *r = &m->reasm[i];
        if (r->used && m->now >= r->deadline) {
            r->used = false;
            m->st.reasm_timeout++;
        }
    }
    for (int i = 0; i < NEIGH_MAX; i++) {
        struct neigh *e = &m->neigh[i];
        if (!e->used)
            continue;
        uint64_t to_ms = m->cfg.neighbour_timeout_ms;
        if (to_ms == 0) {
            uint64_t iv = e->hello_int_ms ? e->hello_int_ms
                                          : m->cfg.hello_interval_ms;
            to_ms = iv * 7u / 2u;
        }
        /* The PHY can report a burst a few samples before its end, so
         * last_heard can be ahead of this tick: no unsigned difference
         * without the comparison. */
        if (m->now > e->n.last_heard &&
            m->now - e->n.last_heard > ms2s(m, to_ms))
            neighbour_lost(m, e);
    }
    for (int i = 0; i < AGGRX_MAX; i++) {
        struct aggrx *a = &m->aggrx[i];
        if (a->used && a->map && m->now >= a->deadline) {
            /* the missing MSDU did not come: stop waiting for it */
            m->st.rx_reorder_timeout++;
            aggrx_flush(m, a);
        }
    }
    for (unsigned i = 0; i < FART_MAC_STRANGERS_MAX; i++) {
        struct stranger *x = &m->strangers[i];

        if (x->used && m->now > x->s.last_heard &&
            m->now - x->s.last_heard >
                (fart_sample_t)FART_MAC_STRANGER_TIMEOUT_S *
                    m->cfg.sample_rate)
            x->used = false;
    }
    for (unsigned i = 0; i < FART_MAC_NETS_MAX; i++)
        if (m->nets[i].used && !neigh_get(m, m->nets[i].n.addr))
            m->nets[i].used = false; /* its neighbour entry was reused */
    if (m->cfg.role == FART_MAC_ROLE_HOTSPOT) {
        hs_housekeeping(m);
        wake_hs_eval(m);
    }
    partners_eval(m);
}

/* ------------------------------------------------------------------ tick */

void fart_mac_tick(fart_mac_t *m, fart_sample_t now, bool busy,
                   float power_db)
{
    (void)power_db; /* kept for an adaptive CCA threshold */

    if (!m->timing_ok) {
        /* Learn the block length from the first two ticks. */
        if (m->have_tick && now > m->now)
            timing_init(m, (uint32_t)(now - m->now));
    }
    if (m->cfg.duty_cycle_pct && m->have_tick && now > m->now) {
        m->duty_credit += (int64_t)(now - m->now) * m->cfg.duty_cycle_pct;
        if (m->duty_credit > m->duty_cap)
            m->duty_credit = m->duty_cap;
    }
    if (!m->have_tick) {
        m->have_tick = true;
        m->now = now;
        if (m->hello_on)
            m->next_hello = now + rng_range(m, ms2s(m, HELLO_FIRST_MS));
        wake_first_tick(m);
        m->next_house = now;
    }
    m->now = now;
    if (!m->timing_ok)
        return;

    if (m->state == ST_TX) {
        /* Our burst is on air; the receiver is blanked. If the daemon
         * lost the tx_done call, do not hang for ever. */
        if (now >= m->tx_end + 4u * m->t.block + m->t.turnaround) {
            m->st.tx_error++;
            finish_tx(m);
        }
        return;
    }

    if (busy) {
        m->busy_until = max_t(m->busy_until, now);
        m->last_busy = max_t(m->last_busy, now);
        m->st.cca_busy++;
    }

    if (now >= m->next_house) {
        m->next_house = now + ms2s(m, HOUSEKEEP_MS);
        housekeeping(m);
    }

    /* An RTS set the NAV, but neither CTS nor data followed: the
     * exchange did not happen, free the medium again. */
    if (m->rts_chk && now >= m->rts_chk_at) {
        m->rts_chk = false;
        if (m->last_busy <= m->rts_chk_ref &&
            m->nav_until == m->rts_nav_val) {
            m->nav_until = m->rts_nav_prev;
            m->st.nav_reset++;
        }
    }

    if (leave_on(m) && m->q_len &&
        (m->state == ST_IDLE || m->state == ST_SIFS)) {
        /* shutdown or leave in the middle of an aggregate: its burst has
         * ended, the rest is not sent */
        if (m->job.active && m->job.agg)
            job_end(m);
        m->state = ST_IDLE;
        queues_drop(m, NULL, true);
    }

    if (!m->tx_enable || m->shut) {
        /* Transmitter inhibit: owe nothing, start nothing. Exchanges
         * that wait for an answer still time out in the normal way. */
        m->resp_pending = false;
        if (m->state == ST_IDLE || m->state == ST_SIFS)
            return;
    }

    /* Responses go first and do not look at the carrier sense. */
    if (m->resp_pending) {
        if (now < m->resp_at)
            return;
        m->resp_pending = false;
        if (now > m->resp_deadline) {
            m->st.resp_late++;
        } else if (start_tx(m, m->respbuf, m->resplen, TXW_RESP,
                            m->resp_prof) == 0) {
            return;
        }
    }

    switch (m->state) {
    case ST_WAIT_ACK:
        if (now < m->timeout_at)
            return;
        m->st.ack_timeout++;
        rate_outcome(m, 1, 1, false);
        tx_failed(m);
        break;
    case ST_WAIT_CTS:
        if (now < m->timeout_at)
            return;
        m->st.cts_timeout++;
        rate_outcome(m, 0, 0, false);
        tx_failed(m);
        break;
    case ST_WAIT_BA:
        if (now < m->timeout_at)
            return;
        m->st.ba_timeout++;
        /* one event, whatever the size of the aggregate: its MPDUs can
         * have arrived, and the BLOCK_ACK was lost */
        rate_outcome(m, m->job.an ? 1 : 0, m->job.an ? 1 : 0, false);
        agg_fail(m, true);
        break;
    case ST_SIFS:
        if (now >= m->sifs_at)
            send_job_frame(m, false);
        return;
    default:
        break;
    }
    addr_step(m);
    if (m->cfg.role == FART_MAC_ROLE_CLIENT) {
        cl_step(m);
        wake_cl_eval(m);
    }
    if (m->state == ST_IDLE)
        access_step(m, busy);
}

/* The earliest of the times after `now` (0 = none). */
static void dl_min(fart_sample_t *d, fart_sample_t now, fart_sample_t t)
{
    if (t > now && t < *d)
        *d = t;
}

fart_sample_t fart_mac_next_deadline(const fart_mac_t *m)
{
    const fart_sample_t now = m->now;
    const struct client *c = &m->cl;
    fart_sample_t d = NEVER;

    /* work at every tick: the block length is still learnt, a frame
     * waits for the channel (backoff, DIFS, the queues, expiry), the
     * station leaves, new parameters or the ordered access wait */
    if (!m->have_tick || !m->timing_ok || m->job.active || m->q_len ||
        m->respq_len || c->join_due || m->np_set || leave_on(m) ||
        !m->ring_ok || m->ring_tf != t_free(m))
        return now;
    for (unsigned k = 0; k < TXQ_MAX; k++)
        if (m->txq[k].used && m->txq[k].hole && m->txq[k].sync)
            return now;
    switch (m->state) {
    case ST_TX:
        /* fart_mac_tx_done() ends it; else the guard of fart_mac_tick() */
        dl_min(&d, now, m->tx_end + 4u * m->t.block + m->t.turnaround);
        break;
    case ST_WAIT_ACK:
    case ST_WAIT_CTS:
    case ST_WAIT_BA:
        dl_min(&d, now, m->timeout_at);
        break;
    case ST_SIFS:
        dl_min(&d, now, m->sifs_at);
        break;
    default:
        break;
    }
    if (m->resp_pending)
        dl_min(&d, now, m->resp_at);
    if (m->rts_chk)
        dl_min(&d, now, m->rts_chk_at);
    if (m->x_init != FART_ADDR_NONE)
        dl_min(&d, now, t_free(m));
    dl_min(&d, now, m->next_house);
    if (m->hello_on)
        dl_min(&d, now, m->next_hello);
    if (m->w.reply_at != NEVER)
        dl_min(&d, now, m->w.reply_at);
    if (m->w.id_at != NEVER)
        dl_min(&d, now, m->w.id_at);
    if (m->addr_tent && m->addr_tent_run)
        dl_min(&d, now, m->addr_tent_until);
    if (m->conf_on)
        dl_min(&d, now, m->conf_until);
    if (m->cfg.role == FART_MAC_ROLE_CLIENT) {
        /* cl_step() and wake_cl_eval() */
        dl_min(&d, now, c->join_at);
        dl_min(&d, now, c->reply_deadline);
        dl_min(&d, now, c->renew_at);
        dl_min(&d, now, c->collect_until);
        dl_min(&d, now, c->chal_until);
        dl_min(&d, now, c->a.lease_until);
        if (c->a.state == FART_ASSOC_ASSOCIATED)
            dl_min(&d, now, m->w.hs_heard +
                   wake_hello_timeout(m, neigh_get((fart_mac_t *)m,
                                                   c->a.hotspot)) + 1u);
    }
    return d;
}

/* -------------------------------------------------------------- receiver */

static void schedule_resp(fart_mac_t *m, size_t len, fart_sample_t end)
{
    m->rdg_ok = false; /* send_ba() sets it again for its BLOCK_ACK */
    len = add_callsign(m, m->respbuf, len);
    m->resplen = len;
    m->resp_pending = len != 0;
    m->resp_prof = m->rx_resp_prof;
    m->resp_at = end + m->t.sifs;
    m->resp_deadline = m->resp_at + m->t.rx_latency + 2u * m->t.block;
}

static struct dedup *dedup_get(fart_mac_t *m, fart_addr_t src, bool create)
{
    struct dedup *victim = &m->dedup[0];

    for (int i = 0; i < DEDUP_MAX; i++) {
        struct dedup *d = &m->dedup[i];
        if (d->valid && d->src == src)
            return d;
        if (!d->valid)
            victim = d;
        else if (victim->valid && d->t < victim->t)
            victim = d;
    }
    if (!create)
        return NULL;
    victim->valid = false;
    victim->src = src;
    return victim;
}

static struct reasm *reasm_find(fart_mac_t *m, fart_addr_t src, bool bcast)
{
    for (int i = 0; i < REASM_SLOTS; i++) {
        struct reasm *r = &m->reasm[i];
        if (r->used && r->src == src && r->bcast == bcast)
            return r;
    }
    return NULL;
}

static struct reasm *reasm_alloc(fart_mac_t *m)
{
    struct reasm *victim = &m->reasm[0];

    for (int i = 0; i < REASM_SLOTS; i++) {
        struct reasm *r = &m->reasm[i];
        if (!r->used)
            return r;
        if (r->deadline < victim->deadline)
            victim = r;
    }
    m->st.rx_frag_drop++; /* the oldest partial MSDU makes room */
    return victim;
}

static void deliver(fart_mac_t *m, fart_addr_t src, uint8_t pt,
                    const uint8_t *msdu, size_t len)
{
    if (pt == FART_PT_RELAY && relay_rx(m, src, msdu, len))
        return;
    m->st.msdu_received++;
    m->st.msdu_bytes_received += len;
    if (m->ops.deliver)
        m->ops.deliver(m->user, src, pt, msdu, len);
}

/* ----------------------------------------------- aggregate, receiver */

static struct aggrx *aggrx_get(fart_mac_t *m, fart_addr_t src, bool create)
{
    struct aggrx *victim = &m->aggrx[0];

    for (int i = 0; i < AGGRX_MAX; i++) {
        struct aggrx *a = &m->aggrx[i];
        if (a->used && a->src == src)
            return a;
        if (!victim->used)
            continue;
        if (!a->used || a->last < victim->last)
            victim = a;
    }
    if (!create)
        return NULL;
    if (victim->used)
        aggrx_flush(m, victim); /* the sender we did not hear the longest */
    victim->used = true;
    victim->src = src;
    victim->win = 0;
    victim->map = 0;
    return victim;
}

/* Take the MSDU at the start of the window out of the store. */
static void aggrx_pop(fart_mac_t *m, struct aggrx *a)
{
    unsigned i = a->win % FART_MAC_BA_WINDOW;

    if (a->map & 1u) {
        deliver(m, a->src, a->held[i].pt, a->held[i].data, a->held[i].len);
        free(a->held[i].data);
        a->held[i].data = NULL;
    } else if (a->map) {
        m->st.rx_reorder_skip++; /* a later MSDU waited for this one */
    }
    a->map >>= 1;
    a->win = seq_add(a->win, 1);
}

/* Deliver the MSDUs that are in order now. */
static void aggrx_release(fart_mac_t *m, struct aggrx *a)
{
    while (a->map & 1u)
        aggrx_pop(m, a);
}

/* Move the start of the window to `to`: deliver what is held before
 * it, give up what is missing. */
static void aggrx_advance(fart_mac_t *m, struct aggrx *a, uint16_t to)
{
    while (a->map && a->win != to)
        aggrx_pop(m, a);
    a->win = to;
    aggrx_release(m, a);
}

/* Deliver all held MSDUs in order; the window starts after the last. */
static void aggrx_flush(fart_mac_t *m, struct aggrx *a)
{
    while (a->map)
        aggrx_pop(m, a);
}

static void aggrx_forget(fart_mac_t *m, fart_addr_t src)
{
    struct aggrx *a = aggrx_get(m, src, false);

    if (a) {
        aggrx_flush(m, a);
        a->used = false;
    }
}

/* Answer with BLOCK_ACK: window start and the MSDUs behind a gap. */
static void send_ba(fart_mac_t *m, const struct aggrx *a, fart_addr_t dst,
                    uint64_t dur, fart_sample_t end, float snr_db)
{
    struct fart_frame_hdr h;

    hdr_init(m, &h, FART_FT_BLOCK_ACK, dst, dur_enc(m, dur));
    schedule_resp(m, fart_frame_build_ba(m->respbuf, FART_BA_LEN, &h, a->win,
                                         fart_snr_encode(snr_db),
                                         fart_ber_encode(m->rx_ber), a->map),
                  end);
    m->st.tx_ba++;
}

/* A DATA frame of an aggregate. */
static void rx_agg_data(fart_mac_t *m, const struct fart_frame_hdr *h,
                        uint16_t seq, uint8_t pt, const uint8_t *pl,
                        size_t plen, fart_sample_t end, float snr_db)
{
    struct aggrx *a = aggrx_get(m, h->src, false);

    m->st.rx_agg_mpdu++;
    if (!a) {
        /* No BLOCK_ACK_REQ came before (we started later than the
         * sender): the window starts with the first frame we hear. */
        a = aggrx_get(m, h->src, true);
        a->win = seq;
    }
    a->last = end;
    unsigned d = seq_diff(seq, a->win);
    if (d >= FART_SEQ_MOD / 2u) {
        m->st.rx_dup++; /* before the window: delivered or given up */
    } else {
        if (d >= FART_MAC_BA_WINDOW) {
            /* beyond the window: the sender moved on */
            aggrx_advance(m, a, seq_add(seq, FART_SEQ_MOD -
                                             (FART_MAC_BA_WINDOW - 1u)));
            d = seq_diff(seq, a->win);
        }
        if (d == 0) {
            deliver(m, h->src, pt, pl, plen);
            a->map >>= 1;
            a->win = seq_add(a->win, 1);
            aggrx_release(m, a);
        } else if ((a->map >> d) & 1u) {
            m->st.rx_dup++;
        } else {
            unsigned i = seq % FART_MAC_BA_WINDOW;
            uint8_t *copy = malloc(plen ? plen : 1u);

            if (!copy) {
                m->st.rx_frag_drop++;
            } else {
                if (plen)
                    memcpy(copy, pl, plen);
                free(a->held[i].data);
                a->held[i].data = copy;
                a->held[i].len = (uint16_t)plen;
                a->held[i].pt = pt;
                a->map |= 1ull << d;
                m->st.rx_reorder_held++;
            }
        }
    }
    /* The timer runs from the last frame of the sender: while it
     * sends, it repeats the missing MSDU or says that it gave it up. */
    a->deadline = end + m->reorder;
    if (h->flags & FART_FF_BA_REQ) {
        send_ba(m, a, h->src, 0, end, snr_db);
        if (h->flags & FART_FF_RDG)
            m->st.rdg_rx++;
        rdg_offer(m, h->src, (h->flags & FART_FF_RDG) != 0);
    }
}

/* BLOCK_ACK_REQ: the sender gives its window and requests a BLOCK_ACK. */
static void rx_bar(fart_mac_t *m, const struct fart_frame_hdr *h,
                   const uint8_t *mpdu, fart_sample_t end, float snr_db)
{
    uint16_t v = fart_get16(mpdu + 10);
    uint16_t ssn = fart_seqctl_seq(v);
    struct aggrx *a = aggrx_get(m, h->src, false);

    if (!a) {
        a = aggrx_get(m, h->src, true);
        a->win = ssn;
    } else {
        unsigned d = seq_diff(ssn, a->win);
        if (d != 0 && d < FART_SEQ_MOD / 2u)
            aggrx_advance(m, a, ssn);
    }
    a->last = end;
    a->deadline = end + m->reorder;
    /* as a CTS: the BLOCK_ACK reserves the time of the aggregate that
     * the sender announced */
    uint64_t d = dur_dec(m, h->duration);
    uint64_t used = (uint64_t)m->t.resp_gap +
                    resp_air(m, FART_BA_LEN, m->t.ba_air);
    send_ba(m, a, h->src, d > used ? d - used : 0, end, snr_db);
}

/* BLOCK_ACK: the answer to our aggregate or to our BLOCK_ACK_REQ. */
static void rx_ba(fart_mac_t *m, const struct fart_frame_hdr *h,
                  const uint8_t *mpdu, fart_sample_t end)
{
    struct job *j = &m->job;

    m->st.rx_ba++;
    if (m->state != ST_WAIT_BA || !j->active || !j->agg || h->src != j->dst) {
        m->st.rx_ba_unexpected++;
        return;
    }
    struct txq *q = j->q;
    uint16_t ssn = fart_seqctl_seq(fart_get16(mpdu + 10));
    uint64_t map = fart_get64(mpdu + 14);
    /* Our window: from the oldest MSDU that has no acknowledgement to
     * the next new sequence number. */
    uint16_t lo = q->head && q->head->has_seq ? q->head->seq : q->seq_next;
    uint16_t hi = q->seq_next;
    bool was_bar = j->bar;
    unsigned r_sent = 0, r_lost = 0;

    rate_feedback(m, (int8_t)mpdu[12], mpdu[13]);
    q->fails = 0;
    cw_reset(m);
    j->an = j->ai = 0; /* the sweep below frees MSDUs of the plan */
    if (seq_diff(ssn, lo) > seq_diff(hi, lo)) {
        if (seq_diff(lo, ssn) < FART_MAC_BA_WINDOW) {
            /* The receiver still waits for an MSDU that we gave up (it
             * did not get our BLOCK_ACK_REQ): tell it again. Its bitmap
             * is good. */
            q->hole = true;
            was_bar = false;
        } else {
            /* The receiver has a window that is not ours (old state of
             * an earlier run): start again with a reset. */
            q->sync = false;
            for (struct txmsdu *x = q->head; x && x->has_seq; x = x->next)
                x->pending = false;
            agg_end(m);
            return;
        }
    }
    if (was_bar) {
        q->sync = true;
        q->need_bar = false;
        q->hole = false;
    }
    for (struct txmsdu *x = q->head; x && x->has_seq; x = x->next) {
        unsigned d = seq_diff(x->seq, ssn);

        if (!x->sent)
            continue;
        bool got = d >= FART_SEQ_MOD / 2u ||
                   (d < FART_MAC_BA_WINDOW && ((map >> d) & 1u));
        if (x->pending) {
            /* loss against the position in the aggregate: later MPDUs
             * fail more when the channel changes during the aggregate */
            unsigned pos = x->pos < FART_MAC_AGG_POS ? x->pos
                                                     : FART_MAC_AGG_POS - 1u;
            m->st.agg_pos_tx[pos]++;
            if (!got)
                m->st.agg_pos_lost[pos]++;
            r_sent++;
            r_lost += !got;
        }
        if (got) {
            x->done = 1;
        } else if (x->pending) {
            m->st.tx_retry++;
            if (++x->retries > m->cfg.retry_limit) {
                x->done = 2;
                m->st.tx_fail++;
            }
        }
        x->pending = false;
    }
    /* after a BLOCK_ACK_REQ the bitmap is about an earlier exchange,
     * which had its outcome */
    rate_outcome(m, j->bar ? 0 : r_sent, j->bar ? 0 : r_lost, true);
    txq_sweep(m, q);
    /* hole here: an MSDU was given up just now, the receiver must
     * hear of it before the next aggregate. */
    if (was_bar && !q->hole && agg_head(m, q)) {
        /* The medium is ours: the aggregate follows after SIFS. */
        j->bar = false;
        j->replan = true;
        m->state = ST_SIFS;
        m->sifs_at = end + m->t.sifs;
        return;
    }
    agg_end(m);
}

/* The receive window of `src` for a DATA frame with its own ACK. A
 * neighbour that announced no block acknowledgement never aggregates,
 * so it takes no entry from the senders that do. */
static struct aggrx *rx_data_window(fart_mac_t *m, fart_addr_t src)
{
    const struct neigh *e = neigh_get(m, src);

    if (e && !(e->n.caps & FART_CAP_BLOCK_ACK))
        return aggrx_get(m, src, false);
    return aggrx_get(m, src, true);
}

static void rx_data(fart_mac_t *m, const struct fart_frame_hdr *h,
                    const uint8_t *mpdu, size_t len, fart_sample_t end,
                    float snr_db)
{
    bool bcast = h->dst == FART_ADDR_BROADCAST;
    uint16_t sc = fart_get16(mpdu + 10);
    uint8_t pt = mpdu[12];
    const uint8_t *pl = mpdu + FART_DATA_HDR_LEN;
    size_t plen = len - FART_DATA_HDR_LEN;
    bool more = h->flags & FART_FF_MORE_FRAG;
    uint8_t frag = fart_seqctl_frag(sc);
    uint16_t seq = fart_seqctl_seq(sc);
    struct aggrx *ar = NULL;

    m->st.rx_data++;
    if (!bcast && (h->flags & FART_FF_AGG)) {
        if (frag != 0 || more)
            m->st.rx_malformed++; /* no fragments in an aggregate */
        else
            rx_agg_data(m, h, seq, pt, pl, plen, end, snr_db);
        return;
    }
    if (!bcast) {
        /* Always acknowledge, also a duplicate: our ACK was lost. */
        struct fart_frame_hdr a;
        uint64_t dur = 0;
        if (more) {
            uint64_t d = dur_dec(m, h->duration);
            uint64_t used = (uint64_t)m->t.resp_gap +
                            resp_air(m, ack_len(m), m->t.ack_air);
            dur = d > used ? d - used : 0;
        }
        hdr_init(m, &a, FART_FT_ACK, h->src, dur_enc(m, dur));
        const struct neigh *ne = (m->cfg.flags & FART_MAC_F_ACK_BER)
                                     ? neigh_get(m, h->src) : NULL;
        if (ne && (ne->n.caps & FART_CAP_ACK_BER))
            schedule_resp(m, fart_frame_build_ack_ber(
                                 m->respbuf, FART_ACK_BER_LEN, &a, sc,
                                 fart_snr_encode(snr_db),
                                 fart_ber_encode(m->rx_ber)), end);
        else
            schedule_resp(m, fart_frame_build_ack(m->respbuf, FART_ACK_LEN,
                                                  &a, sc,
                                                  fart_snr_encode(snr_db)),
                          end);

        struct dedup *d = dedup_get(m, h->src, true);
        if (d->valid && (h->flags & FART_FF_RETRY) && d->seqctl == sc &&
            end - d->t <= m->dedup_window) {
            d->t = end;
            m->st.rx_dup++;
            return;
        }
        d->valid = true;
        d->seqctl = sc;
        d->t = end;

        /* A frame with its own ACK: the window of this sender
         * continues after its sequence number. A sender that has not
         * aggregated to us before starts its window here, so that an
         * MPDU of its first aggregate that is lost is reported missing.
         * A sender of the window that sends its oldest MSDU alone (it
         * gave up an earlier one) keeps the later MSDUs held here.
         * Before the window or far beyond it: the sender started again
         * or moved on, what is held goes up first. */
        ar = frag == 0 ? rx_data_window(m, h->src) : NULL;
        if (ar) {
            ar->last = end;
            if (seq_diff(seq, ar->win) < FART_MAC_BA_WINDOW) {
                while (ar->win != seq)
                    aggrx_pop(m, ar);
                if (ar->map & 1u) {
                    m->st.rx_dup++; /* it came in an aggregate */
                    aggrx_release(m, ar);
                    return;
                }
            } else {
                aggrx_flush(m, ar);
            }
            ar->map >>= 1;
            ar->win = seq_add(seq, 1);
        }
    }

    if (frag == 0 && !more) {
        struct reasm *r = reasm_find(m, h->src, bcast);
        if (r)
            r->used = false; /* the sender gave up the old MSDU */
        deliver(m, h->src, pt, pl, plen);
        if (ar)
            aggrx_release(m, ar); /* the MSDUs held behind it */
        return;
    }

    struct reasm *r = reasm_find(m, h->src, bcast);
    if (frag == 0) {
        if (!r)
            r = reasm_alloc(m);
        r->used = true;
        r->bcast = bcast;
        r->src = h->src;
        r->seq = seq;
        r->next = 0;
        r->len = 0;
    } else if (!r || r->seq != seq || r->next != frag) {
        m->st.rx_frag_drop++;
        return;
    }
    if (r->len + plen > FART_MAC_MSDU_MAX) {
        r->used = false;
        m->st.rx_frag_drop++;
        return;
    }
    memcpy(r->buf + r->len, pl, plen);
    r->len += plen;
    r->next++;
    r->deadline = end + m->reasm_timeout;
    if (!more) {
        r->used = false;
        deliver(m, h->src, pt, r->buf, r->len);
    }
}

static void rx_ack(fart_mac_t *m, const struct fart_frame_hdr *h,
                   const uint8_t *mpdu, fart_sample_t end)
{
    struct job *j = &m->job;

    m->st.rx_ack++;
    if (m->state == ST_WAIT_ACK && j->active && j->coded &&
        cope_rx_ack(m, h, fart_get16(mpdu + 10)))
        return;
    if (m->state != ST_WAIT_ACK || !j->active || h->src != j->dst ||
        fart_get16(mpdu + 10) != fart_seqctl(j->seq, j->frag)) {
        m->st.rx_ack_unexpected++;
        return;
    }
    m->st.tx_ack++;
    cw_reset(m);
    rate_feedback(m, (int8_t)mpdu[12],
                  m->rx_len >= FART_ACK_BER_LEN ? mpdu[13] : FART_BER_UNKNOWN);
    rate_outcome(m, 1, 0, true);
    if (j->off + j->plen < j->msdu->len)
        next_fragment(m, end);
    else
        job_done(m);
}

/* Two key ids are the same key. */
static bool key_eq(const uint8_t *a, const uint8_t *b)
{
    return memcmp(a, b, FART_AUTH_KEYID_LEN) == 0;
}

static struct neigh *neigh_get(fart_mac_t *m, fart_addr_t a)
{
    for (int i = 0; i < NEIGH_MAX; i++) {
        struct neigh *e = &m->neigh[i];
        if (e->used && e->n.addr == a)
            return e;
    }
    return NULL;
}

/* An entry for the new neighbour `a`. In a full table the neighbour
 * that was silent for the longest time makes room. A verified neighbour
 * gives way only to a verified station and only when no other entry is
 * left, so forged HELLOs can not push the verified stations out of the
 * table. NULL = no room for this station. */
static struct neigh *neigh_new(fart_mac_t *m, fart_addr_t a, bool verified)
{
    struct neigh *victim = NULL;

    for (int i = 0; i < NEIGH_MAX; i++) {
        struct neigh *e = &m->neigh[i];
        bool ev = e->n.auth == FART_AUTH_VERIFIED;

        if (!e->used) {
            victim = e;
            break;
        }
        if (ev && !verified)
            continue;
        if (!victim) {
            victim = e;
        } else if (ev != (victim->n.auth == FART_AUTH_VERIFIED)) {
            if (!ev)
                victim = e;
        } else if (e->n.last_heard < victim->n.last_heard) {
            victim = e;
        }
    }
    if (!victim)
        return NULL;
    if (victim->used)
        neighbour_lost(m, victim);
    memset(victim, 0, sizeof(*victim));
    victim->n.addr = a;
    return victim;
}

/* ---------------------------------------------------------- node address
 *
 * A station claims its address with each HELLO (ADDR TLV). An automatic
 * address is tentative from the moment the station takes it until
 * addr_probe_ms after its first HELLO with it: in that time every
 * neighbour that holds the address had the chance to answer.
 *
 * Conflict = one address, two UIDs. It is seen
 *   - directly: a frame with our address as source (fart_mac_rx()),
 *   - by a third station: the HELLOs of one address come with two UIDs
 *     in turn (addr_watch()). It reports the address and the UID that
 *     keeps it in its next HELLO, which it sends soon,
 *   - by the hotspot: a JOIN from the address of another client gets a
 *     REJECT with FART_REJECT_ADDR_IN_USE (hs_rx_join()).
 * fart_mac_addr_claim_cmp() says who keeps the address. The loser moves
 * if its address is automatic. A station that can not move keeps the
 * address and sets the conflict mark for the operator.
 */

static uint8_t addr_flags(const fart_mac_t *m)
{
    return (uint8_t)((m->auto_addr ? 0 : FART_ADDR_F_FIXED) |
                     (m->addr_tent ? FART_ADDR_F_TENTATIVE : 0));
}

/* The next HELLO soon after `from`, in the window of an answer to a new
 * neighbour. */
static void hello_soon(fart_mac_t *m, fart_sample_t from)
{
    fart_sample_t t = from + ms2s(m, HELLO_REPLY_MIN_MS) +
                      rng_range(m, ms2s(m, HELLO_REPLY_MAX_MS -
                                           HELLO_REPLY_MIN_MS));

    if (!m->hello_on)
        return;
    /* A silent hotspot has no periodic BEACON that could carry a claim
     * or a conflict report: it is an answer BEACON, which also stays due
     * when the hotspot goes silent before it left. */
    if (wake_silent_mode(m) && t < m->w.reply_at)
        m->w.reply_at = t;
    if (t < m->next_hello)
        m->next_hello = t;
}

/* A HELLO or BEACON has left. */
static void addr_hello_sent(fart_mac_t *m)
{
    if (m->addr_tent && !m->addr_tent_run) {
        m->addr_tent_run = true;
        m->addr_tent_until = m->tx_end + ms2s(m, m->cfg.addr_probe_ms);
    }
    /* the reports that were in the frame */
    if (m->notice_built) {
        unsigned n = m->notice_built < m->n_notice ? m->notice_built
                                                   : m->n_notice;
        m->st.addr_notice_tx += n;
        memmove(m->notice, m->notice + n,
                (m->n_notice - n) * sizeof(m->notice[0]));
        m->n_notice -= n;
        m->notice_built = 0;
    }
}

static void addr_step(fart_mac_t *m)
{
    if (m->addr_tent && m->addr_tent_run && m->now >= m->addr_tent_until)
        m->addr_tent = false;
    if (m->conf_on && m->now >= m->conf_until)
        m->conf_on = false;
}

/* Remember the other station of a conflict, for the operator. */
static void conflict_note(fart_mac_t *m, uint32_t uid, const uint8_t *tlv,
                          size_t tlv_len, fart_sample_t end)
{
    const uint8_t *v;
    size_t vl;

    m->st.addr_conflict++;
    m->conf_uid = uid;
    m->conf_last = end;
    m->conf_callsign[0] = '\0';
    if (tlv && fart_mac_tlv_find(tlv, tlv_len, FART_TLV_CALLSIGN, &v,
                                 &vl) == 0) {
        if (vl > FART_MAC_CALLSIGN_MAX)
            vl = FART_MAC_CALLSIGN_MAX;
        memcpy(m->conf_callsign, v, vl);
        m->conf_callsign[vl] = '\0';
    }
    event(m, FART_MAC_EV_ADDR_CONFLICT, m->addr);
}

/* We keep the address although another station uses it: the mark stays
 * for `ms` (0 = 3.5 HELLO intervals, the neighbour timeout) after the
 * last sign of the conflict. */
static void conflict_hold(fart_mac_t *m, uint64_t ms)
{
    fart_sample_t until = m->now + (ms ? ms2s(m, ms)
                                       : (fart_sample_t)m->hello_int * 7u / 2u);

    if (!m->conf_on || until > m->conf_until)
        m->conf_until = until;
    m->conf_on = true;
}

/* Tell the other station that the address is ours: a HELLO soon, but
 * not one for every frame of the other station. */
static void addr_defend(fart_mac_t *m)
{
    if (m->defend_ok && m->now < m->defend_t + ms2s(m, ADDR_DEFEND_MIN_MS))
        return;
    m->defend_ok = true;
    m->defend_t = m->now;
    m->st.addr_defend++;
    hello_soon(m, m->now);
}

/* Take the address `a`. */
static void addr_take(fart_mac_t *m, fart_addr_t a)
{
    struct client *c = &m->cl;

    m->addr = a;
    m->st.addr_moved++;
    m->addr_tent = m->auto_addr && m->hello_on;
    m->addr_tent_run = false;
    m->conf_on = false;
    m->defend_ok = false;
    event(m, FART_MAC_EV_ADDR_CHANGED, a);
    /* tell the others soon */
    hello_soon(m, m->now);
    /* A client asks its hotspot again at once: the slot of the hotspot
     * belongs to the key or the callsign, so the assignments stay. */
    if (m->cfg.role == FART_MAC_ROLE_CLIENT) {
        c->waiting = false;
        c->join_due = false;
        if (c->a.state == FART_ASSOC_ASSOCIATED)
            c->renew_at = m->now;
        else if (c->a.state == FART_ASSOC_JOINING)
            c->join_at = m->now;
    }
}

static void move_address(fart_mac_t *m)
{
    fart_addr_t a;

    do {
        a = (fart_addr_t)(1 + rng_range(m, 0xFFFEu));
    } while (a == m->addr || neigh_get(m, a));
    addr_take(m, a);
}

int fart_mac_set_addr(fart_mac_t *m, fart_addr_t addr, bool automatic)
{
    if (addr == FART_ADDR_BROADCAST)
        return -1;
    if (addr == FART_ADDR_NONE)
        automatic = true;
    if (m->cfg.role == FART_MAC_ROLE_HOTSPOT && automatic)
        return -1;
    m->auto_addr = automatic;
    if (addr == FART_ADDR_NONE) {
        move_address(m);
    } else if (addr != m->addr) {
        addr_take(m, addr);
    } else {
        /* the same address, another kind of claim */
        if (!automatic)
            m->addr_tent = false;
        hello_soon(m, m->now);
    }
    return 0;
}

/* May this frame make the station leave its node address? A station
 * that signs and has a verified neighbour, client or hotspot is pinned
 * to its address at those stations, so only a frame with a good
 * signature of a verified key moves it. Without that a HELLO that
 * anybody can send would push a verified station from its address. A
 * station with no verified partner takes part in the open address
 * protocol as the policy allows. */
static bool addr_may_move(fart_mac_t *m, const struct auth_res *ar)
{
    bool guarded = false;

    if (m->cfg.auth_mode == FART_MAC_AUTH_OFF)
        return true;
    if (ar->bad_callsign)
        return false;
    if (m->sign) {
        for (int i = 0; i < NEIGH_MAX && !guarded; i++)
            guarded = m->neigh[i].used &&
                      m->neigh[i].n.auth == FART_AUTH_VERIFIED;
        for (unsigned k = 0; k < m->nslots && !guarded; k++)
            guarded = m->slot[k].used && m->slot[k].active &&
                      m->slot[k].auth == FART_AUTH_VERIFIED;
        if (m->cfg.role == FART_MAC_ROLE_CLIENT &&
            m->cl.a.state != FART_ASSOC_SCAN &&
            m->cl.a.hotspot_auth == FART_AUTH_VERIFIED)
            guarded = true;
    }
    if (guarded)
        return ar->res == AR_OK;
    return auth_pass(m, m->addr, ar, false);
}

/* A frame with our address as source and (management frames) another
 * UID. `tlv` is NULL for a frame without UID. */
static void addr_conflict_direct(fart_mac_t *m, const uint8_t *mpdu,
                                 size_t len, const uint8_t *cs_field,
                                 fart_sample_t end, bool mgmt)
{
    const uint8_t *tlv = mgmt ? mpdu + FART_MGMT_HDR_LEN : NULL;
    size_t tlv_len = mgmt ? len - FART_MGMT_HDR_LEN : 0, vl;
    uint32_t uid = mgmt ? fart_get32(mpdu + 10) : 0;
    uint8_t oflags = 0;
    const uint8_t *v;
    struct auth_res ar;
    /* A conflict that nobody can solve, and the other station has heard
     * our claim already. A silent hotspot answers it once and not every
     * frame of the other station: each answer is a BEACON on air. */
    bool told = m->conf_on && wake_quiet(m);

    if (!mgmt) {
        /* DATA, ACK ... with our address: no UID and no claim, so no
         * decision and no mark for the operator. Our HELLO lets the
         * other station (or a neighbour) decide. */
        m->st.addr_conflict++;
        event(m, FART_MAC_EV_ADDR_CONFLICT, m->addr);
        if (!told)
            addr_defend(m);
        return;
    }
    conflict_note(m, uid, tlv, tlv_len, end);
    if (fart_mac_tlv_find(tlv, tlv_len, FART_TLV_ADDR, &v, &vl) == 0 &&
        vl >= 1)
        oflags = v[0];
    if (fart_mac_addr_claim_cmp(addr_flags(m), m->uid, oflags, uid) > 0) {
        /* The address is ours. The other station learns it from our
         * next HELLO. Two fixed stations: nobody can move. */
        if (!told)
            addr_defend(m);
        if (!m->auto_addr && (oflags & FART_ADDR_F_FIXED))
            conflict_hold(m, 0);
        return;
    }
    if (!m->auto_addr) {
        conflict_hold(m, 0);
        return;
    }
    /* A forged HELLO must not push a station from its address. */
    auth_check(m, mpdu, len, cs_field, end, &ar);
    if (addr_may_move(m, &ar))
        move_address(m);
}

/* The HELLO of a neighbour says that two stations use `addr`, and that
 * the station `uid` keeps it. */
static void addr_notice_rx(fart_mac_t *m, const uint8_t *tlv, size_t tlv_len,
                           fart_sample_t end, const struct auth_res *ar)
{
    size_t off = 0;

    if (!addr_may_move(m, ar))
        return; /* not from a station that may tell us to move */

    while (off + 2 <= tlv_len) {
        uint8_t t = tlv[off];
        size_t l = tlv[off + 1];
        const uint8_t *v = tlv + off + 2;

        if (off + 2 + l > tlv_len)
            return;
        off += 2 + l;
        if (t != FART_TLV_ADDR_CONFLICT || l < 6 ||
            fart_get16(v) != m->addr)
            continue;
        m->st.addr_notice_rx++;
        if (fart_get32(v + 2) == m->uid)
            continue; /* we keep it, the other station moves */
        conflict_note(m, fart_get32(v + 2), NULL, 0, end);
        if (m->auto_addr) {
            move_address(m);
            return;
        }
        conflict_hold(m, 0);
    }
}

/* Queue a report for the next HELLO and send that HELLO soon. */
static void addr_notice_queue(fart_mac_t *m, struct neigh *e, uint32_t keep,
                              fart_sample_t end)
{
    /* one report per address and HELLO interval */
    if (e->notice_ok && end < e->notice_t + m->hello_int)
        return;
    for (unsigned i = 0; i < m->n_notice; i++)
        if (m->notice[i].addr == e->n.addr) {
            m->notice[i].uid = keep;
            return;
        }
    if (m->n_notice >= ADDR_NOTICE_MAX)
        return;
    e->notice_ok = true;
    e->notice_t = end;
    m->notice[m->n_notice].addr = e->n.addr;
    m->notice[m->n_notice].uid = keep;
    m->n_notice++;
    hello_soon(m, end);
}

/* A HELLO of the neighbour `e` with `uid` and the claim `flags`: look
 * for two stations behind one address. `ar` is the signature check of
 * the HELLO. Called before the entry takes
 * the new UID. Returns true if the UID is not the one of the last HELLO
 * (the receive state of the address is then not valid any more). */
static bool addr_watch(fart_mac_t *m, struct neigh *e, bool is_new,
                       uint32_t uid, uint8_t flags, fart_sample_t end,
                       const struct auth_res *ar)
{
    if (is_new) {
        e->aflags = flags;
        e->aflags_t = end;
        /* The station of an entry with this UID took a new address: the
         * old entry is over, or it belongs to the other station of a
         * conflict again. */
        for (int i = 0; i < NEIGH_MAX && uid; i++) {
            struct neigh *o = &m->neigh[i];

            if (!o->used || o == e || o->n.uid != uid)
                continue;
            /* The UID is on air in clear. The entry of a verified
             * station ends only with a frame that it signed. */
            if (o->n.auth == FART_AUTH_VERIFIED &&
                !(ar->res == AR_OK && key_eq(o->n.key_id, ar->key_id)))
                continue;
            if (o->prev_ok) {
                o->n.uid = o->uid_prev;
                o->aflags = o->aflags_prev;
                o->prev_ok = false;
                aggrx_forget(m, o->n.addr);
            } else {
                neighbour_lost(m, o);
            }
        }
        return false;
    }
    if (e->n.uid == uid) {
        e->aflags = flags;
        e->aflags_t = end;
        return false;
    }
    /* Another UID than the last HELLO of this address. A station that
     * started again never shows its old UID again. Two stations show
     * theirs in turn: A, B, A. */
    uint64_t to_ms = m->cfg.neighbour_timeout_ms;
    if (to_ms == 0)
        to_ms = (uint64_t)(e->hello_int_ms ? e->hello_int_ms
                                           : m->cfg.hello_interval_ms) * 7u / 2u;
    if (e->prev_ok && e->uid_prev == uid &&
        end - e->prev_t <= ms2s(m, to_ms)) {
        addr_notice_queue(m, e, e->uid_keep, end);
    } else {
        /* The second UID shows up. If this is a conflict, the claims of
         * this moment say who was there first: a newcomer is still
         * tentative. The answer stays, also when the report comes after
         * the newcomer has become established. */
        /* A claim that was tentative in a HELLO longer ago than the
         * probe time is established by now. */
        uint8_t old = e->aflags;

        if (end - e->aflags_t > ms2s(m, m->cfg.addr_probe_ms))
            old &= (uint8_t)~FART_ADDR_F_TENTATIVE;
        e->uid_keep = fart_mac_addr_claim_cmp(flags, uid, old, e->n.uid) > 0
                          ? uid : e->n.uid;
    }
    e->prev_ok = true;
    e->uid_prev = e->n.uid;
    e->aflags_prev = e->aflags;
    e->prev_t = e->n.last_heard;
    e->aflags = flags;
    e->aflags_t = end;
    return true;
}

/* ------------------------------------------------ signature and policy
 *
 * Trust model
 * -----------
 * The known-keys database of the operator says which key belongs to
 * which callsign: one verified key per callsign, one callsign per key.
 * A station is verified when its control frame carries a good signature
 * of a verified key and claims the callsign of that key. From then on
 * the MAC holds a pin for it: node address, callsign and key id belong
 * together. The pin lives in the neighbour entry of the station until
 * the entry ends, in the slot of a verified client of a hotspot while
 * its lease runs, and at a client for its verified hotspot from the
 * choice of the network until the association ends (pin_find()).
 *
 * The rules, for the modes verify-if-known and require:
 *
 *  1. Callsign. A frame that claims the callsign of a verified key
 *     passes only with a good signature of that key. Without a
 *     signature or with another key it is dropped (FART_PIN_CALLSIGN).
 *  2. Key. A frame with a good signature of a verified key that claims
 *     another callsign is dropped (FART_PIN_KEY).
 *  3. Address. A control frame from a pinned address passes only with a
 *     good signature of the key of the pin. Everything else from that
 *     address is dropped (FART_PIN_ADDR), whatever callsign it claims
 *     and also when it claims none. So a frame that the station did
 *     not sign can not change its entry, end it with a LEAVE, end the
 *     lease or the association, or answer a JOIN in the name of a
 *     verified hotspot. A hotspot sends no answer to such a JOIN,
 *     because its signed REJECT with the nonce of a client would do
 *     the work of the forger. The callsign field of a DATA,
 *     ACK or other unsigned frame from a pinned address must name the
 *     callsign of the pin, and no such field gives an entry the
 *     callsign of a verified key.
 *  4. Room. A station that is not verified never pushes a verified one
 *     out of the neighbour table or out of the slots of a hotspot, and
 *     a guest on the node address of a verified client gives way to it.
 *  5. Own address. A station that signs and has a verified neighbour,
 *     client or hotspot leaves its node address only for a frame with
 *     a good signature of a verified key (addr_may_move()).
 *
 * A callsign is 1 to 16 characters of the alphabet of the callsign
 * field. A control frame with another CALLSIGN TLV is malformed and
 * dropped in every mode, so that a blank can not make a second spelling
 * of a verified callsign. The signature of a known key is checked
 * before the replay and the clock check (auth_check()), so only the
 * station itself can make a frame that counts as its replay.
 *
 * Every frame that breaks rule 1, 2 or 3 is counted and reported to the
 * operator (pin_alert()). In verify-if-known a station without a key,
 * or with a key that is not known, still passes as "not verified" as
 * long as it stays clear of the callsigns and the addresses of the
 * verified stations.
 *
 * Nothing re-pins by itself. A station with a new key stays out until
 * the operator replaces its key ("fartctl replace", which denies the
 * old key and verifies the new one in one step), or removes the old key
 * and confirms the new one. The daemon then calls
 * fart_mac_auth_drop_key() for the old key, which ends its pins. Two verified stations with one
 * node address are a conflict of the address protocol: the entry stays
 * with the first one and both learn of the conflict
 * (pin_addr_conflict()).
 *
 * The limit of the model: only HELLO, BEACON, LEAVE, JOIN, ACCEPT and
 * REJECT are signed. DATA, ACK and the other frames carry no signature
 * in any mode, and a partner is known by its node address.
 *
 * The IP adapter of the daemon carries the pin on to the IP addresses
 * of the station (src/daemon/ipbind.h, fart_mac_pinned()).
 */

/* The network name and the DTN name of a control frame are text for
 * the log and the control socket ("Text from the air" in fart/mac.h).
 * False for a frame with a blank, a control character or a byte above
 * ASCII in one of them, or with a name that is too long. */
static bool mgmt_text_ok(const uint8_t *mpdu, size_t len)
{
    const uint8_t *tlv = mpdu + FART_MGMT_HDR_LEN;
    size_t tlv_len = len - FART_MGMT_HDR_LEN, off = 0;

    while (off + 2 <= tlv_len && off + 2 + tlv[off + 1] <= tlv_len) {
        const char *v = (const char *)tlv + off + 2;
        size_t vl = tlv[off + 1];

        if (tlv[off] == FART_TLV_AP_INFO && vl >= FART_AP_INFO_FIXED_LEN &&
            (vl - FART_AP_INFO_FIXED_LEN > FART_NET_NAME_MAX ||
             !fart_mac_text_ok(v + FART_AP_INFO_FIXED_LEN,
                               vl - FART_AP_INFO_FIXED_LEN)))
            return false;
        if (tlv[off] == FART_TLV_DTN_NODE && vl >= 2 &&
            v[0] == FART_DTN_SCHEME_DTN &&
            (vl - 1 > FART_DTN_EID_MAX || !fart_mac_text_ok(v + 1, vl - 1)))
            return false;
        off += 2 + vl;
    }
    return true;
}

static bool is_mgmt(uint8_t type)
{
    return type == FART_FT_HELLO || type == FART_FT_BEACON ||
           type == FART_FT_LEAVE || type == FART_FT_JOIN ||
           type == FART_FT_ACCEPT || type == FART_FT_REJECT;
}

static struct keystate *key_find(fart_mac_t *m, const uint8_t *id)
{
    for (int i = 0; i < KEYS_MAX; i++)
        if (m->keys[i].used &&
            memcmp(m->keys[i].id, id, FART_AUTH_KEYID_LEN) == 0)
            return &m->keys[i];
    return NULL;
}

/* Remember the counter of a verified frame. When the table is full, the
 * key that was silent for the longest time loses its entry. */
static void key_update(fart_mac_t *m, const uint8_t *id, uint64_t counter,
                       fart_sample_t t)
{
    struct keystate *k = key_find(m, id);

    if (!k) {
        k = &m->keys[0];
        for (int i = 0; i < KEYS_MAX; i++) {
            if (!m->keys[i].used) {
                k = &m->keys[i];
                break;
            }
            if (m->keys[i].seen < k->seen)
                k = &m->keys[i];
        }
        k->used = true;
        memcpy(k->id, id, FART_AUTH_KEYID_LEN);
    }
    k->counter = counter;
    k->seen = t;
}

/*
 * Check the signature of a management frame. `len` is the MPDU length
 * without the callsign field, `cs_field` is that field or NULL.
 * The signature of a known key is checked first: a replay and a stale
 * counter are then facts about a frame that the key really signed, and
 * nobody can make them with the key id alone.
 */
static void auth_check(fart_mac_t *m, const uint8_t *mpdu, size_t len,
                       const uint8_t *cs_field, fart_sample_t end,
                       struct auth_res *ar)
{
    uint8_t packed[FART_CALLSIGN_FIELD_LEN];
    struct fart_mac_key_info info;
    struct fart_auth_tlv a;
    const uint8_t *v;
    size_t vl;

    memset(ar, 0, sizeof(*ar));
    ar->res = AR_NONE;
    if (fart_mac_tlv_find(mpdu + FART_MGMT_HDR_LEN, len - FART_MGMT_HDR_LEN,
                          FART_TLV_CALLSIGN, &v, &vl) == 0) {
        /* Only the alphabet of the callsign field. A blank or another
         * byte would make a second spelling of a callsign that the key
         * database and the IP adapter do not tell apart in the same way,
         * and it would go into the log and the control socket. */
        if (vl <= FART_MAC_CALLSIGN_MAX) {
            memcpy(ar->callsign, v, vl);
            for (size_t i = 0; i < vl; i++)
                if (v[i] >= 'a' && v[i] <= 'z')
                    ar->callsign[i] = (char)(v[i] - 32);
        }
        if (vl > FART_MAC_CALLSIGN_MAX || strlen(ar->callsign) != vl ||
            fart_callsign_pack(ar->callsign, packed) != 0) {
            memset(ar->callsign, 0, sizeof(ar->callsign));
            ar->bad_callsign = true;
            ar->res = AR_BAD;
            return;
        }
    } else if (cs_field) {
        fart_callsign_unpack(cs_field, ar->callsign);
    }
    if (m->cfg.auth_mode == FART_MAC_AUTH_OFF)
        return;
    int rc = fart_auth_tlv_parse(mpdu, len, &a);
    if (rc == 1)
        return; /* not signed */
    if (rc < 0 || a.alg != FART_AUTH_ALG_ED25519) {
        m->st.auth_malformed++;
        ar->res = AR_BAD;
        return;
    }
    memcpy(ar->key_id, a.key_id, sizeof(ar->key_id));
    ar->has_id = true;
    ar->sig_off = a.sig_off;

    bool stale = false;
    if (m->cfg.auth_max_skew_ms && m->cfg.auth_time0_ms) {
        uint64_t t = wall_ms(m);
        uint64_t d = a.counter > t ? a.counter - t : t - a.counter;

        stale = d > m->cfg.auth_max_skew_ms;
    }
    size_t total = len + (cs_field ? FART_CALLSIGN_FIELD_LEN : 0);
    size_t n = fart_auth_signed_bytes(m->authbuf, mpdu, total, a.sig_off);
    memset(&info, 0, sizeof(info));
    switch (m->ops.verify(m->user, a.key_id, m->authbuf, n, mpdu + a.sig_off,
                          &info)) {
    case FART_VERIFY_OK: {
        const struct keystate *ks = key_find(m, a.key_id);

        info.callsign[sizeof(info.callsign) - 1] = '\0';
        if (strcmp(info.callsign, ar->callsign) != 0) {
            /* a good signature, but of another station's callsign */
            m->st.auth_bad_sig++;
            ar->res = AR_BAD;
            memcpy(ar->key_callsign, info.callsign, sizeof(ar->key_callsign));
            return;
        }
        if (ks && a.counter <= ks->counter) {
            m->st.auth_replay++;
            ar->res = AR_REPLAY;
            return;
        }
        if (stale) {
            m->st.auth_stale++;
            ar->res = AR_STALE;
            return;
        }
        ar->kflags = info.flags;
        key_update(m, a.key_id, a.counter, end);
        m->st.auth_ok++;
        ar->res = AR_OK;
        return;
    }
    case FART_VERIFY_UNKNOWN_KEY:
        if (stale) {
            m->st.auth_stale++;
            ar->res = AR_STALE;
            return;
        }
        m->st.auth_unknown_key++;
        ar->res = AR_UNKNOWN;
        return;
    case FART_VERIFY_DENIED:
        m->st.auth_denied++;
        ar->res = AR_DENIED;
        return;
    default:
        m->st.auth_bad_sig++;
        ar->res = AR_BAD;
        return;
    }
}

/* True if a verified key is known for this callsign: the station must
 * sign with it. */
static bool callsign_has_key(fart_mac_t *m, const char *callsign)
{
    return callsign[0] && m->ops.callsign_has_key &&
           m->ops.callsign_has_key(m->user, callsign);
}

static bool callsign_must_sign(fart_mac_t *m, const struct auth_res *ar)
{
    return callsign_has_key(m, ar->callsign);
}

/* The pin of the node address `a`: the key id of the verified station
 * that holds the address, with its callsign in *cs. NULL = no pin. */
static const uint8_t *pin_find(fart_mac_t *m, fart_addr_t a, const char **cs)
{
    const struct client *c = &m->cl;
    const struct neigh *e = neigh_get(m, a);
    const struct slot *sl;

    if (m->cfg.auth_mode == FART_MAC_AUTH_OFF)
        return NULL;
    if (e && e->n.auth == FART_AUTH_VERIFIED) {
        *cs = e->n.callsign;
        return e->n.key_id;
    }
    if (m->cfg.role == FART_MAC_ROLE_HOTSPOT &&
        (sl = slot_find_addr(m, a)) != NULL &&
        sl->auth == FART_AUTH_VERIFIED) {
        *cs = sl->callsign;
        return sl->ident;
    }
    if (m->cfg.role == FART_MAC_ROLE_CLIENT &&
        c->a.state != FART_ASSOC_SCAN && c->a.hotspot == a &&
        c->a.hotspot_auth == FART_AUTH_VERIFIED) {
        *cs = c->a.hotspot_callsign;
        return c->hs_key;
    }
    return NULL;
}

/* A frame broke a pin: count it and tell the operator. `claimed` is
 * the callsign of the frame, `pinned` the verified one it ran into. */
static void pin_alert(fart_mac_t *m, uint8_t why,
                      const struct fart_frame_hdr *h, const char *claimed,
                      const char *pinned, const struct auth_res *ar)
{
    struct fart_mac_pin_alert *a = &m->pin_alert;

    if (why == FART_PIN_CALLSIGN)
        m->st.auth_pin_callsign++;
    else if (why == FART_PIN_KEY)
        m->st.auth_pin_key++;
    else
        m->st.auth_pin_addr++;
    memset(a, 0, sizeof(*a));
    a->why = why;
    a->type = h->type;
    a->addr = h->src;
    snprintf(a->callsign, sizeof(a->callsign), "%s", claimed);
    snprintf(a->pinned, sizeof(a->pinned), "%s", pinned);
    if (ar && ar->has_id) {
        a->has_key_id = true;
        memcpy(a->key_id, ar->key_id, sizeof(a->key_id));
    }
    a->at = m->now;
    m->pin_alert_ok = true;
    event(m, FART_MAC_EV_AUTH_PIN, h->src);
}

/* Rule 3: does the control frame come from a pinned address without the
 * signature of the key of the pin? *cs is then the callsign of the pin. */
static bool pin_addr_broken(fart_mac_t *m, fart_addr_t src,
                            const struct auth_res *ar, const char **cs)
{
    const uint8_t *pin = pin_find(m, src, cs);

    return pin && !(ar->has_id && key_eq(pin, ar->key_id) &&
                    ar->res != AR_BAD && ar->res != AR_UNKNOWN);
}

/* Rules 1 to 3 of the trust model for a control frame after its
 * signature check. True = the frame broke a pin and was reported. The
 * policy (auth_pass(), hs_rx_join()) then drops it. A frame of the key
 * of the pin that is a replay, has a stale counter or a denied key is
 * no forgery, and the policy drops it without a report. */
static bool pin_check(fart_mac_t *m, const struct fart_frame_hdr *h,
                      const struct auth_res *ar)
{
    const char *cs = "";

    if (m->cfg.auth_mode == FART_MAC_AUTH_OFF)
        return false;
    if (ar->key_callsign[0]) {
        pin_alert(m, FART_PIN_KEY, h, ar->callsign, ar->key_callsign, ar);
        return true;
    }
    if (pin_addr_broken(m, h->src, ar, &cs)) {
        pin_alert(m, FART_PIN_ADDR, h, ar->callsign, cs, ar);
        return true;
    }
    if ((ar->res == AR_NONE || ar->res == AR_UNKNOWN || ar->res == AR_BAD ||
         ar->res == AR_DENIED) && callsign_must_sign(m, ar)) {
        pin_alert(m, FART_PIN_CALLSIGN, h, ar->callsign, ar->callsign, ar);
        return true;
    }
    return false;
}

/* The callsign field of a frame that has no signature check (DATA, ACK
 * and so on) from the neighbour `e`, rule 3. False = drop the frame. */
static bool callsign_field_rx(fart_mac_t *m, const struct fart_frame_hdr *h,
                              struct neigh *e, const uint8_t *cs_field)
{
    char cs[FART_CALLSIGN_CHARS + 1];

    fart_callsign_unpack(cs_field, cs);
    if (strcmp(cs, e->n.callsign) == 0)
        return true;
    if (m->cfg.auth_mode != FART_MAC_AUTH_OFF) {
        if (e->n.auth == FART_AUTH_VERIFIED) {
            pin_alert(m, FART_PIN_ADDR, h, cs, e->n.callsign, NULL);
            return false;
        }
        if (callsign_has_key(m, cs)) {
            pin_alert(m, FART_PIN_CALLSIGN, h, cs, cs, NULL);
            return false;
        }
    }
    memcpy(e->n.callsign, cs, sizeof(cs));
    return true;
}

/* The policy for HELLO, BEACON, LEAVE, ACCEPT and REJECT. `hotspot` is
 * true for the frames that only a hotspot may send. */
static bool auth_pass(fart_mac_t *m, fart_addr_t src,
                      const struct auth_res *ar, bool hotspot)
{
    bool ok;

    if (m->cfg.auth_mode == FART_MAC_AUTH_OFF)
        return true;
    if (ar->pin)
        ok = false;
    else if (ar->res == AR_OK)
        ok = !hotspot || (ar->kflags & FART_MAC_KEY_F_HOTSPOT);
    else if (ar->res == AR_NONE || ar->res == AR_UNKNOWN)
        /* open operation: a station that is not verified */
        ok = m->cfg.auth_mode == FART_MAC_AUTH_IF_KNOWN &&
             !callsign_must_sign(m, ar);
    else
        ok = false;
    if (!ok) {
        m->st.auth_drop++;
        event(m, FART_MAC_EV_AUTH_FAIL, src);
    }
    return ok;
}

static uint8_t auth_state(const struct auth_res *ar)
{
    return ar->res == AR_OK ? FART_AUTH_VERIFIED :
           ar->res == AR_UNKNOWN ? FART_AUTH_UNKNOWN_KEY : FART_AUTH_UNSIGNED;
}

/* ------------------------------------------------------------ partners */

/* The role that a HELLO or BEACON announces. */
static uint8_t announced_role(uint8_t type, uint32_t caps)
{
    if (type == FART_FT_BEACON || (caps & FART_CAP_AP))
        return FART_MAC_ROLE_HOTSPOT;
    return (caps & FART_CAP_CLIENT) ? FART_MAC_ROLE_CLIENT : FART_MAC_ROLE_PEER;
}

/* Is the station `a` (neighbour entry `e`, NULL if not heard) a partner,
 * see "Roles" in mac_frame.h? A peer sends to a station it has not heard
 * (static peers, networks without HELLO, `tx`), and it takes from such a
 * station unless the policy is require. The check is on the source
 * address, because DATA frames are not signed. */
static bool partner_of(fart_mac_t *m, fart_addr_t a, const struct neigh *e,
                       bool tx)
{
    bool req = m->cfg.auth_mode == FART_MAC_AUTH_REQUIRE;

    switch (m->cfg.role) {
    case FART_MAC_ROLE_HOTSPOT:
        return slot_find_addr(m, a) != NULL;
    case FART_MAC_ROLE_CLIENT:
        if (m->cl.a.state != FART_ASSOC_ASSOCIATED)
            return false;
        if (a == m->cl.a.hotspot)
            return true;
        return e && e->n.role == FART_MAC_ROLE_CLIENT &&
               (!req || e->n.auth == FART_AUTH_VERIFIED);
    default:
        if (!e)
            return tx || !req;
        return e->n.role == FART_MAC_ROLE_PEER &&
               (!req || e->n.auth == FART_AUTH_VERIFIED);
    }
}

static bool partner_rx(fart_mac_t *m, fart_addr_t src)
{
    return partner_of(m, src, neigh_get(m, src), false);
}

/* Tell the IP adapter of a neighbour that became a partner, with the
 * TLVs it reads (callsign, capabilities, IPv4) rebuilt from the table. */
static void partner_tell(fart_mac_t *m, const struct neigh *e)
{
    const struct fart_mac_neighbour *n = &e->n;
    uint8_t tlv[2 + FART_MAC_CALLSIGN_MAX + 8 + 7], v[6];
    size_t len = 0, cl = strlen(n->callsign);

    if (!m->ops.neighbour)
        return;
    if (cl)
        fart_tlv_put(tlv, sizeof(tlv), &len, FART_TLV_CALLSIGN,
                     (const uint8_t *)n->callsign, cl);
    fart_put32(v, n->caps);
    fart_put16(v + 4, n->max_mpdu);
    fart_tlv_put(tlv, sizeof(tlv), &len, FART_TLV_CAPS, v, 6);
    if (n->has_ipv4) {
        memcpy(v, n->ipv4, 4);
        v[4] = n->ipv4_prefix;
        fart_tlv_put(tlv, sizeof(tlv), &len, FART_TLV_IPV4, v, 5);
    }
    m->ops.neighbour(m->user, n->addr, tlv, len);
}

/* The partners change with an association, a lease, a role or a key:
 * a neighbour that stops being one is gone for the IP adapter (the call
 * of a LEAVE), a new one is told. */
static void partners_eval(fart_mac_t *m)
{
    for (int i = 0; i < NEIGH_MAX; i++) {
        struct neigh *e = &m->neigh[i];

        if (!e->used)
            continue;
        bool p = partner_of(m, e->n.addr, e, false);
        if (p == e->n.partner)
            continue;
        e->n.partner = p;
        if (p)
            partner_tell(m, e);
        else if (m->ops.neighbour)
            m->ops.neighbour(m->user, e->n.addr, NULL, 0);
    }
}

/* ------------------------------------------- strangers, key on request */

static struct stranger *stranger_by_key(fart_mac_t *m, const uint8_t *id)
{
    for (unsigned i = 0; i < FART_MAC_STRANGERS_MAX; i++) {
        struct stranger *x = &m->strangers[i];

        if (x->used && x->s.has_key_id &&
            memcmp(x->s.key_id, id, FART_AUTH_KEYID_LEN) == 0)
            return x;
    }
    return NULL;
}

/*
 * A signed frame of a key that is not in the database: is its
 * signature good with the public key that the station showed (PUBKEY
 * TLV of this frame, or of an earlier one)? A frame that fails becomes
 * a frame with a bad signature. A good PUBKEY of this frame is left in
 * m->rx_pub. `len` is the MPDU length without the callsign field.
 */
static void stranger_verify(fart_mac_t *m, const uint8_t *mpdu, size_t len,
                            const uint8_t *cs_field, struct auth_res *ar)
{
    const uint8_t *pub = NULL, *v;
    size_t vl;
    bool fresh = false;

    m->rx_pub = NULL;
    m->rx_pub_ok = false;
    if (ar->res != AR_UNKNOWN || !m->ops.verify_pub)
        return;
    const struct stranger *x = stranger_by_key(m, ar->key_id);
    if (x && x->s.has_pub) {
        pub = x->s.pub;
    } else if (m->ops.heard_key &&
               m->ops.heard_key(m->user, ar->key_id, m->heard_pub)) {
        pub = m->heard_pub;
        fresh = true;
    } else if (fart_mac_tlv_find(mpdu + FART_MGMT_HDR_LEN,
                                 len - FART_MGMT_HDR_LEN, FART_TLV_PUBKEY,
                                 &v, &vl) == 0) {
        if (vl != FART_AUTH_PUBKEY_LEN ||
            memcmp(v, ar->key_id, FART_AUTH_KEYID_LEN) != 0) {
            m->st.auth_bad_sig++;
            ar->res = AR_BAD;
            ar->has_id = false;
            return;
        }
        pub = v;
        fresh = true;
    }
    if (!pub)
        return;
    size_t total = len + (cs_field ? FART_CALLSIGN_FIELD_LEN : 0);
    size_t n = fart_auth_signed_bytes(m->authbuf, mpdu, total, ar->sig_off);
    if (m->ops.verify_pub(m->user, pub, m->authbuf, n,
                          mpdu + ar->sig_off) != 0) {
        m->st.auth_bad_sig++;
        ar->res = AR_BAD;
        ar->has_id = false;
        return;
    }
    m->rx_pub_ok = true;
    if (fresh) {
        m->rx_pub = pub;
        if (pub != m->heard_pub)
            m->st.pubkey_rx++;
    }
}

/* A frame of the key passed the check: it is no stranger any more. */
static void stranger_forget_key(fart_mac_t *m, const uint8_t *id)
{
    struct stranger *x = stranger_by_key(m, id);

    if (x)
        x->used = false;
}

/*
 * Note the sender of a HELLO, BEACON or JOIN in the list of strangers:
 * a frame that did not pass the policy (`passed` false), or a frame of
 * an unknown key that passed as "not verified". The first frame of an
 * unknown key starts the request for its public key.
 */
static void stranger_note(fart_mac_t *m, const struct fart_frame_hdr *h,
                          const struct auth_res *ar, bool passed,
                          bool join, fart_sample_t end)
{
    struct stranger *x = NULL;
    uint8_t why;
    bool news = false;

    switch (ar->res) {
    case AR_NONE:    why = FART_STRANGER_UNSIGNED; break;
    case AR_UNKNOWN: why = FART_STRANGER_UNKNOWN_KEY; break;
    case AR_DENIED:  why = FART_STRANGER_DENIED; break;
    case AR_BAD:     why = FART_STRANGER_BAD_SIG; break;
    case AR_STALE:   why = FART_STRANGER_CLOCK; break;
    case AR_OK:      why = FART_STRANGER_NOT_HOTSPOT; break;
    default:         return; /* a replay makes no stranger entry */
    }
    if (m->cfg.auth_mode == FART_MAC_AUTH_OFF ||
        (passed && why != FART_STRANGER_UNKNOWN_KEY))
        return;
    /* A key that proved itself is the station. Without that, the node
     * address and the callsign of the frame are all there is. */
    bool keyed = ar->has_id && (why == FART_STRANGER_UNKNOWN_KEY ||
                                why == FART_STRANGER_DENIED ||
                                why == FART_STRANGER_NOT_HOTSPOT);
    if (keyed) {
        x = stranger_by_key(m, ar->key_id);
    } else {
        for (unsigned i = 0; i < FART_MAC_STRANGERS_MAX && !x; i++) {
            struct stranger *y = &m->strangers[i];

            if (y->used && !y->s.has_key_id && y->s.addr == h->src &&
                y->s.why == why && !strcmp(y->s.callsign, ar->callsign))
                x = y;
        }
    }
    if (!x) {
        x = &m->strangers[0];
        for (unsigned i = 0; i < FART_MAC_STRANGERS_MAX; i++) {
            struct stranger *y = &m->strangers[i];

            if (!y->used) {
                x = y;
                break;
            }
            if (y->s.last_heard < x->s.last_heard)
                x = y;
        }
        memset(x, 0, sizeof(*x));
        x->used = true;
        x->s.first_heard = end;
        x->s.has_key_id = keyed;
        if (keyed)
            memcpy(x->s.key_id, ar->key_id, FART_AUTH_KEYID_LEN);
        news = true;
    }
    struct fart_mac_stranger *s = &x->s;

    if (s->why != why || s->addr != h->src)
        news = true;
    s->addr = h->src;
    s->why = why;
    s->passes = passed;
    /* The callsign of a stranger with a public key comes only from
     * frames that this key signed (stranger_verify()). */
    memcpy(s->callsign, ar->callsign, sizeof(s->callsign));
    s->key_changed = (why == FART_STRANGER_UNKNOWN_KEY ||
                      why == FART_STRANGER_UNSIGNED) &&
                     callsign_must_sign(m, ar);
    if (join)
        s->joined = true;
    else
        s->is_hotspot = h->type == FART_FT_BEACON;
    s->last_heard = end;
    s->rssi_db = m->rx_rssi_db;
    s->snr_db = m->rx_snr_db;
    s->frames++;
    if (why == FART_STRANGER_UNKNOWN_KEY) {
        if (m->rx_pub && !s->has_pub) {
            memcpy(s->pub, m->rx_pub, FART_AUTH_PUBKEY_LEN);
            s->has_pub = true;
            x->req_left = 0;
            news = true;
        }
        /* Ask for the key: three times in a row, then once a minute. */
        if (!s->has_pub && m->enroll && x->req_left == 0 &&
            (s->frames == 1 ||
             end > x->req_at + ms2s(m, STRANGER_ASK_AGAIN_MS))) {
            x->req_left = s->frames == 1 ? STRANGER_ASKS : 1;
            hello_soon(m, end);
        }
    }
    if (news)
        event(m, FART_MAC_EV_STRANGER, h->src);
}

/* A HELLO or BEACON, whatever the policy said: does it ask for our
 * public key? The answer is one PUBKEY in our next frame. */
static void key_request_rx(fart_mac_t *m, const struct fart_frame_hdr *h,
                           const uint8_t *tlv, size_t tlv_len,
                           fart_sample_t end, const struct auth_res *ar)
{
    const uint8_t *v;
    size_t vl;
    bool hit = false;

    if (!m->sign || !m->have_pub ||
        fart_mac_tlv_find(tlv, tlv_len, FART_TLV_KEY_REQUEST, &v, &vl) != 0)
        return;
    for (size_t i = 0; i + FART_AUTH_KEYID_LEN <= vl;
         i += FART_AUTH_KEYID_LEN)
        hit |= memcmp(v + i, m->cfg.auth_key_id, FART_AUTH_KEYID_LEN) == 0;
    if (!hit)
        return;
    m->st.key_req_rx++;
    /* a frame that broke a pin leaves no mark in the entry of the
     * verified station */
    struct neigh *e = ar->pin ? NULL : neigh_get(m, h->src);
    if (e) {
        e->n.asked_key = true;
        e->n.asked_key_at = end;
    }
    for (unsigned i = 0; i < FART_MAC_STRANGERS_MAX; i++) {
        struct stranger *x = &m->strangers[i];

        if (x->used && x->s.addr == h->src) {
            x->s.asked_key = true;
            x->s.asked_key_at = end;
        }
    }
    if (m->key_shown && end < m->key_shown_at + ms2s(m, KEY_SHOW_GAP_MS))
        return; /* it has just left: the station asks again if it missed it */
    m->key_show = true;
    hello_soon(m, end);
}

int fart_mac_rx_auth(const fart_mac_t *m)
{
    return m->rx_auth;
}

size_t fart_mac_get_strangers(const fart_mac_t *m,
                              struct fart_mac_stranger *out, size_t cap)
{
    size_t n = 0;

    for (unsigned i = 0; i < FART_MAC_STRANGERS_MAX; i++) {
        if (!m->strangers[i].used)
            continue;
        if (out && n < cap)
            out[n] = m->strangers[i].s;
        n++;
    }
    return n;
}

const char *fart_mac_stranger_why_name(int why)
{
    switch (why) {
    case FART_STRANGER_UNSIGNED:    return "unsigned";
    case FART_STRANGER_UNKNOWN_KEY: return "unknown-key";
    case FART_STRANGER_DENIED:      return "denied";
    case FART_STRANGER_BAD_SIG:     return "bad-signature";
    case FART_STRANGER_CLOCK:       return "clock";
    case FART_STRANGER_NOT_HOTSPOT: return "not-hotspot";
    default:                        return "?";
    }
}

void fart_mac_auth_keys_changed(fart_mac_t *m)
{
    m->n_poke = 0;
    for (unsigned i = 0; i < FART_MAC_STRANGERS_MAX; i++) {
        const struct stranger *x = &m->strangers[i];

        if (x->used && x->s.has_key_id && m->sign &&
            m->n_poke < sizeof(m->poke) / sizeof(m->poke[0]))
            memcpy(m->poke[m->n_poke++], x->s.key_id, FART_AUTH_KEYID_LEN);
    }
    memset(m->strangers, 0, sizeof(m->strangers));
    if (m->n_poke && m->timing_ok)
        hello_soon(m, m->now);
}

void fart_mac_auth_drop_key(fart_mac_t *m,
                            const uint8_t key_id[FART_AUTH_KEYID_LEN])
{
    for (int i = 0; i < NEIGH_MAX; i++) {
        struct neigh *e = &m->neigh[i];

        if (e->used && e->n.auth == FART_AUTH_VERIFIED &&
            memcmp(e->n.key_id, key_id, FART_AUTH_KEYID_LEN) == 0)
            neighbour_lost(m, e); /* gone now, not after its timeout */
    }
    for (unsigned k = 0; k < m->nslots; k++) {
        struct slot *sl = &m->slot[k];

        if (sl->used && sl->active && sl->auth == FART_AUTH_VERIFIED &&
            memcmp(sl->ident, key_id, FART_AUTH_KEYID_LEN) == 0)
            sl->lease_until = m->now; /* the housekeeping ends it */
    }
    if (m->cfg.role == FART_MAC_ROLE_CLIENT &&
        m->cl.a.state != FART_ASSOC_SCAN &&
        m->cl.a.hotspot_auth == FART_AUTH_VERIFIED &&
        key_eq(m->cl.hs_key, key_id))
        cl_disassoc(m); /* the hotspot of this key is not ours any more */
}

bool fart_mac_pinned(const fart_mac_t *m, fart_addr_t addr)
{
    const char *cs;

    return pin_find((fart_mac_t *)m, addr, &cs) != NULL;
}

bool fart_mac_same_pin(const fart_mac_t *m, fart_addr_t a, fart_addr_t b)
{
    const uint8_t *ka, *kb;
    const char *cs;

    ka = pin_find((fart_mac_t *)m, a, &cs);
    kb = pin_find((fart_mac_t *)m, b, &cs);
    return ka && kb && memcmp(ka, kb, FART_AUTH_KEYID_LEN) == 0;
}

bool fart_mac_get_pin_alert(const fart_mac_t *m,
                            struct fart_mac_pin_alert *out)
{
    if (m->pin_alert_ok && out)
        *out = m->pin_alert;
    return m->pin_alert_ok;
}

const char *fart_mac_pin_why_name(int why)
{
    switch (why) {
    case FART_PIN_CALLSIGN: return "callsign";
    case FART_PIN_KEY:      return "key";
    case FART_PIN_ADDR:     return "address";
    default:                return "?";
    }
}

size_t fart_mac_auth_counters(const fart_mac_t *m, uint64_t *own,
                              struct fart_mac_auth_ctr *out, size_t cap)
{
    size_t n = 0;

    if (own)
        *own = m->auth_counter;
    for (int i = 0; i < KEYS_MAX; i++) {
        if (!m->keys[i].used)
            continue;
        if (out && n < cap) {
            memcpy(out[n].key_id, m->keys[i].id, FART_AUTH_KEYID_LEN);
            out[n].counter = m->keys[i].counter;
        }
        n++;
    }
    return n < cap ? n : cap;
}

void fart_mac_auth_restore(fart_mac_t *m, uint64_t own,
                           const struct fart_mac_auth_ctr *in, size_t n)
{
    if (own > m->auth_counter)
        m->auth_counter = own;
    for (size_t i = 0; i < n; i++) {
        const struct keystate *k = key_find(m, in[i].key_id);

        if (!k || in[i].counter > k->counter)
            key_update(m, in[i].key_id, in[i].counter, m->now);
    }
}

void fart_mac_set_wall_clock(fart_mac_t *m, uint64_t unix_ms)
{
    uint64_t run = fart_samples_to_us(m->now, m->cfg.sample_rate) / 1000u;

    if (unix_ms > run)
        m->cfg.auth_time0_ms = unix_ms - run;
}

/* ------------------------------------------------------ hotspot: JOIN */

static void hs_queue(fart_mac_t *m, const struct resp *r)
{
    if (m->respq_len >= RESPQ_MAX) {
        m->st.join_rate_limited++;
        return;
    }
    m->respq[(m->respq_head + m->respq_len) % RESPQ_MAX] = *r;
    m->respq_len++;
}

static void hs_reject(fart_mac_t *m, fart_addr_t dst, const uint8_t *nonce,
                      uint8_t reason)
{
    struct resp r;

    event(m, FART_MAC_EV_JOIN_REJECTED, dst);
    if (m->rej_tokens < 1000u) {
        m->st.join_rate_limited++;
        return;
    }
    m->rej_tokens -= 1000u;
    memset(&r, 0, sizeof(r));
    r.type = FART_FT_REJECT;
    r.dst = dst;
    r.reason = reason;
    if (nonce)
        memcpy(r.nonce, nonce, sizeof(r.nonce));
    hs_queue(m, &r);
}

static void hs_rx_join(fart_mac_t *m, const struct fart_frame_hdr *h,
                       const uint8_t *mpdu, size_t len, fart_sample_t end,
                       const struct auth_res *ar)
{
    const uint8_t *tlv = mpdu + FART_MGMT_HDR_LEN;
    size_t tlv_len = len - FART_MGMT_HDR_LEN;
    const uint8_t *chal, *nonce, *v, *hint = NULL;
    uint8_t ident[FART_AUTH_KEYID_LEN];
    size_t cl, nl, vl;
    uint16_t req = FART_REQ_IPV4;
    uint8_t auth = auth_state(ar);
    uint8_t reason = FART_REJECT_NONE;

    if (ar->res == AR_REPLAY)
        return; /* an old JOIN again: no answer, no state */
    /* A JOIN from a pinned address that its station did not sign gets
     * no answer at all. A REJECT would be signed by this hotspot and
     * carry the nonce of the JOIN, and with the address and the nonce
     * of a verified client it would end the association of that
     * client. */
    const char *pinned;

    if (pin_addr_broken(m, h->src, ar, &pinned)) {
        m->st.auth_drop++;
        return;
    }
    if (fart_mac_tlv_find(tlv, tlv_len, FART_TLV_NONCE, &nonce, &nl) != 0 ||
        nl != FART_AUTH_NONCE_LEN)
        nonce = NULL;
    if (!nonce || !ar->callsign[0] ||
        fart_mac_tlv_find(tlv, tlv_len, FART_TLV_CHALLENGE, &chal, &cl) != 0 ||
        cl != FART_AUTH_NONCE_LEN) {
        hs_reject(m, h->src, nonce, FART_REJECT_BAD_REQUEST);
        return;
    }
    if (memcmp(chal, m->chal, cl) != 0 &&
        !(m->chal_prev_ok && memcmp(chal, m->chal_prev, cl) == 0)) {
        hs_reject(m, h->src, nonce, FART_REJECT_STALE_CHALLENGE);
        return;
    }

    /* Who is it? */
    switch (ar->res) {
    case AR_OK:
        break;
    case AR_BAD:
        reason = FART_REJECT_BAD_SIGNATURE;
        break;
    case AR_DENIED:
        reason = FART_REJECT_POLICY;
        break;
    case AR_STALE:
        reason = FART_REJECT_CLOCK;
        break;
    case AR_UNKNOWN:
        if (m->cfg.auth_mode == FART_MAC_AUTH_REQUIRE ||
            callsign_must_sign(m, ar))
            reason = FART_REJECT_UNKNOWN_KEY;
        break;
    default: /* AR_NONE */
        if (m->cfg.auth_mode == FART_MAC_AUTH_REQUIRE ||
            (m->cfg.auth_mode == FART_MAC_AUTH_IF_KNOWN &&
             callsign_must_sign(m, ar)))
            reason = FART_REJECT_NOT_SIGNED;
        break;
    }
    if (reason != FART_REJECT_NONE) {
        m->st.auth_drop++;
        stranger_note(m, h, ar, false, true, end);
        hs_reject(m, h->src, nonce, reason);
        return;
    }
    if (ar->res == AR_UNKNOWN)
        stranger_note(m, h, ar, true, true, end); /* a guest with a key */

    if (auth == FART_AUTH_VERIFIED) {
        memcpy(ident, ar->key_id, sizeof(ident));
        stranger_forget_key(m, ar->key_id);
    } else {
        /* a guest of an open hotspot is known by its callsign */
        uint64_t x = 0;
        for (size_t i = 0; ar->callsign[i]; i++)
            x = splitmix64(x ^ (uint8_t)ar->callsign[i]);
        fart_put64(ident, x);
    }
    if (fart_mac_tlv_find(tlv, tlv_len, FART_TLV_REQUEST, &v, &vl) == 0 &&
        vl >= 2)
        req = fart_get16(v);
    if (fart_mac_tlv_find(tlv, tlv_len, FART_TLV_IPV4, &v, &vl) == 0 &&
        vl >= 4)
        hint = v;

    int k = slot_get(m, ident, auth == FART_AUTH_VERIFIED, hint);
    if (k < 0) {
        hs_reject(m, h->src, nonce, FART_REJECT_POOL_EXHAUSTED);
        return;
    }
    struct slot *sl = &m->slot[k];
    bool fresh = !sl->active || sl->addr != h->src;
    uint32_t uid = fart_get32(mpdu + 10);

    /* One station per node address. Another client with a running lease
     * holds this address: if it is another station (another identity
     * and another UID), the new one must take another address. The same
     * identity or the same UID is the old client again. */
    struct slot *other = slot_find_addr(m, h->src);
    if (other && other != sl) {
        /* A guest on the address of a verified station gives way, as an
         * unverified neighbour entry does: else a guest that takes the
         * address first would keep the verified station out. */
        bool gives_way = auth == FART_AUTH_VERIFIED &&
                         other->auth != FART_AUTH_VERIFIED;

        if (gives_way) {
            event(m, FART_MAC_EV_CLIENT_LEFT, other->addr);
        } else if (other->active && other->uid != uid) {
            m->st.addr_conflict++;
            hs_reject(m, h->src, nonce, FART_REJECT_ADDR_IN_USE);
            return;
        }
        other->active = false;
    }
    sl->uid = uid;
    sl->used = true;
    sl->active = true;
    sl->auth = auth;
    memcpy(sl->ident, ident, sizeof(ident));
    memcpy(sl->callsign, ar->callsign, sizeof(sl->callsign));
    sl->addr = h->src;
    sl->granted = req & hs_offer(m);
    sl->last = end;
    sl->lease_until = end + (fart_sample_t)m->cfg.lease_time_s *
                            m->cfg.sample_rate;
    wake_joined(m, (unsigned)k, end);
    partners_eval(m);

    struct resp r;
    memset(&r, 0, sizeof(r));
    r.type = FART_FT_ACCEPT;
    r.dst = h->src;
    r.slot = (uint8_t)k;
    memcpy(r.nonce, nonce, sizeof(r.nonce));
    hs_queue(m, &r);
    if (fresh)
        event(m, FART_MAC_EV_CLIENT_JOINED, h->src);
}

/* A LEAVE of a client ends its lease. The slot keeps its addresses. */
static void hs_client_leave(fart_mac_t *m, fart_addr_t src,
                            const struct auth_res *ar)
{
    struct slot *sl = slot_find_addr(m, src);

    if (!sl)
        return; /* also a later copy of the LEAVE: the slot is inactive */
    /* A verified client can only be sent away by its own key. */
    if (sl->auth == FART_AUTH_VERIFIED &&
        (ar->res != AR_OK ||
         memcmp(ar->key_id, sl->ident, sizeof(sl->ident)) != 0))
        return;
    sl->active = false;
    partners_eval(m);
    event(m, FART_MAC_EV_CLIENT_LEFT, src);
}

/* ------------------------------------ client: choice of the network */
/*
 * Every station keeps the networks it heard: the hotspots whose BEACON
 * passed the policy, while their neighbour entry lives. A client in
 * SCAN does not join the first BEACON. When the table has a candidate
 * (the name of [want] or any network, a fresh challenge, no REJECT in
 * the last NET_REJECT_HOLD_S), it collects BEACONs for NET_COLLECT_MS,
 * because the answers of all hotspots in range to its probe come within
 * HELLO_REPLY_MAX_MS. Then it joins the best candidate: a verified key
 * with the hotspot mark first, then a network that offers everything of
 * join_request, then the higher SNR, then the lower address.
 *
 * An associated client stays with its hotspot (no roaming), and a
 * REJECTED client goes back to SCAN when another candidate is there.
 * fart_mac_set_network() ends an association with a hotspot of another
 * network, here only. The client sends its LEAVE frames first
 * (fart_mac_leave()), so the old hotspot ends the lease at once; the
 * JOIN to the new network waits until they have left. With the
 * transmitter off no frame goes out and the lease runs out.
 */

static struct net *net_find(fart_mac_t *m, fart_addr_t a)
{
    for (unsigned i = 0; i < FART_MAC_NETS_MAX; i++)
        if (m->nets[i].used && m->nets[i].n.addr == a)
            return &m->nets[i];
    return NULL;
}

static void net_forget(fart_mac_t *m, fart_addr_t a)
{
    struct net *x = net_find(m, a);

    if (x)
        x->used = false;
}

/* A BEACON that passed the policy. The oldest entry makes room. */
static void net_note(fart_mac_t *m, const struct fart_frame_hdr *h,
                     const uint8_t *tlv, size_t tlv_len, fart_sample_t end,
                     const struct auth_res *ar, float rssi_db, float snr_db)
{
    const uint8_t *v;
    size_t vl;
    struct net *x = net_find(m, h->src);

    if (fart_mac_tlv_find(tlv, tlv_len, FART_TLV_AP_INFO, &v, &vl) != 0 ||
        vl < FART_AP_INFO_FIXED_LEN)
        return;
    if (!x) {
        x = &m->nets[0];
        for (unsigned i = 0; i < FART_MAC_NETS_MAX; i++) {
            struct net *y = &m->nets[i];
            if (!y->used) {
                x = y;
                break;
            }
            if (y->n.last_heard < x->n.last_heard)
                x = y;
        }
        memset(x, 0, sizeof(*x));
        x->used = true;
        x->n.addr = h->src;
    }
    struct fart_mac_network *n = &x->n;
    size_t nl = vl - FART_AP_INFO_FIXED_LEN;

    if (nl > FART_NET_NAME_MAX)
        nl = FART_NET_NAME_MAX;
    memcpy(n->net_name, v + FART_AP_INFO_FIXED_LEN, nl);
    n->net_name[nl] = '\0';
    memcpy(n->callsign, ar->callsign, sizeof(n->callsign));
    n->closed = v[0] & FART_AP_F_CLOSED;
    n->uplink = v[0] & FART_AP_F_UPLINK;
    n->offer = fart_get16(v + 1);
    n->epoch = fart_get32(v + 5);
    n->auth = auth_state(ar);
    memcpy(n->key_id, ar->key_id, sizeof(n->key_id));
    n->key_hotspot = ar->res == AR_OK && (ar->kflags & FART_MAC_KEY_F_HOTSPOT);
    n->rssi_db = rssi_db;
    n->snr_db = snr_db;
    n->last_heard = end;
    memcpy(x->chal, v + 9, sizeof(x->chal));
    x->chal_until = end + (fart_sample_t)fart_get16(v + 3) *
                          m->cfg.sample_rate;
}

static bool net_wanted(const fart_mac_t *m, const char *name)
{
    return m->cl.want_any || strcmp(name, m->cl.want) == 0;
}

/* Is a better than b for a client that asks for `req`? */
static bool net_better(const struct net *a, const struct net *b, uint16_t req)
{
    bool fa = (a->n.offer & req) == req, fb = (b->n.offer & req) == req;

    if (a->n.key_hotspot != b->n.key_hotspot)
        return a->n.key_hotspot;
    if (fa != fb)
        return fa;
    if (a->n.snr_db != b->n.snr_db)
        return a->n.snr_db > b->n.snr_db;
    return a->n.addr < b->n.addr;
}

/* The best candidate other than the hotspot `skip`, or NULL. */
static const struct net *net_best(fart_mac_t *m, fart_addr_t skip)
{
    const struct net *best = NULL;

    for (unsigned i = 0; i < FART_MAC_NETS_MAX; i++) {
        const struct net *x = &m->nets[i];

        if (!x->used || x->n.addr == skip || !net_wanted(m, x->n.net_name) ||
            m->now >= x->chal_until || m->now < x->reject_until)
            continue;
        if (!best || net_better(x, best, m->cfg.join_request))
            best = x;
    }
    return best;
}

/* Join the network of x: JOIN after a random wait. */
static void cl_join_net(fart_mac_t *m, const struct net *x)
{
    struct client *c = &m->cl;

    c->a.state = FART_ASSOC_JOINING;
    c->a.hotspot = x->n.addr;
    c->a.join_attempts = 0;
    c->a.closed = x->n.closed;
    c->a.uplink = x->n.uplink;
    c->a.offer = x->n.offer;
    c->a.hotspot_auth = x->n.auth;
    memcpy(c->hs_key, x->n.key_id, sizeof(c->hs_key));
    memcpy(c->a.hotspot_callsign, x->n.callsign, sizeof(x->n.callsign));
    memcpy(c->a.net_name, x->n.net_name, sizeof(x->n.net_name));
    c->attempts = 0;
    c->join_due = false;
    c->waiting = false;
    c->join_at = m->now + rng_range(m, ms2s(m, JOIN_JITTER_MS));
    c->epoch = x->n.epoch;
    memcpy(c->chal, x->chal, sizeof(c->chal));
    c->chal_ok = true;
    c->chal_until = x->chal_until;
    m->w.hs_heard = x->n.last_heard;
}

size_t fart_mac_get_networks(const fart_mac_t *m, struct fart_mac_network *out,
                             size_t cap)
{
    bool cl = m->cfg.role == FART_MAC_ROLE_CLIENT &&
              m->cl.a.state != FART_ASSOC_SCAN;
    size_t n = 0;

    for (unsigned i = 0; i < FART_MAC_NETS_MAX; i++) {
        const struct net *x = &m->nets[i];

        if (!x->used)
            continue;
        if (out && n < cap) {
            out[n] = x->n;
            out[n].selected = cl && x->n.addr == m->cl.a.hotspot;
        }
        n++;
    }
    return n;
}

int fart_mac_set_network(fart_mac_t *m, const char *name)
{
    struct client *c = &m->cl;

    if (m->cfg.role != FART_MAC_ROLE_CLIENT ||
        (name && (strlen(name) > FART_NET_NAME_MAX ||
                  !fart_mac_text_ok(name, strlen(name)))))
        return -1;
    c->want_any = !name || !name[0];
    snprintf(c->want, sizeof(c->want), "%s", c->want_any ? "" : name);
    if (c->a.state == FART_ASSOC_SCAN)
        c->collecting = false; /* the collection starts again */
    else if (!net_wanted(m, c->a.net_name) && fart_mac_leave(m) != 0)
        cl_disassoc(m);
    return 0;
}

/* ---------------------------------------------- client: BEACON, answers */

/* A BEACON of our hotspot (the choice is in cl_step()). */
static void cl_rx_beacon(fart_mac_t *m, const struct fart_frame_hdr *h,
                         const uint8_t *tlv, size_t tlv_len,
                         fart_sample_t end, const struct auth_res *ar)
{
    struct client *c = &m->cl;
    const uint8_t *v;
    size_t vl;

    if (m->leaving || c->a.state == FART_ASSOC_SCAN ||
        h->src != c->a.hotspot ||
        fart_mac_tlv_find(tlv, tlv_len, FART_TLV_AP_INFO, &v, &vl) != 0 ||
        vl < FART_AP_INFO_FIXED_LEN)
        return; /* we stay with our hotspot */

    uint32_t epoch = fart_get32(v + 5);

    if (epoch != c->epoch) {
        /* The hotspot restarted: it does not know us any more. */
        if (c->a.state == FART_ASSOC_ASSOCIATED)
            cl_disassoc(m);
        c->a.state = FART_ASSOC_JOINING;
        c->a.hotspot = h->src;
        c->a.join_attempts = 0;
        c->attempts = 0;
        c->join_due = false;
        c->waiting = false;
        c->join_at = end + rng_range(m, ms2s(m, JOIN_JITTER_MS));
    }
    c->epoch = epoch;
    c->a.closed = v[0] & FART_AP_F_CLOSED;
    c->a.uplink = v[0] & FART_AP_F_UPLINK;
    c->a.offer = fart_get16(v + 1);
    c->a.hotspot_auth = auth_state(ar);
    memcpy(c->hs_key, ar->key_id, sizeof(c->hs_key));
    memcpy(c->a.hotspot_callsign, ar->callsign, sizeof(ar->callsign));
    size_t nl = vl - FART_AP_INFO_FIXED_LEN;
    if (nl > FART_NET_NAME_MAX)
        nl = FART_NET_NAME_MAX;
    memcpy(c->a.net_name, v + FART_AP_INFO_FIXED_LEN, nl);
    c->a.net_name[nl] = '\0';
    memcpy(c->chal, v + 9, sizeof(c->chal));
    c->chal_ok = true;
    c->chal_until = end + (fart_sample_t)fart_get16(v + 3) *
                          m->cfg.sample_rate;
}

/* Is this ACCEPT / REJECT the answer to our last JOIN? */
static bool cl_is_answer(fart_mac_t *m, const struct fart_frame_hdr *h,
                         const uint8_t *tlv, size_t tlv_len)
{
    struct client *c = &m->cl;
    const uint8_t *v;
    size_t vl;

    if (c->waiting && h->src == c->a.hotspot &&
        (c->a.state == FART_ASSOC_JOINING ||
         c->a.state == FART_ASSOC_ASSOCIATED) &&
        fart_mac_tlv_find(tlv, tlv_len, FART_TLV_NONCE, &v, &vl) == 0 &&
        vl == sizeof(c->nonce) && memcmp(v, c->nonce, vl) == 0)
        return true;
    m->st.join_ignored++;
    return false;
}

static void cl_rx_accept(fart_mac_t *m, const struct fart_frame_hdr *h,
                         const uint8_t *mpdu, size_t len, fart_sample_t end)
{
    const uint8_t *tlv = mpdu + FART_MGMT_HDR_LEN;
    size_t tlv_len = len - FART_MGMT_HDR_LEN, vl, off = 0;
    struct client *c = &m->cl;
    struct fart_mac_assoc n = c->a;
    const uint8_t *v;

    if (!cl_is_answer(m, h, tlv, tlv_len))
        return;
    if (fart_mac_tlv_find(tlv, tlv_len, FART_TLV_LEASE, &v, &vl) != 0 ||
        vl < 4 || fart_get32(v) == 0) {
        m->st.join_ignored++;
        return;
    }
    n.lease_s = fart_get32(v);
    n.has_ipv4 = n.has_gateway = n.has_ipv6 = n.has_ipn = false;
    n.dtn_eid[0] = '\0';
    n.ipv4_prefix = n.ipv6_len = n.ipv6_net_len = 0;
    n.ipn = 0;
    n.dns4_n = n.dns6_n = 0;
    memset(n.dns4, 0, sizeof(n.dns4));
    memset(n.dns6, 0, sizeof(n.dns6));
    memset(n.ipv4, 0, sizeof(n.ipv4));
    memset(n.gateway, 0, sizeof(n.gateway));
    memset(n.ipv6, 0, sizeof(n.ipv6));
    /* The addresses: only what a hotspot may give (FART_MAC_POOL_*).
     * A field that is too short for its content is not taken either. */
    if (fart_mac_tlv_find(tlv, tlv_len, FART_TLV_IPV4, &v, &vl) == 0) {
        if (vl >= 5 && pool_ipv4_ok(v, v[4])) {
            n.has_ipv4 = true;
            memcpy(n.ipv4, v, 4);
            n.ipv4_prefix = v[4];
        } else {
            m->st.accept_out_of_range++;
        }
    }
    if (n.has_ipv4 &&
        fart_mac_tlv_find(tlv, tlv_len, FART_TLV_GATEWAY, &v, &vl) == 0) {
        if (vl >= 4 && gateway_ok(v, n.ipv4, n.ipv4_prefix)) {
            n.has_gateway = true;
            memcpy(n.gateway, v, 4);
        } else {
            m->st.accept_out_of_range++;
        }
    }
    if (n.has_ipv4 &&
        fart_mac_tlv_find(tlv, tlv_len, FART_TLV_DNS, &v, &vl) == 0) {
        for (size_t i = 0; i + 4 <= vl && n.dns4_n < FART_MAC_DNS4_MAX;
             i += 4)
            if (pool_ipv4_ok(v + i, 32))
                memcpy(n.dns4[n.dns4_n++], v + i, 4);
        if (vl % 4u || vl / 4u != n.dns4_n)
            m->st.accept_out_of_range++;
    }
    if (fart_mac_tlv_find(tlv, tlv_len, FART_TLV_IPV6, &v, &vl) == 0) {
        if (vl >= 18 && pool_ipv6_ok(v, v[16], v[17])) {
            n.has_ipv6 = true;
            memcpy(n.ipv6, v, 16);
            n.ipv6_len = v[16];
            n.ipv6_net_len = v[17];
        } else {
            m->st.accept_out_of_range++;
        }
    }
    if (n.has_ipv6 &&
        fart_mac_tlv_find(tlv, tlv_len, FART_TLV_DNS6, &v, &vl) == 0) {
        for (size_t i = 0; i + 16 <= vl && n.dns6_n < FART_MAC_DNS6_MAX;
             i += 16)
            if (unicast6(v + i))
                memcpy(n.dns6[n.dns6_n++], v + i, 16);
        if (vl % 16u || vl / 16u != n.dns6_n)
            m->st.accept_out_of_range++;
    }
    /* DTN_NODE can be there once per scheme. The TLV area is well
     * formed here: fart_mac_tlv_find() walked over it above. */
    while (off + 2 <= tlv_len && off + 2 + tlv[off + 1] <= tlv_len) {
        v = tlv + off + 2;
        vl = tlv[off + 1];
        if (tlv[off] == FART_TLV_DTN_NODE && vl >= 2) {
            if (v[0] == FART_DTN_SCHEME_IPN && vl >= 9) {
                n.has_ipn = true;
                n.ipn = fart_get64(v + 1);
            } else if (v[0] == FART_DTN_SCHEME_DTN &&
                       vl - 1 <= FART_DTN_EID_MAX) {
                memcpy(n.dtn_eid, v + 1, vl - 1);
                n.dtn_eid[vl - 1] = '\0';
            }
        }
        off += 2 + vl;
    }

    bool changed = c->a.state != FART_ASSOC_ASSOCIATED ||
                   n.has_ipv4 != c->a.has_ipv4 ||
                   memcmp(n.ipv4, c->a.ipv4, 4) != 0 ||
                   n.ipv4_prefix != c->a.ipv4_prefix ||
                   n.has_gateway != c->a.has_gateway ||
                   memcmp(n.gateway, c->a.gateway, 4) != 0 ||
                   n.has_ipv6 != c->a.has_ipv6 ||
                   memcmp(n.ipv6, c->a.ipv6, 16) != 0 ||
                   n.ipv6_len != c->a.ipv6_len || n.has_ipn != c->a.has_ipn ||
                   n.ipn != c->a.ipn || strcmp(n.dtn_eid, c->a.dtn_eid) != 0 ||
                   n.dns4_n != c->a.dns4_n || n.dns6_n != c->a.dns6_n ||
                   memcmp(n.dns4, c->a.dns4, sizeof(n.dns4)) != 0 ||
                   memcmp(n.dns6, c->a.dns6, sizeof(n.dns6)) != 0;

    fart_sample_t lease = (fart_sample_t)n.lease_s * m->cfg.sample_rate;
    n.state = FART_ASSOC_ASSOCIATED;
    n.lease_until = end + lease;
    n.reject_reason = FART_REJECT_NONE;
    c->a = n;
    c->waiting = false;
    c->join_due = false;
    c->renew_ev = false;
    c->attempts = 0;
    c->renew_at = end + lease / 2u;
    if (n.has_ipv4) {
        /* our HELLO now tells the neighbours this address */
        memcpy(m->ipv4, n.ipv4, 4);
        m->ipv4_prefix = n.ipv4_prefix;
        c->ipv4_assigned = true;
        c->hint_ok = true;
        memcpy(c->hint, n.ipv4, 4);
        c->hint_prefix = n.ipv4_prefix;
    } else if (c->ipv4_assigned) {
        c->ipv4_assigned = false;
        m->ipv4_prefix = 0;
    }
    partners_eval(m);
    if (changed) {
        fart_sample_t t = end + ms2s(m, HELLO_REPLY_MIN_MS) +
                          rng_range(m, ms2s(m, HELLO_REPLY_MAX_MS -
                                               HELLO_REPLY_MIN_MS));
        if (m->hello_on && t < m->next_hello)
            m->next_hello = t;
        event(m, FART_MAC_EV_ASSOCIATED, h->src);
    }
}

static void cl_rx_reject(fart_mac_t *m, const struct fart_frame_hdr *h,
                         const uint8_t *mpdu, size_t len)
{
    const uint8_t *tlv = mpdu + FART_MGMT_HDR_LEN;
    size_t tlv_len = len - FART_MGMT_HDR_LEN, vl;
    struct client *c = &m->cl;
    const uint8_t *v;
    uint8_t reason = FART_REJECT_NONE;

    if (!cl_is_answer(m, h, tlv, tlv_len))
        return;
    if (fart_mac_tlv_find(tlv, tlv_len, FART_TLV_REASON, &v, &vl) == 0 &&
        vl >= 1)
        reason = v[0];
    c->waiting = false;
    c->a.reject_reason = reason;
    struct net *x = net_find(m, h->src);
    if (x)
        x->n.reject_reason = reason;
    if (reason == FART_REJECT_STALE_CHALLENGE) {
        /* Our challenge is too old: the next BEACON brings a new one.
         * An association that we have stays as it is. */
        c->chal_ok = false;
        if (c->a.state == FART_ASSOC_JOINING)
            c->join_at = m->now;
        return;
    }
    if (reason == FART_REJECT_ADDR_IN_USE) {
        /* Another client of the hotspot has our node address. With an
         * automatic address: take another one and ask again at once. */
        conflict_note(m, 0, NULL, 0, m->now);
        if (m->auto_addr) {
            move_address(m);
            if (c->a.state == FART_ASSOC_REJECTED)
                c->a.state = FART_ASSOC_JOINING;
            c->join_at = m->now;
            return;
        }
    }
    if (x)
        x->reject_until = m->now + (fart_sample_t)NET_REJECT_HOLD_S *
                                       m->cfg.sample_rate;

    struct fart_mac_assoc keep = c->a;
    uint32_t tries = c->attempts;

    if (reason == FART_REJECT_UNKNOWN_KEY) {
        /* The hotspot does not have our key. Show it, so that its
         * operator can accept us, and ask again at the shortest
         * interval for a while: the operator is at the screen now. */
        m->key_show = true;
        hello_soon(m, m->now);
        tries = tries < UNKNOWN_KEY_TRIES ? 0 : tries - UNKNOWN_KEY_TRIES;
    }
    uint32_t sh = tries < 5 ? tries : 5;
    uint32_t hold = REJECT_HOLD_MIN_MS << sh;
    uint32_t att = c->attempts + 1;

    if (hold > REJECT_HOLD_MAX_MS)
        hold = REJECT_HOLD_MAX_MS;
    if (c->a.state == FART_ASSOC_ASSOCIATED)
        cl_disassoc(m);
    /* stay with this hotspot and ask again later */
    memset(&c->a, 0, sizeof(c->a));
    c->a.state = FART_ASSOC_REJECTED;
    c->a.hotspot = keep.hotspot;
    memcpy(c->a.hotspot_callsign, keep.hotspot_callsign,
           sizeof(keep.hotspot_callsign));
    c->a.hotspot_auth = keep.hotspot_auth;
    memcpy(c->a.net_name, keep.net_name, sizeof(keep.net_name));
    c->a.offer = keep.offer;
    c->a.closed = keep.closed;
    c->a.join_attempts = keep.join_attempts;
    c->a.reject_reason = reason;
    c->attempts = att;
    c->join_due = false;
    c->join_at = m->now + ms2s(m, hold);
    if (reason == FART_REJECT_ADDR_IN_USE)
        conflict_hold(m, (uint64_t)hold + 2u * m->cfg.join_timeout_ms +
                             JOIN_RETRY_MIN_MS);
    event(m, FART_MAC_EV_REJECTED, h->src);
}

/* A HELLO or BEACON with a good signature of a verified key from the
 * address that is pinned to another verified station: two stations
 * with one node address. The entry stays with the station of the pin.
 * Only the watch for the conflict takes the frame, so that both
 * stations learn of it from our next HELLO. */
static void pin_addr_conflict(fart_mac_t *m, const struct fart_frame_hdr *h,
                              const uint8_t *mpdu, size_t len,
                              fart_sample_t end, const struct auth_res *ar)
{
    struct neigh *e = neigh_get(m, h->src);
    uint32_t uid = fart_get32(mpdu + 10);
    uint8_t aflags = 0;
    const uint8_t *v;
    size_t vl;

    if (!e)
        return; /* the pin of a slot or of our hotspot: no entry to watch */
    if (fart_mac_tlv_find(mpdu + FART_HELLO_HDR_LEN, len - FART_HELLO_HDR_LEN,
                          FART_TLV_ADDR, &v, &vl) == 0 && vl >= 1)
        aflags = v[0];
    if (addr_watch(m, e, false, uid, aflags, end, ar)) {
        aggrx_forget(m, h->src);
        rate_forget(m, h->src);
    }
    e->n.uid = uid;
}

static void rx_hello(fart_mac_t *m, const struct fart_frame_hdr *h,
                     const uint8_t *mpdu, size_t len, fart_sample_t end,
                     float rssi_db, float snr_db, const struct auth_res *ar)
{
    uint32_t uid = fart_get32(mpdu + 10);
    const uint8_t *tlv = mpdu + FART_HELLO_HDR_LEN;
    size_t tlv_len = len - FART_HELLO_HDR_LEN;
    const uint8_t *v;
    size_t vl;

    m->st.rx_hello++;
    if (h->type == FART_FT_BEACON)
        m->st.rx_beacon++;
    struct neigh *e = neigh_get(m, h->src);
    bool is_new = e == NULL;
    if (is_new) {
        e = neigh_new(m, h->src, ar->res == AR_OK);
        if (!e)
            return; /* the table is full of verified neighbours */
        e->used = true;
    }
    struct fart_mac_neighbour *n = &e->n;
    uint8_t aflags = 0;
    if (fart_mac_tlv_find(tlv, tlv_len, FART_TLV_ADDR, &v, &vl) == 0 &&
        vl >= 1)
        aflags = v[0];
    if (addr_watch(m, e, is_new, uid, aflags, end, ar)) {
        /* the station started again, or it is another station with
         * this address */
        aggrx_forget(m, h->src);
        rate_forget(m, h->src);
    }
    n->uid = uid;
    n->last_heard = end;
    if (m->rx_prof)
        n->phy_id = m->rx_prof;
    n->rssi_db = rssi_db;
    n->snr_db = snr_db;
    n->auth = auth_state(ar);
    memcpy(n->key_id, ar->key_id, sizeof(n->key_id));
    if (ar->callsign[0])
        memcpy(n->callsign, ar->callsign, sizeof(n->callsign));
    n->has_ipv4 = false;
    if (fart_mac_tlv_find(tlv, tlv_len, FART_TLV_IPV4, &v, &vl) == 0 &&
        vl >= 5) {
        n->has_ipv4 = true;
        memcpy(n->ipv4, v, 4);
        n->ipv4_prefix = v[4];
    }
    if (fart_mac_tlv_find(tlv, tlv_len, FART_TLV_CAPS, &v, &vl) == 0 &&
        vl >= 6) {
        n->caps = fart_get32(v);
        n->max_mpdu = fart_get16(v + 4);
    }
    n->role = announced_role(h->type, n->caps);
    if (fart_mac_tlv_find(tlv, tlv_len, FART_TLV_HELLO_INT, &v, &vl) == 0 &&
        vl >= 2)
        e->hello_int_ms = (uint32_t)fart_get16(v) * 100u;
    n->phy_mask = 0;
    if (fart_mac_tlv_find(tlv, tlv_len, FART_TLV_PHY_LIST, &v, &vl) == 0)
        for (size_t i = 0; i < vl; i++)
            if (v[i] >= 1 && v[i] <= 15)
                n->phy_mask |= (uint16_t)(1u << v[i]);

    if (h->type == FART_FT_BEACON)
        net_note(m, h, tlv, tlv_len, end, ar, rssi_db, snr_db);
    if (m->cfg.role == FART_MAC_ROLE_HOTSPOT) {
        wake_hello_rx(m, h, tlv, tlv_len, is_new, end);
    } else if (is_new && m->hello_on &&
               n->role == (m->cfg.role == FART_MAC_ROLE_CLIENT
                               ? FART_MAC_ROLE_CLIENT : FART_MAC_ROLE_PEER)) {
        /* The new station does not know us and can be a partner: answer
         * soon, with a random delay so that all neighbours do not answer
         * in the same slot. */
        fart_sample_t t = end + ms2s(m, HELLO_REPLY_MIN_MS) +
                          rng_range(m, ms2s(m, HELLO_REPLY_MAX_MS -
                                               HELLO_REPLY_MIN_MS));
        if (t < m->next_hello)
            m->next_hello = t;
    }
    addr_notice_rx(m, tlv, tlv_len, end, ar);
    if (h->type == FART_FT_BEACON && m->cfg.role == FART_MAC_ROLE_CLIENT)
        cl_rx_beacon(m, h, tlv, tlv_len, end, ar);
    /* the IP adapter hears of partners only */
    bool was = n->partner;
    n->partner = partner_of(m, h->src, e, false);
    if (n->partner && m->ops.neighbour)
        m->ops.neighbour(m->user, h->src, tlv, tlv_len);
    else if (was && m->ops.neighbour)
        m->ops.neighbour(m->user, h->src, NULL, 0);
}

/* Virtual carrier sense from a frame that is not for us. */
static void nav_update(fart_mac_t *m, const struct fart_frame_hdr *h,
                       fart_sample_t end)
{
    fart_sample_t until = end + dur_dec(m, h->duration);
    bool same = (h->src == m->nav_a && h->dst == m->nav_b) ||
                (h->src == m->nav_b && h->dst == m->nav_a);
    fart_sample_t prev = m->nav_until;

    if (same && m->nav_until > end) {
        /* A later frame of the exchange that holds the NAV knows better
         * how long the exchange still takes (the last ACK says 0). */
        m->nav_until = until;
        m->rts_chk = false;
    } else if (until > m->nav_until) {
        m->nav_until = until;
        m->nav_a = h->src;
        m->nav_b = h->dst;
        m->st.nav_set++;
        m->rts_chk = false;
        if (h->type == FART_FT_RTS) {
            m->rts_chk = true;
            m->rts_chk_ref = end + m->t.block;
            /* the CTS can come on the profile of the RTS */
            m->rts_chk_at = end + 2u * m->t.resp_gap +
                            max_z(m->t.cts_air,
                                  resp_air(m, FART_CTS_LEN, m->t.cts_air)) +
                            m->t.slot + m->t.block;
            m->rts_nav_val = until;
            m->rts_nav_prev = prev;
        }
    }
}

void fart_mac_set_rx_ber(fart_mac_t *m, float ber)
{
    m->rx_ber_next = ber;
    m->rx_ber_set = true;
}

void fart_mac_set_rx_profile(fart_mac_t *m, uint8_t profile)
{
    m->rx_prof_next = profile;
    m->rx_prof_set = true;
}

/* The bit error rate that a neighbour reports for our frame. */
static void neigh_ber_tx(struct neigh *e, uint8_t v)
{
    if (!e || v == FART_BER_UNKNOWN)
        return;
    e->n.has_ber_tx = true;
    e->n.ber_tx = fart_ber_decode(v);
}

void fart_mac_rx(fart_mac_t *m, const uint8_t *mpdu, size_t len,
                 fart_sample_t end, float rssi_db, float snr_db)
{
    struct fart_frame_hdr h;

    m->rx_ber = m->rx_ber_set ? m->rx_ber_next : NAN;
    m->rx_ber_set = false;
    m->rx_prof = m->rx_prof_set ? m->rx_prof_next : 0;
    m->rx_prof_set = false;
    m->rx_resp_prof = 0;
    m->rx_auth = FART_RX_AUTH_NONE;
    if (!m->timing_ok || m->state == ST_TX)
        return;
    /* The response to this frame is sent on its profile, if this
     * station can send that profile. */
    if (m->resp_on && m->rx_prof && m->rx_prof != m->cfg.phy_profile &&
        air_p(m, m->rx_prof, FART_BA_LEN + m->id_len) > 0)
        m->rx_resp_prof = m->rx_prof;
    m->busy_until = max_t(m->busy_until, end);

    int rc = fart_frame_parse(mpdu, len, &h);
    if (rc == -2) {
        /* A frame of another protocol version: we can not read its
         * duration, so we treat it as a bad frame. */
        m->st.rx_bad_version++;
        if (!(m->cfg.flags & FART_MAC_F_NO_EIFS))
            m->eifs_until = max_t(m->eifs_until, end + m->t.eifs);
        return;
    }
    if (rc != 0) {
        m->st.rx_malformed++;
        return;
    }
    m->eifs_until = 0; /* a good frame ends the EIFS state */
    if (frame_closes(&h)) {
        m->x_end_ok = true;
        m->x_end = max_t(m->x_end, end);
        /* The tick of this block can still report the burst, and so
         * can the tick behind its end when the PHY was quick. */
        m->x_ref = max_t(max_t(m->busy_until, m->now + m->t.block),
                         frame_tail(m, end));
        m->x_open = frame_open(m, &h, mpdu, len);
    }
    m->st.rx_mpdu++;
    m->st.rx_bytes += len;

    const uint8_t *cs_field = NULL;
    if (h.flags & FART_FF_CALLSIGN) {
        /* fart_frame_parse() checked the length */
        len -= FART_CALLSIGN_FIELD_LEN;
        cs_field = mpdu + len;
    }
    bool mgmt = is_mgmt(h.type);
    struct auth_res ar;

    m->rx_len = len;

    if (h.src == m->addr && h.network_id == m->cfg.network_id) {
        /* Somebody uses our address. A management frame shows who must
         * move. */
        if (mgmt && fart_get32(mpdu + 10) == m->uid)
            return; /* an echo of our own frame */
        addr_conflict_direct(m, mpdu, len, cs_field, end, mgmt);
        return;
    }

    bool for_me = h.dst == m->addr;
    if (for_me)
        m->own_nav = 0; /* the answer came: the stations count from it */
    if (!for_me) {
        if (h.type != FART_FT_RTS)
            m->last_busy = max_t(m->last_busy, end);
        nav_update(m, &h, end);
    } else {
        m->last_busy = max_t(m->last_busy, end);
    }
    if (h.network_id != m->cfg.network_id) {
        m->st.rx_other_net++;
        return;
    }
    wake_rx(m, h.src, end);
    if (h.src == FART_ADDR_NONE || h.src == FART_ADDR_BROADCAST) {
        m->st.rx_malformed++;
        return;
    }
    act_frame(m, &h);
    struct neigh *e = neigh_get(m, h.src);
    if (h.flags & FART_FF_AUTH) {
        m->st.rx_unsupported++; /* trailer format not defined yet */
        return;
    }

    /* Signature check, only for the frames this station acts on. */
    bool act = h.type == FART_FT_HELLO || h.type == FART_FT_BEACON ||
               h.type == FART_FT_LEAVE ||
               (h.type == FART_FT_JOIN && for_me &&
                m->cfg.role == FART_MAC_ROLE_HOTSPOT) ||
               ((h.type == FART_FT_ACCEPT || h.type == FART_FT_REJECT) &&
                for_me && m->cfg.role == FART_MAC_ROLE_CLIENT);
    /* The callsign field of the other frames is checked against the
     * entry. In a frame with a signature check it is the claim of the
     * frame when there is no CALLSIGN TLV (auth_check()). */
    if (cs_field && e && !(mgmt && act) &&
        !callsign_field_rx(m, &h, e, cs_field))
        return;
    m->rx_pub = NULL;
    m->rx_rssi_db = rssi_db;
    m->rx_snr_db = snr_db;
    if (mgmt && act) {
        auth_check(m, mpdu, len, cs_field, end, &ar);
        if (ar.bad_callsign) {
            m->st.rx_malformed++;
            return;
        }
        if (!mgmt_text_ok(mpdu, len)) {
            /* also the BEACON of a hotspot with a blank in its name: the
             * operator who looks for it finds it here */
            m->st.rx_bad_text++;
            return;
        }
        m->rx_pub_ok = false;
        if (h.type != FART_FT_LEAVE)
            stranger_verify(m, mpdu, len, cs_field, &ar);
        if (m->cfg.auth_mode != FART_MAC_AUTH_OFF)
            m->rx_auth =
                ar.res == AR_OK ? FART_RX_AUTH_VERIFIED :
                ar.res == AR_UNKNOWN ? (m->rx_pub_ok ? FART_RX_AUTH_HEARD_KEY
                                                     : FART_RX_AUTH_UNKNOWN_KEY) :
                ar.res == AR_BAD ? FART_RX_AUTH_BAD_SIG :
                ar.res == AR_DENIED ? FART_RX_AUTH_DENIED :
                ar.res == AR_REPLAY ? FART_RX_AUTH_REPLAY :
                ar.res == AR_STALE ? FART_RX_AUTH_CLOCK : FART_RX_AUTH_UNSIGNED;
        ar.pin = pin_check(m, &h, &ar);
    }
    /* A control frame is a sign of life of a verified neighbour only
     * with a fresh signature of its key, and a frame that broke a pin is
     * none for any neighbour. */
    if (e && !(mgmt && act &&
               (ar.pin || (e->n.auth == FART_AUTH_VERIFIED &&
                           ar.res != AR_OK)))) {
        e->n.last_heard = end;
        e->n.rssi_db = rssi_db;
        e->n.snr_db = snr_db;
        if (m->rx_prof)
            e->n.phy_id = m->rx_prof;
        if (!isnan(m->rx_ber)) {
            e->n.has_ber_rx = true;
            e->n.ber_rx = m->rx_ber;
        }
    }

    switch (h.type) {
    case FART_FT_DATA:
        if (for_me || h.dst == FART_ADDR_BROADCAST) {
            if (!partner_rx(m, h.src)) {
                m->st.rx_not_partner++;
                break;
            }
            if (for_me && e && m->rx_prof)
                e->n.rx_profile = m->rx_prof;
            rx_data(m, &h, mpdu, len, end, snr_db);
        }
        break;
    case FART_FT_CODED:
        if (len >= FART_CODED_HDR_LEN &&
            (for_me || fart_get16(mpdu + 10) == m->addr)) {
            if (!partner_rx(m, h.src)) {
                m->st.rx_not_partner++;
                break;
            }
            rx_coded(m, &h, mpdu, len, end, snr_db);
        }
        break;
    case FART_FT_ACK:
        if (for_me) {
            if (len >= FART_ACK_BER_LEN)
                neigh_ber_tx(e, mpdu[13]);
            rx_ack(m, &h, mpdu, end);
        }
        break;
    case FART_FT_BLOCK_ACK:
        if (for_me) {
            neigh_ber_tx(e, mpdu[13]);
            rx_ba(m, &h, mpdu, end);
        }
        break;
    case FART_FT_BLOCK_ACK_REQ:
        m->st.rx_bar++;
        if (!for_me)
            break;
        if (!partner_rx(m, h.src)) {
            m->st.rx_not_partner++;
            break;
        }
        rx_bar(m, &h, mpdu, end, snr_db);
        break;
    case FART_FT_RTS:
        m->st.rx_rts++;
        if (for_me && !partner_rx(m, h.src)) {
            m->st.rx_not_partner++;
            break;
        }
        if (for_me && m->nav_until <= end) {
            struct fart_frame_hdr c;
            uint64_t d = dur_dec(m, h.duration);
            uint64_t used = (uint64_t)m->t.resp_gap +
                            resp_air(m, FART_CTS_LEN, m->t.cts_air);
            hdr_init(m, &c, FART_FT_CTS, h.src,
                     dur_enc(m, d > used ? d - used : 0));
            schedule_resp(m, fart_frame_build_cts(m->respbuf,
                                                  FART_CTS_LEN, &c,
                                                  fart_snr_encode(snr_db)),
                          end);
            m->st.tx_cts++;
        }
        break;
    case FART_FT_CTS:
        m->st.rx_cts++;
        if (for_me && m->state == ST_WAIT_CTS && m->job.active &&
            h.src == m->job.dst) {
            rate_feedback(m, (int8_t)mpdu[10], FART_BER_UNKNOWN);
            m->state = ST_SIFS;
            m->sifs_at = end + m->t.sifs;
        }
        break;
    case FART_FT_HELLO:
    case FART_FT_BEACON:
        if (auth_pass(m, h.src, &ar, h.type == FART_FT_BEACON)) {
            if (ar.res == AR_OK)
                stranger_forget_key(m, ar.key_id);
            rx_hello(m, &h, mpdu, len, end, rssi_db, snr_db, &ar);
            stranger_note(m, &h, &ar, true, false, end);
        } else if (ar.pin && ar.res == AR_OK) {
            pin_addr_conflict(m, &h, mpdu, len, end, &ar);
        } else {
            stranger_note(m, &h, &ar, false, false, end);
        }
        key_request_rx(m, &h, mpdu + FART_HELLO_HDR_LEN,
                       len - FART_HELLO_HDR_LEN, end, &ar);
        break;
    case FART_FT_LEAVE:
        /* the station identified for the last time and is gone */
        m->st.rx_hello++;
        if (!auth_pass(m, h.src, &ar, false))
            break;
        if (m->cfg.role == FART_MAC_ROLE_HOTSPOT)
            hs_client_leave(m, h.src, &ar);
        if (m->cfg.role == FART_MAC_ROLE_CLIENT &&
            m->cl.a.state != FART_ASSOC_SCAN && h.src == m->cl.a.hotspot)
            cl_disassoc(m); /* our hotspot switched off */
        if (e)
            neighbour_lost(m, e);
        break;
    case FART_FT_JOIN:
        m->st.rx_join++;
        if (act)
            hs_rx_join(m, &h, mpdu, len, end, &ar);
        break;
    case FART_FT_ACCEPT:
        m->st.rx_accept++;
        if (act && auth_pass(m, h.src, &ar, true))
            cl_rx_accept(m, &h, mpdu, len, end);
        break;
    case FART_FT_REJECT:
        m->st.rx_reject++;
        if (act && auth_pass(m, h.src, &ar, true))
            cl_rx_reject(m, &h, mpdu, len);
        break;
    default:
        m->st.rx_unsupported++;
        break;
    }
}

void fart_mac_rx_bad(fart_mac_t *m, fart_sample_t end)
{
    if (!m->timing_ok || m->state == ST_TX)
        return;
    m->st.rx_bad++;
    m->busy_until = max_t(m->busy_until, end);
    m->last_busy = max_t(m->last_busy, end);
    if (!(m->cfg.flags & FART_MAC_F_NO_EIFS))
        m->eifs_until = max_t(m->eifs_until, end + m->t.eifs);
}

/* ------------------------------------------------------- relay and COPE */
/*
 * Relay (relay.h). A client sends an MSDU for a station that it does not
 * hear (or for every other station, FART_MAC_F_RELAY_ALL) to its hotspot,
 * in a relay header. The hotspot queues the same bytes for the final
 * destination if it is one of its active clients. The destination takes
 * off the header and delivers the inner MSDU with the originator as the
 * source. Broadcasts are not relayed.
 *
 * COPE. When the hotspot takes a relayed MSDU P1 for R1 (from R2) out of
 * its queue and its queue for R2 holds a relayed MSDU P2 from R1, it
 * sends both in one CODED frame: P1 XOR P2. Both MSDUs take the next
 * sequence number of their queue, as an MSDU with an ACK of its own.
 * The hotspot codes only MSDUs outside a block acknowledgement window,
 * only for receivers that announced FART_CAP_COPE, never fragments, and
 * it never waits for a partner. It gives way to aggregation: when a
 * queue would give an aggregate of two MPDUs or more, the aggregate goes.
 *
 * The two ACKs. R1 (the dst of the common header) answers after SIFS as
 * for DATA. R2 answers with the ACK of its seqctl one ACK slot later,
 * D = rx latency + 3 blocks + airtime of the long ACK, rounded up to
 * blocks: the first ACK has then ended at the hotspot, whatever tick of
 * its window R1 used. R1 and R2 need not hear each other. The hotspot
 * waits ACK timeout + D. The duration field of the CODED frame and of
 * the first ACK cover the second ACK.
 *
 * Losses. Both ACKs: both MSDUs are done. One ACK: that MSDU is done, the
 * job continues as normal DATA of the other MSDU with its sequence
 * number and the RETRY flag (the receiver drops it as a duplicate if it
 * had decoded the CODED frame and only its ACK was lost). No ACK: the
 * CODED frame is repeated, with the retry limit of one MSDU. A receiver
 * that does not hold its own MSDU (pool) sends no ACK.
 */

/* The hotspot of a client, if it relays for us, and if `dst` goes
 * through it. FART_ADDR_NONE = send directly. */
static fart_addr_t relay_via(fart_mac_t *m, fart_addr_t dst)
{
    const struct client *c = &m->cl;

    if (m->cfg.role != FART_MAC_ROLE_CLIENT ||
        !(m->cfg.flags & FART_MAC_F_RELAY) || dst == FART_ADDR_BROADCAST ||
        c->a.state != FART_ASSOC_ASSOCIATED || dst == c->a.hotspot)
        return FART_ADDR_NONE;
    const struct neigh *h = neigh_get(m, c->a.hotspot);
    if (!h || !(h->n.caps & FART_CAP_RELAY))
        return FART_ADDR_NONE;
    if (!(m->cfg.flags & FART_MAC_F_RELAY_ALL) &&
        partner_of(m, dst, neigh_get(m, dst), true))
        return FART_ADDR_NONE; /* a partner that we hear: direct */
    return c->a.hotspot;
}

static int relay_send(fart_mac_t *m, fart_addr_t via, fart_addr_t dst,
                      uint8_t pt, const uint8_t *msdu, size_t len,
                      unsigned cls)
{
    struct fart_relay_hdr rh = { .dst = dst, .src = m->addr,
                                 .rid = m->relay_rid, .pt = pt };
    size_t n = FART_RELAY_HDR_LEN + len;

    if (n > m->max_msdu)
        return -1;
    fart_relay_put_hdr(m->rbuf, &rh);
    if (len)
        memcpy(m->rbuf + FART_RELAY_HDR_LEN, msdu, len);
    if (queue_msdu(m, via, FART_PT_RELAY, m->rbuf, n, cls) != 0)
        return -1;
    m->relay_rid++;
    m->st.relay_tx++;
    const struct neigh *h = neigh_get(m, via);
    if ((m->cfg.flags & FART_MAC_F_COPE) && h &&
        (h->n.caps & FART_CAP_COPE))
        fart_relay_pool_put(&m->rpool, rh.rid, m->rbuf, n, m->now);
    return 0;
}

/* A relayed MSDU arrived from the link source `src`. Returns true when
 * it was handled here (always, for a relay header). */
static bool relay_rx(fart_mac_t *m, fart_addr_t src, const uint8_t *msdu,
                     size_t len)
{
    struct fart_relay_hdr rh;

    if (fart_relay_parse(msdu, len, &rh) != 0) {
        m->st.rx_malformed++;
        return true;
    }
    if (rh.dst == m->addr) {
        /* the last hop: from our hotspot, or straight from the source.
         * No other station can hand us an MSDU in the name of a third. */
        if (src != rh.src &&
            !(m->cfg.role == FART_MAC_ROLE_CLIENT &&
              m->cl.a.state == FART_ASSOC_ASSOCIATED &&
              src == m->cl.a.hotspot)) {
            m->st.relay_drop++;
            return true;
        }
        m->st.relay_rx++;
        m->st.msdu_received++;
        m->st.msdu_bytes_received += len - FART_RELAY_HDR_LEN;
        if (m->ops.deliver)
            m->ops.deliver(m->user, rh.src, rh.pt, msdu + FART_RELAY_HDR_LEN,
                           len - FART_RELAY_HDR_LEN);
        return true;
    }
    /* first hop: only a hotspot with relay, only the originator itself,
     * only to an active client */
    if (m->cfg.role != FART_MAC_ROLE_HOTSPOT ||
        !(m->cfg.flags & FART_MAC_F_RELAY) || rh.src != src ||
        !slot_find_addr(m, rh.dst) ||
        queue_msdu(m, rh.dst, FART_PT_RELAY, msdu, len,
                   /* the relay header does not carry the class */
                   qos_enqueue_class(m, FART_MAC_CLASS_BEST_EFFORT)) != 0) {
        m->st.relay_drop++;
        return true;
    }
    m->st.relay_fwd++;
    return true;
}

static bool cope_peer(fart_mac_t *m, fart_addr_t a)
{
    const struct neigh *e = neigh_get(m, a);
    return e && (e->n.caps & FART_CAP_COPE);
}

/* Delay of the second ACK of a CODED frame behind the first one. */
static uint32_t cope_ack2(const fart_mac_t *m)
{
    uint32_t d = m->t.rx_latency + 3u * m->t.block +
                 (uint32_t)air(m, FART_ACK_BER_LEN + m->id_len);
    return round_up(d, m->t.block);
}

/* True if the queue `q` with the head `x` would give an aggregate of
 * two MPDUs or more: then the aggregate goes, not a CODED frame. */
static bool cope_agg_better(fart_mac_t *m, const struct txq *q,
                            const struct txmsdu *x)
{
    const struct txmsdu *n = x->next;

    if (!n || !agg_peer(m, q->dst) || n->len > m->frag_payload)
        return false;
    uint64_t a = air(m, FART_DATA_HDR_LEN + m->id_len + x->len) + m->t.agg_gap +
                 air(m, FART_DATA_HDR_LEN + m->id_len + n->len);
    uint64_t limit = m->agg_air < m->max_burst ? m->agg_air : m->max_burst;
    return a <= limit;
}

/* The COPE partner of the relayed MSDU `x` for `dst`: a relayed MSDU in
 * the queue of the originator of x, which came from dst. It is taken
 * out of its queue; *q2 is that queue. NULL = no partner. */
#define COPE_SEARCH 8u   /* MSDUs of the other queue that are looked at */
static struct txmsdu *cope_partner(fart_mac_t *m, fart_addr_t dst,
                                   const struct txmsdu *x, struct txq **q2)
{
    struct fart_relay_hdr r1, r2;

    if (m->cfg.role != FART_MAC_ROLE_HOTSPOT ||
        (m->cfg.flags & (FART_MAC_F_RELAY | FART_MAC_F_COPE)) !=
            (FART_MAC_F_RELAY | FART_MAC_F_COPE) ||
        x->pt != FART_PT_RELAY || x->has_seq || x->len > m->frag_payload ||
        m->now - x->enq > m->msdu_lifetime ||
        fart_relay_parse(x->data, x->len, &r1) != 0 ||
        !cope_peer(m, dst) || !cope_peer(m, r1.src))
        return NULL;
    struct txq *q = txq_get(m, r1.src, false);
    if (!q || !q->head || q->head->has_seq)
        return NULL; /* no partner, or a window that runs */
    struct txmsdu **pp = &q->head, *y = NULL, *prev = NULL;
    for (unsigned k = 0; *pp && k < COPE_SEARCH; k++) {
        struct txmsdu *c = *pp;
        /* the receiver keeps its MSDU 3 lifetimes from its enqueue:
         * at most one lifetime there, one here */
        if (c->pt == FART_PT_RELAY && c->len <= m->frag_payload &&
            m->now - c->enq <= m->msdu_lifetime &&
            fart_relay_parse(c->data, c->len, &r2) == 0 && r2.src == dst) {
            y = c;
            break;
        }
        prev = c;
        pp = &c->next;
    }
    if (!y)
        return NULL;
    /* COPE gives way to aggregation: two MSDUs in one burst, against two
     * or more MSDUs to each receiver in one access. */
    const struct txq *q1 = txq_get(m, dst, false);
    if ((q1 && q1->head == x && cope_agg_better(m, q1, x)) ||
        (y == q->head && cope_agg_better(m, q, y)))
        return NULL;
    size_t n = x->len > y->len ? x->len : y->len;
    if (FART_CODED_HDR_LEN + m->id_len + n > m->cfg.max_mpdu)
        return NULL;
    *pp = y->next;
    if (q->tail == y)
        q->tail = prev;
    y->next = NULL;
    m->q_len--;
    *q2 = q;
    return y;
}

/* Add the partner y (out of queue q2) to the job: it becomes CODED. */
static void cope_job(fart_mac_t *m, struct txmsdu *y, struct txq *q2)
{
    struct job *j = &m->job;

    j->coded = true;
    j->cgot = 0;
    j->cx = y;
    j->cdst = q2->dst;
    j->cseq = q2->seq_next;
    q2->seq_next = seq_add(q2->seq_next, 1);
}

/* job_fetch(): the head `x` of queue `q` has a partner: make the CODED
 * job. The job is cleared. */
static bool cope_pair(fart_mac_t *m, struct txq *q, struct txmsdu *x)
{
    struct txq *q2;
    struct txmsdu *y = cope_partner(m, q->dst, x, &q2);
    struct job *j = &m->job;

    if (!y)
        return false;
    q->head = x->next;
    if (!q->head)
        q->tail = NULL;
    x->next = NULL;
    m->q_len--;
    j->active = true;
    j->need_bo = true;
    j->msdu = x;
    j->dst = q->dst;
    j->seq = q->seq_next;
    q->seq_next = seq_add(q->seq_next, 1);
    cope_job(m, y, q2);
    return true;
}

/* At the channel access: a partner can have arrived while the job waited
 * for the channel. A new single MSDU, or an aggregate whose queue has no
 * window yet, becomes CODED then. */
static void cope_late(fart_mac_t *m)
{
    struct job *j = &m->job;
    struct txq *q2;

    if (j->coded || j->is_hello || m->cfg.role != FART_MAC_ROLE_HOTSPOT ||
        !(m->cfg.flags & FART_MAC_F_COPE))
        return;
    if (j->agg) {
        struct txq *q = j->q;
        struct txmsdu *x = q->head;

        if (!x || x->has_seq || q->need_bar || q->hole)
            return;
        memset(j, 0, sizeof(*j));
        if (!cope_pair(m, q, x)) {
            j->active = true;
            j->agg = true;
            j->q = q;
            j->dst = q->dst;
        }
        j->need_bo = false;
        return;
    }
    if (j->msdu && !j->retry && j->retries == 0 && j->frag == 0) {
        struct txmsdu *y = cope_partner(m, j->dst, j->msdu, &q2);
        if (y)
            cope_job(m, y, q2);
    }
}

/* Send the CODED frame of the job. */
static void cope_send(fart_mac_t *m)
{
    struct job *j = &m->job;
    struct fart_relay_hdr r1, r2;
    struct fart_frame_hdr h;
    struct fart_coded c;

    fart_relay_parse(j->msdu->data, j->msdu->len, &r1);
    fart_relay_parse(j->cx->data, j->cx->len, &r2);
    c.dst[0] = j->dst;
    c.dst[1] = j->cdst;
    c.seqctl[0] = fart_seqctl(j->seq, 0);
    c.seqctl[1] = fart_seqctl(j->cseq, 0);
    c.len[0] = (uint16_t)j->msdu->len;
    c.len[1] = (uint16_t)j->cx->len;
    c.key[0] = r2.rid; /* dst sent the native of cdst */
    c.key[1] = r1.rid;
    hdr_init(m, &h, FART_FT_CODED, j->dst,
             dur_enc(m, (uint64_t)cope_ack2(m) + m->t.resp_gap +
                            m->t.ack_air));
    h.flags = j->retry ? FART_FF_RETRY : 0;
    m->txlen = fart_coded_build(m->txbuf, m->cfg.max_mpdu, &h, &c,
                                j->msdu->data, j->cx->data);
    m->txlen = add_callsign(m, m->txbuf, m->txlen);
    if (start_tx(m, m->txbuf, m->txlen, TXW_DATA, j->prof) != 0) {
        tx_failed(m);
        return;
    }
    m->st.tx_data++;
    m->st.cope_tx++;
    m->st.cope_tx_native += 2;
}

/* An ACK while the hotspot waits for the two ACKs of a CODED frame.
 * Returns true (the ACK is handled here). */
static bool cope_rx_ack(fart_mac_t *m, const struct fart_frame_hdr *h,
                        uint16_t sc)
{
    struct job *j = &m->job;
    unsigned k;

    if (h->src == j->dst && sc == fart_seqctl(j->seq, 0))
        k = 0;
    else if (h->src == j->cdst && sc == fart_seqctl(j->cseq, 0))
        k = 1;
    else {
        m->st.rx_ack_unexpected++;
        return true;
    }
    m->st.tx_ack++;
    j->cgot |= (uint8_t)(1u << k);
    if (j->cgot == 3u) {
        cw_reset(m);
        job_done(m);
    }
    return true;
}

/* Only one ACK of a CODED frame came before the timeout: that MSDU is
 * done, and the job goes on as normal DATA of the other one, with its
 * sequence number; tx_failed() then sets up its retry. (No ACK at all:
 * the CODED frame is repeated by the normal retry.) */
static void cope_split(fart_mac_t *m)
{
    struct job *j = &m->job;
    struct txmsdu *done;

    m->st.cope_ack_split++;
    if (j->cgot & 1u) {
        done = j->msdu;
        j->msdu = j->cx;
        j->dst = j->cdst;
        j->seq = j->cseq;
    } else {
        done = j->cx;
    }
    m->st.msdu_sent++;
    m->st.msdu_bytes_sent += done->len;
    m->st.msdu_delivered++;
    m->st.msdu_bytes_delivered += done->len;
    txq_acked_alone(m, done->dst);
    free(done);
    j->cx = NULL;
    j->coded = false;
    j->cgot = 0;
    j->frag = 0;
    j->off = 0;
}

/* The CODED job goes back: both MSDUs to the head of their queues. */
static void cope_requeue(fart_mac_t *m)
{
    struct job *j = &m->job;
    struct txmsdu *xs[2] = { j->cx, j->msdu };
    uint16_t seqs[2] = { j->cseq, j->seq };

    for (int i = 0; i < 2; i++) {
        struct txmsdu *x = xs[i];
        struct txq *q = txq_get(m, x->dst, true);
        struct txmsdu **pp;

        if (!q) {
            m->st.msdu_dropped++;
            free(x);
            continue;
        }
        seq_requeue(q, seqs[i], j->retries == 0);
        pp = &q->head;
        while (*pp && (*pp)->has_seq)
            pp = &(*pp)->next;
        x->next = *pp;
        *pp = x;
        if (!x->next)
            q->tail = x;
        m->q_len++;
    }
    j->cx = NULL;
    j->msdu = NULL;
}

/* A CODED frame in which this station is one of the two receivers. */
static void rx_coded(fart_mac_t *m, const struct fart_frame_hdr *h,
                     const uint8_t *mpdu, size_t len, fart_sample_t end,
                     float snr_db)
{
    struct fart_coded c;
    struct fart_relay_hdr own_h, rh;
    const uint8_t *own;
    size_t own_len;
    unsigned k;

    if (fart_coded_parse(mpdu, len, &c) != 0) {
        m->st.rx_malformed++;
        return;
    }
    k = c.dst[0] == m->addr ? 0u : 1u;
    m->st.cope_rx++;
    own = fart_relay_pool_get(&m->rpool, c.key[k], m->now,
                              3u * (fart_sample_t)m->msdu_lifetime, &own_len);
    if (!m->rbuf || !own ||
        fart_relay_parse(own, own_len, &own_h) != 0 ||
        own_h.src != m->addr || own_h.dst != c.dst[1u - k]) {
        m->st.cope_rx_nokey++;
        return;
    }
    uint8_t *buf = m->rbuf;
    if (fart_coded_decode(mpdu, &c, k, own, own_len,
                          buf + FART_DATA_HDR_LEN) != 0 ||
        fart_relay_parse(buf + FART_DATA_HDR_LEN, c.len[k], &rh) != 0 ||
        rh.dst != m->addr) {
        m->st.cope_rx_nokey++;
        return;
    }
    m->st.cope_rx_decoded++;
    /* From here the native MSDU is a DATA frame of the hotspot to us,
     * with an ACK of its own: rx_data() does the ACK, the duplicate
     * check and the delivery. */
    struct fart_frame_hdr d = *h;
    d.type = FART_FT_DATA;
    d.dst = m->addr;
    d.flags = h->flags & FART_FF_RETRY;
    d.duration = 0;
    fart_frame_put_hdr(buf, &d);
    fart_put16(buf + 10, c.seqctl[k]);
    buf[12] = FART_PT_RELAY;
    rx_data(m, &d, buf, FART_DATA_HDR_LEN + c.len[k], end, snr_db);
    m->st.rx_data--; /* counted as cope_rx */
    if (!m->resp_pending)
        return;
    if (k == 1u) {
        /* the second receiver: one ACK slot later */
        m->resp_at += cope_ack2(m);
        m->resp_deadline += cope_ack2(m);
    } else {
        /* The first ACK reserves the medium for the second one, and the
         * first receiver itself must not start a frame before it: it may
         * not hear the second receiver. */
        uint64_t res = (uint64_t)cope_ack2(m) + m->t.resp_gap;
        fart_put16(m->respbuf + 8, dur_enc(m, res));
        m->nav_until = max_t(m->nav_until,
                             end + m->t.sifs + res + m->t.ack_air);
    }
}
