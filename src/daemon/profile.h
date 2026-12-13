/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Profile parameter sets. Each PHY profile has a set of MAC and PHY
 * parameters that fit its bit rate and its airtime: the size of an
 * aggregate, the thresholds, the contention window, the equaliser.
 *
 * A value comes from the first of these sources that has it:
 *
 *   1. the section [profile N] of the configuration,
 *   2. the general key: [mac] for the MAC values, [radio] tx_level,
 *      [phy] eq_taps,
 *   3. the value that is compiled in for the profile (profile.c),
 *   4. the default of the MAC or of the PHY (the field is 0).
 *
 * The station uses one profile at a time and takes the set of that
 * profile when it starts, and again when "fartctl profile N" changes the
 * profile at run time. fd_profile_params_get() is a pure lookup by
 * profile number, so that a station that selects the profile for each
 * frame can ask for the set at the time of the transmission and give it
 * to the MAC with fart_mac_set_params().
 */
#ifndef FARTD_PROFILE_H
#define FARTD_PROFILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "fart/mac.h"

#define FD_PROFILE_IDS 14u /* profile numbers 1..13 */

/* Which fields of a set have a value. */
#define FD_PP_AGG_FRAMES   0x0001u
#define FD_PP_AGG_AIRTIME  0x0002u
#define FD_PP_FRAG         0x0004u
#define FD_PP_RTS          0x0008u
#define FD_PP_CW_MIN       0x0010u
#define FD_PP_CW_MAX       0x0020u
#define FD_PP_RETRY        0x0040u
#define FD_PP_RX_LATENCY   0x0080u
#define FD_PP_TX_LEVEL     0x0100u
#define FD_PP_EQ_TAPS      0x0200u
#define FD_PP_CODE         0x0400u
#define FD_PP_HC           0x0800u
#define FD_PP_STREAM       0x1000u
#define FD_PP_RADIO_RATE   0x2000u
#define FD_PP_BLOCK_LEN    0x4000u
#define FD_PP_TX_BUFFER    0x8000u
#define FD_PP_HARQ_LATENCY 0x10000u
#define FD_PP_HARQ         0x20000u
#define FD_PP_LIFETIME     0x40000u
#define FD_PP_HARQ_COMBINES 0x80000u

struct fd_profile_params {
    uint32_t set;               /* FD_PP_* bits                           */
    uint8_t  agg_max_frames;    /* MPDUs per aggregate; 1 = no aggregation */
    uint32_t agg_max_airtime_ms;/* longest aggregate                      */
    uint32_t frag_threshold;    /* MPDU bytes; 0 = the limit of the PHY   */
    uint32_t rts_threshold;     /* MPDU bytes (sum of an aggregate);
                                   0 = no RTS/CTS                         */
    uint16_t cw_min, cw_max;
    uint8_t  retry_limit;
    uint32_t phy_rx_latency_us; /* burst end -> frame at the MAC          */
    uint32_t harq_rx_latency_us;/* longest delay of the answer by a
                                   combined decode; only in a [profile N]
                                   section                                */
    uint8_t  harq_rx_combines;  /* most combined decodes in one answer;
                                   only in a [profile N] section          */
    double   tx_level;          /* digital level of the radio, 0..1       */
    uint8_t  eq_ff, eq_fb;      /* equaliser of the linear profiles:
                                   forward and feedback taps              */
    uint8_t  code;              /* code of the payload of the bursts that
                                   the station sends, FART_PHY_CODE_*
                                   ("conv" or "ldpc"); only in a
                                   [profile N] section. Without it the
                                   PHY uses the code of the profile
                                   (struct fart_phy_profile)         */
    bool     hc;                /* IP header compression (FART-HC) towards
                                   the neighbours that announce it        */
    bool     harq;              /* Chase combining in the receiver        */
    uint32_t msdu_lifetime_ms;  /* MSDUs that waited longer are dropped   */
    bool     phy_stream;        /* experimental: the station hands a
                                   burst to the radio in parts, which the
                                   PHY makes while the first ones are
                                   sent (mod_begin, mod_pull); only in a
                                   [profile N] section, only for a
                                   profile whose PHY has this mode.
                                   Default: off                           */
    /* The radio stream of the profile, only in a [profile N] section.
     * Without them a profile of the sample rate of the [phy] profile
     * uses the [radio] keys, and a profile of another rate the rules of
     * a change at run time (struct fart_radio_stream): the lowest radio
     * rate that the RF path helper takes, the same time per block, the
     * same playback buffer. */
    uint32_t radio_rate;        /* rate of the transceiver stream, S/s    */
    uint32_t block_len;         /* samples per block at the profile rate  */
    uint32_t tx_buffer_us;      /* playback buffer                        */
};

struct fd_config;

/* The keys of a [profile N] section with their documentation
 * (profile_keys.def), as text for "fartd --help-config". */
void fd_profile_help(FILE *f);

/* Set one key of a set. Returns 0, or -1 and a text in err. */
int fd_profile_params_set(struct fd_profile_params *p, const char *key,
                          const char *val, char *err, size_t errlen);

/* Parse the name of a profile section: "profile 8" or "profile8".
 * Returns the number 1..13, 0 if `section` is not a profile section,
 * -1 for a bad number. */
int fd_profile_section(const char *section);

/* The set that is compiled in for a profile (set = 0 for a number
 * without an entry). */
const struct fd_profile_params *fd_profile_builtin(uint32_t profile);

/* The parameters of profile `profile` (0 = the default profile of the
 * PHY) from the sources above. A field without a value in any source is
 * 0 and its FD_PP_* bit is not set. */
void fd_profile_params_get(const struct fd_config *c, uint32_t profile,
                           struct fd_profile_params *out);

/* The MAC part of a set, for fart_mac_set_params(). */
void fd_profile_mac_params(const struct fd_profile_params *p,
                           struct fart_mac_params *out);

#endif /* FARTD_PROFILE_H */
