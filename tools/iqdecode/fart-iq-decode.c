/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fart-iq-decode: run the PHY receiver over an I/Q capture (complex
 * float32, for example from fartctl iqtap) and print each burst with
 * its measurements. Bring-up tool: it shows if a recorded signal decodes,
 * with which I/Q sense, and at which SNR and CFO. With -s it writes the
 * equaliser output of the linear profiles for constellation plots.
 */
#include <getopt.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fart/dsp.h"
#include "fart/phy.h"

static unsigned n_ok, n_bad;
static double sum_snr, sum_cfo, sum_rssi;
static uint32_t rate;
static fart_phy_t *phy;
static FILE *sym_out;

static void on_frame(void *user, const uint8_t *frame, size_t len,
                     const struct fart_phy_rx_meta *m)
{
    (void)user;
    printf("%9.3f ms  %4zu bytes  crc %s  rssi %6.1f dBFS  snr %5.1f dB  "
           "evm %6.1f dB  cfo %+7.1f Hz  type %u\n",
           1e3 * (double)m->start / rate, len, m->crc_ok ? "ok " : "BAD",
           m->rssi_db, m->snr_db, m->evm_db, m->cfo_hz,
           len ? frame[0] & 0x1fu : 0u);
    if (m->crc_ok && sym_out) {
        const fart_cf32_t *y, *a;
        size_t ns = fart_phy_linear_rx_symbols(phy, &y, &a);
        for (size_t i = 0; i < ns; i++)
            fprintf(sym_out, "%u,%zu,%zu,%.5f,%.5f,%.5f,%.5f\n", n_ok, len, i,
                    crealf(y[i]), cimagf(y[i]), crealf(a[i]), cimagf(a[i]));
    }
    if (m->crc_ok) {
        n_ok++;
        sum_snr += m->snr_db;
        sum_cfo += m->cfo_hz;
        sum_rssi += m->rssi_db;
    } else {
        n_bad++;
    }
}

int main(int argc, char **argv)
{
    static const struct option opts[] = {
        { "profile", required_argument, NULL, 'p' },
        { "rate", required_argument, NULL, 'r' },
        { "conj", no_argument, NULL, 'j' },
        { "shift", required_argument, NULL, 'f' },
        { "carrier-cancel", no_argument, NULL, 'c' },
        { "symbols", required_argument, NULL, 's' },
        { "capture", required_argument, NULL, 'C' },
        { "help", no_argument, NULL, 'h' },
        { NULL, 0, NULL, 0 },
    };
    const struct fart_phy_profile *prof;
    struct fart_phy_stats st;
    struct fart_phy_config pc;
    fart_fir_decim_t *dec = NULL;
    fart_cf32_t in[4096], out[4096];
    uint32_t file_rate = 0, profile = 0;
    uint64_t pos = 0, nin = 0;
    double shift = 0, ph = 0, capture_db = 0;
    unsigned D;
    bool conj_in = false, cc = false;
    FILE *f;
    size_t n;
    int opt;

    while ((opt = getopt_long(argc, argv, "p:r:jf:cs:C:h", opts, NULL)) != -1) {
        switch (opt) {
        case 'p': profile = (uint32_t)atol(optarg); break;
        case 'r': file_rate = (uint32_t)atol(optarg); break;
        case 'j': conj_in = true; break;
        case 'f': shift = atof(optarg); break;
        case 'c': cc = true; break;
        case 'C': capture_db = atof(optarg); break;
        case 's':
            sym_out = fopen(optarg, "w");
            if (!sym_out) {
                perror(optarg);
                return 1;
            }
            fprintf(sym_out, "frame,len,n,y_re,y_im,sent_re,sent_im\n");
            break;
        default:
            fprintf(stderr,
"Usage: fart-iq-decode [-p PROFILE] [-r FILE_RATE] [-j] [-f HZ] [-c]\n"
"                      [-C DB] [-s CSV] FILE\n"
"  -p PROFILE    PHY profile (default: the default profile, 1)\n"
"  -r FILE_RATE  sample rate of the file; 1, 2, 4 or 8 times the rate of\n"
"                the profile (default: the rate of the profile)\n"
"  -j            conjugate the samples (swap the I/Q sense)\n"
"  -f HZ         shift the signal by HZ before the receiver\n"
"  -c            estimate and remove the carrier of the transmitter\n"
"  -C DB         capture: give up a burst for one that starts inside it\n"
"                and is DB stronger (fart_phy_set_capture)\n"
"  -s CSV        linear profiles: write the equaliser output and the sent\n"
"                payload symbols of every frame with a good CRC\n");
            return opt == 'h' ? 0 : 2;
        }
    }
    if (optind >= argc)
        return 2;
    prof = fart_phy_profile_get(profile);
    if (!prof) {
        fprintf(stderr, "unknown profile\n");
        return 2;
    }
    rate = prof->sample_rate;
    if (!file_rate)
        file_rate = rate;
    D = file_rate / rate;
    if (file_rate % rate || (D != 1 && D != 2 && D != 4 && D != 8)) {
        fprintf(stderr, "file rate must be 1, 2, 4 or 8 x %u\n", rate);
        return 2;
    }
    if (D > 1) {
        dec = fart_fir_decim_create(D, 10, 70.0f);
        fart_fir_decim_set_scale(dec, 1.0f / (float)D);
    }
    memset(&pc, 0, sizeof(pc));
    pc.sample_rate = rate;
    pc.profile = prof->id;
    pc.rx_cb = on_frame;
    phy = fart_phy_create(&pc);
    if (phy && cc)
        fart_phy_set_carrier_cancel(phy, true);
    if (phy && capture_db > 0)
        fart_phy_set_capture(phy, (float)capture_db);
    f = fopen(argv[optind], "rb");
    if (!phy || !f) {
        perror(argv[optind]);
        return 1;
    }
    while ((n = fread(in, sizeof(in[0]), 4096 / D * D, f)) >= D) {
        size_t nd = n / D;

        for (size_t i = 0; i < n; i++) {
            fart_cf32_t x = conj_in ? conjf(in[i]) : in[i];

            if (shift != 0) {
                x *= cexpf(I * (float)ph);
                ph += 2.0 * M_PI * shift / file_rate;
                if (ph > M_PI)
                    ph -= 2.0 * M_PI;
                else if (ph < -M_PI)
                    ph += 2.0 * M_PI;
            }
            in[i] = x;
        }
        nin += n;
        if (dec)
            fart_fir_decim_execute_block(dec, in, (unsigned)nd, out);
        else
            memcpy(out, in, nd * sizeof(out[0]));
        phy->ops->receive(phy, out, nd, pos);
        pos += nd;
    }
    fclose(f);
    fart_phy_get_stats(phy, &st);
    printf("%.3f s of samples, profile %u %s: %llu preambles, %llu header "
           "errors, %u frames ok, %u bad CRC, %llu captured\n",
           (double)nin / file_rate, prof->id, prof->name,
           (unsigned long long)st.detected,
           (unsigned long long)st.header_errors, n_ok, n_bad,
           (unsigned long long)st.captured);
    if (n_ok)
        printf("frames ok: mean rssi %.1f dBFS, snr %.1f dB, cfo %+.1f Hz\n",
               sum_rssi / n_ok, sum_snr / n_ok, sum_cfo / n_ok);
    phy->ops->destroy(phy);
    if (sym_out)
        fclose(sym_out);
    if (dec)
        fart_fir_decim_destroy(dec);
    return 0;
}
