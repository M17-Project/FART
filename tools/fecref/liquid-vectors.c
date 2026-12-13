/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * liquid-vectors: golden vectors of the convolutional coding of the burst
 * profiles with a convolutional code, made with liquid-dsp 1.6.0 (and its
 * libfec).
 *
 * The first releases of FART coded the PHY header and the payload of the
 * burst profiles with liquid-dsp: the header with fec_encode() of
 * LIQUID_FEC_CONV_V29, the payload with the liquid packetizer (CRC-32,
 * whitening, convolutional code, interleaver). FART now has its own code
 * (src/phy/fe/conv.c, src/phy/payload.c). These vectors prove that the
 * bursts on air did not change: tests/phy/test_phy_conv.c checks the FART
 * code against them.
 *
 * The tool is not part of the build (FART does not need liquid-dsp). To
 * make the vectors again, with liquid-dsp 1.6.0 built with libfec:
 *
 *   cc -O2 -std=gnu11 -Itools/fecref tools/fecref/liquid-vectors.c \
 *      -lliquid -lm -o liquid-vectors
 *   ./liquid-vectors > tests/phy/data/conv_golden.txt
 *
 * Lines of the output (hex bytes, packed bits MSB first):
 *   P profile len fec header encoded_header payload_bytes fnv64 head
 *       the frame of cv_frame(): the PHY header (4 bytes) and its K = 9
 *       code (10 bytes); the coded payload: its length, the FNV-1a hash
 *       and its first (up to) 16 bytes
 *   D profile len level k header_decoded payload_crc_ok fnv64 bit_errors
 *       the decoders on the noisy soft bits of cv_soft(): the decoded
 *       header, the CRC result of the payload, the hash of the decoded
 *       frame and its bit errors against the frame that was sent
 * fec: 1 = K = 7 rate 1/2, 3 = K = 7 rate 3/4.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <liquid/liquid.h>

#include "conv_vec.h"

static int liquid_fec(int fec)
{
    return fec == 1 ? LIQUID_FEC_CONV_V27
         : fec == 3 ? LIQUID_FEC_CONV_V27P34 : LIQUID_FEC_NONE;
}

static void hex(const uint8_t *d, size_t n)
{
    if (n == 0)
        printf("-");
    for (size_t i = 0; i < n; i++)
        printf("%02x", d[i]);
}

int main(void)
{
    enum { MAXLEN = 1600 };
    static uint8_t frame[MAXLEN], enc[2 * MAXLEN + 64], dec[MAXLEN];
    static uint8_t soft[8 * (2 * MAXLEN + 64)];
    fec hfec = fec_create(LIQUID_FEC_CONV_V29, NULL);

    printf("# Golden vectors of the convolutional coding of the burst "
           "profiles,\n# made by tools/fecref/liquid-vectors.c with "
           "liquid-dsp %s.\n", liquid_libversion());
    for (unsigned id = CV_FIRST_PROFILE; id <= CV_LAST_PROFILE; id++) {
        int fec = cv_fec[id];
        if (!fec)
            continue;
        for (unsigned li = 0; li < CV_NLENGTHS; li++) {
            unsigned len = cv_lengths[li];
            uint8_t h[4], he[10], hd[4];
            cv_frame(id, len, frame);
            cv_header(id, len, h);
            if (fec_get_enc_msg_length(LIQUID_FEC_CONV_V29, 4) != 10)
                return 1;
            fec_encode(hfec, 4, h, he);

            packetizer pk = packetizer_create(len, LIQUID_CRC_32,
                                              LIQUID_FEC_NONE,
                                              liquid_fec(fec));
            unsigned nenc = packetizer_get_enc_msg_len(pk);
            packetizer_encode(pk, frame, enc);
            printf("P %u %u %d ", id, len, fec);
            hex(h, 4);
            printf(" ");
            hex(he, 10);
            printf(" %u %016llx ", nenc,
                   (unsigned long long)cv_fnv(enc, nenc));
            hex(enc, nenc < 16 ? nenc : 16);
            printf("\n");

            for (unsigned lv = 0; lv < CV_NLEVELS; lv++)
                for (unsigned k = 0; k < CV_NSEEDS; k++) {
                    unsigned level = cv_levels[lv];
                    cv_soft(he, 80, level, cv_seed(id, len, level, k, 0),
                            soft);
                    fec_decode_soft(hfec, 4, soft, hd);
                    cv_soft(enc, 8u * nenc, level,
                            cv_seed(id, len, level, k, 1), soft);
                    int ok = packetizer_decode_soft(pk, soft, dec);
                    unsigned err = 0;
                    for (unsigned i = 0; i < len; i++)
                        err += (unsigned)__builtin_popcount(dec[i] ^ frame[i]);
                    printf("D %u %u %u %u ", id, len, level, k);
                    hex(hd, 4);
                    printf(" %d %016llx %u\n", ok ? 1 : 0,
                           (unsigned long long)cv_fnv(dec, len), err);
                }
            packetizer_destroy(pk);
        }
    }
    fec_destroy(hfec);
    return 0;
}
