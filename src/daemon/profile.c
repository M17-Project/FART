/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Profile parameter sets: compiled-in values, parser, lookup. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "doc_text.h"
#include "fart/phy.h"
#include "profile.h"

/*
 * Compiled-in sets. To try a new profile or to tune one, add or change
 * its line here, or give the same keys in a [profile N] section.
 *
 * Aggregation: the main limit is the airtime. 250 ms is about the time
 * in which the channel of a handheld station stays the same; the frame
 * limit only bounds the window. On the 25 kHz profiles one 1500 byte
 * MPDU is longer than that and goes alone; short MSDUs still go
 * together.
 */
/*
 * IP header compression: on for the 25 kHz profiles 1 to 6, where one
 * byte costs 0.1 to 0.8 ms, off for the 110 kHz profiles 7 to 13, where the
 * access cost of each frame hides the header (tests/net/test_iphc.c
 * prints the sizes).
 */
#define HC(on) .hc = (on)
#define CLASS_25K(frames, ms) \
    { .set = FD_PP_AGG_FRAMES | FD_PP_AGG_AIRTIME | FD_PP_HC, \
      .agg_max_frames = (frames), .agg_max_airtime_ms = (ms), HC(true) }
/* linear profiles, 333 kBd */
#define CLASS_350K(frames, ms) CLASS_110K(frames, ms)
#define CLASS_110K(frames, ms) \
    { .set = FD_PP_AGG_FRAMES | FD_PP_AGG_AIRTIME | FD_PP_HC, \
      .agg_max_frames = (frames), .agg_max_airtime_ms = (ms), HC(false) }

/*
 * Profile 1: eight copies of a frame of 1200 bytes take about 6 s with
 * Chase combining ([phy] harq), so its MSDUs live 30 s. The other
 * profiles send a copy within a fraction of a second and keep 10 s.
 */
#define P1(frames, ms) \
    { .set = FD_PP_AGG_FRAMES | FD_PP_AGG_AIRTIME | FD_PP_HC | \
             FD_PP_LIFETIME, \
      .agg_max_frames = (frames), .agg_max_airtime_ms = (ms), HC(true), \
      .msdu_lifetime_ms = 30000 }

static const struct fd_profile_params builtin[FD_PROFILE_IDS] = {
    /* FART burst, GMSK with the coherent receiver */
    [1] = P1(16, 250),
    /* linear profiles, 20.8 kBd */
    [2] = CLASS_25K(16, 250), [3] = CLASS_25K(16, 250),
    [4] = CLASS_25K(16, 250), [5] = CLASS_25K(16, 250),
    [6] = CLASS_25K(16, 250),
    /* linear profiles, 100 kBd */
    [7] = CLASS_110K(16, 250), [8] = CLASS_110K(16, 250),
    [9] = CLASS_110K(16, 250), [10] = CLASS_110K(16, 250),
    [11] = CLASS_110K(16, 250), [12] = CLASS_110K(16, 250),
    [13] = CLASS_110K(16, 250),
    /* linear profiles, 333 kBd */
    [14] = CLASS_350K(64, 250), [15] = CLASS_350K(64, 250),
};

/* The keys of a [profile N] section, with their documentation:
 * profile_keys.def. A key without a row there is refused. */
static const struct pkey {
    const char *name, *def, *values, *unit, *doc;
} pkeys[] = {
#define PSECTION(doc)
#define PKEY(name, def, values, unit, doc) { name, def, values, unit, doc },
#include "profile_keys.def"
#undef PSECTION
#undef PKEY
};
#define NPKEYS (sizeof(pkeys) / sizeof(pkeys[0]))

void fd_profile_help(FILE *f)
{
#define PSECTION(doc) doc_wrap(f, doc, 2, 78, 1);
#define PKEY(name, def, values, unit, doc)
#include "profile_keys.def"
#undef PSECTION
#undef PKEY
    for (size_t i = 0; i < NPKEYS; i++) {
        fprintf(f, "\n  %s  (%s)", pkeys[i].name, pkeys[i].values);
        if (pkeys[i].unit[0])
            fprintf(f, "  unit %s", pkeys[i].unit);
        fprintf(f, "  default %s\n", pkeys[i].def);
        doc_wrap(f, pkeys[i].doc, 6, 78, 1);
    }
}

