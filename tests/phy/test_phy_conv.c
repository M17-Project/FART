/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The coding of the burst profiles against golden vectors of liquid-dsp
 * 1.6.0 (tests/phy/data/conv_golden.txt, made by
 * tools/fecref/liquid-vectors.c):
 *   - the PHY header code (K = 9) and the coded payload (CRC-32,
 *     whitening, convolutional code, interleaver) must be the same bits;
 *   - on the same noisy soft bits, the decoders must decode every
 *     header and every frame that liquid-dsp decoded, to the same bytes,
 *     or else give a code word at least as near to the soft bits as the
 *     one that was sent (then the maximum likelihood answer is wrong and
 *     liquid-dsp was lucky); and in total at least as many.
 * Also: the CRC-32 check value, the decoders without noise, and the
 * incremental decoder against the decoder of one call.
 *
 * Argument: the vector file.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fe/conv.h"
#include "conv_vec.h"
#include "crc.h"
#include "fart/phy.h"
#include "payload.h"

/* A Viterbi decoder in a block from malloc() (free() frees it). */
static fart_viterbi_t *vit_new(size_t max_bytes)
{
    size_t n = fart_viterbi_mem_size(max_bytes);
    void *m = malloc(n);
    return m ? fart_viterbi_init(m, n, max_bytes) : NULL;
}

static int failures;
#define CHECK(c, ...)                                                       \
    do {                                                                    \
        if (!(c)) {                                                         \
            failures++;                                                     \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);            \
            fprintf(stderr, __VA_ARGS__);                                   \
            fprintf(stderr, "\n");                                          \
        }                                                                   \
    } while (0)

static size_t unhex(const char *s, uint8_t *out, size_t cap)
{
    size_t n = 0;
    if (!strcmp(s, "-"))
        return 0;
    while (s[0] && s[1] && n < cap) {
        unsigned v;
        if (sscanf(s, "%2x", &v) != 1)
            break;
        out[n++] = (uint8_t)v;
        s += 2;
    }
    return n;
}

enum { MAXLEN = 1600 };
static uint8_t frame[MAXLEN], enc[2 * MAXLEN + 64], dec[MAXLEN];
static uint8_t soft[8 * (2 * MAXLEN + 64)];

/* The decoder of every case, for the D lines that follow the P line. */
struct cur {
    unsigned id, len;
    int fec;
    uint8_t he[10];
    size_t nenc;
};

static unsigned n_cases, n_dec, n_lq_ok, n_own_ok, n_same, n_hdr_same;
static unsigned n_hdr_lq, n_hdr_own, n_ml;
static uint8_t enc2[2 * MAXLEN + 64];

/* Correlation of coded bits (packed) with soft values: the metric of the
 * Viterbi decoder. */
static long corr(const uint8_t *code, const uint8_t *sv, size_t nbits)
{
    long c = 0;
    for (size_t i = 0; i < nbits; i++) {
        int v = 2 * (int)sv[i] - 255;
        c += ((code[i / 8] >> (7 - i % 8)) & 1u) ? v : -v;
    }
    return c;
}

static void p_line(fart_payload_t *pl, struct cur *c, char **tok)
{
    uint8_t h[4], he_ref[10], head[16], hown[4];
    c->id = (unsigned)atoi(tok[1]);
    c->len = (unsigned)atoi(tok[2]);
    c->fec = atoi(tok[3]);
    unhex(tok[4], h, 4);
    const struct fart_phy_profile *pr = fart_phy_profile_get(c->id);
    CHECK(pr && pr->fec == c->fec, "profile %u: code %d", c->id, c->fec);
    unhex(tok[5], he_ref, 10);
    size_t nref = (size_t)strtoul(tok[6], NULL, 10);
    uint64_t fnv = strtoull(tok[7], NULL, 16);
    size_t nhead = unhex(tok[8], head, 16);

    cv_header(c->id, c->len, hown);
    CHECK(!memcmp(h, hown, 4), "profile %u len %u: header", c->id, c->len);
    CHECK(fart_conv_enc_bytes(FART_CONV_K9_R12, 4) == 10, "header length");
    fart_conv_encode(FART_CONV_K9_R12, h, 4, c->he);
    CHECK(!memcmp(c->he, he_ref, 10), "profile %u len %u: coded header",
          c->id, c->len);

    cv_frame(c->id, c->len, frame);
    c->nenc = fart_payload_bytes(c->fec, c->len);
    CHECK(c->nenc == nref, "profile %u len %u: %zu coded bytes, liquid %zu",
          c->id, c->len, c->nenc, nref);
    if (c->nenc != nref)
        return;
    CHECK(fart_payload_encode(pl, c->fec, frame, c->len, enc) == 0, "encode");
    CHECK(cv_fnv(enc, c->nenc) == fnv && !memcmp(enc, head, nhead),
          "profile %u len %u: coded payload differs", c->id, c->len);
    n_cases++;
}

