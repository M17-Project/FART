/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Rate selection: the PHY profile of each DATA frame, chosen by the
 * sender for each neighbour from the reports in the ACK and the
 * BLOCK_ACK. Internal to the MAC; the configuration is struct
 * fart_mac_rate_config in fart/mac.h. See rate.c for the rules.
 *
 * The module is pure: no I/O, no clock, no random numbers. The MAC gives
 * it the time (sample index), the cost of an MPDU on each profile and
 * the outcome of each exchange.
 */
#ifndef FART_MAC_RATE_INTERNAL_H
#define FART_MAC_RATE_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fart/mac.h"

#define FART_RATE_LINKS   16   /* neighbours with a state of their own   */
#define FART_RATE_CHANGES 16   /* changes of the estimate that are kept  */

/* State of the link to one neighbour. */
struct fart_rate_link {
    bool used;
    fart_addr_t addr;
    fart_sample_t last;         /* last use: the oldest link is replaced */
    /* estimator rules */
    bool has_est;
    float est;                  /* link quality of the last report, dB   */
    fart_sample_t est_at;       /* time of that report                   */
    unsigned fails;             /* exchanges without an answer, in a row */
    float dch[FART_RATE_CHANGES]; /* changes from one report to the next */
    unsigned nch;
    float bias[FART_MAC_RATE_PROFILES]; /* outer loop: dB that profile k
                                   needs more than its curve says        */
    fart_sample_t bias_at;      /* time of the last leak                 */
    /* the last selection */
    uint8_t cur;                /* ladder index                          */
    float pred;                 /* loss probability the rule expected;
                                   NaN = it had no estimate              */
    unsigned since_probe;       /* selections since the last probe       */
    bool probing;               /* the last selection was a probe        */
    /* kept for the MAC: the index of its last selection */
    bool has_sel;
    uint8_t sel;
    /* ARF */
    unsigned succ, afail;
    bool probe;
};

struct fart_rate {
    struct fart_mac_rate_config cfg; /* defaults filled in; table = &tab */
    struct fart_mac_rate_table tab;
    uint32_t sample_rate;
    struct fart_rate_link link[FART_RATE_LINKS];
};

/* Cost of one MPDU on the profiles of the ladder, from the MAC. */
struct fart_rate_cost {
    /* Time per delivered MPDU without loss, samples: the airtime of the
     * MPDU and its share of the access (DIFS, mean backoff, gap and
     * response). 0 = the profile cannot be used for this frame. */
    uint32_t total[FART_MAC_RATE_PROFILES];
    /* The part of it with the transmitter keyed, samples. */
    uint32_t keyed[FART_MAC_RATE_PROFILES];
};

/* Fill the defaults of a configuration and check it. Returns 0, or -1
 * for a table that cannot be used (no profile, bad grid). */
int fart_rate_init(struct fart_rate *r, const struct fart_mac_rate_config *c,
                   uint32_t sample_rate);

/* Ladder index of a profile id, or -1. */
int fart_rate_index(const struct fart_rate *r, uint8_t profile);

/* The link state of `addr`; NULL only if create is false and there is
 * none. */
struct fart_rate_link *fart_rate_link_get(struct fart_rate *r,
                                          fart_addr_t addr, fart_sample_t now,
                                          bool create);

/* Forget what is known about `addr` (the neighbour left or restarted). */
void fart_rate_forget(struct fart_rate *r, fart_addr_t addr);

/*
 * Choose the ladder index for the next exchange with `l`. `mask` has
 * bit k set for each ladder index that the sender can send and the
 * receiver decodes; it must not be 0.
 */
unsigned fart_rate_select(struct fart_rate *r, struct fart_rate_link *l,
                          fart_sample_t now, const struct fart_rate_cost *c,
                          uint32_t mask);

/* A report arrived for a frame that went on ladder index `k`: the SNR
 * byte and the BER byte as on air (FART_SNR_UNKNOWN, FART_BER_UNKNOWN =
 * no value). */
void fart_rate_report(struct fart_rate *r, struct fart_rate_link *l,
                      fart_sample_t now, unsigned k, int8_t snr,
                      uint8_t ber);

/* Outcome of an exchange on ladder index `k`: `sent` MPDUs, of which
 * `lost` were not acknowledged. `answered` false: no ACK or BLOCK_ACK
 * came back at all (then lost == sent). */
void fart_rate_result(struct fart_rate *r, struct fart_rate_link *l,
                      fart_sample_t now, unsigned k, unsigned sent,
                      unsigned lost, bool answered);

/* The estimate that the rule would use now, dB; NaN if there is none
 * (for the neighbour table and the tests). */
float fart_rate_estimate(const struct fart_rate *r,
                         const struct fart_rate_link *l, fart_sample_t now);

/* Loss probability of ladder index k at the link quality x (dB), from
 * the table. */
float fart_rate_per(const struct fart_rate *r, unsigned k, float x);

/*
 * The reverse link. The response to a DATA frame comes back on the
 * profile of that frame, from a station that can be much weaker than
 * the sender of the data. The sender hears the frames of that station
 * and so knows the quality of the reverse link; the selection leaves
 * out the profiles on which it would not decode the response.
 */

/* A response on profile k counts as lost when the loss curve of k (a
 * long MPDU, so the short response has some margin) is at or above
 * this value at the quality of the reverse link. */
#define FART_RATE_RESP_PER 0.5f

/* Link quality x (dB) of a link on which a frame of ladder index `k`
 * is heard with the SNR `snr_db`: the SNR curve of k read backwards, as
 * for a report. NaN if snr_db is NaN or k is not of the ladder. */
float fart_rate_quality(const struct fart_rate *r, unsigned k, float snr_db);

/* The part of `mask` (bit k = ladder index k) whose response arrives
 * over a reverse link of quality `x_rev`: index k stays while
 * fart_rate_per(k, x_rev) < FART_RATE_RESP_PER. The lowest index of
 * `mask` always stays. NaN (reverse link not known) keeps all of
 * `mask`. */
uint32_t fart_rate_resp_mask(const struct fart_rate *r, uint32_t mask,
                             float x_rev);

#endif /* FART_MAC_RATE_INTERNAL_H */