static void errf(char *err, size_t errlen, const char *msg, const char *key)
{
    if (err && errlen)
        snprintf(err, errlen, msg, key);
}

static int parse_uint(const char *s, uint64_t max, uint64_t *out)
{
    char *end;
    unsigned long long v;

    if (!*s || *s == '-')
        return -1;
    errno = 0;
    v = strtoull(s, &end, 0);
    if (errno || *end || v > max)
        return -1;
    *out = v;
    return 0;
}

int fd_profile_params_set(struct fd_profile_params *p, const char *key,
                          const char *val, char *err, size_t errlen)
{
    bool known = false;
    uint64_t u;

    for (size_t i = 0; i < NPKEYS; i++)
        known |= !strcmp(pkeys[i].name, key);
    if (!known) {
        errf(err, errlen, "unknown key '%s' in a profile section", key);
        return -1;
    }
    if (!strcmp(key, "tx_level")) {
        char *end;
        double v = strtod(val, &end);

        if (!*val || *end || !(v > 0.0 && v <= 1.0)) {
            errf(err, errlen, "%s: expected a level above 0, up to 1", key);
            return -1;
        }
        p->tx_level = v;
        p->set |= FD_PP_TX_LEVEL;
        return 0;
    }
    if (!strcmp(key, "code")) {
        if (!strcmp(val, "conv")) {
            p->code = FART_PHY_CODE_CONV;
        } else if (!strcmp(val, "ldpc")) {
            p->code = FART_PHY_CODE_LDPC;
        } else {
            errf(err, errlen, "%s: expected conv or ldpc", key);
            return -1;
        }
        p->set |= FD_PP_CODE;
        return 0;
    }
    if (!strcmp(key, "hc")) {
        if (!strcmp(val, "auto")) {
            /* the compiled-in value of the profile */
            p->set &= ~FD_PP_HC;
            p->hc = false;
            return 0;
        }
        if (!strcmp(val, "on") || !strcmp(val, "yes")) {
            p->hc = true;
        } else if (!strcmp(val, "off") || !strcmp(val, "no")) {
            p->hc = false;
        } else {
            errf(err, errlen, "%s: expected auto, on or off", key);
            return -1;
        }
        p->set |= FD_PP_HC;
        return 0;
    }
    if (!strcmp(key, "harq")) {
        if (!strcmp(val, "yes") || !strcmp(val, "on")) {
            p->harq = true;
        } else if (!strcmp(val, "no") || !strcmp(val, "off")) {
            p->harq = false;
        } else {
            errf(err, errlen, "%s: expected yes or no", key);
            return -1;
        }
        p->set |= FD_PP_HARQ;
        return 0;
    }
    if (!strcmp(key, "phy_stream")) {
        if (!strcmp(val, "yes") || !strcmp(val, "on") || !strcmp(val, "1") ||
            !strcmp(val, "true")) {
            p->phy_stream = true;
        } else if (!strcmp(val, "no") || !strcmp(val, "off") ||
                   !strcmp(val, "0") || !strcmp(val, "false")) {
            p->phy_stream = false;
        } else {
            errf(err, errlen, "%s: expected yes or no", key);
            return -1;
        }
        p->set |= FD_PP_STREAM;
        return 0;
    }
    if (!strcmp(key, "eq_taps")) {
        unsigned ff, fb;
        char tail;

        /* the limits of fart_phy_linear_set_equaliser() */
        if (sscanf(val, "%u , %u%c", &ff, &fb, &tail) != 2 || ff < 1 ||
            ff > 33 || !(ff & 1u) || fb > 8) {
            errf(err, errlen, "%s: expected FORWARD,FEEDBACK taps: forward "
                 "odd, 1..33; feedback 0..8", key);
            return -1;
        }
        p->eq_ff = (uint8_t)ff;
        p->eq_fb = (uint8_t)fb;
        p->set |= FD_PP_EQ_TAPS;
        return 0;
    }

    static const struct {
        const char *name;
        uint32_t bit;
        uint64_t min, max;
    } keys[] = {
        { "agg_max_frames", FD_PP_AGG_FRAMES, 1, FART_MAC_BA_WINDOW },
        { "agg_max_airtime_ms", FD_PP_AGG_AIRTIME, 1, 60000 },
        { "frag_threshold", FD_PP_FRAG, 0, 0xFFFF },
        { "rts_threshold", FD_PP_RTS, 0, 0xFFFFFF },
        { "cw_min", FD_PP_CW_MIN, 1, 0xFFFF },
        { "cw_max", FD_PP_CW_MAX, 1, 0xFFFF },
        { "retry_limit", FD_PP_RETRY, 1, 255 },
        { "phy_rx_latency_us", FD_PP_RX_LATENCY, 0, 10000000 },
        { "harq_rx_latency_us", FD_PP_HARQ_LATENCY, 0, 10000000 },
        { "harq_rx_combines", FD_PP_HARQ_COMBINES, 1, FART_MAC_BA_WINDOW },
        { "msdu_lifetime_ms", FD_PP_LIFETIME, 1, 0xFFFFFFFFu },
        /* the radio stream of the profile (only in [profile N]) */
        { "radio_rate", FD_PP_RADIO_RATE, 1000, 20000000 },
        { "block_len", FD_PP_BLOCK_LEN, 1, 16384 },
        { "tx_buffer_us", FD_PP_TX_BUFFER, 100, 1000000 },
    };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        if (strcmp(keys[i].name, key))
            continue;
        if (parse_uint(val, keys[i].max, &u) != 0 || u < keys[i].min) {
            if (err && errlen)
                snprintf(err, errlen, "%s: expected an integer %llu..%llu",
                         key, (unsigned long long)keys[i].min,
                         (unsigned long long)keys[i].max);
            return -1;
        }
        switch (keys[i].bit) {
        case FD_PP_AGG_FRAMES:  p->agg_max_frames = (uint8_t)u; break;
        case FD_PP_AGG_AIRTIME: p->agg_max_airtime_ms = (uint32_t)u; break;
        case FD_PP_FRAG:        p->frag_threshold = (uint32_t)u; break;
        case FD_PP_RTS:         p->rts_threshold = (uint32_t)u; break;
        case FD_PP_CW_MIN:      p->cw_min = (uint16_t)u; break;
        case FD_PP_CW_MAX:      p->cw_max = (uint16_t)u; break;
        case FD_PP_RETRY:       p->retry_limit = (uint8_t)u; break;
        case FD_PP_RADIO_RATE:  p->radio_rate = (uint32_t)u; break;
        case FD_PP_BLOCK_LEN:   p->block_len = (uint32_t)u; break;
        case FD_PP_TX_BUFFER:   p->tx_buffer_us = (uint32_t)u; break;
        case FD_PP_HARQ_LATENCY: p->harq_rx_latency_us = (uint32_t)u; break;
        case FD_PP_HARQ_COMBINES: p->harq_rx_combines = (uint8_t)u; break;
        case FD_PP_LIFETIME:    p->msdu_lifetime_ms = (uint32_t)u; break;
        default:                p->phy_rx_latency_us = (uint32_t)u; break;
        }
        p->set |= keys[i].bit;
        return 0;
    }
    /* a row of profile_keys.def that this function does not parse */
    errf(err, errlen, "key '%s' of a profile section has no parser", key);
    return -1;
}