static void d_line(fart_payload_t *pl, fart_viterbi_t *vh,
                   const struct cur *c, char **tok)
{
    unsigned id = (unsigned)atoi(tok[1]), len = (unsigned)atoi(tok[2]);
    unsigned level = (unsigned)atoi(tok[3]), k = (unsigned)atoi(tok[4]);
    uint8_t hd_ref[4], hd[4], h[4];
    unhex(tok[5], hd_ref, 4);
    int ok_ref = atoi(tok[6]);
    uint64_t fnv_ref = strtoull(tok[7], NULL, 16);
    if (id != c->id || len != c->len) {
        CHECK(0, "D line without its P line");
        return;
    }

    /* header */
    cv_header(id, len, h);
    cv_soft(c->he, 80, level, cv_seed(id, len, level, k, 0), soft);
    fart_viterbi_decode(vh, FART_CONV_K9_R12, soft, 4, hd);
    bool lq_hdr_ok = !memcmp(hd_ref, h, 4);
    bool own_hdr_ok = !memcmp(hd, h, 4);
    n_hdr_lq += lq_hdr_ok;
    n_hdr_own += own_hdr_ok;
    if (lq_hdr_ok && !own_hdr_ok) {
        /* liquid-dsp found the header and FART not: allowed only if the
         * FART output is at least as near to the soft values as the
         * header that was sent (a maximum likelihood decoder must give
         * that one). */
        uint8_t he2[10];
        fart_conv_encode(FART_CONV_K9_R12, hd, 4, he2);
        CHECK(corr(he2, soft, 80) >= corr(c->he, soft, 80),
              "profile %u len %u level %u seed %u: header lost", id, len,
              level, k);
        n_ml++;
    }
    n_hdr_same += !memcmp(hd, hd_ref, 4);

    /* payload */
    cv_frame(id, len, frame);
    fart_payload_encode(pl, c->fec, frame, len, enc);
    cv_soft(enc, 8u * c->nenc, level, cv_seed(id, len, level, k, 1), soft);
    int ok = fart_payload_decode(pl, c->fec, soft, len, dec);
    bool same = cv_fnv(dec, len) == fnv_ref;
    n_dec++;
    n_lq_ok += ok_ref != 0;
    n_own_ok += ok == 1;
    n_same += same;
    if (ok_ref && (ok != 1 || memcmp(dec, frame, len))) {
        /* as for the header */
        fart_payload_recode_last(pl, c->fec, len, enc2);
        long own = corr(enc2, soft, 8u * c->nenc);
        long sent = corr(enc, soft, 8u * c->nenc);
        CHECK(own >= sent,
              "profile %u len %u level %u seed %u: liquid decodes, FART not",
              id, len, level, k);
        n_ml++;
    } else if (ok_ref) {
        CHECK(same, "profile %u len %u: other frame", id, len);
    }
}

static void basic(void)
{
    /* CRC-32 check value */
    CHECK(fart_crc32((const uint8_t *)"123456789", 9) == 0xCBF43926u,
          "crc32 check value");
    /* each code, without noise and with all bits erased but the sent
     * ones */
    static const int codes[] = { FART_PHY_FEC_CONV_R12, FART_PHY_FEC_CONV_R34,
                                 FART_CONV_K9_R12 };
    fart_viterbi_t *v = vit_new(64);
    for (unsigned ci = 0; ci < 3; ci++) {
        uint8_t msg[37], out[37], code[100];
        uint32_t s = 7u + ci;
        for (unsigned i = 0; i < sizeof(msg); i++)
            msg[i] = (uint8_t)cv_rand(&s);
        size_t nb = fart_conv_enc_bytes(codes[ci], sizeof(msg));
        fart_conv_encode(codes[ci], msg, sizeof(msg), code);
        for (size_t i = 0; i < 8u * nb; i++)
            soft[i] = ((code[i / 8] >> (7 - i % 8)) & 1u) ? 255 : 0;
        fart_viterbi_decode(v, codes[ci], soft, sizeof(msg), out);
        CHECK(!memcmp(msg, out, sizeof(msg)), "code %d: clean decode",
              codes[ci]);
    }
    CHECK(fart_viterbi_decode(v, FART_PHY_FEC_CONV_R12, soft, 65, dec) == -1,
          "decoder size");
    free(v);
    CHECK(fart_payload_bytes(99, 10) == 0, "unknown code");
}