int fd_profile_section(const char *section)
{
    const char *s = section;
    uint64_t id;

    if (!s || strncmp(s, "profile", 7))
        return 0;
    s += 7;
    while (*s == ' ' || *s == '\t')
        s++;
    if (parse_uint(s, FD_PROFILE_IDS - 1, &id) != 0 || id == 0 ||
        !fart_phy_profile_get((uint32_t)id))
        return -1;
    return (int)id;
}

const struct fd_profile_params *fd_profile_builtin(uint32_t profile)
{
    static const struct fd_profile_params none;

    return profile < FD_PROFILE_IDS ? &builtin[profile] : &none;
}

void fd_profile_params_get(const struct fd_config *c, uint32_t profile,
                           struct fd_profile_params *out)
{
    const struct fart_phy_profile *pr = fart_phy_profile_get(profile);
    uint32_t id = pr ? pr->id : profile;
    const struct fd_profile_params *b = fd_profile_builtin(id);
    const struct fd_profile_params *o =
        id < FD_PROFILE_IDS ? &c->profile_params[id] : b;
    struct fd_profile_params gen, *g = &gen;

    /* The general keys. 0 in these fields means "not given". */
    memset(g, 0, sizeof(*g));
#define GEN(bit, field, value) \
    do { \
        if (value) { \
            g->field = (value); \
            g->set |= (bit); \
        } \
    } while (0)
    GEN(FD_PP_AGG_FRAMES, agg_max_frames, c->agg_max_frames);
    GEN(FD_PP_AGG_AIRTIME, agg_max_airtime_ms, c->agg_max_airtime_ms);
    GEN(FD_PP_FRAG, frag_threshold, c->frag_threshold);
    GEN(FD_PP_RTS, rts_threshold, c->rts_threshold);
    GEN(FD_PP_CW_MIN, cw_min, c->cw_min);
    GEN(FD_PP_CW_MAX, cw_max, c->cw_max);
    GEN(FD_PP_RETRY, retry_limit, c->retry_limit);
    GEN(FD_PP_RX_LATENCY, phy_rx_latency_us, c->phy_rx_latency_us);
    GEN(FD_PP_TX_LEVEL, tx_level, c->tx_level);
    GEN(FD_PP_LIFETIME, msdu_lifetime_ms, c->msdu_lifetime_ms);
    if (c->eq_ff) {
        g->eq_ff = c->eq_ff;
        g->eq_fb = c->eq_fb;
        g->set |= FD_PP_EQ_TAPS;
    }
#undef GEN
    if (c->hc != FD_HC_AUTO) {
        g->hc = c->hc == FD_HC_ON;
        g->set |= FD_PP_HC;
    }
    g->harq = c->harq;   /* [phy] harq always has a value */
    g->set |= FD_PP_HARQ;

    /* the first source that has the field */
#define PICK(bit, field) \
    do { \
        const struct fd_profile_params *s_ = (o->set & (bit)) ? o : \
                                             (g->set & (bit)) ? g : \
                                             (b->set & (bit)) ? b : NULL; \
        if (s_) { \
            out->field = s_->field; \
            out->set |= (bit); \
        } \
    } while (0)

    memset(out, 0, sizeof(*out));
    PICK(FD_PP_AGG_FRAMES, agg_max_frames);
    PICK(FD_PP_AGG_AIRTIME, agg_max_airtime_ms);
    PICK(FD_PP_FRAG, frag_threshold);
    PICK(FD_PP_RTS, rts_threshold);
    PICK(FD_PP_CW_MIN, cw_min);
    PICK(FD_PP_CW_MAX, cw_max);
    PICK(FD_PP_RETRY, retry_limit);
    PICK(FD_PP_RX_LATENCY, phy_rx_latency_us);
    PICK(FD_PP_HARQ_LATENCY, harq_rx_latency_us);
    PICK(FD_PP_HARQ_COMBINES, harq_rx_combines);
    PICK(FD_PP_TX_LEVEL, tx_level);
    PICK(FD_PP_EQ_TAPS, eq_ff);
    PICK(FD_PP_EQ_TAPS, eq_fb);
    PICK(FD_PP_CODE, code);
    PICK(FD_PP_HC, hc);
    PICK(FD_PP_HARQ, harq);
    PICK(FD_PP_LIFETIME, msdu_lifetime_ms);
    PICK(FD_PP_STREAM, phy_stream);
    PICK(FD_PP_RADIO_RATE, radio_rate);
    PICK(FD_PP_BLOCK_LEN, block_len);
    PICK(FD_PP_TX_BUFFER, tx_buffer_us);
#undef PICK
}

void fd_profile_mac_params(const struct fd_profile_params *p,
                           struct fart_mac_params *out)
{
    memset(out, 0, sizeof(*out));
    out->cw_min = p->cw_min;
    out->cw_max = p->cw_max;
    out->retry_limit = p->retry_limit;
    out->frag_threshold = p->frag_threshold;
    out->rts_threshold = p->rts_threshold;
    out->agg_max_frames = p->agg_max_frames;
    out->agg_max_airtime_us = p->agg_max_airtime_ms * 1000u;
    out->msdu_lifetime_ms = p->msdu_lifetime_ms;
}