/* fart_viterbi_begin(), _feed() in parts of random size and _end() give
 * the bytes of fart_viterbi_decode() on the same noisy soft values. */
static void incremental(void)
{
    static const int codes[] = { FART_PHY_FEC_CONV_R12, FART_PHY_FEC_CONV_R34,
                                 FART_CONV_K9_R12 };
    static const size_t lens[] = { 4, 37 };
    fart_viterbi_t *v = vit_new(64), *w = vit_new(64);
    uint32_t s = 99;
    unsigned runs = 0, errs = 0;
    for (unsigned ci = 0; ci < 3; ci++)
        for (unsigned li = 0; li < 2; li++)
            for (unsigned rep = 0; rep < 50; rep++) {
                uint8_t msg[37], a[37], b[37], code[100];
                size_t len = lens[li];
                for (size_t i = 0; i < len; i++)
                    msg[i] = (uint8_t)cv_rand(&s);
                size_t nb = fart_conv_enc_bytes(codes[ci], len);
                fart_conv_encode(codes[ci], msg, len, code);
                /* the sent bit at +-40 around the middle and noise of
                 * up to +-120, so that some bits are wrong */
                size_t ns = 8u * nb;
                for (size_t i = 0; i < ns; i++) {
                    int x = ((code[i / 8] >> (7 - i % 8)) & 1u) ? 168 : 88;
                    x += (int)(cv_rand(&s) % 241u) - 120;
                    soft[i] = (uint8_t)(x < 0 ? 0 : x > 255 ? 255 : x);
                }
                fart_viterbi_set_scalar(w, rep & 1u);
                fart_viterbi_decode(w, codes[ci], soft, len, a);
                CHECK(fart_viterbi_begin(v, codes[ci], len) == 0, "begin");
                size_t have = 0;
                while (have < ns) {
                    have += cv_rand(&s) % 23u;
                    fart_viterbi_feed(v, soft, have < ns ? have : ns);
                }
                CHECK(fart_viterbi_end(v, soft, b) == 0, "end");
                CHECK(!memcmp(a, b, len), "code %d, %zu bytes, run %u: "
                      "incremental bytes differ", codes[ci], len, rep);
                errs += memcmp(a, msg, len) != 0;
                runs++;
            }
    CHECK(errs > 0 && errs < runs, "noise: %u of %u messages wrong", errs, runs);
    CHECK(fart_viterbi_end(v, soft, dec) == -1, "end without a message");
    CHECK(fart_viterbi_begin(v, FART_PHY_FEC_CONV_R12, 65) == -1,
          "incremental decoder size");
    free(v);
    free(w);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s conv_golden.txt\n", argv[0]);
        return 2;
    }
    basic();
    incremental();
    FILE *f = fopen(argv[1], "r");
    if (!f) {
        perror(argv[1]);
        return 2;
    }
    fart_payload_t *pl = fart_payload_create(MAXLEN);
    fart_viterbi_t *vh = vit_new(4);
    struct cur c = { 0 };
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char *tok[12];
        int nt = 0;
        if (line[0] == '#')
            continue;
        for (char *t = strtok(line, " \n"); t && nt < 12; t = strtok(NULL, " \n"))
            tok[nt++] = t;
        if (nt == 9 && !strcmp(tok[0], "P"))
            p_line(pl, &c, tok);
        else if (nt == 9 && !strcmp(tok[0], "D"))
            d_line(pl, vh, &c, tok);
        else if (nt)
            CHECK(0, "bad line: %s", tok[0]);
    }
    fclose(f);
    fart_payload_destroy(pl);
    free(vh);

    unsigned want = 0;
    for (unsigned id = CV_FIRST_PROFILE; id <= CV_LAST_PROFILE; id++)
        want += cv_fec[id] ? CV_NLENGTHS : 0;
    CHECK(n_cases == want, "%u of %u encoder cases", n_cases, want);
    CHECK(n_dec == want * CV_NLEVELS * CV_NSEEDS, "%u decoder cases", n_dec);
    CHECK(n_own_ok >= n_lq_ok, "fewer good frames than liquid");
    CHECK(n_hdr_own >= n_hdr_lq, "fewer good headers than liquid");
    printf("encoder: %u cases, header and payload bits equal to liquid-dsp\n"
           "decoder: %u cases\n"
           "  payload good CRC: FART %u, liquid-dsp %u (same bytes %u)\n"
           "  header right:     FART %u, liquid-dsp %u (same bytes %u)\n"
           "  liquid-dsp right, FART maximum likelihood but wrong: %u\n",
           n_cases, n_dec, n_own_ok, n_lq_ok, n_same, n_hdr_own, n_hdr_lq,
           n_hdr_same, n_ml);
    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    return 0;
}
